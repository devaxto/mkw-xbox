# Updating Mario Kart World: Pit Stop on a PS5

There are two kinds of update: a **new Pit Stop release** (the port itself), and a **newer version of your game dump**
(for example 1.0.0 to 1.8.0). Either way the game is built again from your dump, on the PS5 or on a PC, as in
[installation.md](installation.md). Your saves and your `mkw.ini` settings are kept.

## A new Pit Stop release

### Built on the PS5

1. Unzip the new placeholder release (`mkw-pit-stop-<version>-ps5-placeholder-PPSA99193.zip`).
2. Copy its `PPSA99193` folder over `/data/homebrew/PPSA99193` on the console, replacing the files that are there. This
   puts the new placeholder's `eboot.bin` and its `builder/` folder in place of the game built by the old release.
3. Start **Mario Kart World: Pit Stop**. It shows the placeholder's **Game files missing** screen.
4. Press **Triangle**, open the same dump folder as before, press **Square**, then **Cross**. The build takes about
   17 minutes, as the first time.

The dump stays where it was; nothing in it changes.

### Built on a PC

Unpack the new builder over your builder folder and build again as in [installation.md](installation.md) (2b):
**Build for PS5** on Windows, `prepare_ps5.py` on Linux. Steps whose inputs did not change, such as the RomFS, are
skipped, and only the changed files are sent. The PS5 receives files only while it shows the placeholder's screen:
if the release notes say so, install the new placeholder first (steps 1 and 2 above), start it, and build from the PC
while its screen is open.

## A newer version of your game

Pit Stop builds the newest version it finds in your dump folder: 1.8.0 before 1.0.0.

1. Add the update to your dump. A console dump keeps it in `updates/917504/` (with its own `exefs/` and `romfs/`)
   beside the base game; that layout is used as it is. A folder with only the updated game works too, and so does a
   `.nup` dump that holds the base game and its update.
2. Build again: on the PS5 with **Triangle** (choose the dump folder: it now shows **Mario Kart World 1.8.0**), or on
   the PC with your updated dump.

The version of the game decides which build you get. The built title only plays with the version it was built from,
so keep that copy of the game where the build found it.

## Moving the dump

The title plays the game from the dump the build used (the folder, or the `.nup` file). To move the dump (for example
from a USB drive to internal storage), move it, then build again from its new place on the PS5. That also points the
title at its new place.
