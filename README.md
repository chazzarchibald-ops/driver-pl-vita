<p align="center">
  <img src="images/title.jpg" width="100%" alt="Start-up picture of the port: Driver: Parallel Lines, Definitive Vita Edition, port by badmanwazzy37">
</p>

<h1 align="center">Driver: Parallel Lines for PS Vita</h1>

<p align="center">
  The original Xbox game from 2006, running natively on the PS Vita.<br>
  <b><a href="https://github.com/chazzarchibald-ops/driver-pl-vita/releases">Release 0.9.1</a>: the steering wheel fixed, and an optional HD look</b>
</p>

<p align="center">
  <a href="#features">Features</a> ·
  <a href="#the-hd-look">HD look</a> ·
  <a href="#screenshots">Screenshots</a> ·
  <a href="#how-to-install">Install</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#how-it-works">How it works</a> ·
  <a href="docs/HISTORY.md">Everything we tried</a> ·
  <a href="docs/CREDITS.md">Credits and ideas</a> ·
  <a href="#licences">Licences</a>
</p>

---

This is a fan port of the Xbox version of *Driver: Parallel Lines*. It is not an emulator: the game's own program was translated to C, compiled for the Vita, and given a new graphics, sound and input layer. The parts that were too slow were then rewritten by hand, one at a time.

**You need your own copy of the game.** No game files are included here, and none will be.

## Features

