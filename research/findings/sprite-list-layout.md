# Sprite-batcher list layout and per-element control

Static RE of the per-frame sprite list at `g_sprite_list_head` (0x7271E8),
walked by `render_sprite_batcher` (sub_4E8D30).

## Globals (renamed in IDB)

| VA          | New name                        | Role                                                |
| ----------- | ------------------------------- | --------------------------------------------------- |
| 0x7271E8    | `g_sprite_list_head`            | Singly-linked `SpriteEntry*` list head              |
| 0x727204    | `g_sprite_pos_stream`           | DWORD: pointer to position vertex stream (12 B/v)   |
| 0x727208    | `g_sprite_uv_stream`            | DWORD: pointer to uv vertex stream (8 B/v)          |
| 0x72720C    | `g_sprite_color_stream`         | DWORD: pointer to color vertex stream (4 B/v ARGB)  |
| 0x727210    | `g_sprite_double_buffer_flip`   | u8: XOR'd 1 each frame after batch — buffer index   |
| 0x727230    | `g_sprite_per_vertex_color_mode`| u8: 1 = per-vertex colors path active in shader     |

The three vertex streams hold up to N quads worth of inline data, written
by the render pass. Quads are issued to D3D as `D3DPT_TRIANGLELIST` with
2 prims per quad (case 5 in `render_draw_primitive_dispatch`).

## SpriteEntry layout

```c
struct SpriteEntry {
    /* +0x00 */ struct SpriteEntry* next;            // singly linked list
    /* +0x04 */ uint32_t            unk_04;          // ?
    /* +0x08 */ uint32_t            flags;           // see Flags table
    /* +0x0C */ uint32_t            unk_0C;          // ?
    /* +0x10 */ uint32_t            state_key;       // texture / state-grouping key
    /* +0x14 */ uint16_t            unk_14;          // ?
    /* +0x16 */ uint16_t            sort_key;        // run grouping key (Z order?)
    /* +0x18 */ uint32_t            unk_18;          // ?
    /* +0x1C */ uint8_t             alpha_mod;       // global alpha modulator
    /* +0x1D */ uint8_t             blend_mode;      // blend state index (state group)
    /* +0x1E */ uint16_t            unk_1E;          // ?
    /* +0x20 */ uint8_t             pad_20[8];       // ?
    /* +0x28 */ float               inline_positions[12];  // 4 verts × XYZ
    /* +0x58 */ float*              ext_positions;   // active when flags & 0x01
    /* +0x5C */ float               inline_uvs[8];   // 4 verts × UV
    /* +0x7C */ float*              ext_uvs;         // active when flags & 0x02
    /* +0x80 */ uint8_t             inline_colors[16];  // 4 verts × RGBA, see flags
    /* sizeof = 0x90 minimum; tail (>= 0x90) not yet RE'd */
};
```

### Flags (entry +0x08)

Decoded from the two passes in render_sprite_batcher:

| Bit  | Mask    | Meaning                                                 |
| ---- | ------- | ------------------------------------------------------- |
| 0    | 0x0001  | positions stored externally; deref `[entry+0x58]`       |
| 1    | 0x0002  | uvs stored externally; deref `[entry+0x7C]`             |
| 2    | 0x0004  | colors stored externally; deref `[entry+0x80]` as ptr   |
| 5    | 0x0020  | per-vertex color (vs replicated single color)           |
| 6    | 0x0040  | "needs sort" — pass 1 sets bit 7 in response, retains   |
| 7    | 0x0080  | "consumed/sorted" — set during pass 1 / batch consume   |
| 8    | 0x0100  | per-vertex alpha modulation (full RGB+A path)           |
| 10   | 0x0400  | per-vertex alpha-only (alpha-channel-only path)         |

Bits 3, 4, 9, 11+ untouched by render_sprite_batcher — likely owned by
pushers / sort logic.

### Pass 1 — sort flags + sort-order check (0x4E8D45..0x4E8D7D)

```
for (e = head; e; e = e->next) {
    if (e->flags & 0x40) {
        e->flags |= 0x80;          // mark consumed
    } else {
        e->flags &= ~0x80;
        u16 k = e->sort_key;
        ++live_count;
        if (k < prev_k) needs_sort = 1;
        prev_k = k;
    }
}
if (live_count && needs_sort) sub_4E8AE0();   // sort (SecuROM thunk)
```

### Pass 2 — emit runs (0x4E8E9F..0x4E92D3)

Runs are grouped on three keys: `sort_key`, `state_key`, `blend_mode`.
For each run:

