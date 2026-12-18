# ARM Mali Bifrost/Valhall support via Mesa PanVK (`mali_kbase`)

Unrooted Vulkan hardware acceleration for ARM Mali Bifrost and Valhall GPUs
(such as **MediaTek Helio G99 / G100 / Mali-G57 MC2**) whose vendor Vulkan driver
is below `metal2vulkan-runtime`'s Vulkan 1.3 floor (e.g. Vulkan 1.1.177), or where
the user chooses PanVK over a working vendor driver.

## How it works

1. **Selectable Mesa PanVK (`libvulkan_panfrost.so`) via `libadrenotools`:**
   A package that carries the driver offers **PanVK** in Settings → Display and graphics →
   GPU Driver. **Auto** detects Mali's kbase (`/dev/mali0` or `/dev/mali`) and, on a first
   boot or after the package or system changes, tries the device's own driver first: a usable
   system driver keeps drawing, and PanVK is selected only as its fallback (or when the user
   chooses PanVK explicitly). As with other drivers, the driver and reduced mode that last
   took the device are remembered for the same package and system. The driver runs with
   `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` and, at the small floor, `M2V_SMALL_FLOOR=1`
   (512-thread compute workgroups and optional `shaderOutputLayer`;
   `shaderOutputViewportIndex` is already optional in `metal2vulkan`'s floor). Tested with
   `JimVulkan/mali-panvk` `mali-panvk-27.0.0-devel-r10` (Mesa 27 over stock `/dev/mali0`
   `mali_kbase`); the package builds `mali-panvk-27.0.0-devel-r11` (Mesa 27.0.0-devel-f434375),
   pinned in `gpu/sources.lock`.
2. **Driver identity check and extension filtering (`gpu/host/vulkan_shim.c`):**
   When `IDROID_VULKAN_DRIVER_NAME=libvulkan_panfrost.so`, `vulkan_shim.c` verifies
   `VkPhysicalDeviceDriverProperties::driverID == VK_DRIVER_ID_MESA_PANVK` in `vkCreateDevice`
   so a silent `libadrenotools` fallback to the vendor driver cannot enter the phone's
   small-floor PanVK path. It also hides device extensions a driver advertises but cannot
   honor. The attachment feedback loop extensions
   (`VK_EXT_attachment_feedback_loop_layout` and
   `VK_EXT_attachment_feedback_loop_dynamic_state`) are hidden by default for PanVK
   (`IDROID_VULKAN_HIDE_FEEDBACK_LOOP=0` keeps them; `=1` hides them for any driver), plus any
   comma-separated names in `IDROID_VULKAN_HIDE_EXTENSIONS`. Enabled defaults take the first
   table entries so a long custom list cannot drop them; custom names fill the rest. Setting
   either override explicitly makes `gpu-host` load the shim for a system-driver attempt too,
   without `--driver` or `--adapt`.
   PanVK 27.0.0-devel-r10 on Mali-G715 advertises both feedback-loop extensions, while
   metal2vulkan's feedback-loop render path is not part of the validated PanVK path; hiding
   them selects the render-pass/subpass fallback documented under "In-place attachment reads"
   in `gpu/README.md`. This is a conservative workaround rather than a conformance claim:
   re-test future PanVK releases with `IDROID_VULKAN_HIDE_FEEDBACK_LOOP=0`.
3. **Zero-copy MediaTek `AHardwareBuffer` display (`gpu/host/display_out.hpp`):**
   When running on PanVK, `DisplayOut` allocates linear uncompressed `AImageReader` buffers
   (`GPU_FRAMEBUFFER | GPU_SAMPLED_IMAGE | CPU_READ_OFTEN`, without `COMPOSER_OVERLAY`) and
   waits on PanVK's acquire fence (`poll` with `EINTR` retry; timed-out frames are returned
   via `AImage_deleteAsync` without publishing) before handing the buffer to the app,
   avoiding black frames on MediaTek SurfaceFlinger while keeping hardware AFBC enabled on
   internal offscreen render targets.
