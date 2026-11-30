/*
 * SMB1's and SMB2's suspended games survive an empty battery (--save-states).
 *
 * Stock keeps them in RAM only: power-off is a stop mode that keeps RAM, but
 * an empty battery or a reset loses it. Here, when the unit is switched off
 * (in place of power_off_handler's nvram_commit call, 0x080071ca), the
 * running game is saved as leaving its mode would, and every game whose
 * suspended state differs from its newest copy in flash is packed (LZ4) into
 * its other copy, in 24 KB of external flash inside the image, in front of
 * the NVRAM banks (MARIO_SAVES), so the firmware size in the header covers it.
 * The newest copy stays untouched while the other is written, so a write cut
 * short leaves the one before. After a boot, on the first read_buttons()
 * (before any game loads), every game RAM has no state for gets its newest
 * copy back, or the other one if the newest is broken.
 *
 * Each game has two copies of `half` bytes (whole 4 KB sectors); a state that
 * doesn't fit its half takes both (one copy, a "big" one) rather than none.
 *
 * Copy: a header, then the kept pieces of the state back to back (LZ4, or
 * for SMB2's disk files runs copied from the disk; see the spans below). The
 * header goes in last, so a copy cut short by a failing write has none.
 *
 * Saving and restoring run on their own stack (stock's is 1 KB), under
 * stock's window watchdog (kick()).
 */
#include "main.h"
#include "stock_firmware.h"
#include "saves_mario.h"
#include "lz4_block.h"
#include <stddef.h>
#include <string.h>

#if MARIO_SAVE_STATES

// Flash offset of the 24 KB, 0: none, and whether the build has SMB2 (not
// --no-smb2); the patcher fills them in.
__attribute__((section(".rodata.MARIO_SAVES"))) const volatile uint32_t MARIO_SAVES = 0;
__attribute__((section(".rodata.MARIO_SAVES_SMB2"))) const volatile uint32_t MARIO_SAVES_SMB2 = 0;

#define SAVES_SIZE 0x6000
#define SECTOR 0x1000
#define PAGE 0x100
#define SAVE_MAGIC 0x3456534d  // "MSV4"
#define MAX_PIECES 10
#define EXT_BASE 0x90000000u

enum { GAME_SMB1, GAME_SMB2, GAMES };

/*
 * Stock's window watchdog (WWDG1, MX_WWDG1_Init: counter and window 0x69,
 * prescaler 128) wants a refresh within about 150 ms, which its main loop
 * gives every 50 ms; saving takes longer. A refresh only counts
 * while the counter is below the window: one sooner resets the unit, as
 * writing 0x7f did on hardware right after the first sector erase (GWemu
 * has no watchdog). So kick() refreshes only below the window, to stock's
 * value, and can be called as often as wanted.
 */
#define WWDG1_CR (*(volatile uint32_t *)0x50003000)
#define WWDG1_CFR (*(volatile uint32_t *)0x50003004)
static void kick(void){
    uint32_t window = WWDG1_CFR & 0x7f;
    if((WWDG1_CR & 0x7f) < window) WWDG1_CR = window;
}

/** kick() every 64th call: for the packers' loops. */
static void kick_some(void){
    static uint8_t n;
    if(!(++n & 63)) kick();
}

// How a piece of a state is kept.
enum { KEEP_LZ4, KEEP_DISK, KEEP_NOTHING };

// Each game's 2 copies: where in the 24 KB, and each one's size (whole sectors).
static const struct { uint16_t at, half; } regions[GAMES] = {
    {0x0000, 0x1000},   // SMB1: about 2.7 KB packed
    {0x2000, 0x2000},   // SMB2: about 6 KB
};

/*
 * What of a state is kept (offsets in the state as the game keeps it). Not
 * kept: what the NES core works out again every frame, the scanline records
 * (nes+0x5070, 0x2200 B; stock's own states also skip nes+0x2940-0x5070),
 * restored as zeros and filled again by one frame once the game loads (see
 * mario_smb1_resumed). SMB2's CHR RAM and FDS RAM hold files from its disk:
 * kept as runs copied from the disk.
 */
