# Everything we tried

The work always went in the same circle: measure on the Vita, find what costs the most, try something, measure again. Many ideas failed. They are written down here so that nobody has to repeat them, and because the failures taught us as much as the successes.

Builds are numbered R1, R2 and so on. Release 0.9 is build R489, release 0.9.1 is R496.

- [The way to 30 fps](#the-way-to-30-fps)
- [Month by month](#month-by-month)
- [What worked](#what-worked)
- [What did not work](#what-did-not-work)
- [Things that went wrong on the way](#things-that-went-wrong-on-the-way)
- [Still open](#still-open)

## The way to 30 fps

Each line compares two builds or two settings. The lines called *Driving* are averages over a drive; the others are the same place before and after. Different lines are different places, so they do not add up.

| Date (2026) | Build | Place | Before | After | What changed |
|---|---|---|---:|---:|---|
| October 14 | first | In a mission | | about 1 fps | The retail game starts, with wrong colours |
| October 15 | R59 | Pause menu | 5 | 30 | Shaders no longer carry a pixel test they do not need |
| October 15 | R61 | In a mission | | 2.7 | File reads kept in memory, matrix maths by hand |
| October 18 | R130 | A busy street | | 3.6 | First functions decompiled |
| October 20 | R218 | A busy street | 3.1 | 4.9 | Drawing moved to its own core, one frame behind the game |
| October 21 | R251 | Heavy traffic | 4.1 to 4.4 | 7.1 to 7.3 | One night of decompiled functions and cheaper hand-over between cores |
| October 27 | R331 | Standing, 25 % traffic and people | | 8.3 to 8.5 | 25 % density became the default; at 100 % it was 6.6 to 6.9 |
| October 29 | R353 | A busy street, 100 % traffic | 7.4 | 8.0 | First try of the cars on other cores |
| November 2 | R386 | Driving | | 8.9 | Sky, camera and player code decompiled |
| November 2 | R387 | Pause menu, map on | 15.9 | 24.4 | A slow kind of texture read removed from the shaders |
| November 6 | R409 | Driving | 9.0 | 14.6 | The game's clock at 60 steps a second, not 120 |
| November 10 | R413 | Driving | 13.4 | about 16 | Car parts and the sound mixer moved to core 3 |
| November 12 | R431 | On a bridge, standing | 14.0 to 14.7 | 15.1 to 16.3 | Faster helper code for everything still translated |
| November 16 | R444 | A cutscene with much traffic | 14.4 | 14.9 | Car boxes that cannot touch are skipped |
| November 21 | R450 | A recorded drive, replayed | 19.4 | 19.8 | Several smaller steps together |
| November 24 | R456 | One spot | | 1 to 3 more | Fast shadows: 170 to 200 fewer draws a frame |
| December 11 | R459 | Driving, full view | 12.7 | 16.4 | Cars on their own core, switched off and on |
| December 11 | test | Parked, full view | 12.3 | 16.1 | The car job writes its results straight where they are needed |
| December 14 | R462 | 56 places on two drives | 17.4 | 22.5 | Cars on their own core, similar draws share their set-up, water and other parts by hand |
| December 18 | R469 | Garage with a car shown | 12.0 | 19 to 20 | Menu draw passes on the draw core |
| December 20 | R472 | Start of the game, night | 18.4 | 26.1 | The draw list's sort and night shaders handled by hand |
| December 22 | R476 | Police crashes, the slow streets | 12.6 | 21.8 | One wrong refusal in the ground check |
| December 23 | R480 | After a long session | 21.0 | 23.8 | Textures no longer copied again every frame |
| December 23 | R480 | Start area, night | 25.3 | 29.8 | The same repair, simpler fog in the shaders, light glows by hand |
| December 24 | R483 | A slow 2006 street | 20.6 | 24.1 | The car job on core 3 instead of core 1 |

All on one Vita, with its processor at 500 MHz.

## Month by month

### October 14 to 31: from a black city to 8 fps

- **October 14 and 15.** The game started, but the city was black, cars were cyan and the music came in bursts. One wrong way of clearing the screen made the city black. Files were kept in memory instead of being opened thousands of times. By the night of the 15th, the cars had their right colours.
- **October 16 to 18.** The first of the game's functions were turned from translated machine code into readable C, each one tested against the original. The options menu inside the game was born, so that every idea could be switched on and off while playing.
- **October 19 and 20.** Drawing moved to its own core. For two days the camera crept closer to the car the faster it went. The game was changing data that the drawing still read. Copying those pieces first fixed it, and a busy street went from 3.1 to 4.9 fps.
- **October 21 and 22.** vitaGL went out and our own renderer came in. We also tried to run the whole game step beside the drawing. It worked for a while but was slower: 2.8 fps against 4.8.
- **October 23 to 25.** Drawing went from core 3 to core 2. After two runs of our own profiler no app would start any more, even after a restart. From then on it had to be switched on by hand.
- **October 26 to 31.** Many small jobs were tried on other cores: sky, cars, traffic AI, ground. Most won nothing, because core 0 lost as much time handing the work over as it saved. Headlights, blurry walls and rainbow reflections on the cars were fixed.

### November 1 to 13: twice as fast

- **November 2.** The game froze each time the player sat down in a car. Switching rows in the menu one by one found it: a mistake in our new camera code. The pause menu, slow for days, got its speed back.
- **November 3.** Files are read beside the game instead of stopping it. The worst frame of a drive fell from 496 to 214 ms.
- **November 6.** The largest single step: the game's clock at 60 steps a second instead of 120. It also broke a lot. The camera turned slower, distant cars crept, police cars wobbled. About ten revisions in the next week repaired most of it.
- **November 10 to 13.** Car parts and sound went to core 3. Joining many draws into one was tried and lost 5 fps and the HUD. Windows and graffiti that flickered on walls were fixed. The game's own blur and glow, which cost up to 10 ms of GPU time, could be switched off.

### November 14 to 30: learning to measure

The frame rate hardly moved in these two weeks: about 16 fps on a drive. Gains had become so small that ordinary drives could not show them any more, so most of the work went into measuring and into faults.

- **November 14 to 17.** A drive can be recorded and played back exactly, so two builds can be compared on the same frames. A stutter every two seconds turned out to be our own test tool asking the memory card for a file. *Real-time game speed* was built: when the fps drops, the game now skips frames instead of going into slow motion.
- **November 18 to 21.** The busiest functions were placed next to each other in memory. The draw core got 1.65 ms a frame faster without a changed line of code. Police reacted too late at 60 steps a second; this was fixed.
- **November 22 to 26.** The price of the looks was measured. Full view distance against 200: 14.4 and 20.0 fps. Full shadows against simple ones: about 3 fps. *Fast shadows* came from this. They look the same as full shadows and leave out up to 200 draws a frame.
- **November 27 to 30.** With the car parked and full view, putting the cars on their own core made things slower: 16.5 fps without, 12.6 with. While driving it is the other way round, but that was only measured in December. Five ideas for more speed went through a review, and all five were sent back.

### December 1 to 10: a break

No tests on the Vita. The last build of November waited on the memory card.

### December 11 to 25: from about 16 to 20 or 30 fps

- **December 11 to 14.** The car job was rebuilt twice, and similar draws began to share their set-up. Over 56 places on two drives: 17.4 to 22.5 fps.
- **December 15 to 22.** The heaviest functions left were written again by hand: animation, collisions, water, sprites, prop physics, visibility. One wrong refusal in the ground check was found too: police crashes went from 12.6 to 21.8 fps.
- **December 22 to 25.** Rain, snow, wet roads, our own glow and blur, PlayStation buttons and the new menu. A fault that made long sessions slower was found and fixed.

### December 26 and 27: release 0.9.1

- **The first start.** Release 0.9 sat on a black screen for about 95 seconds, because it made 512 empty folders on the memory card before the first picture. Now it takes about 4 seconds to the loading screen.
- **The HD look.** New models of TK and his first car, measured against eight pictures from the cutscenes, plus the cutscenes' light and cars that mirror the real street.
- **The black square around the steering wheel,** reported by a player. The Xbox can leave out the empty points of a picture with a setting the port had never read. Only the insides of the cars rely on it.

## What worked

**Replacing the Xbox at the level of its functions.** The first port, of the 2006 prototype, imitated the Xbox's graphics chip and never passed 5.5 fps. Starting again on Xita's method, with the finished game, was the best decision of the project.

**Our own renderer.** vitaGL got the picture on the screen. Later, going to GXM directly removed most of the cost of each draw.

**Moving whole stages to other cores.** Drawing runs one frame behind the game, on its own core. It works because the stage is large and the game does not wait for its result.

**Rewriting by hand, with proof.** Road contact, ground checks, collision pairs, prop physics, car handling, animation, water, particles, light glows, the draw list's sort, visibility, sound. Usually 2 to 7 times faster than the decompiled version, and equal down to the last bit.

**Snapshots.** One button saves the game's whole memory. The same frame can then be replayed on a PC as often as needed. Nearly every speed-up began with a snapshot of a slow moment.

**Halving the game's clock.** The largest single gain, and the one with the most side effects; see below.

**Placing the code.** Ordering about 1,900 of the busiest functions next to each other in memory made the draw core faster without changing a line of code.

**Looking at the settings first.** More than one "this build is slower" turned out to be a changed option, the time of day in the game, or a session that had run for an hour.

## What did not work

| Idea | What happened |
|---|---|
| **Joining many draws into one** | The HUD disappeared and driving fell from 14 to 9 fps: joining far-apart pieces made huge vertex ranges. Replaced by sharing the set-up between similar draws |
| **Running the whole game step beside the drawing** | The game changes data the drawing still reads. Making it safe cost more than it gained. Tried in several forms, closed each time |
| **Traffic AI on its own core** | At low traffic it lost: 8.5 to 9.1 fps against 9.3. Starting the job and collecting its results cost about as much as the work |
| **Cutting loops into small jobs** | Most lost. A job has to be large, or the waiting at its end eats the gain |
| **Copying memory pages on the first write** | The check on every write cost 8 to 9 % of core 0 before it did anything useful |
| **Protecting memory with kubridge** | 57 to 245 microseconds for each call. Copying the data was cheaper |
| **Building with recorded profiles (PGO)** | Three separate traps in the tool chain made it do nothing, silently. It works on paper now, but was never compared on the Vita |
| **Smaller code for the draw core (-Os)** | No gain |
| **Leaving out tiny objects** | Only about 4 draws a frame were small enough |
| **Converting the game's files beforehand** | Worth about 0.1 ms a frame. Reading converted files would take longer than converting them |
| **Moving car handling to the GPU** | The game needs the result within the same step, and there is little maths in it |
| **Using the PC version instead** | The same engine with the same work, and 5 to 9 months to get back to where we were |
| **Rewriting the whole engine** | Estimated at 50 to 85 weeks of work. Paused |
| **The game's own glow and blur** | 15 ms of GPU time, the glow in the wrong place, and the pause menu at 20 fps. We made our own, which look like the Xbox's |
| **Drawing smaller and enlarging** | Works and is in the menu, but by day the processor is the limit, not the GPU |

## Things that went wrong on the way

<img src="../images/broken-cyan-cars.jpg" width="49%" alt="October 14: cars in bright cyan and black in front of a dark city"> <img src="../images/broken-haze.jpg" width="49%" alt="October 14: the whole picture under an orange haze">

**Cyan cars and orange haze, October 14.** One kind of shader instruction wrote to the wrong register. Five shaders were affected.

<img src="../images/broken-wet-ground.jpg" width="60%" alt="December 23: the ground is covered in pink, green and white noise">

**The first rain, December 23.** Perfect on the PC, coloured noise on the Vita. The Vita's shader compiler reads one texture instruction as a shadow test when it gets four numbers instead of three. The PC compiler gives no warning.

**Half speed, double speed.** With the clock at 60 steps, the game's walking was too slow, traffic crept, race lights took twice as long, automatic weapons fired up to 1.5 times too fast, and police noticed you late. Each of them counted steps in its own way, and each needed its own repair.

**A game that got slower by the hour.** After 70 minutes the port copied 181 KB of textures every frame while standing still. The table that remembers them put too many in the same spot, and they pushed each other out.

**Freezes in the first hand-written functions.** The game switches between its threads at certain points and expects its stack to look exactly as in the original. Two functions did not leave it that way. There is now a test for it.

**Crashes at 12 fps.** The fast ground check refused every map tile whose header crossed a memory page. In a few streets that was nearly all of them, so every car fell back to the slow version.

**Music that skipped a track every second.** The decoder's buffer was half as large as one block of music.

**Cutting corners with props.** To save time, only four broken objects could move, for one second each. Their physics are now fast enough to run as in the original, and the limits are only a choice.

## Still open

- More fps in police crashes, the deep city and the slowest 2006 streets.
- Building each city block's scenery once when it is loaded, instead of going through it every frame. On paper the largest gain left.
- One freeze on foot in 2006, seen once.
- Checking race opponents and the 2006 chase at 60 steps a second against the original.
- Profile-guided builds, trained on the final code.
- Tests on more than one Vita.