**The full game**
- Both eras, 1978 and 2006: missions, races, garages, free roam, saves, cutscenes and music.
- Drawn at the Vita's own 960x544, without black bars.
- Roughly 20 to 30 fps in most places. Heavy police crashes and some deep city streets still drop into the teens. ([Where these numbers come from](#speed))

**Made for the Vita**
- PlayStation buttons in all the game's texts, small Vita pictures for the touch buttons, and a Vita as the save icon.
- L2, R2, L3 and R3 on the touch screen and the rear touch pad.
- An options menu inside the game with pages for speed, looks and cheats. Everything is saved.

**Weather and looks that the original never had** (all optional)
- **Rain:** wet ground that mirrors the lights, falling rain, spray from the wheels, a grey sky.
- **Snow:** snowy ground in four strengths, falling snow, and tracks and snow from all four wheels.
- **Road reflections** at night, for the road alone or with sidewalks and parking lots.
- **An HD look like the cutscenes:** HD models of TK in 1978 and his first car, the cutscenes' light, and cars that reflect the street around them.
- **Speed blur and glow**, rebuilt by hand to match how they look on the Xbox.
- **Colour saturation, darker or brighter nights,** road shine, time of day, flat lighting and more.

**Extras**
- Car spawner, start car, play as another character, switch era, free camera.
- All of the game's own cheats in one page.
- Music, videos and 22 spoken lines from the January 2006 Xbox prototype, if you have it.

The full list, page by page, is in [docs/FEATURES.md](docs/FEATURES.md).

## The HD look

TK in 1978 and his first car in finer detail, cars that mirror the sky and the street around them, and the light of the game's own cutscenes. Every part is a switch in the options menu and starts off, so the original look stays until you change it.

<img src="images/hd-look.jpg" width="100%" alt="TK aims a shotgun beside his silver car under a deep blue sky; the hood mirrors the sky, and his jacket, face and hair are drawn in fine detail">

| The original look | The HD look |
|:---:|:---:|
| <img src="images/original-look.jpg" alt="The same place in the game's own look: a hazy sky, a plain grey car and the original model of TK"> | <img src="images/hd-look.jpg" alt="The same place with the HD models, car reflections and cutscene light switched on"> |

Both pictures were taken at the same spot on a real Vita. The switches are on the page SPECIAL: HD MODELS (needs `DPLVita-HD-data.zip`, [how to add it](docs/INSTALL.md#the-hd-models-optional)), CAR REFLECTIONS and MOVIE LIGHT.

## Screenshots

Taken on a real Vita with release 0.9, straight from the game.

### 2006

<img src="images/2006-rain-night.jpg" width="100%" alt="Times Square in 2006 at night in the rain, with a yellow taxi; signs and lamps shine on the road">

| Clear day | Clear night |
|:---:|:---:|
| <img src="images/2006-day.jpg" alt="Times Square in 2006 on a clear day, with taxis, people on the sidewalk and sharp shadows"> | <img src="images/2006-night.jpg" alt="Times Square on a clear night, with lit signs and an oncoming car"> |
| **Rain by day** | **Snow at night** |
| <img src="images/2006-rain-day.jpg" alt="A silver car in Times Square in 2006 under a grey sky; the wet road mirrors the bright signs"> | <img src="images/2006-snow-night.jpg" alt="Times Square at night with snow on the ground, crossed by tyre tracks"> |

### 1978

| By day | Rain at night |
|:---:|:---:|
| <img src="images/1978-day.jpg" alt="A blue car on a waterside road in 1978, with the skyline and the Statue of Liberty in the haze"> | <img src="images/1978-rain-night.jpg" alt="The same place at night in the rain; the wet road mirrors the street lamps and the headlights"> |
| **Snow at night** | **Rain by day** |
| <img src="images/1978-snow-night.jpg" alt="The same place at night with snow on the ground and snowflakes in the air"> | <img src="images/1978-rain-day.jpg" alt="Driving fast under a grey sky; rain streaks past, the road shines and the wheels throw up spray"> |

### Menu and buttons

**The options menu.** This picture comes from the port's own menu code, run on a PC over a Vita screenshot.

<img src="images/menu.png" width="100%" alt="The port's options menu, on the page called Special, with rows for weather, snow, reflections, glow, speed blur and lighting">

**The new button pictures**

<img src="images/buttons.png" width="70%" alt="PlayStation button symbols, Vita pictures that show where to touch for L2, R2, L3 and R3, and the new save icons">

## How to install

The VPK is on the [releases page](https://github.com/chazzarchibald-ops/driver-pl-vita/releases). Every step in detail: [docs/INSTALL.md](docs/INSTALL.md).

**You need**
- A PS Vita or PS TV with HENkaku or Ensō. Tested so far on one Vita with firmware 3.65, which is the version we advise.
- **The Vita's shader compiler,** set up once with [ShaRKF00D](https://github.com/OsirizX/ShaRKF00D). The game has no picture without it. ([How to set it up](docs/INSTALL.md#1-the-shader-compiler-sharkf00d))
- **The processor at 500 MHz,** with [PSVshell](https://github.com/Electry/PSVshell) or another overclocking plugin of your choice. ([How to set it](docs/INSTALL.md#2-the-plugins))
- **[CapUnlocker](https://github.com/GrapheneCt/CapUnlocker),** the plugin that lets the game use the Vita's fourth core.
- Your own Xbox disc image of the game, the **USA / Europe copy** (English, French, German, Spanish, Italian). No other copy has been tested.
- About 3.5 GB free on the memory card, and 1.5 to 3 GB more if you add the prototype's files.

**Steps**
1. Set up the shader compiler and the two plugins, then restart the Vita.
2. Install the VPK with VitaShell.
3. Take the game files out of your disc image with our Windows program `DPLVitaFiles.exe`, also on the [releases page](https://github.com/chazzarchibald-ops/driver-pl-vita/releases), or by hand with an Xbox disc tool such as [extract-xiso](https://github.com/XboxDev/extract-xiso). ([Both ways](docs/INSTALL.md#4-prepare-the-game-files))
4. Copy them to the Vita, into the folder `game`. The Windows program makes the folder `DPLVita` for you; the port also makes it on the Vita when you start it once:

   ```text
   ux0:data/DPLVita/game/
   ├── default.xbe
   ├── driver4.img
   └── driver4.L00 ... driver4.L08
   ```

5. Start the game and set the processor to 500 MHz. The first start compiles shaders, with a progress bar, and takes longer.

If a game file is missing or is the wrong version, the port says so on the screen.

**Optional: the HD models**

1. Download `DPLVita-HD-data.zip` from the [releases page](https://github.com/chazzarchibald-ops/driver-pl-vita/releases) and unpack it to `ux0:data/` on the Vita. It adds one file, `ux0:data/DPLVita/hd/hdmodels.bin`.
2. In the game, press **SELECT + Circle**, open the page **SPECIAL** and set HD MODELS to TK + HIS CAR.

The rest of the HD look needs no extra file: MOVIE LIGHT and CAR REFLECTIONS are on the same page.

**Optional: the prototype's music, videos and spoken lines**

These come from the Xbox prototype of January 6, 2006, and go into the folder `proto`, next to `game`. The Windows program prepares them for you if you choose the prototype's image under **2**. To do it by hand, with your own image:

1. Start the game once. It makes the folder `proto` and puts six small lists into it.
2. Take the files out of the prototype's image with the disc tool, into a different folder than the retail game: both discs have files with the same names.
3. Copy the prototype's `driver4.L00` to `driver4.L07` into `ux0:data/DPLVita/proto/`, next to the lists. They take 3 GB.

   ```text
   ux0:data/DPLVita/
   ├── game/                        the retail game, as above
   └── proto/                       the prototype
       ├── driver4.L00 ... driver4.L07
       ├── cut_tracks.tsv
       ├── list_combined_music.tsv
       ├── list_fmv.tsv
       ├── list_music.tsv
       ├── mapping_fmv.tsv
       └── mapping_music.tsv
   ```

4. In the game, press **SELECT + Circle**, open the page **SPECIAL** and set MUSIC, VIDEOS and DIALOGUE to PROTOTYPE.

The same with more detail: [the prototype by hand](docs/INSTALL.md#the-prototype-by-hand-optional).

## The Windows program

The VPK has no game files, so you have to make them from your own disc image. **DPL Vita Files** (`DPLVitaFiles.exe`, on the [releases page](https://github.com/chazzarchibald-ops/driver-pl-vita/releases)) does that for you.

<img src="images/windows-program.png" width="60%" alt="The Windows program with a retail and a prototype image chosen, both recognised as the right version">

**What it does**
1. **Checks your disc image.** It says at once whether this is the version the port needs. If not, it tells you what you have: another date, the prototype, a changed copy or another game.
2. **Takes out the game.** It copies the 11 files the port needs into the folder `DPLVita/game`.
3. **Takes out the prototype's extras, if you have it.** That is 51 videos, 93 music tracks and 44 speech recordings from the Xbox prototype of January 6, 2006, for the songs, cutscenes and lines that differ from the finished game. You can also take the prototype's disc files as they are.
4. **Adds the small lists** that tell the port which prototype video, song or line belongs where.
5. **Checks every file it makes** against a known checksum, so a damaged image is noticed on the PC and not in the game.

Afterwards you copy the folder `DPLVita` to `ux0:data/` on the Vita.

**What it does not do**
- It contains no game files, downloads nothing and does not use the internet.
- It does not change your disc images or anything else in the folder you choose.
- It does not convert anything. The files are exact copies of what is on the disc.

You can stop it at any time; the next run goes on where it left off. It needs Windows 10 or 11 and nothing else. It is not signed, so Windows may warn you the first time. Its source code is in [source/tools/win_files](source/tools/win_files), and the steps are in the [install guide](docs/INSTALL.md#4-prepare-the-game-files).

## Controls

| Xbox | Vita |
|---|---|
| A, B, X, Y | Cross, Circle, Square, Triangle |
| Left and right trigger | L and R |
| White button (L2) | Rear touch pad, top left |
| Black button (R2) | Rear touch pad, top right |
| Left stick click (L3) | Front screen, bottom left corner |
| Right stick click (R3) | Front screen, bottom right corner |
| **Port's options menu** | **SELECT + Circle**, or tap the top left corner |
| **Settings before the game starts** | Hold **L + R** while it starts |

## How it works

1. **Translate.** The game's Xbox program is turned into C, function by function, with a recompiler based on [Xita](https://github.com/Xita-Project/xita), and compiled for the Vita's processor.
2. **Replace the console.** Calls to the Xbox's system, graphics and sound go to new code written for the Vita. Nothing emulates the Xbox's chips.
3. **Rewrite the slow parts.** Tests on a PC run the old and the new code side by side and compare every result, so a rewritten part behaves like the original.
4. **Spread the work.** The game was written for one processor core. The port uses all four: the game on core 0, drawing on cores 1 and 2, and cars, music and helpers on core 3.

More in [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md).

## Speed

The first picture of a mission, in October 2026, ran at about 1 fps. The steps from there are in [docs/HISTORY.md](docs/HISTORY.md), including the many ideas that did not work.

All figures were measured on one Vita with its processor at 500 MHz and with CapUnlocker. The port itself can only ask for 444 MHz, the most the Vita allows without a plugin, so expect fewer fps if you leave it there.

## Known problems

- Fps drops in police chases with many crashed cars, in the deep city and in a few 2006 streets.
- HD models, car reflections and the steering wheel fix may cost some speed. How much has not been measured yet.
- One freeze in the 2006 era whose cause is not known yet. The port now writes a report when it happens.
- New shaders can compile while you play. The first drive after an update stutters; a line on the screen says when it happens.
- Tested by one person on one Vita.

## What is in this repository

The write-up, pictures and licences, and the port's own source code in [source/](source/README.md): the renderer, the menu, the weather, the work on the four cores, the game functions we wrote new by hand, the Windows program that prepares the game files, and Xita's files as we changed them. The parts made from the game's program are left out, so this source does not build the game by itself.

The repository will never contain game files, the source of the translated game program, the game's shaders, or Sony or Microsoft software.

**What the downloads hold:** the VPK has the port, the game's program translated and compiled for the Vita with some of its shaders, and pictures made from the game's title artwork. The HD zip has reworked versions of the game's own TK and car, with TK's skin taken from the cutscenes. Those parts of the game belong to its owners and are not covered by the port's licence. The game's own files are not in them: without your own copy the port does not run.

## Licences

The port's own code is under the **GNU GPL version 3** ([LICENSE](LICENSE)), because it is built on Xita. The libraries and tools it uses keep their own licences: see [THIRD_PARTY.md](THIRD_PARTY.md) and the [LICENSES](LICENSES) folder.

The licence does not cover the game. *Driver: Parallel Lines*, its artwork and the pictures of it shown here belong to their owners. This project is not connected to Ubisoft, Reflections, Atari, Microsoft or Sony. More about this, and what to do if you hold rights in something here: [LEGAL.md](LEGAL.md).

## Thanks

To Xita, on which all of this stands, and to the Vita ports that shared how they did it: Halo CE, Tony Hawk's Underground, GoldenEye: Rogue Agent, Need for Speed Carbon, Underground and Underground 2. What we learned from each is in [docs/CREDITS.md](docs/CREDITS.md).

Port by **badmanwazzy37**, with help from Claude (Anthropic) for the code, tests and research.
