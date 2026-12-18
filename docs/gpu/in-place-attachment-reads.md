# In-place Attachment Reads (`[[color(n)]]`) on Adreno

This note documents the root cause and fix for the hardware-rendering corruption (coloured
speckle on Today View widget corners and noise/gold dashes on App Library folder pods)
tracked from commit `9de2994` and resolved in `gpu/patches/metal2vulkan`.

## Background

Core Animation's compositor reads the colour attachments it draws into using Metal's
framebuffer fetch (`[[color(n)]]`). On Vulkan devices that lack
`VK_EXT_attachment_feedback_loop_layout` — including the Qualcomm Adreno 840 (proprietary
driver `0x8034a003`, Vulkan `1.4.295`) — `metal2vulkan` lowers `[[color(n)]]` reads to its
**own-inputs `VkRenderPass`** path:

- Each colour attachment below `IN_PLACE_COLORS` is bound as both a colour attachment and
  an input attachment in `VK_IMAGE_LAYOUT_GENERAL`.
- Fragment shaders read the current pixel via `subpassLoad` (`OpImageRead`).
- A subpass self-dependency (`COLOR_ATTACHMENT_OUTPUT` / `COLOR_ATTACHMENT_WRITE` →
  `FRAGMENT_SHADER` / `INPUT_ATTACHMENT_READ`, `BY_REGION`) permits in-pass barriers
  between draws.

Software rendering and `metal2vulkan`'s copy-form fallback (copying the attachment before
reading) both rendered the exact same scene with **0** differing pixels across boots,
whereas the own-inputs path originally produced **~73,662** differing pixels on App
Library.

## The Four Root Causes and Fixes

The ~73,662 differing pixels were not one bug, but four distinct issues stacked on top of
each other:

| # | Root cause | Fix in `gpu/patches/metal2vulkan` | Necessity |
| --- | --- | --- | --- |
| 1 | Metal/Apple GPUs return zero when reading a `DontCare` colour attachment; Vulkan `LOAD_OP_DONT_CARE` returns prior memory on Adreno. | `pass.rs` (`target()`): rewrite `DONT_CARE` colour loads to `VK_ATTACHMENT_LOAD_OP_CLEAR` (clear value `0`). | **Strictly required** (Metal vs. Vulkan semantics). |
| 2 | Metal orders framebuffer fetch in primitive order even for overlapping triangles inside one draw call; Vulkan subpass barriers only order separate draws. | `floor.rs`, `device.rs`, `render_pass.rs`, `render.rs`: enable `VK_EXT_rasterization_order_attachment_access` (colour feature) and set the matching subpass and pipeline colour-blend flags on the own-inputs path. | **Strictly required** (Metal vs. Vulkan semantics). |
| 3 | First in-place read after render pass load/clear lacked an explicit in-pass `BY_REGION` barrier. | `render_encoder.rs` (`in_place_ordered()`): emit the `BY_REGION` `COLOR_ATTACHMENT_WRITE → INPUT_ATTACHMENT_READ` barrier when `self.in_place_owed \|\| !self.drew`. | **Subsumed on two-subpass passes** by the `0 → 1` dependency; still acts as a defensive load-to-first-read barrier on single-subpass own-inputs passes (1 colour attachment, 4× MSAA, or devices without `raster_order`). |
| 4 | Adreno FlexRender driver bug splits clears/writes (SYSMEM) and `subpassLoad` (uninitialized GMEM SRAM) in single-subpass passes (≥ 2 colour attachments on Adreno 840; also 1 colour attachment with `LOAD_OP_LOAD` and low coverage on Adreno 830 / macOS `WindowServer`). | `render_pass.rs`, `render.rs`, `tests/render_pass.rs`: prepend an empty `subpass 0` + `BY_REGION` `0 → 1` dependency + `vkCmdNextSubpass2` into `subpass 1` on `VK_DRIVER_ID_QUALCOMM_PROPRIETARY` for single-sample own-inputs passes with ≥ 1 colour attachment. | **Strictly required** (eliminates the remaining ~12k pixels on Adreno 840 and cursor/window static blocks on Adreno 830). |

