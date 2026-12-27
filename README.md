# Meet the Robinsons (2007, PC): display fixes and a mod menu

`mtr-asi` is an ASI mod for the PC version of *Disney's Meet the Robinsons*
(Avalanche Software / Buena Vista Games). It fixes the game's display limits on
modern hardware. It changes the running game in memory and does not edit
`Wilbur.exe` or the game's data.

The files of the game are not included. You need your own copy.

## What it improves

- **Native resolution** from the first frame: the game starts at your monitor's size.
- **Aspect ratio** that you can change while playing: 4:3, 16:10, 16:9, 21:9 or a custom value.
- **Borderless window.**
- **A frame rate limit** (menu tab Picture), off by default.
- **A mod menu** in the game (**Insert**) and screenshots (**F12**).
- **Stable exit:** no leftover process or locked mutex after you close the game.
- **Skipping the logo videos:** `tools/skip_intros.py` renames the five logo `.BIK`
  files (`--restore` renames them back). Cutscenes are not touched.

The mod is made for the retail DVD build of `Wilbur.exe`. The addresses it uses are
fixed, and it does not check the version of the game.

## How to get it

There is no release to download. You build it yourself.

You need Windows, CMake 3.20 or newer, Visual Studio Build Tools with C++, and git.

```powershell
git clone --recurse-submodules https://github.com/pelmentor/MeetTheRobinsons.git
cd MeetTheRobinsons
cmake -S src/mtr-asi -B src/mtr-asi/build -A Win32
cmake --build src/mtr-asi/build --config Release
```

The result is `src/mtr-asi/build/Release/mtr-asi.asi`. The game is 32-bit, so the
build must be `Win32`.

To install it, put [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader)
(32-bit, as `dinput8.dll`) and `mtr-asi.asi` next to `Wilbur.exe`. The project also
uses DXVK for rendering; [docs/dxvk-build.md](docs/dxvk-build.md) says how to build it.
The log is `mtr-asi.log` in the game folder.

## Known faults

- After the game crashes or is killed, mouse buttons can stay dead in all programs.
  `tools/mouse-wake.ps1`, `Win + L` or a reboot restores them.
- At 16:9, geometry can pop at the screen edges.
- Reflections or shadows may look slightly wrong at aspect ratios other than 4:3
  (found in the code, not confirmed on screen).
- There is no Russian translation.

Details: [research/findings/known-issues.md](research/findings/known-issues.md).

## For developers

The tree also holds experimental LAN co-op work; it is not a finished feature. Its
scope is in [docs/COOP_SCOPE.md](docs/COOP_SCOPE.md).

```
src/mtr-asi/        the mod (CMake, MinHook, Dear ImGui)
tools/              helper scripts, see tools/README.md
docs/               architecture, test runs, conventions, co-op scope
research/           reverse-engineering notes (research/findings/, one topic per file)
ida/                notes on the IDA databases (the databases are not in the repository)
third_party/        DXVK and dxwrapper submodules
reference/          outside reference material
```

Where to start:

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): how the parts fit together.
- [docs/REVERSE_ENGINEERING.md](docs/REVERSE_ENGINEERING.md): naming and annotation conventions.
- [research/findings/symbol-table.md](research/findings/symbol-table.md): names and addresses.
- [research/findings/coop-engine-notes.md](research/findings/coop-engine-notes.md): the engine facts behind the co-op code.
- [docs/AUTONOMOUS_TESTING.md](docs/AUTONOMOUS_TESTING.md): running the test scenarios.

## Legal

The repository contains no game binaries and no game assets. The notes on function
names and structures are research notes for interoperability and preservation. The
submodules keep their own licences.
