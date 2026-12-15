# Codelab: Measure QNX Determinism Yourself with RTBench

**Level:** intermediate (you can compile C and run commands in a terminal)
**Time:** about 60–90 minutes, most of it waiting for downloads and one
benchmark run
**You will build:** a working determinism benchmark for QNX 8.0 that boots
in QEMU, measures timer jitter, message-passing latency, priority
inversion, and load interference — and produces a PASS/FAIL report you can
defend.
**You will learn:** what "real-time determinism" actually means in
numbers, why fixed-priority scheduling and priority inheritance matter,
and how to tell a real QNX result from an emulation artifact.

This codelab teaches the method and the report format rather than quoting
latency figures for QNX: what a run measures belongs to the environment it
ran in, and the numbers it produces are yours. Where a result varies from
run to run, the text says so instead of publishing a single figure.

---

## 0. What "determinism" means, and why it is not "speed"

A real-time system is not a fast system. It is a system that does the
right thing **at a predictable time, every time**.

- **Latency** is how long something takes on average.
- **Jitter** is how much that time varies. A timer that is a little late on
  a handful of wakeups out of ten thousand is deterministic; a timer that is
  late on almost every wakeup is not — even if the average looks fine.
- **A deadline miss** is a wakeup that arrives after its period has
  already ended. In a medical pump or a brake controller, a missed
  deadline is the failure mode. In a benchmark, it is the number that
  matters most.

QNX is built for this: a microkernel where drivers and services are
ordinary processes, fixed-priority preemptive scheduling
(`SCHED_FIFO`), priority inheritance on mutexes, and message passing
(`MsgSend`/`MsgReceive`) as the native IPC. This codelab measures four
things that exercise exactly those mechanisms:

| # | Scenario | QNX mechanism under test |
|---|---|---|
| M1 | Periodic timer jitter | `timer_create` + `sigwait` wakeups at a fixed 10 ms period |
| M2 | Message-passing round-trip | `ChannelCreate` / `MsgSend` / `MsgReceive` / `MsgReply` ping-pong |
| M3 | Priority inversion | Plain mutex vs `PTHREAD_PRIO_INHERIT` mutex, three threads at priorities 5 / 8 / 10 |
| M4 | Determinism under load | M1 repeated with a low-priority (and separately a high-priority) busy-spin load thread |

The tool you will use, **RTBench**, is one Python file (`qrtbench`,
stdlib only) plus one C file (`probe/probe.c`, libc + pthread only).
It cross-compiles the probe with `qcc`, builds a QEMU image with
`mkqnximage`, boots it, and parses the probe's `QRTBENCH-JSON` lines
off the serial console. There is no guest networking, no SSH, no
third-party dependency anywhere in the loop.

---

## 1. Prerequisites

- A 64-bit x86 host: Ubuntu 24.04 LTS (used here), Ubuntu 22.04 LTS,
  Windows 11, or RHEL 9. No ARM hosts, no macOS.
- About 10 GB free disk, Python 3.9+, and `sudo` (to install QEMU).
- A myQNX account and the free QNX Everywhere license — see step 2.
  **No part of SDP 8.0 is downloadable without an account.**
- Patience for one long benchmark run (QEMU without KVM is slow).

The target is a QNX SDP 8.0 **x86_64** guest under `qemu-system-x86_64`
(a `mkqnximage --type=qemu` image, compiled with `qcc -Vgcc_ntox86_64`).

Get the RTBench source (the repository linked from the Devpost
submission). Its layout:

```
qrtbench            CLI: doctor / build / run / report
qrtbench.json       configuration + thresholds
probe/probe.c       the C probe (libc + pthread only)
design.md           full design document
results/            run JSON + serial logs (generated)
reports/            generated Markdown + HTML reports
docs/codelab.md     this file
```

---

## 2. Set up SDP 8.0 and QEMU

### 2.1 Create a myQNX account

1. Go to qnx.com → Sign In → Create Account.
2. Enter your email and a password. **The password must contain only
   alphanumeric characters** — the myQNX form rejects anything else.
