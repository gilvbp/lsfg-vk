# NVLink Transport Guide

With two NVIDIA cards joined by an NVLink bridge, lsfg-vk can generate frames on
the second card without sending them through system memory. This is a feature of
this fork and is unrelated to the official lsfg-vk releases.

It also solves a compatibility problem: on the system used for development, the
dma-buf transport fails with `no common memory type between imported dma-buf and
image requirements`, because one GeForce card refuses to import memory exported by
the other.

## Requirements

- Two NVIDIA GPUs with an active bridge (`nvidia-smi nvlink --status`).
- `libcuda.so.1` and `libnvidia-ml.so.1`, both part of the driver. The CUDA toolkit
  is only needed for building, for `cuda.h` and `nvml.h`.
- An original `Lossless.dll` from Lossless Scaling.

## Configuration

```toml
version = 2

[global]
dll = "/path/to/Lossless Scaling/Lossless.dll"
allow_fp16 = true

[[profile]]
name = "nvlink"
active_in = "Game.exe"
multiplier = 2
flow_scale = 0.5
gpu = "0000:83:00.0"   # the card that generates frames
transport = "nvlink"
```

- `gpu` accepts the hexadecimal address printed by `nvidia-smi` and `lspci -D`.
  Two identical cards share their name, so the address is the only way to tell them
  apart. The short form is **decimal**: `0000:83:00.0` equals `131:0.0`.
- `transport` accepts `auto` (default: NVLink if available, otherwise dma-buf),
  `nvlink` (fail if NVLink cannot be used) and `dmabuf`.

The game has to render on the other card, normally the one driving the monitor.

## Trying a build without installing it

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ \
    -DLSFGVK_LAYER_LIBRARY_PATH="$PWD/build/lsfg-vk-layer/liblsfg-vk-layer.so"
cmake --build build
```

Steam launch options, all in one line:

```
LSFGVK_CONFIG=/path/to/nvlink.toml VK_IMPLICIT_LAYER_PATH=/path/to/lsfg-vk/build/lsfg-vk-layer PRESSURE_VESSEL_FILESYSTEMS_RO=/path/to/lsfg-vk %command%
```

`VK_IMPLICIT_LAYER_PATH` replaces the default search path. An installed lsfg-vk is
therefore not loaded a second time, but other implicit layers, such as MangoHud
and the Steam overlay, are not loaded either. `PRESSURE_VESSEL_FILESYSTEMS_RO`
is only needed when the build is outside of your home directory. The configuration
file must be readable inside of the container as well.

## Checking that it works

The layer prints the route when it starts and the counters when a swapchain ends:

```
lsfg-vk: using the nvlink transport (0000:41:00.0 <-> 0000:83:00.0, confirmed by the NVLink counters)
lsfg-vk: nvlink: 297 frames, sent 1.02 of 1.02 GiB and returned 2.04 of 2.04 GiB over NVLink: confirmed
```

The counters are global per GPU, so traffic of other processes is included.

`lsfg-vk-cli nvlink` runs the real frame generation on one card and then across the
bridge, compares every generated frame byte by byte, and measures both:

```bash
build/lsfg-vk-cli/lsfg-vk-cli nvlink -d "/path/to/Lossless.dll" -a \
    -r 0000:41:00.0 -g 0000:83:00.0 -w 3840 -h 2160 -m 3 -f 0.5