### Why Fixes #1 and #2 Are Independently Necessary

- **Fix #1 (`DontCare → CLEAR`)**: Even inside a two-subpass GMEM render pass,
  `VK_ATTACHMENT_LOAD_OP_DONT_CARE` leaves stale tile contents in GMEM. Core Animation's
  compositor attaches scratch colour targets (e.g. `RGBA16Float` / `R32Float`) with
  `DontCare` load and reads them on the very first draw. Reproduced directly by
  `tests/guest/metalfetch.m` in `NOSEED` mode.
- **Fix #2 (`VK_EXT_rasterization_order_attachment_access`)**: A standalone pure-Vulkan
  test confirmed that **even with two subpasses enabled**, disabling
  `VK_EXT_rasterization_order_attachment_access` causes **102,921** wrong pixels when
  overlapping triangles are drawn inside one draw call, dropping to **0** with the
  extension enabled. Reproduced on Metal by `metalfetch` in `READ0` + `TILES` mode;
  disabling it on device returns App Library to ~76,857 differing pixels.

### Nuance on Fix #3 (`|| !self.drew`)

- Before Fix #4 (when every own-inputs pass was single-subpass), removing `!self.drew`
  increased App Library errors from ~12,061 to **~76,952** pixels, because in a single
  subpass on Adreno 840 a `LOAD_OP_LOAD` attachment followed directly by `subpassLoad`
  with `raster_order` and no initial barrier read stale data.
- Once Fix #4 puts single-sample multi-colour own-inputs passes into two subpasses, the
  `subpass 0 → subpass 1` `BY_REGION` dependency already orders attachment loads/clears
  before `subpass 1`'s reads (both pure-Vulkan two-subpass tests with zero in-pass
  barriers and Metal tests with in-pass barriers disabled pass with 0 errors).
- Fix #3 is still kept because **single-subpass** own-inputs passes remain for
  4× MSAA passes (and for non-Qualcomm devices or devices without
  `VK_EXT_rasterization_order_attachment_access`), where `LOAD_OP_CLEAR`
  (`COLOR_ATTACHMENT_WRITE`) directly precedes draw 0's `INPUT_ATTACHMENT_READ` in the
  same subpass. The current `in_place_first_pending` state preserves this load-to-first-read
  barrier once per rendering instance, including after an ordinary draw or a restart.

### Reads after pipelines without the rasterization-order flag

The subpass keeps its rasterization-order flag, but a pipeline takes the matching
colour-blend flag only when its fragment function reads an input attachment. A pipeline
that reads none needs no primitive ordering of its own; flagging it can serialize a fine
mesh unnecessarily. The flag gating is already in the pinned `metal2vulkan` source.

In a mixed pass, a later flagged pipeline must still read the writes of earlier pipelines
without the flag. `RenderCommandEncoder::in_place_unflagged` records an own-inputs draw
whose pipeline reads no input attachment since the last ordering barrier. The next
in-place read pays a `BY_REGION` `COLOR_ATTACHMENT_WRITE → INPUT_ATTACHMENT_READ` barrier
even with `raster_order`. The barrier clears that state; a rendering restart resets it
and restores `in_place_first_pending` so its load-to-first-read barrier is preserved.
Consecutive reads whose preceding draws all have the flag need no additional barrier.
A pass that reads no attachment, such as Mercury's wallpaper mesh, gains no barrier.

This is the remaining ordering fix from [PR #1613](https://github.com/tiann/iDroid/pull/1613),
by Marne Kismann. That PR reports stale reads on an Adreno 830 with two colours at 48 × 48
pixels after blending draws without the flag, while the same workload at 300 × 300 passed.
Its regression test, `every_device_reads_in_place_what_the_blended_draws_before_wrote`,
runs 40 rounds of three blending draws followed by one reading draw across 20 passes.
Every `R32Float` texel must be 160; on native-blend own-inputs devices the port also checks
one in-pass barrier per round. Passing on a feedback-loop device does not exercise this
ordering path.

## Deep Dive: Adreno 840 FlexRender Driver Bug (Cause #4)

### Isolation on Device

With Fixes #1–#3 applied, ~6k–12k differing pixels remained on App Library (converging to
short horizontal gold dashes on the bottom row of folders). Tracing the exact frames
isolated the corruption **100% to a single offscreen pass**:

