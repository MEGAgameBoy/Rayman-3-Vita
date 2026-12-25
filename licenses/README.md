# Third-party licences

r3vita's own code is under the MIT licence (`LICENSE` at the top of the repository).
The Vita build (`Rayman3Vita.vpk`) also contains the libraries below, built from their
own sources at the versions listed (see `scripts/vita_deps.sh`). Their licence texts
are in this folder, copied from each project, and are packed into the VPK under
`licenses/`.

| Library | Version | Licence | Source | File here |
|---|---|---|---|---|
| vitaGL (Rinnegatamante) | commit a226645 | LGPL-3.0 (with the GPL-3.0 text it builds on) | https://github.com/Rinnegatamante/vitaGL | `vitaGL-LGPL-3.0.txt`, `vitaGL-GPL-3.0.txt` |
| xxHash (Yann Collet), inside vitaGL | as in vitaGL | BSD 2-Clause | https://github.com/Cyan4973/xxHash | `xxHash-BSD-2-Clause.txt` |
| stb_dxt (Sean Barrett), inside vitaGL | as in vitaGL | MIT or public domain | https://github.com/nothings/stb | `stb_dxt-MIT-or-public-domain.txt` |
| vitaShaRK (Rinnegatamante) | commit df24065 | LGPL-3.0 | https://github.com/Rinnegatamante/vitaShaRK | `vitaShaRK-LGPL-3.0.txt` |
| SceShaccCgExt (bythos14) | v1.0.1 | GPL-3.0 | https://github.com/bythos14/SceShaccCgExt | `SceShaccCgExt-GPL-3.0.txt` |
| math-neon (Lachlan Tychsen-Smith) | commit 0faab81 | MIT | https://github.com/Rinnegatamante/math-neon | `math-neon-MIT.txt` |
| taiHEN stubs (Yifan Lu) | v0.11 | MIT | https://github.com/yifanlu/taiHEN | `taiHEN-MIT.txt` |

The VPK also links VitaSDK's C library and import stubs (https://vitasdk.org), and,
when they are installed, kubridge's weak import stubs (https://github.com/bythos14/kubridge,
no licence file in its repository).

**What this means for the VPK.** SceShaccCgExt is GPL-3.0, so the VPK as a whole is
distributed under the terms of the GPL-3.0. Its complete source is this repository
(MIT, which the GPL allows to be combined with it) plus the libraries above at the
versions listed; `build_vpk_linux.sh` and `scripts/build_release_vpk.sh` rebuild it,
also with modified copies of the libraries.

The Rayman 3 game, its code, data and artwork belong to Ubisoft and are not covered by
any of these licences.

The original Sony shader compiler (`libshacccg.suprx`) is not included: each player
extracts it from their own Vita.
