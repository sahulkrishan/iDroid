# The Adreno 740 through Mesa's Turnip

The Snapdragon 8 Gen 2's GPU, the Adreno 740, draws for iOS with Mesa's Turnip in place of
Qualcomm's driver: the package carries Turnip, and `gpu-host --driver` loads it where the
device's own driver is below metal2vulkan's floor (`app/src/.../Gpu.java`).

## Qualcomm's driver is below the floor

On the test phone (Xiaomi 13 Ultra, `2304FPN6DC`; HyperOS, Android 16; Linux 5.15; Qualcomm's
driver V@0676, Vulkan 1.3.128) the runtime refuses the device:

```
metal2vulkan-runtime refused it (Adreno (TM) 740: the device is below the runtime's floor: it lacks
VK_EXT_calibrated_timestamps; VkPhysicalDeviceFeatures.shaderInt64;
VkPhysicalDeviceFeatures.shaderTessellationAndGeometryPointSize;
VkPhysicalDeviceVulkan12Features.shaderOutputLayer; VkPhysicalDeviceVulkan12Features.shaderOutputViewportIndex;
the calibrateable time domain VK_TIME_DOMAIN_DEVICE_EXT; ... VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT)
```

`shaderInt64` is the one that cannot be worked around in the runtime: a buffer's address is its
device address, which the translator's shaders compute with in 64 bits. Turnip has it (its
compiler lowers 64-bit integers to pairs of 32-bit ones), and the other four as well, but for one:
the calibrated timestamps, which Turnip's KGSL backend reads with
`IOCTL_KGSL_READ_CALIBRATED_TIMESTAMPS`, which a Linux 5.15 vendor kernel does not have. The
runtime takes a device without them (`gpu/patches/metal2vulkan`, `floor::CALIBRATION_EXTENSIONS`): its
command buffers run untimed, as one that finds no timestamp pair does.

## How Turnip is loaded

Android's Vulkan loader stays the one that presents: the swapchain over the app's window
(`VK_KHR_android_surface`) is the loader's, over the driver's `VK_ANDROID_native_buffer`, so the
driver has to be loaded as the loader's HAL module, not opened in its place. libadrenotools does
that in an app's own process, without root: it loads a copy of the system's loader in a linker
namespace of its own, whose load of the vendor's `vulkan.*.so` it turns to the driver given.

`gpu-host --driver DIR` loads `libidroid_vulkan.so` (`gpu/host/vulkan_shim.c`) before the library
opens Vulkan. Its soname is `libvulkan.so.1`, the first name metal2vulkan's runtime opens the loader
by, so that is the loader the runtime finds; its `vkGetInstanceProcAddr` opens the system's loader
through libadrenotools with `DIR/libvulkan_freedreno.so` and hands every call to it. The library's
compile helpers, processes of their own that open a device too, have it preloaded (`LD_PRELOAD`).
No change in reims-vgpu or in the runtime's loading.

The app tries the driver the last host that took a device had first (`files/gpu-driver`, stamped
with the package's install and the system's build: after an update of either, the device's own
first again), then the other, once the first host has ended and freed the socket: on a device
whose own driver is above the floor nothing changes.

## Built without Mesa's Android extension filter

Mesa built for Android only advertises the KHR extensions that the Android release it targets
(`platform-sdk-version`, 33 here) knows about. This is the `android-strict` option. It is on by
default so that a system driver passes Android's conformance tests. Our Turnip is not a system
driver: only `gpu-host` loads it. So `scripts/build-gpu.sh` builds it with
`-Dandroid-strict=false`, and it advertises everything it implements.

With the filter on, the screen froze shortly after the Home Screen appeared:

1. The filter hid `VK_KHR_maintenance8` (allowed from Android API 37), the feature that lets a
   shader sample a texture at an offset computed at run time.
