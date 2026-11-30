#pragma once

/**
 * Stock functions are absolute symbols: the build turns every function in
 * tools/re/mario.syms into stock_mario_<name> (build/stock_symbols.s), so every
 * use is an ELF relocation the patcher can follow when it relocates stock code.
 * Declare a prototype here to call one.
 */
void stock_mario_Reset_Handler(void);

gamepad_t stock_mario_read_buttons(void);

// main's boot path (see mario_reset_boot).
void stock_mario_power_on_init(void);
void stock_mario_power_off_enter(void);
uint32_t stock_mario_read_pc8_with_pullup(void);
uint32_t stock_mario_battery_critical_check(void);
// g_state+2: picks the pins battery_critical_check and the button scan read.
static volatile uint8_t * const stock_mario_board_variant = (volatile uint8_t *)0x20001036;


/**
 * Returns `true` if USB power is connected, `false` otherwise.
 */
bool stock_mario_is_usb_connected(void);

/**
 * Put system to sleep.
 */
void stock_mario_sleep(void);

/**
 * Address for checking to see if we are in {Clock, BALL, SMB1, SMB2}.
 * See `get_gnw_mode()`
 */
static volatile uint8_t * const gnw_mode_addr = 0x20001044;

/**
 * Defined in mario.c (the patcher looks it up by name and overrides it).
 */
extern const uint8_t * const SMB1_ROM;

#define SMB1_CLOCK_WORKING 0x24000000
static uint8_t * const smb1_clock_working = SMB1_CLOCK_WORKING;
static uint8_t * const smb1_clock_graphics_working = SMB1_CLOCK_WORKING + 0x8000;


static volatile uint8_t * const ui_draw_status_addr = 0x20010694;

/**
 * Function that loads the SMB1 rom into memory and prepares all the sprite
 * data.
 */
uint8_t *stock_mario_prepare_clock_rom(uint8_t *src, size_t len);

/*******************************************************************************
 * Game-select / settings overlay UI.
 * See tools/re/mario.syms for the full map of this subsystem.
 ******************************************************************************/

/**
 * A dirty rectangle in the overlay renderer's rect array.
 */
typedef struct {
    uint16_t x, y, w, h;
} ui_rect_t;

/**
 * Value under the game-select cursor. Stock values are gnw_mode values:
 * 0x10 (SMB1), 0x20 (SMB2), 0x08 (BALL).
 */
static volatile uint16_t * const ui_game_select_choice = 0x20010698;

/**
 * gnw_mode at the time the overlay was opened.
 */
static volatile uint16_t * const ui_mode_on_open = 0x20010696;

/**
 * Bit 5 toggles the cursor blink; reset to 0 whenever the cursor moves.
 */
static volatile uint8_t * const ui_blink_counter = 0x200106a0;

/**
 * Handles a button press while the game-select overlay is open.
 * Only acts when exactly one button is newly pressed (held == pressed).
 */
void stock_mario_game_select_handle_input(gamepad_t held, gamepad_t pressed);

/**
 * Returns a pointer to a 16x16 4bpp UI tile.
 * idx < 0x30: RAM font glyph; else iconset tile (idx - 0x30).
 */
const uint8_t *stock_mario_ui_tile_ptr(uint8_t idx);

/**
 * Draws an opaque 16x16 UI tile (palette 0xF0-0xFF) into the 320-wide framebuffer.
 */
void stock_mario_ui_draw_tile16(uint8_t *dst, const uint8_t *tile);

/**
 * Opaque blit of a w*h region of the 256px-wide 4bpp iconset into the framebuffer.
 * Each pixel is written as (nibble | pal << 4).
 */
void stock_mario_ui_blit_4bpp(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint8_t pal);

void stock_mario_ui_set_dirty_rect(ui_rect_t *rect, uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/**
 * Filled rectangle: interior is `color`, 1px border is `color | 1`.
 */
void stock_mario_ui_draw_panel(uint8_t *dst, uint32_t w, uint32_t h, uint8_t color);

/**
 * Draws `n` UI tiles (byte indices, see stock_mario_ui_tile_ptr) left to right.
 */
void stock_mario_ui_draw_tile_string(uint8_t *dst, const uint8_t *tiles, uint32_t n);

/**
 * Closes the overlay and saves brightness and volume to nvram.
 */
void stock_mario_ui_close_overlay_save_settings(void);

/**
 * Clock settings overlay: the row cursor (0 volume, 1 brightness, 2 SET TIME)
 * and nonzero while editing the time.
 */
static volatile uint8_t * const ui_settings_cursor = 0x200106b0;
static volatile uint8_t * const ui_settings_editing_time = 0x200106b2;

/**
 * nvram_set only marks the record dirty if the value changed; it's saved later.
 * Id 5 is never read or written by stock (its default is 0) and holds our
 * TICK setting in bit 0.
 */
uint32_t stock_mario_nvram_get(uint32_t id);
void stock_mario_nvram_set(uint32_t id, uint32_t value);
#define MARIO_NVRAM_TICK 5

/**
 * (nes_ram): once a second on the clock, queues SMB1's noise sfx 4 ($FD) and 3
 * more 5 frames apart.
 */
void stock_mario_clock_tick_sound(uint8_t *nes_ram);

/*******************************************************************************
 * Saving SMB1's and SMB2's states (saves_mario.c). See tools/re/mario.syms.
 ******************************************************************************/

/** The NES context, and what main_loop_tick passes nes_run_frame (0x300 below it). */
#define MARIO_NES ((uint8_t *)0x20001580)
#define MARIO_NES_FRAME ((uint8_t *)0x20001280)
#define MARIO_G_STATE ((uint8_t *)0x20001034)
/** g_state+9: 0 while no mode switch or reload is going on. */
static volatile uint8_t * const g_state_transition = (uint8_t *)0x2000103d;
/** g_state+0x60: the NES core's work RAM (SMB2's FDS RAM at +0x12d40). */
static uint8_t * volatile * const g_nes_ram = (uint8_t * volatile *)0x20001094;
/** flash_write_prepare's result: 0 if the flash can be written. */
static volatile uint32_t * const stock_mario_flash_status = (uint32_t *)0x20010e0c;

void stock_mario_smb1_state_save(uint8_t *statebuf, uint8_t *nes);
void stock_mario_smb2_state_save(uint8_t *statebuf, uint8_t *nes, uint8_t *ram);
void stock_mario_smb1_state_restore(uint8_t *nes, uint8_t *ram, uint8_t *statebuf);
void stock_mario_smb2_state_restore(uint8_t *nes, uint8_t *ram, uint8_t *statebuf);
void stock_mario_smb1_rom_patch(uint8_t *nes);
void stock_mario_smb2_disk_patch(uint8_t *disk);
void stock_mario_nes_run_frame(uint8_t *frame);   // MARIO_NES_FRAME
void stock_mario_nvram_commit(void);
/** External flash (dev 0): before erasing or programming, memory-mapped reads go off. */
void stock_mario_flash_write_prepare(void);
int32_t stock_mario_flash_erase(uint32_t dev, uint32_t addr, uint32_t type);
int32_t stock_mario_flash_program(uint32_t dev, const uint8_t *buf, uint32_t addr, uint32_t len);
int32_t stock_mario_flash_enable_memory_mapped(uint32_t dev, uint32_t arg);
