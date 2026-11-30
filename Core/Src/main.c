#include "main.h"
#include "model.h"
#include "stock_firmware.h"
#include <inttypes.h>
#include "cmsis_gcc.h"
#include <assert.h>
#include "gw_linker.h"
#include "stm32h7xx_hal.h"
#include "LzmaDec.h"
#include <string.h>
#if MARIO_SAVE_STATES
#include "saves_mario.h"
#endif

#define MSP_ADDRESS 0x08000000

#define BANK_1_STACK_2_ADDRESS 0x08020000
#define BANK_2_ADDRESS 0x08100000
#define SD_BOOTLOADER_ADDRESS 0x08032000

// Other software (like retro-go) should set this value
#define BOOTLOADER_MAGIC 0x544F4F42  // "BOOT"

// Intended for internal-use only; bypasses other checks
#define BOOTLOADER_MAGIC_FORCE 0x45435246  // "FRCE"

#define BOOTLOADER_MAGIC_ADDRESS ((uint32_t *)0x2001FFF8)
#define BOOTLOADER_JUMP_ADDRESS ((uint32_t **)0x2001FFFC)

// The RTC backup registers (HAL's RTC_BKP_DRn) are TAMP->BKPnR on the H7B0.
// They survive resets and power-off (standby). Stock uses none; README.md
// (Protocols) lists who uses which.
// BOOTLOADER_MAGIC here (retro-go-sd sets it) boots the dual-boot target.
#define DUAL_BOOT_REG (TAMP->BKP0R)

#if GNW_AMALGAM
// The firmware the amalgam boots: Zelda if it holds AMALGAM_BOOT_ZELDA, else
// Mario.
#define AMALGAM_BOOT_REG (TAMP->BKP31R)
#define AMALGAM_BOOT_ZELDA 0x444C455A  // "ZELD"

// Zelda's relocated vector table (STM32H7B0VBTx_FLASH_amalgam.ld).
extern uint32_t __zelda_vector_table__[];
#endif

static void  __attribute__((naked)) start_app(void (* const pc)(void), uint32_t sp) {
    __asm("           \n\
          msr msp, r1 /* load r1 into MSP */\n\
          bx r0       /* branch to the address at r0 */\n\
    ");
}

static inline void set_bootloader(uint32_t address){
    *BOOTLOADER_MAGIC_ADDRESS = BOOTLOADER_MAGIC_FORCE;
    *BOOTLOADER_JUMP_ADDRESS = (uint32_t *)address;
}

/*Light sanity checks on what a good stack-pointer and program counter look like */
static inline bool is_valid(uint32_t pc, uint32_t sp){
    return ((sp >> 24) == 0x20 ) && ((pc >> 24) == 0x08);
}

/**
 * Executed on boot; will jump to a non-default program if:
 *     1. the value at `BOOTLOADER_MAGIC_ADDRESS` is `BOOTLOADER_MAGIC`
 *     2. the value at `BOOTLOADER_JUMP_ADDRESS` is the beginning of
 *        the firmware to execute.
 * So to run that app, set those values and execute a reset.
 */
