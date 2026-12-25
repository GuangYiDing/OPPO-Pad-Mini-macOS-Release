---
name: opd2515-pr-review
description: >-
  Pre-PR and pre-merge zero-context cold-diff software review workflow for all
  non-docs PRs on OPPO Pad Mini (OPD2515). Runs after implementation and host
  unit tests pass, enforcing 5 mandatory engineering gates without investigation
  chat history: time-window/polling semantics, container FIFO & cross-path
  handoff, lifecycle symmetry across cold-start/warm-restart/recover/stop-sleep,
  L-20 shutdown barrier vs. concurrent entry gate alignment, and testable
  boundary / lifecycle re-test coverage.
---

# OPD2515 Pre-PR Zero-Context Cold-Diff Software Review (`opd2515-pr-review`)

## Why This Skill Exists (Complementary to `opd2515-rca`)

Two failure modes produce different bugs and require two separate gates:

| Stage | Skill | Core Question | Input Allowed |
|---|---|---|---|
| **Pre-Code** (before editing production code) | `opd2515-rca` | *Why* did the hardware / perf / thermal / stability symptom happen? (E0–E3 closure + Skeptic) | `rca_report.md` + cited artifacts/symbols |
| **Pre-PR** (after implementation & Gate C pass, right before opening/updating a PR) | **`opd2515-pr-review`** | Does the **actual diff** introduce pure software-engineering defects in time windows, queues, concurrency, or lifecycle hooks? | **`git diff <base>..HEAD` + full surrounding functions of touched lifecycle paths ONLY** (zero investigation chat history) |

**Scope:** Mandatory for **all non-docs PRs** (kernel drivers, protocol headers, userspace companions, scripts, and configs). Authors who just spent hours debugging carry strong tunnel vision on the one path they reproduced; a cold reviewer reading only the diff catches edge cases that "happy-path cold boot" testing misses.

---

## 1. The 5 Mandatory Cold-Diff Review Gates

Every non-docs diff must be audited against all 5 gates (mark a gate `N/A` only when the diff genuinely does not touch that domain).

### Gate 1 — Time-Window & Polling Semantics (时间窗与轮询语义)
- **Event duration vs. wall-clock elapsed time:** Explicitly distinguish *event span* (`lastEventMs - firstEventMs`) from *wall-clock age* (`nowMs - firstEventMs`). Never let periodic wall-clock polling alone turn a brief, already-stopped burst into a sustained fault after `MinSpan` elapses with zero new events.
- **Unsigned underflow & staleness expiry:** Guard every subtraction (`nowMs >= ts`, `lastTs >= firstTs`) against unsigned wrap/underflow, and expire stale windows (`nowMs - lastEventMs > maxGapMs`) so entries previously held back by cooldown or sparse-state gates cannot trigger belatedly once the cooldown lifts.
- **Mandatory test triad** for any sliding-window, `MinSpan`, hysteresis, or cooldown policy:
  1. **Pre-burst silence:** advancing time with no events never triggers.
  2. **Immediately after burst:** boundary behavior at exact count/span thresholds.
  3. **Post-burst silence advancing past `MinSpan` with zero new events (time-advance invariance):** a stopped short burst must NOT escalate into a sustained trigger simply because wall-clock time keeps advancing.

### Gate 2 — Container / Queue Invariants & Cross-Path Handoff (容器保序与跨路径交接)
- **Slot-reuse FIFO preservation:** Whenever a fixed slot array, pool, or hash map replaces or supplements a ring buffer, verify per-key FIFO ordering survives arbitrary slot release and reuse. Prefer a monotonic sequence number (`seq`) over lowest-index slot scans or coarse millisecond-only `enqMs` timestamps (where multiple frames share the same millisecond).
- **Ordered cross-path handoff:** Whenever traffic for the same peer/stream transitions between two queues or TX/RX paths (e.g., wake/offchan queue ↔ fast TCL/defer queue), verify an explicit drain/ordering barrier so newer packets cannot overtake older queued frames—without inverting lock order or holding locks across blocking calls.
- **Mandatory extraction rule:** Non-trivial queues, pools, trackers, timers, and state tables **MUST** be extracted into zero-kernel-dependency headers (`Opd2515*Proto.h` or equivalent standalone headers) and covered in Gate C (`tests/*_host_test.cpp` with slot-reuse FIFO + cross-path handoff vectors). Never leave new stateful algorithms buried inline inside multi-thousand-line `.cpp` drivers.

