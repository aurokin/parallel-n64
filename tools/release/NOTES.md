ParaLLEish is a Nintendo 64 core for RetroArch with accurate low-level
graphics (paraLLEl-RDP, Vulkan), sharper-than-console 3D and texture packs.

**New since 0.2.0**

- **Smoother at full speed**: seven games show more new pictures a second. They
  play no faster, and they need somewhat more CPU work. Measured in play on the
  USA versions:
  - **Perfect Dark**: about 40 instead of 20.
  - **GoldenEye 007**: about 52 instead of 32.
  - **Quake II**: about 59 instead of 53. The demo after its title screen does
    play faster, because it moves on with every picture.
  - **Jet Force Gemini**: about 29 instead of 24.
  - **Star Wars: Rogue Squadron**: about 20 instead of 16.
  - **Banjo-Tooie**: a steady 30 instead of 28 to 29.
  - **Star Fox 64**: slightly fewer dropped pictures.
- **Perfect Dark (Japan)** no longer freezes about 20 seconds after it starts.
- **Jet Force Gemini** no longer stops when you load a savestate made at full
  speed in N64 speed. States saved with older versions work too.
- **Texture packs**: the soft edges of glows and lightning are no longer cut off,
  such as the fairies in Ocarina of Time and Majora's Mask and the lightning in
  Paper Mario's storybook.
- **N64 speed**: drawing, loading textures and the display's own memory traffic
  now take console time, partly estimated, so some games slow down more, as they
  do on a console.
  In our test runs of about 50 seconds each, Yakouchuu II showed about a quarter
  fewer new pictures a second than in 0.2.0, and Perfect Dark and Nintama Rantarou
  64 about a fifth fewer. It depends on the scene, and most other games we
  compared changed little. Ocarina of Time's file menu now runs at about 30
  pictures a second, as on a console, instead of 60; play stays at 20.
  - Taken from measurements on real consoles: wide shapes, clearing the screen,
    one of the two ways to load a texture, and how much memory the display reads.
  - Estimates: narrow shapes, copying pictures, the other way to load a texture,
    and in most drawing modes how much other memory traffic holds the drawing up.
    Hidden parts of a scene count as if they were drawn, which is too much.

**Which file**

- `linux-x86_64`: most Linux PCs (glibc 2.35 or newer, such as Ubuntu 22.04)
- `linux-aarch64`: 64-bit ARM Linux
- `windows-x86_64`: Windows, 64-bit

Each archive has the core, its RetroArch info file, `INSTALL.md`, the licenses
and the source revision.
You need RetroArch with its video driver set to `vulkan`.

**What has been tested**

- **Linux on x86-64** is where ParaLLEish is developed: the full test suite and
  many games run there, on real graphics cards.
- **Windows**: no game has been run on a real Windows PC yet. Super Mario 64 ran
  in Wine only, with RetroArch 1.21.0 and software graphics, and gave the same
  picture as on Linux.
- **Linux on ARM**: no game has been run on a real ARM machine yet. The CPU tests
  pass on one. Super Mario 64, Ocarina of Time and GoldenEye ran under ARM
  emulation with software graphics and gave the same pictures as on x86-64
  Linux.

Reports from Windows and ARM are welcome.

**Good to know**

- 3D is drawn at 4x on a graphics card and 2x on integrated graphics. The
  console's own picture is one option away (**Upscaling: 1x**).
- An installed `.phrb` texture pack is used without turning anything on.
- **Game Speed** chooses between full speed (default) and **N64 speed**, which
  brings back much of the console's slowdown and load times for about twice
  the CPU work. Heavy games may drop frames on slower devices. Parts of its
  model are estimates, and it does not cover all of the console's timing yet.

**Games that did not run on by themselves**

We start 409 titles automatically at full speed and let each run for about 80
seconds of game time, with the same few button presses for all. That shows
whether a title starts and keeps going, not whether it can be played through.
395 ran on without a sign of failure, the same ones as in 0.2.0; eight of them
were run again with a Controller Pak, because without one they wait at a prompt.
The other 14:

- **NBA in the Zone '98**, **Beetle Adventure Racing!** (USA and Japan),
  **Destruction Derby 64**, **64 Oozumou 2**, **Space Invaders**, **Midway's
  Greatest Arcade Hits Volume 1**, **Custom Robo** and **Custom Robo V2** only
  needed other button presses: with those, all nine got further when we tried it
  shortly before 0.1.0.
- **Mario no Photopie** stops at an error about its SmartMedia card, which
  ParaLLEish does not provide. Whether anything else is wrong is not known.
- **Wide-Boy64 AGB** and **Wide-Boy64 CGB** are adapters for handheld hardware,
  which is not emulated; that is probably why AGB's picture stands still and
  CGB's stays blank.
- **Top Gear Rally 2** (USA) goes black after about 41 seconds and makes no new
  picture.
- **Jangou Simulation Mahjong Dou 64** (Japan) goes black after about 45 seconds
  and stays black; probably a bug of the game itself, not proven.

The last two do the same in 0.2.0.

New in this version: we also ran the 409 titles for about 80 seconds each at N64
speed. None stopped there that did not also stop in 0.2.0.

**Known limits**

- **Known problem in N64 speed:** FIFA Soccer 64 (USA) stays black. It was already
  so in 0.2.0. At full speed it runs.
- **Known problem in Top Gear Rally 2 (USA) at full speed:** in our automatic run it
  goes black after about 41 seconds and makes no new picture. It does the same in
  0.2.0. At N64 speed it kept going for the whole 80 seconds.
- **Known problem in Pro Mahjong Kiwame 64 (Japan):** with a Memory Pak in
  controller 1 it hangs after about 30 seconds, at either speed; at full speed
  RetroArch stops responding too. Without one, which is the default, it runs.
- **Homebrew made with libdragon** can hang at full speed when it starts a transfer
  from the cartridge right after writing to the cartridge. So far this was seen only
  in libdragon's own test program; no game was tried. With **Game Speed** set to N64
  speed, that program runs to its end.
- **Too little free video memory**: at 4x, which ParaLLEish chooses by itself on
  graphics cards with 4 GB or more, it needs about 1.5 GB of free video memory, and
  more with a texture pack. If other programs have taken too much, the game may close
  when it starts. Close them, or choose a lower **Upscaling**: 2x needs about 0.7 GB
  and 1x about 0.4 GB. 8x needs about 4.5 GB. These are estimates from software
  graphics, not measured on a real graphics card.
- **Windows, texture packs**: the pack converter does not run on Windows yet;
  convert the pack on Linux. Packs are also not found if the path to RetroArch's
  system folder has letters such as ü or ł in it; use a folder with plain English
  letters.
- **Texture packs**: background pictures that a game copies to the screen in
  strips, such as the houses in Ocarina of Time, can cost some speed when they
  come from the pack.
- **Texture packs**: a pause menu that the game draws over a copy of its own
  screen still has the original room behind it.

**If you use texture packs**

The converter, `tools/hts2phrb.py`, is in the source code, not in the downloads
below; [the README](https://github.com/aurokin/parallel-n64#playing) shows how to
use it. If you converted these packs with a converter from before
0.2.0, convert them again:

- Packs made with GLideN64's alternative palette checksum setting. The
  converter knows three such packs by itself; for any other, add
  `--ci4-palette-keys alternative`.
- **Paper Mario Redone HD**. The pack has a wrong picture for the distant floor of
  Star Haven, which turns it orange; the converter leaves it out.