void bootloader(){
    if(*BOOTLOADER_MAGIC_ADDRESS == BOOTLOADER_MAGIC_FORCE) {
        *BOOTLOADER_MAGIC_ADDRESS = 0;
        uint32_t sp = (*BOOTLOADER_JUMP_ADDRESS)[0];
        uint32_t pc = (*BOOTLOADER_JUMP_ADDRESS)[1];
        if (!is_valid(pc, sp)) goto start_ofw;
        start_app((void (* const)(void)) pc, (uint32_t) sp);
    }

    HAL_Init();

    HAL_PWR_EnableBkUpAccess();
    __HAL_RCC_RTC_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();

    GPIO_InitTypeDef GPIO_InitStruct = {0};
    GPIO_InitStruct.Pin = BTN_GAME_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull = GPIO_PULLUP;  // Button connects to GND.
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;

    HAL_GPIO_Init(BTN_GAME_GPIO_Port, &GPIO_InitStruct);

    if(HAL_GPIO_ReadPin(BTN_GAME_GPIO_Port, BTN_GAME_Pin) == GPIO_PIN_RESET) {
        // If GAME is pressed: reset all triggers that might cause us to dual-boot.
        *BOOTLOADER_MAGIC_ADDRESS = 0;
        DUAL_BOOT_REG = 0;
#if GNW_AMALGAM
        // And boot Mario, in case Zelda doesn't start.
        AMALGAM_BOOT_REG = 0;
#endif
    }

    if(*BOOTLOADER_MAGIC_ADDRESS == BOOTLOADER_MAGIC) {
        *BOOTLOADER_MAGIC_ADDRESS = 0;
        uint32_t sp = (*BOOTLOADER_JUMP_ADDRESS)[0];
        uint32_t pc = (*BOOTLOADER_JUMP_ADDRESS)[1];
        if (!is_valid(pc, sp)) goto start_ofw;
        start_app((void (* const)(void)) pc, (uint32_t) sp);
    }


    if(DUAL_BOOT_REG == BOOTLOADER_MAGIC){
#if SD_BOOTLOADER
        uint32_t sp = *((uint32_t*)SD_BOOTLOADER_ADDRESS);
        uint32_t pc = *((uint32_t*)SD_BOOTLOADER_ADDRESS + 1);
#else
        uint32_t sp = *((uint32_t*)BANK_2_ADDRESS);
        uint32_t pc = *((uint32_t*)BANK_2_ADDRESS + 1);
#endif

        if (!is_valid(pc, sp)) goto start_ofw;
        start_app((void (* const)(void)) pc, (uint32_t) sp);
    }

start_ofw:
#if GNW_AMALGAM
    if(AMALGAM_BOOT_REG == AMALGAM_BOOT_ZELDA){
        uint32_t *vt = __zelda_vector_table__;
        if(is_valid(vt[1], vt[0])){
            // Zelda's SystemInit no longer sets VTOR (patches/zelda.py).
            SCB->VTOR = (uint32_t)vt;
            start_app((void (* const)(void)) vt[1], vt[0]);
        }
    }
#endif
    start_app(MODEL_SELECT(stock_mario_Reset_Handler, stock_zelda_Reset_Handler), *(uint32_t *) MSP_ADDRESS);
    while(1);
}


static uint32_t *dual_boot_target(){
#if SD_BOOTLOADER
    return (uint32_t *)SD_BOOTLOADER_ADDRESS;
#else
    return (uint32_t *)BANK_2_ADDRESS;
#endif
}

bool dual_boot_target_valid(){
    uint32_t *target_address = dual_boot_target();
    return is_valid(target_address[1], target_address[0]);
}

void launch_dual_boot(){
    if(dual_boot_target_valid()){
        set_bootloader((uint32_t)dual_boot_target());
        NVIC_SystemReset();
    }
}

#if GNW_AMALGAM
void game_select_switch(){
    // Reset into the other firmware.
    PWR->CR1 |= PWR_CR1_DBP;
    while(!(PWR->CR1 & PWR_CR1_DBP));
    uint32_t boot = RUNNING_MARIO() ? AMALGAM_BOOT_ZELDA : 0;
    AMALGAM_BOOT_REG = boot;
    // The write is buffered on its way to the backup domain, and a reset
    // right after it dropped it about a third of the time on hardware (the
    // same firmware booted again). Wait until it reads back.
    while(AMALGAM_BOOT_REG != boot);
    NVIC_SystemReset();
}
#endif

