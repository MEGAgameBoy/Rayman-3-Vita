Rayman 3 Vita: a PS Vita port of Rayman 3: Hoodlum Havoc (GameCube, PAL GRHP41).

**`Rayman3Vita.vpk` contains no game code or game data.** When it starts, it reads the
game's code from your own disc image and translates it to ARM code (about a second).

How to play:

1. Install `Rayman3Vita.vpk` with VitaShell.
2. Copy your own disc image (GRHP41, the 5-language PAL version) to `ux0:data/r3vita/disc.iso`.
3. For the GPU renderer, put `libshacccg.suprx` from your own Vita in `ur0:data/`.
4. Settings are in `ux0:data/r3vita/config.txt`, created at first start. The log is
   `ux0:data/r3vita/log.txt`.

`build_vpk_windows.bat` and `build_vpk_linux.sh` build a personal VPK from your disc on a
PC. For now that build is faster, because GCC compiles the game's code ahead of time.
Never share a personal VPK: it contains the game's code.