3. Fill in the profile form and submit.
4. **Verify your email.** QNX sends a confirmation key; activate by
   clicking the link in the email or by entering the key on the account
   page. You cannot download anything until this is done.

### 2.2 Request the free QNX Everywhere license

While logged into myQNX, open the QNX Everywhere page and complete the
license form. This is the non-commercial QNX SDP 8.0 license (QNX
Development License – Non-Commercial).

- **Allow up to 1 hour** for the license to appear in your myQNX
  profile after you submit the form.
- Accept it in myQNX License Manager, then **deploy it to your own
  account** (Users column → Deploy → your email). Status must read
  **Deployed**. If it never appears, contact myqnx@blackberry.com.

### 2.3 Install QNX Software Center, then SDP 8.0

Download QNX Software Center from myQNX and install it, then install
**QNX SDP 8.0** from inside it (latest: 8.0.6). The reference install
used the Software Center command line, but the GUI path is the same
result. Note the install path — the reference setup is
`/home/hatch/qnx800`; yours will differ, and `qrtbench.json` has a
`qnx_root` field for it.

### 2.4 Install QEMU

```sh
sudo apt install qemu-system-x86
qemu-system-x86_64 --version
```

You should see a QEMU 8.x banner. Anything from 8.2 upward is fine.

### 2.5 The license quirk you will hit (read this first)

The QNX license is activated under a license directory. On the
reference host it lives at `/root/.qnx/license/`, so **every `qcc` /
`mkqnximage` invocation must run with `HOME=/root`** — with any other
`HOME`, `qcc` reports "no license". RTBench handles this for you
(`run_tool` in `qrtbench` forces `HOME=/root` for QNX commands), but
if you ever run `qcc` by hand, source the environment first:

```sh
source /home/hatch/qnx800/qnxsdp-env.sh   # adjust the path to your install
HOME=/root qcc -Vgcc_ntox86_64 -o hello hello.c
```

If you see a license error from `qcc`, check `HOME` before anything else.

---

## 3. Step 1 — `doctor`: prove the toolchain works

```sh
cd rtbench
./qrtbench doctor
```

Expected output on the reference host (your paths and versions will
differ):

```
check                 status detail
----------------------------------------------------------------------
python                OK     3.12.3
qcc (HOME=/root)      OK     gcc 12.2.0, gcc_ntox86_64
mkqnximage            OK     found
mkifs                 OK     /home/hatch/qnx800/host/linux/x86_64/usr/bin/mkifs
qemu                  OK     QEMU emulator version 8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.18)
/dev/kvm              INFO   absent — QEMU will run under TCG (slow, noisy)
host RAM available    WARN   <free> MB free (guest needs 512 MB)
disk free             OK     155.5 GB
QNX license           OK     /root/.qnx/license/licenses
----------------------------------------------------------------------
doctor: all required checks passed
```

Read the two non-OK lines carefully — they decide how to interpret
everything that follows:

- **`/dev/kvm` absent → TCG.** Without hardware virtualization QEMU
  runs in software emulation. RTBench detects this and runs under TCG
  automatically. Absolute latency numbers under TCG are inflated and
  noisy; trust the **distributions and the relative comparisons**
  (load vs no-load, PI vs plain mutex), not the absolute values. On a
  host with `/dev/kvm`, RTBench enables KVM automatically and the
  numbers tighten up considerably.
- **RAM WARN.** The guest takes 512 MB. Run QEMU when the host is
  otherwise idle; if a run behaves strangely, check free RAM first.

If `doctor` fails on `qcc` or the license, go back to §2.5.

---

## 4. Step 2 — `build`: cross-compile the probe, build the image

```sh
./qrtbench build
```

```text
qrtbench: compiling probe.c with qcc ...
qrtbench: probe built (<size> bytes)
qrtbench: building QEMU image with mkqnximage ...
qrtbench: image ready: <repo>/image/output/disk-qemu
qrtbench: baked probe command: /proc/boot/probe --scenarios=timer,msg,priority,load --period-us=10000 --iters=10000 --m4-iters=4000 --trials=20
```

What just happened, in order:

1. `qcc -O2 probe/probe.c` cross-compiled the probe for x86_64 QNX
   (target `gcc_ntox86_64`). The probe is small, libc + pthread only.
