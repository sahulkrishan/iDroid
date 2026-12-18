# Compiling iOS pipelines ahead of first use

## The problem

The first time a screen opens, every Metal pipeline it needs goes through two compiles while
its first draw waits. First metal2vulkan lowers the AIR to SPIR-V (`translations/` and
`renders/` in the store). Then the driver compiles the `VkPipeline` (the `pipelines-<header>`
blob). Later opens are smooth. On drivers with no fast-link path, the second compile is the
whole cost. The Mali-G720 MC8 (MT6899, driver `0xc401000`) is one of these: it has no
`VK_EXT_graphics_pipeline_library`, `VK_EXT_shader_object` or `VK_KHR_pipeline_binary`.
Core Animation's own precompiled pipelines stay off (`CA_DISABLE_PRECOMPILED_PIPELINES=1` in
`scripts/boot-gpu.sh`) because one of them needs the attachment feedback loop this GPU lacks.

The caches fix this until they are wiped. `Gpu.invalidateStaleCache` deletes
`files/gpu/.cache/reims-vgpu-rt` (and `.cache/mesa`) whenever `GpuCacheKey.content` changes. On
one phone, the store had rebuilt 892 render records 4.5 hours after a wipe at an app update.
For all that time, every screen opened for the first time hitched again.

Two changes address this:

1. **A narrower cache key.** `GpuCacheKey.content` hashed every `.so` in the native library
   directory, `libikernel.so`, `libidroidpanel.so`, `libidroidrelay.so` and `libfwprep.so`
   included. So an update that changed only the kernel wiped the shaders. Those four are now
   left out.
2. **Keep the inputs, not the outputs.** gpu-host keeps every pipeline create the guest makes,
   and makes them all again in the background after a wipe, before the screens that use them
   open.

The wipe itself stays. The store retires its own files when metal2vulkan's
`SEMANTICS_VERSION` changes, and the driver keys its cache by the full create info. But the wipe
is the only guard against a patch that changes a lowering and forgets the version bump. With
replay, a wipe costs a background minute instead of hours of hitches.

## What is kept, and where

gpu-host keeps its entries in `files/gpu/precompile/`, which the app names in
`REIMS_VGPU_PRECOMPILE` (`Gpu.launch`). It is outside `.cache`, so the wipe does not touch it.
With the variable unset, nothing is kept or replayed.

```
files/gpu/precompile/
  entries/<sha256>   one pipeline create
  blobs/<key>        a library's bytes, by its content key
  force, stop        requests: replay now, or end a replay
  progress           "<state> <done> <total> <skipped>", state idle|running|done|stopped
  current            the entry being made (crash quarantine)
  quarantine         entries never to make again
```

**Entries are wire messages, not descriptors.** The guest's bundle sends each pipeline create
as a `RENDER_PIPELINE_CREATE` or `COMPUTE_PIPELINE_CREATE` message, naming its libraries by
object id. When a create is prepared, the host takes the message with its `seqno`, `obj_id` and
library ids zeroed, and each library id's offset with the library that id names then: by the
content key the device holds it under, or by its make where it is still being made. The ids are
read there because the guest may release a library as soon as it has the pipeline's reply,
which comes before the driver is done. Once the create has compiled on the pool, each make's key
is read from its slot and the entry is kept (`decode::precompile_form`, beside `pipeline_key`, which zeroes
the same fields for the keyed reflection answers). The entry is named by the SHA-256 of those
bytes, so the same create made twice is kept once. A trailing first-seen time (milliseconds
since the host started) orders the replay and is left out of the name.

A create whose library the device holds under no key is not kept, and neither are mesh creates
or compute creates that link dynamic libraries.

