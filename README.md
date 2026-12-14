# Breaking Point: IPC Latency Gate for QNX 8.0

This experiment tests the same 2 ms service built with four IPC designs: POSIX semaphore, PI mutex + condvar, QNX message passing with `_NTO_CHF_FIXED_PRIORITY`, and plain QNX message passing. It runs under injected CPU load. A host script compares latency against a deadline and returns a CI exit code of 0 or 1.

## Result

Measured on QEMU, with 3 runs x 100 iterations in inject trigger mode:

| Design | median at load 5 / 20 / 50 ms (ms, about) |
| --- | ---: |
| sem | 7.1 / 22.1 / 52.7 |
| cv | 7.1 / 22.1 / 52.7 |
| msg_fixed | 7.1 / 22.1 / 52.7 |
| msg | 2.02 / 2.05 / 2.06 |

At loads 5, 20, and 50 ms, inversion_hits were 300 of 300 for sem, cv, and msg_fixed, and 0 for msg.

`inversion_hits` counts the iterations in which the load thread started running before the client received the reply.

The table printed by `python3 qnx_gate.py inject1.csv inject2.csv inject3.csv --deadline-ms 10` was:

```text
design     0 ms           5 ms           20 ms           50 ms
---------  -------------  -------------  --------------  --------------
sem        2.261 ms PASS  7.998 ms PASS  24.066 ms FAIL  58.700 ms FAIL
cv         2.383 ms PASS  7.994 ms PASS  24.444 ms FAIL  58.124 ms FAIL
msg_fixed  2.325 ms PASS  7.873 ms PASS  23.228 ms FAIL  58.434 ms FAIL
msg        2.084 ms PASS  2.106 ms PASS  2.228 ms PASS   2.147 ms PASS

Breaking load:
sem: first FAIL at 20 ms (PASS at 5 ms)
cv: first FAIL at 20 ms (PASS at 5 ms)
msg_fixed: first FAIL at 20 ms (PASS at 5 ms)
msg: no FAIL up to 50 ms
```

## Tested on

QNX SDP 8.0 Quick Start image (QNX 8.0.0, x86pc) in QEMU TCG with `-smp 1`, on a MacBook Air M1; build in an x86_64 Linux container.

## What It Shows

With a CPU load thread at a priority between the server and the client, the server only inherits the client's priority with plain `MsgSend`/`MsgReceive`/`MsgReply`. The mutex+condvar design that does the work outside the lock and the channel created with `_NTO_CHF_FIXED_PRIORITY` behave like the semaphore.

## Trigger Modes

- `timer`: the load thread is released 1 ms after the request starts. The delay appears in only some iterations, the medians stay near 2 ms, but the p95 reflects the delayed iterations.
- `inject`: the server releases the load in the middle of its 2 ms work, after the first 1 ms. This is the worst-case trigger mode.

## Build and Run

Build with `qcc -Vgcc_ntox86_64 -Wall -Wextra -O2` inside the QNX SDP 8.0 container. The Makefile contains the build command.

Run the experiment on the QNX 8.0 Quick Start image in QEMU with `-smp 1`:

```sh
latency_experiment timer|inject > file.csv
```

Analyze pooled raw rows on the host:

```sh
python3 qnx_gate.py FILES --deadline-ms N [--stat p95|median|max] [--design all|sem|cv|msg_fixed|msg] [--html report.html]
```

The script exits with code 1 if a selected design fails; otherwise it exits with code 0.

## Honest Limits

- Measured on QEMU TCG, not real hardware.
- The inject trigger is a deliberately constructed worst case.
- Max values are unreliable because of emulator stalls; use median and p95.
- Only loads 0, 5, 20, and 50 ms were tested, so "first FAIL at 20 ms" means the first observed failure is between 5 and 20 ms.
- The semaphore is used as a plain signal, not as a mutex.
- Inversion counts at load 0 are meaningless and are shown as n/a.
- There is no AI-based analysis component.

## Files

- `latency_experiment.c`
- `Makefile`
- `qnx_gate.py`
- `README.md`
- `LICENSE`
- `inject1.csv`
- `inject2.csv`
- `inject3.csv`
- `timer1.csv`
- `timer2.csv`
- `timer3.csv`
- `report.html`

The sample CSVs `inject1.csv`, `inject2.csv`, `inject3.csv`, `timer1.csv`, `timer2.csv`, and `timer3.csv` are included.

License: MIT.