struct span { uint16_t from; uint16_t to; uint8_t keep; };
static const struct span smb1_spans[] = {
    {0x0000, 0x2940, KEEP_LZ4}, {0x2940, 0x4b40, KEEP_NOTHING}, {0x4b40, 0x5609, KEEP_LZ4},
};
static const struct span smb2_spans[] = {
    {0x0000, 0x2940, KEEP_LZ4}, {0x2940, 0x4b40, KEEP_NOTHING}, {0x4b40, 0x55e8, KEEP_LZ4},
    {0x55e8, 0x75e8, KEEP_DISK}, {0x75e8, 0xf5e9, KEEP_DISK},
};
#define SPANS(a) a, sizeof(a) / sizeof(a[0])

// SMB2's disk in RAM (main_loop_tick's SMB2 load inflates it there) and the
// literal that load reads its packed copy from.
#define SMB2_DISK (*(uint8_t * volatile *)0x200010bc)
#define SMB2_DISK_SIZE 0x10000
#define SMB2_DISK_PACKED (*(const uint8_t * const *)0x08007374)

// g_state+0x68/+0x6c: SMB1's and SMB2's state buffers; their last byte is
// the valid flag (smb1_state_save, smb2_state_save).
#define SMB1_STATE_SIZE 0x5609
#define SMB2_STATE_SIZE 0xf5e9
#define GNW_MODE_SMB1 0x10
#define GNW_MODE_SMB2 0x20

struct header {
    uint32_t magic, seq, game, hash, pieces, length;   // length: header included
    uint32_t packed[MAX_PIECES];                       // of the kept pieces, in order
    uint32_t check;
};
#define HEADER sizeof(struct header)

struct state {
    uint32_t pieces;
    uint8_t *at[MAX_PIECES];
    uint32_t size[MAX_PIECES];
    uint8_t keep[MAX_PIECES];
};

static uint8_t *stock_buffer(int game){
    return *(uint8_t **)(MARIO_G_STATE + (game == GAME_SMB1 ? 0x68 : 0x6c));
}

/** Cuts the spans over the RAM that holds the state (`ram`: n extents). */
static void cut(struct state *s, uint8_t **ram, const uint32_t *ram_size, uint32_t n,
                const struct span *spans, uint32_t count){
    s->pieces = 0;
    for(uint32_t i = 0; i < count; i++){
        uint32_t from = spans[i].from, to = spans[i].to;
        if(spans[i].to == 0) to = 0x10000;
        uint32_t base = 0;
        for(uint32_t e = 0; e < n && from < to; e++){
            uint32_t end = base + ram_size[e];
            if(from < end && s->pieces < MAX_PIECES){
                uint32_t stop = to < end ? to : end;
                s->at[s->pieces] = ram[e] + (from - base);
                s->size[s->pieces] = stop - from;
                s->keep[s->pieces] = spans[i].keep;
                s->pieces++;
                from = stop;
            }
            base = end;
        }
    }
}

/** The game's pieces of RAM; 0 if this build hasn't got it. */
static uint32_t pieces_of(int game, struct state *s){
    s->pieces = 0;
    uint8_t *ram[1] = {stock_buffer(game)};
    if(game == GAME_SMB1){
        uint32_t size[1] = {SMB1_STATE_SIZE};
        cut(s, ram, size, 1, SPANS(smb1_spans));
    }
    else if(MARIO_SAVES_SMB2){
        uint32_t size[1] = {SMB2_STATE_SIZE};
        cut(s, ram, size, 1, SPANS(smb2_spans));
    }
    return s->pieces;
}

/** The state buffer's valid flag (its last byte). */
static bool has_state(int game, const struct state *s){
    (void)game;
    uint32_t last = s->pieces - 1;
    return s->at[last][s->size[last] - 1] != 0;
}

static uint32_t fnv(uint32_t h, const uint8_t *p, uint32_t n){
    while(n--){
        h = (h ^ *p++) * 16777619u;
        if(!(n & 0x3ff)) kick();
    }
    return h;
}

static uint32_t state_hash(const struct state *s){
    uint32_t h = 2166136261u;
    for(uint32_t i = 0; i < s->pieces; i++){
        if(s->keep[i] != KEEP_NOTHING) h = fnv(h, s->at[i], s->size[i]);
    }
    return h;
}

static uint32_t header_check(const struct header *h){
    return fnv(2166136261u, (const uint8_t *)h, offsetof(struct header, check)) ^ 0x5a5a5a5a;
}

static uint32_t copy_at(int game, int k){
    return regions[game].at + k * regions[game].half;
}

static const struct header *header_of(int game, int k){
    return (const struct header *)(EXT_BASE + MARIO_SAVES + copy_at(game, k));
}

