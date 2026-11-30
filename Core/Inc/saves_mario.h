#pragma once
#include <stdint.h>

/* --save-states (saves_mario.c): SMB1's and SMB2's states in external flash. */

/** Brings back the states an empty battery lost, once; call every frame. */
void mario_saves_restore(void);
/** In place of power_off_handler's nvram_commit() (the patcher's hook). */
void mario_saves_power_off(void);
/** In place of the SMB1 load's smb1_rom_patch(nes) after its restore. */
void mario_smb1_resumed(uint8_t *nes);
/** In place of the SMB2 load's smb2_state_restore(nes, ram, statebuf). */
void mario_smb2_restore(uint8_t *nes, uint8_t *ram, uint8_t *statebuf);
