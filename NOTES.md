# NOTES

The sender forwards every frame immediately and, after every 3 frames, sends one
XOR parity packet covering that group (measured overhead **1.38×**, cap 2.00×).

The receiver never buffers: it ships each frame to the player the instant it
arrives, because the player scores *first arrival vs. deadline* and holding a
frame can only ever make it later.

A single loss in a group is reconstructed by XOR-ing the parity with the two
survivors: zero added latency, no round trip. I use no retransmission, because a
NACK plus resend crosses the hostile relay twice (up to 160 ms on profile B) and
either leg can be dropped, forcing a far higher delay_ms — and delay_ms is the
score; the feedback lane is never transmitted on (`feedback 0B` in every run).

I first built 2-D row+column parity over a 4×4 block; it was **worse** and taught
me the real constraint: its parity only ships after the block's 16th frame, i.e.
320 ms after the block opens, so repairs landed long after their deadlines
(instrumentation showed `emitted=1500, recovered=92` — nothing lost, everything
late). Shrinking to a 3-frame group drops parity latency to 60 ms and cut misses
from 1.73% to 0.13% on profile A while *also* cutting overhead.

**Grade at `--delay_ms 120`**: profile A is valid from 60 ms (0.93%, and
0.47–0.73% across seeds 2–4), but profile B needs 120 ms (0.67%) because its
one-way delay reaches 80 ms.

What breaks it: any profile whose one-way delay exceeds 120 ms, and two losses
inside the same 3-frame group, since one XOR line recovers exactly one erasure.
