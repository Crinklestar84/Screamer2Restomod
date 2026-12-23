# Screamer 2 Restomod

The 1996 classic on a modern engine — like a restomod car: original body, new mechanics. A native 64-bit Windows
port of the racing game Screamer 2, made by static recompilation.

**Work in progress.** It is playable, but expect bugs and unfinished parts.

**No CD content is in this repository.** You need your own copy of the game:
- your Screamer 2 CD or its image (BIN/CUE): game data and CD music;
- optional, for the bonus content: your Screamer (1995) and / or Screamer Rally (1997) CD or its image.

The game's free 3Dfx update is included, already converted: the recompiler (`tools/s2rc.c`) translated its program into C
(`src/rc_gen0.c` to `rc_gen8.c`) and put its data in `src/s2_3dfx_data.c`; `S2_3DFX.EXE` itself is not needed. The host
runtime in `src/` runs it: DOS / DPMI services, Glide calls drawn with Direct3D 12, sound,
CD audio from the image, keyboard and XInput controllers. `src/phys_c.c` is a C version of most of the game's
functions (menus, race, physics, computer cars), written by hand from the study of the game: it is what makes the
smooth "modern" physics, the extra tracks and the new menus possible. What it does not cover runs on the converted code.

## Bonus content
With your own Screamer 1 CD: its 6 tracks, its music. With your own Screamer Rally CD:
its 7 tracks, a fifth team with its cars, its music. Each is optional and can be added at any time. Nothing of these
games is distributed: `tools/s2conv.h` and `tools/s2extra.h` make the files on your PC from your CD, and the
signs and emblems are drawn by `tools/art/`.

## Build (developers)
Needs LLVM for Windows (clang, lld-link) and the Windows SDK (dxc for the shaders).

    build.cmd

Output: `build_win64\S2N.exe`.

## Status
Version 0.1.0 (CHANGELOG.md). Work in progress.

## Licence
The code in this repository is under the MIT licence (see LICENSE), except what comes from or follows the original
game program: `src/rc_gen0.c` to `rc_gen8.c`, `src/s2_3dfx_data.c` and `src/phys_c.c`. This project claims no right over
those files and grants no licence on them. Third-party material:
THIRD_PARTY.md.
Screamer 2 and its files belong to their owners; the content of the CDs is not in this repository.

## Installing from the command line
`tools\mkkit.cmd` makes `kit\` (installer, ready-built game program, art). Then:

    kit\s2install.exe <your CD image .cue or .iso> <install folder> kit

It checks the CD (volume SCREAM2) before writing anything, copies the game files from the CD
as the original installer did, writes the original default settings and puts `S2Restomod.exe` there.
A .cue image keeps the CD music; an .iso has none.

    kit\s2install.exe --add S1 <your Screamer CD image> <install folder> kit
    kit\s2install.exe --add SR <your Screamer Rally CD image> <install folder> kit
    kit\s2install.exe --update <install folder> kit

The first two add the bonus content, the last one puts a newer version in an installed game (records and
settings stay).

## For players
Download `Screamer2Restomod-<version>.zip` from the release page (the free 3Dfx update is built in), unzip, run
`Screamer2Restomod.exe`: choose your CD image (or the Screamer 2 CD in your drive), press INSTALL, then PLAY.
The two bonus buttons are for your Screamer 1 and Screamer Rally CDs, if you have them; leave them alone otherwise.
Every game file is checked against the Screamer 2 CD. The default install folder is
`%LOCALAPPDATA%\Screamer2Restomod` (Change... picks another one). Uninstall from the program or from Windows
Settings > Apps. Details: `tools/LISEZMOI-README.txt` (French / English), changes: CHANGELOG.md.

## Making a release
`tools\mkkit.cmd` then `tools\mkrelease.cmd`: `dist\Screamer2Restomod-<version>.zip` (version in VERSION).
