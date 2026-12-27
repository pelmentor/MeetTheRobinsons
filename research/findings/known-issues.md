# Known issues / pitfalls

Known problems and pitfalls.

> See also: [debug-features.md](debug-features.md) — catalog of hidden debug features and launch flags discovered in the unpacked Wilbur.exe (cheats, FreeCam, FirstPerson, TeleporterMenu, `-letitsnow`, etc.). These aren't issues but latent capabilities.

## 1. Mouse buttons stuck after Wilbur.exe crashes / hangs

Mitigated, not fully fixed.

**Symptom**: cursor moves but left/right/middle clicks do nothing system-wide. Affects all applications until manually fixed.

**Cause**: Wilbur.exe puts its DirectInput8 mouse device in `DISCL_EXCLUSIVE | DISCL_FOREGROUND` cooperative mode, taking exclusive control of the mouse from Windows' standard input pipeline. When the game terminates abnormally (Task Manager force-kill while game is hung, the mod's hooks not shutting down gracefully, etc.) the device handle isn't released cleanly. The kernel thinks "exclusive owner" still has the mouse. Result: WM_*BUTTON / DirectInput / raw input all dropped for clicks.

Movement still works because cursor position is system-wide state, not exclusive-owned.

**Mitigations:**
- `DllMain DLL_PROCESS_DETACH` is now a **no-op when `lpvReserved != NULL`** (process termination). Running `MH_Uninitialize`, `ImGui_ImplDX9_Shutdown` and WndProc unsubclassing there, under loader lock, is a deadlock vector that contributes to zombies that wouldn't release input. See [`src/mtr-asi/src/dllmain.cpp`](../../src/mtr-asi/src/dllmain.cpp).
- `tools/run_game.py` cleans up stale Wilbur zombies on every launch (kills processes that hold the Disney mutex via `tools/find_mutex_holder.py`).

**Workarounds (in order of escalation)**:

1. Run `tools/mouse-wake.ps1` (sends `ClipCursor(NULL)`, `BlockInput(false)`, `SendInput(LEFTUP/RIGHTUP/MIDDLEUP)`, `ShowCursor(true)`). Often works.
2. `Ctrl + Alt + Del` → Cancel. Secure desktop transition releases user-process input grabs.
3. `Win + L` → log back in. Session-level cleanup releases DirectInput devices.
4. Reboot. Always works.

- `src/mtr-asi/src/dinput_hook.cpp` forces the game's DirectInput devices to `DISCL_NONEXCLUSIVE | DISCL_BACKGROUND`. Whether the stuck-mouse symptom still occurs with this has not been checked. A manual release button (design in [dinput-cleanup.md](dinput-cleanup.md)) is not implemented.

## 2. Bink intro logos at game launch

Resolved by a workaround.

**Symptom**: every launch played a string of logo `.BIK` videos before reaching the menu — which slows development runs.

**Solution:** `tools/skip_intros.py` renames the five logo files (`BinkLegal.BIK`, `legal.BIK`, `dsny.BIK`, `avlogo.BIK`, `bvg.BIK`) to `*.intro_skip`. Bink open fails for those names; game proceeds to the next stage (main menu) without crashing.

```
python tools/skip_intros.py            # rename → skip
python tools/skip_intros.py --restore  # rename back
python tools/skip_intros.py --check    # report state
```

In-game cutscenes (egy, sti, dfi, end, credits, etc.) are NOT affected.

## 3. Save slot write fails: "couldn't be written"

Not reproducing.

Saves are created without issues when launched via `Launcher.exe → Wilbur.exe -dxresolution=2560x1440 -launchit`. Earlier failures may have been correlated with broken cmdline (the launcher emits a malformed `-dxresolution=640x480-dxdiskdriveletter=c -launchit` with no space between tokens; the mod's cmdline rewrite fixes the resolution but the trailing token is still glued).

If it returns: use `Process Monitor` to capture file/registry calls during save attempt. Look for `WriteFile` / `CreateFile` failures and exact paths.

## 4. Mutex zombie blocks subsequent launches

Handled automatically.

**Symptom**: After force-killing a hung Wilbur.exe, next launch errors with **"Another instance of the Meet The Robinsons already exists. Exiting."**

**Cause**: Game creates `Global\Disney_s_Meet_The_Robinsons` mutex. The launcher AND `Wilbur.exe` both check it (the launcher via its own startup, the game via its `WinMain`). On hard kill, the kernel mutex object can outlive the process if any other process retains a `hProcess` handle to the dead Wilbur (the EPROCESS isn't reaped → the mutex handle inside it isn't closed → the named mutex stays alive).

**Solution:** `tools/find_mutex_holder.py` enumerates kernel handles via `NtQuerySystemInformation`, filters to the Mutant type, identifies the holder process, and reports it. `tools/run_game.py` runs this on every launch and `TerminateProcess`'s any holder it finds, then proceeds to deploy + launch. No more "Another instance" errors during dev iteration.

## 5. `mtr-asi.asi` file locked after game crashes

Handled automatically.

**Cause**: kernel-level cleanup delay — same root as #4 (zombie process holds the mapped image).

**Solution:** `tools/run_game.py` does a rename-trick if `Game/mtr-asi.asi` is locked when deploying:

```python
new_path = path.with_suffix(path.suffix + f".zombie-{ts}")
os.rename(path, new_path)        # the kernel handle stays with the renamed file
shutil.copy2(build_artifact, path)  # fresh DLL lands at the canonical path
```

The `*.zombie-*` files clean up themselves at the next reboot (or you can `del /q Game\mtr-asi.asi.zombie-*`).

## 6. Game hangs on shutdown sometimes

Likely fixed by the DLL_PROCESS_DETACH no-op (see #1).

If it still happens: same symptom as before — Wilbur.exe goes "Not Responding". WMI Terminate via `tools/run_game.py --clean` finishes the kill.

## 7. dxwrapper's `FullscreenWindowMode = 1` doesn't fill the screen by default

A surprise, not a bug.

Borderless centered window opens at backbuffer size. Native fill requires the **backbuffer itself** to be monitor-sized — done in the mod's cmdline hook (`src/mtr-asi/src/cmdline_hook.cpp`) by rewriting `-dxresolution=…` to monitor dims (or injecting it if the launcher passes none).

dxwrapper's `UseShadowBackbuffer` would upscale a 800×600 buffer to monitor size — that's a stretch effect, not a true high-res render. We don't use it.

## 8. Frustum culling at 16:9

`game_camera_build_view_frustum` (`0x004DF2C0`) takes `aspect` and runs only when `*(camera+144)` is set. `hk_CameraCompute` dirties the projection cache (`+112`) only, so that cached frustum can stay at the aspect it had at level load. Forcing `+144` from `hk_CameraCompute` is ineffective (see [camera-subsystem.md](camera-subsystem.md)). The per-object cull that rejects geometry reads a separate global frustum; see [peripheral-cull-pipeline.md](peripheral-cull-pipeline.md) and, for the cached buffer, [aspect-ratio-fix.md](aspect-ratio-fix.md).

## 9. Projection override on probe builds

`game_BuildPerspectiveMatrix` is called from four sites; the three non-main-camera ones (`sub_4BCE00`, `sub_4BD210`, `game_render_overlay_quad_if_enabled`) pass `aspect=1.0`. `hk_BuildProjMatrix` overrides only when the incoming aspect is outside 0.99..1.01, so those three keep their square projections. See [aspect-ratio-fix.md](aspect-ratio-fix.md).