- Resolution: `1170 × 2296`, 1× sample
- Colour attachments: `c0` (`RGBA16Float`, Private/Heap, `load=Clear, store=Store`) and
  `c1` (`RGBA16Float`, Memoryless, `load=DontCare→Clear, store=DontCare→Store`)
- Workload: 16 indexed draws (alternating 24 and 30 vertices per draw, **432 vertices**
  total, ~60% pixel coverage); draws 0–1 write `c0` only, draws 2–15 read and write `c0`
  in place.

Routing only this `1170 × 2296` pass's `c0` through the copy form — while keeping every
other pass on the own-inputs path, including the 79-draw main compositing pass — dropped
App Library to **0 differing pixels**. When `c0` held corrupted `NaN` / garbage offsets,
the subsequent compositing pass clamped its backdrop lookup UV to `(0, 0)`, producing the
gold dashes.

### Standalone Pure-Vulkan Reproducer

A standalone C program linked directly against Android's `/system/lib64/libvulkan.so`
(zero `metal2vulkan`, `reims-vgpu`, or `iDroid` code) reproduced the bug deterministically
on the Adreno 840 (driver `0x8034a003`, Vulkan `1.4.295`) using `512 × 512` and
`1170 × 2296` `R16G16B16A16_SFLOAT` attachments, `loadOp = CLEAR(5.0)`, and the minimal
fragment shader `out0 = subpassLoad(in0)`:

| Standalone Vulkan test (`libvulkan.so`) | Wrong pixels (inside draw) | Wrong pixels (outside draw) | Observed readback |
| --- | ---: | ---: | --- |
| 1 colour attachment, `2 draws × 132 verts` | **0** | 0 | Exact `5.0` |
| 2 colour attachments, `2 draws × 126 verts` (**252 verts**) | **0** | 0 | Exact `5.0` |
| 2 colour attachments, `2 draws × 132 verts` (**264 verts**) | **61,489 / 61,504** | **0** | Uninitialized SRAM (`NaN` `0x7e00`, repeating cell bias) |
| Same with `d0` writing `5.0` to `[-0.5, 0.5]` before read | **61,492 / 61,504** | 0 | Same uninitialized SRAM pattern |
| Expanding `d0` quad from `[-0.5, 0.5]` to `[-0.75, 0.75]` | **0** | 0 | Exact `5.0` |
| `VK_EXT_rasterization_order_attachment_access` on / off / no barrier | **61,488–61,492** | 0 | Same uninitialized SRAM pattern |
| **`VK_KHR_dynamic_rendering_local_read`** (`RENDERING_LOCAL_READ_KHR` or `GENERAL`) | **61,491–61,494** | 0 | Same uninitialized SRAM pattern |
| Extra WAR/WAW/external barriers, `LINEAR`, `STORE_OP_DONT_CARE`, `STORAGE`/`SAMPLED`/`MUTABLE` toggled, `c1` omitted from `pInputAttachments` | **60,010–61,494** | 0 | Same uninitialized SRAM pattern |
| `c1` given `VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT` | **0** | 0 | Exact `5.0` |
| **Two-subpass** (empty `subpass 0` → `vkCmdNextSubpass2` → `subpass 1` own-inputs) | **0** | 0 | Exact `5.0` |
| 4× MSAA single-subpass | **0** | 0 | Exact `5.0` |

### Mechanism and Why Earlier Observations Looked Confusing

In a single-subpass render pass (whether legacy `VkRenderPass2` or
`VK_KHR_dynamic_rendering_local_read`) with no `TRANSIENT_ATTACHMENT` image, Adreno 840's
**FlexRender** heuristic chooses between GMEM binning and direct-to-SYSMEM rendering based
on attachment count (≥ 2), draw count (≥ 2), **total vertex count (> 256: 252 passes,
258/264 fails)**, and pixel coverage (`[-0.5, 0.5]` fails, `[-0.75, 0.75]` passes).

