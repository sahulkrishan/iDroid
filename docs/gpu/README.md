# GPU Documentation

Engineering notes, root-cause investigations, and driver workaround references for iDroid's
hardware rendering stack (`reims-vgpu`, `metal2vulkan`, `gpu-host`, and Android Vulkan
drivers). For build instructions, architecture overview, and test commands, see
[gpu/README.md](../../gpu/README.md).

## Documents

- [Compiling iOS pipelines ahead of first use](pipeline-precompile.md) — how gpu-host keeps
  each pipeline create across GPU cache wipes and compiles them again in the background after
  a wipe, the narrower cache key, and how to measure
  first-open hitches with and without it.
- [Where the frame threads run: the host's CPU placement](soc-cpu-placement.md) — how `gpu-host`
  reads a heterogeneous CPU's clusters from its `cpufreq` policies, which threads it places and
  how often it looks, what a Snapdragon 8s Gen 4 (SM8735) gives, and the log lines that say
  which case a run is in.
- [Safari tiles and cached IOSurface rows](surface-cache-alignment.md) — why a tile can
  disappear on restore or after a repaint, and how to check both cases.
- [In-place attachment reads (`[[color(n)]]`) on Adreno](in-place-attachment-reads.md) —
  root-cause analysis of the App Library / Today View speckle on Adreno 840 (four stacked
  causes, including the Qualcomm FlexRender single-subpass bug), the four-part fix in
  `gpu/patches/metal2vulkan`, ruled-out alternatives (such as
  `VK_KHR_dynamic_rendering_local_read`), compatibility invariants, and performance notes.
- [The Adreno 740 through Mesa's Turnip](adreno-740-turnip.md) — why Qualcomm's driver for the
  Snapdragon 8 Gen 2 is below metal2vulkan's floor, how `gpu-host --driver` loads Turnip through
  libadrenotools, the optional calibrated timestamps, and the `TP_UBWC_FLAG_HINT` mismatch behind
  diamond-shaped black dots.
- [ARM Mali through Mesa's PanVK](mali-panvk.md) — the bundled PanVK driver built from
  JimVulkan/mali-panvk, Auto offering it on Mali's kbase and falling back to it when the system
  driver does not take (or the user chooses it), hidden device extensions, and the PanVK present
  wait ceiling.
- [Splitting a 64-bit integer on Adreno 840](adreno-integer-words.md) — how a Vulkan
  bitcast loses half of each word in a buffer copy and how to check the generated code.
- [Stretched Photos thumbnails on the Adreno 750](adreno-narrow-unsigned-to-float.md) — the
  Qualcomm compiler fold of `float(narrow load) >= c` behind the Photos grid's lost aspect fill
  (#915), its probe, and why metal2vulkan converts a narrow unsigned integer as signed.
- [Frame rate on PowerVR C-Series (Pixel 11 Pro, Tensor G6)](powervr.md) — measuring without
  root, `gpu-host`'s performance hint session (83–93 frames a second on a Home Screen drag
  without it, 100–109 with it), the fewer bytes synced and copied in per frame (announced
  host writes), and the D-Series on the Pixel 10 Pro (101–109 on the same drags).
