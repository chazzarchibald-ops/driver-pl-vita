# How to install

> The VPK is on the [releases page](https://github.com/chazzarchibald-ops/driver-pl-vita/releases).

## What you need

| | |
|---|---|
| **Console** | PS Vita or PS TV with HENkaku or Ensō. Tested on one Vita with firmware 3.65; nothing else has been tried yet |
| **Shader compiler** | `libshacccg.suprx`, set up with ShaRKF00D (step 1) |
| **500 MHz** | PSVshell or another overclocking plugin (step 2) |
| **Fourth core** | The CapUnlocker plugin (step 2) |
| **Space** | About 3.5 GB on the memory card; 1.5 to 3 GB more with the prototype's files |
| **Game** | Your own Xbox disc image, the **USA / Europe copy** (English, French, German, Spanish, Italian). Its `default.xbe` is dated February 15, 2006. No other copy has been tested, and the port refuses a different `default.xbe` |
| **Prototype** | Optional: the Xbox prototype of January 6, 2006, for its music, videos and lines |

## 1. The shader compiler (ShaRKF00D)

The port translates the game's graphics programs, the shaders, on the Vita itself. For that it needs a file of Sony's called `libshacccg.suprx`. It cannot be included here, but your own Vita can make it. If you already play other homebrew 3D games, you most likely have it: look for `ur0:data/libshacccg.suprx` in VitaShell.

If it is not there, take **one** of these ways:

**A. ShaRKF00D**
1. Install Sony's *PSM Runtime* with its **2.01 update**. ShaRKF00D does not work with version 1.00 alone.
2. Install [ShaRKF00D.vpk](https://github.com/OsirizX/ShaRKF00D/releases) with VitaShell and start it.
3. It shows nothing and closes by itself. That is normal.

**B. ShaRKBR33D, the easy way**
1. Connect the Vita to Wi-Fi.
2. Install [ShaRKBR33D.vpk](https://github.com/Rinnegatamante/ShaRKBR33D/releases) with VitaShell and start it. It fetches the PSM Runtime and does the steps of ShaRKF00D for you.

**C. [VitaDB Downloader](https://github.com/Rinnegatamante/VitaDB-Downloader)** contains the same installer.

Whichever you take, check afterwards that `ur0:data/libshacccg.suprx` is there. You only do this once for all homebrew.

## 2. The plugins

| Plugin | Why | Needed? |
|---|---|---|
| [PSVshell](https://github.com/Electry/PSVshell) (firmware 3.60 and 3.65), or another overclocking plugin such as [PSVshellPlus](https://github.com/GrapheneCt/PSVshellPlus) | Runs the processor at 500 MHz. Without a plugin a game gets 444 MHz at most | **Yes**, for the speed described here |
| [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) | Lets the game use the fourth core. Cars, music and helpers run there; without it they crowd core 1 | **Yes**, for the speed described here |
| [kubridge](https://github.com/bythos14/kubridge) | Better crash reports | No |

No other plugin is needed.

**Install them**
1. Copy `PSVshell.skprx` and `CapUnlocker.skprx` to `ur0:tai/`.
2. Open `ur0:tai/config.txt` and add both under the line `*KERNEL`:

   ```text
   *KERNEL
   ur0:tai/CapUnlocker.skprx
   ur0:tai/PSVshell.skprx
   ```

3. Restart the Vita.

[AutoPlugin 2](https://github.com/ONElua/AutoPlugin2) can also install both from a menu. Use only one overclocking plugin at a time. PSVshellPlus has more files; follow its own page.

**Set 500 MHz in PSVshell**
1. Start the game.
2. Press **SELECT + Up** until the full menu of PSVshell is open.
3. Go to CPU, press Cross so that its number turns blue, and press Right until it says 500.
4. Go to *save profile* and press Cross. From then on it is set each time the game starts.

500 MHz is more than Sony planned for. The Vita gets warmer and the battery empties faster; you do it at your own risk.

## 3. Install the VPK

Copy the VPK to the Vita, open it in VitaShell and install it. The bubble is called **Driver PL Vita**.

If you will copy the game files by hand, start it once now. It makes the folders `game` and `proto` in `ux0:data/DPLVita/`, says that the game files are missing, and can be closed again. In `proto` it also puts six small lists, which tell the port where each song, video and line of the prototype is. Release 0.9 needed a separate zip for this; it is no longer used.

## 4. Prepare the game files

### With our Windows program

`DPLVitaFiles.exe`, from the [releases page](https://github.com/chazzarchibald-ops/driver-pl-vita/releases), makes the folder for the Vita from your own disc images. It checks that they are the right versions and checks every file it writes. It needs Windows 10 or 11, contains no game files and downloads nothing.

<img src="../images/windows-program.png" width="60%" alt="The Windows program with a retail and a prototype image chosen, both recognised as the right version">

1. Start `DPLVitaFiles.exe`. It is not signed, so Windows may warn you the first time: choose *More info*, then *Run anyway*. Its SHA-256 is on the releases page, and its source is in [source/tools/win_files](../source/tools/win_files).
2. Under **1**, choose your image of the retail game: `.iso`, `.xiso`, `.bin` or `.cue`, or a folder with the disc's files. Unpack a `.7z`, `.zip` or `.rar` first.
3. Under **2**, choose the prototype if you want its music, videos and spoken lines. It can be left empty.
   - *Only its videos and music* takes 1.5 GB.
   - *The prototype's own disc files* takes 3 GB. This is the form we have used on the Vita; the first one has only been tested on a PC.
4. Under **3**, choose a folder on your PC and press **Make the files**.

### The retail game by hand

You need an Xbox disc tool such as [extract-xiso](https://github.com/XboxDev/extract-xiso/releases), for Windows, Mac or Linux. Unpack a `.7z`, `.zip` or `.rar` first.

1. Take the files out of your disc image. With extract-xiso, in a terminal:

   ```text
   extract-xiso -d retail "your retail image.iso"
   ```

2. Copy these 11 files from `retail` to `ux0:data/DPLVita/game/` on the Vita: `default.xbe`, `driver4.img`, and `driver4.L00` to `driver4.L08`.

### The prototype by hand (optional)

This adds the music, videos and spoken lines of the Xbox prototype of January 6, 2006. The game itself stays the retail one.

1. Take the files out of the prototype's image, **into a folder of its own**. Both discs have files with the same names, so never mix them. A `.bin` image is given in the same way:

   ```text
   extract-xiso -d prototype "your prototype image.iso"
   ```

2. Check that it is the right prototype: its `driver4.L00` has 1,017,118,720 bytes. The retail game's has 927,989,760.
3. Copy `driver4.L00` to `driver4.L07` from `prototype` to `ux0:data/DPLVita/proto/` on the Vita. They take 3 GB. The port does not read the prototype's `default.xbe`, `driver4.img` and `driver4.L07`, so you can leave these out if you are short of space.
4. The port puts these six small lists into the same folder when it starts, so you don't have to copy them:
   - `cut_tracks.tsv`
   - `list_combined_music.tsv`
   - `list_fmv.tsv`
   - `list_music.tsv`
   - `mapping_fmv.tsv`
   - `mapping_music.tsv`

If you only want the smaller form, with just the videos and music (1.5 GB), use the Windows program: it cuts them out of the disc's files and checks each one.

## 5. Copy them to the Vita

If you used the Windows program, copy its folder `DPLVita` to `ux0:data/` by USB or FTP. If VitaShell or your PC asks, let it merge the folders.

By hand or with the program, it now looks like this:

```text
ux0:data/DPLVita/
├── game/                         the retail game (needed)
│   ├── default.xbe
│   ├── driver4.img
│   └── driver4.L00 ... driver4.L08
├── hd/                           the HD models (optional)
│   └── hdmodels.bin
└── proto/                        the prototype (optional)
    ├── the six small lists (.tsv), made by the port
    └── driver4.L00 ... driver4.L07   or   videos/, music/, speech/
```

### The HD models (optional)

TK in 1978 and his first car in finer detail, made to match how they look in the cutscenes.

1. Download `DPLVita-HD-data.zip` from the [releases page](https://github.com/chazzarchibald-ops/driver-pl-vita/releases).
2. Unpack it to `ux0:data/` on the Vita, and let it merge with the folder `DPLVita` that is there. It adds `ux0:data/DPLVita/hd/hdmodels.bin` and changes nothing else.
3. In the game, press **SELECT + Circle**, open the page SPECIAL and set HD MODELS to TK + HIS CAR.

## 6. First start

- The port checks `default.xbe` and tells you on the screen if it is missing or a different version.
- It then compiles its shaders and shows how far it is. This happens once and again after some updates. Circle skips it; the rest is then compiled while you play, with small stutters.
- Open the options with **SELECT + Circle**.
- If you added the prototype's files, switch them on in the options, on the page SPECIAL:

  | Row | Choices |
  |---|---|
  | MUSIC | RETAIL, PROTOTYPE, or RETAIL + PROTO: the retail music plus the songs that were cut |
  | VIDEOS | RETAIL or PROTOTYPE |
  | DIALOGUE | RETAIL or PROTOTYPE, for the 22 lines that differ. This row only shows when the files are there |

## Updating

Install the new VPK over the old one. Saves, settings and game files are in `ux0:data/DPLVita/` and stay where they are.

## If something goes wrong

| Problem | Try |
|---|---|
| A message about `default.xbe` | The file is missing or from another version of the disc |
| The prototype's music or videos do not play, or there is no DIALOGUE row | Check that the prototype's files are in `ux0:data/DPLVita/proto/` itself, not in a folder inside it, and that the rows on the page SPECIAL say PROTOTYPE. The six small lists (`.tsv`) are made again if you delete them and start the game |
| A message about the shader compiler | `libshacccg.suprx` is missing or damaged: check that it is in `ur0:data/` (step 1) |
| HD MODELS changes nothing | Check that the file is at `ux0:data/DPLVita/hd/hdmodels.bin`. The models are used close by only, for TK in 1978 and his first car |
| ShaRKF00D ran, but the file is not there | The PSM Runtime is missing or not updated to 2.01. Try ShaRKBR33D |
| Lower fps than expected | Check in PSVshell that the CPU says 500 MHz, and that CapUnlocker is in `config.txt`. Then lower TRAFFIC DENSITY, PEDESTRIAN DENSITY and DRAW DISTANCE on the page PERFORMANCE |
| The game freezes | Wait about 40 seconds before you restart, so that the freeze report reaches the memory card. Then send `ux0:data/DPLVita/dpl.log` |
| A setting broke the picture | Hold L + R while the game starts and set it back there |
