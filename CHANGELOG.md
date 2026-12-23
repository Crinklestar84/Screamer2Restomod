# Changelog

## 0.1.0 (work in progress)
- The C version of the game's functions (`src/phys_c.c`) is now part of the port: smooth physics at any frame rate
  (Physics: modern; 1996 and original stay available), computer cars that keep their grip.
- New renderer: the world and the cars drawn at full precision, real sky, round wheels, glass; ray-traced
  reflections, shadows and sky light on cards that support them (switched off by itself on the others).
- Optional bonus content, made on your PC from your own CDs: Screamer 1 (6 tracks, music) and Screamer Rally
  (7 tracks, a team, music), in Arcade and Time Attack, with their own records, replays and ghosts. They can be
  chosen at install time or added later.
- HD car pictures (Screamer 2 and Screamer Rally cars): the cars' own pictures enlarged on your PC by Real-ESRGAN at the end of the install (needs a
  graphics card with Vulkan; without it the cars keep their original pictures).
- The free 3Dfx update is built in, already converted: no `S2_3DFX.EXE` to find, and nothing is compiled on your PC any
  more, so the install only copies files.
- The installer updates an installed 0.0.1 (records and settings are kept).
- Known: the bonus tracks are not on the Hi Scores screen yet; a real CD drive has not been tested for the bonus CDs.

## 0.0.1 — first public version
- Native 64-bit Windows port of Screamer 2, recompiled on the player's PC from their own `S2_3DFX.EXE`.
- Direct3D 12 renderer, CD music from the CD image or the CD
  drive, XInput game pads.
- Installer for players (`Screamer2Restomod.exe`): CD image or real CD drive, every game file checked against the
  Screamer 2 CD, disk space check, install folder choice, uninstall from the program or from Windows Settings > Apps.
- Known: the computer cars sometimes lose grip at 50 fps (the original 3Dfx version does the same in DOSBox);
  CD music read from a real drive has not been tested yet.
