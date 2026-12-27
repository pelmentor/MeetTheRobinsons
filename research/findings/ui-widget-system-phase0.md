# UI widget system
Static analysis plus a runtime probe (`src/mtr-asi/src/widget_probe.cpp`). Widget names are readable at `+0x130` for Btn/Text widgets; Sprite (`IDS_*`) widgets have not been captured.

## Goal

Find the engine path from a `SpriteEntry` (sprite-batcher list node at
`0x7271E8`) back to a stable widget identity, so we can stop using
heap-pointer state_keys + bbox quadrants and start using engine-level
string IDs.

## Confirmed (static analysis, no runtime needed)

### 1. Widget identifiers exist as strings in `.sc` binaries

`Game/data/screens/WilburMainMenu.sc` contains the widget identifiers as
plain ASCII strings (verified by reading the file directly):

```
Sprite WilburMainMenu       <-- screen root
Sprite IDG_WILBUR           <-- group container
Sprite IDS_WILBUR_HAND       wilburBottom.dbl
Sprite IDS_WILBUR_BODY       wilburTop.dbl
Sprite IDG_MENU
Text IDT_MINIGAMES           ...fiesta FrontEnd_MiniGames
Text IDT_CHEATS              ...fiesta FrontEnd_Cheats
Text IDT_BEGIN_GAME          ...fiesta FrontEnd_NewGame
Sprite IDG_HIGHLIGHT
Sprite IDS_BOTTOM_LEFT       GlowBox_Corner.dbl
Sprite IDS_BOTTOM            GlowBox_Line.dbl       <-- bottom gradient
Sprite IDS_TOP               GlowBox_Line.dbl       <-- top gradient
Sprite IDS_HIGHLIGHT_BACKGROUND  whitesprite.dbl    <-- selection gradient
...
```

Each widget definition is `<class-token> <instance-name>` followed by an
asset reference (for sprites) and 18× `ProjectItem` markers (probably a
property bag or class-hierarchy tag).

The `.h` files (`WilburMainMenu.h`) define `#define IDS_TOP (270)` etc.
**These numeric IDs are preprocessor constants for the engine's build-
time C++ source — they are not stored at runtime.** The runtime stores
the strings, not the numbers. (Confirmed by reading the binary.)

### 2. Screen class system (already mapped)

- Each screen has a hardcoded ctor (e.g., `ScreenWilburMainMenu_ctor` @
  `0x45BFF0`). Allocates 548 bytes, calls base ctor `sub_5317E7`, sets
  vtable to `0x6B0D70`.
- `ScreenWilburMainMenu` vtable @ `0x6B0D70`:
  - `[1]` (offset 4) = `sub_45BFE0` returns `"ScreenWilburMainMenu"`
    string at `0x6B2C50` — the screen class identifier.
  - (Note: `screen_register_factory` says `vtable+20 = GetName`; the
    actual GetName for THIS class is at `vtable+4`. The factory might
    use a different vtable layer or the IDA decompile is misreading
    the offset. **Empirical** check: `sub_45BFE0` is the GetName.)
- 56 screens registered at startup via `screen_register_factory`
  (`0x6049A0`) called from `0x45DF40..0x45E1A0`. Each screen has its
  own ctor.

### 3. Sprite widget class

- **Sprite vtable @ `0x6B8E98`.** Identified by:
  - `sub_48FFE0` returns `"Sprite"` string at `0x6B8E7C` — the widget
    type identifier (the `<class-token>` in `Sprite IDS_TOP`).
  - This GetType thunk sits at `vtable[1]` (offset 4) of the Sprite
    vtable.
- **Sprite ctor @ `sub_490830`.** Allocates a 260-byte object (vtable
  thunk `sub_48FD50` returns `260`), calls base class ctor
  `sub_48FB70(this, a2, a3, a4)`, sets vtable, initializes a sub-object
  at `this+90` (= `this+0x168`).
- **`sub_48FB70` is a SecuROM-style stolen-byte IAT thunk** —
  `jmp [g_securom_thunk_table_base + 0x2F0FA]`. Per
  the terminology used here, this is NOT live SecuROM,
  just stolen-byte indirection; the destination is reachable at runtime
  but not from static IDA without table contents.

