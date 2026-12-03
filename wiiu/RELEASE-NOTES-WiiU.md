# nullDC (Wii U): release notes

By release, the latest first. Speed per game: [BENCHES-WiiU.md](BENCHES-WiiU.md); known issues: [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md).

## v0.805-U2.4

U2.3.1 with nullDC4Wii's alpha 0.805 merged in, new disc formats, and speed and fixes for Street Fighter III and
Dead or Alive 2. Every game benched runs at full speed except Dead or Alive 2's fights (99.6%); see
[BENCHES-WiiU.md](BENCHES-WiiU.md).

- **nullDC4Wii alpha 0.805** (Xale00) merged in. Its core fixes come with it, among them the sound RAM DMA back to
  main RAM (seen in World Series Baseball 2K2, not tested here) and the flash's region taken from the disc's own
  header; more sit behind presets. Its fixes to the Wii's renderer (gxRend) don't apply to the Wii U, which has its
  own GX2 renderer.
- **New disc formats:** Redump `.cue` + `.bin` sets and `.chd` GD-ROM images open straight from the game list, beside
  `.gdi`, `.cdi`, `.mds` and `.elf`.
- **Street Fighter III: 3rd Strike:** full speed in fights (60 frames a second; 56 before), and Chun-Li's sprites no
  longer break apart after the ROUND 1 flash. Jet Grind Radio now shows all 30 of its frames a second and Crazy Taxi
  skips fewer.
- **Faster graphics:** the GPU now does the vertex screen scaling (`gpu_convert`), which lifts Dead or Alive 2's
  fights to 99.6% and about halves the frames that are shown late.
- **Split screen:** games that draw each player's view as a separate pass (MagForce Racing, 2 to 4 players) now
  keep every player's part of the screen instead of alternating between them (issue #4). Not yet tested on a
  console; MagForce Racing's single player played without flicker in a console test.
- **Controllers:** each pad is read once per scan (U2.2 read every pad four times).

### From v0.800-U2.3.1 (ClaudiWolf2056, Ch0nbo)

- **New game list:** a two-column picker with disc badges from each game's header, categories, GamePad touch, a
  per-game settings page, a factory reset, a four-tab Help with fixes and tips, and a floating HOME menu.
- **Crash guard:** a game that crashes opens a page to quit or restart instead of leaving a frozen picture
  (`crash_guard=0` turns it off); Windows CE games get a warning before they start.
- **Discs with many tracks** boot: track files open when read, up to `disc_files` at a time (8).
- **Safer saves and exit:** a save cut off mid-write is put back; disc files close and nullDC's threads stop before
  the exit's saves. `log.txt` is written once a second with a size limit (`sdlog_max_mb`).
- Optional crash and FPS reports over Wi-Fi.

### From v0.800-U2.1 and U2.2 (ClaudiWolf2056)

- **GamePad VMU display** (off, a corner, or the GamePad dedicated to the VMU and a live FPS counter).
- **More options:** aspect ratio (4:3 or 16:9), video cable (**VGA by default**; Composite or RGB SCART for games
  that refuse VGA), frameskip, render IRQ timing, and a "Loading..." popup while options are saved.
- **1st pad as Player 2:** the GamePad is player 1 and the first external controller player 2.
- A fix for the hang when exiting through HOME, a 128x128 icon, `fsca-table.bin` inside the `.wuhb`, and a
  scrolling HOME settings page.

## v0.800-U2

Faster, with the front-end features U1 lacked. Every game tested runs at full speed except Dead or Alive 2's
fights (96%, up from 87%) and Street Fighter III's fights (see [known issues](KNOWN-ISSUES-WiiU.md)).

- **HOME menu** over the paused game: resume, save states, change disc, quick settings, remap buttons, settings
  for this game or all games, restart, quit to the game list or the Wii U Menu. HOME held opens the Wii U HOME
  Menu; a tap in the GamePad's top right corner opens nullDC's menu too.
- **Save states:** 4 slots per game, with the save time, and "Undo the last load".
- **Multi-disc games** (files named "... (Disc N) ...") are one entry in the game list; change discs from the
  HOME menu.
- **Fast-forward:** hold − (GamePad, Classic or Pro Controller), or latch it on in Quick settings.
- **Rumble:** a Puru Puru Pack in each controller's second slot, on the GamePad's and Pro Controller's motors.
- **Button remapping** per controller kind, with turbo, for one game or all games.
- **Light gun:** House of the Dead 2, Confidential Mission and Death Crimson OX turn the gun on by themselves; the
  GamePad's touch screen is a gun (tap beside the picture to reload), and a Wii Remote and touch can be two guns.
  "Force gun on" (options page) is for another gun game, for that run only.
- **Speed:** faster translated CPU code (store-queue writes, the T bit and float constants in registers, FIPR),
  graphics intake and vertex conversion work spread over two cores, GD-ROM reads that wait in emulated time, and a
  faster 2D framebuffer path (pause screens, logos).
- **Fixes:** Shenmue's faces, Dead or Alive 2's select screens and doppelganger scenes, sound samples at
  unaligned addresses, a per-voice low-pass filter, and sound reads timed against the mixer.

### Experimental

In U2 but not yet tested on a console (they worked in an emulator):

- **Rumble:** the games find the packs, but the motors haven't been felt on a console yet.
- **Button remapping** (HOME menu → Remap buttons).
- **Restart the game** (HOME menu).
- **The GamePad corner tap** that opens the HOME menu.
- **"Force gun on"** turning itself off again after a quit to the game list.
- **Quitting with + and −** without a moment of fast-forward first.

Tested on a console: the HOME menu, save states, Change disc, Quick settings, fast-forward, the light gun and the
speed work.

## v0.800-U1

The first pass of the Wii U port, focused on making better use of the Wii U's hardware. Not much effort has gone
into optimizing JIT execution (yet).

This release:

- runs as a native Wii U app (Aroma), not in vWii, using all three CPU cores and the GX2 GPU
- a new GX2 renderer: 960x720 or 640x480 3D, fog, modifier-volume shadows, translucent sorting, render to texture
- the SH-4 JIT in the Wii U's code area, with fast memory mapped into the Wii U's address space
- graphics, sound and disc reading on their own cores
- a game picker with help pages and an options page, and a Dreamcast menu entry for memory cards and settings
- up to four controllers (GamePad, Pro Controller, Classic Controller, Wii Remote), and the light gun with the Wii
  Remote's pointer
