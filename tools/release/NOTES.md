<!-- To editors: this is the draft for 0.4.0. Add a line to "New since 0.3.0" in the
commit that lands a change. The release workflow refuses notes that still have a
comment: before the candidate, delete this one and settle the ones below. -->

ParaLLEish is a Nintendo 64 core for RetroArch with accurate low-level
graphics (paraLLEl-RDP, Vulkan), sharper-than-console 3D and texture packs.

**New since 0.3.0**

<!-- One entry for each change a player can notice. -->
- **Windows, texture packs**: the pack converter now runs on Windows, and packs are
  found in any folder, also when its path has letters such as ü or ł in it. The
  same change was made for the 64DD's IPL file; that one has not been tried yet.
- **Linux on ARM**: the CPU choice **Dynamic Recompiler** is gone, because it crashed
  or gave wrong results in some test programs. If you had chosen it, ParaLLEish now
  uses the default, **Block JIT**.
- **No picture**: if the graphics driver lacks something that ParaLLEish needs, the
  screen and RetroArch's log now say what, instead of staying black.
- **N64 speed** is closer to the console's drawing time, which was too short.
  Games that draw a lot slow down more with it: against 0.2.0, Yakouchuu II
  shows about a quarter fewer new pictures a second, Perfect Dark and Nintama
  Rantarou about a fifth, Ocarina of Time and South Park Rally about a tenth,
  most others about the same. This does not affect full speed, the default.
- **Perfect Dark (Japan)** no longer freezes a few seconds after it starts.
- **Jet Force Gemini** no longer stops with N64 speed after you load a state from
  a game started at full speed. States saved with older versions work too.
- **Nintama Rantarou 64** can no longer stop with N64 speed when its sound and
  its drawing meet at a bad moment.
- **Smoother at full speed**: these games show more new pictures a second in heavy
  scenes. The games themselves run no faster. They need somewhat more CPU work.
  - **Perfect Dark**: about 40 instead of 20.
  - **Quake II**: about 59 instead of 53. The demo after Quake II's title screen
    plays faster, too, because it moves on with every picture.
  - **Star Wars: Rogue Squadron**: about 20 instead of 16.
  - **Jet Force Gemini**: about 29 instead of 24.
  - **Banjo-Tooie**: a steady 30 instead of 28 to 29.
  - **Star Fox 64**: a few dropped pictures fewer.
  - **GoldenEye 007**: about 52 instead of 32.
- **Turok 2** no longer shows a stray line under the picture when upscaled.
- **Texture packs need no conversion**: extract a pack (`.hts`, `.htc` or a folder
  of pictures) into the `parallel-n64/hires` folder of RetroArch's system folder
  and start the game. A pack already in `Mupen64plus/cache` is found there. The
  game starts without waiting for the pack, and a message names the pack in use.
  A `.htc` pack is unpacked beside itself on its first start, which needs disk
  space. Project64 (Jabo) packs work too; if none of the pack's folders has the
  ROM's name, such as `SUPER MARIO 64`, put the pack into a folder with that name.
- **Texture packs that need more memory than the budget** show some textures with
  less detail instead of the game's own.
- **Texture packs**: soft glows fade out instead of ending at a hard edge, such as
  the fairies in Ocarina of Time and Majora's Mask and the lightning in Paper
  Mario's storybook.
- **Picture Shape** set to 16:9 now also applies when a game starts, not only when
  you change the option while it runs.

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
- **Graphics card**: ParaLLEish needs Vulkan 1.1 with 16-bit and 8-bit storage. If
  the graphics driver lacks one of them, the screen says which. On Windows, about an
  NVIDIA GeForce GTX 600, AMD Radeon HD 7700, Intel HD Graphics 520 or newer has them,
  with a driver from late 2018 or later. On Linux, Intel graphics have them from
  Broadwell (2014) on. This comes from public driver reports, not from our own tests.
- An installed `.phrb` texture pack is used without turning anything on.
- An installed texture pack is used without turning anything on.
- **Game Speed** chooses between full speed (default) and **N64 speed**, which
  brings back much of the console's slowdown and load times for about twice
  the CPU work. Heavy games may drop frames on slower devices. Parts of its
  model are estimates, and it does not cover all of the console's timing yet.

**Games that did not run on by themselves**

<!-- These are the results for 0.3.0. Replace them with the sweep of the 0.4.0 candidate. -->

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
  and stays black; probably a bug of the game itself, not proven. With a Controller
  Pak plugged in it goes on. At full speed its story text also almost stands still,
  because a load from past the end of the cartridge takes far too long. That one is
  ours.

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
- **Homebrew made with libdragon** may freeze at full speed when it starts a transfer
  from the cartridge right after writing to the cartridge: the picture stands still.
  So far this was seen only in libdragon's own test program, in 0.2.0 and 0.3.0 too; no
  game was tried. With **Game Speed** set to N64 speed, that program runs to its end.
- **RetroArch's Run-Ahead in Second Instance Mode** does not work with ParaLLEish:
  RetroArch turns it off after the game starts, and then crashes when you close it.
  The same happens with 0.2.0 and 0.3.0. Leave this setting off.
- **Too little free video memory**: at 4x, which ParaLLEish chooses by itself on
  graphics cards with 4 GB or more, it needs about 1.5 GB of free video memory, and
  more with a texture pack. If other programs have taken too much, the game may close
  when it starts. Close them, or choose a lower **Upscaling**: 2x needs about 0.7 GB
  and 1x about 0.4 GB. 8x needs about 4.5 GB. These are estimates from software
  graphics, not measured on a real graphics card.
- **Texture packs**: background pictures that a game copies to the screen in
  strips, such as the houses in Ocarina of Time, can cost some speed when they
  come from the pack.
- **With a texture pack**, some surfaces that the game draws as solid can turn
  see-through where the pack's picture is transparent. In 140 scenes from six games, the
  one case found is Mario Kart 64's Player Select, where the black panels behind the
  portraits are missing. Outside those scenes, the sky in Ocarina of Time shows thin
  dark lines along its seams with the Ocarina of Time Community Retexture pack. Earlier
  releases do both.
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
