ParaLLEish is a Nintendo 64 core for RetroArch with accurate low-level
graphics (paraLLEl-RDP, Vulkan), sharper-than-console 3D and texture packs.

**New since 0.4.0**

- **Tom and Jerry in Fists of Furry**: pausing a busy fight no longer hangs the game at
  full speed, and a savestate made in such a hang goes on. Fights show about twice as many
  new pictures as in 0.4.0. In the European version busy moments no longer run about a sixth
  slower. 0.4.0 had accepted both to make the hang rare.

**New since 0.3.0**

- **Windows, texture packs**: the pack converter now runs on Windows, and packs are
  found in any folder, also when its path has letters such as ü or ł in it. The
  same change was made for the 64DD's IPL file; that one has not been tried yet.
- **Linux on ARM**: the CPU choice **Dynamic Recompiler** is gone, because it crashed
  or gave wrong results in some test programs. If you had chosen it, ParaLLEish now
  uses the default, **Block JIT**.
- **No picture**: if the graphics driver lacks something that ParaLLEish needs, the
  screen and RetroArch's log now say what, instead of staying black.
- **Top Gear Rally 2** (all versions), **CyberTiger** (USA), **Robotron 64** (Europe)
  and **Chameleon Twist 2** (Europe) no longer freeze at full speed.
- **Jangou Simulation Mahjong Dou 64** (Japan): the story text now runs at its normal
  pace at full speed. It almost stood still before, because the game loads from past
  the end of its cartridge there and each such load took 11 seconds. It also no
  longer goes black after the name question when no Controller Pak is plugged in. In
  return it draws fewer new pictures a second, about as many as at N64 speed.
- **Rocket: Robot on Wheels** no longer stops for good now and then while the sound
  goes on.
- **Gex 64** and **Rocket: Robot on Wheels**: a savestate loaded right after starting the
  game no longer leaves the picture frozen. In **Mario Party 2**, the first pictures after
  such a load no longer show broken figures and objects.
- **Homebrew made with libdragon** no longer freezes at full speed when it starts a
  transfer from the cartridge right after writing to the cartridge. We saw this in
  libdragon's own test program.
- **Sound** is clearer: high tones are dulled much less. It also reaches RetroArch
  more evenly, and loading a state no longer makes a click.
- **Stunt Racer 64** no longer swaps left and right for a moment now and then.
- **Knife Edge: Nose Gunner** and **Batman Beyond: Return of the Joker** (in Europe
  Batman of the Future) now play closer to the pace of N64 speed. At full speed Knife
  Edge ran up to twice as fast, Batman about 1.8 times (USA) and 1.5 times (Europe).
- **Tom and Jerry in Fists of Furry** freezes less often in fights at full speed. In test
  runs of two minutes the USA version froze in 5 of 240, before in 19 of 120, and the
  European one in none of 40, before in 18 of 110. The fault is in the game, and the USA
  version can still freeze; at N64 speed we did not see it. In return busy fights show
  about half as many new pictures or fewer, and in the European version they run about a
  sixth slower than before, both as at N64 speed.
- **Mario Kart 64**: races with 4 players no longer run one and a half times too fast at
  full speed. The same was true of D.K.'s Jungle Parkway with 2 or more players, and of
  Bowser's Castle and Moo Moo Farm with 3. With four players the race can slow down in
  the heaviest moments.
- **Penny Racers** / **Choro Q 64**: races with two or more players no longer run in
  slow motion at full speed. The race clock ran at 50 to 82% of real time, depending on
  the track and the number of players.
- **N64 speed** is closer to the console: the processor's instructions and memory accesses
  and reading the controllers now take time, as they do there. Busy scenes can run slower
  for it. In the eight games compared with console recordings, the number of pictures a
  second is on average within about 6% of the console's; single scenes can be up to about
  a tenth off.
- **FIFA Soccer 64** (USA) now starts at N64 speed; it stayed black there before.
- **Turok 2** no longer shows a stray line under the picture when upscaled.
- **Fuurai no Shiren 2** (Japan) finds its save again after a restart.
- **Waialae Country Club** (USA, Rev 1) now saves on its cartridge and no longer asks
  for a Controller Pak at the start.
- **Transfer Pak**: Game Boy cartridges with an MBC2, HuC1 or HuC3 chip are read too, and
  the clock of MBC3 cartridges runs and is kept in the save. We have tested this with
  our own test programs only, not with a game yet.
- **Less input lag**: in most games, what you press shows on screen one video field
  sooner, 1/60 of a second (1/50 in PAL games). If you use RetroArch's Run-Ahead,
  set it one frame lower than before; if it was 1, turn it off.
- **Major League Baseball Featuring Ken Griffey Jr.**: cut-off logos no longer flash
  while the logos at the start fade out.
- **Texture packs need no conversion**: extract a pack (`.hts`, `.htc` or a folder
  of pictures) into the `parallel-n64/hires` folder of RetroArch's system folder
  and start the game. A pack already in `Mupen64plus/cache` is found there. The
  game starts without waiting for the pack, and a message names the pack in use.
  A `.htc` pack is unpacked beside itself on its first start, which needs disk
  space. Project64 (Jabo) packs work too; if none of the pack's folders has the
  ROM's name, such as `SUPER MARIO 64`, put the pack into a folder with that name.
