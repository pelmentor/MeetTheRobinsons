# Co-op and engine notes

Engine facts behind the experimental co-op code, by subject. Addresses are for the
retail `Wilbur.exe` at image base 0x00400000.

## Code layout and reverse-engineering rules

- Section `rr01` is SecuROM stolen-byte / runtime-decompressed code. Thunks forward through `g_securom_thunk_table_base + N` (`sub_48D780` +207650, wilbur ctor; `sub_421A50` +208462). Static analysis sees only the forwarder; `define_func` often fails although runtime bytes decode cleanly.
- In `rr01`, a prologue-shaped byte run with no static xref is not proof of a function entry. `0x51F4D0` is such a case (an SEH/`__try` prologue inside a larger body): a detour there installs but receives garbage arguments and crashes.
- `xrefs_to` misses strings pushed as immediates (`push offset str`). Search by immediate value to get the full caller list.
- Much of the engine is built with `/Oy` (no frame pointers): stack walks are heuristic.
- SEH-guarded probes raise caught first-chance AVs. A one-shot vectored handler reports those instead of the fatal fault; log several and take the last.
- Hex-Rays can infer `__stdcall`/`__thiscall` wrongly (thunk wrappers, unused `ecx`). Confirm conventions at call sites.

## Player entity, classes and world

### Player entity and world

- Player-control manager singleton 0x728A40; `[+4]` is the local player entity ("engine wilbur").
- "In gameplay" test: `0x5AC8F0` (thiscall, mgr = `*0x7425AC`, "player", 1) returns non-null. The screen stack top can stay "WilburMainMenu" during gameplay, so screen names are no gate.
- Entity: name +0x54, position vec3 +0x58, 3x3 rotation (9 floats) +0x70, visibility byte +204, network manager +216 (dword index +0x36), per-entity property bag +0xC7C.
- Wilbur: data registry +0xCCC, subscriber (component) list +0xD04, walked by `0x5AD9B0` (thiscall(wilbur), single caller 0x552500, calls `vt[13]` of each node). Scene tick 0x5AD4D0.
- Entity vtable 0x6CC9A8 (whether it is Protagonist's or Wilbur's is not settled); `vt[0](e,1)` is the scalar deleting destructor.
- Transform list head 0x724DE4; node next +0x04, flags +0x44 (bit 0x10 = skip), entity +0x5C.

### Classes and object layout

- The player class is `wilbur`. `protagonist` is registered but never looked up in normal play or save load.

| Item | Value |
|---|---|
| class registry head / lookup | `0x705454` / `0x5A04F0` `cdecl(name, head)` |
| wilbur registry entry | `0x6B8614`: {vt0 `0x48D5E0`, vt1 `0x48E030`, inline name} |
| wilbur factory | `0x48E030` (entry vtable[+4]); 3404 B; ctor `0x48D780`; adds InventoryList "player" |
| `0x48D8A0` | another 3404 B wilbur allocator, unused by the factory dispatch |
| wilbur vtable | `0x6B8730`, 66 slots (`0x6BC9F0` is string data) |
| protagonist | wrapper `0x5B71C0` (ignores bag) -> ctor `0x5B6F40`; 3276 B; vtable `0x6CC9A8`; descriptor `0x6CC980` |
| actor base ctor / field zeroer | `0x5B3F10` / `0x5B37C0` (zeroes +0x1EC) |

| Entity offset | Meaning |
|---|---|
| +0x54 | name |
| +0x58 / +0x70 | position (3 floats) / rotation matrix |
| +0xD4 bit 0 | precondition for component tick |
| +0x1EC..+0x1F8 | 4 primary bag-chain pointers |
| +0xC7C (3196) | per-instance key/value bag |
| +0xCCC | named registry |
| +0xCAC | sub-object pointer (slot 2 forwards to it) |
| +0xD04 | component chain head |

