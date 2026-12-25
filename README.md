# Fight Night 3 PS2 – Unofficial Recomp for Android

A free fan project that runs **Fight Night Round 3 (PS2, USA)** as a native Android app, made by static recompilation. It is not an emulator with a game inside: **you need your own copy of the game.**

> **Not affiliated with Electronic Arts, Sony, or anyone who made the game.** All names and trademarks belong to their owners. This project does not include or link to the game file, and please do not ask for one.

**Status: early beta.** It has been tested on one phone so far. Expect bugs, and please report them.

## What you need

- An Android phone with a 64-bit (arm64) processor, Android 8.0 or newer, and OpenGL ES 3.0
- About 5 GB of free space for the game file (phone storage or SD card)
- Your own Fight Night Round 3 disc for PS2, **USA version (SLUS-21383)**, copied to one `.iso` file. Other versions do not work, and the app tells you if the file is the wrong one.

## Install

1. Download the `.apk` from **Releases** and open it. Android asks you to allow installs from your browser or file app.
2. Open the app and tap **Choose game file**. Pick your `.iso`. The app only reads it.
3. Choose **30 FPS** and **Graphics: Medium**, then tap **PLAY**. The first screen can take up to a minute.

## Features

- 30 or 60 FPS, and 480, 720, 900 or 1080 resolution (Graphics: Low, Medium, High or Ultra)
- Smooth edges: FXAA and MSAA (2x or 4x), each with its own switch
- FPS counter that you can hide
- Boost switch: keeps the phone's processor at full speed while you play (more battery use, a little warmer)
- Full screen, 16:9 or 4:3
- Touch controls you can move, resize and fade, a punch stick, or the original PS2 buttons
- USB and Bluetooth controllers (the touch buttons hide by themselves), with vibration if the controller has it

## Tested on

| Phone | Setting | Fight speed |
|---|---|---|
| Redmi Note 9 Pro (6 GB, Android 12) | 900, 30 FPS (version 0.9.23, on the charger cable) | 30 FPS |

## Known problems

- The game slows down for a moment while you choose boxers and while a fight loads. There can be a short gap in the sound there.
- Now and then a small tick in the menu sound.
- 60 FPS is too much for a mid-range phone: on the Redmi Note 9 Pro the game runs in slow motion.
- On battery a phone may lower its processor speed, and the game then gets slow, mostly in the menus. The Boost switch (new in 0.9.23) is meant to prevent that; it has not been confirmed on battery yet.
- Not tested yet: vibration, a real Bluetooth or USB controller, a full career, sparring, most ESPN Classic fights. Play Online does not work.

## Report a problem

Open the app again after the problem and tap **Save report**. Then open an **Issue** here with that file, your phone model, and what you did. Do not attach game files.

## Source code

The code is in this repository: `source/` (the recompiler and runtime, with our changes), `android/` (the app) and `tools/` (build scripts and settings). Code that is generated from the game itself is **not** here. See [docs/BUILDING.md](docs/BUILDING.md).

## License and credits

Released under the **GNU GPL 3.0**, see [LICENSE](LICENSE). Credits are in [CREDITS.md](CREDITS.md). The project was built with the help of AI (Claude).
