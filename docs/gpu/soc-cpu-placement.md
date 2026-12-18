# Where the frame threads run: the host's CPU placement

A host CPU that is not homogeneous has clusters, and a thread that wakes for every frame runs
fastest on the fast ones. `gpu-host` has always given its frame threads the render priority
(`nice -8`) and pinned the ones it recognised to the performance cores, but the reading of the
clusters behind that pin was silent: on the CPUs whose layout it misread, the pin never
happened and nothing said so. This note is about the reading, what a phone's sysfs says, and
what a run's log shows. The code is `gpu/host/gpu_perf.hpp`, its test `tests/host/gpuperftest.cpp`.

Each change here is chosen by what the CPU does, not by its vendor: the placement is read from
the CPU's own `cpufreq` policies, so it applies to every heterogeneous CPU the host runs on.

## What the host places, and when

A frame crosses the host in stages, each on a thread that wakes for it:

| Thread, by its comm | Who it is |
| --- | --- |
| `reims-vgpu.wind` | the library's window draw (Linux truncates the comm at 15 bytes) |
| `m2v-submit`, `m2v-complete` | the library's submissions and their completions |
| `gpu-service` | the host's own service thread (the accelerator's interrupt work) |
| `display-link` | the display relay's |
| `rvg-control`, `rvg-refresh`, `rvg-ring0-*`, `rvg-queue`, `rvg-lane`, `rvg-helper`, `rvg-surfaces-*` | the vGPU workers, including numbered queues and lanes |
| `ImageReader-*` | the `AImageReader` display output listener thread |
| `mali-event-hand` | the Arm Mali CSF driver event handler thread (truncated from `mali-event-handler`) |
| `gpu-client-*` | the host threads serving guest requests |

The host matches specific thread names because the background shader compile pool shares
the window thread's prefix, and `mali-event-hand` must be matched by name because
`libGLES_mali.so` spawns it internally during `vkCreateDevice` with no Vulkan API exposing
driver TIDs, alongside background threads like `mali-utility-wo` and `mali-mem-purge` that
must stay unboosted. In capped ADPF hint sessions, `ImageReader-*` and `mali-event-hand` sit
in the vGPU tier below `reims-vgpu.wind` and the four core frame threads (`m2v-submit`,
`m2v-complete`, `gpu-service`, `display-link`) so early TIDs cannot evict them. The host
scans for frame threads during startup and on successful `QueueCreate` calls. The service
and client threads also place themselves directly when they start, even during the cooldown.

Ring and lane workers can retire after idle time and be replaced while the same queue
stays open. The present thread signals a nonblocking eventfd and the listener scans
for replacements. With frames at most 50 ms apart, the host requests a scan every
500 ms. At lower rates it requests one every two seconds when the measured time from
swap to draw exceeds half the frame interval and is less than one second. This also
works with performance hints disabled. Cheap idle updates leave the listener asleep.
If eventfd creation fails, the presenting thread performs the scheduled scans.

Walking `/proc/self/task` can take a few milliseconds. The host leaves at least 500 ms
between scans unless the allowed CPUs change. A throttled or concurrent request stays
pending until the next eligible present, even at idle. Each scan checks worker IDs,
names and affinity masks so it can repair placement after Android resets a cpuset.

The frame hint starts with a live thread list. When the listener is available, later
reports reuse IDs and names from placement scans. The hint accepts a snapshot at most
500 ms old and refreshes membership at most once every two seconds. The first frame
after a pause can report on the existing session while the listener collects a fresh
list. With no eventfd the hint keeps its own periodic scan. If background workers
change but the same 32 threads make the cut, the session stays as it is.

On a Xiaomi 15, the idle Home Screen still produced a picture about every 100 ms. These
updates leave the listener asleep. They also keep the frame hint from seeing a 250 ms
gap. After more than 250 ms of sparse updates that each took at most half their interval
to draw, the first interval of 50 ms or less requests the same headroom as a resume
after a full pause. The log continues to record the measured duration.

## Reading the clusters

`/sys/devices/system/cpu/cpufreq/policyN/` holds one policy per cluster, each with
`cpuinfo_max_freq` (the cluster's top frequency in kHz) and `related_cpus` (every CPU of the
cluster). Two things about that reading decide whether a placement happens at all:

- `related_cpus` names the cluster, not what is online now. A mask holding an offline CPU is
  fine on its own — the kernel intersects it with what may run — but it is the wrong mask to
  log, and nothing of it may run is a refusal (`EINVAL`, e.g. an app whose cpuset the system
  server has narrowed). So the plan intersects the policies' CPUs with the CPUs this process may
  run on at all — `/proc/self/status`'s `Cpus_allowed_list` intersected with
  `/sys/devices/system/cpu/online`, since a cpuset keeps a bit for a CPU that has since gone
  offline — and drops a cluster with none left.
- A P set of every CPU is no placement: two syscalls a thread for a mask that goes stale when a
  CPU goes offline. A symmetric CPU has no P set, and neither has a CPU whose one faster cluster
  is offline.

The thresholds come from the full hardware `cpufreq` policies first, before intersecting the
resulting performance-core set with the CPUs that may run (`allowed`):

