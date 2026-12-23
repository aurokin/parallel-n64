<!-- To editors: this is the draft for 0.2.0. Text for a change that has not landed
stays in a comment like this one; when the change lands, take the text out of
its comment and delete the limit it removes. The release workflow refuses notes
that still have a comment, so delete this one last. -->

ParaLLEish is a Nintendo 64 core for RetroArch with accurate low-level
graphics (paraLLEl-RDP, Vulkan), sharper-than-console 3D and texture packs.

**New since 0.1.0**

- Less waiting between the CPU and the graphics code. On one AMD machine at 1x,
  each frame took 23 to 25% less time in Paper Mario, 18 to 21% less in Conker
  and 6 to 7% less in Super Mario 64. At 4x, where the graphics card sets the
  speed, there was no measurable change.
- Texture packs: a texture with several replacement images for different color
  palettes now gets the right one, such as a menu entry in Resident Evil 2 that
  was too bright.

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
  the CPU work. It now counts the time the console needed to draw, so some
  games slow down more than in 0.1.0. Parts of that model are estimates, and
  it does not cover all of the console's timing yet.

**Games that did not run on by themselves**

We start 409 titles automatically and let each run for about 80 seconds of game
time, with the same few button presses for all. That shows whether a title
starts and keeps going, not whether it can be played through. 397 ran on without
a sign of failure. The other 12:

- **NBA in the Zone '98**, **Beetle Adventure Racing!** (USA and Japan),
  **Destruction Derby 64**, **64 Oozumou 2**, **Space Invaders**, **Midway's
  Greatest Arcade Hits Volume 1**, **Custom Robo** and **Custom Robo V2** only
  needed other button presses: with those, all nine got further.
- **Mario no Photopie** stops at an error about its SmartMedia card, which
  ParaLLEish does not provide. Whether anything else is wrong is not known.
- **Wide-Boy64 AGB** and **Wide-Boy64 CGB** are adapters for handheld hardware,
  which is not emulated; that is probably why AGB's picture stands still and
  CGB's stays blank.

<!-- These are the results for v0.1.0 (c7a6f2c56); the nine got further on a build a few
commits older. Replace them with the sweep of the 0.2.0 candidate. The sweep calls a
title "frozen" when its last five pictures are the same, which a menu waiting for
a button also is: look at each one before naming it here. -->

**Known texture pack limits**

These don't affect the game itself, and setting **Use Texture Packs** to off
avoids all three.

- Some packs were made with GLideN64's alternative palette checksum setting,
  which isn't supported yet. With those, some textures stay original or show the
  wrong image. Seen with a Star Fox 64 pack: wrong letters in the dialogue.
- Large background pictures that the game loads in strips can stay original.
  Seen in Resident Evil 2: the title screen and room backgrounds.
- Some small textures can stay original even though the pack has them. Seen in
  Castlevania: Legacy of Darkness: the STATUS and GOLD labels and the frame of
  the health bar.

<!-- When the alternative palette keys land, delete the first limit above and use:

**If you use texture packs**

- Packs made with GLideN64's alternative palette checksum setting now work, but
  must be converted again with this version's `tools/hts2phrb.py`. It knows three
  such packs by itself; for any other, add `--ci4-palette-keys alternative`.
-->

<!-- When large pictures drawn in strips are replaced, delete the limit about background
pictures (Resident Evil 2 title screen and rooms). -->

<!-- When both Castlevania: Legacy of Darkness fixes land, delete the limit about small
textures (STATUS, GOLD, health bar frame). -->

<!-- When all of them are gone, delete the "Known texture pack limits" heading and its first
paragraph; until then, keep "all three" equal to the number of limits listed. -->