```
walk forward while (sort_key, state_key, blend_mode) match:
    if !(flags & 0x80) {
        flags |= 0x80;
        positions = (flags & 1) ? *(void**)(e+0x58) : e+0x28;   // 48 B
        uvs       = (flags & 2) ? *(void**)(e+0x7C) : e+0x5C;   // 32 B
        colors    = (flags & 4) ? *(void**)(e+0x80) : e+0x80;   // 16 B
        memcpy(g_sprite_pos_stream + 12*v_idx,   positions, 0x30);
        if (state_key) memcpy(g_sprite_uv_stream + 8*v_idx, uvs, 0x20);
        // colors per-vertex when (flags & 0x20), replicated otherwise
        // alpha modulated through entry+0x1C (alpha_mod):
        //   per-component: out = (alpha_mod * comp) >> 8, clamped to 0xFF
        //   bit 0x100 path = full RGBA modulation (4 verts × 4 channels)
        //   bit 0x400 path = alpha-channel only (4 verts × A only)
        v_idx += 4;
    }
emit run as draw call: render_draw_primitive_dispatch(5, base, count, ...)
```

After each run, the active state is pushed to D3D via the sub_56xxxx
helpers, then `render_draw_primitive_dispatch(5, ...)` emits the
triangle list.

## Submission and identity

- `g_sprite_list_head` has only two static xrefs, both reads in the batcher
  (`0x4E8D3D`, `0x4E8E8F`); pushers prepend through struct-relative addressing
  and entry pointers are not valid across frames.

- Submission choke point: `sub_4E9350` (SubmitSprite, `__cdecl`, 8 args; returns
  `*(entry+0x18)`, not the entry pointer). Sprite ctor `0x490830`.
- Widget objects (Sprite, Text, Button) hold a name `char*` (`m_pcName`, e.g.
  `Btn_*`, `FrontEnd_*`, `IDS_*`) at `+0x130`; some classes at `+0x134` or
  `+0x140`. It comes from `.sc` data and is stable across sessions.
- `state_key` points to a plain struct (no vtable) with a 32-byte asset path at
  `+0x2C`, truncated from the front (e.g. `options\maps\glowbox_corner.tga`).
  It is stable within a session while the texture stays loaded, not across
  sessions.
- `sub_565CF0` (consumes `state_key`) and the list sort `sub_4E8AE0` are
  SecuROM thunks.

## Observed distribution

- `ext_positions` / `ext_uvs` are unused on menu and HUD; flags are almost
  always `0x00A0`; `state_key == 0` is only the screen-fill background.
- List order is render order: background first (`sort_key` 32768), then
  ascending, font glyphs (about 380..1300) on top. HUD text uses 380/399, menu
  text 400+, both from one shared font texture.
- Menu vertices stay inside `[0,1]^2`; HUD and cutscene letterbox bars reach
  outside (x -0.28..1.36). The pause-menu frame also extends to x 1.06, so a
  bounding-box menu/HUD split tears it apart.
- Some HUD glyph pools sit off-screen (x > 1) until an event shows them.

## Per-element control (`sprite_xform.cpp`)

The call at `0x4D23BF` is rewritten to a wrapper (`sprite_probe.cpp`) that runs
`sprite_xform::process_list()` and then the batcher (two-pass
`sprite_split` only when enabled, off by default). It edits
`inline_positions` before the engine reads them; entries with flag bit 0
(external positions) are not edited. The `sprite_matrix` transform-stack
override applies on top, to the whole batch.

- 64 slots. Key pattern: `state_key` (exact) plus optional `uv_bucket` (hash of
  inline UVs), `screen_context` (stack depth nibble + top-screen hash nibble),
  `bbox_quadrant` (3x3 bin of the centroid), `sort_key`, `widget_name_hash`
  (FNV-1a). Unset parts are wildcards; the most specific match wins, then the
  latest edit. A new `state_key` gets a wildcard slot; specialising forks a
  concrete one (screen context stays wildcard; with a widget name, the other
  geometric parts do too).
- Transform: scale about the quad centroid, then offset; z untouched. Hide
  collapses the quad to a point and zeroes `alpha_mod` (`alpha_mod` alone only
  works with flags `0x100` / `0x400`). Highlight is an ImGui overlay rectangle.
- Slots are auto-named from the texture path; auto-group derives the group from
  its parent directory. User-edited slots are not evicted.
- Persistence: `[sprite_xform]` in `mtr-asi-ui.ini`, matched on the next
  session by widget name or path, not by `state_key`.

## Picking and gizmo (`sprite_picking.cpp`, `menu.cpp`)

- Every entry with a `state_key` submits its post-transform quad
  (`ext_positions` if set); topmost = highest list index; repeated clicks cycle
  through layers (atlas text covers its button frame).
- Engine-to-screen: `sx = ((x - 0.5)*Fx + 0.5 + dx*0.5) * W`, with factors from
  `sprite_matrix::current_factors()` (`aspect_patch.cpp`), the one resolver for
  overlay, gizmo and click conversion.
- In gameplay DirectInput is exclusive and no window messages arrive, so
  `input_hook.cpp` takes all mouse events through `WH_MOUSE_LL` while a mod UI
  is visible, swallows them and replays them into ImGui.
- Drag handles translate or scale (Shift uniform, Ctrl snap 0.05); right-click
  resets; group drag applies the delta to the slot's group.

## Related

- [`render-pipeline.md`](render-pipeline.md) — position in the frame, HUD matrices.
