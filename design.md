# QNX Global Hackathon 2026 — Project Design: QNX RTBench

**Project:** QNX RTBench — a host-based real-time latency / determinism benchmark harness for QNX 8.0
**Category:** Developer Tooling & Host Tools
**Team:** solo (kell88) · **Deadline:** Dec 15, 2026, 2:00 PM ET (Dec 16, 02:00 Bangkok)
**Status:** design drafted Nov 20, 2026 — research only; no accounts created, nothing downloaded, nothing submitted.
**Prep notes:** `~/workspace/qnx-hackathon/plan.md` (prizes, rules, submission requirements)

---

## 1. What it is (one-liner)

A single-command, stdlib-only Python CLI that cross-compiles a small real-time probe program for
QNX 8.0, boots it in QEMU, runs a suite of determinism benchmarks inside the guest, and produces a
readable PASS/FAIL report with latency statistics. It answers the question every QNX newcomer asks
but has no tool for: **"Is my QNX system actually deterministic — and can I prove it?"**

```
qrtbench doctor        # check host: qcc, mkqnximage, qemu, license env
qrtbench build         # cross-compile probe.c, generate QEMU image
qrtbench run --scenarios timer,msg,priority,load --duration 30s
qrtbench report        # regenerate Markdown + HTML report from saved results
```

Exit code 0 = PASS (no deadline misses beyond threshold), non-zero = FAIL — CI-friendly.

## 2. Why this wins in Developer Tooling & Host Tools

Judging criteria mapping (from the Devpost page):

| Criterion | How RTBench scores |
|---|---|
| Technological Implementation | Real QNX 8.0 build: `qcc` cross-compile, `mkqnximage` IFS generation, QEMU boot, in-guest `SCHED_FIFO` + `timer_create` + QNX message passing. Non-trivial, working end-to-end. |
| Design | One command, zero third-party deps, clean host/target split, machine-readable JSON + human report. A complete product, not a proof of concept. |
| Potential Impact | Every QNX developer (medical, automotive, robotics) needs determinism evidence. Today the answer is "trust the datasheet" or hand-rolled tests. A free, scriptable harness is a real, specific tool for a real problem, and it shows *why* a real-time foundation like QNX is the right choice. |
| Innovation & AI Creativity | Benchmarks that demonstrate QNX-specific mechanisms (priority inheritance vs. plain mutex, message-passing latency, load isolation) — not generic Linux benchmarks ported blindly. |

**Differentiation from existing entries in the same category (checked Nov 20):**
- **QNX Bootlab** (Devpost, Nov 6, 2026, MIT) — automates *build + boot* and asserts boot health via
  serial lines. Ours automates *measurement*: it boots the same way, then quantifies determinism.
  Complementary, not duplicative. We reuse its proven mechanics (qcc → mkqnximage → QEMU/TCG →
  serial assertions) and cite its field notes (see §7).
- **QNXScout** (Devpost) — *static* scan of C/C++ source for QNX porting issues (69 rules).
  Ours is *dynamic*: it measures real behavior on a running QNX target. Different question,
  different tool.

## 3. The benchmark suite (what the probe measures)

All scenarios run inside the QNX guest as `SCHED_FIFO` threads (root in the QEMU image, so
real-time priorities are permitted). Timing uses `ClockCycles()` for sub-microsecond resolution
with thread affinity pinned to one CPU (per-CPU cycle counters are not synchronized on SMP),
plus `clock_gettime(CLOCK_MONOTONIC)` as a cross-check. Results are printed to the serial console
as `QRTBENCH-JSON {...}` lines, one per scenario, so the host can parse them without any guest
networking.

### M1 — Periodic timer jitter (core)
- One `SCHED_FIFO` thread (priority 10), `timer_create(CLOCK_MONOTONIC)` with a 1 ms period
  (configurable: 1 ms / 10 ms), N = 10,000 iterations.
- Each wakeup records lateness = actual wakeup time − expected wakeup time.
- Stats: min / mean / p50 / p95 / p99 / max jitter, deadline misses (lateness > period),
  timer overruns (`timer_getoverrun()`).

### M2 — Message-passing round-trip (core)
- Client thread `MsgSend()`s to a server thread; server `MsgReceive()`s and `MsgReply()`s
  immediately. Measures round-trip time over N = 10,000 exchanges.
- This is the QNX-native IPC path (microkernel message passing) — the number that matters for
  QNX system design. Same stats as M1.

### M3 — Priority inversion, with and without priority inheritance (showpiece)
- Low-priority thread holds a mutex; a medium-priority CPU hog spins; a high-priority thread
  blocks on the mutex. Measure the high-priority thread's wait time.
