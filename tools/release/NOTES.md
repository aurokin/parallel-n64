<!-- To editors: this is the draft for 0.5.0. Add a line to "New since 0.4.0" in the
commit that lands a change. The release workflow refuses notes that still have a
comment: before the candidate, delete this one and settle the ones below. -->

ParaLLEish is a Nintendo 64 core for RetroArch with accurate low-level
graphics (paraLLEl-RDP, Vulkan), sharper-than-console 3D and texture packs.

**New since 0.4.0**

<!-- One entry for each change a player can notice. -->
- **Smoother games at full speed**: 281 of the 409 games we test now have more time to
  finish each picture. 97 of them showed at least a tenth more pictures somewhere in two
  minutes of play: in their slowest scenes Mario Kart 64 goes from 15 to 23 a second,
  Dual Heroes from 11 to 21 and Mortal Kombat Mythologies from 20 to 30. Loading is often
  quicker too: Doubutsu no Mori's longest pause drops from five seconds to two. Your
  computer's processor has more to do for it: up to about an eighth more in half of these
  games, more in the others, and twice as much or more in 16. No scene we measured needs
  more than the heaviest one did before. The other games run as before, 32 of them because
  they would stop or run too fast, or because we could not tell.
- **Less work while a game waits**: when a game is done early and only waits for the next
  picture, the core now skips the waiting. The game itself runs exactly as without it. In 65
  of the 409 games your computer's processor has at least a twentieth less to do over two
  minutes, in 39 of them at least a quarter less. N64 speed gains too.
- **Tom and Jerry in Fists of Furry**: a busy fight no longer hangs the game at full speed
  when you pause it, when a thrown object breaks or when an attack is countered while its
  button is held. A savestate made in the pause that hangs goes on. Fights show about twice
  as many new pictures as in 0.4.0. In the European version busy moments no longer run about
  a sixth slower. 0.4.0 had accepted both to make the hang rare.
- **Ms. Pac-Man Maze Madness**: the boat ride in the credits no longer freezes at full speed:
  none of 64 rides did, in 0.4.0 all 64. Now and then the water is black for a moment. N64
  speed is unchanged; there none of 64 rides froze, but one other test run did.
- **Pro Mahjong Kiwame 64** (Japan): at full speed the game no longer stops for good soon
  after the start when a Memory Pak is in controller 1. N64 speed is unchanged.
- **Savestates** made at full speed now also hold the graphics chip's settings and texture
  memory. Rocket: Robot on Wheels no longer shows a strip of old text when you load such a
  state right after starting the game.
- **Controller Pak slots are now Automatic**: a game that can only save to a Memory Pak
  gets one in controller 1, and other games with vibration get a Rumble Pak; a second
  player's own Memory Pak has to be chosen in the options. An "Empty" from 0.4.0 becomes
  Automatic too: choose **Empty** again under **Controllers** if you want it. A pak you
  chose yourself stays.
- **J.League Tactics Soccer** (Japan) now finds the Memory Pak at full speed and can save.
  It starts 0.3 seconds later. A savestate from an earlier version goes on
  without the pak: reset the game once.
- **Twisted Edge Extreme Snowboarding** (and the European Twisted Edge Snowboarding): the
  sound no longer stays off when you load a savestate right after starting the game. States
  saved by 0.4.0 play on with sound too.
- **Texture packs**: score displays, portraits and other flat pictures from a pack no
  longer sit too far to the upper left when upscaling (3/8 of a console pixel at 4x). In
  F-Zero X the frames around the drivers' portraits are even again.
- **Texture packs**: more of a pack's flat pictures show up, for example the whole labels in
  the menus of Mario Kart 64, which had lost their lower edge.
- **Texture packs**: what a game draws as solid stays solid where the pack's picture
  has see-through parts, such as the black panels behind the
  portraits on Mario Kart 64's Player Select.
- **Texture packs**: thin dark lines along the seams of the sky in Ocarina of Time
  are gone (seen with the Community Retexture pack).
- **Banjo-Kazooie, Banjo-Tooie, Blast Corps, Donkey Kong 64 and Perfect Dark**: a savestate
  made at N64 speed no longer leaves the game without a picture at full speed. In 0.4.0 that
  happened with 12 of 40 test states. Some states are still refused, as before. The other
  way, a savestate of these five games made with 0.5.0 may show no picture in 0.4.0.
- **Banjo-Kazooie, Banjo-Tooie and Donkey Kong 64** at full speed: a picture no longer takes
  some of its moving textures and lighting from the next one. The difference is small.
- **Mahjong Hourouki Classic** (Japan) now has sound at full speed; it was silent from the
  start. It starts 0.2 seconds later. A savestate made without sound stays silent: reset the
  game once.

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
- **Windows**: no game has been run on a real Windows PC yet. Eight games, among them
  Super Mario 64, Ocarina of Time and GoldenEye, ran in Wine only, with RetroArch 1.21.0
  and software graphics, and gave the same pictures as on Linux. On GitHub's Windows
  machines, a test build of the same source gave the same results as on Linux in 261
  public test programs.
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
- An installed texture pack is used without turning anything on.
- **Game Speed** chooses between full speed (default) and **N64 speed**, which
  brings back much of the console's slowdown and load times for about twice
  the CPU work. Heavy games may drop frames on slower devices. Parts of its
  model are estimates, and it does not cover all of the console's timing yet.

**Games that did not run on by themselves**

<!-- These are the results for 0.4.0. Replace them with the sweep of the 0.5.0 candidate. -->