| Condition | Reading |
| --- | --- |
| one hardware cluster (or only efficiency CPUs allowed) | no big.LITTLE: a thread runs as fast wherever the kernel puts it |
| the hardware top speed is within a tenth of the hardware slowest | a symmetric CPU (a tenth is the widest spread one cluster's own turbo bins have) |
| a hardware cluster within a twentieth of the hardware slowest | an efficiency cluster, left to the guest's own work |
| the remaining hardware clusters, intersected with `allowed` | the performance cores, and where the frame threads are pinned |
| fewer than four hardware performance cores | no pin: chips built with only two or three performance cores (such as 2P+6E or 3P+5E) stay unpinned |
| fewer than three live performance cores in `allowed` | no pin: on a 4+-P-core SoC, one excluded or offline prime core still leaves three live P cores to pin onto, while narrowing further to two or fewer unpins frame threads to avoid oversubscribing them |

Classifying efficiency clusters and checking the four-core hardware floor against the full
hardware topology prevents both a narrowed Android cpuset (excluding efficiency cores) and a
single excluded or hotplugged-offline prime core on a 4-P-core SoC (such as a `1+3+4` MediaTek
MT6991) from disabling pinning. Because Linux returns `-EBUSY` on `cpuinfo_max_freq` when the
sole CPU of a single-CPU policy (such as a prime core) is hotplugged offline, `GpuPerf` retains
and merges observed `cpufreq` policies across replans so a prime policy seen while online stays
in the known hardware topology; a policy already offline before startup cannot be observed from
sysfs until that CPU comes online. `GpuPerf` also re-evaluates `Cpus_allowed_list` and
`/sys/devices/system/cpu/online` dynamically rather than latching a single startup plan, clearing
cached placement state, unpinning previously pinned frame threads if the live P set drops below
three, and repairing affinity masks whenever the allowed CPU set changes or a thread's affinity
drifts after a background-to-foreground cpuset reset.

## What a Snapdragon 8s Gen 4 says

The Redmi Turbo 4 Pro / POCO F7 (`onyx`, Xiaomi `25053RT47C`) has a Snapdragon 8s Gen 4,
SM8735: one Cortex-X4 at 3.21 GHz, three Cortex-A720 at 3.0, two A720 at 2.8 and two A720 at
2.02. Qualcomm's [product brief](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/Product-Brief-Snapdragon-8s-Gen-4.pdf)
gives the prime and performance bins; the four clusters' own speeds come from the phone's
`cpufreq` policies, which is why the placement is read rather than tabled.

Four policies span 2.035 to 3.21 GHz, so the P set is six of the eight cores: the prime core,
the three 3.0 GHz and the two 2.8 GHz A720s. The two slowest A720s stay for the guest's own
work. `tests/host/gpuperftest.cpp` (`sm8735()`) keeps that layout, and the plan it gives is

```
gpu-host: the CPU placement: the P set is 6 of the 8 CPUs that may run (2035 to 3210 MHz);
the frame threads get nice -8 on cpu 0-5
```

With the 2.02 GHz cluster excluded by Android's cpuset (`0-5` allowed), full-topology
classification still identifies the 2.035 GHz cluster as the efficiency tier and keeps all six
performance cores (`0-5`):

```
gpu-host: the CPU placement: the P set is 6 of the 6 CPUs that may run (2035 to 3210 MHz);
the frame threads get nice -8 on cpu 0-5
```

## What an Exynos 2400e says

Samsung's Exynos 2400e (`s5e9945`, e.g. Galaxy S24 FE / SM-S731N) has ten cores across four
`cpufreq` policies: four Cortex-A520 efficiency cores at 1.959 GHz (`0-3`), three Cortex-A720 at
2.592 GHz (`4-6`), two Cortex-A720 at 2.900 GHz (`7-8`), and one Cortex-X4 prime core at
3.110 GHz (`9`; 3.207 GHz on Exynos 2400).

With all ten cores allowed, the four 1.959 GHz A520s are classified as the efficiency cluster and
the six faster cores (`4-9`) form the P set:

```
gpu-host: the CPU placement: the P set is 6 of the 10 CPUs that may run (1959 to 3110 MHz);
the frame threads get nice -8 on cpu 4-9
```

When Android narrows the foreground cpuset to exclude the four 1.959 GHz cores (`4-9` allowed),
classifying against the full hardware policies keeps all six performance cores (`4-9`) instead of
reclassifying the three 2.592 GHz A720s as efficiency cores (which would drop the mid-tier A720s
and shrink the observed P set to just three cores `7-9`, below the four-core hardware floor). If
Android temporarily cages the process to the background cpuset (`0-3`), pinning pauses and
automatically resumes, repairing every frame thread's affinity mask as soon as the foreground
cpuset is restored.

The test's arrangement names each cluster's CPUs low to high, with the prime core on CPU 0, so
the numbers above are the CPUs of that arrangement. A phone may name them otherwise, and the
line prints the CPUs the policies gave, which is also exactly the mask the pin sets: nothing
about the placement assumes an order.

## What a run shows

The placement is logged whether or not it happens, so a run says which case it is:

- `the CPU placement: the P set is …` — the placement, with the CPUs and the speed range.
- `the CPU placement: none (…)` — no placement, and the reason in the same line: no `cpufreq`
  policy to read at all (a virtual CPU, a container, a kernel without cpufreq), no cluster that
  may run in this app's cpuset, one cluster, a symmetric CPU, a hardware P set under four, or a
  live P set under three.
- `the CPU placement: the affinity for <comm> (<errno>) on tid <n> was refused; the next scan
  tries it again` — the pin was refused (a narrowed cpuset, `EINVAL`), retried at each scan.
- `the CPU placement: the render priority for <comm> (<errno>) on tid <n> was refused; the next
  scan tries it again` — `setpriority` was refused (a process ceiling, `EPERM`), likewise retried.

Each of the two is logged at most three times, counted apart: a process whose ceiling refuses the
priority would otherwise spend the lines the affinity's refusal needs.

Read them with the frames a second the display logs
(`the display: N frames to the app in 1.00 s`), the way
[Frame rate on PowerVR C-Series](powervr.md) does: the same phone, the same temperature, two
runs alternating.

A log with no `the CPU placement:` line at all is a host whose build predates this reading, and
it is the state this change removes: the placement ran, failed silently, and nothing said why.