- No engine field gives an entity a player index.
- Wilbur vtable: 0 dtor `0x48EC40`; 2 `0x5B6EF0` forwarder; 4 stub; 8 returns "Protagonist"; 10 actor post-init; 17 `0x5AE740` component lookup by name (first component whose vt[6] and vt[26] are true); 21 `0x5AD9B0`; 26 `0x5B40C0` script-command dispatcher. There is no per-frame tick slot.

## Property bags and the entity factory

### Property bags

- A bag handle is one `void**`: head pointer at +0. Node: [0] next, [1] key `char*`, [2] value `char*`.
- The template initialiser parses one `key=value` only; add others with the set-KV call. A `a=1; b=2` template leaves lookups NULL and crashes in class-name compare.
- `0x4B95A0` merge `thiscall(dst, src)`; `0x4B8E40` bag init; `0x4B8F00` get.
- The engine's wilbur bag is exactly `class=wilbur`, `model_name=avatars/wilbur_low`. NPC `compActor` bags carry 40+ keys.

### Entity factory

- `0x5B96F0` `cdecl(bag*, const float pos[3], float yawRadians)`. `pos` must be non-NULL.
- Order: class lookup, class ctor, set name, merge bag into +0xC7C, validate `0x55AD20`, transform `0x5B20F0` (calls vt[13], protagonist `0x5B2080`, which only reads +0x1EC..), vt[10] post-init, register active `0x5AD410` or queued `0x5AD3E0`, `cdecl(entity, prop)` post-init `0x55AF00` (IAT slot `0x00F8DED0`; prop key string `0x6A8888`). Failure paths call `vtable[0](entity, 1)` and return NULL.
- Validate = any of `0x55AC90`, `0x729748` pointer (always NULL), `0x55AC40`.
- With the 2-key wilbur bag it passes, +0x1EC is non-NULL and the factory returns a full wilbur. With a wrong bag (no `model_name`) validation fails and +0x1EC stays NULL, so forcing past it faults in actor init.
- Actor post-init `0x5B7010`: calls `0x5B1E10`, creates a 152 B object at +0xCAC if absent (`0x5794D0`, `0x5B6E80`, `0x579BF0`), sets +0xCA8. `0x579BF0` is a state/transform reset, not input binding.
- `0x5B1E10` dereferences +0x1EC without NULL checks (`0x5BBD10` reads +0xA4; later +0xAC), calls vt[44], clears 0xA50 bytes at +0x1FC, loads `mdb1..4`, `anim1..4`.
- Other route to `0x5B7010`: actor vt[11] `0x424182` (SEH thunk) -> `0x5ADC56`.
- Second factory `0x5B96A0` `cdecl(className, bag)` uses registry head `0x7429C8`; level-load loop `0x542DB0` uses it and repeats validate / post-init inline.
- At load the script side builds the wilbur through `0x5B96F0` from code outside the exe image. The factory has 20+ direct callers (`0x417xxx`-`0x418xxx`, `0x43D1CC`).
- Wilbur's ctor resolves some 40 component classes by name (lookup RA `0x5CEF91`).

### Entity factory and class registry

