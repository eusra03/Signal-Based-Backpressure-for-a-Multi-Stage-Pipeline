# Signal-Based Backpressure Pipeline

Walkthrough: https://youtu.be/fIR-HLEMc4o

A multi-stage pipeline written in **C and POSIX** that keeps queueing latency under control using **backpressure implemented with signals**. Built for the *CSE 323 Operating Systems Design* course.

When a stage in a pipeline (for example render → frame generation → display) is slower than the stage before it, items pile up in the buffers between them and every item waits behind the whole queue. This project models that problem and fixes it: when a bounded queue passes a high watermark, a signal tells the source to pause, and a second signal resumes it once the queue drains.

**Result:** p99 latency dropped from about 2,230 ms to 84 ms under steady load (~27x) and from about 560 ms to 84 ms under bursty load, at a measurable cost in throughput under bursts. The project reports that trade-off instead of hiding it.

<img width="1274" height="635" alt="image" src="https://github.com/user-attachments/assets/5e94a51c-c2af-41ff-9832-cf05d1358786" />

The same mechanism is then applied to a **frame-generation** model with a scripted heavy-graphics scene, and a **visual demo** (`demo.html`) shows the lag and stutter as animation instead of charts.

## How it works

```
 Source ──▶ [ q1 ] ──▶ Process ──▶ [ q2 ] ──▶ Sink
   ▲                      │
   │   SIGUSR1 = throttle │   (queue >= high watermark)
   └──────────────────────┘   SIGUSR2 = release  (queue <= low watermark)
              │
     Control thread: sigwaitinfo()
```

- **Bounded ring buffers** protected by a mutex and two condition variables (`not_full`, `not_empty`).
- **Two watermarks** (high 32, low 8) give hysteresis, so the system does not flip on every item.
- **Signals are blocked in every thread** with `pthread_sigmask`. One dedicated control thread receives them with `sigwaitinfo`, so no handler has to restrict itself to async-signal-safe calls. Signals are sent with `sigqueue`, which carries the queue depth as a payload.
- **The source sleeps on a condition variable** while throttled, so a paused source uses no CPU.
- **Adaptive mode:** a POSIX timer (`timer_create`) delivers `SIGALRM` every 100 ms. The control thread measures how long the process stage sat idle and the worst recent latency, then moves the high watermark between 16 and 96 to stay within a 110 ms latency budget.

### Operating system concepts used

| Concept | Where |
|---|---|
| Mutual exclusion | Mutex around each ring buffer |
| Monitors / condition variables | Producers and consumers block instead of busy-waiting |
| Threads | Source, process, sink, control, observer |
| Signals and interrupts | `SIGUSR1`/`SIGUSR2`, `SIGALRM` timer, `SIGTERM` shutdown |
| Process state transitions | Threads move between running and blocked as queues fill and drain |
| Performance analysis | p50/p95/p99 latency, throughput, queue depth |

## Results

Ubuntu 24.04 in VirtualBox, 2,000 items, 2 ms per item in the process stage.

| Load | Mode | Throughput | p50 | p99 | Peak queue |
|---|---|---|---|---|---|
| Steady | No backpressure | 412/s | 1209 ms | 2230 ms | 959 |
| Steady | Backpressure | 420/s | 51 ms | 84 ms | 34 |
| Bursty | No backpressure | 430/s | 329 ms | 560 ms | 239 |
| Bursty | Backpressure | 360/s | 30 ms | 84 ms | 35 |

**Key findings**

1. Backpressure keeps the queue near the high watermark and removes the growth in tail latency.
2. Under bursty load it costs throughput, because the queue runs empty in slow phases and the process stage idles.
3. A higher watermark buys throughput with latency. The trade-off graph shows the whole curve.
4. **The adaptive controller did not beat a well-chosen static setting.** It treats idle time as "the queue is too small," but idleness also happens when the source is simply slow. See the limitations below.

## Build and run

Requires Linux (POSIX signals, `sigwaitinfo`, `timer_create`), `gcc`, `make`, and `python3`. Graphs need `python3-matplotlib`.

```bash
sudo apt update
sudo apt install -y build-essential python3 python3-matplotlib

make            # build ./pipeline, ./framegen and ./test_rb
./test_rb       # ring buffer self-test
make bench      # all modes and workloads, plus a watermark sweep; writes results/
make framebench # frame-generation smoothness test (4 scenarios); writes results/frame/
make gui        # live dashboards on http://localhost:8000
```

> **Note:** `make bench` deletes the whole `results/` folder, including `results/frame/`. Run `make framebench` afterwards to regenerate the frame results.

Run a single configuration by hand:

```bash
./pipeline <nobp|bp|adapt> <steady|bursty> [process_us] [outdir] [high_mark]
./pipeline bp bursty 2000

./framegen <nobp|bp> <smooth|spikes|overload|intensive> [seconds] [outdir] [high_mark]
./framegen bp intensive 15
```

