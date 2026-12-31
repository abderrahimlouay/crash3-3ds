# crash3-3ds

An unofficial port of **Crash Bandicoot 3: Warped** (PlayStation, 1998) to the **Old Nintendo 3DS**, made by static recompilation: a tool translates the game's MIPS code to C, which is then compiled for the 3DS.

**No game data is included.** You need your own disc image of the European version (SCES-01420). The game's code is translated from your disc on your computer.

## Status

Early work in progress.

| | |
|---|---|
| PC test build | Intro, title screen, new game, warp room and Toad Village work |
| 3DS build | Runs on a real Old 3DS, but not yet at full speed (see below) |
| Sound | Written, not yet checked by ear |
| Saving | Written, not yet tested |
| Other levels | Not yet tested |

Speed while playing, measured on an Old 3DS. 100% is the speed of the European PlayStation version:

| Test | Median speed |
|---|---|
| 1 | 53% |
| 2 | 71% |
| 3 | 89% (about 82% in busy 3D views) |

The current code has further speed changes that have not been measured on the console yet.

Known problems: the swirl shown when entering a level is too bright, and the picture is 4:3 with black bars.

Planned: full speed, a CIA, widescreen, and use of the bottom screen.

## Building

You need Linux, Python 3, GCC and Docker (for devkitPro's `devkitpro/devkitarm` image).

1. Put your disc image, a raw `.bin` with 2352 bytes per sector, at `disks/crash3.eu.bin`.
2. Translate the game and build the PC test programs:

   ```sh
   ./build-pc.sh
   ```

3. Build the 3DS program, `build-3ds/crash3.3dsx`:

   ```sh
   n3ds/build.sh
   ```

Do not share `generated/` or any built program: they contain the game's code.

## Running on a 3DS

You need a 3DS with custom firmware and the Homebrew Launcher. Copy to the SD card:

```
/3ds/crash3/crash3.3dsx
/3ds/crash3/crash3.eu.bin    your disc image
/3ds/dspfirm.cdc             for sound, dumped from your console
```

| 3DS | PlayStation |
|---|---|
| B / A / Y / X | Cross / Circle / Square / Triangle |
| D-pad or circle pad | D-pad |
| L / R | L1 / R1 |
| START + SELECT | Leave, and save speed measurements to `perf.txt` (also saved every 15 seconds) |

## Running on a PC

The PC build has no window. It exists for tests, and saves pictures instead:

```sh
mkdir -p pictures
PICTURES=pictures EVERY=100 build/crash3 disks/crash3.eu.bin 5000
```

`INPUT=2300:cross,2310:none` presses buttons at given frames. See the top of `src/pc/main.c` for the other options.

| Program | |
|---|---|
| `build/crash3` | The recompiled game with a reference renderer |
| `build/crash3-interp` | Everything through the interpreter |
| `build/crash3-verify` | Runs functions both ways and reports any difference |
| `build/crash3-sim` | The 3DS renderer on a simulated GPU |

## How it works

- `tools/recomp.py` finds the functions in the main program and writes them as C. The hand-written assembly of the renderer is joined into larger functions, where calls become jumps.
- `src/psx/` stands in for the console: an interpreter for code that was not recompiled (such as code in level files), the geometry coprocessor, graphics commands, sound, disc drive, controller, timers, and the BIOS calls the game uses. No BIOS file is needed.
- `src/n3ds/` is the 3DS side. The GPU has no palettes, so textures are decoded once and kept in an atlas.
- `src/pc/` is the test host.

## Legal

This is a fan project, not affiliated with or endorsed by the owners of Crash Bandicoot, Sony or Nintendo. All trademarks belong to their owners.
