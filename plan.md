# QNX Global Hackathon 2026 — Prep Notes

**Status:** prep research done Nov 20, 2026. Registration NOT done — Devpost account creation stalled (waiting on user to set a password in the secure entry card; task expired after 2h). Restart registration when the user is ready.
**Event:** free, online, on Devpost — https://qnx.devpost.com
**Deadline:** Dec 15, 2026, 2:00 PM ET (Dec 16, 02:00 Bangkok time)
**Prize pool:** $50,000 cash. Grand Prize $10,000 (+ podcast feature + coffee chat with QNX CEO). Category winners $4,000 each; runners-up $2,000 each; Honorable Mention $1,000 x3; Best Codelab/Tutorial $3,500; Best Use of QNX-specific Technologies $3,500; Community Choice (blog feature + swag).
**Registered:** 2,038 (as of Nov 19).
**Eligibility:** 18+, most countries. NOT eligible: Brazil, Russia, Crimea, Cuba, Iran, North Korea, OFAC-sanctioned countries. Thailand is fine.

## What to build
A project that runs on or targets QNX 8.0 (QNX Everywhere, free for non-commercial use), OR a host-based tool (Windows/macOS/Linux) that builds, tests, analyzes, or otherwise supports software targeting QNX 8.0. No target hardware required — QEMU works, Raspberry Pi 5 works.

Categories (pick ONE on the submission form):
1. Robotics & Medical — real-time apps where timing/safety/reliability is critical.
2. Automotive & Mobility — software-defined vehicle / mobility apps.
3. Low-level Software — board support / device drivers with the QNX Driver Development Kit.
4. Developer Tooling & Host Tools — tools that make building for QNX easier, host or target.
5. Open-Source Contribution & Ports — port an existing open-source project to QNX or contribute upstream. Must submit a NEW repo created during the submission period (patches/porting layer + QNX build files + docs); reference upstream by URL, do NOT submit a fork.

## What to submit
- Public repo (GitHub/GitLab/Bitbucket) with an open-source license detectable at the top of the page. Must contain all source, assets, build/run instructions, and must genuinely build for or run on QNX 8.0 (not just name it in the README).
- Text description of features/functionality.
- Demo video under 3 minutes, public on YouTube, showing the project functioning on its target device.
- Build/run instructions: QNX version, target (hardware or QEMU), toolchain used.
- Evidence of QNX use must be explained (QNX-specific code/APIs, libraries, buildfiles, system images, or a demo running on QNX 8.0).

## Judging
Technological Implementation, Design, Potential Impact, Innovation & AI Creativity.

## Getting started (from the official page)
1. Free QNX SDP 8.0 via QNX Everywhere (qnx.software) — ~5 min.
2. QNX SDP 8.0 Quick Start Guide — get a program running on QEMU (~45 min).
3. Browse QNX sample projects (GitLab) and open-source ports (oss.qnx.com), then pick a category (~30 min).

## Project concept options (for the solo build)
- **A (most feasible): Developer Tooling — a host-based QNX test/bench tool.** E.g. a latency/benchmark harness that builds a real-time test program, runs it under QEMU on QNX 8.0, and reports determinism stats (jitter, worst-case latency) in a readable report. All on the host + QEMU, no hardware. Fits category 4, clearly demonstrates QNX use.
- **B: Robotics & Medical — deterministic control-loop demo.** A small real-time control app (e.g. simulated robot arm / infusion-pump monitor) running on QNX in QEMU with deadline-miss detection and a live dashboard. Strong story, more work.
- **C: Open-Source Port — port a small, well-known C tool/library to QNX 8.0** with QNX build files and a working demo. Depends on picking a target that ports cleanly; judge appeal is lower unless the port is genuinely useful.
- **D (bonus-friendly): Best Codelab/Tutorial — a polished QNX 8.0 getting-started codelab** (QEMU setup + first real-time program + latency experiment). Could pair with A as the same repo's docs, or stand alone for the $3,500 bonus.

## Open items
- Devpost account + hackathon registration (needs user password step).
- QNX Everywhere account + SDP 8.0 download (free; check what sign-up it needs).
- Confirm the exact QNX version/toolchain and QEMU target that runs in this environment before committing to a concept.