- Run twice: plain `PTHREAD_MUTEX_DEFAULT` vs `PTHREAD_PRIO_INHERIT` mutex.
- Expected result: unbounded (long) wait without inheritance, bounded (short) wait with it —
  a live demonstration of a QNX real-time mechanism, and the most "judge-friendly" output.

### M4 — Determinism under load (core)
- M1 repeated while configurable background CPU-load threads run at lower priority
  (and optionally one at *higher* priority, to show what breaks determinism).
- Compares jitter with vs. without load. This is the scenario a medical/robotics engineer
  actually cares about.

### M5 — Interrupt latency (stretch, only if time)
- `InterruptAttach()` + a timer-driven IRQ source under QEMU. Defer unless M1–M4 are solid;
  QEMU virtual IRQ routing is fiddly and low value for the demo.

**Report contents (per scenario):** n, mean, p50, p95, p99, max, deadline misses, overruns,
an SVG latency histogram (generated in stdlib Python — no matplotlib dependency), an environment
block (QNX version, QEMU mode TCG/KVM, host CPU, guest RAM, tick size), a PASS/FAIL verdict
against configurable thresholds, and a clearly labeled **TCG caveat** (see §6).

## 4. Architecture

```
Host (Ubuntu 24.04, this VM)                 QNX 8.0 guest (QEMU x86_64, TCG)
┌─────────────────────────────┐               ┌─────────────────────────────────┐
│ qrtbench (Python, stdlib)   │               │ IFS image (mkqnximage)          │
│  doctor  → env checks       │  qcc          │  procnto-smp, startup-x86      │
│  build   → qcc + mkqnximage ───────────────▶│  probe (SCHED_FIFO threads)     │
│  run     → qemu-system-     │  -kernel ifs  │   M1 timer jitter               │
│           x86_64 -serial    │  -serial stdio│   M2 msg round-trip             │
│           stdio             │◀──────────────│   M3 priority inversion         │
│  parse QRTBENCH-JSON lines  │  serial JSON  │   M4 load interference          │
│  report  → report.md/.html  │               └─────────────────────────────────┘
└─────────────────────────────┘
```

- **Host components:** one Python file (`qrtbench`, stdlib only — same approach as Bootlab, so the
  tool runs anywhere Python 3.9+ exists). Subcommands: `doctor`, `build`, `run`, `report`.
  All machine-specific paths live in one `qrtbench.json` (QNX install path, QEMU binary, guest
  RAM, scenario config) — no private host state in the repo.
- **Target program:** one C file (`probe.c`, ~400 lines), compiled with `qcc`, no third-party
  dependencies, only `libc` + `pthread`. It is added to the image via mkqnximage snippet files
  (`ifs_files.custom` buildfile entries + `post_start.custom` launcher fragment — the exact
  mechanism Bootlab documents).
- **Result channel:** serial console (`-serial stdio`). Proven by Bootlab; needs no guest
  networking, no SSH, no virtio. The host timestamps each matched line as it arrives (same
  "true arrival timing" idea as Bootlab) so boot-phase timing is also visible.
- **Report:** Markdown + a single self-contained HTML file (inline SVG histogram). No build
  step, no JavaScript framework.

## 5. QNX APIs used (with doc references)

| API | Use | Doc |
|---|---|---|
| `ClockCycles()` | Sub-µs timestamps; convert with `SYSPAGE_ENTRY(qtime)->cycles_per_sec`; pin thread affinity (SMP counters unsynchronized) | QNX "What Time Is It?" technote, qnx.com |
| `clock_gettime(CLOCK_MONOTONIC)`, `clock_nanosleep()` | Cross-check timestamps, POSIX | C Library Reference |
| `timer_create(CLOCK_MONOTONIC)` / `timer_settime()` / `timer_getoverrun()` | Cyclic 1 ms / 10 ms periodic wakeups (M1, M4) | C Library Reference (`timer_create`, qnx.com) |
| `TimerCreate()` / `TimerSettime()` | Native QNX timer alternative, same role | C Library Reference (`TimerCreate`, sys/neutrino.h) |
| `pthread_attr_setschedpolicy(..., SCHED_FIFO)` + `pthread_attr_setschedparam()` | Fixed-priority real-time threads | POSIX / C Library Reference |
| `pthread_mutexattr_setprotocol(..., PTHREAD_PRIO_INHERIT)` | Priority-inheritance mutex (M3) | POSIX / C Library Reference |
| `ChannelCreate()` / `MsgSend()` / `MsgReceive()` / `MsgReply()` | QNX native message passing (M2) | C Library Reference (`ChannelCreate`, sys/neutrino.h) |
| `SchedGet()` / `SchedSet()` | Query/set scheduling parameters | C Library Reference |
| `sched_get_priority_max(SCHED_FIFO)` | Priority range discovery | POSIX |
| `qcc -Vgcc_ntox86_64` | Cross-compile for x86_64 (default target) | Utilities Reference (`qcc`, qnx.com) |
| `mkqnximage --type=qemu --build --run` | Generate + boot QEMU image | Utilities Reference (`mkqnximage`, qnx.com) |
| `mkifs` + buildfile | Underlying image generation (fallback if mkqnximage fights us) | QNX "From The Board Up #2", qnx.software |