### 4. Sprite-push function `sub_4E9350` (the engine's `SubmitSprite`)

This is the central function that allocates a `SpriteEntry` and pushes
it to the sprite-batcher list at `0x7271E8`.

Signature (cdecl, 8 args):

```c
int sub_4E9350(
    unsigned int a1,    // state_key (texture pointer)
    int16 a2,           // → SpriteEntry+0x14 (uint16)
    int16 a3,           // → SpriteEntry+0x16 (sort_key)
    unsigned int a4,    // flags (& 0x10 / 0x200 / 0x8 / 0x1 / 0x2 / 0x4 / 0x20)
    void* a5,           // 0x30 bytes positions (4 vec3 — inline_positions)
    void* a6,           // 0x20 bytes uvs (4 vec2 — inline_uvs)
    int a7,             // colors block (16 bytes — inline_colors)
    int a8              // → SpriteEntry+0x20 (8 bytes)
);
```

Verified field offsets match `sprite_xform.cpp::SpriteEntry`:
- `a1` (state_key)  → entry+0x10
- `a2`              → entry+0x14
- `a3` (sort_key)   → entry+0x16
- `a4` (flags)      → entry+0x08
- `a5` (positions)  → entry+0x28 (memcpy 0x30 bytes)
- `a6` (uvs)        → entry+0x5C (memcpy 0x20 bytes)
- `a7` (colors)     → entry+0x80
- `a8` (misc)       → entry+0x20

This is the **SINGLE choke-point** for sprite submission. Hooking this
function captures every sprite drawn by the engine.

### 5. Caller landscape

`xrefs_to(sub_4E9350)` returns 14 call sites in 9+ functions:

| Caller | Function | Notes |
|--------|----------|-------|
| `0x4D253C` | `sub_4D2420` | render_sprite_batcher area |
| `0x5D2A38`, `0x5D2A59` | `sub_5D28A0` | unknown widget class (2 calls) |
| `0x5F2786` | `sub_5F25E0` | unknown widget class |
| `0x6025D4`, `0x6029C5` | unnamed | 2 distinct call sites |
| `0x60D133` | unnamed | |
| `0x60E17D` | `sub_60E110` | |
| `0x65EE2A` | `sub_65ED70` | |
| `0x6728BD` | `sub_6727E0` | |
| `0x6737CE` | `halo_set_world_pos` | already RE'd halo system |
| `0x673A63` | `sub_673940` | |

Each caller is a different widget class's draw method (sprite, text,
halo, etc.). Multiple calls within the same caller mean the widget
draws several sprites per call (e.g., a button draws background + label).

## Runtime probe

Driven by the `widget-probe` scenario in `tools/run-test.ps1`; coverage is partial. The probe MinHooks
`sub_4E9350`, scans the caller's stack frame for pointer-typed dwords, and
for each candidate scans both inline char[] and char* fields (within
0x200 bytes) for ASCII strings. Output: `Game/mtr-asi-widget-probe.log`.

### Confirmed runtime offsets

For 2 of the 14 callers — `ret=0x006025D9` and `ret=0x006029CA` (both no-
function shrapnel inside a big render-text caller, ~`0x6024B0`+) — the
widget `this` pointer is at `[esp+40]` in the caller's frame at the moment
of `call sub_4E9350` (= `ret_slot[10]` in our hook).

On the widget object reached that way, `m_pcName` is a **`char*` field at
offset `+0x130` (= 304 decimal)**. Adjacent fields:
- `+0x104` (260 dec) → `char*` to visible label, e.g. `"ACCEPT (ENTER)"`
- `+0x130` (304 dec) → `char*` to widget identifier, e.g. `"Btn_Legend_Accept"`
- `+0x134` (308 dec) → `char*` to localized label (often = the +260 string)

For the 3rd captured caller (`ret=0x0060D138`) the captured pointers were
to global static-data structs (process command line, GUI scroll-bar string
pool), not widget objects — the caller is likely an event-bus dispatcher,
not a widget render.

### Captured widget identifiers from a single 120-frame run at GameSelectScreen

```
Btn_Legend_Accept            (ENTER button hint)
Btn_Quit_Game                (visible only when "Quit" highlighted)
FrontEnd_GameSelect          (text label)
FrontEnd_Load
FrontEnd_New
FrontEnd_SelectAnOption
```

