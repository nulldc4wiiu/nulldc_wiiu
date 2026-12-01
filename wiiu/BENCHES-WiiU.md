# nullDC (Wii U): benches

Automated test benches to track speed improvements and bug regressions.
Each bench was ~80-90 s of each game's demo or play (100% = Dreamcast speed).

- Known problems per game: [KNOWN-ISSUES-WiiU.md](KNOWN-ISSUES-WiiU.md)

## v0.805-U2.4

Console test runs of 2026-11-29/30 (the U2.4 code with test logging), with the video cable at VGA, the U2.1
default. Only these games were measured again; the others are as in U2.

| Game | Speed | U2 | Notes |
|---|---|---|---|
| Dead or Alive 2 | 100% demo, **99.6% in fights** | 100% demo, 96.0% in fights | 99.2% in fights with `gpu_convert=0` |
| Street Fighter III: 3rd Strike | 100% in fights | slow in fights | 60 frames a second |
| Marvel vs. Capcom 2 | 100% | 100% | |
| Soulcalibur | 100% | 100% | |
| Crazy Taxi | 100% | 100% | |
| Jet Grind Radio | 100% | 100% | all 30 frames a second |
| Metropolis Street Racer | 100% | 100% | |
| Gunbird 2 | doesn't start at VGA | 100% | refuses the VGA cable (the default since U2.1): set Video cable to Composite or RGB SCART |

## v0.800-U2

| Game | Speed | U1 | Notes |
|---|---|---|---|
| Dead or Alive 2 | 100% demo, **96.0% in fights** | 94.5% demo, 87.4% in fights | not full speed in fights |
| Soulcalibur | 100% | 99.7% | |
| Marvel vs. Capcom 2 | 100% | 98.4% | |
| Crazy Taxi | 100% | 99.5% | |
| Metropolis Street Racer | 100% | 100% | |
| Jet Grind Radio | 100% | 100% | |
| Shenmue | 100% | 100% | screechy audio during some transitions |
| The House of the Dead 2 | 100% | 100% | light gun: Wii Remote or GamePad touch |
| AeroWings 2 | 100% | 100% | |
| Power Stone 2 | 100% | 100% | |
| Spider-Man | 100% | 100% | |
| Sonic Adventure | 100% | 98.7% | measured on its title and menu screens |
| Gunbird 2 | 100% | 96.5% | |
| Street Fighter III: 3rd Strike | 100% demo | ~99% | fights are noticeably slow, GX2 glitches |

## v0.800-U1

| Game | Speed | Notes |
|---|---|---|
| Soulcalibur | 99.7% | |
| Marvel vs. Capcom 2 | 98.4% | |
| Crazy Taxi | 99.5% | |
| Metropolis Street Racer | 100% | |
| Jet Grind Radio | 100% | |
| Shenmue | 100% | sound distorts in the rain and thunder scenes |
| Dead or Alive 2 | 94.5% demo, **87.4% in fights** | not full speed |
| The House of the Dead 2 | 100% | light gun with the Wii Remote |
| AeroWings 2 | 100% | |
| Power Stone 2 | 100% | |
| Spider-Man | 100% | |
| Sonic Adventure | 98.7% | |
| Gunbird 2 | 96.5% | dips for a few seconds while loading |
| Street Fighter III: 3rd Strike | ~99% | |