/** Copy k's header is whole and fits the game's state as it is laid out now. */
static bool copy_ok(int game, int k, const struct state *s){
    const struct header *h = header_of(game, k);
    if(h->magic != SAVE_MAGIC || h->check != header_check(h) || h->game != (uint32_t)game) return false;
    if(h->length > 2 * regions[game].half - k * regions[game].half || h->pieces != s->pieces) return false;
    // A big copy 0 runs over copy 1.
    if(k == 1 && copy_ok(game, 0, s) && header_of(game, 0)->length > regions[game].half) return false;
    return true;
}

/** The copies to try, newest first (-1: none). */
static void newest(int game, const struct state *s, int order[2]){
    bool ok0 = copy_ok(game, 0, s), ok1 = copy_ok(game, 1, s);
    order[0] = order[1] = -1;
    if(ok0 && ok1){
        bool first = header_of(game, 1)->seq > header_of(game, 0)->seq;
        order[0] = first;
        order[1] = !first;
    }
    else if(ok0 || ok1){
        order[0] = ok1;
    }
}

/* --- writing: an LZ4 packer that streams pages into the copy --- */

static uint8_t page[PAGE];
static uint32_t page_base, page_fill, out_left;   // page_base: flash offset of page[0]
static bool out_full;
// The packers' hash table (hash of 4 bytes -> position + 1).
static uint16_t table[0x400];

static void flush(void){
    kick();
    if(page_fill && !out_full) stock_mario_flash_program(0, page, page_base, page_fill);
    page_base += page_fill;
    page_fill = 0;
}

static void out(uint8_t b){
    if(!out_left){
        out_full = true;
        return;
    }
    out_left--;
    page[page_fill++] = b;
    // Programs stay within a flash page.
    if((page_base + page_fill) % PAGE == 0) flush();
}

static void out_length(uint32_t n){
    while(n >= 255){
        out(255);
        n -= 255;
    }
    out((uint8_t)n);
}

static void sequence(const uint8_t *lit, uint32_t lits, uint32_t offset, uint32_t match){
    uint32_t token = (lits < 15 ? lits : 15) << 4;
    if(match) token |= match - 4 < 15 ? match - 4 : 15;
    out((uint8_t)token);
    if(lits >= 15) out_length(lits - 15);
    while(lits--) out(*lit++);
    if(!match) return;
    out((uint8_t)offset);
    out((uint8_t)(offset >> 8));
    if(match - 4 >= 15) out_length(match - 4 - 15);
}