We started 409 titles automatically at full speed and let each run for about 80
seconds of game time, with the same few button presses for all. That shows whether
a title starts and keeps going, not whether it can be played through.
400 ran on without a sign of failure; 29 of them only did so with a Controller Pak,
because without one they wait at a prompt. We count more strictly now: the 395 we gave
for 0.3.0 included 16 titles that only waited at such a prompt or at a password screen.
Counted the old way, it would be 396 now.
Two titles that stopped in 0.3.0 now run on: Top Gear Rally 2 (USA) and Jangou
Simulation Mahjong Dou 64 (Japan). The nine that did not run on:

- **NBA in the Zone '98**, **Custom Robo** and **Custom Robo V2** only needed other
  button presses: with those, all three got further when we tried it shortly before
  0.1.0.
- **Knife Edge: Nose Gunner** (USA) only needed longer button presses: with those, it got
  further. With the short ones it got less far than in 0.3.0.
- **Knockout Kings 2000** and **Rainbow Six** probably only need other button presses
  too, but we have not tried that. The first keeps asking for a second Controller Pak,
  the other waits for a password. Both did the same in 0.3.0.
- **Mario no Photopie** stops at an error about its SmartMedia card, which
  ParaLLEish does not provide. Whether anything else is wrong is not known.
- **Wide-Boy64 AGB** and **Wide-Boy64 CGB** are adapters for handheld hardware,
  which is not emulated; that is probably why AGB's picture stands still and
  CGB's stays blank.

We also ran the 409 titles for about 80 seconds each at N64 speed. None stopped there
that did not also stop in 0.3.0. Three get further there than in 0.3.0:
**FIFA Soccer 64** (USA) no longer stays black, **Pro Mahjong Kiwame 64** (Japan) no
longer stops after its opening, and **F1 Racing Championship** (Europe) went past its
title screen in our run, where 0.3.0 stayed on it.

Both runs used a build from just before the final one. The only change since then is
what a game with SRAM finds on its cartridge when it has never saved. We ran the 34
titles it can affect again with the final Linux version, at both speeds.

**Known limits**

<!-- Written for 0.4.0: check every comparison with 0.3.0 and earlier, and what has been fixed since. -->

- **At full speed, a few games still load more slowly or draw fewer pictures than at N64
  speed**, because they keep the old processor speed: for example BattleTanx,
  BattleTanx: Global Assault, Wetrix and South Park Rally. If it bothers you, set **Game
  Speed** to N64 speed for that game; that costs about twice the CPU work.
- **The very first start** after you install or update ParaLLEish or the graphics driver
  can pause for a few seconds right after the game appears, about one second longer than
  in 0.3.0. The graphics driver prepares ParaLLEish's shaders then and normally keeps
  them for later starts. We measured this with one game on one graphics chip: Ocarina of
  Time on an Intel chip paused for 3.4 to 3.7 seconds.
- **Rocket: Robot on Wheels**: if you load a savestate from 0.4.0 or older right after
  starting the game, old text can stay visible in a strip at the bottom of the picture,
  also in savestates you make afterwards. Let the game run to its title screen first,
  then load.
- At full speed, the menus of Knife Edge: Nose Gunner can miss a very short button press.
  Hold the button for about a tenth of a second.
- At N64 speed, AeroFighters Assault sometimes misses a button press in a menu. The
  game checks the Controller Paks between two reads of the controller, so a console
  probably does the same.
- At N64 speed, **Gauntlet Legends** (USA) can stop: the picture freezes and does not
  come back. We saw it in one test run; it did not happen at full speed in our tests.
  The cause is in the game's own code, where two things have to coincide within about a
  millionth of a second; whether a console can stop there too is not known. If it
  happens, load a savestate from shortly before: with other button presses the game went
  on in our tests.
- At N64 speed, Saikyou Habu Shougi pauses for about 40 seconds on its first start
  with a new Controller Pak, while it works through the pak. The next start takes about
  2 seconds. A console probably pauses too, but none has been measured.
- **Jangou Simulation Mahjong Dou 64** (Japan) does not look for a Memory Pak while four
  controllers are plugged in, and RetroArch plugs in four. To save, set **Settings > Input >
  Maximum Users** to 1 and start the game again; set it back for games with more players.
  A console with four controllers probably does the same, but none has been measured.
- At N64 speed, some scenes still draw fewer pictures a second than on the console, by up
  to about a tenth in the scenes we compared, probably because the processor's memory
  accesses hold the drawing up too long. A few scenes draw more.
- **Some savestates made at N64 speed** are refused at full speed. The screen then says
  that the state needs N64 speed. The state is not lost: it still loads at N64 speed.
  0.3.0 refuses such states too. To go on at full speed, load the state at N64 speed and
  save again two or three times, a moment apart and in different slots. In our test about
  half of such new states loaded at full speed.
- **GoldenEye 007 at 4x** runs slower than full speed on very small graphics chips
  built into a processor, and slower than in 0.2.0. Use 2x there, the default.
- **Texture packs**: background pictures that a game copies to the screen in
  strips, such as the houses in Ocarina of Time, can cost some speed when they
  come from the pack.
- **Texture packs**: a pause menu that the game draws over a copy of its own
  screen still has the original room behind it.

**If you use texture packs**

[Converting a pack](https://github.com/aurokin/parallel-n64/blob/HEAD/docs/PLAYING.md#converting-a-texture-pack)
is only needed for Glide64 packs (`.dat`). If you converted these packs with a converter
from before 0.2.0, convert them again:

- Packs made with GLideN64's alternative palette checksum setting. The
  converter knows three such packs by itself; for any other, add
  `--ci4-palette-keys alternative`.
- **Paper Mario Redone HD**. The pack has a wrong picture for the distant floor of
  Star Haven, which turns it orange; the converter leaves it out.