QNX tick size: 1 ms by default on most systems (older docs say 10 ms). Timer events are capped
at 50 per clock tick. Both facts matter for M1's 1 ms period and are noted in the report.

## 6. Toolchain & environment — verified facts and this VM's status

**Host requirements (QNX SDP 8.0.5 Release Notes, June 25, 2026; latest release is 8.0.6, Nov 12, 2026):**
- 64-bit x86 host only. Supported: **Windows 11; Ubuntu Desktop 24.04 LTS, Ubuntu Desktop
  22.04 LTS; Red Hat Enterprise Linux 9**. No ARM hosts, no macOS.
- Download size is not published — budget **~10 GB free disk** for SDP + images + QEMU.
- Install path: QNX Software Center → install SDP 8 → optionally Momentics IDE or
  QNX Toolkit for VS Code (needs VS Code + Microsoft C/C++ extension; its walkthrough sets the
  `qnxprojects` root and `qnx.sdpPath`).

**This VM (checked Nov 20, 2026):**
- Ubuntu x86_64, kernel 7.0.0-44-generic, 4 vCPU, 7.7 GB RAM, 150 GB disk (147 GB free).
- `gcc` and `python3` present. **`qemu-system-x86_64` NOT installed** → install with
  `sudo apt install qemu-system-x86` (verify sudo works; if not, fall back to a user-space
  QEMU build or a different host).
- **No `/dev/kvm`, no VMX/SVM CPU flags → no hardware virtualization. QEMU must run under TCG
  (software emulation).** Bootlab confirms QNX 8.0 boots under TCG (~21.5 s boot, no KVM needed).
- **Consequence for the benchmark:** absolute latency numbers under TCG are inflated and noisy
  compared to real hardware. The harness must report *distributions and relative comparisons*
  (with/without load, with/without priority inheritance) and label every absolute number with
  the TCG caveat. If `/dev/kvm` exists on the judge's or a later host, the tool auto-switches
  to KVM (`-enable-kvm`) for fair numbers.
- **RAM is tight right now (~471 MB free of 7.7 GB).** Run the guest with `-m 512` and do the
  QEMU runs when the host is otherwise idle; free host RAM first if a run OOMs.

**QEMU target combo (from the `mkqnximage` reference):** QEMU + Ubuntu host + x86-64 guest is a
supported combination. Graphics is only available for VMware images — irrelevant for us
(serial console only).

## 7. QNX Everywhere setup — exact steps (verified from official docs)

What it is: free QNX SDP 8.0 + QNX Developer Desktop + QNX Hypervisor 8.0 for non-commercial
use (students, hobbyists, prototypers). 30K+ license downloads, 2.5K open-source ports,
120+ academic institutions. License is the QNX Development License – Non-Commercial (QDL);
commercial evaluation needs a separate 30-day license — not us.

**No part of SDP 8.0 is downloadable without an account.** The QNX Software Center requires a
myQNX login, and the license must be deployed to that account first.

1. **Create a myQNX account** (qnx.com → Sign In → Create Account):
   - Email address + password (**password must contain only alphanumeric characters**).
   - Fill in profile information → Submit.
   - **Email verification is required:** check email for a confirmation key; activate either by
     clicking the activation link in the email, or by entering the key + email on the account
     creation page. Agree to the QNX Community Membership Agreement, Privacy Policy, and Web
     Site Terms of Use.
   - Takes a few minutes.
2. **Request the QNX Everywhere license** (logged into myQNX, qnx.software → "Try QNX Now"):
   - Step 1: log in to myQNX. Step 2: complete the QNX Everywhere license form (provide
     license data). Step 3: receive the license after processing.
   - **Allow up to 1 hour for the license to appear in the myQNX profile** after initiating
     deployment. View/accept it via myQNX License Manager (Registered Products section shows
     license key, serial number, certificate).
   - If the license never appears: contact myqnx@blackberry.com.
