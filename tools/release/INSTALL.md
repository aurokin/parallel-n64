# Installing ParaLLEish

ParaLLEish is a Nintendo 64 core for [RetroArch](https://www.retroarch.com/).
It needs Vulkan 1.1 with 16-bit and 8-bit storage: by public driver reports an
NVIDIA GeForce GTX 600, AMD Radeon HD 7700, Intel HD Graphics 520 or newer, with
a driver from late 2018 or later.

1. In RetroArch, open **Settings > Drivers > Video** and choose `vulkan`, then
   restart RetroArch.
2. Copy the core (`paralleish_libretro.so`, or `paralleish_libretro.dll` on
   Windows) into RetroArch's `cores` folder, and `paralleish_libretro.info`
   into its `info` folder. **Settings > Directory** shows where they are, as
   **Cores** and **Core Info**.
3. Start RetroArch again. Choose **Load Core > Nintendo - Nintendo 64
   (ParaLLEish)**, then **Load Content** and your game.

If there is no picture, or RetroArch closes when the game starts, update the
graphics driver first and check that step 1 took effect. If the driver lacks
something, ParaLLEish says what on screen and in RetroArch's log.

On Windows, RetroArch 1.22.0 to 1.22.2 need a Vulkan extension that came with the
graphics drivers of mid to late 2019: use RetroArch 1.21.0 on an older laptop
whose graphics driver is from before that and gets no updates any more, and under
Wine.

## What has been tested

- **Linux on x86-64** is where ParaLLEish is developed: the full test suite and
  many games run there, on real graphics cards.
- **Windows**: no game has been run on a real Windows PC yet. Eight games, among
  them Super Mario 64, Ocarina of Time and GoldenEye, ran in Wine only, with
  RetroArch 1.21.0 and software graphics, and gave the same pictures as on Linux.
- **Linux on ARM**: no game has been run on a real ARM machine yet. The CPU tests
  pass on one. Super Mario 64, Ocarina of Time and GoldenEye ran under ARM
  emulation with software graphics and gave the same pictures as on x86-64
  Linux.

Texture packs, the two game speeds and where to get help are described at
<https://github.com/aurokin/parallel-n64#playing>.
