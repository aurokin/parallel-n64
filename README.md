# ParaLLEish

ParaLLEish is a Nintendo 64 emulator core for
[RetroArch](https://www.retroarch.com/). It draws games the way the console did,
only sharper, and it can replace a game's textures with a high-resolution pack.

- **Accurate**: the graphics and sound processors are emulated at the level of the
  hardware, not game by game.
- **Sharp**: 3D is drawn at 4x the console's resolution on a graphics card and 2x on
  integrated graphics. The console's own picture is one option away.
- **Texture packs** made for GLideN64, Rice and Project64 need no conversion.
- **Smooth, or as it was**: games run without most of the console's slowdown, or with
  it, as you choose.

## What you need

- A PC with 64-bit Windows, or 64-bit Linux on an Intel or AMD processor.
- Graphics with **Vulkan 1.1**, and an up-to-date driver. By public driver reports that
  is about an NVIDIA GeForce GTX 600, AMD Radeon HD 7700, Intel HD Graphics 520 or newer.
- RetroArch.
- Your own games, as `.z64`, `.n64` or `.v64` files. A `.zip` with one of them in it
  works too. ParaLLEish comes without games.

<!-- Table to update with every release: what was really run where. -->
| System | What we have run |
|---|---|
| Linux on Intel/AMD processors | Developed here: the full test suite and many games, on real graphics cards |
| Windows | Not on a real Windows PC yet. Eight games ran in Wine, with software graphics |
| Linux on ARM | No game on a real ARM machine yet, only the CPU tests. Three games ran under emulation, with software graphics |
| Android, macOS | No download yet |

## Playing

1. **Install RetroArch** from [retroarch.com](https://www.retroarch.com/?page=platforms)
   and start it once.
2. **Switch it to Vulkan.** Open **Settings > Drivers > Video**, choose `vulkan`, then
   close RetroArch and start it again.
3. **Download ParaLLEish** for your system from
   [Releases](https://github.com/aurokin/parallel-n64/releases) and unpack it:
   `windows-x86_64` for Windows, `linux-x86_64` for most Linux PCs.
4. **Copy two files.** In RetroArch, **Settings > Directory** shows where the folders
   are.

   | File | Goes into |
   |---|---|
   | `paralleish_libretro.dll` (Windows) or `paralleish_libretro.so` (Linux) | the **Cores** folder |
   | `paralleish_libretro.info` | the **Core Info** folder |

5. **Start RetroArch again**, choose **Load Core > Nintendo - Nintendo 64
   (ParaLLEish)**, then **Load Content** and your game.

During a game, **F1** opens the menu. **Core Options** there has everything below.

## Add a texture pack

This is for ParaLLEish 0.4.0 and newer. Older versions only read
[converted packs](docs/PLAYING.md#converting-a-texture-pack).

1. **Unpack the pack you downloaded.** ParaLLEish cannot read the `.zip`, `.7z` or `.rar`
   itself. Inside is a `.hts` or `.htc` file, or a folder full of pictures. If you can
   choose, take `.hts`.
2. **Open RetroArch's System folder.** **Settings > Directory > System/BIOS** shows where
   it is.
3. **Make a folder `parallel-n64` in it, and in that one a folder `hires`.** Put the
   unpacked pack there. It may stay in its own folder:

   ```text
   system/parallel-n64/hires/SM64 Reloaded/SUPER MARIO 64_HIRESTEXTURES.hts
   ```

4. **Start the game.** A message names the pack in use. A large pack takes a few seconds to
   appear the first time.

Keep the names of the files and of the folder with the pictures: they say which game the
pack is for. A pack that you already have in `Mupen64plus/cache` is found there.

Two kinds of pack need one more step:

- **Project64 (Jabo) packs**, whose pictures have names of 32 letters and digits, must be in
  a folder with the game's internal name, such as `SUPER MARIO 64`. If the pack has no such
  folder, make one and put the pictures in it.
- **Glide64 packs** (`.dat`) have to be [converted](docs/PLAYING.md#converting-a-texture-pack).

To compare with the original textures, switch **Core Options > Texture Packs > Use Texture
Packs** off.

## Settings worth knowing

| Option | What it does |
|---|---|
| **Game Speed** | **Full speed** (default) leaves most of the console's slowdown out. **N64 speed** brings much of it back, with the load times, and needs about twice the CPU work ([what it covers](docs/PLAYING.md#n64-speed)) |
| **Picture > Upscaling** | How sharp 3D is drawn. `1x (Original)` is the console's picture. Choose a lower factor if a game runs slowly |
| **Controllers** | What is plugged into each controller, and how the stick feels. **Automatic** (default from 0.5.0) gives a game a Memory Pak in controller 1 if it can only save there, otherwise the Rumble Pak or Memory Pak it uses |

Options marked **(Restart)** take effect when you start the game again.

## If something goes wrong

- **No picture, or RetroArch closes when the game starts.** Read the message on the screen:
  it names what the graphics driver lacks. Without a message, check step 2 of
  [Playing](#playing) and update your graphics driver. On an older Windows laptop whose
  graphics driver is from before mid-2019 and gets no updates any more, use RetroArch
  1.21.0.
- **The game runs slowly.** Lower **Upscaling** first, then set **Game Speed** to full
  speed.
- **The pack does not show.** Read the message at the start of the game: it names a pack
  that was not used and the reason. No message at all means that no pack with this game's
  name was found: check that **Use Texture Packs** is on, the folder, that the pack is
  unpacked, and that it is not a Glide64 `.dat`.
- **The message says that the pack may be for another game or version.** Use the version of
  the game that the pack was made for, most often the USA one.
- **A game cannot save, or does not rumble.** Check that **Core Options > Controllers >
  Player 1 Controller Pak Slot** is on Automatic: a pak you chose in an earlier version stays
  chosen. A controller holds one pak at a time. A game that can only save to a Memory Pak
  gets that one, so it does not rumble; a game with vibration that also saves without one
  gets the Rumble Pak. A Memory Pak that already holds saves stays plugged in. If you want
  the other pak, choose it there yourself. On Automatic, a savestate brings back the paks
  it was made with; if the one you need is missing, reset the game.
- **A second player cannot save on their own Memory Pak.** Set **Player 2 Controller Pak
  Slot** to Memory Pak in the same menu.
- **Saves are gone after a crash or a power cut, on Linux on ARM.** RetroArch writes them
  there only when you close the game. Set **Settings > Saving > SaveRAM Autosave Interval**
  to 10 seconds. On other systems this happens by itself.

Something else? [Tell us](https://github.com/aurokin/parallel-n64/issues), with the
game, your graphics card, and RetroArch's log
(**Settings > Logging > Log to File**).

## More

- [Texture packs in detail](assets/TEXTURE_PACKS.md): formats, naming, several packs for
  one game
- [Transfer Pak, N64 speed, moving your saves from ParaLLEl N64](docs/PLAYING.md)
- [Building, testing and how this repository is organised](docs/DEVELOPMENT.md)
- [Licenses](LICENSES.md): the downloaded core is under GPLv3; the renderer and the
  pack converter are MIT

ParaLLEish is based on [Mupen64Plus](https://mupen64plus.org/), paraLLEl-RDP and
[ParaLLEl N64](https://github.com/libretro/parallel-n64), through the
[Parallel Launcher edition](https://gitlab.com/parallel-launcher/parallel-n64).