When FlexRender falls into the broken path:
- Clears and colour writes go to **SYSMEM** (uncovered pixels read back exact `5.0`,
  `bad_out = 0`).
- `subpassLoad(in0)` reads **uninitialized on-chip GMEM SRAM** (fixed SRAM cell bias bit
  patterns varying by 1–2 bits per run, ~39% zeros, frequent `0x7e00` NaNs).

This single mechanism explains every anomaly seen during bisection:
- **Splitting the pass at draw 6 gave 0 errors**: the two halves had 162 and 246 vertices —
  both ≤ 256, staying below the FlexRender vertex threshold.
- **Splitting at draws 12–22 jumped errors to 188,453**: the first half still had
  `324 > 256` vertices with even lower pixel coverage, pushing more folder pods into the
  bug.
- **Original `metalfetch` did not reproduce it**: `metalfetch` drew full-screen triangles
  (100% pixel coverage), which stays above the FlexRender coverage threshold and always
  selects GMEM.

### Important Warning for Future Maintenance: What Does Not Work

Do **not** migrate the own-inputs path to `VK_KHR_dynamic_rendering_local_read` expecting
it to avoid this bug. Both an in-tree prototype and the standalone reproducer proved that
`VK_KHR_dynamic_rendering_local_read` triggers the **exact same 99.98% SRAM corruption**
on Adreno 840 because dynamic rendering is also single-scope without a transient
attachment. Extra barriers (WAR, WAW, `SUBPASS_EXTERNAL`), `LINEAR` tiling,
`STORE_OP_DONT_CARE`, and stripping `STORAGE`/`SAMPLED`/`MUTABLE_FORMAT` flags also do not
avoid it.

## Two-Subpass Design and Compatibility Invariant

In `crates/metal2vulkan-runtime/src/render_pass.rs` and `render.rs`:

- **`Shape::two_subpasses()`** returns `true` (gated on `VK_DRIVER_ID_QUALCOMM_PROPRIETARY`
  via `Core::adreno_two_subpasses`) when all of the following hold:
  - own-inputs form (`self.inputs.is_some()`),
  - at least 1 active colour attachment (`self.colors.iter().flatten().count() >= 1`),
  - no colour or depth/stencil resolve attachments (`self.resolves.is_empty()` and
    `self.depth_stencil_resolve.is_none()`),
  - every attachment is single-sample (`samples == VK_SAMPLE_COUNT_1_BIT`).
- **Structure when `two_subpasses()` is true**:
  - `subpass 0` (empty): `GRAPHICS`, references the pass's `color_attachments` (and
    `depth_stencil_attachment` if present), no `input_attachments`, no draws. Attachment
    loads/clears complete here.
  - Dependency `0 → 1`: `BY_REGION`, `COLOR_ATTACHMENT_OUTPUT` (+ depth/stencil stages if
    present) writes → `FRAGMENT_SHADER | COLOR_ATTACHMENT_OUTPUT` (+ depth/stencil stages)
    `INPUT_ATTACHMENT_READ | COLOR_ATTACHMENT_READ | COLOR_ATTACHMENT_WRITE`.
  - `subpass 1`: the original own-inputs drawing subpass (with `input_attachments`,
    `RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT` when supported, and `1 → 1`
    self-dependency).
- **Recording & pipeline creation**:
  - `Begun::begin()` executes `vkCmdNextSubpass2` immediately after
    `vkCmdBeginRenderPass2` when `object.subpass > 0` (including resumed passes).
  - `RenderCompiled` creates graphics pipelines with `.subpass(pass.subpass())` instead of
    hardcoding `0`.

### Vulkan 1.4 §8.3 Render Pass Compatibility

`metal2vulkan` creates pipelines against a cached compatibility render pass
(`RenderPasses::compat`) before execution passes are known, and `RenderPasses::compat` has
no resolve attachments. Under Vulkan 1.4 section 8.3, single-subpass passes have a special
exemption for resolve-attachment mismatches, whereas **multi-subpass passes require
identical attachment references across every subpass**.