- **Texture packs that need more memory than the budget** show some textures with
  less detail instead of the game's own.
- **Texture packs**: replaced pictures no longer cover part of the frame around them
  above 1x.
- **Above 1x**, small sprites keep all their pixels. Stars, such as those in the
  night sky of Majora's Mask, were missing a column or a row or were not drawn.
  Bars that games draw as plain shapes, such as the gauge in Pilotwings 64, meet
  their frame without a gap.
- **Picture Shape** set to 16:9 now also applies when a game starts, not only when
  you change the option while it runs.
- **Too little free video memory**: ParaLLEish now lowers the upscaling and says so on
  screen. The game used to close when it started.
- **Fewer crashes and hangs**: a game that crashes, a damaged savestate or a faulty
  cheat code no longer takes RetroArch down or freezes it.
- **Cheats** with two conditions in a row, or a repeat after a condition, work as
  written, such as Duke Nukem 64's rapid fire. Codes that are written once at the
  start (F0 and F1) also work after RetroArch's **Restart**; they were lost there.
- **Stick at 200% sensitivity**: a full push no longer steers the wrong way.
- **L, R and Start together** now reset the stick, as on the console's controller.
  The game does not see Start while you hold all three, so that no longer pauses.
- **Opposite directions on the D-pad**: left and right together, or up and down
  together, now give neither. A real D-pad cannot press both; a keyboard could.
- **Monster Truck Madness 64**: letters no longer have a stray line at their left.
- **Pokémon Puzzle League**: with the CXD4 RSP at full speed, the opening movie no
  longer gets extra frames.
- **Rumble with RetroArch's Run-Ahead** lasts as long as the game wants. Until now every
  frame switched it off again. A savestate made during a rumble goes on rumbling.
- **Onegai Monsters** shows its cutscenes whole. Parts of them were black or full of
  wrong blocks.
- **RetroArch's Run-Ahead in Second Instance Mode** no longer crashes RetroArch when
  you close it. ParaLLEish works with one instance only: RetroArch says so and
  goes on with that.
- **Conker's Bad Fur Day** shows more new pictures a second at full speed, about 20
  instead of 15 outdoors, and loads a little faster. Both are closer to the console. In
  another outdoor scene it shows about 30 instead of 20.
- **GoldenEye 007** also shows more new pictures a second at full speed: about 60 instead
  of 48 in two scenes we counted. In a third it showed 60 before too. Conker and GoldenEye
  need somewhat more computing power for this.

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

- **At full speed, some games load more slowly than at N64 speed**: black loading
  screens and fades often last about twice as long, for example in BattleTanx,
  BattleTanx: Global Assault, Kobe Bryant in NBA Courtside and Doubutsu no Mori. A few
  games also draw fewer pictures: Wetrix, Last Legion UX, Rugrats in Paris, Madden
  Football 64 and South Park Rally by a fifth to a third. This is probably not
  new in 0.4.0: these games get the same processor speed as in 0.3.0. If it bothers you,
  set **Game Speed** to N64 speed for that game; that costs about twice the CPU work.
- **The very first start** after you install or update ParaLLEish or the graphics driver
  can pause for a few seconds right after the game appears, about one second longer than
  in 0.3.0. The graphics driver prepares ParaLLEish's shaders then and normally keeps
  them for later starts. We measured this with one game on one graphics chip: Ocarina of
  Time on an Intel chip paused for 3.4 to 3.7 seconds.
- **Rocket: Robot on Wheels**: if you load a savestate right after starting the game, old
  text can stay visible in a strip at the bottom of the picture, also in savestates you
  make afterwards. Let the game run to its title screen first, then load.
- **Ms. Pac-Man Maze Madness** freezes at full speed in the credits, in the boat ride that
  you can play there: it froze in every ride we tried, in 0.3.0 too. The fault is in the
  game. N64 speed avoids it nearly always: none of 64 rides froze there, but one other
  test run did.
- **Tom and Jerry in Fists of Furry** can still freeze in a fight at full speed, for other
  reasons in the game: 2 of 240 test runs of two minutes did with the USA version, and 2 of
  110 with the European one.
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
- **Known problem in Pro Mahjong Kiwame 64 (Japan):** at full speed, with a Memory Pak
  in controller 1, the game can stop for good within about 30 seconds of the start. Play it
  without a Memory Pak, which is the default, or at N64 speed.
- **J.League Tactics Soccer** (Japan, Rev 1) says that there is no Controller Pak even
  when one is plugged in, and warns that play data cannot be saved. 0.3.0 does the same;
  we don't know the cause yet.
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

[Converting a pack](https://github.com/aurokin/parallel-n64/blob/HEAD/docs/PLAYING.md#converting-a-texture-pack)
is only needed for Glide64 packs (`.dat`). If you converted these packs with a converter
from before 0.2.0, convert them again:

- Packs made with GLideN64's alternative palette checksum setting. The
  converter knows three such packs by itself; for any other, add
  `--ci4-palette-keys alternative`.
- **Paper Mario Redone HD**. The pack has a wrong picture for the distant floor of
  Star Haven, which turns it orange; the converter leaves it out.
