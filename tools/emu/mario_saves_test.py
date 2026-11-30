#!/usr/bin/env python3
"""--save-states (Core/Src/saves_mario.c) in GWemu: SMB1's and SMB2's states
survive an empty battery.

Unit 1 plays SMB1, then SMB2 (so both have a suspended state), and switches
off with the power button: each game gets a copy in external flash. GWemu maps
the flash image file shared, so the test reads the copies from it once the
saves are done (at stock's nvram_commit, which runs after them).
Unit 2 boots from those copies (an empty battery: no state in RAM): both
states come back (less the line records the copies leave out, as zeros), and
SMB1, once loaded, has its line records again (the frame saves_mario.c runs).
It plays SMB1 on and switches off, which writes only SMB1's other copy.
Unit 3 boots with SMB1's newest copy spoilt: the older one comes back.

GWemu has no watchdog, so this can't catch a refresh outside stock's window
(saves_mario.c's kick()); that needs hardware.

Needs a GWemu that keeps stock's quad page program (0x38) on its default
64 MB chip, whose own program opcode is 0x3E: in hw/misc/gnw_h7b0_ospi.c,
the data-phase check also accepts `s->pending_instr == 0x38`.

Usage (a build with --save-states):
    make PATCH_PARAMS="--device=mario --save-states"
    python tools/emu/mario_saves_test.py --gwemu-bin /path/to/qemu-system-arm
"""

import argparse
import struct
import sys
import time
from pathlib import Path

from emu_driver import REPO, Driver, check, make_bank2, make_profile
from gwprov.gwemu_manager import instances, start_instance, stop_instance
from mario_menu_test import (
    READ_BUTTONS_RETURN,
    STATE_TRANSITION,
    UI_GAME_SELECT_CHOICE,
    UI_STATE,
)

# saves_mario.c's layout (the area's offset: MARIO_SAVES, which the patcher
# fills in).
SAVES_SIZE = 0x6000
COPIES = {0: (0x0000, 0x1000), 1: (0x2000, 0x4000)}  # each game's two copies
MAGIC = 0x3456534D  # "MSV4"
HEADER_PACKED = 24  # offset of the first piece's packed size in a header
HEADER_SIZE = 68
G_STATE = 0x2000_1034
NES = 0x2000_1580
NVRAM_COMMIT = 0x0800_4A60  # power_off_handler calls it after the saves
SMB1, SMB2 = 0x10, 0x20  # game-select choices
GAMES = [SMB1, SMB2]
STATE_SIZE = [0x5609, 0xF5E9]
# What the copies leave out (restored as zeros): the line records.
SKIPPED = (0x2940, 0x4B40)


def idle(d):
    return d.read8(STATE_TRANSITION) == 0 and d.read8(UI_STATE) == 0


def pick(d, choice):
    d.press_until("GAME", lambda: d.read8(UI_STATE) != 0, "the overlay")
    d.wait_until(lambda: d.read8(UI_STATE) == 5, "the game-select menu")
    for _ in range(6):
        before = d.read16(UI_GAME_SELECT_CHOICE)
        if before == choice:
            break
        d.press_until(
            "DOWN", lambda: d.read16(UI_GAME_SELECT_CHOICE) != before, "the cursor"
        )
    d.tap("A", settle=10)
    d.wait_until(lambda: idle(d), "the switch", max_frames=1200)


def play(d, choice, frames=600):
    pick(d, choice)
    d.frames("", 300)
    for _ in range(3):
        d.tap("START", settle=60)
        d.tap("A", settle=30)
    for _ in range(8):
        d.frames("RIGHT", 30)
    d.frames("", frames)


def state(d, game):
    buf = struct.unpack("<I", bytes(d.read(G_STATE + (0x68, 0x6C)[game], 4)))[0]
    return bytes(d.read(buf, STATE_SIZE[game]))


def as_restored(s):
    a, b = SKIPPED
    return s[:a] + bytes(b - a) + s[b:]


def copies(image):
    """{game: [(seq, offset), ...] newest first} of the copies with a header."""
    out = {}
    for game, offsets in COPIES.items():
        for o in offsets:
            magic, seq, g = struct.unpack_from("<3I", image, o)
            if magic == MAGIC and g == game:
                out.setdefault(game, []).append((seq, o))
    return {g: sorted(c, reverse=True) for g, c in out.items()}


def saves_offset(build):
    """MARIO_SAVES as the patcher filled it in: the area's flash offset."""
    from elftools.elf.elffile import ELFFile

    with open(build / "gw_patch.elf", "rb") as f:
        symbol = (
            ELFFile(f)
            .get_section_by_name(".symtab")
            .get_symbol_by_name("MARIO_SAVES")[0]
        )
    at = symbol["st_value"] - 0x0800_0000
    return struct.unpack_from(
        "<I", (build / "internal_flash_patched.bin").read_bytes(), at
    )[0]