3. **Install QNX Software Center** (download from myQNX), then **install QNX SDP 8** from
   inside it (latest: 8.0.6). Optionally install Momentics IDE or the QNX Toolkit for VS Code.
4. **Install QEMU on the host:** `sudo apt install qemu-system-x86` (Ubuntu).
5. **Verify the Quick Start path** (official timing claims: license ~5 min, Quick Start ~45 min,
   browsing samples ~30 min):
   - Create a QEMU target VM: `mkqnximage --type=qemu --build --run` (or the IDE's
     "New Launch Target → QNX Virtual Machine Target" wizard, which calls mkqnximage).
   - Compile hello world: `qcc -Vgcc_ntox86_64 -o hello hello.c` (or plain `qcc -o hello
     hello.c` — `gcc_ntox86_64` is the default target).
   - Boot a hand-built image directly if mkqnximage fights us:
     `qemu-system-x86_64 -cpu max -smp 1 -display none -kernel image.ifs -serial stdio`
     (from QNX "From The Board Up #2": `mkifs image.build image.ifs` with a buildfile using
     `startup-x86 -D 8250` and `procnto-smp-instr`).
   - Known gotchas (from Bootlab's field notes — read them before debugging): the silent
     `qemu64` startup wedge, `post_start.custom` is a *shell fragment*, not buildfile syntax,
     and mkqnximage caching behaviour (use `--build` to force a rebuild).

**Open-source ports that may help (oss.qnx.com — 867 projects, 2,594 packages, 13,949 builds):**
the harness itself needs no ports (stdlib Python + libc-only C), but the ports dashboard is
where to look if we later want a ready-made load generator or charting tool inside the guest.
The QNX GitHub org also hosts samples and codelabs (qnx.github.io). The Developer Desktop
(QEMU image, via Software Center as "QNX SDP 8.0 Quick Start Target Image for QEMU") ships
sample projects in C, C++, Python, GTK, OpenGL ES — useful as a fallback target if mkqnximage
proves painful.

## 8. Build & test plan (Nov 20 → Dec 15)

| Window | Work |
|---|---|
| Nov 20–21 | Accounts: Devpost registration (user password step) + myQNX account + QNX Everywhere license request. Install QEMU. |
| Nov 22–24 | Install SDP 8.0 via Software Center. Run the Quick Start: hello-world boots in QEMU. Prove the loop (qcc → mkqnximage → QEMU serial). |
| Nov 25–27 | Probe skeleton: M1 (timer jitter) + M2 (msg round-trip) working end-to-end; host CLI `doctor/build/run` + JSON parsing. |
| Nov 28–29 | **PAUSED for Configure 2026 48-hour build** (separate hackathon). |
| Dec 1–4 | M3 (priority inversion) + M4 (load interference); report generator (Markdown + HTML/SVG); threshold + PASS/FAIL verdicts. |
| Dec 5–8 | Hardening: repeat runs for stability, TCG-vs-KVM note, README + build/run instructions, repo cleanup, MIT license. |
| Dec 9–11 | Demo video (< 3 min, public YouTube): terminal recording of a full `qrtbench run` + the report. Draft the codelab (bonus: Best Codelab/Tutorial, $3,500) as `docs/codelab.md` — a step-by-step "measure QNX determinism yourself" guide built on the tool. |
| Dec 12–13 | Full dry run from a clean checkout (fresh clone → doctor → build → run → report). Fix anything the dry run exposes. |
| Dec 14 | Submit on Devpost (repo URL, description, video, category). Buffer day. |
| Dec 15 | Deadline 2:00 PM ET. No work planned — only a fix if submission has an issue. |

## 9. Submission checklist (from the Devpost rules)

- [ ] Public repo (GitHub/GitLab/Bitbucket) with an open-source license detectable at the top
      of the page — **MIT** (same as Bootlab).
- [ ] Repo contains all source, assets, and build/run instructions; genuinely builds for /
      runs on QNX 8.0 (qcc + mkqnximage + QEMU), not just a README mention.
- [ ] Text description: features, functionality, how it uses QNX (APIs, buildfiles, IFS, demo).
- [ ] Demo video < 3 min, public on YouTube, showing the tool functioning (terminal run +
      report). No third-party trademarks or copyrighted music without permission.
- [ ] Build/run instructions: QNX version (SDP 8.0.6), target (QEMU x86_64), toolchain (qcc).
- [ ] One category selected: **Developer Tooling & Host Tools**.
- [ ] Bonus: codelab URL in the designated submission field (Best Codelab/Tutorial).
- [ ] Evidence of QNX use explained in the description (QNX-specific source/APIs, libraries,
      buildfiles, toolchain, system images, demo on QNX 8.0).

## 10. Risks & mitigations

| Risk | Likelihood | Mitigation |
|---|---|---|
| QNX Everywhere license slow / stuck (> 1 h) | Medium | Start the request on day 1 (Nov 20–21); if missing, myqnx@blackberry.com. Do not let it block coding — the host CLI and report generator can be built without SDP. |
| myQNX email verification — Gmail is disconnected from the agent; the user must read the confirmation email in their own Gmail app and forward the key/link | High (process) | Tell the user exactly what to look for (sender QNX/myQNX, subject contains "confirmation"); they paste the key or click the link themselves. |
| TCG emulation noise makes absolute latency numbers meaningless | Certain | Report distributions + relative comparisons; label every number with the TCG caveat; auto-use KVM when `/dev/kvm` exists. |
| QEMU not installed / no sudo on this VM | Low | `sudo apt install qemu-system-x86`; if sudo fails, user-space QEMU build or another host. Verify early (Nov 20–21), not in December. |
| Host RAM tight (~471 MB free) | Medium | Guest `-m 512`, run QEMU when host is idle; free RAM before runs. |
| mkqnximage quirks (caching, post_start.custom syntax, qemu64 wedge) | Medium | Read Bootlab's field notes first; keep the `mkifs` + direct-QEMU fallback ready. |
| Schedule collision: Configure 2026 build Nov 28–29 | Certain | QNX work pauses those two days; milestones above already account for it. |
| Devpost registration still pending (user password step) | High (process) | Do it first — it is the entry gate for both QNX and Cloud9. |
| Demo video needs YouTube upload + screen recording | Low | Record early (Dec 9–11), not on deadline day; user's Google account uploads. |
| Scope creep (M5 interrupt latency, fancy charts) | Medium | M5 is explicitly stretch; charts are stdlib SVG only. Cut list: drop M5, then M4's high-priority variant, then the HTML report (Markdown only). |

## 11. Exact account / signup steps still needed (before install can start)

1. **Devpost** — create account with lileliudan888@gmail.com, set password via the secure entry
   card (user action), join the QNX Global Hackathon. (Also unblocks Cloud9 registration.)
2. **myQNX** — create account (email + alphanumeric-only password + profile info), then activate
   via the confirmation key/link sent to the user's email (user reads their own Gmail and
   pastes the key or clicks the link).