Check for data races (optional):

```bash
gcc -g -fsanitize=thread -pthread -o pipeline_tsan pipeline.c ringbuf.c
./pipeline_tsan bp steady
```

## Live dashboards and visual demo

`make gui` starts a small Python server (standard library only) with three pages:

| URL | What it shows |
|---|---|
| `http://localhost:8000/` | Queue dashboard: two runs side by side with the queue, the source's paused state, and each signal as it is sent |
| `http://localhost:8000/frame` | Frame-generation lab: latency chart, smoothness strip and a motion replay for any scenario |
| `http://localhost:8000/demo` | Visual demo: the same animated scene through both pipelines |

`demo.html` is also a single self-contained file. Open it directly in a browser, no build or server needed.

## Extra experiment: frame-generation smoothness test

The main benchmark measures latency in a generic pipeline. This extra feature puts the same design into a **frame-generation** setting and asks a second question: does backpressure keep latency low *and* keep motion smooth?

```
 Game render ──▶ [ q1 ] ──▶ Frame generation ──▶ [ q2 ] ──▶ Display
   60 fps                    (slow stage)                     120 Hz refresh
```

- Frame generation turns each real frame into two output frames (a generated in-between frame, then the real one), so a real frame appears one refresh late. This models the interpolation delay.
- The display wakes at fixed refresh ticks. If no new frame is ready it repeats the old one, which is a **missed refresh** (visible stutter).
- Backpressure works as before: when frames queue up in front of frame generation, `SIGUSR1` pauses the game's rendering and `SIGUSR2` resumes it.

**Scenarios (GPU situations)**

| Scenario | Frame-generation cost |
|---|---|
| Smooth | 10 ms per frame, always keeps up |
| GPU spikes | 12 of every 120 frames take 30 ms |
| Overloaded | 20 ms per frame, slower than the 16.7 ms game frame interval |
| Intensive GFX sequence | Scripted heavy scene, see below |

**Intensive GFX sequence.** The cost follows a timeline across the run, as if a player moved through a demanding game scene. It depends on scene time, not frame number, so both modes face the same load.

| Phase | Share of run | Cost |
|---|---|---|
| Calm | 0–15% | 8 ms |
| Ramp-up | 15–30% | 8 → 18 ms |
| Heavy combat | 30–60% | 15–21 ms, plus a 45 ms shader-compile hitch every 40 frames |
| Asset streaming burst | 60–70% | 35 ms |
| Recovery | 70–85% | 12 ms |
| Calm | 85–100% | 9 ms |

The heavy phase averages about 18 ms, above the game's frame interval, so queues build up.

**Smoothness metrics:** missed refreshes, hitches (gaps over 25 ms), frame-time jitter, 1% low FPS, displayed FPS, and game FPS (real frames rendered per second).

**Results** (10-second runs in a VM):

| GPU situation | Mode | p99 latency | Missed refreshes | Displayed FPS | Game FPS |
|---|---|---|---|---|---|
| Smooth (10 ms per frame) | No backpressure | 26 ms | 0.2% | 120 | 60 |
| Smooth (10 ms per frame) | Backpressure | 26 ms | 0.2% | 120 | 60 |
| GPU spikes (12 of 120 frames take 30 ms) | No backpressure | 625 ms | 6.4% | 112 | 60 |
| GPU spikes (12 of 120 frames take 30 ms) | Backpressure | 142 ms | 5.5% | 113 | 57 |
| Overloaded (20 ms per frame) | No backpressure | 2075 ms | 17.2% | 99 | 60 |
| Overloaded (20 ms per frame) | Backpressure | 97 ms | 17.3% | 99 | 50 |
| Intensive GFX sequence | No backpressure | 917 ms | 8.3% | 110 | 60 |
| Intensive GFX sequence | Backpressure | 153 ms | 8.8% | 109 | 55 |

The UI:
<img width="1208" height="684" alt="Screenshot 2026-12-20 190454" src="https://github.com/user-attachments/assets/2000fac5-cd51-44d5-b86f-4ee308a64909" /><img width="1269" height="789" alt="Screenshot 2026-12-20 192647" src="https://github.com/user-attachments/assets/f388a74c-e5a7-4d21-9444-70b3cea14ebe" />

<img width="1213" height="680" alt="Screenshot 2026-12-20 190849" src="https://github.com/user-attachments/assets/abe33de9-bf26-4b2f-bd61-285ebd4e1448" />
<img width="1278" height="1031" alt="Screenshot 2026-12-21 005526" src="https://github.com/user-attachments/assets/742c9230-f928-4ad4-ae2d-2f53677cdfd2" />
<img width="1215" height="766" alt="Screenshot 2026-12-21 013425" src="https://github.com/user-attachments/assets/c7336f39-ac00-4760-84a0-99688cc0be49" />