2. `mkqnximage --type=qemu --build --clean` generated a stock QEMU
   image and added the probe through two snippet files:
   `local/snippets/ifs_files.custom` (puts the probe binary in the
   IFS) and `local/snippets/post_start.custom` (runs the probe at the
   end of startup).
3. The probe's command line is **baked into the image**. Change the
   scenario arguments (`--scenarios`, `--period-us`, …) and RTBench
   rebuilds the image for you — it also rebuilds whenever
   `probe/probe.c` is newer than the built probe, so you can never
   accidentally benchmark a stale binary.

Try it: run `./qrtbench build` again with no changes. It returns
quickly because `mkqnximage` reuses its cache.

---

## 5. Step 3 — `run`: boot QEMU and measure

```sh
./qrtbench run
```

Under TCG this takes several minutes, and the wall-clock time is part of
what you are looking at: QNX boots first, then each scenario runs in turn
(the 10,000-iteration timer scenario alone occupies 10 ms × 10,000 of
wall time, and the priority and load scenarios add their own). Watch the
serial console lines as they arrive — each scenario prints one
`QRTBENCH-JSON` line:

```text
qrtbench: booting QEMU (TCG, 1 vCPU, 512 MB RAM) ...
qrtbench: serial log -> <repo>/results/run-<stamp>.log
  QRTBENCH-JSON {"type":"env","sysname":"QNX","release":"8.0.0","version":"...","machine":"x86pc","cycles_per_sec":<freq>,"clock_res_ns":1000000,"tick_ns":1000000,"ncpus":1,"sched_fifo_min":1,"sched_fifo_max":253,"sched_fifo_ok":1,"sched_errno":0,"main_policy":2,"main_prio":10}
  QRTBENCH timer: period 10000 us, 10000 iterations
  QRTBENCH msg: 10000 round trips
  QRTBENCH-JSON {"type":"result","scenario":"msg","n":10000,"unit":"us","min":<min>,"mean":<mean>,"p50":<p50>,"p95":<p95>,"p99":<p99>,"max":<max>,"misses":0,"overruns":0, ...}
  QRTBENCH priority: 20 trials per mutex type
  QRTBENCH load_low: timer 10000 us x 4000 under low-prio load
  QRTBENCH load_high: timer 10000 us x 4000 under high-prio load
  QRTBENCH-DONE
qrtbench: run status: ok
qrtbench: scenarios collected: load_high, load_low, msg, priority_pi, priority_plain, timer
qrtbench: results -> <repo>/results/run-<stamp>.json
qrtbench: verdict: PASS | FAIL
  ...
qrtbench: report -> <repo>/reports/report-<stamp>.md
qrtbench: report -> <repo>/reports/report-<stamp>.html
```

Two things to notice before you read the verdict:

- The `env` line is the probe's self-check: QNX 8.0.0, 1 CPU,
  `SCHED_FIFO` range 1–253, and `sched_fifo_ok: 1` — the probe verified
  it really is running `SCHED_FIFO` at priority 10 before measuring
  anything. If `sched_fifo_ok` were 0, every number after it would be
  suspect.
- The verdict can be FAIL on a TCG host, and that is a real outcome of
  the host rather than a mistake in your setup — read §6.3 before
  worrying about it.

When the run finishes you have three artifacts: the raw JSON
(`results/run-<stamp>.json`), the serial log (`results/run-<stamp>.log`),
and the report (`reports/report-<stamp>.md` and `.html`, with SVG
histograms). Exit code 0 means PASS, 1 means FAIL on a verdict, 2
means the run itself failed.

---

## 6. Step 4 — read the report

### 6.1 What a report contains

Every report opens with the environment block (QNX release, QEMU mode,
guest CPU and RAM, tick size), then one row per scenario with the same
columns:

| scenario | n | mean | p50 | p95 | p99 | max | misses |
|---|---:|---:|---:|---:|---:|---:|---:|

and a verdict line per scenario, each stating the value it compared
against its threshold and whether it passed. A default run covers
`timer`, `msg`, `priority_plain`, `priority_pi`, `load_low` and
`load_high`.

