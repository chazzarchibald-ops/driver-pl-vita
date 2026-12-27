# Source code of the port

The port's own code and the parts of Xita it changes, under the GNU GPL version 3 only.

| Folder | What it is |
|---|---|
| `dpl/` | The port: renderer, options menu, music and videos, the work on the four cores |
| `dpl/gxm/` | Our own graphics layer on the Vita's GXM, weather, glow and speed blur |
| `dpl/decomp/`, `dpl/nearjob/` | Game functions we wrote new by hand, usually to make them faster, and game changes of our own: props physics, light glows, sprites, path search, the car job, 60 Hz game ticks, the car spawner. Written from what the original does, not copied from it |
| `vita/` | Start-up, settings screen, log, the Vita side of the Xbox system layer, the build file |
| `xita/recomp/`, `xita/runtime/`, `xita/dashboard/` | Xita's Xbox system, sound and Direct3D layers, with our changes |
| `xita/recompiler/`, `xita/games/dpl_5849/` | Xita's recompiler with our changes, and this game's profile |
| `tools/` | The shader generator and a build step |
| `tools/win_files/` | DPL Vita Files, the Windows program that makes the Vita's game folder from your own disc images. `build.sh` builds it with the C# compiler that is part of Windows |

Based on [Xita](https://github.com/Xita-Project/xita) at revision `896d6512b6d8` (2026-10-01). We changed its files between October and December 2026.

## What is missing, and why

These parts are made from the game's program, which is not ours to share:
- the game's code as translated by the recompiler
- game functions converted to C by our tools, or decompiled by hand so that they follow the original step by step
- a few notes that quoted the game's instructions; the places are marked
- the game's shaders, translated or compiled
- `vita/dpl_first_data.c`: the title picture, and the list of shaders the first start compiles

**So this source alone does not build the game.** The recompiler makes the first part from your own `default.xbe`; the others are not included, and files here may name them.