Visible-label strings simultaneously captured (text content of those
widgets):
```
ACCEPT (ENTER)
Load a Saved Game
MAIN MENU
NEW GAME
Options
QUIT GAME (ESC)
Quit Game
Select an Option
```

### Coverage gap — Sprite (IDS_*) widgets

The probe did **NOT** capture any `IDS_*` / `IDG_*` widget identifiers on
GameSelectScreen, despite `WilburGameSelect.sc` listing 5 of them
(`IDS_HIGHLIGHT_TOP`, `IDS_HIGHLIGHT_BOTTOM_LEFT`, etc) plus 5 `IDG_*`
groups. Reason: the callers that submit Sprite widgets (presumably some
of the 11 not-yet-fired entries in our 14-caller list) keep their `this`
in callee-saved REGISTERS (ESI/EDI/EBX) at the moment of `call
sub_4E9350`, NOT on the stack. Our probe only scans the stack.

This matters: the visibly affected top/bottom/selection
gradients in WilburMainMenu are `IDS_TOP` / `IDS_BOTTOM` /
`IDS_HIGHLIGHT_BACKGROUND` — all Sprite widgets, all in the unreachable
class.

### Register capture

A naked stub captures the registers.

- `hk_SubmitSprite_naked` in `widget_probe.cpp` — inline asm:
  ```asm
  pushad
  push esp
  call widget_probe_dispatch
  add  esp, 4
  popad
  jmp  dword ptr [g_orig_SubmitSprite_trampoline]
  ```
- `widget_probe_dispatch` reads the pushad block: walks caller's stack
  frame above the args (path 1) AND scans 4 callee-
  saved registers (EBX/EBP/ESI/EDI) as additional `this` candidates
  (path 2). Caller-saved EAX/ECX/EDX deliberately skipped — those
  hold transient junk at the moment of `call sub_4E9350`.
- Heap range tightened to `0x00800000..0x10000000` to filter junk
  pointers fast (otherwise per-call VirtualQuery overhead hung the game).

**Result:** 3 of 14 callers firing during the 120-
frame window at GameSelectScreen. The IDS_*/IDG_* widgets in
WilburGameSelect.sc (highlight gradients, group containers) DON'T submit
through any of the captured paths. Two reasonable hypotheses:

1. They submit via callers we haven't observed (the other 11 of 14 don't
   fire during this idle main-menu state — possibly only when user
   navigates / a state changes).
2. They use a different submit path entirely (a render bypass for
   stateless gradient sprites).

Other screens have not been probed. Widgets without a captured name fall back
to state_key.

### Probe code references

- Public API: `mtr::widget_probe::install() / arm(budget) / disarm()`
- Implementation: [src/mtr-asi/src/widget_probe.cpp](../../src/mtr-asi/src/widget_probe.cpp)
- Header: [src/mtr-asi/include/mtr/widget_probe.h](../../src/mtr-asi/include/mtr/widget_probe.h)
- Driver scenario: `tick_widget_probe` in
  [src/mtr-asi/src/test_harness.cpp](../../src/mtr-asi/src/test_harness.cpp)
- How to run: `pwsh tools/run-test.ps1 -Scenario widget-probe -Redeploy`

## Production hook and side-table

The hook runs PRE and POST so the SpriteEntry* return value can be paired
with the widget_name in a side-table. The naked stub:

```asm
hk_SubmitSprite_naked:
    ; PRE: capture widget_name into g_pending_widget_name
    pushad
    push esp
    call widget_probe_dispatch_pre
    add  esp, 4
    popad

    ; Forward to trampoline. CRITICAL: pop the caller_ret to a STATIC
    ; slot (not a register) — the trampoline is __cdecl and clobbers
    ; caller-saved registers freely. A `pop ecx; ...; push ecx` form
    ; crashes with 0xC0000005: the trampoline clobbers ECX and the
    ; push puts garbage as the caller_ret -> bad jump on `ret`.
    pop  dword ptr [g_caller_ret_save]
    call dword ptr [g_orig_SubmitSprite_trampoline]
    push dword ptr [g_caller_ret_save]

    ; POST: pair eax (= SpriteEntry*) with g_pending_widget_name
    push eax              ; save return value
    push eax              ; pass as cdecl arg
    call widget_probe_dispatch_post
    add  esp, 4
    pop  eax              ; restore return value

    ret
```