- `entity_factory_construct` 0x5B96F0, called as `__cdecl(bag*, const float pos[3], float yaw_radians)`. A NULL position crashes in transform setup 0x5B20F0 (writes +0x58 and +0x70, then calls `vt[13]`).
- Order: read `class` from the bag, find the class entry, `entry->vt[1](bag)`, apply `name`, merge the bag into the entity, validate (0x55AD20), transform, `vt[10]` (failure destroys), register active 0x5AD410 or queued 0x5AD3E0, set +204, post-init 0x55AF00.
- 0x55AF00 is a thunk (`jmp [0xF8DED0]`), `__cdecl(entity, value)`. Detouring the thunk crashes at boot; hook the target read from the slot.
- 0x5B96A0 is a lookup-and-construct variant without name registration and post-init.
- Registry head pointer 0x7429C8; entries are `{vtable, next}`; `vt[0]` = class name, `vt[1]` = construct. Lookup 0x5A04F0 is case-insensitive (compare 0x63599D); link 0x5A0480 pushes front, skips duplicate names.
- 17 classes: protagonist, actor, compActor, plant, triggerbox, playerActor, ColorGun, testPlayer, miniHamsterPlayer, digDugDoor, digDugSwitch, digDugMoveable, digDugScrewball, digDugAnt, wilburDigDug, wilbur, digdug.
- The player in normal gameplay is class `wilbur` (not `protagonist`): entry 0x6F57A0, vtable 0x6B8614, factory 0x48E030 (3404-byte instance, thiscall(entry, bag)). `protagonist` (ctor 0x5B71C0, 3276 bytes) and 0x48D8A0 are not used in normal play.
- The game's own player bag has two keys: `class=wilbur`, `model_name=avatars/wilbur_low`, no `name`.
- Bag: one head pointer; nodes `{next, key_id, value_id}` with strings interned by 0x5D3E30. `bag_init_from_template` 0x4B9750 (thiscall, thunk) parses ONE `k=v`; add more with `bag_set_kv` 0x4B93D0. `bag_merge_into` 0x4B95A0. The factory consumes the bag.
- `sub_5B40C0` is not the factory: it dispatches scripted-event commands by the `commandType` property (actorActivate, addInventory, changeMusic, fadeIn, checkpointStart, ...).
- Level scripts (`.sx`) create the player through the same factory.

## Frame and component ticking

- `0x682010` pump: `0x5AD4D0` at +0x0E, then aggregator `0x67F430` (transforms `0x4B9F60`, physics, trails, particles, animation).
- `0x5AD4D0`: two passes over the list at entity manager +312 (node +0x20 = next), calling vt[2] then vt[4]; it also reaches `0x5AD9B0` via vt[1] of the object at +0x20.
- `0x5AD9B0(entity)` walks +0xD04 and calls vt[13] (+0x34) on each component, ignoring the result. Node: [0] component, [1] prev, [2] next. Component +4 = owner entity.
- `0x5AD890` find-or-construct component; `0x5AD910` activation pass (vt[+44], vt[+36]); `0x5AD820(entity, name)` lookup; `0x5D3B80` global tickable insert.
- vt[2] is a class-name getter on some components (e.g. `0x4F8CF0`): a wrapper must preserve EAX/EDX.
- The engine depends on component vtable addresses: pointing one object at a cloned vtable crashes; patching slots in the shared vtable in place works (class-wide effect).
- Global frame dt at `0x6FFCBC`.

### Wilbur's 40 components (chain order)

`-` = vt[13] is the empty stub `0x59AAF0`.

| # | Vtable Class vt[13] | # | Vtable Class vt[13] |
|--|--|--|--|
| 0 | 6D11F8 Rider 5EBA80 | 20 | 6ACE60 ScannerMissionSay - |
| 1 | 6C4D40 ViewDriver 5454B0 | 21 | 6C1008 OnDemandHelp 52D4A0 |
| 2 | 6AFF98 TargetSelectDriver - | 22 | 6CE540 OnDemandHelpSay - |
| 3 | 6AFDA0 TargetRelativeDriver - | 23 | 6CE120 Say - |
| 4 | 6B05B8 WilburDriver 459D40 | 24 | 6D1E20 AvatarFX - |
| 5 | 6CE488 SimpleCollision - | 25 | 6D2440 Footfall - |
| 6 | 6D0F00 GroundFollower 5E93A0 | 26 | 6AB5B0 EgyptTutorial - |
| 7 | 6AE540 HavocBurrowController - | 27 | 6C1920 DamageSurfaceTracker 532860 |
| 8 | 6B0128 TBeamController 4558A0 | 28 | 6C1AB0 VibrateJoystick 532B40 |
| 9 | 6D1408 GroundHeight - | 29 | 6CEDD8 HealthTracker - |
| 10 | 6B02A0 TransporterCannonController 4566D0 | 30 | 6CF118 Teleport - |
| 11 | 6AF278 PushPullController 44D680 | 31 | 6C4F90 Respawn 546100 |
| 12 | 6AF8C0 SlideController 450B60 | 32 | 6CE3E0 Afflictions - |
| 13 | 6AF708 SidleController 44FDA0 | 33 | 6CEC38 InteractionMonitor 5D32D0 |
| 14 | 6AEA90 LedgeController 448310 | 34 | 6D1128 InventoryList - |
| 15 | 6AE830 LadderController 4462C0 | 35 | 6D1798 ActionHandler - |
| 16 | 6CE9E0 SimpleGroundController - | 36 | 6ADB00 ClimbController 43B310 |
| 17 | 6CE048 HeadControl - | 37 | 6D19E8 Magnet - |
| 18 | 6C5068 Shadow - | 38 | 6AE698 JumpScanner 442BC0 |
| 19 | 6D1AB0 ActorLighting - | 39 | 6B7BF8 WeaponInventory 48A130 |

