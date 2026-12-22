ParaLLEish is a Nintendo 64 core for RetroArch with accurate low-level
graphics (paraLLEl-RDP, Vulkan), sharper-than-console 3D and texture packs.

**Which file**

- `linux-x86_64`: most Linux PCs (glibc 2.35 or newer, such as Ubuntu 22.04)
- `linux-aarch64`: 64-bit ARM Linux
- `windows-x86_64`: Windows, 64-bit

Each archive has the core, `INSTALL.md`, the licenses and the source revision.
You need RetroArch with its video driver set to `vulkan`.

**Good to know**

- 3D is drawn at 4x on a graphics card and 2x on integrated graphics. The
  console's own picture is one option away (**Upscaling: 1x**).
- An installed `.phrb` texture pack is used without turning anything on.
- **Game Speed** chooses between full speed (default) and **N64 speed**, which
  brings back much of the console's slowdown and load times for about 1.4 to
  1.7 times the CPU work. It does not model all of the console's timing yet.