The thresholds live in `qrtbench.json`: `timer_p99_us` 2000,
`timer_max_miss_rate` 0.001, `msg_p99_us` 1000,
`priority_pi_ratio` 0.5, `priority_plain_min_us` 50000,
`load_p99_ratio` 2.0. The 0.1% miss allowance exists because rare host
stalls under TCG produce a handful of over-period samples; it still
fails the genuine 1 ms pathology in §7.

The HTML report draws an SVG latency histogram per scenario, straight
from the sample set — no third-party plotting library, no network.

### 6.2 What each scenario is telling you

- **M1 timer.** A `SCHED_FIFO` thread at priority 10 wakes every
  10 ms via `timer_create(CLOCK_MONOTONIC)` + `sigwait` and records
  lateness = actual wakeup − expected wakeup, timed with
  `ClockCycles()` (sub-microsecond resolution; the thread is pinned to
  CPU 0 because per-CPU cycle counters are not synchronized on SMP)
  and cross-checked with `clock_gettime(CLOCK_MONOTONIC)`. Read the
  p50/p99 pair against the period and the miss count: a deterministic
  timer shows a tight distribution and few misses, and the histogram
  makes the shape obvious.
- **M2 message passing.** Two threads ping-pong 10,000 times through
  a QNX channel. This is the number that matters for QNX system
  design, because message passing is the microkernel's native IPC —
  every driver, filesystem, and service in the system talks this way.
  What a single round trip costs on your target is what the report
  tells you.
- **M3 priority inversion.** See §7 — it is the showpiece, and it
  deserves its own section.
- **M4 load.** The same timer loop with a busy-spin load thread.
  Compare the loaded p99 against the unloaded baseline: a
  *lower-priority* load should leave the timer roughly where it was
  (if it comes out at or below the baseline, the honest conclusion is
  "did not degrade", not "improved it" — the two runs saw different
  host-noise windows), while a *higher-priority* load should delay the
  lower-priority timer, which is exactly what theory predicts.

### 6.3 The honest part: the timer number moves run to run under TCG

Run the same default configuration several times and the timer scenario
does **not** reproduce. On the reference host the mean lateness of
identical runs differed by orders of magnitude, and the pattern inside
each run was a near-constant offset: the samples cluster around one
lateness value (a different one each run) instead of spreading around
zero, and the monotonic-clock drift tracked that offset, so the kernel
timer itself was firing late rather than the timestamps lying.
Best understanding: under TCG the guest timer subsystem runs at a phase
lag behind the cycle/monotonic clocks, established when the host stalls
the QEMU vCPU thread.

Crucially, **the other scenarios do not move**: the message-passing and
priority-inversion rows repeat closely from run to run, and the PI
ratio in particular stays put.

That is the lesson of this codelab in one paragraph: under emulation,
quote the distributions and the relative comparisons (M2, M3), never
an absolute timer number. The timer verdict needs a host with
`/dev/kvm` — or a quieter host with more free RAM — to be quotable.
The tool reports the truth either way; a FAIL verdict under TCG is a
fact about the host, not about QNX.

---

## 7. The M3 lesson: priority inversion, and the one-constant bug

### 7.1 The setup

Three `SCHED_FIFO` threads, all pinned to CPU 0:

- **low**, priority 5: locks a mutex, does 100 ms of work while
  holding it, unlocks.
- **hog**, priority 8: spins on the CPU for 500 ms.
- **high**, priority 10: blocks on the same mutex.

Main starts low, waits until low holds the mutex, then starts hog and
high together. Measure how long high waits.

Without priority inheritance, the outcome is the classic inversion:
high (10) waits on low (5), but low cannot run because hog (8)
outranks it — so high effectively waits for the hog. Expected wait:
100 ms hold + 500 ms hog = **600 ms**. With a
`PTHREAD_PRIO_INHERIT` mutex, low temporarily inherits high's
priority 10 when high blocks, preempts the hog, finishes its 100 ms
hold — expected wait: **100 ms**. The gap between the two designs is
the whole point of the mechanism, and your report gives you both rows
plus their ratio.

### 7.2 Reading the result