gamepad_t read_buttons() {
#if MARIO_SAVE_STATES
    // Before the first game loads: the states an empty battery lost.
    mario_saves_restore();
#endif
    gamepad_t gamepad = MODEL_SELECT(stock_mario_read_buttons, stock_zelda_read_buttons)();

#if TRIPLE_BOOT
    if((gamepad & GAMEPAD_RIGHT) && (gamepad & GAMEPAD_GAME)){
        set_bootloader(BANK_1_STACK_2_ADDRESS);
        NVIC_SystemReset();
    }
#endif

#if CLOCK_ONLY
    if(gamepad & GAMEPAD_GAME){
#else
    if((gamepad & GAMEPAD_LEFT) && (gamepad & GAMEPAD_GAME)){
#endif
        launch_dual_boot();
    }

#if ENABLE_SMB1_GRAPHIC_MODS
    if(RUNNING_MARIO()){
        smb1_graphics_buttons(gamepad);
    }
#endif

    return gamepad;
}


// lc=0, lp=0, pb=2 ((pb * 5 + lp) * 9 + lc = 0x5a), 16 KB dictionary; must
// match lzma_compress() in patches/compression.py.
const uint8_t LZMA_PROP_DATA[5] = {0x5a, 0x00, 0x40, 0x00, 0x00};
static void *SzAlloc(ISzAllocPtr p, size_t size) {
    void* res = p->Mem;
    return res;
}

static void SzFree(ISzAllocPtr p, void *address) {
}

const ISzAlloc g_Alloc = { SzAlloc, SzFree };

/**
 * Dropin replacement for memcpy for loading compressed assets.
 * @param n Compressed data length. Can be larger than necessary.
 */
void *memcpy_inflate(uint8_t *dst, const uint8_t *src, size_t n){
    ISzAlloc allocs = {
        .Alloc=SzAlloc,
        .Free=SzFree,
        .Mem=MODEL_SELECT(mario_lzma_heap, zelda_lzma_heap),
    };

    ELzmaStatus status;
    size_t dst_len = 393216;
    LzmaDecode(dst, &dst_len, src, &n, LZMA_PROP_DATA, 5, LZMA_FINISH_ANY, &status, &allocs);
    return dst;
}

#define SLEEP_IMAGE_PIXELS (320 * 240)

/**
 * Replaces the stock GIF decoder for the sleep images (Zelda: backdrops).
 *
 * src is a 256-entry RGB565 palette followed by the LZMA-compressed 8-bit
 * pixel indices. The indices are inflated into the back half of the RGB565
 * dst frame and expanded front-to-back; pixel i's write ends at byte 2i+1,
 * before index i+1 at byte SLEEP_IMAGE_PIXELS+i+1, so no unread index is
 * clobbered.
 *
 * @return 0 (stock decoder's success status).
 */
uint8_t sleep_image_inflate(const uint8_t *src, uint16_t *dst){
    const uint16_t *palette = (const uint16_t *)src;
    uint8_t *indices = (uint8_t *)dst + SLEEP_IMAGE_PIXELS;

    memcpy_inflate(indices, src + 256 * sizeof(uint16_t), SLEEP_IMAGE_PIXELS);
    for(uint32_t i = 0; i < SLEEP_IMAGE_PIXELS; i++){
        dst[i] = palette[indices[i]];
    }
    return 0;
}

/**
 * This gets hooked into the rwdata/bss init table.
 */
int32_t *rwdata_inflate(int32_t *table){
    uint8_t *data = (uint8_t *)table + table[0];
    int32_t len = table[1];
    uint8_t *ram = (uint8_t *) table[2];
    memcpy_inflate(ram, data, len);
    return table + 3;
}


/**
 * This gets hooked into the rwdata/bss init table.
 */
int32_t *bss_rwdata_init(int32_t *table){
    /* Copy init values from text to data */
    uint32_t *init_values_ptr = MODEL_RAM(_sidata);
    uint32_t *data_ptr = MODEL_RAM(_sdata);
    uint32_t *data_end = MODEL_RAM(_edata);

    if (init_values_ptr != data_ptr) {
        for (; data_ptr < data_end;) {
            *data_ptr++ = *init_values_ptr++;
        }
    }

    /* Clear the zero segment */
    uint32_t *bss_end = MODEL_RAM(_ebss);
    for (uint32_t *bss_ptr = MODEL_RAM(_sbss); bss_ptr < bss_end;) {
        *bss_ptr++ = 0;
    }
    return table;
}


void NMI_Handler(void) {
    __BKPT(0);
}

void HardFault_Handler(void) {
    __BKPT(0);
}
