# High-FPS render decoupling

How Wilbur.exe ties time to frame rate, and how mtr-asi decouples simulation
from render: dt correction, optional sim throttle, snapshot interpolation.

## Time sources

| Global | Meaning |
|---|---|
| `flt_6FFCBC` (`0x6FFCBC`) | universal fixed step, `0.003f` (bytes `A6 9B 44 3B`); about 153 xrefs |
| `flt_6FFCC8` (`0x6FFCC8`) | second copy, read once by `sub_4F75D0` (FX explosion setup) |
| `dword_6FFCA4` (`0x6FFCA4`) | frame dt in milliseconds |

- There is no accumulator in the engine pump: each rendered frame is one full
  simulation pass, so every consumer of the fixed step scales with frame rate.
  `0.003` per call is real time only at about 333 calls/s.
- `flt_6FFCBC` is initialised to `0x3C8B4396` (about 0.017) at `0x6A3F8A` /
  `0x6A3F9E`, yet holds 0.003 at run time. The only static direct writer is the
  init; the override is indirect (candidate: `sub_668850`, which stores 0.003 to
  `[esi+0x20]`). `sub_579EF0` / `sub_57A2C0` also carry 0.017 defaults.
- The image has no double-precision 0.003 and no other 0.003 float bytes.
- `dword_6FFCA4` readers: `sub_60EED0(dt = ms * 0.001)` (tail of the sim
  aggregator; walks list `dword_744C4C`, calls `vtable[2](this, dt)`),
  `tick_2d_overlay_pass` when `unk_71D2A0` is set, `particle_buckets_sweep_a`
  (stores it in `dword_724DFC[1]`, used by `particle_update_tick` for entries
  with flag `0x2000000`), `sub_41A870` / `41BE20` / `41CC60`.
- Who writes `dword_6FFCA4` is not settled: the throttle code takes
  `sub_57A2C0` to write it every pump iteration; the dt-correction code and a
  byte sweep find only an init-time write (`0x6A3F60`).
- `game_get_time_ms` is QPC-based.

## Pumps

Main pump `sub_572040` (runs while `a1[170]` is set):
`sub_57A2C0` -> `simulation_tick_aggregator` (`0x67F430`) -> `sub_609B90` ->
`render_frame_top_level` (`0x4D22D0`) -> `sub_5908C0` (post-render; calls
`post_render_entity_sweep`).

Alternate pump `engine_pump_alt` (`0x682010`, vtable slot at `0x6791F0`):
`timer_wheel_pretick` -> `sub_5AD4D0` -> `engine_pump_alt_pre_sim` (`0x6813C0`:
chain physics, managed objects) -> `alt_pump_subsystem_sweep` -> halo block
(`0x68149A`) -> `wave_grid_tick` (if `dword_71D790`) -> sim aggregator ->
render. The halo block is described in [render-pipeline.md](render-pipeline.md).

Sim always runs before render in the same iteration.

## Per-frame dt consumers

| VA | Function | Path | Notes |
|---|---|---|---|
| `0x4DC150` | `physics_state_machine_tick` | sim | velocities and timers |
| `0x4B9F60` | `entity_transform_tick` | sim | walks `dword_724DE4`, writes entity `+0x58` / `+0x70` |
| `0x4E2B00` | `anim_controller_advance` | sim | `time += 0.003 * rate` |
| `0x4BAA40`, `0x4D3E50` | `particle_buckets_sweep_a/b` | sim | |
| `0x4D1D60` | `trail_subsystem_tick` | sim | |
| `0x584780` | `frame_dt_ring_update` | sim entry | 15-slot ring |
| `0x58C000` | `pathcam_smooth_pretick` | render | camera spring |
| `0x4A9F10` | `tick_2d_overlay_pass` | render | HUD tweens via `sub_4A8B40(dt)`; real dt if `unk_71D2A0` |
| `0x4C24E0` | `render_uv_scroll_tick` | render | inline 0.003; U `+44 += 0.003*+52`, V `+48 / +56`, third `+68 / +72`; about 132 calls a frame from `render_uv_scroll_pass` (`0x4C4110`) |
| `0x4D1FB0` | `render_screen_shake_tick` | render | real dt; 0.003 fallback when `unk_725E9C`; writes RGBA at `unk_725E94` |
| `0x4AE300` | `chain_physics_tick_pass` | alt | list `unk_71D33C`; `chain_physics_solver` `0x4ADBD0`(0.003, damping); damping via `sub_57A060` is rate-aware |
| `0x4B3BC0` | `managed_object_list_tick` | alt | per object `vtable[8]`, `vtable[11](0.003)` |
| `0x4B15C0` | `wave_grid_tick` | alt | water grid; solver `wave_grid_solver` `0x4B0270` |
| `0x681380` | `timer_wheel_pretick` | alt | `timer_wheel_advance` `0x586F30`(real_dt, 0.003, flag) |
| `0x596610` | `post_render_entity_sweep` | main | step `0x596570` |
| `0x602F10` | `alt_pump_subsystem_sweep` | alt | gated by `dword_74467C` |
| `0x6582F0` | `alt_pump_pre_sim_audio_sweep` | alt | third loop integrates 0.003 |