The report carries one row per configuration (plain and
`PTHREAD_PRIO_INHERIT`) with n, mean and the percentiles, and the
verdict compares the ratio between them against
`priority_pi_ratio`. A run where plain sits near the hold-plus-hog
figure and PI near the hold alone — a ratio near 1/6 — is the
demonstration working as designed. It was also the most repeatable
number in the whole harness across reference runs.

The probe also emits a per-trial timeline, so you can see the
interleaving instead of taking the mean on trust: in the plain case the
hog spins first while low waits and low only finishes after the hog
does; with PI, low finishes its hold and unlocks before the hog gets
going, so high unblocks right after the hold.

Before trusting the numbers, the probe self-checks the scheduling:
each worker records its actual policy and priority
(`pthread_getschedparam`), and the result carries it — low
`SCHED_FIFO`/5, hog `SCHED_FIFO`/8, high `SCHED_FIFO`/10 in every run.
A standalone diagnostic (`scratch/schedtest/`) separately proved QNX
preemption works under TCG: a higher-priority thread created partway
into a lower-priority thread's spin started promptly, well inside the
spin window. The scheduler is fine; the effect is real.

### 7.3 The footgun: `PTHREAD_MUTEX_DEFAULT` is not a protocol

This is the bug that cost the most debugging time, and the reason this
section exists. The first version of the probe reported essentially the
same wait for *both* configs — priority inheritance appeared to do
nothing. The cause was one constant in `run_priority_scenario`
(`probe/probe.c`):

```c
/* NOTE: the "plain" protocol is PTHREAD_PRIO_NONE (=1). Do NOT use
 * PTHREAD_MUTEX_DEFAULT here: it is a mutex *type* constant whose
 * value (0) collides with PTHREAD_PRIO_INHERIT (also 0), so the
 * "plain" config silently got priority inheritance — both configs
 * measured the same until this was caught (see schedtest). */
int protocols[2] = { PTHREAD_PRIO_NONE, PTHREAD_PRIO_INHERIT };
```

Verified in the QNX 8.0 headers
(`<qnx_root>/target/qnx/usr/include/pthread.h`):

```c
#define PTHREAD_PRIO_INHERIT    0    /* line 160 */
#define PTHREAD_PRIO_NONE       1    /* line 161 */
#define PTHREAD_PRIO_PROTECT    2    /* line 162 */
...
#define PTHREAD_MUTEX_DEFAULT   0    /* line 297: ((int)(_NTO_SYNC_NONRECURSIVE)) */
```

`PTHREAD_MUTEX_DEFAULT` is a mutex **type** (non-recursive). Its value
happens to be 0 — the same value as `PTHREAD_PRIO_INHERIT`, a mutex
**protocol**. `pthread_mutexattr_setprotocol()` takes a protocol, so
passing `PTHREAD_MUTEX_DEFAULT` silently enables priority inheritance.
There is no error, no warning, and the "plain" config measures exactly
like the PI config. The fix is `PTHREAD_PRIO_NONE` (= 1).

**Rule of thumb:** if your priority-inheritance experiment shows no
difference between the two configs, check that you did not pass a type
constant where a protocol constant belongs. The compiler cannot catch
it — both are plain `int`s.

Two other hypotheses were ruled out with evidence before the bug was
found, and they are worth knowing because they are the first things
you will suspect:

- *Maybe QNX preemption is broken under TCG?* No — the `schedtest`
  diagnostic above proves a higher-priority thread preempts promptly,
  well inside a lower-priority thread's spin.
- *Maybe `pthread_setschedparam` is failing silently?* No — the
  probe's scheduling self-check shows all three workers at their
  intended priorities.

And one more implementation detail that matters: the worker threads
are created **once per mutex config and reused for every trial**,
woken with semaphores. Under QEMU TCG, creating a thread takes long
enough that with per-trial creation the hog did not start until low had
already finished, and no inversion was ever observed. Pre-created
threads wake quickly enough to fit the windows. If you reimplement this
experiment and see no inversion, check thread creation latency before
doubting the scheduler.

---

## 8. Experiments to try next

All of these are one command. Each teaches something the default run
does not.

