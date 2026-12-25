# How it works

## Not an emulator

An emulator imitates the Xbox's chips. That was the first attempt, with the 2006 prototype of the game, and it reached 4 to 5 fps.

This port works on a higher level:

```text
 your default.xbe ──► recompiler ──► C code ──► Vita compiler ──► eboot
   (x86 program)      (from Xita)       ▲
                                        │ hand-written replacements
                                        │ for the slow functions
 The game's calls to the Xbox:
   system, files, threads ──► Xita's kernel layer, on Vita threads and files
   Direct3D 8             ──► the port's own renderer on GXM
   DirectSound            ──► the port's own mixer
   Bink video, WMA music  ──► FFmpeg
   controllers            ──► Vita buttons, sticks and touch
```

The game's engine is Reflections' own. Its translated code keeps its exact behaviour, including its random numbers.

## Three kinds of code

| Kind | What it is | Speed |
|---|---|---|
| **Translated** | Made by the recompiler. Every x86 instruction becomes C, with the Xbox's registers and stack kept in memory | Slowest |
| **Typed** | The same function decompiled into readable C | Usually faster |
| **Native** | Written again by hand for the Vita, often with NEON | Often 2 to 7 times faster than typed |

Only the parts that cost time were rewritten. The page NATIVE & DECOMP of the options menu can switch each one back to compare them.

## How a rewritten function is checked

1. A snapshot of the running game's memory is taken on the Vita, or in the emulator xemu.
2. On a PC, the old and the new function run from that same snapshot.
3. Every write to memory, every call and every result must be the same, down to the last bit.
4. The test is itself tested: small mistakes are put into the new code on purpose, and the test has to find them.
5. Each finished build then goes through a set of 14 checks before it may be installed.

What the PC cannot tell is the real speed and the real picture. Those are judged on the Vita, in play.

## Four cores

The Xbox had one processor core, and the game was written for it. A game step depends on the one before, so it cannot simply be cut into four.

| Core | Work |
|---|---|
| **0** | The game itself: missions, physics, police, traffic, input |
| **1** | Render thread: vertex data, textures, GXM commands. Sound mixer |
| **2** | Draw core: goes through the scene and sets up each draw call, one frame behind the game |
| **3** | The cars' parts and their draw lists, music decoder, log |

Core 3 belongs to the system. Games may use it only with a plugin such as CapUnlocker.

## The renderer

- Talks to the Vita's GPU directly through GXM. Earlier builds used vitaGL.
- Translates the game's Xbox shaders and compiles them on the Vita with vitaShaRK. Finished shaders are kept on the memory card.
- Draws that share their settings are joined into a series, so the set-up is done once.
- Vertices and textures are kept in GPU memory and copied again only after the game changes them.

## Time

The original runs its game at 120 steps a second. The port runs it at 60 and keeps the physics in steps of 1/120 second. Anything that counts steps, such as police reactions, race lights, weapons and mission timers, had to be found and corrected one by one, or it would run at half or double speed.

If the Vita cannot keep up, the game skips pictures and the world keeps its normal speed, down to 10 fps.