`sub_4D30A0` uses 0.003 as an epsilon; `sub_4C5730` passes `0.003 * 1000` as a
constant argument. Most other xrefs are dead or init-only code.
`sub_4F45F0` (particle integrator) takes dt as a float argument instead of
reading the global.

The PathCam smoother `sub_405630(target, current, ..., dt, rate)` is
`out = current + dt/(dt+rate) * (target - current)`: with a fixed dt its
responsiveness follows the call rate (dt 0.003, rate 0.5: 0.6% per call).

## dt correction (`dt_correctness.cpp`, on by default)

- Writes `flt_6FFCBC` = real elapsed seconds since the consumer's last run,
  clamped to 0.0005..0.0667, from three places: the `camera_apply_all_active`
  hook (render frame), the sim-aggregator hook (sim run) and the alt pump.
  The render write also refreshes `dword_6FFCA4` (1..100 ms).
- With it on, per-subsystem throttles are off and every consumer, PathCam
  included, runs each frame.
- Time scale modes: RealTime; SlowMoAtLowSim (dt scaled by `sim_hz/60`);
  VisualLockToSim (the per-subsystem throttles come back, `sub_4F45F0` gets
  dt 0 on frames without a sim tick; the render write stays real, since camera
  splines and fades read it).
- Particle feel: trail and particle sweeps run with the step lerped between
  vanilla 0.003 and the corrected value (mix 0 = vanilla, the default).

## Sim throttle (`sim_decouple/`)

- Hooks the sim aggregator; skips it until `1/target_hz` has passed, using an
  accumulator (`next = prev + step`, resync after a 500 ms stall).
- Render-path hooks follow the aggregator's run/skip decision: several of them
  fire many times a frame, so a per-call time gate would break the batch.
- On a sim run under throttle it overwrites `dword_6FFCA4` with the real ms
  since the last sim run (cap 100), so dt-driven subscribers are not fed the
  per-pump value.
- Auto-disabled in mini-games (screen-stack substrings `DigDug`, `MiniHamster`,
  `ChargeBall`, `WilburMiniGames`), which also turns interpolation off.
- The engine stops calling the aggregator during loading and pause.

## Snapshot interpolation (`interp.cpp`, `interp/`)

All clients are opt-in and act only while the sim is throttled.
`alpha = clamp((now - curr.qpc) * target_hz / qpc_freq, 0, 1)`; the shown state
is about one sim window behind. Holding right mouse (configurable key) snaps
alpha to the newest state for aiming.

- **View**: `camera_apply_all_active` (`0x4C1E40`) post-hook. Per-camera apply
  `sub_4C1BA0` leaves view at `0x724C10` and world (= inverse view, row 3 =
  camera position) at `0x724C50`; last write wins. A new pair is captured on
  the first apply after a sim tick. Matrices are row-major D3D: translation
  indices 12..14, forward axis 8..10. The default blend interpolates camera
  position and rotation in world space and rebuilds the view; rotation is a
  quaternion slerp. No restore is needed: the sim never reads these globals and
  the next apply overwrites them.
- **Cut detection**: no blend when translation jumps more than 5 units or the
  forward axis turns more than 30 degrees between snapshots.
- **Player**: entity from `entity_lookup_by_name_retry("player", 1)`
  (`0x5AC8F0`), pos `+0x58` (3 floats), rotation `+0x70` (row-major 3x3). The
  interpolated value is written after saving the real one and restored before
  the next sim tick, because `entity_transform_tick` reads its own state.
  A jump over 10 units in one tick is a teleport and snaps. The pointer is
  re-resolved every 60 frames (level changes).
- **NPCs**: walk the transform list `dword_724DE4` (node `+0x04` next, `+0x40`
  entity, `+0x44` flags with `0x10` = skip, `+0x5C` inner transform with pos
  `+0x58` and rotation `+0x70`); 64 slots, SEH around writes since entities die
  between ticks; same save/restore as the player. The registry hash
  `dword_7427C0` is only reachable through the thunked iterator `sub_4B6730`.
- **Halos** have their own fix: see [render-pipeline.md](render-pipeline.md).
- Not interpolated: skinning bones (TRS builder thunk +161538), particles.
- Possible side effects: frustum culling uses the camera's own cached state
  (`+0x34`), so an object at the frustum edge can lag one sim window; shadows
  likewise.

Mouse input shows no frame-rate coupling; cutscene cameras are PathCam paths.

## See also

- [`frame-pacing.md`](frame-pacing.md) — FPS limiter
- [`systems-survey.md`](systems-survey.md) — sim tick map
- [`animation-system.md`](animation-system.md) — anim controllers
- [`player-system.md`](player-system.md) — PathCam
- [`entity-system.md`](entity-system.md) — entity lists
