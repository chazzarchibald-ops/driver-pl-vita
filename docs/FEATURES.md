# Features

Everything below is in release 0.9.1. The names in capitals are the rows of the options menu, which opens with **SELECT + Circle** or a tap in the top left corner of the screen.

## The menu

```text
DRIVER PL VITA OPTIONS                                RELEASE 0.9.1
├── PERFORMANCE        what is drawn, how far, how much traffic, 60 Hz
├── PORT               picture, frame rate, log file, how the cores are used
├── SPECIAL            weather, looks, prototype files, spawner, free camera
├── CHEATS             all of the game's own cheats
├── NATIVE & DECOMP    rewritten code against the game's own  (FULL only)
├── DEBUG              measuring and test switches            (FULL only)
└── DEV TABLE          raw values                             (FULL only)
```

- **MENU PAGES** chooses between ESSENTIAL (the first four pages), FULL and OFF.
- Every row has a line of help, and says why it does nothing at the moment if that is the case.
- Settings are saved on the memory card and stay after an update.

A second screen, **SPECIAL CONFIGURATIONS**, opens before the game starts: hold L + R, or use its button on the LiveArea page.

## Weather and roads

| Row | What it does | Default |
|---|---|---|
| WEATHER | OFF, RAIN or SNOW, with a grey sky. Not in garages or cutscenes | OFF |
| SNOW ON THE GROUND | Four strengths, from light to deep | 1 LIGHT |
| SNOW BY DAY | How bright the snow is in daylight, four choices | AS AT NIGHT |
| WHEEL SPRAY + TRACKS | Water or snow from all four wheels, and tracks behind them | ON |
| WATER / SNOW FROM THE WHEELS | How much. Snow grows with your speed | A FEW / B MANY |
| CARS IN THE WET ROAD | Mirrors your car and the nearest three. A test | OFF |
| ROAD REFLECTIONS | At night the road mirrors the lights; with or without sidewalks and parking lots | OFF |
| ROAD REFLECTION STRENGTH | Normal or strong | STRONG |

## Looks

| Row | What it does | Default |
|---|---|---|
| HD MODELS | TK in 1978 and his first car in finer detail, made to match the cutscenes: both, TK only or the car only. Close by only. Needs the file from `DPLVita-HD-data.zip` | OFF |
| HD CAR PAINTWORK | The pictures on the outside of the HD car: the finer new ones, or the first ones | NEW |
| CAR REFLECTIONS | Paint, chrome and glass mirror the real sky and street, normal or strong, and not one fixed picture | GAME |
| MOVIE LIGHT | Sun, sky and colours as in the cutscenes, by day. Goes with rain and snow | OFF |
| SATURATION | How strong the colours are, from black and white to very high | GAME |
| NIGHT LIGHT | How dark or bright the nights are, in five steps | GAME |
| SPEED BLUR | The sides of the picture streak outward at speed, as on the Xbox | ON |
| GLOW | Sunlit walls, cars and lamps glow over their edges, as on the Xbox | OFF |
| ROAD SHINE | How strongly roads and water shine | STRONG |
| VITA BUTTON ICONS | PlayStation buttons and Vita pictures, or the Xbox originals | ON |
| FAST SHADOWS | A cheaper shadow look, matched to each era's colours | ON |
| TIME OF DAY | Holds the clock at an hour you choose | GAME |
| WORLD LIGHTING, FLAT LIGHTING | Simpler light on the city | GAME, OFF |

Speed blur and glow are the port's own effects. They only run while you play, never in menus.

## Prototype files

If you have the Xbox prototype dated January 6, 2006:

- **MUSIC:** its recordings, or the retail music plus the songs that were cut.
- **VIDEOS:** its versions of the cutscenes.
- **DIALOGUE:** 22 spoken lines that differ from the finished game.

## Play around

- **SPAWN CAR**, with rows to make it drivable, put it on the ground or remove it again. **START CAR** changes the car you begin with.
- **CHARACTER:** play as someone else, at once or from the next load.
- **SWITCH ERA** between 1978 and 2006.
- **FREE CAMERA** with modern or original controls, and a row to bring the player to the camera.
- **CHEATS:** indestructible cars, infinite ammo and nitro, invincibility, weak police cars, free garage, all weapons, all vehicles, always night and more.

## Speed settings

- Traffic and pedestrian density (50 % by default), draw distance, shadows and shadow distance, detail level, particles, smoke, litter and debris.
- **PROPS:** how many broken objects may move at once, and for how long. Their physics are the original's.
- **60 HZ GAME TICKS** (on by default): the game's clock runs at 60 steps a second, not 120, which saves a lot of work. A group of rows called AT FULL RATE keeps police, chases, races, weapons, traffic lights and effects at the original's timing.
- **REAL-TIME GAME SPEED** (on by default): when the fps drops, the game skips pictures instead of running in slow motion.
- Render size in the game and in menus, menus at 30 fps, and which core does what.

## For testing

- Frame rate display, a log file, and snapshots of the game that can be replayed on a PC.
- A freeze report: after 8 and 20 seconds without a new picture, the port writes down what every thread was waiting for.
- A line on the screen whenever shaders are being compiled.
