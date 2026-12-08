# QNX RTBench

A determinism benchmark for **QNX 8.0**: a small C probe that measures how
predictably the system behaves, and a stdlib-only Python CLI that
cross-compiles the probe, boots it in QEMU, collects the measurements over
the serial console, and writes a PASS/FAIL report (Markdown + self-contained
HTML with SVG histograms).

Built for the **QNX Global Hackathon 2026** (category: Developer Tooling &
Host Tools). Deadline: Dec 15, 2026, 2:00 PM ET.

## What it measures

| ID | Scenario | What it shows |
|----|----------|---------------|
| M1 | Periodic timer jitter | `timer_create` + `sigwait` wakeups at a fixed period; lateness distribution, deadline misses, overruns |
| M2 | Message-passing round-trip | `ChannelCreate` / `MsgSend` / `MsgReceive` / `MsgReply` ping-pong between two threads |
| M3 | Priority inversion | A high-priority thread waits on a mutex held by a low-priority thread while a mid-priority hog spins — with a plain mutex vs a `PTHREAD_PRIO_INHERIT` mutex |
| M4 | Determinism under load | M1 repeated while a low-priority (and separately a high-priority) busy-spin load thread runs |
| M5 | Interrupt latency | Implemented but **cannot collect data in the QEMU guest image** — the RTC interrupt is never delivered to a userspace thread (see below) |

All measurements are real: the probe runs on QNX inside QEMU and prints
`QRTBENCH-JSON {...}` lines on the serial console; the CLI parses them and
never invents numbers. If a measurement fails, the run reports the failure.

## Quick start

Prerequisites: QNX SDP 8.0 installed (with a valid license), QEMU, Python
3.9+. The QNX license is activated under `/root/.qnx/license/`, so all
`qcc` / `mkqnximage` invocations must run with `HOME=/root` — the CLI does
this for you (see `run_tool` in `qrtbench`).

```sh
cd qnx-hackathon
./qrtbench doctor    # check the toolchain (qcc, mkqnximage, qemu, license)
./qrtbench build     # cross-compile the probe, build the QEMU image
./qrtbench run       # boot QEMU, collect results, write a report
./qrtbench report results/run-<stamp>.json   # re-render a report from a run
```

`./qrtbench run` accepts `--quick` (fewer iterations/trials),
`--scenarios timer,msg,priority,load`, `--period-us`, `--iters`,
`--m4-iters`, `--trials`, and `--nice`. See `./qrtbench --help`.
Configuration lives in `qrtbench.json` (guest RAM/CPUs, timeouts,
thresholds). Exit codes: `0` PASS, `1` FAIL (verdict), `2` run failure.

If `/dev/kvm` exists the CLI enables KVM automatically; otherwise it runs
under QEMU TCG software emulation (see the caveat below).

## Canonical results (2026-11-20, QNX 8.0.0, QEMU TCG, 1 vCPU, 512 MB)

Full default run, 10 ms period, 10,000 timer/msg iterations, 20 priority
trials — **verdict PASS**
(`results/run-20261119-234040.json`,
`reports/report-20261119-234040.md` / `.html`):

| scenario | n | mean | p50 | p95 | p99 | max |
|---|---:|---:|---:|---:|---:|---:|
| timer | 10000 | 832.7 µs | 793.3 | 982.1 | 1,778.3 | 13,055.2 |
| msg | 10000 | 21.6 µs | 20.6 | 21.7 | 32.0 | 1,127.4 |
| priority_plain | 20 | 600,371.5 µs | 600,334.3 | 600,484.5 | 600,484.5 | 600,793.6 |
| priority_pi | 20 | 100,196.1 µs | 100,184.5 | 100,219.7 | 100,219.7 | 100,360.0 |
| load_low | 4000 | 247.1 µs | 201.6 | 336.2 | 1,084.7 | 13,034.8 |
| load_high | 4000 | 990.0 µs | 1,138.0 | 1,347.1 | 2,309.6 | 12,646.1 |

Headline results:

- **M3 priority inversion is a clean 6× demonstration.** Without priority
  inheritance the high-priority thread waits **600.4 ms** (the 100 ms hold
  plus the 500 ms mid-priority hog); with `PTHREAD_PRIO_INHERIT` it waits
  **100.2 ms** (the hold only). Ratio 0.167. The interleaving is visible in
  the per-trial timeline the probe emits (hog spins 1.4→501.5 ms while low
  waits, then low spins 501.7→601.7 ms; with PI the hog only starts after
  low unlocks).
- **M2 message passing is tight:** 21.6 µs mean round-trip, p99 32 µs.
- **M4:** low-priority load did not degrade the timer (p99 1,085 µs vs the
  1,778 µs idle baseline — see the TCG note below); high-priority load
  raised the timer p99 to 2,310 µs (1.30× baseline), as expected.

## The 1 ms period finding (why the default is 10 ms)

A 1 ms timer period **does not work under QEMU TCG on this host**, and it is
not a QNX problem. Measured three times, with and without host `nice -10`
and with a stripped-down loop:

- 1 ms period: mean lateness **10.7–16.5 ms**, p50 13.4–18.8 ms,
  ~1,500–1,960 of 2,000 wakeups miss the deadline (up to 98%). The
  distribution is bimodal (~20% of wakeups ~0.4–1.2 ms late, ~80%
  ~12–25 ms late). The mono-clock drift matches the cycle-clock lateness,
  so it is not a timestamp artifact — the timer genuinely fires late.
- 10 ms period: mean lateness **39–833 µs** depending on host load,
  p99 759–1,778 µs, 0.04% misses (4/10,000 in the canonical run).

Best understanding: the per-wakeup `sigwait` cycle costs ~1 ms under TCG,
so at a 1 ms period the loop can never recover a phase offset, while at
10 ms there is slack to catch up. On real hardware or under KVM the 1 ms
period is expected to behave. Reproduce it with
`./qrtbench run --quick --scenarios timer --period-us 1000`.
The report presents this as a measured TCG limitation, not a QNX limitation.

## The `PTHREAD_MUTEX_DEFAULT` footgun (M3 debugging)

While building M3, both the "plain" and "PI" configs measured ~100 ms —
priority inheritance appeared to do nothing. The cause was a one-constant
bug in the probe: the plain protocol was written as `PTHREAD_MUTEX_DEFAULT`,
a mutex *type* constant whose value (0) collides with
`PTHREAD_PRIO_INHERIT` (also 0). Both configs silently got priority
inheritance. The fix is `PTHREAD_PRIO_NONE` (= 1) for the plain config
(see the comment in `probe/probe.c`, `run_priority_scenario`).

Two other hypotheses were ruled out with evidence before the bug was found:

- A standalone diagnostic (`scratch/schedtest/schedtest.c`, run in the
  guest) proved QNX preemption works under TCG: a FIFO-8 thread created
  100 ms into a FIFO-5 thread's 500 ms spin started **0.7 ms** later, and
  thread startup latency is only ~1–3.7 ms. So the scheduler was fine.
- A scheduling self-check in the probe records each worker's actual
  policy/priority (`sched` field in the M3 result): all three workers are
  `SCHED_FIFO` at the intended priorities (low 5, hog 8, high 10), so
  `pthread_setschedparam` was not failing.

## TCG caveat — read the numbers this way

These runs used QEMU software emulation (TCG, no KVM). Absolute latency
numbers are inflated and noisy compared to real hardware, and they drift
with host load (the timer mean was 39 µs in a quiet 2,000-iteration run and
833 µs in the 10,000-iteration canonical run, when the shared host was
busier). Trust the **distributions and the relative comparisons** (load vs
no-load, PI vs plain mutex), not the absolute values. One visible symptom:
`load_low` p99 (1,085 µs) came out *lower* than the idle baseline p99
(1,778 µs) — the two runs simply saw different host-noise windows. The
honest conclusion is "low-priority load did not degrade the timer", not
"load improved it". On a host with `/dev/kvm`, `qrtbench` switches to KVM
automatically and the absolute numbers should tighten up considerably.