- GroundFollower's tick only copies owner +0x58..0x63 into itself (+0x28) and clears +0x34/35; its predicate vt[6] `0x422D00` reads its own +0x0C/+0x0E.
- Many movement controllers call `0x55D8F0(x)`: passes a lazily set global name pointer (`0x7298A0`) to x->vt[17] and returns result-4.

## Per-entity named registry

### Named registry (per entity, at entity+0xCCC)

| VA | Function |
|---|---|
| 0x5CB310 | lookup `__thiscall(registry, name, unused)`; hashtable at registry+8 |
| 0x5CB350 | lookup `__thiscall(registry, name)` |
| 0x5CB160 | resolve slot: run lazy init, return `**(slot+0xC)` if kind 5, else 0. Not NULL-safe |
| 0x5CB220 | `(slot, value)`: kind 5 only, writes `**(slot+0xC) = value` |
| 0x5CB420 | insert `__thiscall(registry, value, name, kind, storage, callback)` |
| 0x5CB120 | registry walker |
| 0x5D3730 | hashtable find `(table, key, len)` -> &value or 0 |
| 0x5D3E30 / 0x4369C0 / 0x5832C0 | name intern / key hash / engine malloc |

- Slot record (28 B): +0 value/type arg, +4 needs-init byte, +8 `int cdecl cb(arg0, slot)`, +0xC storage cell, +0x10 kind, +0x14 name id, +0x18 inline-storage byte.
- Kinds: 0,1,6 = 4 B; 2 = 12 B; 3 = 1 B; 4 = 36 B; 5 = resource (pointer in a cell, so the instance needs two derefs).
- Hashtable: +0x04 shift, +0x08 sub-mask, +0x10 bucket array, +0x1C initialised, +0x24/+0x28 size and mask. Node: +0 next, +4 hash, +8 key, +0xC length, +0x10 value.
- The mapper appears lazily: first no slot, then a slot with NULL instance, then instance and vtable.

### Per-entity registry (+0xCCC)

- Struct: slot vector handle at +0 (data, size, capacity), hash table at +8 (two-level buckets; node `next, hash, key, keylen, slot` with the slot at +0x10).
- Slot (28 bytes): owner +0, allocated flag +4, storage cell pointer +0x0C, type +0x10, name hash +0x14, owns-storage byte +0x18.
- Cell sizes by type: 0 dword 4, 1 float 4, 2 vec3 12, 3 byte 1, 4 = 36, 5 resource pointer 4, 6 dword 4.
- Lookup 0x5CB310 `(registry, 0, name, 0)`, insert 0x5CB420 `(registry, 0, owner, name, type, 0, 0)`, write 0x5CB220. Insert's return value is NOT the slot: look it up again (using it corrupts the +0xD04 list).
- The player has 21 keys: gravity(-22), DesiredDriverSpeedSquared, onGround, onSteepGround, onActor, groundNormal, groundPosition, stopPushing, terrainCollide, fellToDeath, health(120), groundScanPoints, bControlDisabled, maxComponents(40), capsuleNodePtr, capsuleOrigin, capsuleEnd, capsuleRadius(0.3), focusOffset, AvatarFriendly, ControlMapper.
- `0x5AD820` is `this+0xD04` sibling-subscriber lookup by name (to 0x5D38D0), not a registry call.