The intensive rows come from a separate run of `make framebench`. Real-time timing varies by machine, so rerun it on your own system and compare modes within the same run.

**What it shows**

1. When the GPU keeps up, backpressure changes nothing.
2. Under GPU spikes, latency without backpressure steps up after each spike and never recovers, because a fixed-rate display cannot drain the backlog. With backpressure it returns to about 70 ms. p99 latency was 4.4x lower.
3. In the intensive sequence, latency without backpressure climbs through the heavy phase and stays near 900 ms for the rest of the run. With backpressure it peaks during the streaming burst and returns to about 75 ms. p99 was about 6x lower.
4. Smoothness was not better: missed refreshes were similar with and without backpressure in every loaded scenario, and 1% low FPS was the same in the intensive run. Both stutter during the spike itself, since the slow stage cannot supply frames. Backpressure prevents the lasting delay, not the spike.
5. The cost moves upstream: the game renders fewer real frames (57 vs 60 under spikes, 55 vs 60 in the intensive run).
6. Hitch counts vary a lot between runs, so rely on missed-refresh percentage instead.

### Visual demo

`demo.html` renders an animated demoscene-style scene (plasma, a tunnel, particles, a sine scroller, glitch rows) on two screens, one per pipeline, driven by the intensive timeline.

- Each screen shows the scene as it was at the moment of the frame being displayed, so any delay is visible as the picture trailing behind real time.
- A timeline bar under each screen has a white marker for the present and a coloured marker for what the screen shows. The gap is input-to-screen latency.
- A red border flash marks a missed refresh. A yellow `GEN` tag marks a generated in-between frame.
- Live readouts show latency, missed refreshes, queue depth, throttle count and a latency sparkline. A summary with p50, p99 and missed-refresh percentage appears when the run ends.
- Run length (10–30 s) and playback speed (1x, 0.5x, 0.25x) are selectable.
<img width="1269" height="789" alt="Screenshot 2026-12-20 192647" src="https://github.com/user-attachments/assets/e2d6ba75-e684-475c-88a0-c4748460118e" />

The demo is a deterministic simulation of the same model as `framegen.c` (60 fps game, 120 Hz display, 6-slot present queue, throttle at 3 queued frames, release at 1) running on virtual time, so results do not depend on machine load. Its figures match the C program closely but not exactly, and `framegen` remains the reference for real-time measurements.

The `/frame` page also replays any run as motion: a hollow ball for the true position and a filled ball for what the screen shows. The gap is latency, and a ball that freezes and jumps is stutter.

**Limits:** stage costs follow a script and are illustrative, not measured from a real game or GPU. Smoothness here means regular frame delivery, not perceived image quality. Extrapolation, which would remove the interpolation delay, is not modeled.

## Repository layout

| File | Purpose |
|---|---|
| `ringbuf.c`, `ringbuf.h` | Bounded ring buffer (mutex + condition variables) |
| `test_ringbuf.c` | Ring buffer correctness test |
| `pipeline.c` | Pipeline stages, signal control thread, adaptive controller, metrics |
| `util.h` | Timing and latency helpers |
| `framegen.c` | Frame-generation model with smoothness metrics and the four GPU scenarios |
| `plot.py`, `plot_frame.py` | Draw graphs from the CSV output (the frame plot shades the intensive phases) |
| `server.py`, `gui.html`, `frame.html` | Live dashboards (queue view and frame-generation view) |
| `demo.html` | Self-contained visual demo of both pipelines under the intensive scene |
| `pipeline_nobp.c`, `pipeline_bp.c` | Earlier step-by-step versions (no backpressure, handler-based signals) |
| `pipeline_part5.c`, `pipeline_part6.c` | Earlier snapshots kept for reference |

## Limitations

- **Backpressure moves waiting, it does not remove it.** Latency is measured from the moment an item is created, so time a throttled source spends paused is not counted. In a real game or video pipeline that delay shows up as lower frame rate or delayed input.
- **Simulation:** stages sleep for a fixed time instead of doing real work, and the frame-generation costs, including the intensive sequence, are chosen to resemble known problems such as shader-compile stutter and asset streaming.
- **Noisy measurements:** results come from a virtual machine with short runs, and a loaded machine can distort the real-time frame-generation runs. Compare modes within the same environment and repeat runs.
- **Adaptive controller:** it cannot tell whether idleness came from a too-small queue or a slow source, and it reacts to latency with a delay, so it can overshoot its budget.

## Future work

- Count idle time only when the source was recently throttled, so the controller grows the queue only when the pause caused the starvation.
- Report source waiting as a second metric.
- Replace sleeping stages with real work, such as image decoding or model inference.
- Use real-time signals (`SIGRTMIN`+), which queue reliably.
- Add repeated runs with confidence intervals.
- Model extrapolation in the frame-generation test to remove the interpolation delay.

## License

MIT. See [LICENSE](LICENSE).