**Libraries are kept as bytes, by content key.** gpu-host never sees a path: every library
arrives as bytes (or as a lookup of bytes it saw earlier in the run), whether the guest read a
`default.metallib` from the firmware or Core Image stitched it at run time. When a library is
made under a key (`make_library`'s verified or whole-bytes key), its bytes go to `blobs/<key>`
once. Runtime libraries are included: they are deterministic for a given filter chain and
come back every boot.

Writes go through one writer thread (temporary file, then rename). A create costs the guest a
lock and a hash, and nothing waits for a disk write.

**Bounds.** The writer thread counts the bytes it writes, and prunes at its start, after each
replay, and whenever a write takes the directory past 128 MiB. A prune removes blobs that no
entry names and that are older than a week. If entries and blobs together still pass 128 MiB, it
goes down to 96 MiB: first the other blobs no entry names, oldest first. Of those made in the
last ten minutes (their create may still be compiling), the youngest are left, up to 16 MiB; the
rest go like any other. Then the least recently used entries go (by mtime, refreshed the first
time a run makes the create again), taking blobs that only they used with them. So unreferenced
blobs can never hold the directory past the cap, and they go before any entry does.

Each removal takes the file and its place in the recording's in-memory index together, under the
index's lock, so a library made again after its blob went sends its bytes again. The first time
a run sees a create, it sends the whole entry: the writer refreshes the file where it is on disk
and writes it again where a prune removed it meanwhile. An entry whose library has no bytes kept
is not written, and is sent again the next time it is seen.

## When replay runs

The replay thread (`reims-vgpu.precompile`) checks for `force` every 2 s. The app writes it when
`invalidateStaleCache` wipes the caches (after an update of a GPU library, or an Android OTA,
since the key holds `Build.FINGERPRINT`), so gpu-host replays at the start that follows. There
is no setting: while the caches are warm, every kept create is compiled already, and a replay
would find nothing to do.

For a measurement, a replay can be asked by hand, and ended with `stop`:

```
adb shell run-as dev.idroid.panel touch files/gpu/precompile/force
adb shell run-as dev.idroid.panel cat files/gpu/precompile/progress
```

## How replay runs, and how it is throttled

The replay makes each entry exactly as the guest's create is made, through the host's own steps.
This is the path the snapshot load already uses (`replay_record`):

1. For each library the entry names that this batch has not made yet: `prepare_library_bytes`
   with the kept bytes and key, `make_library`, then `finish_library`.
2. The kept message with fresh ids put back (`decode::precompile_message`), then
   `prepare_pipeline`, `compile_refusing`, `finish` and `finish_pipeline_if`.

Everything lives in context `0xffffff` (`precompile::CONTEXT`), which no guest process is given.
Every 32 entries, and at the end, the context is dropped (`drop_context`). Its pipelines go; its
libraries go into the device's released-library cache, so a later `LIBRARY_LOOKUP` of the guest's
finds them with no bytes sent. What stays is the store's lowerings and records, and the
driver's `VkPipelineCache`, which is the point.

Throttling:

- **One thread, at nice 10** (`os::lower_this_thread`), so the frame threads and the guest's own
  compile threads go first on every core.
- **Never beside the guest's compiles.** Before each entry the thread waits, in 50 ms steps,
  while the compile pool has anything queued or running (`CompilePool::busy`). A guest create
  waits behind at most the one entry being made.
- **The exit and resets.** Each entry is a making of the exit gate's, so the process's exit
  waits for it. Each store takes the reset gate, as every other store does.

**Crash safety.** Inside the exit gate's admitted entry, before each create, its name is written
to `current`, and removed after. A clean exit waits for both, and an entry the closing gate does
not admit writes nothing, so only a create that ended the process leaves `current` behind. A host
that starts and finds `current` quarantines that entry: it is deleted, its name goes to
`quarantine`, and it is never kept or made again. An entry that is refused, fails, or whose
library bytes are gone is deleted.

**What counts as made.** A create counts as made only if the pipeline was made and its driver
`finish` succeeded, as `GraphicsControl::store_made` judges a guest's create. One whose finish
failed counts as skipped and is kept for a later replay: its draws would make what it left at
encode, so it is no warm pipeline.

## License and clean-room constraints

- **Nothing from the firmware is committed or shipped.** Entries and blobs are made on the
  phone from what the user's own guest sent. They stay in the app's private data directory and
  are never in the APK, the repository or a bug report. Logs name entries by count only.
- **No Apple code.** The recorder and replay are new code in reims-vgpu over its own wire
  protocol, as a patch under `gpu/patches/reims-vgpu/`.
- **Tests use the project's own bytes.** The unit tests build entries from made-up bytes.

## What replay cannot cover

- creates the guest has never made on this phone;
- creates the runtime refuses or fails, or whose driver finish fails (the progress line counts
  them as skipped);
- compute pipelines' `VkPipeline`s on Android. `Android-defer-compute-pipeline-Vulkan-creation-to-fi.patch`
  postpones each compute `VkPipeline` until its first dispatch, so replaying a compute create
  warms its translation in the store but not the driver's cache. A compute entry counted as made
  says only that the translation is warm;
- pipelines the runtime makes later, at encode time, from a state it already made: variants for
  a render pass or own-inputs form decided only at the draw. These are made when first drawn, as
  before.

## How to measure it on a phone

All runs: same phone, battery above 50 %, temperature noted (`app-drag.sh` prints it), guest
in portrait on the Home Screen, `-v` in `files/gpu-host.args` so the pool's compile lines and
`lane_waited` lines are in `gpu-host.log`.

**A fixed first-open script.** A `gpu/perf/first-open.sh` (a follow-up). It waits for the
Home Screen (`boot-wait.sh`), then opens a fixed list one at a time from the Home Screen:
Settings, Photos, Safari, Control Center, Today View, App Library, Notification Center, and the
App Switcher. It waits 4 s in each and returns Home. Around each open it snapshots
`dumpsys SurfaceFlinger --latency <panel layer>` to `open-<name>.txt`, the way `drag.sh` does.

**Four arms, each 3 runs:**

| Arm | Setup |
| --- | --- |
| W: warm | Normal boot with warm caches. The floor. |
| C: cold, no replay | `run-as dev.idroid.panel rm -rf files/gpu/.cache/reims-vgpu-rt`, boot, run the script right after the Home Screen. |
| R: cold, replay done | Same wipe and `touch files/gpu/precompile/force`, boot, wait for `progress` to read `done`, then run the script. |
| R0: cold, replay racing | Same wipe and `force`, run the script while `progress` still reads `running`. |

**Per open, from the latency snapshots:**

```
python3 gpu/perf/gaps.py open-photos.txt --min-ms 50
python3 gpu/perf/present.py open-photos.txt
```

Record the gaps ≥ 50 ms and ≥ 100 ms, the longest gap, and the frames per second over the 4 s.

**Per open, from `gpu-host.log`:** the sum of `lane_waited` milliseconds in the open's
window. This is the time command buffers waited for pending pipelines: the hitch's cause, not
its symptom. Also record the number of render contents made by the pool in the window, and the
"fronts and backs made" count (encode-time variants).

**For the replay itself:** its line in `gpu-host.log` (`precompile: D of T done in S s: M made,
K skipped`), the boot's
time to the Home Screen compared with C (replay must not slow the boot noticeably), and its CPU
time (`/proc/<gpu-host>/task/*/stat` of the compile threads before and after).

**Success criteria:** R's per-open `lane_waited` within 20 % of W's, and its ≥ 100 ms gaps
at most W's plus one per open. R0 no worse than C for any open. Boot to the Home Screen in R0
no more than 10 % slower than in C.

Before any of this, there is a cheaper number to get: how often the wipe happens at all. Run
arm C and its baseline once, then note across the next few updates whether
`.cache-version` keeps its key (no wipe) or not.

## Patches

| Where | Change |
| --- | --- |
| app | `GpuCacheKey` hashes only GPU libraries. |
| `gpu/patches/reims-vgpu` | `Pipeline-creates-are-kept-and-made-again-ahead-of-th.patch`: `graphics/precompile.rs`, the hooks in `start_pipeline` and `make`, the replay in `GraphicsControl::precompile`, `CompilePool::busy`, `decode::precompile_form` / `precompile_message`, `MadeLibrary::key`, `os::lower_this_thread`. |
| app | `REIMS_VGPU_PRECOMPILE` in `Gpu.launch` and `force` after a wipe (`ShaderPrecompile`). |

Possible follow-ups, if measurements call for them: a first-open script (`gpu/perf/first-open.sh`)
for the arms above, more replay threads while the guest is idle, and recording the attachment
formats each state was drawn with, so encode-time variants are made too.