3. **QNX Everywhere license** — logged into myQNX, complete the license form; wait up to 1 hour
   for the license to appear; accept it in myQNX License Manager.
4. **Install** — QNX Software Center → QNX SDP 8.0 (8.0.6); QEMU via apt.
5. **GitHub** — public repo for the submission (user already has a GitHub account; repo can be
   created when the code exists).
6. **YouTube** — demo video upload via the user's Google account (Dec 9–11).

## 12. Sources (all verified Nov 20, 2026)

- QNX Everywhere: https://qnx.software/en/developers/get-started/qnx-everywhere
- QNX SDP 8.0 Quick Start — Installation: https://www.qnx.com/developers/docs/8.0/com.qnx.doc.qnxsdp.quickstart/topic/install_host.html
- QNX SDP 8.0.5 Release Notes (host OS list): https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.release_notes/topic/8.0.5_prod_release_notes/8.0.5_rn.html
- qcc reference: https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/q/qcc.html
- mkqnximage reference: https://www.qnx.com/developers/docs/7.1/com.qnx.doc.neutrino.utilities/topic/m/mkqnximage.html
- Timers (System Architecture): https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/kernel_Timers.html
- timer_create reference: https://china.qnx.com/developers/docs/7.1/com.qnx.doc.neutrino.lib_ref/topic/t/timer_create.html
- Cross-development (qcc examples): https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/devel_SELFORCROSS.html
- QNX Toolkit for VS Code quickstart: https://www.qnx.com/developers/docs/8.0/com.qnx.doc.qnxtoolkit.user_guide/topic/quickstart_guide.html
- QNX "From The Board Up #2" (mkifs + QEMU): https://qnx.software/en/blog/2026/qnxe-ftbu-2
- Create a myQNX account: http://www.qnx.com/developers/docs/qsc/com.qnx.doc.qsc.user_guide/topic/create_myqnx.html
- Open-source ports dashboard: https://oss.qnx.com/ (867 projects, 2,594 packages, 13,949 builds)
- Prior art — QNX Bootlab: https://devpost.com/software/qnx-bootlab
- Prior art — QNXScout: https://devpost.com/software/qnxscout
- Hackathon page: https://qnx.devpost.com/