### Gate 3 — Lifecycle Path Symmetry (全生命周期路径对称性)
- Whenever a diff touches `init`, `create`, `start`, `restart`, `recover`, `stop`, `sleep`, or `teardown`, construct and verify the **4-column lifecycle symmetry matrix**:

| Resource / Parameter / State | Cold Create/Start (`!created`) | Warm Restart (`created && !started`) | Error Recovery (`recover` / bounce) | Stop / Sleep Quiesce (`stop` / `sleep`) |
|---|---|---|---|---|
| FW / HW params (e.g. `DISABLE_CABQ`, routing, filters) | Applied at right phase? | Re-applied after restart (esp. post-`VDEV_UP` / post-start)? | Re-applied identically? | Quiesced / cleared safely? |
| Software queues, timers, counters, peer state | Initialized cleanly? | Reset symmetrically without stale carry-over? | Purged & re-armed cleanly? | Drained / cancelled before teardown? |

- Pay special attention to **warm restart** (`created && !started`, e.g., after `stop` or `sleep` without deleting the VDEV/device) and **post-`VDEV_UP` / post-start ordering**: firmware frequently resets per-VDEV parameters on down/up transitions, so configuring them only in the cold-create branch silently breaks after the first stop/start or sleep/wake cycle.

### Gate 4 — Shutdown Barrier vs. Concurrent Entry Gate (停机屏障与并发入口门控对齐，`L-20`)
- **Identify the exact concurrent entry gate:** Inspect **every** concurrent producer/TX/RX/IRQ/IOCTL/timer entry point and record the exact flag(s) it checks (e.g., `awdlVdevUp`, not merely `awdlEnabled`).
- **Two-phase shutdown order (`docs/LESSONS_LEARNED.md` `L-20`):** Verify `stop` / `recover` / `sleep` / `teardown` clears that **exact** entry gate (under lock or with acquire/release barrier) **BEFORE**:
  1. draining queues or cancelling work;
  2. deleting hardware peers, SMMU mappings, or shared buffers;
  3. sleeping / waiting on firmware responses.
- **Purge pending async queues & close lockless races:** Confirm pending async work items / peer-create queues are cancelled or flushed after the gate closes, and—if the fast-path entry check is lockless—confirm the enqueue site re-checks the entry gate **under the queue lock** so no late producer slips in after drain begins.

### Gate 5 — Verification Scope & Lifecycle Re-test (验证盲区与生命周期复测)
- **Testable boundary check:** Confirm newly added stateful logic is not stranded untestable inside monolithic `.cpp` files; verify Gate C tests exercise the production header directly (`#include`, zero copy-paste) and include Red→Green regression cases for the bugs fixed.
- **Lifecycle re-test discipline:** For PRs touching `start / stop / sleep / recover` (when live hardware verification is performed), verify testing covered **`stop → start` warm restart** and **concurrent traffic during quiesce**—not only first-boot cold start. If any transition could not be tested on hardware, require explicit disclosure under the PR template's `已知未覆盖场景 / 局限性` section.

---

## 2. Zero-Context Execution Protocol

1. **Freeze candidate diff first:** Finish implementation and verify `scripts/check_pr_hygiene.py` + `scripts/preflight_audit.py --public --gate-c-only --no-cache` are green.
2. **Spawn an independent read-only cold reviewer:**
   - Use a fresh read-only subagent, a separate review thread, or (preferred) a **cross-model reviewer**.
   - **Zero investigation context:** Do **NOT** pass debugging logs, hypotheses, chat history, or rationale essays. Pass **ONLY**:
     1. `git diff <base>..HEAD` (or exact commit range);
     2. The full surrounding functions of every touched lifecycle / concurrency / queue path so the reviewer can inspect sibling paths (cold start vs. warm restart vs. stop/recover) and entry-gate callers.
