# QNX RTBench

A determinism benchmark for **QNX 8.0**: a small C probe that measures how
predictably the system behaves, and a stdlib-only Python CLI that
cross-compiles the probe, boots it in QEMU, collects the measurements over
the serial console, and writes a PASS/FAIL report (Markdown + self-contained
HTML with SVG histograms).

Target: a QNX SDP 8.0 **x86_64** guest under `qemu-system-x86_64`
(`mkqnximage --type=qemu` image, `qcc -Vgcc_ntox86_64`), running under QEMU
TCG when the host has no `/dev/kvm`. No hardware is required.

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
cd rtbench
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

## What a run reports

A run is a structured measurement, not a headline number. The probe prints
one `QRTBENCH-JSON` line per scenario on the serial console; `qrtbench`
parses them and writes a report (Markdown, plus a self-contained HTML page
with SVG histograms) with a PASS/FAIL verdict against the thresholds in
`qrtbench.json`.

Every sample set is reported as **n, mean, p50, p95, p99 and max**; the
timer scenarios add deadline misses and timer overruns, and M3 reports the
plain and `PTHREAD_PRIO_INHERIT` configurations side by side so they can be
compared as a ratio. For M3 the probe also emits a per-trial timeline — when
each thread started spinning and when the blocked thread unblocked — so the
interleaving can be read instead of trusted. Runs are compared against each
other as relative numbers, so a run on one host or configuration can sit
beside a run on another.

Exit codes make it usable in CI: `0` PASS, `1` FAIL (verdict), `2` run
failure. The numbers stay in your own report, on your own machine and in
your own CI.

## Why the default period is 10 ms

Under QEMU TCG on the test host a **1 ms timer period does not keep up**, and
that is a property of software emulation rather than of QNX. The per-wakeup
`sigwait` cycle costs a large part of the period under TCG, so the loop never
recovers a phase offset and the lateness distribution goes bimodal, with most
wakeups past their deadline. At the 10 ms default there is enough slack to
catch up, and on real hardware or under KVM the 1 ms period is expected to
behave.

Reproduce the 1 ms case yourself with
`./qrtbench run --quick --scenarios timer --period-us 1000` and read the miss
rate in your own report. The tool presents it as a measured TCG limitation,
not a QNX limitation, and does not hide a FAIL verdict.

## The `PTHREAD_MUTEX_DEFAULT` footgun (M3 debugging)

While building M3, both the "plain" and "PI" configs produced essentially
the same wait — priority inheritance appeared to do nothing. The cause was a
one-constant bug in the probe: the plain protocol was written as
`PTHREAD_MUTEX_DEFAULT`, a mutex *type* constant whose value (0) collides
with `PTHREAD_PRIO_INHERIT` (also 0). Both configs silently got priority
inheritance. The fix is `PTHREAD_PRIO_NONE` (= 1) for the plain config
(see the comment in `probe/probe.c`, `run_priority_scenario`).

Two other hypotheses were ruled out with evidence before the bug was found:

- A standalone diagnostic (`scratch/schedtest/schedtest.c`, run in the
  guest) proved QNX preemption works under TCG: a higher-priority thread
  created partway into a lower-priority thread's spin started promptly,
  well inside the spin window. So the scheduler was fine.
- A scheduling self-check in the probe records each worker's actual
  policy/priority (`sched` field in the M3 result): all three workers are
  `SCHED_FIFO` at the intended priorities (low 5, hog 8, high 10), so
  `pthread_setschedparam` was not failing.

## TCG caveat — read a report this way

Without `/dev/kvm`, QEMU runs in software emulation (TCG). Absolute latency
in that guest is inflated and noisy compared with real hardware, and it
drifts with host load: the same configuration can give very different
absolute timer numbers from one run to the next, while the message-passing
and priority-inversion scenarios stay close to each other. So the workflow
is:

- run the suite more than once and compare the saved `results/run-*.json`
  files instead of trusting a single run;
- read the distribution (p50/p95/p99, max, miss rate), not the mean alone;
- compare configurations against each other — PI vs plain mutex, with load
  vs without — rather than quoting an absolute figure;
- treat a verdict as a statement about that host at that moment. A
  low-priority load that leaves the timer p99 at or below its idle baseline
  is "load did not degrade the timer", not "load improved it": the two runs
  saw different host-noise windows.

On a host with `/dev/kvm`, `qrtbench` switches to KVM automatically and the
absolute numbers should tighten up considerably.

Thresholds (`qrtbench.json`): `timer_p99_us` 2000,
`timer_max_miss_rate` 0.001 (a small miss rate is allowed because rare host
stalls under TCG produce a handful of >period samples; 0.1% still fails the
1 ms pathology, where most wakeups miss), `msg_p99_us` 1000,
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
- Repeat-run stability: the suite is meant to be run several times and
  compared (same config, `results/run-*.json`). Observed on the test host
  (2026-11-20, 4 runs): M2 and M3 repeat closely, M1 is noisy under TCG.
- Codelab (`docs/codelab.md`) and demo video (< 3 min): video recorded
  2026-11-20 — `demo/rtbench-demo.mp4` (1:56, 1920×1080, recorded run
  footage + TTS narration; build notes in `demo/README.md`).
- Devpost submission (public repo, description, video) — Dec 9–14.
- Next: re-run the suite on KVM or real hardware and compare the relative
  results.

## License

MIT — see `LICENSE`.