4. **Runtime tuning (`app/src/dev/idroid/panel/Gpu.java`):**
   - Keeps refresh rate at 60 Hz only when running under `M2V_SMALL_FLOOR=1` (e.g. 2-core
     Mali-G57); GPUs that pass the standard floor keep native high refresh rates (e.g. 120 Hz).
   - Enables Mesa's size-bounded disk shader cache (`MESA_SHADER_CACHE_DIR`, 512 MiB) and
     async submit thread (`MESA_VK_ENABLE_SUBMIT_THREAD=1`).
5. **Present wait ceiling (`gpu/host/gpu-host.cpp`):**
   PanVK submits in bursts, so a frame's picture can arrive after the default 50 ms wait. The
   host uses a 250 ms ceiling when `IDROID_VULKAN_DRIVER_NAME=libvulkan_panfrost.so`; other
   drivers keep 50 ms. The value gives a burst headroom while bounding stale-present latency
   (and is keyed on the driver rather than the GPU model); `--present-wait-ms MS` (or
   `IDROID_PRESENT_WAIT_MS`) overrides either. The test run on MT6985 reached 120 fps with
   zero dropped frames.
6. **Host-memory imports on a Mali that does not snoop (`gpu/patches/metal2vulkan`):**
   PanVK on a Mali whose kbase runs `COHERENCY_NONE` (MediaTek's Mali-G610) offers a host
   pointer only cached, non-coherent memory types. `metal2vulkan-runtime` takes those imports
   as it takes ARM's proprietary driver's: mapped in place and flushed and invalidated by the
   shared memory's coherence tracking. Without it every import of guest memory is refused and
   copied instead.

## Building

`JimVulkan/mali-panvk` is pinned as `panvk` in `gpu/sources.lock` and built like Turnip by
`scripts/build-gpu.sh driver`: the shared driver prerequisites and sources are in
[gpu/README.md](../../gpu/README.md), and `libidroid_vulkan.so` and Turnip are built alongside
PanVK. PanVK's host tools (`mesa_clc`, `vtn_bindgen2`, `panfrost_compile`) run with the host's
LLVM, then `libvulkan_panfrost.so` is built for Android arm64 into `build/gpu/driver`,
beside `libvulkan_freedreno.so`, `libidroid_vulkan.so` and libadrenotools' hooks. `build-apk.sh`
packs them all, and the APK workflow fails if `libvulkan_panfrost.so` is missing.

PanVK needs Linux (WSL works), Android NDK r29 or newer, Meson 1.4+, Ninja, Python 3.10+ with
mako, packaging and pyyaml, pkg-config, glslangValidator 12.2+, SPIRV-Tools 2024.1 or newer,
and clang, LLVM, libclc and the SPIR-V LLVM translator of one major version (LLVM 21 was
tested upstream; the APK workflow installs LLVM 20 and SPIRV-Tools 2025.1 from Ubuntu 24.04's
`noble-updates`). Its first configure fetches libdrm, zlib and expat through Meson's wraps, so
it needs network access.

```sh
scripts/gpu-sources.sh libadrenotools mesa panvk
scripts/build-gpu.sh driver
```

`PANVK=FILE` with `PANVK_NOTICES=FILE` still packages a `libvulkan_panfrost.so` built elsewhere
and its notices instead; `build-gpu.sh` refuses to package the driver without the notices.
`PANVK=none` builds Turnip and the shim only (removing a stale `libvulkan_panfrost.so`), for
hosts without PanVK's Linux toolchain; the official APK workflow leaves `PANVK` unset and
fails if `libvulkan_panfrost.so` is missing. The notices from `android/NOTICE.txt`, plus the
copyright notices and license terms collected from the compiled sources into
`build/gpu/driver/LICENSES.txt`, are appended by `build-apk.sh` to the app's `assets/NOTICES.txt`.
