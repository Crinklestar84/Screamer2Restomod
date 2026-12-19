# Screamer 2 Restomod

The 1996 classic on a modern engine — like a restomod car: original body, new mechanics. A native 64-bit Windows
port of the racing game Screamer 2, made by static recompilation.

**No game files are in this repository.** You need your own copy of the game:
- your Screamer 2 CD image (BIN/CUE): game data and CD music;
- `S2_3DFX.EXE` from the official 3Dfx update.

The recompiler (`tools/s2rc.c`) translates your `S2_3DFX.EXE` into C (`src/rc_gen.c`, generated on your PC, never
committed). The host runtime in `src/` runs it: DOS / DPMI services, Glide calls drawn with Direct3D 12, sound,
CD audio from the image, keyboard and XInput controllers.

## Build (developers)
Needs LLVM for Windows (clang, lld-link) and the Windows SDK (dxc for the shaders).

    build.cmd path\to\S2_3DFX.EXE

Output: `build_win64\S2N.exe`.

## Status
Version 0.0.1, the first public version (CHANGELOG.md). Work in progress.

## Licence
The code in this repository is under the MIT licence (see LICENSE). Third-party material: THIRD_PARTY.md.
Screamer 2 and its files belong to their owners; they are not in this repository.

## Installing from the command line
`tools\mkkit.cmd` makes `kit\` (installer, recompiler, compiler, runtime library). Then:

    kit\s2install.exe <your CD image .cue or .iso> <install folder> <your S2_3DFX.EXE> kit

It checks the CD (volume SCREAM2) and the exe (SHA-1) before writing anything, copies the game files from the CD
as the original installer did, writes the original default settings, translates the exe to C and builds
`S2Restomod.exe` (about one minute). A .cue image keeps the CD music; an .iso has none.

## For players
Download `Screamer2Restomod-<version>.zip` and `S2_3DFX.EXE` from the release page, unzip, run
`Screamer2Restomod.exe`: choose your CD image (or the Screamer 2 CD in your drive), press INSTALL, then PLAY.
Every game file is checked against the Screamer 2 CD. The default install folder is
`%LOCALAPPDATA%\Screamer2Restomod` (Change... picks another one). Uninstall from the program or from Windows
Settings > Apps. Details: `tools/LISEZMOI-README.txt` (French / English), changes: CHANGELOG.md.

## Making a release
`tools\mkkit.cmd` then `tools\mkrelease.cmd`: `dist\Screamer2Restomod-<version>.zip` (version in VERSION).
