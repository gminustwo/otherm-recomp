[![release](https://img.shields.io/github/v/release/gminustwo/otherm-recomp?filter=v%2A&sort=semver&display_name=tag&label=release&color=orange)](https://github.com/gminustwo/otherm-recomp/releases/latest)
[![downloads](https://img.shields.io/github/downloads/gminustwo/otherm-recomp/total?label=downloads&color=brightgreen)](https://github.com/gminustwo/otherm-recomp/releases)
[![Discord](https://img.shields.io/discord/1565552459299160188?label=Discord&logo=discord&logoColor=white&color=5865F2)](https://discord.gg/TKyzP4zdD3)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/rengar)

# Other M Recompiled

A native PC port of **Metroid: Other M** (Wii, 2010), made by statically recompiling the game's PowerPC code
(`main.dol` and `game.rel`) to C++ with its own recompiler and runtime. There is no emulator, interpreter or JIT at
runtime: the game's own code runs natively, with the Wii's graphics, sound and controllers replaced by PC ones.

**No game data is included**: you need your own disc image of the USA release (`R3OE01`, revision 0 or 1). The
downloads contain the game's code in recompiled form, none of its data; the game's files are read from your disc image.

An **`.rvz`** image (Dolphin's own format) is read directly. Other images (`.iso`, `.wbfs`, `.ciso`, `.gcz`, `.wia`)
also need **[Dolphin](https://dolphin-emu.org/download/)** (free): they are encrypted, and the port carries no console
key, so your own Dolphin reads them, once. Or, in Dolphin, convert the image to `.rvz` (right-click the game >
**Convert File**), or extract the game (right-click the game > Properties > Filesystem > right-click the disc >
**Extract Entire Disc**) and point the start screen at that folder.

Downloads for Windows (a zip), Linux / the Steam Deck (an AppImage), Android (an APK) and Macs with Apple
silicon (an app) are on the
[Releases](https://github.com/gminustwo/otherm-recomp/releases) page; the game offers new versions itself and installs
them in place.

## What it adds

- **Options** (Start + Back together, F1, the Guide button, or a PlayStation controller's touchpad): pages for Game,
  Display, Sound, Controls, Textures, Saves, Cheats and Mods. LB / RB turn the pages; the mouse works too. The game
  pauses while it is open.
- **Display**: internal resolution, any window size and aspect ratio (Fill screen draws the 3D view in your screen's
  shape: more to the sides on 21:9 and 32:9, a little less on 16:10, with the HUD moved to the screen's edges), frame
  interpolation to 90, 120, 144 or 240 FPS, V-Sync,
  and the game's bloom (the glow around bright lights): as the game draws it, at the Wii's resolution, blurred to
  that softness, or off (Dolphin's bloom graphics mods).
- **Save states** (F5 / F9, or a held controller chord set in Options > Controls). They keep loading after an update
  that leaves the game's translated code alone; before you update, Options > Game > Update says whether yours will.
- **Skip cutscenes**: Start, A or LB (Backspace on the keyboard) skips a movie or an in-engine cutscene. In-engine
  cutscenes end through the game's own skip, the one it offers after you have seen a cutscene, so the game carries
  on exactly as after watching it. Options > Game > Skip cutscenes: **Any** (the default) or **Seen ones** (the
  game's own rule).
- **Straight to the title**: the wrist-strap screen and the "Hold the Wii Remote horizontally" notice get A pressed
  for you, so the title comes up a few seconds after the game starts. Options > Game > Startup screens: **Skip** (the
  default) or **Show**.
- **Fast-forward** (hold F or click the right stick, or other keys and buttons or none in Options > Controls; 2x to 8x
  or Max in Options > Game): the whole game speeds up together, movies, cutscenes, sound and timers alike, as in
  Dolphin. When the PC can't reach the chosen speed,
  everything slows down together instead of the sound running ahead of the picture.
- **Languages**: Options > Game sets each on its own. **Voices**: English or Japanese (the USA disc carries both voice
  casts). **Text language** (over the game's own Language option) and **Subtitles** (Off, or a language of their
  own): Japanese, English, German, Italian, and European, Canadian or Latin American French and Spanish, all on the
  disc. Voices and subtitles change while you play; the text language, and Japanese subtitles when the Japanese font
  isn't loaded, apply at the next start (Options says so in amber).
- **Controls**: any controller through a Dolphin Wii Remote profile (`Metroid.ini`), rebinding from Options, rumble,
  the mouse as the Wii pointer, real Wii Remotes over Bluetooth. The game's button prompts show the buttons of the
  controller you use (Xbox, PlayStation or Nintendo), or your keys and mouse buttons; Options > Controls > Button
  prompts picks one set for good, for a controller that reports itself as another kind. Options > Controls > Missile
  (none unless you set one) fires missiles in third person, with or without Other M Redux.
- **Gyro aiming** (Options > Controls, off by default): in first-person view, turning the controller moves the pointer.
- **Textures**: Dolphin-style texture packs, with optional prefetch.
- **HD cutscenes**: upscaled copies of the game's cutscenes play in place of its 640x480 ones, at any resolution and
  frame rate (a 60 FPS copy plays at 60 FPS). Options > Mods downloads a ready-made set in 1080p, 1440p or 4K. See
  [HD cutscenes](#hd-cutscenes).
- **Saves**: imports your Dolphin save.
- **Cheats**: infinite energy and missiles, 360-degree movement, a minimap that faces north, and Gecko codes (a
  Dolphin game .ini, or codes as pasted from a website, in the cheats folder; Options > Cheats shows them once saved).
- **[RetroAchievements](#retroachievements)**: earn the game's achievements with your own account (softcore).
- **Mods**: Riivolution packs and [Other M Redux](#mods), dropped into the mods folder as they are downloaded.
- **Discord status**: while the Discord app runs on the same PC, your profile shows Other M, the area you are in
  (Main Sector, Sector 1 and so on), whether a cutscene or movie is playing, and the time played. Options > Game >
  Discord status turns it off.

## RetroAchievements

Options > **Achievements** logs in to [retroachievements.org](https://retroachievements.org) with your account there and
earns the achievements of its [Metroid: Other M set](https://retroachievements.org/game/254) as you play. Pop-ups show
each one, and the page lists them all with what is left. It is off until you turn it on.

- **Logging in**: scan a code with your phone and type your name and password there, log in on a page in this device's
  browser, or take over the login Dolphin has. The game keeps only the login token the server answers with (in
  `UserData/RetroAchievements.ini`), never your password.
- **Softcore only**: save states, cheats, fast-forward and the other options stay usable. Hardcore is not offered.
- **The original game**: the USA disc, revision 0 or 1. A mod that changes the game's code (Other M Redux) is another game
  to RetroAchievements, so nothing can be earned while one is on; texture packs and HD cutscenes are fine.
- A save state keeps the achievements' progress in a small file beside it (`.ra`).

## Mods

Put a mod in `UserData/mods` (Options > Mods > **Open the mods folder**): its zip as you downloaded it, or its
folder. A zip is unpacked once, at the next start, with its progress on the start screen; one added while the game
runs is unpacked right away with Options > Mods > **Refresh**. Mods made for Dolphin's
Riivolution work as they are, and their options (the ones Dolphin's Riivolution menu shows) are listed under the mod
in Options > Mods. A mod can also hold HD copies of the cutscenes (see [HD cutscenes](#hd-cutscenes)).

**[Other M Redux](https://github.com/ShadowOne333/Metroid-Other-M-Redux)**: download `Other.M.Redux.zip` from its
Releases page and put it in the mods folder as it is (or unpack it into a folder of its own there). Its models,
sound, movies, text and subtitle timings replace the game's, and the port does what Redux's patched program does:
Hard Mode from the start, concentration at any energy (it takes twice as long), missiles in third person (hold B and
press 1; with the default controls, B and X on the controller), the stuck Sector 3 door opened, and cutscenes showing
the suit Samus has. Redux's optional Maxximum Edition soundtrack is off until you turn it on in Options > Mods.
Redux's Classic Controller and Nunchuk support isn't needed here, as the port has its own controller support.

## HD cutscenes

**Download a set**: Options > Mods lists the game's cutscenes upscaled to **1080p** (5.3 GB), **1440p** (8.5 GB) and
**4K** (17.7 GB), from archive.org. Pick one and it downloads in the background, with its progress on that page (you
can play meanwhile), and plays as soon as it is in. Picking it while it downloads stops it; picking it again continues
where it stopped, also after quitting the game. Every file is checked against the archive's checksum. The set
becomes a mod of its own (`UserData/mods/Other M HD Movies 1080p` and so on, on and off in Options > Mods); picking
its row once it is installed deletes it. Installing another quality turns the one before off. The download uses
`curl`, which comes with Windows 10 and 11, macOS and SteamOS; it isn't offered on Android yet.

**Your own copies**: the game's cutscene movies (`movie/*.sfd` on the disc) are 640x480 at 29.97 FPS. An upscaled
copy of one, made with your own tools from your own disc, plays in its place: put it in `UserData/movies` (Options >
Textures > **Open the HD cutscenes folder**) as `<name>.ivf`, named after the movie it replaces (`dm01to02.ivf` for `movie/dm01to02.sfd`). A copy is AV1
video in an IVF file, 8 or 10 bits, at any size and frame rate: make it 16:9 (3840x2160, say) from the whole 640x480
picture, which the game shows stretched to 16:9. A copy at twice the frame rate (59.94 FPS) plays at 60 FPS, as the
game draws movies at 30. The game still plays its own movie underneath: its sound, subtitles, timing and skipping
are unchanged, and the copy follows it frame by frame. Options > Textures > **HD cutscenes** turns them off.

An AV1 copy saved as `.mp4` only needs its container changed, which keeps every frame as it is:
`ffmpeg -i dm01to02.mp4 -c copy dm01to02.ivf` (any sound track in it is left out).

A set of copies can also be shared as a mod: a folder with a `movies` folder in it, holding the `.ivf` files.

```
Other M HD Movies/
  movies/
    dm01to02.ivf
    STAFF_ROLL.ivf
    ...
```

Put the folder, or a zip of it, in the mods folder like any other mod (see [Mods](#mods)); Options > Mods turns it on
and off. Make the zip without compression ("store"): AV1 video doesn't shrink, and the zip unpacks faster. A copy in
`UserData/movies` comes before a mod's copy of the same movie. Some mods replace movies with their own versions
(Other M Redux replaces 13): while such a mod is on, a copy made from the disc's version of one of those isn't shown,
as it wouldn't match the mod's picture; only a copy in that mod's own `movies` folder is.

## Installing on Windows

1. Download `OtherMRecompiled-<version>-windows-x64.zip` from
   [Releases](https://github.com/gminustwo/otherm-recomp/releases) and unpack it into a folder of its own, for
   example `C:\Games\OtherM` (the zip holds one folder, `OtherMRecompiled`).
2. Start `MetroidOtherM.exe`. Pick **Play** (or **Game files**) and point it at the folder that holds your disc image,
   any name. **Use this folder** sets the game up from it into `Disc\DATA` in the game's folder, once, with a progress
   bar (about 7.5 GB): an `.rvz` by itself in about a minute; an `.iso`, `.wia`, `.gcz`, `.ciso` or `.wbfs` through
   Dolphin's `DolphinTool` in a few minutes. Afterwards you can delete the image. DolphinTool is found where Dolphin is
   usually installed; if yours is elsewhere, browse to Dolphin's folder first and pick **Use this Dolphin**. A folder
   Dolphin's Extract Entire Disc made works too.
3. To play from Steam (for Steam Input), add `MetroidOtherM.exe` as a Non-Steam Game.

Everything the game writes stays in its folder: `UserData\` (saves, settings, save states, logs, mods) and
`Metroid.ini` (your controller layout, once you change it in Options > Controls). An update keeps all of it.

## Installing on the Steam Deck (or another Linux PC)

1. Download `OtherMRecompiled-<version>-x86_64.AppImage` from
   [Releases](https://github.com/gminustwo/otherm-recomp/releases) and put it in a folder of its own, for example
   `~/Games/OtherM`.
2. Make the AppImage executable: right-click it in Dolphin (the file manager) > Properties > Permissions >
   "Is executable", or `chmod +x OtherMRecompiled-*.AppImage`.
3. Add it to Steam in Desktop Mode: Steam > Games > Add a Non-Steam Game to My Library > Browse, and pick the
   AppImage. Then it starts from Game Mode like any other game.
4. Start it. The start screen comes up first. Pick **Play** (or **Game files**) and point it at the folder that holds
   your disc image, any name, on the internal drive or an SD card. **Use this folder** sets the game up from it into
   `Disc/DATA` beside the AppImage, once, with a progress bar (about 7.5 GB): an `.rvz` by itself; an `.iso`, `.wia`,
   `.gcz`, `.ciso` or `.wbfs` through Dolphin, which is found by itself when it comes from Discover (Flathub, which
   EmuDeck installs too) or your distribution's package. Afterwards you can delete the image. A folder Dolphin's
   Extract Entire Disc made works too.

Everything the game writes stays in that folder: `UserData/` (saves, settings, save states, logs) and `Metroid.ini`
(your controller layout, once you change it in Options > Controls). Moving the folder keeps all of it.

On SteamOS, Options > Game > **Full CPU speed** lets the processor run at its full clock while the game runs (SteamOS
holds it lower to save power) and gives SteamOS's own setting back when the game ends. It is off unless you turn it on:
the game holds its frame rate without it, but it can shorten the pauses when a room loads, at the battery's cost.

## Installing on Android

It needs a 64-bit ARM phone, tablet or handheld with Vulkan and Android 11 or newer, and a controller (Bluetooth or
USB): there are no touch controls.

1. Download `OtherMRecompiled-<version>-android-arm64.apk` from
   [Releases](https://github.com/gminustwo/otherm-recomp/releases) and open it. The first time, Android asks you to
   allow installing apps from your browser or file manager.
2. Put your disc image on the device as an `.rvz` (Dolphin's format). To convert another image, use
   [Dolphin](https://dolphin-emu.org/download/) on a PC: right-click the game > **Convert File** > RVZ.
3. Start Other M Recompiled, pick **Play** (or **Game files**) and choose the `.rvz` in Android's file picker. The
   game is set up from it into the app's folder, once (about 7.5 GB, so the device needs that much free beside the
   image); afterwards you can delete the `.rvz`. The app reads no other format: it carries no console key. Or, on a
   PC, extract the game with Dolphin (right-click the game > Properties > Filesystem > right-click the disc >
   **Extract Entire Disc**) and copy the `DATA` folder over USB to
   `Android/data/io.github.gminustwo.otherm/files/Disc/DATA`.

Everything the game writes is in its folder on the device's storage, `Android/data/io.github.gminustwo.otherm/files`:
saves, settings (`Config.toml`), save states, logs, mods, `Metroid.ini` and the game's files (`Disc/DATA`). Android's
own file managers don't show that folder; connect the device to a PC over USB to reach it. An update keeps it;
uninstalling the app deletes it, so copy your saves first. Android's back button opens Options.

## Installing on a Mac

For Macs with Apple silicon (M1 or later), macOS 12 or newer.

1. Download `OtherMRecompiled-<version>-macos-arm64.zip` from
   [Releases](https://github.com/gminustwo/otherm-recomp/releases) and open it: it holds `Other M Recompiled.app`.
2. Drag the app into Applications (or any folder of your own) before you start it: started from where it was
   unpacked, macOS runs a read-only copy, and the game can't update itself in place.
3. The app is not notarized by Apple, so the first start is refused. Open System Settings > Privacy & Security, scroll
   down to "Other M Recompiled was blocked" and click **Open Anyway**. Later starts open normally.
4. Pick **Play** (or **Game files**) on the start screen and point it at the folder that holds your disc image, any
   name. **Use this folder** sets the game up from it, once, with a progress bar (about 7.5 GB): an `.rvz` by itself;
   an `.iso`, `.wia`, `.gcz`, `.ciso` or `.wbfs` through Dolphin (in Applications). Afterwards you can delete the
   image. A folder Dolphin's Extract Entire Disc made works too.

On a Mac everything the game writes goes to `~/Library/Application Support/OtherMRecompiled` (in Finder: Go > Go to
Folder): saves, settings, save states, logs, mods, `Metroid.ini` and the `Disc/DATA` set up from your disc image.
An update replaces only the app and keeps all of it.

## The start screen

Every start opens the start screen, in the style of the game's menus, before the game boots: **Play** starts the
game, **Game files** says where the game's files are and sets them up from another folder, LB / RB reach the Options
pages, **Discord** opens the invite to the Discord server in your browser, **Buy Me a Coffee** the developer's support
page, and **Quit** closes it. It works with a controller (A picks, B goes back or up a folder), the keyboard and the
mouse. To boot straight into the game, turn **Start screen** off (on the start screen, or in Options > Game), or
start the program with `--play` (for example in a Steam shortcut's launch options). While the game is not set up,
the start screen comes up anyway.

## Shaders

The game's shaders are compiled ahead of time: the program ships a list of the ~14,600 that playthroughs have used,
and every start compiles them behind the start screen and the game's first picture. The first start after an update
takes longest (about 15 seconds on a fast PC, longer on a Steam Deck); later starts take a couple of seconds.

A shader the list does not have yet compiles the first time the game needs it. Meanwhile **ubershaders** draw it: one
generic shader that reads what the game asked for, so there is no stutter and nothing goes missing. Options >
Display > **Shader compilation** offers **Ubershaders** (the default), **Skip draws** (the effect is missing for a
moment) and **Wait** (a short stutter).

Keeping every compiled shader ready takes 1 to 3 GB of RAM. On a PC with less than 14 GB the game keeps only the ones it
has used there, and reads the others from the drive when a scene needs them. Options > Display > **Shaders in memory**
sets it yourself: **Automatic**, **All** or **Fewer** (from the next start).

## Controls

The default mapping is the Dolphin profile `Metroid.ini` (in `project/controls/`; it is built
in). With an Xbox-style pad, or the Steam Deck's own controls:

| Pad | Wii Remote (held sideways) |
|---|---|
| Y | A |
| B | B |
| X | 1 |
| A | 2 |
| Back / Start | - / + |
| Start + Back together | HOME: the port's Options |
| Left stick or D-pad | D-pad (turned for the sideways remote), and the pointer while aiming |
| Hold RT | point at the screen (first-person view) |
| LT | tilt the remote back |

In the game's menus, on the title and on Game Over A accepts and B goes back (X and B swap there); **Menu accept** and
**Menu back** in Options > Controls put them on other buttons, for those screens only. Any Dolphin Wii Remote profile works the same way: put it next
to the game as `Metroid.ini`, or point `OTHERM_WIIMOTE_PROFILE` at it.

**First-person aim sensitivity** (Options > Controls) sets how far a small push of the stick moves the pointer in
first-person view: below 100% aiming near the middle is finer, and a full push still reaches the screen's edge, where
the view turns.

**Gyro aiming** (Options > Controls, off by default) moves that pointer by turning a controller with a gyro (DualSense,
DualShock 4, Switch Pro Controller), or on Android the device itself when the controller has none. It adds to the stick,
and every press of the first-person button starts from the middle. At a **Gyro sensitivity** of 100% the pointer moves as
far as you turn the controller. Through Steam Input the game sees no gyro: use Steam's own gyro settings there.

On the keyboard the arrow keys move, X or Space is 2, Z or Left Shift is 1, A is A, B is B (lock on), C or Left Ctrl
shakes, Q and E tilt, Enter or Esc is + and - or Tab is -; Options > Controls changes them. With the mouse (Options >
Controls > Mouse aims the Wii pointer, on by default), hold the right button to point at the screen (first-person
view); the left button is then A and the middle button B. Every cell of the keyboard column also takes a mouse button,
the side buttons included, so the pointing button, fast-forward or any of the game's buttons can be on the mouse.
While you play with the keyboard, or with no controller connected, the game's button prompts show your keys (and a
mouse for a mouse button); they follow whichever you used last.

## Reporting a problem

Open an issue on the [Issues](https://github.com/gminustwo/otherm-recomp/issues/new/choose) page and pick **Bug
report**: the form asks for what helps. Please check the open issues first, and report one problem per issue. What to
have at hand:

- **The version**: Options (Start + Back together, or F1) > Game > Update, e.g. "v0.1.0". It is also on the log's
  first line.
- **What happened and where**: the area and room (or menu, cutscene, loading screen) and the moment, whether it
  happens every time, and how to get there.
- **The session log (required)**: a bug report needs the log of the play session where the problem happened. Every
  start of the game makes a new folder in `UserData/Logs`, named `base_<number>_pid<number>` (the first number counts
  seconds, so a later start has a bigger one), with that session's `console.log` inside. A later start never
  overwrites an earlier log, but it does add a newer folder: pick the one from the session where the problem
  happened by its date and time, and drag its `console.log` into the issue. Only the 10 newest folders are kept, so
  attach it soon. It's in:
  - Steam Deck / Linux: `UserData/Logs` in the folder that holds the AppImage
  - Windows: `UserData\Logs` next to `MetroidOtherM.exe`
  - Android: `Logs` in `Android/data/io.github.gminustwo.otherm/files` (connect the device to a PC over USB to copy
    it)
  - Mac: `~/Library/Application Support/OtherMRecompiled/Logs`

  It lists your settings, your graphics card's memory, and what the game was doing in a slow frame, a freeze or a
  crash. Folders in your home folder show as `%USERPROFILE%` (Windows) or `~` (Linux, Mac), so it names no account:
  attach it as it is.
- **Your setup**: the controller (and whether Steam starts the game), your display, aspect ratio and frame rate, a
  texture pack if you use one, your CPU and graphics card.
- **A screenshot or a short video** for anything you can see.

A save state from just before the problem can help too, but a state loads only in versions with the same game code
as the one that made it: mention that you have one, and we'll ask for it if needed.

Ideas and feature requests go on
[Discussions > Feature Requests](https://github.com/gminustwo/otherm-recomp/discussions/categories/feature-requests)
instead, where others can upvote them; if someone asked already, upvote theirs.

## Building

### Windows

You need Windows, Python 3, the .NET 8 SDK, Dolphin (for `DolphinTool.exe` and its signature database) and your own
disc image.

```powershell
# Unpack the disc into Disc\DATA, check it, link game.rel, build the function map and names:
powershell -ExecutionPolicy Bypass -File tools\setup-otherm.ps1 -Image "<your disc>.rvz" -DolphinDir "<Dolphin folder>"
# Translate, then the C++ build in build\ (downloads the pinned toolchain into toolchain\ and the dependency
# sources into dependencies\ the first time), into Play\:
powershell -ExecutionPolicy Bypass -File tools\build-otherm.ps1
# The release zip, dist\OtherMRecompiled-v1.0.0-windows-x64.zip:
powershell -ExecutionPolicy Bypass -File tools\package-windows.ps1 -Version v1.0.0
```

### Linux and the Steam Deck AppImage

After the Windows translation above, in WSL Ubuntu (or on Linux with the same checkout):

```sh
bash tools/build-linux.sh                      # compiles the translated game with the pinned clang: ~/otherm-linux/build
bash tools/package-linux.sh --version v0.1.0   # dist/OtherMRecompiled-v0.1.0-x86_64.AppImage
```

`package-linux.sh` needs `mksquashfs`, `patchelf` and `curl`; it downloads the AppImage runtime once.

### Android

After the Windows translation above, on Windows with the Android SDK (an NDK, build-tools and
`platforms;android-35`) and a JDK 17 or newer:

```powershell
# dist\OtherMRecompiled-v1.0.0-android-arm64.apk:
powershell -ExecutionPolicy Bypass -File tools\build-android.ps1 -Version v1.0.0
```

It compiles the game with the NDK into `build-android\`, then packs and signs the APK. The signing key is made on first use as
`%USERPROFILE%\.android\otherm-release.jks`, its password beside it: keep both, since Android installs an update only
over an app signed with the same key.

### macOS (Apple silicon)

After the Windows translation above, copy its `generated\` and `dependencies\` folders into the same checkout on an
Apple silicon Mac with Xcode (or its Command Line Tools) and CMake + Ninja (`brew install cmake ninja`):

```sh
bash tools/build-macos.sh                      # compiles the translated game with Apple Clang: ~/otherm-macos/build
bash tools/package-macos.sh --version v1.0.0   # dist/OtherMRecompiled-v1.0.0-macos-arm64.zip (ad-hoc signed app)
```


| Folder | What it is |
|---|---|
| `translator` | PowerPC to C++ static recompiler (C#) |
| `runtime` | The runtime and Wii SDK HLE, with the port's own features; Other M's own code is `runtime/src/hle/otherm_*.cpp` |
| `aurora` | Aurora: Wii GX on WebGPU (Dawn), with the port's changes |
| `android` | The Android app: its manifest, icons and the Java side (SDL's activity, the file picker, updates) |
| `project` | This game: `recomp.yml`, function map and names, controls, research tools |
| `tools` | Setup, build, packaging and toolchain scripts, `ppcbin.py` (DOL reader) |

## Credits

- **[WiiCompiled](https://github.com/patchzyy/Wiicompiled)** by patchzyy and contributors, GPLv3: the recompiler and
  runtime this port's own are built on
- **Aurora** by Luke Street, MIT; Dawn, SDL3 and the other components in
  [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)
- **[Dolphin Emulator](https://dolphin-emu.org)**: the `.rvz` reader follows Dolphin's RVZ format and decoder, the
  player's own DolphinTool reads the other disc images for the start screen's set-up, and its signature database
  named SDK functions; GPL-2.0-or-later

## License

GPLv3, see [`LICENSE`](LICENSE).

Metroid: Other M is a trademark and copyright of Nintendo. This is an unofficial fan project, not affiliated with or
endorsed by Nintendo or Koei Tecmo. This repository contains no game code or data.