static uint32_t rd32(const uint8_t *p){
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint32_t hash4(const uint8_t *p){
    return (rd32(p) * 2654435761u) >> 22;
}

/** A match for src[i..] from the table (which then points at i); its length. */
static uint32_t find(const uint8_t *src, uint32_t n, uint32_t i, uint32_t *from){
    uint32_t h = hash4(src + i), cand = table[h];
    table[h] = (uint16_t)(i + 1);
    if(!cand || rd32(src + cand - 1) != rd32(src + i)) return 0;
    uint32_t len = 4, max = n - 5 - i;
    *from = cand - 1;
    while(len < max && src[*from + len] == src[i + len]) len++;
    return len;
}

/** One LZ4 block of src[0..n) (n < 64 KB), greedy with one step of lazy
 *  matching; returns its packed size. */
static uint32_t pack(const uint8_t *src, uint32_t n){
    uint32_t start = out_left, anchor = 0, i = 0;
    memset(table, 0, sizeof(table));
    // LZ4's rules: the last match starts 12 bytes before the end at the
    // latest and leaves the last 5 bytes as literals.
    while(n >= 13 && i + 12 < n && !out_full){
        kick_some();
        uint32_t from, len = find(src, n, i, &from);
        if(!len){
            i++;
            continue;
        }
        if(i + 13 < n){
            uint32_t from2, len2 = find(src, n, i + 1, &from2);
            if(len2 > len + 1){
                i++;
                from = from2;
                len = len2;
            }
        }
        sequence(src + anchor, i - anchor, i - from, len);
        i += len;
        anchor = i;
    }
    sequence(src + anchor, n - anchor, 0, 0);
    return start - out_left;
}

/*
 * SMB2's CHR RAM and FDS RAM: files its disk loaded, plus what the game drew
 * over them. Kept as: u8 n, n runs (u16 at, u16 length, u16 disk offset) to
 * copy from the disk, then LZ4 of the piece with those runs zeroed. The table
 * indexes every 64th disk position, so a run is found within 64 bytes and
 * then grown back over them.
 */
#define DISK_STEP 64
#define DISK_MIN 16
#define DISK_RUNS 12

static bool disk_ok(void){
    uint32_t d = (uint32_t)SMB2_DISK;
    return d >= 0x24000000 && d < 0x38000000;
}

static void out_u16(uint32_t v){
    out((uint8_t)v);
    out((uint8_t)(v >> 8));
}

static uint32_t find_runs(const uint8_t *src, uint32_t n, uint16_t runs[DISK_RUNS][3]){
    const uint8_t *disk = SMB2_DISK;
    uint32_t count = 0, lit = 0, p = 0, next = 0xffffffff;
    memset(table, 0, sizeof(table));
    for(uint32_t q = 0; q + 4 <= SMB2_DISK_SIZE; q += DISK_STEP) table[hash4(disk + q)] = (uint16_t)(q / DISK_STEP + 1);
    while(p + 4 <= n && count < DISK_RUNS){
        kick_some();
        uint32_t q = 0xffffffff;
        // The run goes on where the last one stopped, or the table knows p.
        if(next <= SMB2_DISK_SIZE - 4 && rd32(disk + next) == rd32(src + p)) q = next;
        else{
            uint32_t t = table[hash4(src + p)];
            if(t && rd32(disk + (t - 1) * DISK_STEP) == rd32(src + p)) q = (t - 1) * DISK_STEP;
        }
        if(q == 0xffffffff){
            p++;
            continue;
        }
        uint32_t p0 = p, a = p, b = q;
        while(a > lit && b > 0 && src[a - 1] == disk[b - 1]){
            a--;
            b--;
        }
        uint32_t len = p - a;
        while(p < n && q < SMB2_DISK_SIZE && src[p] == disk[q] && len < 0xffff){
            p++;
            q++;
            len++;
        }
        if(len < DISK_MIN){
            p = p0 + 1;
            continue;
        }
        runs[count][0] = (uint16_t)a;
        runs[count][1] = (uint16_t)len;
        runs[count][2] = (uint16_t)b;
        count++;
        lit = a + len;
        p = lit;
        next = b + len;
    }
    return count;
}

static uint32_t pack_disk(uint8_t *src, uint32_t n){
    const uint8_t *disk = SMB2_DISK;
    uint16_t runs[DISK_RUNS][3];   // on the stack: no RAM left for it
    uint32_t start = out_left, count = find_runs(src, n, runs);
    out((uint8_t)count);
    for(uint32_t i = 0; i < count; i++){
        out_u16(runs[i][0]);
        out_u16(runs[i][1]);
        out_u16(runs[i][2]);
        memset(src + runs[i][0], 0, runs[i][1]);
    }
    pack(src, n);
    // And back as it was: the runs are the disk's bytes.
    for(uint32_t i = 0; i < count; i++) memcpy(src + runs[i][0], disk + runs[i][2], runs[i][1]);
    return start - out_left;
}

static void unpack_disk(const uint8_t *src, uint32_t packed, uint8_t *dst, uint32_t size){
    const uint8_t *disk = SMB2_DISK;
    if(!packed) return;
    uint32_t count = src[0];
    const uint8_t *r = src + 1;
    uint32_t head = 1 + 6 * count;
    if(head > packed) return;
    lz4_block_unpack(src + head, packed - head, dst, size);
    for(uint32_t i = 0; i < count; i++, r += 6){
        uint32_t at = r[0] | (uint32_t)r[1] << 8, n = r[2] | (uint32_t)r[3] << 8, from = r[4] | (uint32_t)r[5] << 8;
        if(at + n <= size && from + n <= SMB2_DISK_SIZE) memcpy(dst + at, disk + from, n);
    }
}

/** Writes the state into `size` bytes from flash offset `addr`; false if it
 *  didn't fit or the flash refused. */
static bool write_copy(uint32_t addr, uint32_t size, int game, uint32_t seq, const struct state *s, uint32_t hash){
    for(uint32_t a = addr; a < addr + size; a += SECTOR){
        kick();
        if(stock_mario_flash_erase(0, a, 0)) return false;
    }
    struct header h;
    memset(&h, 0, sizeof(h));
    h.magic = SAVE_MAGIC;
    h.seq = seq;
    h.game = game;
    h.hash = hash;
    h.pieces = s->pieces;
    page_base = addr + HEADER;
    page_fill = 0;
    out_left = size - HEADER;
    out_full = false;
    for(uint32_t i = 0; i < s->pieces; i++){
        if(s->keep[i] == KEEP_LZ4) h.packed[i] = pack(s->at[i], s->size[i]);
        else if(s->keep[i] == KEEP_DISK) h.packed[i] = pack_disk(s->at[i], s->size[i]);
    }
    flush();
    if(out_full) return false;   // the copy stays without a header
    h.length = page_base - addr;
    h.check = header_check(&h);
    return stock_mario_flash_program(0, (const uint8_t *)&h, addr, HEADER) == 0;
}

/** The running game into its state buffer, as leaving its mode would. */
static void snapshot(void){
    if(*g_state_transition) return;
    uint16_t mode = *(volatile uint16_t *)gnw_mode_addr & 0xff7f;
    if(mode == GNW_MODE_SMB1){
        stock_mario_smb1_state_save(stock_buffer(GAME_SMB1), MARIO_NES);
    }
    else if(mode == GNW_MODE_SMB2){
        stock_mario_smb2_state_save(stock_buffer(GAME_SMB2), MARIO_NES, *g_nes_ram);
    }
}

/** Writes the games whose state changed (mario_saves_power_off's work). */
__attribute__((used, noinline)) static void save_all(void){
    if(MARIO_SAVES){
        snapshot();
        // What to write where, read while external flash is mapped.
        uint32_t hashes[GAMES], seqs[GAMES];
        int8_t target[GAMES];   // copy to write, -1: none
        bool any = false;
        for(int game = 0; game < GAMES; game++){
            struct state st;
            target[game] = -1;
            if(!pieces_of(game, &st) || !has_state(game, &st)) continue;
            if(game == GAME_SMB2 && !disk_ok()) continue;
            hashes[game] = state_hash(&st);
            int order[2];
            newest(game, &st, order);
            seqs[game] = 1;
            if(order[0] >= 0){
                const struct header *h = header_of(game, order[0]);
                if(h->hash == hashes[game]) continue;   // up to date
                seqs[game] = h->seq + 1;
                // The other copy; a big newest copy 0 leaves no other.
                target[game] = h->length > regions[game].half ? 0 : !order[0];
            }
            else{
                target[game] = 0;
            }
            any = true;
        }
        if(any){
            SCB_CleanInvalidateDCache();
            stock_mario_flash_write_prepare();
            // flash_status: stock's nvram writer also skips writing unless it's 0.
            if(*stock_mario_flash_status) target[GAME_SMB1] = target[GAME_SMB2] = -1;
            for(int game = 0; game < GAMES; game++){
                if(target[game] < 0) continue;
                struct state st;
                pieces_of(game, &st);
                uint32_t half = regions[game].half;
                uint32_t addr = MARIO_SAVES + copy_at(game, target[game]);
                if(!write_copy(addr, half, game, seqs[game], &st, hashes[game])){
                    // Too big for one half: one copy over both.
                    write_copy(MARIO_SAVES + copy_at(game, 0), 2 * half, game, seqs[game], &st, hashes[game]);
                }
            }
            stock_mario_flash_enable_memory_mapped(0, 0xa5);
            SCB_InvalidateDCache_by_Addr((void *)(EXT_BASE + MARIO_SAVES), SAVES_SIZE);
        }
    }
}

/*
 * Stock's stack is 1 KB (0x20010f30-0x20011330, stock data right below), and
 * saving takes about 800 B of it on top of power_off_handler's: interrupts on
 * hardware then ran into stock's data (the flash driver's state among it),
 * and the unit rebooted instead of sleeping. So saving runs on its own stack.
 */
#define SAVE_STACK_SIZE 0x600
__attribute__((used, aligned(8))) static uint8_t save_stack[SAVE_STACK_SIZE];

/** In place of power_off_handler's nvram_commit(). */
__attribute__((naked)) void mario_saves_power_off(void){
    __asm volatile(
        "push {r4, lr}\n"
        "mov r4, sp\n"
        "movw r0, #:lower16:(save_stack + %c0)\n"
        "movt r0, #:upper16:(save_stack + %c0)\n"
        "mov sp, r0\n"
        "bl save_all\n"
        "mov sp, r4\n"
        "pop {r4, lr}\n"
        "b.w stock_mario_nvram_commit\n"
        :: "i"(SAVE_STACK_SIZE));
}

/* --- reading --- */

static bool unpack_copy(int game, int k, const struct state *s){
    const struct header *h = header_of(game, k);
    const uint8_t *src = (const uint8_t *)h + HEADER;
    for(uint32_t i = 0; i < s->pieces; i++){
        kick();
        if(s->keep[i] == KEEP_LZ4) lz4_block_unpack(src, h->packed[i], s->at[i], s->size[i]);
        else if(s->keep[i] == KEEP_DISK) unpack_disk(src, h->packed[i], s->at[i], s->size[i]);
        else memset(s->at[i], 0, s->size[i]);
        src += h->packed[i];
    }
    return state_hash(s) == h->hash;
}

/** SMB2's disk, as its load inflates and patches it (the restore path
 *  doesn't). The packed length is open: inflate stops at its last block. */
static bool smb2_disk_load(void){
    if(!disk_ok()) return false;
    kick();
    memcpy_inflate(SMB2_DISK, SMB2_DISK_PACKED, 0x10000);
    stock_mario_smb2_disk_patch(SMB2_DISK);
    return true;
}

/*
 * What a copy leaves out (the render caches) comes back as zeros, and the
 * paused picture a resumed game shows is drawn from them: only its sprites
 * showed. So once a game restored from flash is loaded, it runs one frame,
 * which fills the caches, and gets its state back over them: the same game,
 * with the next frame's picture. A bit per game: restored, caches empty.
 */
static uint8_t blank;

static bool take_blank(int game){
    bool b = blank >> game & 1;
    blank &= ~(1u << game);
    return b;
}

// The statebuf's line records (nes+0x5070, at 0x2940: see smb1_spans).
#define STATE_LINES 0x2940
#define NES_LINES 0x5070
#define LINES_SIZE 0x2200

/** Replaces main_loop_tick's SMB1 load "bl smb1_rom_patch" after the restore. */
void mario_smb1_resumed(uint8_t *nes){
    stock_mario_smb1_rom_patch(nes);
    if(!take_blank(GAME_SMB1)) return;
    uint8_t *sb = stock_buffer(GAME_SMB1);
    stock_mario_nes_run_frame(MARIO_NES_FRAME);
    memcpy(sb + STATE_LINES, nes + NES_LINES, LINES_SIZE);
    stock_mario_smb1_state_restore(nes, 0, sb);
    stock_mario_smb1_rom_patch(nes);
}

/** Replaces main_loop_tick's SMB2 load "bl smb2_state_restore". */
void mario_smb2_restore(uint8_t *nes, uint8_t *ram, uint8_t *sb){
    stock_mario_smb2_state_restore(nes, ram, sb);
    if(!take_blank(GAME_SMB2) || !sb[SMB2_STATE_SIZE - 1]) return;
    stock_mario_nes_run_frame(MARIO_NES_FRAME);
    memcpy(sb + STATE_LINES, nes + NES_LINES, LINES_SIZE);
    stock_mario_smb2_state_restore(nes, ram, sb);
}

__attribute__((used, noinline)) static void restore_all(void){
    static bool done;
    if(done) return;
    done = true;
    if(!MARIO_SAVES) return;
    for(int game = 0; game < GAMES; game++){
        struct state s;
        if(!pieces_of(game, &s) || has_state(game, &s)) continue;
        int order[2];
        newest(game, &s, order);
        if(order[0] < 0) continue;
        if(game == GAME_SMB2 && !smb2_disk_load()) continue;
        bool ok = false;
        for(int k = 0; k < 2 && !ok && order[k] >= 0; k++) ok = unpack_copy(game, order[k], &s);
        if(!ok){
            // Nothing that unpacked to what was saved: no state rather than a broken one.
            s.at[s.pieces - 1][s.size[s.pieces - 1] - 1] = 0;
            continue;
        }
        blank |= 1u << game;
    }
}

/** Brings back the games restored from flash, once (read_buttons() calls
 *  it every frame). On the save stack too: inflating SMB2's disk goes deep. */
__attribute__((naked)) void mario_saves_restore(void){
    __asm volatile(
        "push {r4, lr}\n"
        "mov r4, sp\n"
        "movw r0, #:lower16:(save_stack + %c0)\n"
        "movt r0, #:upper16:(save_stack + %c0)\n"
        "mov sp, r0\n"
        "bl restore_all\n"
        "mov sp, r4\n"
        "pop {r4, pc}\n"
        :: "i"(SAVE_STACK_SIZE));
}

#endif