def power_off(d, flash_file, o):
    """Switch off; the saves area once the saves are done."""
    d.dbg.clear_bp(d.poll_pc)
    d.dbg.bp(NVRAM_COMMIT)
    d.dbg.resume()
    time.sleep(0.2)
    d.dbg.key_event("POWER", True)
    time.sleep(0.3)
    d.dbg.key_event("POWER", False)
    stopped = d.dbg.wait_stopped(60).get("stopped")
    if not stopped:
        d.dbg.halt()
    d.dbg.clear_bp(NVRAM_COMMIT)
    area = flash_file.read_bytes()[o : o + SAVES_SIZE]
    return check(stopped, "power-off reached nvram_commit"), area


def to_clock(d):
    d.frames("", 30)
    d.tap("TIME", settle=30)  # Leave the first-boot "PRESS TIME" screen.
    d.wait_until(lambda: idle(d), "the clock")


def unit1(d, flash_file, o):
    to_clock(d)
    play(d, SMB1)
    play(d, SMB2)
    ok, area = power_off(d, flash_file, o)
    want = [state(d, 0), state(d, 1)]  # SMB2 was running: saved as leaving it would
    found = copies(area)
    for game in (0, 1):
        ok &= check(len(found.get(game, [])) == 1, f"game {game}: one copy written")
    return ok, area, want


def restored(d, want, label):
    to_clock(d)
    d.frames("", 60)
    ok = True
    for game in (0, 1):
        ok &= check(
            state(d, game) == as_restored(want[game]),
            f"{label}: game {game}'s state is back",
        )
    return ok


def unit2(d, flash_file, want, o):
    ok = restored(d, want, "empty battery")
    pick(d, SMB1)
    d.frames("", 60)
    d.shot("smb1_after_empty_battery")
    records = bytes(d.read(NES + 0x5070, 0x2200))
    ok &= check(
        any(records), "SMB1 loaded: its line records are back (the paused picture)"
    )
    d.tap("A", settle=60)
    for _ in range(6):
        d.frames("RIGHT", 30)
    d.frames("", 200)
    good, area = power_off(d, flash_file, o)
    ok &= good
    found = copies(area)
    ok &= check(len(found.get(0, [])) == 2, "SMB1: both copies after the 2nd power-off")
    ok &= check(len(found.get(1, [])) == 1, "SMB2: not written again")
    return ok, area, found


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--gwemu-bin", required=True, type=Path)
    parser.add_argument("--work-dir", type=Path, default=REPO / "build/emu")
    parser.add_argument("--build", type=Path, default=REPO / "build")
    args = parser.parse_args()
    work = args.work_dir.resolve()
    out = work / "saves"
    out.mkdir(parents=True, exist_ok=True)
    b = args.build.resolve()
    ext = (b / "external_flash_patched.bin").read_bytes().ljust(0x10_0000, b"\xff")
    bank2 = work / "mario_saves_bank2.bin"
    make_bank2(bank2, "erased")
    o = saves_offset(b)
    print(f"States at 0x{o:X}")
    ok = True
    area = want = found = None
    for unit in (1, 2, 3):
        profile = work / f"mario-saves-profile{unit}"
        image = work / f"mario_saves_ext{unit}.bin"
        if unit > 1:
            saves = bytearray(area)
            if unit == 3:
                # Spoil SMB1's newest copy (its first packed byte): the older comes back.
                saves[found[0][0][1] + HEADER_SIZE] ^= 0xFF
            ext = ext[:o] + bytes(saves) + ext[o + SAVES_SIZE :]
        image.write_bytes(ext)
        make_profile(profile, bank2, b / "internal_flash_patched.bin", image)
        flash_file = next(
            (f for f in (profile / "extflash.bin", image) if f.exists()), image
        )
        start_instance(
            str(profile), headless=True, gwemu_bin=str(args.gwemu_bin.resolve())
        )
        pid = next(r["pid"] for r in instances() if r["profile"] == str(profile))
        try:
            time.sleep(3)
            d = Driver(pid, out, READ_BUTTONS_RETURN)
            if unit == 1:
                good, area, want = unit1(d, flash_file, o)
            elif unit == 2:
                good, area, found = unit2(d, flash_file, want, o)
            else:
                good = restored(d, want, "broken newest copy")
            ok &= good
        finally:
            stop_instance(pid=pid)
    print("PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
