DPL VITA FILES - makes the game files for the PS Vita port of Driver: Parallel Lines

You need Windows 10 or 11 and your own disc images. This program contains no game files and downloads nothing.

1. RETAIL GAME (needed to play)
   Xbox, USA / Europe (English, French, German, Spanish, Italian). Its program (default.xbe) is dated February 15, 2006, 13:27.
2. PROTOTYPE (optional: its own videos, music and spoken lines)
   The Xbox prototype of January 6, 2006, 14:38.
   Choose one of:
     - only its videos and music, as separate files (1.5 GB)
       Leave the box "also its spoken lines" ticked (8 MB more): without them the port has no DIALOGUE row.
     - the prototype's own disc files, unchanged (3.0 GB)
   The port plays the same videos, music and spoken lines from either one. If both are there, it uses the disc files.
3. Choose where to make the folder DPLVita and press "Make the files".

Images: .iso, .xiso, .bin or .cue. A folder with the disc's files works too. Unpack .7z / .zip / .rar first.
The program says at once if an image is the wrong version, and checks every file it makes.
You can press Stop: the next run goes on from there. Nothing else in the folder is touched.

ON THE VITA
   Copy the folder DPLVita to ux0:data/ (USB or FTP). It then looks like this:
     ux0:data/DPLVita/game/    default.xbe, driver4.img, driver4.L00 ... driver4.L08
     ux0:data/DPLVita/proto/   small lists (.tsv), and videos/ + music/ + speech/, or driver4.img + driver4.L00 ... L07
   In the game: SELECT + CIRCLE opens the port's menu. On its SPECIAL page the rows MUSIC, VIDEOS and
   DIALOGUE choose RETAIL or PROTOTYPE. 22 lines differ in the prototype; every other line stays the retail one.