```

## Showing the figures inside the game

`LSFGVK_HUD=1` draws a small panel onto every presented image, real and generated. It
works with one GPU as well, needs neither MangoHud nor a log, and is drawn on the card of
the game after the frame was captured, so it never reaches frame generation.

| Option | Effect |
| --- | --- |
| `LSFGVK_HUD=1` | Real, generated and total FPS, 1% low, P99 and generation time |
| `LSFGVK_HUD=full` | Adds the parts of a present call and the load of the GPUs |
| `LSFGVK_HUD=0` or unset | No panel, and nothing is created for it |
| `LSFGVK_HUD_POSITION=top-right` | `top-left` (default), `top-right`, `bottom-left` or `bottom-right` |
| `LSFGVK_HUD_SCALE=1.5` | Size of the text, 0.5 to 3. It grows with the resolution already, and shrinks if the panel does not fit |

Add `LSFGVK_CUDA_TIMING=1` to `full` to see the copies as well. MangoHud uses the top left
corner too, so move one of them. Add the variables in front of the ones you have, and keep
a single `%command%` at the end:

```
LSFGVK_HUD=full LSFGVK_CUDA_TIMING=1 LSFGVK_HUD_POSITION=top-right LSFGVK_PROFILE=... ... %command%
```

The figures are the ones [described below](#how-the-figures-are-defined), updated every two
seconds. `Collecting...` stays until the first window is over and `N/A` means that there is
nothing to show. A few of them need an explanation:

- **1% low** covers the last ten seconds, since two seconds rarely have the 100 frames it
  needs. It therefore differs from the log, everything else is from the same window.
- **Total FPS** counts images handed to the driver. It does not prove that the display
  showed each of them.
- **`NVLink?`** means that the counters could not confirm the route.
- **Return, sum** adds up all generated frames of a real frame, **each frame** is a single one.
- **GPU** load, power and clock come from the NVIDIA driver and include other processes.

Only SDR swapchains with 8 bits per channel get a panel. With any other format the log says
so once and the game runs without it.

## Seeing where the time goes

Set `LSFGVK_STATS=1` to print a line every two seconds while a game presents, and a
summary when the swapchain ends. It works with one GPU as well. Times are averages per
real frame:

```
lsfg-vk: stats: 30.6 real + 30.6 generated = 61.1 fps | frame 32.84 ms (p95 33.62, p99 43.58, worst 43.58) | 1% low n/a (99 intervals) | game 16.36 ms | layer 16.48 ms: previous 0.08, acquire 16.02, present 0.07, other 0.31 | generation 9.59 ms (worst 12.10) | copies: send 0.67 + 0.10, return 0.64 + 0.45 ms
```

| Value | Meaning | If it is high |
| --- | --- | --- |
| `frame` | Between the starts of two real frames | See the parts below |
| `game` | Between two present calls | The game or its GPU is the limit |
| `previous` | Waiting for the previous frame to finish | Generation or the game's GPU does not keep up |
| `acquire` | Waiting for a swapchain image | Normal when V-Sync limits the frame rate |
| `present` | Handing images to the driver | The driver or the compositor holds the frame back |
| `generation` | From the captured to the last generated frame, copies included | Low clocks or a busy GPU |
| `copies` | Across the bridge + into the image, both directions | Low clocks or a busy GPU |

`generation` is observed on the CPU, runs next to the game and is not part of `layer`. It
is `n/a` with the dma-buf transport. None of this is the latency from input to screen.

### Options

| Variable | Effect |
| --- | --- |
| `LSFGVK_STATS=1` | Turns the log on. Nothing below works without it, except for copy times in the HUD |
| `LSFGVK_CUDA_TIMING=1` | Measures every copy with CUDA events, NVLink transport only |
| `LSFGVK_STATS_CSV=/path/file.csv` | Appends rows to a file. The directory has to exist and be writable inside of the container |
| `LSFGVK_STATS_WARMUP=60` | Leaves the first seconds of every swapchain out of the summary |
| `LSFGVK_STATS_DURATION=60` | Ends the summary after that many seconds, rounded up to the next window |

A game that does not destroy its swapchain when it quits never gets a summary at the
end. With `LSFGVK_STATS_DURATION` it is written while the game is still running.

### How the figures are defined

- **FPS** are the frames that were actually presented, divided by the observed time.
- **P95 and P99** are the intervals at rank `ceil(p * n)`. Intervals start and end at the
  present call of a real frame.
- **1% low** is `1000 / average of the ceil(n / 100) longest intervals`. It is not the
  inverse of the P99 and needs at least 100 intervals.
- **Summaries** use every interval of the whole period, never an average of windows. They
  are exact for the first 4,194,304 intervals of a swapchain, about 8 hours at 144 FPS.
- **Interruptions** are intervals of 500 ms or more. They are counted separately and
  still part of everything else. Every swapchain starts without a previous frame, so
  the time in between two of them belongs to neither.
- **Copy times** start behind the wait for whatever the copy needs and are taken by the
  GPU that runs it. Clocks of different GPUs are never compared. An event cannot tell
  which route a copy took, only the counters can.

The presenting thread only takes timestamps. If a queue is full, samples are dropped
and counted instead of waiting.

### CSV

One `window` row every two seconds, `warmup` and `after` rows outside of the measured
time, and one `summary` row per swapchain. Units are part of the column names, unknown
values are empty. `sent_bytes` and `returned_bytes` are the pixels handed to CUDA, while
the `nvlink_..._all_processes` columns come from counters that include other programs.
Several processes may share a file. A file with other columns is left alone, and a
write that fails ends the file, not the game.

### Comparing one GPU with two

Use the same build, scene and settings, and a frame rate below every limit: with V-Sync,
real frames stop at the refresh rate divided by the multiplier, and both modes look the
same. One GPU only needs another profile, with `gpu` set to the card of the game:

```toml
[[profile]]
name = "single"
multiplier = 2
flow_scale = 0.5
gpu = "0000:41:00.0"
```

Run both profiles three times in alternating order, and be in the scene when the warmup
ends:

```
LSFGVK_PROFILE=single LSFGVK_STATS=1 LSFGVK_CUDA_TIMING=1 LSFGVK_STATS_CSV=/home/you/lsfg.csv LSFGVK_STATS_WARMUP=120 LSFGVK_STATS_DURATION=60 ... %command%
```

Then print the medians and the gain:

```bash
scripts/compare-stats.py ~/lsfg.csv
```

## How it works

Both cards own a complete set of images and a timeline semaphore, exported as
`OPAQUE_FD` to CUDA on the same card only. No memory is imported across Vulkan
devices. The timelines count identically on both sides:

1. The game captures a frame and signals `n`.
2. CUDA copies it to the other card and signals `n` there.
3. The unmodified backend, in same-device mode, signals `n + 1 + i` per frame.
4. CUDA copies each frame back as soon as it is ready and signals the same value.

**Frames land in native CUDA memory first.** A peer copy between two allocations
exported by Vulkan succeeds, but silently uses PCIe at about 8 GB/s. NVLink is only
used when one end is native CUDA memory, at about 52 GB/s. The additional local
copy costs about 0.1 ms in 4K.

**The layer reserves its own queue.** A queue stands still while it waits for a
generated frame. On the queue of the game that would hold back the game as well, and
both cards would take turns instead of working at the same time. Games that already
use every graphics queue share theirs.

**The second card is kept awake.** Generation takes a few milliseconds per frame,
which the driver sees as an idle card: it lowers the clocks, and generation takes
several times longer. While frames arrive, and for half a second afterwards, the layer
clears 64 MiB of memory every 0.1 ms. No clock or power setting is changed. In 4K with
multiplier 2 and about 30 frames per second, on the second card:

| | Mean | P99 | Power |
| --- | ---: | ---: | ---: |
| Without | 6.3 to 7.3 ms | 12.7 to 13.3 ms | 65 to 145 W |
| With | 3.3 ms | 3.6 ms | 215 to 265 W |

Set `LSFGVK_NO_KEEP_AWAKE=1` to save that power instead.

## Measurements

Two RTX 3090, driver 621.73.07, `flow_scale` 0.5, half precision, no game running.
Mean time from the captured frame to the last generated frame, rendering on
`41:00.0` and generating on `83:00.0`:

| Case | One GPU | Two GPUs | Added |
| --- | ---: | ---: | ---: |
| 1080p, multiplier 2 | 0.86 ms | 1.36 ms | 0.50 ms |
| 1440p, multiplier 2 | 0.96 ms | 1.75 ms | 0.79 ms |
| 1440p, multiplier 3 | 1.53 ms | 2.63 ms | 1.10 ms |
| 4K, multiplier 2 | 1.34 ms | 2.91 ms | 1.57 ms |
| 4K, multiplier 3 | 2.27 ms | 4.05 ms | 1.77 ms |
| 4K, multiplier 3, HDR | 2.40 ms | 6.29 ms | 3.90 ms |

The opposite direction differs by less than 0.15 ms. Each value comes from a run of
two seconds with one frame in flight, without a pause between frames.

A second card never lowers this latency. It helps when the game saturates its own
card and frame generation competes with it for GPU time.

A higher `flow_scale` gives the second card more work to take over. 4K, multiplier 2,
measured the same way in a later session:

| `flow_scale` | One GPU | Two GPUs |
| --- | ---: | ---: |
| 0.5 | 1.37 ms | 3.02 ms |
| 1.0 | 2.86 ms | 5.06 ms |

### Cyberpunk 2077

The 64-second built-in benchmark ran at 4K with DLSS and V-Sync on a 138 Hz display.
Each row compares the same build and game settings on one GPU and two GPUs over NVLink.
The first three rows use ray tracing (RT) and DLSS preset K with identical game settings.
Only the frame generation settings change across those three rows.

**Measured real FPS** (one run per mode, no warmup)

| Game settings | LSFG | Flow scale | One GPU | Two GPUs | Real FPS gain |
| --- | ---: | ---: | ---: | ---: | ---: |
| RT, K | 3× | 1.0 | 34.2 | 37.4 | +9.2% |
| RT, K | 2× | 1.0 | 37.9 | 40.3 | +6.4% |
| RT, K | 3× | 0.75 | 37.3 | 38.6 | +3.7% |
| RT, other DLSS settings | 3× | 1.0 | 30.0 | 34.2 | +14% |
| RT off | 2× | 0.5 | 59.2 | 60.0 | +1.4% |

**Estimated generated and total FPS**

These estimates assume every real frame produces the full number of generated frames.
For a multiplier of M, generated FPS ≈ real FPS × (M − 1) and total FPS ≈ real FPS × M.
The inputs are the rounded averages above.

| Game settings | LSFG | Flow scale | One GPU generated | One GPU total | Two GPUs generated | Two GPUs total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| RT, K | 3× | 1.0 | 68.4 | 102.6 | 74.8 | 112.2 |
| RT, K | 2× | 1.0 | 37.9 | 75.8 | 40.3 | 80.6 |
| RT, K | 3× | 0.75 | 74.6 | 111.9 | 77.2 | 115.8 |
| RT, other DLSS settings | 3× | 1.0 | 60.0 | 90.0 | 68.4 | 102.6 |
| RT off | 2× | 0.5 | 59.2 | 118.4 | 60.0 | 120.0 |

The published results do not include measured generated or total FPS. To verify output rates,
check `real_fps`, `generated_fps` and `total_fps` in the same [CSV](#csv) `summary` row.
Check `duration_s` and `lost_frame_samples` before comparing runs. Total FPS counts
frames handed to the driver. The display may show fewer.

**Ray tracing, DLSS preset K, 3×, `flow_scale` 1.0**

| | One GPU | Two GPUs | Difference |
| --- | ---: | ---: | ---: |
| 1% low, real FPS | 16.5 | 19.1 | +16% |
| P99 of the intervals | 46.6 ms | 41.4 ms | -11% |
| Generation, typical | 9.1 ms | 8.8 ms | -0.4 ms |

Two GPUs were ahead in all eight sections of eight seconds, by 5% to 13%.

**Ray tracing, other DLSS settings, 3×, `flow_scale` 1.0**

| | One GPU | Two GPUs | Difference |
| --- | ---: | ---: | ---: |
| Real FPS, average | 30.0 | 34.2 | +14% |
| 1% low, real FPS | 15.6 | 15.6 | none |
| P99 of the intervals | 50.7 ms | 45.4 ms | -11% |
| Generation, typical | 9.7 ms | 8.7 ms | -1.0 ms |

Two GPUs were ahead in all eight sections of eight seconds, by 9% to 17%. Without frame
generation, the same settings ran at 39.1 and 38.9 real FPS in two runs, with a 1% low of
about 24. Generation therefore made a frame 7.7 ms longer on one GPU and 3.6 ms longer on two.

Details of multiplier 3 and `flow_scale` 0.75:

| | One GPU | Two GPUs | Difference |
| --- | ---: | ---: | ---: |
| Real FPS, average | 37.3 | 38.6 | +3.7% |
| 1% low, real FPS | 18.3 | 19.1 | +4% |
| P99 of the intervals | 40.6 ms | 40.4 ms | -0.4% |
| Generation, typical | 5.7 ms | 7.0 ms | +1.2 ms |

Two GPUs were ahead in all eight sections, by 0.5% to 8%.

Details of multiplier 2 and `flow_scale` 1.0:

| | One GPU | Two GPUs | Difference |
| --- | ---: | ---: | ---: |
| Real FPS, average | 37.9 | 40.3 | +6.4% |
| 1% low, real FPS | 18.9 | 19.5 | +3% |
| P99 of the intervals | 40.9 ms | 39.9 ms | -2.4% |
| Generation, typical | 5.3 ms | 6.5 ms | +1.2 ms |

Two GPUs were ahead in all eight sections of eight seconds, by 2.5% to 10%. A frame became
1.6 ms shorter on average, less than the 5.3 ms that generation takes on one GPU.

Without ray tracing, multiplier 2 and `flow_scale` 0.5:

| | One GPU | Two GPUs | Difference |
| --- | ---: | ---: | ---: |
| Real FPS, average | 59.2 | 60.0 | +1.4% |
| 1% low, real FPS | 24.2 | 26.9 | +11% |
| P99 of the intervals | 32.1 ms | 28.5 ms | -11% |
| Generation, typical | 2.6 ms | 4.4 ms | +1.8 ms |

Here two GPUs were between 7% ahead and 3% behind in sections of four seconds. Light
scenes came close to the limit of 69 real FPS in both modes.

**Every figure is one run of each mode without a warmup.** Small differences may be
ordinary variation, and the 1% low varies most: two GPUs improved it by 0% to 16%.

A synthetic game with 40 ms of GPU work per frame showed no gain at all: 23.5 real FPS in
both modes, median of three runs of 12 seconds. There, generation is only about 1 ms of
every frame. The official lsfg-vk has not been compared yet.

## Limits

- Tested with vkcube on Wayland, directly and inside of the Steam sniper container.
  Cyberpunk 2077 ran through Proton in 4K SDR for a few minutes at a time.
  **Not yet tested** with other games, in-game HDR, 32-bit applications, gamescope or
  long sessions.
- Presentation stays on the card that renders.
- Both cards hold a CUDA context for the lifetime of the process.