2. Without it, metal2vulkan turns each such sample into a switch over all 256 possible offsets.
3. `cameracaptured` compiles kernels with those samples inside loops while the system starts.
   Mesa's compiler does not finish them: `nir_opt_peephole_select` was still running after five
   minutes, and the host's memory had grown to about 800 MB.
4. The host has four compile threads. Each one gets stuck in one of these kernels, so no other
   process gets a pipeline or a library compiled, and nothing is drawn any more. Four cores stay
   busy until Android ends the app.

One process's compiles no longer take all four threads (`gpu/patches/reims-vgpu`, "No process's
compiles take the pool's last thread"): the others get their pipelines on the one that is left.
The stuck compiles still keep up to three cores busy, so the filter stays off.

To check for it, start the host with `REIMS_VGPU_LOG=warn,reims_vgpu::graphics::compile=debug`
and look in `gpu-host.log` for compiles that begin and never end.

Measured on a Galaxy S23 Ultra (Android 16): in each of three boots with the filter, 4 of about
4,340 compiles never ended, the same four kernels every time. In two boots without it every
compile ended (9,802 and 12,161 of them), the longest in 0.45 s.

## TP_UBWC_FLAG_HINT: diamond-shaped black dots

With Turnip as Mesa builds it, scrolling showed diamond-shaped black dots all over the screen,
worse with another app's window (a floating video) over iDroid's, where SurfaceFlinger composites
on the GPU with the system's driver. Three runs on the test phone, each a new boot:

| Run | Change | Dots | Frames a second while scrolling |
| --- | --- | --- | --- |
| E1 | `DisplayOut::kImages` 5 to 8 (#102) | as before | |
| E2 | `TU_DEBUG=noubwc` (no UBWC compression) | none | up to 87 |
| E3 | `FD_DEV_FEATURES=enable_tp_ubwc_flag_hint=1`, UBWC on | none | 71 to 101 |

`TPL1_DBG_ECO_CNTL1.TP_UBWC_FLAG_HINT` has to be the same in every driver on the device, or what one
writes compressed the other reads wrong (`freedreno_dev_info.h`). Mesa leaves it off for the A740,
as the first system drivers had it; the system driver of recent firmware sets it (Samsung's One UI
builds of Turnip turn it on for the same reason). Which one a firmware has cannot be read from the
app, so the app has Turnip leave its buffers uncompressed (`TU_DEBUG=noubwc`, run E2): no dots on
any firmware, at some cost in bandwidth.

On a Galaxy S23 (`SM-S911B`, Android 17 / One UI 9), turning UBWC back on with
`FD_DEV_FEATURES=enable_tp_ubwc_flag_hint=1` caused UI components to flicker during screen
transitions (App Library, Safari tab overview), while the default `TU_DEBUG=noubwc` rendered
cleanly.

When the package carries Turnip, Settings → Display and graphics → Turnip GPU Mode offers the default **Safe (No UBWC)**,
**UBWC On + Flag Hint** (run E3), **UBWC On** (Turnip's own hint default), and **Sysmem Fallback**
(`TU_DEBUG=sysmem,noubwc`). The choice takes effect the next time the host starts with Turnip;
it does not change driver selection. Return to Safe if a compressed mode shows artifacts.

For debugging, `files/gpu-host.args` still comes after the app's options and can override them.
For example, to turn compression back on with the hint:

```
-v
--env
TU_DEBUG=
--env
FD_DEV_FEATURES=enable_tp_ubwc_flag_hint=1
```

## Tested

On the test phone above, with the package's Turnip (Mesa `fe24cba`, `scripts/build-gpu.sh driver`):
the probe takes the device, iOS boots to the Home Screen with backboardd and SpringBoard on the GPU,
no frame dropped, no taken-back image, no `refused`, `abort` or lost device in `gpu-host.log`; up to
87 frames a second while scrolling at the phone's 120 Hz uncompressed (E2), 70 to 101 with the hint
(E3).
