# RUNLOG

All numbers below are **real runs of the provided harness** (`run.py`) on this
machine, 30 s / 1500 frames each. Overhead is `score.py`'s own figure.

Profiles: **A** = loss 2%, delay 10–40 ms, dup 0.5% · **B** = loss 5%, delay
20–80 ms, dup 1%.

---

## 1. Baseline

| profile | delay_ms | miss % | overhead | result |
|---|---|---|---|---|
| A | 40 | ≈ loss rate | 1.03× | **INVALID** |

Forwards each frame once. Every dropped packet is a miss. Confirms the starting
point: miss rate = network loss rate.

## 2. ARQ rejected on arithmetic (never coded)

A NACK crosses the relay and the resend crosses back: up to **160 ms on B**, and
either leg can be dropped. That forces `delay_ms ≈ 180+`. **delay_ms is the
score**, so ARQ spends the scored resource to protect the capped one. Feedback
lane is never used — `feedback 0B` in every run below.

## 3. 2-D FEC, 4×4 block, column-major — **FAILED**

| profile | delay_ms | miss % | overhead | result |
|---|---|---|---|---|
| A | 60 | 1.73% | 1.54× | **INVALID** |
| A | 70 | 1.60% | 1.54× | INVALID |
| A | 80 | 1.60% | 1.54× | INVALID |
| A | 90 | 1.47% | 1.54× | INVALID |
| A | 100 | 1.40% | 1.54× | INVALID |

Row + column XOR parity over a 4×4 grid; each frame on two lines, iterative
peeling. Overhead landed exactly as designed (1.54×). **Misses did not.**

**The diagnostic that mattered:** raising delay 60 → 100 ms barely moved the miss
rate (1.73% → 1.40%). If frames were arriving *late*, more delay would fix them.
It didn't — so the failure was structural, not timing.

Instrumented the receiver with packet counters:

```
media=1478  row=364  col=364  recovered=92  emitted=1500
```

**Every frame reached the player** (`emitted=1500`) and peeling *was* working
(`recovered=92`). So nothing was lost and nothing was broken — the recovered
frames simply arrived **after their deadline**.

Cause: a 4×4 block's parity is only sent after the block's **16th** frame, i.e.
16 × 20 ms = **320 ms** after the block opens. Against a 60 ms deadline, parity
is hopelessly late. The 2-D structure was optimising the wrong thing: **parity
latency, not parity strength, was the binding constraint.**

*(A miss-position histogram was tried first and was misleading — misses were
spread evenly across block positions, which looked like it exonerated block
latency. It doesn't: every frame in a block waits for the same late parity, so
the whole block degrades uniformly. The counters settled it.)*

## 4. 3×3 block — first VALID, but slow

| profile | delay_ms | miss % | overhead | result |
|---|---|---|---|---|
| A | 60 | 1.80% | 1.72× | INVALID |
| A | 80 | 1.20% | 1.72× | INVALID |
| A | 100 | 1.20% | 1.72× | INVALID |
| A | 120 | 1.00% | 1.72× | **VALID** |

Block span 9 × 20 = 180 ms. Misses now **fall as delay rises** — the signature
that confirms the block-latency diagnosis. Valid, but 120 ms and sitting exactly
on the 1% cap.

## 5. Group of 3, row parity only — **CHOSEN**

| profile | delay_ms | miss % | overhead | result |
|---|---|---|---|---|
| A | 60 | 0.93% | 1.38× | **VALID** |
| A | 70 | 0.53% | 1.38× | VALID |
| A | 80 | 0.13% | 1.38× | VALID |
| A | 90 | 0.13% | 1.38× | VALID |
| B | 100 | 1.53% | 1.38× | INVALID |
| B | 110 | 1.07% | 1.38× | INVALID |
| B | 120 | **0.67%** | **1.38×** | **VALID** |
| B | 130 | 0.67% | 1.38× | VALID |

One XOR parity per 3 consecutive frames, emitted **60 ms** after the group opens
instead of 320 ms. Misses collapse (1.73% → 0.13% on A) *and* overhead drops to
1.38×. Strictly better than the 2-D scheme on both axes.

**Seed stability at A/60** (the cap-adjacent case):

| seed | miss % | result |
|---|---|---|
| 1 | 0.93% | VALID |
| 2 | 0.60% | VALID |
| 3 | 0.73% | VALID |
| 4 | 0.47% | VALID |

Seed 1 was the unlucky draw; real margin exists.

---

## Overhead accounting

`score.py`: `raw = 160 × n_frames`; the relay counts **every byte, both
directions, including packets it later drops**.

| component | arithmetic | cost |
|---|---|---|
| media | 165 B / 160 B | 1.031× |
| parity | 165 B / (3 × 160 B) | 0.344× |
| feedback | never transmitted | 0.000× |
| **total** | | **1.38×** — measured, cap 2.00× |

The 5-byte header makes media alone 1.031×, so "send everything twice" = 2.06×
and is **invalid before any parity exists**. Two failed configs confirmed this
empirically: R=3/C=1 measured **2.41×**, and a variant measured **2.06×** — both
INVALID on bandwidth despite excellent miss rates (0.00–0.07%).

## Why delay_ms = 120

`delay_ms` must clear the relay's worst-case one-way transit **plus** the wait
for the repairing parity. A's `delay_max` is 40 ms → valid from 60. B's is 80 ms
→ needs 120. Grading uses unseen profiles, so **120** is the submission: 60 would
score better but scores *nothing* if the grading profile has B-like jitter.

## What breaks it

Any profile whose one-way delay exceeds 120 ms (unrecoverable by design — no
scheme beats transit time). Two losses inside one 3-frame group: a single XOR
line recovers exactly one erasure. Sustained loss much above ~8%, where
double-losses per group stop being rare.