3. **Evaluate the tiered verdict:**
   - **`PASS`**: All applicable Gates 1–5 are green → proceed to open/update PR and check the cold-diff box in `.github/PULL_REQUEST_TEMPLATE.md`.
   - **`PASS_WITH_NOTES`**: No Gate 1–4 correctness/concurrency defects; only minor documentation, comment, or optional follow-up test notes → address or disclose under `已知未覆盖场景 / 局限性` and proceed.
   - **`FIX_BEFORE_PR`**: Any defect in Gates 1–4 (or untestable stateful code / missing mandatory triad test in Gate 5) → **MUST** fix the defect, add a `Red → Green` Gate C regression test, and re-run the cold diff review on the updated diff before pushing/opening the PR.

---

## 3. Copy-Paste Cold-Diff Reviewer Prompt

```text
You are an independent read-only Cold-Diff Software Reviewer auditing an OPD2515 PR right before submission.
You have ZERO prior investigation context—judge ONLY from `git diff <base>..HEAD` and the full surrounding functions of the touched files.
Do NOT edit any files. Audit the diff against all 5 mandatory gates from `.agents/skills/opd2515-pr-review/SKILL.md`:

1. Gate 1 (Time-Window & Polling Semantics):
   - Does any window/rate/fault detector confuse wall-clock elapsed time (`nowMs - firstMs`) with event span (`lastMs - firstMs`) so polling alone escalates a stopped burst?
   - Are unsigned subtractions guarded (`now >= ts`, `last >= first`) and stale entries expired (`now - last > maxGap`)?
   - Do tests cover the mandatory triad: pre-burst silence, immediately after burst, AND post-burst silence advancing past MinSpan with zero new events?

2. Gate 2 (Container / Queue Invariants & Cross-Path Handoff):
   - If a fixed slot pool/array/map is used, does per-key FIFO survive slot reuse (monotonic `seq`, not lowest-index or ms-only timestamp)?
   - On cross-queue / cross-path handoff, is there an ordered drain/handoff barrier preventing newer packets from overtaking older queued frames without violating lock order?
   - Is new non-trivial stateful logic extracted to a zero-kernel-dependency header and tested in Gate C (not stranded inline in monolithic `.cpp`)?

3. Gate 3 (Lifecycle Path Symmetry):
   - Build a 4-column matrix (Cold create/start, Warm restart `created && !started`, Error recovery, Stop/sleep quiesce) for every touched lifecycle path.
   - Are FW/HW params (including post-VDEV_UP / post-start params) and software state resets symmetric across cold start, warm restart, and recovery?

4. Gate 4 (Shutdown Barrier vs. Concurrent Entry Gate, L-20):
   - List the EXACT flag(s) checked by every concurrent TX/RX/IRQ/IOCTL/timer entry point.
   - Does stop/recover/sleep/teardown clear that exact entry gate BEFORE draining queues, deleting HW peers/resources, or sleeping on FW?
   - Are pending async/peer-create queues purged, and do lockless fast-path callers re-check the gate under lock at enqueue sites?

5. Gate 5 (Verification Scope & Lifecycle Re-test):
   - Are new stateful behaviors directly unit-tested against production headers (Red -> Green)?
   - If lifecycle paths changed, are warm restart (`stop -> start`) and concurrent traffic during quiesce tested—or flagged as required disclosures under `已知未覆盖场景 / 局限性`?

Output EXACTLY one verdict:
- PASS
- PASS_WITH_NOTES (no Gate 1-4 defects; minor doc/disclosure notes only)
- FIX_BEFORE_PR (any Gate 1-4 defect or missing mandatory Gate 5 test coverage; must fix + add Red->Green test before PR)

Followed by:
1) A concise 4-column lifecycle symmetry matrix (if lifecycle paths were touched, else `N/A`),
2) A numbered list of findings grouped by Gate [G1..G5] with exact `file:line` references and concrete failure scenarios.
```