## Input

### Input: the live path and the dead one

- `0x745B70` (`g_input_mgr`: player count = 1 at +0, state pointer at +4) is not consumed in gameplay. Its 4 xrefs are all in `sub_526960`.
- Gameplay buttons go through `ControlMapper`: `sub_5CB310(owner+0xCCC, "ControlMapper", 0)` -> `sub_5CB160(slot)` -> virtual call. The name string is `0x6A6EE0`; 60 code sites push it, all but the attach site are readers.
- No method or lookup takes a player index. The registry is per entity (`+0xCCC`), so which mapper a caller gets depends on the entity it asks. With one wilbur, everything resolves to one instance.
- Main-menu input does not use `ControlMapper`. Gameplay does about 150 lookups/s.
- Exemplars: `sub_44E520` (push 2; `call [vt+0x14]`), `sub_42E860`. Some rumble code (`sub_5B8D80`, `sub_5F2440`, `sub_5F2F50`) reaches it through data refs.
- Rumble helpers, not virtual: `0x56E840` pulse(slot, intensity|flags, duration), `0x56E860` enable(bool), `0x56E880` query.

### ControlMapper object

Size 0x164 (356 B), vtable `0x6A639C` (static). Construction: `0x4ABBA1` (new) -> `0x4013E0` (ctor) -> `0x56EBF0` (base ctor, `(this, name)`, vtable `0x6A6368`, name "Wilbur").