Restricting `two_subpasses()` to single-sample (`TYPE_1`) passes guarantees neither the
compatibility pass nor any execution pass carries resolve attachments, so attachment
references match across both subpasses by construction. 4× MSAA passes remain single-subpass
and already stay on GMEM on Adreno 840 (verified 0 errors in standalone testing).

## Performance Impact and Future Optimization

### Expected Runtime Cost

- **Two-subpass (`Shape::two_subpasses()`)**: Minimal. Applies only on Qualcomm proprietary
  drivers (`VK_DRIVER_ID_QUALCOMM_PROPRIETARY`) to single-sample own-inputs passes with ≥ 1
  colour attachment. `subpass 0` has zero draws and connects to `subpass 1` via `BY_REGION`,
  keeping execution inside on-chip GMEM with no GMEM ↔ SYSMEM flush/reload and only one extra
  `vkCmdNextSubpass2` command. Passes that previously fell into direct-to-SYSMEM mode now take
  GMEM binning, which is the only correct on-chip path for `subpassLoad` on Adreno and far
  cheaper than falling back to copy-form texture copies. On Adreno 830 (`driverVer 0x80320040`,
  Vulkan `1.3.284`), extending `two_subpasses()` from `>= 2` to `>= 1` eliminated uninitialized
  SRAM static blocks on macOS `WindowServer`'s single-colour `LOAD_OP_LOAD` dirty-rect passes
  (software cursor trails, Lock Screen clock, TextEdit rounded corners and toolbar) at ~1.1–1.5 ms
  GPU time per frame.
- **`DontCare → CLEAR`**: On tiled GPUs, `LOAD_OP_CLEAR` is an on-chip tile clear with no
  external memory read; on direct-mode paths UBWC fast-clear keeps the cost low.
- **`VK_EXT_rasterization_order_attachment_access`**: Only active on own-inputs subpasses
  and pipelines whose fragment functions read an input attachment, ordering overlapping
  fragments as required for Metal semantics. Pipelines that read none omit the flag.
- **In-pass barriers**: `in_place_first_pending` preserves the load-to-first-read barrier
  per rendering instance. With raster order, `in_place_unflagged` also requires one before
  the first read after draws without the flag; reading-only stretches add none.

### Optional Future Bandwidth Optimization: `TRANSIENT_ATTACHMENT`

Standalone testing showed that marking a `MTLStorageModeMemoryless` colour attachment with
`VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT` (backed by `LAZILY_ALLOCATED` memory and
`STORE_OP_DONT_CARE`) also keeps Adreno on GMEM and avoids writing Core Animation's
memoryless scratch buffers out to SYSMEM every frame. However, it does **not** protect
passes whose multiple colour attachments are all `Private` (non-memoryless), so
two-subpass remains the primary correctness fix and `TRANSIENT_ATTACHMENT` can be pursued
independently as a bandwidth optimization.

## Verification

Verified on Adreno 840 (clean production APK, no `files/gpu-host.args` or diagnostic
switches):

- **Unit tests & lint** (`work/src/metal2vulkan`):
  - `cargo clippy -p metal2vulkan-runtime --lib -- -D warnings`: 0 warnings.
  - `cargo test -p metal2vulkan-runtime --lib tests::render_pass`: 8/8 passed (including
    `single_sample_multi_colour_own_inputs_takes_two_subpasses`).
- **Guest Metal tests** (`tests/guest/metalfetch.m`):
  - `NOSEED` (`256 256 80 4 4 0 1 1 0 0 1 0 1`): 0 / 65,536 wrong pixels across 4 rounds.
  - `READ0` + `TILES` (`256 256 80 4 3 0 1 1 0 0 1 0 1 0 1 4`): 0 / 65,536 wrong pixels
    across 3 rounds.
  - 30-draw full-screen pass (`1168 2528 80 1 2 0 1 1 0 0 1 0 1 0 1 0 30`): 0 / 2,952,704
    wrong pixels across 2 rounds.
- **Full iOS UI**:
  - App Library compared pixel-by-pixel against copy-form reference: **0 pixels differ**.
  - Today View widget corners: visually clean.
