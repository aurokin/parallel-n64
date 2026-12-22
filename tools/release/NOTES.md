ParaLLEish is a Nintendo 64 core for RetroArch with accurate low-level
graphics (paraLLEl-RDP, Vulkan), sharper-than-console 3D and texture packs.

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
  the CPU work. It does not model all of the console's timing yet.

**Known texture pack limits**

These don't affect the game itself, and setting **Use Texture Packs** to off
avoids all four.

- Some packs were made with GLideN64's alternative palette checksum setting,
  which isn't supported yet. With those, some textures stay original or show the
  wrong image. Seen with a Star Fox 64 pack: wrong letters in the dialogue.
- A texture with several replacement images for different color palettes can show
  the wrong one. Seen in Resident Evil 2: a menu entry that is too bright.
- Large background pictures that the game loads in strips can stay original.
  Seen in Resident Evil 2: the title screen and room backgrounds.
- Some small textures can stay original even though the pack has them. Seen in
  Castlevania: Legacy of Darkness: the STATUS and GOLD labels and the frame of
  the health bar.
