# Playing: the details

[The README](../README.md#playing) has the installation, the first game and
texture packs.

## N64 speed

**Core Options > Game Speed** chooses between **Full speed**, which leaves out
most of the console's slowdown, and **N64 speed**, which brings much of it back
with the load times.

A few games would play too fast at full speed, or stop. For them drawing takes
its time there too.

At N64 speed:

- These take about the time they took on the console: the CPU's instructions,
  caches and memory accesses, cartridge transfers (PI), reading the controllers
  and EEPROM saves (SI), the graphics and audio processor's run time and stalls
  (RSP) and the length of a video field (VI). Drawing time (RDP) is an estimate.

Audio output (AI) takes the console's time at both speeds. At full speed a second
of sound is 60 fields (50 for PAL), so that sound and picture stay together.

## Less delay with Run-Ahead

With **0.5.0 and RetroArch 1.11.0 or later**, Single Instance Mode and
Preemptive Frames take back writes to Memory Paks, cartridge saves and the
Game Boy save in a Transfer Pak when RetroArch replays a frame.
**Leave both off for 64DD disks.** Disk writes stay on the disk even when
RetroArch takes a frame back.

**Turn off Run-Ahead and Preemptive Frames** on core versions 0.4.0 and
0.3.0, or on any core version with RetroArch older than 1.11.0.
A game can see a save written by a frame RetroArch took back. For example,
Namco Museum 64 can make two notes on a Memory Pak or fail to make one.
Loading a savestate leaves the save file alone.

RetroArch can hide the frames a game itself takes to answer a button. Under
**Settings > Latency**, set **Run-Ahead** to **Single Instance Mode** and the
number of frames to **1**. Try more as long as the start of a movement does not
jump. Every frame costs the time of another emulated frame. Some games, such as
Paper Mario, can answer in the very next picture and have nothing to hide.

This core cannot run twice. If you choose **Second Instance Mode**, RetroArch
shows a message and goes on with one instance. In RetroArch 1.11 through 1.19,
for Single Instance Mode turn on **Run-Ahead to Reduce Latency** and turn off
**Use Second Instance for Run-Ahead**, which is on at first.

From version 0.4.0 on, most games answer one frame sooner by themselves. If you
chose the number for an older version, set it one lower; if it was 1, turn
Run-Ahead off.

## Transfer Pak

To play with a Game Boy cartridge in player 1's Transfer Pak, load both files
as the "Cartridge and Game Boy Cartridge (Transfer Pak)" subsystem (RetroArch:
Load Core, then the subsystem's entry in the main menu; or
`--subsystem n64_cart_gb <n64 rom> <gb rom>`). Plain, MBC1, MBC2,
MBC3, MBC5, HuC1 and HuC3 cartridges work, MBC3's with their clock; HuC3's
clock, infrared ports and the camera do not. The Game Boy save is its own
`.srm` file, named after the Game Boy ROM; another emulator's save works if it
is copied there, with the clock if that emulator appends it.

## Converting a texture pack

From version 0.4.0 on, most packs are used [as you download
them](../README.md#add-a-texture-pack). Converting is needed for Glide64 packs
(`.dat`), and for every pack with ParaLLEish 0.3.0 or older. The converter also
checks that the pack is labelled for your game.

1. **Install Python 3** from [python.org](https://www.python.org/downloads/)
   (most Linux systems have it already). For Glide64 packs and packs made of
   picture files, the converter also needs Pillow. On Windows, install it with
   `py -m pip install pillow`; on Linux, install your system's package, such as
   `python3-pil` on Ubuntu and Debian.
2. **Get the converter.** On
   [the project's page](https://github.com/aurokin/parallel-n64), choose
   **Code > Download ZIP** and unpack it. The converter in the source code of
   0.3.0 and older stops on Windows with most kinds of pack; this one does not,
   and those versions can read its packs too.
3. **Unpack the texture pack** and find the folder with the `.hts`, `.htc` or
   `.dat` file, or the folder full of pictures, which usually has the game's
   name.
4. **Convert it.** Open a terminal in the unpacked source code and run this as
   one line, with your own paths. The folder after `--install` is RetroArch's
   System folder (**Settings > Directory > System/BIOS**).

   Windows:

   ```bat
   py tools\hts2phrb.py --cache "C:\Packs\SUPER MARIO 64" --rom "C:\Games\Super Mario 64.z64" --install "C:\RetroArch-Win64\system"
   ```

   Linux:

   ```sh
   python3 tools/hts2phrb.py --cache ~/packs/"SUPER MARIO 64" --rom ~/games/"Super Mario 64.z64" --install ~/.config/retroarch/system
   ```

   For a Glide64 pack, add `--accept-glide64-pow2-padding` at the end. Glide64
   does not store the original size of a texture, so some pictures can come out
   at the wrong size; take another form of the pack if there is one.

When it is done it prints `installed:` and where the pack is now. If the
converter says that the pack is labelled for another game, use the version of
the game that the pack was made for. If you are sure that it fits, run it again
with `--force-target` at the end. [Texture packs in detail](../assets/TEXTURE_PACKS.md) has the rest.

## Moving saves from ParaLLEl N64

The core reports `ParaLLEish` and builds as `paralleish_libretro.<ext>`.
With RetroArch closed, copy existing files from `ParaLLEl N64/` to
`ParaLLEish/` under your savefile and savestate directories. Copy per-core
configuration/override folders in the same way, and update any explicit
core paths from `parallel_n64_libretro.<ext>`. Keep backups of the old
folders. Savestate bytes and core-option keys (`parallel-n64-*`) are unchanged;
texture packs still use `system/parallel-n64/hires/`.
