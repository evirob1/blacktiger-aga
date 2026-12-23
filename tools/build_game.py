"""Build the Black Tiger AGA game disk from your own MAME ROM set.

usage:  python tools/build_game.py [--roms roms/blktiger.zip]
Output: build/blacktiger.adf (60 Hz; --pal for 50 Hz)

Needs Python 3 and vasmm68k_mot (on the PATH, or VASM=path); for sound also
numpy, gcc and git (without them the disk is silent).
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import build  # noqa: E402  (vasm helper)
import toolpaths  # noqa: E402
import convert_game  # noqa: E402
import mkadf  # noqa: E402
from z80 import codemap, translate  # noqa: E402
import bt_rom  # noqa: E402
import lzpack  # noqa: E402

PACKED = ["z80banks", "bgtiles", "chars", "sprites"]   # unpacked at boot


def payload_sizes(data):
    """The sizes at the payload's start (src/amiga_main.s): BSS, chip areas A
    and B, the sound data, the effects, the effects without the optional
    ones, the end of the BSS. (Not from vasm's listing: its format is not
    the same in every version.)"""
    if data[4:8] != b"BTGR":
        raise SystemExit("the assembled game has no size table at its start (src/amiga_main.s)")
    return [int.from_bytes(data[8 + 4 * i:12 + 4 * i], "big") for i in range(7)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--roms", default=os.path.join(ROOT, "roms", "blktiger.zip"))
    ap.add_argument("--pal", action="store_true",
                    help="50 Hz display (default: 60 Hz like the arcade, NTSC timing)")
    a = ap.parse_args()
    a.roms = os.path.abspath(a.roms)
    os.environ["BT_ROMS"] = a.roms          # (for the sound tools, processes of their own)
    out = os.path.join(ROOT, "build", "game")
    os.makedirs(out, exist_ok=True)

    sys.argv = ["convert_game", a.roms, out]
    convert_game.main()
    for name in PACKED:
        data = open(os.path.join(out, name + ".bin"), "rb").read()
        packed = lzpack.pack(data)
        open(os.path.join(out, name + ".lz"), "wb").write(packed)
        print("%s: %d -> %d bytes" % (name, len(data), len(packed)))

    rom = bt_rom.load_roms(a.roms)["maincpu"]
    entries = os.path.join(ROOT, "data", "code_entries.txt")
    cm = codemap.build(rom, entries)
    sites = []
    for line in open(os.path.join(ROOT, "data", "bank_reads.txt")):
        f = line.split()
        if f and not line.startswith("#"):
            sites.append((None if f[0] == "ff" else int(f[0], 16), int(f[1], 16)))
    tr = translate.Translator(rom, cm, os.path.join(out, "game.s"), False, sites)
    tr.run()
    problems = sorted(set(p for p in tr.problems if not p.startswith("note:")))
    print("translated %d Z80 instructions, %d problems" % (len(cm.insns), len(problems)))
    for p in problems:
        print("  " + p)

    # the sound board: its program, translated, and the instrument bank made
    # by running it (own processes: the translator's sound mode changes
    # module settings). The bank needs numpy, gcc and git: without them the
    # disk is silent.
    open(os.path.join(out, "snd_rom.bin"), "wb").write(bt_rom.load_roms(a.roms)["audiocpu"])
    subprocess.run(toolpaths.python(os.path.join(HERE, "z80", "translate.py")) + [a.roms,
                    os.path.join(ROOT, "data", "sound_entries.txt"), os.path.join(out, "sound_code.s"),
                    os.path.join(out, "sound_report.txt"), "--sound"], check=True)
    sound = os.path.join(out, "sound.bin")      # (after the payload on the disk: src/boot.s)
    for stale in (sound, sound + ".at"):
        if os.path.exists(stale):
            os.remove(stale)
    try:
        subprocess.run(toolpaths.python(os.path.join(HERE, "sound", "bank.py")) + [
                        os.path.join(out, "snd_bank.bin"), os.path.join(out, "snd_bank.i")], check=True)
        open(sound, "wb").write(open(os.path.join(out, "snd_rom.bin"), "rb").read() +
                                open(os.path.join(out, "snd_bank.bin"), "rb").read())
    except (subprocess.CalledProcessError, OSError) as e:
        print("sound: the instrument bank could not be made (%s): building a silent disk" % e)
        print("  (it needs numpy - pip install numpy - and gcc and git on the PATH)")
        open(os.path.join(out, "snd_bank.i"), "w").write("BANK_PATCHES\tequ\t0\nBANK_SIZE\tequ\t0\n")
        sound = None
    # the effects as samples, for an A1200 without fast RAM: rendered by
    # ymfm (fetched with git, built with g++)
    fx = os.path.join(out, "fx_bank.bin")
    try:
        if sound is None:
            raise OSError("no sound program")
        subprocess.run(toolpaths.python(os.path.join(HERE, "sound", "effects.py")) + [fx,
                        os.path.join(out, "fx_bank.i")], check=True)
    except (subprocess.CalledProcessError, OSError) as e:
        print("sound: the effects' samples could not be made (%s): none without fast RAM" % e)
        print("  (they need g++ and git on the PATH too)")
        open(os.path.join(out, "fx_bank.i"), "w").write(
            "FX_SIZE\tequ\t0\nFX_TABLES\tequ\t0\nFX_SILENT\tequ\t0\nFX_COUNT\tequ\t0\n"
            "FX_REC\tequ\t14\nFX_PERIOD\tequ\t580\nFX_LITE\tequ\t0\n")
        fx = None

    # the music for an A1200 without fast RAM: the tunes as notes on Paula's
    # channels (tools/sound/tracker.py, from the sound program's output)
    trk = os.path.join(out, "trk_bank.bin")
    try:
        if fx is None:
            raise OSError("no effects")
        subprocess.run(toolpaths.python(os.path.join(HERE, "sound", "tracker.py")) + [trk,
                        os.path.join(out, "trk_bank.i")], check=True)
    except (subprocess.CalledProcessError, OSError) as e:
        print("sound: the music without fast RAM could not be made (%s): effects only there" % e)
        open(os.path.join(out, "trk_bank.i"), "w").write(
            "TRK_SIZE\tequ\t0\nTRK_BUF\tequ\t0\nTRK_TICK\tequ\t2839\nTRK_TICKDIV\tequ\t7098\n")
        trk = None

    boot = os.path.join(ROOT, "build", "boot.bin")
    build.assemble(os.path.join(ROOT, "src", "boot.s"), boot)
    payload = os.path.join(out, "game.bin")
    lst = os.path.join(out, "game.lst")
    build.assemble(os.path.join(ROOT, "src", "amiga_main.s"), payload,
                   incdir=out, extra=["-I" + os.path.join(ROOT, "src"), "-L", lst] + (["-DPAL=1"] if a.pal else []))
    bss, chipa, chipb, sound_size, fx_size, fx_lite, bss_end = payload_sizes(open(payload, "rb").read())
    trk_buf = 0
    if trk:
        for line in open(os.path.join(out, "trk_bank.i")):
            f = line.split()
            if f[:2] == ["TRK_BUF", "equ"]:
                trk_buf = int(f[2])
    mkadf.build(boot, payload, bss, os.path.join(ROOT, "build", "blacktiger.adf"), chipa, chipb,
                sound, sound_size, bss_end, fx, fx_size, fx_lite, trk, trk_buf)


if __name__ == "__main__":
    main()