### 8.1 The 1 ms period — watch a timer fail

```sh
./qrtbench run --quick --scenarios timer --period-us 1000
```

A 1 ms timer period **does not keep up under QEMU TCG on the reference
host**, and it is not a QNX problem. The lateness distribution goes
bimodal and most wakeups miss the deadline: the per-wakeup `sigwait`
cycle costs a large part of the period under TCG, so the loop can never
recover a phase offset, while at 10 ms there is slack to catch up. On
real hardware or under KVM the 1 ms period is expected to behave. This
is why the default period is 10 ms. Your own report will show the miss
rate and the two humps in the histogram.

### 8.2 Run one scenario at a time

```sh
./qrtbench run --quick --scenarios msg
./qrtbench run --quick --scenarios priority
./qrtbench run --quick --scenarios load
```

`--quick` reduces iterations and trials. Useful when you are iterating
on the probe: the full run is long under TCG, a quick msg-only run is
much shorter including boot.

### 8.3 Change a threshold and watch the verdict move

Edit `qrtbench.json` — for example, set `timer_max_miss_rate` to
`0.5` — then re-render the report without re-running QEMU:

```sh
./qrtbench report results/run-<stamp>.json
```

The verdict logic lives in the report step, so you can explore what
threshold your hardware can actually meet before you commit to one.

### 8.4 Run on KVM (if your host has it)

On a host with `/dev/kvm`, RTBench enables KVM automatically — no
flag needed. Compare the timer p99 against the same run on the TCG
host. That comparison is the single most informative experiment in this
codelab: it separates "QNX behavior" from "emulation behavior".

---

## 9. Troubleshooting

| Symptom | Likely cause | Fix |
|---|---|---|
| `qcc` reports no license | `HOME` is not `/root` | Source `qnxsdp-env.sh`, run QNX commands with `HOME=/root` (§2.5). RTBench does this for you. |
| `doctor` fails on `mkqnximage` / `mkifs` | SDP 8.0 not installed, or `qnx_root` in `qrtbench.json` points elsewhere | Install SDP 8.0 (§2.3); set `qnx_root` to your install path. |
| Timer verdict FAIL, everything else PASS | TCG phase lag (§6.3) | Not a QNX problem. Re-run (it varies run to run), free host RAM, or move to a KVM host. Do not "fix" it by loosening the threshold without saying so. |
| 1 ms period: most wakeups miss | TCG `sigwait` cycle cost (§8.1) | Use the 10 ms default under TCG; try 1 ms again on KVM or real hardware. |
| M3 shows the same wait for both configs | `PTHREAD_MUTEX_DEFAULT` passed as the protocol (§7.3) | Use `PTHREAD_PRIO_NONE` for the plain config. |
| M3 shows no inversion at all | Threads created per trial; thread creation under TCG is slow | Create workers once, wake them with semaphores (§7.3). |
| Run is very slow / QEMU seems stuck | Host RAM pressure; guest needs 512 MB | Close other work, check `free -m`. |
| `run` exits 2 / no `QRTBENCH-JSON` lines | QEMU did not boot or the probe did not run | Check `results/run-<stamp>.log` — the full serial log is there, including the QNX boot messages. |

---

## 10. What you have now

- A repeatable way to answer "is my QNX system deterministic?" with
  numbers: timer jitter distributions, message-passing latency,
  a priority-inheritance demonstration, and load interference — all
  from one command.
- The judgment to read those numbers: distributions and relative
  comparisons under TCG, absolute values only on KVM or hardware.
- Two real bugs found the hard way, so you do not have to find them
  yourself: the `PTHREAD_MUTEX_DEFAULT` / `PTHREAD_PRIO_INHERIT`
  value collision, and per-trial thread creation hiding the
  inversion under TCG.

**Where to go next:** port the probe to your own target (the
`probe/probe.c` scenarios are independent — delete the ones you do
not need); add the stretch M5 interrupt-latency scenario
(`InterruptAttach()` + a timer-driven IRQ source); run the harness in
CI and fail the build on a verdict change; and re-run everything on
real hardware, where the 1 ms period and the absolute timer numbers
become meaningful.