| Offset | Field |
|---|---|
| +0x04 | input device pointer (`dev`), NULL after ctor, attached later |
| +0x08 | enable byte A (=1) |
| +0x0C | int[19] button -> analog axis map |
| +0x58 | float[19] analog scale (1.0) |
| +0xA4 | int[19] button -> device button map |
| +0xF0 | 2-byte [prev,curr] ring x18 (engine's d-pad edge cache from analog axes) |
| +0x114 | tick-active byte (gates tick body) |
| +0x118 | float axis threshold |
| +0x130 | name string |
| +0x150 | enable byte B (0 after base ctor) |
| +0x154, +0x158 | floats, 0.5 |

| Slot | VA | Meaning (all `__thiscall`) |
|---|---|---|
| 0 | 0x6914F0 | scalar deleting dtor |
| 1, 2 | 0x4F92A0, 0x59AAF0 | no-ops |
| 3 | 0x56EEC0 | tick: shift ring curr->prev, jump to `0x56ECE0` |
| 4 | 0x56E8D0 | `float GetAnalog(button)`: `dev` axis float x scale |
| 5 | 0x56E940 | `bool WasJustPressed(button)` (0 -> 1 edge) |
| 6 | 0x56E9C0 | `bool WasJustReleased(button)` (1 -> 0 edge) |
| 7 | 0x56EA40 | `bool IsHeld(button)`: `sub_5707C0(button,1)` or ring curr byte |
| 8 | 0x401000 | load button profile 0..12 (`BindButton` 0x56E710) |
| 9 | 0x401270 | load hat profile 0..12 (`BindHat` 0x56E8A0) |
| 10 | 0x56EB60 | `GetMousePos(out2)` from `dev+0xA0` |
| 11 | 0x56EBC0 | `bool` device-alive byte `dev+0xA8` |
| 12 | 0x56EE50 | `GetVec3(out3, idx)` from `dev+0x7C+12*idx`; disabled: (0,-1,0) |

- In ordinary gameplay only slots 3-7 are called (slot 5 dominates, about 2000/s; slot 3 from one site, RA `0x56F361`). Slots 8/9 run only at setup.
- Tick body `0x56ECE0`: when active, reads `dev+0x34`/`+0x38` (stick X/Y), writes curr bytes for buttons 1..4 by threshold, then `sub_56EAA0` for each.

### Input device (`dev`)

- `+0x0C` 2-byte [prev,curr] per button; `+0x30` float axes; `+0xA0` mouse pair; `+0xA8` alive; `+0xB4` non-zero selects an alternate query mode.
- Observed gameplay class vtable `0x6C80B8` (init `0x524B22`, no static xrefs), larger than 512 B, with an embedded hashtable.
- Base vtable `0x6C8150` (ctor `0x570820`). Sibling class vtable `0x6C8C40`: ctor `0x576A60`, alloc `0x573A20`, 20284 B.
- A byte copy of the first 4 KB of the live `dev`, swapped into `mapper+4`, behaves identically, also when swapped repeatedly.

### ControlMapper attach at level load

- Code around `0x51F4D0`: `EBX` = player controller manager (static, `0x00728A40`), `ESI` = player index, wilbur = `*(mgr + 4 + 4*index)`; `mgr+0x3C4` is also used.
- If the wilbur's bag has `useTestPlayerControlMapper` (`0x6BFE4C`): alloc 0x16C, ctor `0x534900` (vtable `0x6C1F2C`, floats 0.5 at +0x164/+0x168). Otherwise the default mapper from `0x421A50(wilbur)`.
- Then: global list insert `0x56F510(0x72F4C8, mapper, i)` (16-byte bucket stride; mapper +0x15C prev, +0x160 next), virtual slot 1, `0x56F110`, registry insert (value = the wilbur, kind 5; call returns to `0x51F58D`), lookup, `0x5CB220(slot, mapper)`, post-install `0x4420D0(wilbur)`.

- ControlMapper singleton vtable 0x6A639C; device pointer at instance+4. `vt[3]` = Tick (once per sim frame, caller 0x56F361, outside any entity tick), `vt[4]` GetAnalog 0x56E8D0, `vt[5]` WasButtonJustPressed 0x56E940.
- Device (vtable 0x6C80B8): 18 (previous, current) button byte pairs +0x0C..0x2F; analog floats at +0x34..+0x40; mode-flag dword +0xB4 (non-zero enables synthetic fallback 0x41A620/0x41A5E0); pointer at +0xCC to static subdevice 0x71AD1C (vtable 0x6C8368); DirectInput scancode keymap +0xC0..0x130; ten 20-byte subdevice descriptors from +0x148. Poll-and-write function: 0x572340.
- Per-player routing: clone the device (4096 bytes), zero +0x0C..0x43 and dword +0xB4, and swap instance+4 around `0x5AD9B0` for the second wilbur, restoring under `__finally`. The engine does not poll the clone. `write_p2_state` fills it from the peer's input packets (below).
- Player index = order of creation through 0x48E030 (two slots).
- DirectInput: the mod forces NONEXCLUSIVE|BACKGROUND (EXCLUSIVE|BACKGROUND is rejected for keyboards). Mouse state is zeroed for an unfocused window once a screen exists (zero mouse during splash hangs init); the keyboard is shared by both instances.

## A second player: spawn and crash causes

### A second wilbur: crash causes

- A factory-built extra wilbur has the same 40 components in the same order, but not the registry entries added outside the factory.
- No `ControlMapper`: ViewDriver tick `0x5454B0` passes a NULL slot to `0x5CB160` (AV at `0x5CB163`). The same tick also looks up `WeaponInventory` (`0x6A88E8`) and `aimTurning` (`0x6C4F40`).
- Sharing the first wilbur's mapper: insert a kind-5 slot, then write the instance `**(srcSlot+0xC)`. Writing the cell address (one deref) ends in a call to address 2.
- With the mapper alone, ticking still faults: `0x4CD7B0` passes NULL to `0x58D330` (reads +0x50).
- Unlinking its real-tick components from its +0xD04 chain around `0x5AD9B0` keeps it alive; empty-stub ticks and GroundFollower are safe to leave.
- Destroying it at once with `vtable[0](entity, 1)` is also stable.

### Second player: spawn and crash causes

- A second `wilbur` built by the factory at the local player's position survives only with: the registry cloned onto it (values copied, resource instances shared) and VibrateJoystick skipped for it.
- Without a `ControlMapper` key: ViewDriver `vt[13]` 0x5454B0 gets NULL from lookup and 0x5CB160(NULL) faults at 0x5CB163. Other wrappers reading the registry (WilburDriver, ClimbController, OnDemandHelp) fail the same way. The engine's CM attach routine is 0x51F4D0 (runtime-thunked).
- VibrateJoystick (vtable 0x6C1AB0, `vt[13]` 0x532B40, owner at wrapper+4, reads owner+0x1A8, uses `*0x7287F0`) reaches, through thunk 0x51EB40 (slot 0xF8E718), `sub_58D330(NULL, "Avatar")`, a named-list lookup (head this+0x50, key node+4, next node+0x48) that faults at 0x58D331. Cause of the NULL is unknown. The mod hooks `vt[13]` and returns early for a remote avatar (it has no local controller).
- Hooks: `src/coop/coop_spawn_probe.cpp`, `coop_registry_mirror.cpp`, `coop_vibrate_route.cpp`.

## Dual launch on one machine

- Wilbur.exe and Launcher.exe take the mutex `Global\Disney_s_Meet_The_Robinsons` and exit with "Another instance" on `ERROR_ALREADY_EXISTS`. The launcher exits before the game starts.
- With `-mtrasi-coop-host` or `-mtrasi-coop-connect`, the mod detours `kernel32!CreateMutexA` and `CreateMutexW` from DLL_PROCESS_ATTACH and renames exactly that mutex to `..._pid<PID>`. Without those flags nothing is hooked. A non-coop instance can then start beside coop ones.
- `-mtrasi-coop-port=N` gives the log name `mtr-asi-N.log`; `-mtrasi-keep-dxresolution` keeps a small window.

## Network transport and pose sync

- Flags: `-mtrasi-coop-host PORT` (binds 0.0.0.0, learns the peer from the first datagram), `-mtrasi-coop-connect IP:PORT` (connected UDP socket). One peer; wire id host 0, client 1.
- Winsock UDP, receive thread with 250 ms timeout; the callback must be set before start. Sends happen on the sim thread, outside the player-manager lock.
- Protocol version 4, little-endian, magic 0x4F43524D: header 8 bytes (magic, u16 version, u8 type, pad), pose body 52 bytes (u8 player id, pad, u16 sequence, pos[3], rot[9]). Types: 1 pose, 2 input, 3 level transition, 4 level transition ACK. Pose and input are sent every sim tick (60 Hz).
- `MtrRemotePlayer` (network/interpolation state) wraps the engine entity; it interpolates between the last two snapshots, stamped with local receive time. A remote avatar is spawned automatically once a packet arrives and the game is in gameplay.

### Input replication

- Exists in code; the path to the second player has not been verified over a LAN session.
- Body: player id, pad, u16 sequence (its own stream), 18 current button bytes, 4 analog floats, read from player one's device.
- The receiver keeps one pending state, last one wins, and writes it into the clone just before the swap for that avatar's tick, so the previous/current pair shifts once per tick. A press and release that both arrive between two ticks are lost. MTA queues keysyncs instead (`CClientPed::UpdateKeysync`, `CClientPed.cpp:3530`).
- Open: aim direction is not sent (only body rotation, with the pose); whether weapon switching goes through these bytes is unknown.

### Level transitions

- Exists in code; not verified over a LAN session.
- One hook, on the state setter `0x524380` (`state_machine_set_next_state`). Its argument is either a small state code or a pointer to a name, so it is filtered by pointer range (0x00400000 up) and an SEH-guarded compare against the level list.
- `level_manager_tick` `0x415600` is vtable-dispatched and a detour on it never fires. The branch there on `*(LevelManager+3348)` calls the level teardown `0x40CA20`, so it is not a load-complete signal. "Load complete" is therefore reported right after the setter returns.
- The host decides: a client's own level request is suppressed. The host resends the transition each tick until the ACK with the same counter arrives, at most 180 ticks. The avatar's wrapper survives the change; its entity pointer is dropped and rebound after the next spawn.
- Not known: whether save loading, or the script's level switch, goes through the same setter.

## Built-in replication remnants

- `entity_publish_distributed_state` 0x5AFDB0 / `receive` 0x5AFE90: 18 dwords at entity+88..+159 under the key "DistributedState" (string 0x6CBD98, referenced only by this pair). Publish is skipped if byte +221 is set.
- Network manager at entity+216: `vt[10]` commit, `vt[11](name)` write buffer, `vt[12](name)` read buffer. NULL in single player.
- 0x5B06A0 writes transforms to up to four sub-actors (entity+492..504, dirty flag +240). Both publishes run from `entity_reset_and_publish` 0x5B2080 (spawn/reset, not per frame), shared by ten class vtables.
- Install: 0x5B0C70 requires coordinator `*0x745BE8` (12 readers, no writer) with `vt[5]` true, then calls entity `vt[49]`. That is the null stub 0x474E90 on protagonist; on wilbur slot 49 is 0x5AD9F0, a list walker. Coordinator `vt[9]` = network time (time selectors 0x5A6240, 0x5A6380); `vt[15/19/23]` serve input election.
- "IsMultiPlayer", "ActorGetNetMaster", "GenericNetActor", "ActorSetStateDistributed" exist as strings; no code path binding them by address is known.

## Save system

- State array 0x72F824 (`[0]` = 93,468-byte heap buffer), subsystem pointer 0x72F828 (= app+624), game-app ctor 0x56FFA0. Pump/dispatcher 0x575D60: opcode 4 save 0x574C60, 5 load 0x575090, 12 enumerate 0x575B00.
- Dword indices: opcode 170, done 172 (low byte), slot 190, result 196 (0 = ok), slot count 253, popup gates 218 (0 skips), 247 (1 skips), 324 byte 1, in progress 321. Some exist both in the static array and in the heap buffer (170, 190) with different readers.
- Save does not use DistributedState. The on-disk format is unknown.

## Rules for co-op features that are not built

- Disassembler gun yields resources; assembler kiosks spend them on unlocks. Intended: one host-owned pool and unlock set, a kiosk menu per player, client crafts as requests to the host. Pool, unlock bits and credit function are not located.
- Cutscenes are fixed scripted sequences from `.sx`. Intended: host triggers (either player), both play locally, either player's skip ends both. Play, end and skip functions are not located.

## Known unfixed faults

- Registry cloning happens only with `-mtrasi-coop-mirror-registry`; a session without it spawns an avatar that has only ControlMapper.
- The receiver's last sequence starts at 0xFFFF and rejects a delta of 32768 or more, so a first packet with a high sequence (peer joining late) is dropped until the counter wraps.
- No disconnect handling: nothing calls the manager's `unregister` or the registry's `unregister_instance`, so both player-index slots stay taken. A level change drops the manager's entity pointers, not the registry's. Avatar destruction via `vt[0]` has never run.
- A failing automatic spawn is retried every sim tick.
- The mouse focus gate also starves the mod's own mouse features (middle-click teleport, picker) in an unfocused window.
- Device clone bytes +0x44..+0xB3 keep player one's values.