### Production capture path (always-on, low-overhead)

`prod_capture_pre()`:
1. Range-filter candidates to heap (`0x00800000..0x10000000`) — excludes
   module data + spurious matches.
2. Try callee-saved registers first: EBX, EBP, ESI, EDI. (Caller-saved
   EAX/ECX/EDX deliberately skipped — those hold transient junk at the
   moment of `call sub_4E9350`.)
3. Fallback: scan caller's stack frame at offsets `[+40..+64]` (where
   Btn/Text widgets keep `this`).
4. For each candidate, fast-path read `*(this+0x130)` as char* (the
   confirmed offset). Validate it's a printable ASCII string.
5. Stash in `g_pending_widget_name`.

`prod_capture_post(SpriteEntry*)`:
1. If pending name + valid SpriteEntry, insert into fixed-size side-
   table (1024 entries, open-address linear scan).
2. Side-table cleared at the end of each `wrapper_render_sprite_batcher`
   call (= per render frame).

### Public API (in `mtr/widget_probe.h`)

```cpp
const char*   widget_name_for_entry(void* entry_ptr);
void          clear_frame_table();
unsigned int  frame_table_size();
void          debug_dump_frame_table();
```

### Verified

- `boot-to-main-menu` scenario passes in 5.8s end-to-end with the
  PRE/POST hook (vs 3.7s with a plain jmp-trampoline).
  The ~2s overhead is the per-call dispatch cost; acceptable.
- `widget-probe` scenario passes with 271 verbose findings logged AND
  the side-table populating in parallel (proves both paths run).
- The `verify-main-menu-visible` scenario holds at main menu for
  ~8s with a screenshot every 1s. It shows the engine pushes
  GameSelectScreen onto the screen stack DURING the splash transition
  (before splash visually fades), so widget capture during the
  splash period IS capturing real main-menu widgets.

### Two test-harness problems

1. **DI keyboard injection flaky on cold launch.** The 0x1C-RETURN
   inject every 60 frames sometimes fails to dismiss the title splash —
   user has to manually press a key. It works on other runs.
   Possible cause: title-screen
   input poll timing race on first launch.
2. **`screen_push::current_top_name()` reports `GameSelectScreen`
   before splash visually clears.** The engine pushes the screen onto
   its stack early; the splash is just an overlay during fade. Means
   `boot-to-main-menu` "passes" before any human-visible main-menu
   transition. Fix: require N consecutive stable frames + post-fade
   marker (e.g. cursor visible) before accepting pass. Not blocking;
   the captured widget data is still real.

## Widget identity: design points

- A call site alone does not identify a widget. `sub_5D28A0` calls `sub_4E9350` twice (`0x5D2A38`, `0x5D2A59`), and widgets of one class share one Render path, so `IDS_TOP`, `IDS_BOTTOM` and `IDS_HIGHLIGHT_BACKGROUND` likely share a call site. Instance identity is needed.
- `sprite_xform.cpp` keys on a widget-name hash in addition to the state key, and `ui_aspect_rules.cpp` handles the widget name in its rules.
- The same widget name (e.g. `IDT_BACK`) appears in many screens with different meanings, so a unique key is `(screen_name, widget_name)`; `screen_push::current_top_name()` gives the screen name.
- The `+0x130` name offset is confirmed only for the captured Btn/Text widgets; Sprite, Group and other classes may differ.
- A side-table of about 250 entries per frame is small enough for O(1) lookup in the hot path.

## Reference data

- WilburMainMenu screen vtable @ `0x6B0D70`
- WilburMainMenu screen ctor @ `0x45BFF0` (allocates 548 bytes)
- Sprite widget vtable @ `0x6B8E98`
- Sprite widget ctor @ `0x490830` (260-byte instance)
- Sprite GetType thunk @ `0x48FFE0` returns `"Sprite"` @ `0x6B8E7C`
- Sprite-push function: `sub_4E9350`
- Sprite-list head: `0x7271E8`
- Screen registry: `g_screen_registry` @ `0x744A80`
- All widget IDs for WilburMainMenu screen: `Game/data/screens/WilburMainMenu.h`