Thresholds (`qrtbench.json`): `timer_p99_us` 2000,
`timer_max_miss_rate` 0.001 (a small miss rate is allowed because rare host
stalls under TCG produce a handful of >period samples; 0.1% still fails the
1 ms pathology at 98% misses), `msg_p99_us` 1000,
`priority_pi_ratio` 0.5, `priority_plain_min_us` 50000,
`load_p99_ratio` 2.0.

## How it works

```
qrtbench (Python 3, stdlib only)
  ├── doctor   check qcc / mkqnximage / qemu / license (HOME=/root)
  ├── build    qcc -O2 probe/probe.c -> image/probe
  │            write mkqnximage snippets (ifs_files, post_start)
  │            mkqnximage --type=qemu --build --clean -> image/output/disk-qemu
  ├── run      boot QEMU (-serial stdio), parse QRTBENCH-JSON lines,
  │            save results/run-<stamp>.json + .log, auto-generate report
  └── report   verdicts vs thresholds -> reports/report-<stamp>.md + .html
```

The image is a stock `mkqnximage --type=qemu` project, customized through
`local/snippets/ifs_files.custom` (adds the probe binary to the IFS) and
`local/snippets/post_start.custom` (runs the probe at the end of startup).
The probe prints one JSON object per scenario plus an `env` block
(QNX release, `cycles_per_sec`, clock resolution, tick, CPU count,
SCHED_FIFO range and a FIFO self-test). `run` rebuilds the image whenever
the baked arguments change or `probe/probe.c` is newer than the built probe
(a stale-binary bug found during M3 debugging).

## File layout

```
qrtbench            CLI (doctor / build / run / report)
qrtbench.json       configuration + thresholds
probe/probe.c       C probe (libc + pthread only)
design.md           full design / source of truth
plan.md             submission prep notes
image/              mkqnximage project (generated; disk-qemu, ifs.bin)
results/            run JSON + serial logs (generated)
reports/            generated Markdown + HTML reports
scratch/            hello-world boot proof, schedtest diagnostic
```

## Status / not yet done

- **M5 interrupt latency (verified 2026-11-20): implemented, no data
  in this guest.** The probe programs the RTC periodic interrupt
  (IRQ 8, 128 Hz) and waits on it via `InterruptAttachEvent` + pulse
  (the mechanism the in-image drivers use). The RTC ticks (CMOS
  register C periodic flag sets) and the attach succeeds, but the
  interrupt is never delivered — not via the pulse path, not via
  `SIGEV_INTR` + `InterruptWait`, and the ISR-handler form
  (`InterruptAttach`) fails with `EINVAL` for every interrupt
  number. The kernel side is correct (IOAPIC entry 8: vector 62,
  CPU 0, unmasked on attach), but the ISA IRQ routing is stuck:
  the 8259 PICs are fully masked while the IMCR (the register that
  would switch routing to the IOAPIC) reads `0xff` and ignores
  writes — unimplemented in this QEMU machine. So no ISA IRQ can
  reach the CPU in the mkqnximage QEMU image, and there is no
  alternate source (the LAPIC timer is exclusive to the kernel).
  M5 is therefore **not in the default scenario list**; run it
  explicitly with `./qrtbench run --scenarios irq` to see the
  diagnostics. Full evidence: `results/stability-note.md` ("M5"
  section). On a guest/host where IRQ 8 is delivered, the pulse
  path should work unchanged.
- Repeat-run stability check (same config run several times, compare).
  Done 2026-11-20 (4 runs): M2 and M3 stable, M1 noisy under TCG —
  see `results/stability-note.md`.
- Codelab draft (`docs/codelab.md`, bonus) and demo video (< 3 min):
  video done 2026-11-20 — `demo/rtbench-demo.mp4` (1:56, 1920×1080,
  real run footage + real numbers, TTS narration; build notes in
  `demo/README.md`). Not yet uploaded to YouTube (needs the user's account).
- Devpost submission (public repo, description, video) — Dec 9–14.
- The canonical report above is the current evidence; re-run on KVM or
  real hardware when available and compare.

## License

MIT — see `LICENSE`.
