# Third-party software

The port's own code is under the GNU GPL version 3 only ([LICENSE](LICENSE)). This list shows what else is used, and under which licence. Nobody else's work is relicensed here.

## Part of the port

| Component | Use | Licence |
|---|---|---|
| [Xita](https://github.com/Xita-Project/xita) | Recompiler, Xbox system layer, base of the sound and graphics layers | GPL-3.0-only ([text](LICENSE)) |
| [FFmpeg](https://ffmpeg.org) 7.1.1 | Bink video and Windows Media Audio. Built without its GPL and non-free parts | LGPL-2.1 or later ([text](LICENSES/LGPL-2.1.txt)) |
| [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK) | Shader compiling on the Vita | LGPL-3.0 ([text](LICENSES/LGPL-3.0.txt)) |
| [vitaGL](https://github.com/Rinnegatamante/vitaGL) by Rinnegatamante | One header with declarations (`dpl/gxm/xgl_gl.h`) follows vitaGL's. None of its code runs in the port | LGPL-3.0 ([text](LICENSES/LGPL-3.0.txt)) |
| [xxHash](https://github.com/Cyan4973/xxHash) | Finding changed textures and shaders | BSD 2-Clause ([text](LICENSES/xxHash-BSD-2-Clause.txt)) |
| [taiHEN](https://github.com/yifanlu/taiHEN) | Link stub only | MIT ([text](LICENSES/taiHEN-MIT.txt)) |
| [libperf](https://github.com/bythos14/libperf) | Optional, processor counters for tests | MIT ([text](LICENSES/libperf-MIT.txt)) |
| [kubridge](https://github.com/bythos14/kubridge) | Optional, link stub only | No licence file in its repository |
| [VitaSDK](https://vitasdk.org) and its C library | Compiler, headers, system stubs | Several, by component |

## Used to make it, not included

| Component | Use | Licence |
|---|---|---|
| [iced-x86](https://github.com/icedland/iced) | Reading x86 code in the recompiler | MIT ([text](LICENSES/iced-MIT.txt)) |
| [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase) | Names of Xbox library functions | MIT ([text](LICENSES/XbSymbolDatabase-MIT.txt)) |
| [vitaGL](https://github.com/Rinnegatamante/vitaGL) | The renderer of the early builds | LGPL-3.0 |
| [Human Base Meshes](https://www.blender.org/download/demo-files/) of Blender | The start of the HD TK's head, reshaped. In `DPLVita-HD-data.zip`, not in the port | CC0 |
| Ghidra, xemu, vitacompanion, vita-parse-core | Reading and testing | Their own |

## The user has to bring

- The game's files, from their own disc.
- `libshacccg.suprx`, which is Sony's, made on their own Vita with [ShaRKF00D](https://github.com/OsirizX/ShaRKF00D) or [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D) (GPL-3.0).
- [PSVshell](https://github.com/Electry/PSVshell) or another overclocking plugin.
- The [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) plugin (MIT) for the fourth core.

None of these are in this repository or in the port's package.

## Not covered by any licence here

The game's program in any form, also translated or decompiled, its shaders, artwork, music, videos and names. The screenshots and the start-up picture show the game's artwork, which belongs to its owners.
