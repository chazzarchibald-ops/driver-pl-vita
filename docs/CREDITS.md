# Credits, and where the ideas came from

## The base

**[Xita](https://github.com/Xita-Project/xita)** (GPL-3.0). The recompiler that turns an Xbox program into C, the layer that replaces the Xbox's system, and the approach to Direct3D and DirectSound. This port is built on it and would not exist without it.

**[xboxrecomp](https://github.com/sp00nznet/xboxrecomp)** (MIT). The base of our first attempt, a port of the 2006 prototype. We left its method, but learned the game's structure with it.

## Ideas from other ports

We read how these projects solved the same problems. We took ideas, not code. On 2026-12-25 we compared our own files with the source of the first seven projects below, also looking for copies with changed names, and found no copied code. What we do share with them is the usual calls to the Vita's system, and a few lines that both Halo CE Vita and we have from Xita.

| Project | What we learned from it | What became of it here |
|---|---|---|
| **[Halo CE Vita](https://github.com/BirchWoodGod/halo-ce-vita)** (GPL-3.0) | Which core does what; a render thread fed through a ring; compiling shaders in the background; a pack of ready shaders | All four are in the port |
| **[THUG Vita port](https://github.com/iwannagooutside/thug-vita-port)** | Drawing directly with GXM and prepared state; sorting out hidden objects on another core; how to size GXM's buffers; a fast format for video frames; the size of the sticks' dead zone; button presses from a file for testing | Direct GXM drawing became the port's own renderer |
| **[GERA-Vita](https://github.com/n0man1s/GERA-Vita)**, GoldenEye: Rogue Agent (LGPL-2.1) | Never let the main core wait: take over the unfinished work instead. Sound calls that never block | The faster sound calls save about 1 ms a frame in chases. Taking over work was tried in the car job |
| **[NFSCVita](https://github.com/Swisha33/NFSCVita)**, Need for Speed Carbon (MIT) | Half-precision pixel shaders; recorded profiles; drawing the sky late; a public log of every measurement; a release without game files | Half-precision shaders are on by default. The release will have the same form |
| **[UG1VITA](https://github.com/NDRWhun/UG1VITA)**, Need for Speed Underground (MIT) | The method closest to ours. Small records for draw calls; cheaper translated code | Several repairs to the translated code |
| **[NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA)**, Need for Speed Underground 2 | A settings screen before the game; restart from the menu; a watcher for freezes | SPECIAL CONFIGURATIONS, RESTART NOW and the freeze report |
| **[vita-nfsu2](https://github.com/elmnt22/vita-nfsu2)**, Need for Speed Underground 2 (non-commercial licence) | A PC program that checks the player's files; building the city once as it loads | `DPLVitaFiles.exe`, our Windows program that checks and prepares the files. Building the city once is still a plan |
| **[VitaRender](https://github.com/vitarender/Vitarender-public)** (Unlicense) | A general graphics layer | Looked at, not used: it has no cube maps, which the cars' reflections need |

In November we also went through 79 Vita ports to see how they share work between the cores. None of them ran its game logic in parallel. That told us to move whole stages, not to cut the game into pieces.

## Libraries and tools

- [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK) by Rinnegatamante compiles the shaders on the Vita.
- [vitaGL](https://github.com/Rinnegatamante/vitaGL) by Rinnegatamante drew the port's picture until its own renderer was ready, and explained much about GXM.
- [FFmpeg](https://ffmpeg.org) plays the videos and the music.
- [VitaSDK](https://vitasdk.org), [taiHEN](https://github.com/yifanlu/taiHEN), [kubridge](https://github.com/bythos14/kubridge), [libperf](https://github.com/bythos14/libperf) and [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker).
- [ShaRKF00D](https://github.com/OsirizX/ShaRKF00D) by OsirizX, [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D) by Rinnegatamante and [PSVshell](https://github.com/Electry/PSVshell) by Electry, which players need to set the port up.
- [iced-x86](https://github.com/icedland/iced) reads the Xbox code, [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase) names the Xbox library functions, [xxHash](https://github.com/Cyan4973/xxHash) finds changed data.
- [Ghidra](https://ghidra-sre.org) for reading the game, [xemu](https://github.com/xemu-project/xemu) for comparing with the Xbox, [vitacompanion](https://github.com/devnoname120/vitacompanion) and [vita-parse-core](https://github.com/xyzz/vita-parse-core) for testing on the Vita.
- [Human Base Meshes](https://www.blender.org/download/demo-files/) of Blender (CC0): the start of the HD TK's head. [Blender](https://www.blender.org) for viewing and thinning the models.
- The font of "Port by badmanwazzy37" is Righteous, by Astigmatic (SIL Open Font License).

## The game

*Driver: Parallel Lines* was made by Reflections Interactive and published by Atari in 2006. The rights are Ubisoft's today.

## This port

badmanwazzy37: direction, design choices and every test on the Vita.
Claude (Anthropic): code, tests and research.
