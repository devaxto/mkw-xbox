# Installing Mario Kart World: Pit Stop on a PS5

Pit Stop runs Mario Kart World on a jailbroken PS5 from **your own copy of the game**. The release has no part of the
game in it: the title is built from your dump, either **on the PS5 itself** (no PC needed) or on a PC that sends the
result to the console. Both give the same `eboot.bin`.

To update an installed copy (a new Pit Stop release, or a newer version of your dump), see
[updating.md](updating.md).

## What you need

- **A jailbroken PS5** running a payload loader (`etaHEN` or `elfldr`), `kstuff`, and **ShadowMountPlus 1.7 Beta 5**
  or newer, which registers homebrew titles in `/data/homebrew/`.
- **Your own Mario Kart World dump**, version **1.8.0** (preferred) or **1.0.0**, dumped from your own Nintendo Switch 2:
  a folder with `exefs/` and `romfs/` (or `romfs.nup`), decrypted. A console dump that keeps the 1.8.0 update in
  `updates/917504/` beside the base game is used as it is.
- **A way to copy files to the PS5**: an FTP client (FileZilla, WinSCP) and an FTP server on the console, or a USB
  drive formatted **exFAT**.
- **The Pit Stop placeholder release**: `mkw-pit-stop-<version>-ps5-placeholder-PPSA99193.zip`.

## 1. Install the placeholder title

1. Unzip the placeholder release. It holds one folder, `PPSA99193`.
2. Copy that folder to `/data/homebrew/` on the PS5, so that `/data/homebrew/PPSA99193/eboot.bin` exists.
3. Let ShadowMountPlus register it, then start **Mario Kart World: Pit Stop** from the home screen. It shows
   **Game files missing**: that is the placeholder, waiting for the game to be built.

## 2a. Build on the PS5 (no PC)

The placeholder can build the game itself. Its screen says **No PC? Press Triangle to build the game on this PS5 from
your dump.** (A placeholder without that line was made without the builder: use 2b, or a newer release.)

### Put your dump on the console

Copy the dump folder somewhere the PS5 can read it:

- **Internal storage**, over FTP: for example `/data/mkw/` with `exefs/` and `romfs/` inside (or the whole console
  dump with its `updates/917504/`). This is the fastest to build from and play from.
- **A USB drive** (exFAT): the same folder anywhere on the drive.

A **`.nup` dump** works too: copy the `.nup` file itself anywhere on the console or a USB drive, with its update
inside it if it has one.

The game is **played from the dump as it is: nothing is copied** (of a `.nup`, only the ~70 MB ExeFS is copied into the
title), so leave it where it is after the build. A dump on a USB drive needs the drive connected whenever you play.

### Build

1. Start **Mario Kart World: Pit Stop**. On the **Game files missing** screen, press **Triangle**.
2. Choose your dump. The list starts with the console's storage (`/data`, USB drives, extended storage):

   | Button | Action |
   | --- | --- |
   | D-pad or left stick | Move |
   | L / R | Move ten at a time |
   | Cross | Open the folder, or choose the `.nup` dump |
   | Circle | Back to the folder above (from the storage list: leave) |
   | Square | Build from the folder you are in |

   A folder that holds the game shows **Mario Kart World 1.8.0** (or 1.0.0) beside its name. Open it: the bottom of
   the screen then says **Mario Kart World 1.8.0 found here**. Press **Square**. For a `.nup` dump, select the file and
   press **Cross**: its version is read from it.
3. Check the confirmation (the version, the folder, the free space: about 800 MB is needed) and press **Cross**.
   The PS5 does not let a title read the free space on every console; the screen then says **Free space could not
   be read** and the build is still allowed, so make sure about 800 MB is free.
4. The build runs: it lifts and compiles the game's code, links and signs `eboot.bin`, then translates and compiles
   the game's 11,604 shaders. The screen shows the step, a progress bar, the time so far and an estimate of the time
   left. On a base PS5 it takes **about 17 minutes**. Keep the console on and the screen open; **Circle** asks before
   stopping.
5. On **Build complete!**, press **Cross**, then start **Mario Kart World: Pit Stop** again. The game starts.

If the build fails, the screen gives the reason. **Cross** goes back to the folder list to try again.

## 2b. Build on a PC

A PC on the same network builds the title and sends it to the waiting placeholder. This works from a dump folder or a
`.nup` file.

- **Windows 10 or 11 (64-bit)**: download `mkw-pit-stop-<version>-ps5-builder-windows-x86_64.zip`, unblock it
  (**Properties**, tick **Unblock**), and extract it to a short folder with about 30 GB free, such as `C:\PitStop`. Run
  `mkw.exe`, choose your dump under **Game files**, type the IP the PS5 screen shows into **PS5 IP**, and press
  **Build for PS5**.
- **Linux or WSL2** (Python 3, `clang` and `lld` 18 or newer): unpack
  `mkw-pit-stop-<version>-ps5-builder-linux-x86_64.tar.zst` and run:

  ```bash
  python3 prepare_ps5.py --source /path/to/your/mkw-dump --send <PS5_IP>
  ```

Leave the placeholder screen open: it shows the PC's progress, then **Receiving from PC builder...** and **Transfer
complete!**. Press **Cross** and start the title again.

If your dump is already on the console, tick **My game files are already on the PS5** (Windows) or pass
`--console-game /data/mkw` (Linux), so only the game code and shaders are sent. Without a network, **To a USB drive**
writes the whole title to `homebrew/PPSA99193` on an exFAT drive.

## Playing

- **Options + touchpad click** opens the **Pit Stop** settings overlay at any time in game.
- Settings are kept in `mkw.ini` in the title folder; saves are kept on the console. Neither is touched by a rebuild.

## When something goes wrong

| What you see | What to do |
| --- | --- |
| No **Triangle** line on the placeholder screen | That placeholder has no builder in it. Use a newer placeholder release, or build on a PC (2b). |
| The folder list shows no game | Open the folder that holds `exefs/` and `romfs/` (or `updates/`), or select the `.nup` file. |
| "(not a dump of a version this build knows)" beside a `.nup` | The package is not Mario Kart World 1.0.0 or 1.8.0, or not a decrypted dump. |
| "the RomFS has N files ... an incomplete copy" | The copy of `romfs/` is missing files: copy it again. |
| "the RomFS ... is another version's than its exefs/main" | The `exefs/` and `romfs/` come from different versions: copy both from the same dump. |
| **Game files missing** again after a build | The dump (folder or `.nup`) was moved, renamed or unplugged: put it back, or build again from its new place. |
| The PC builder stays on **Waiting for connection** | Check the IP and that the PC and the PS5 are on the same network. |

To report a problem, open an issue at https://github.com/exploitizm/mkw-pit-stop/issues with the console kernel log
(`klog`) and, for a PC build, `logs/setup.log` from the builder folder.
