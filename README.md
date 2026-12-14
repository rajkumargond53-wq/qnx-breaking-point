# Breaking Point: IPC Latency Gate for QNX 8.0

[![Latency Gate](https://github.com/rajkumargond53-wq/qnx-breaking-point/actions/workflows/latency-gate.yml/badge.svg)](https://github.com/rajkumargond53-wq/qnx-breaking-point/actions/workflows/latency-gate.yml)

This experiment tests the same 2 ms service built with five IPC designs: POSIX semaphore, PI mutex + condvar, QNX message passing with `_NTO_CHF_FIXED_PRIORITY`, plain QNX message passing, and `lock`. In the `lock` design, the server holds a PI mutex while doing its 2 ms work and the client blocks on that mutex. It runs under injected CPU load. A host script compares latency against a deadline and returns a CI exit code of 0 or 1.

## Result

The fine runs measured on QEMU used 3 runs x 100 iterations in inject trigger mode at 10 loads: 0, 2, 4, 6, 8, 10, 12, 16, 20, and 50 ms.

The p95 table printed by `python3 qnx_gate.py fine_inject1.csv fine_inject2.csv fine_inject3.csv --deadline-ms 10` was:

| Design | 0 ms | 2 ms | 4 ms | 6 ms | 8 ms | 10 ms | 20 ms | 50 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| sem | 2.283 | 4.705 | 6.842 | 9.680 | 10.931 | 13.027 | 23.246 | 58.393 |
| cv | 2.363 | 4.596 | 6.765 | 8.912 | 10.911 | 12.931 | 23.124 | 58.657 |
| msg_fixed | 2.222 | 4.459 | 6.771 | 8.916 | 10.853 | 12.933 | 23.211 | 57.116 |
| msg | 2.135 | 2.111 | 2.129 | 2.124 | 2.172 | 2.137 | 2.155 | 2.145 |
| lock | 2.154 | 2.139 | 2.157 | 2.147 | 2.171 | 2.165 | 2.183 | 2.151 |

Breaking load:

```text
sem: first FAIL at 8 ms (PASS at 6 ms)
cv: first FAIL at 8 ms (PASS at 6 ms)
msg_fixed: first FAIL at 8 ms (PASS at 6 ms)
msg: no FAIL up to 50 ms
lock: no FAIL up to 50 ms
```

`inversion_hits` counts the iterations in which the load thread started running before the client received the reply. At loads 2 ms and above, inversion_hits were 300 of 300 for sem, cv, and msg_fixed, 0 for msg, and 0 for lock. At load 0, inversion_hits are not meaningful and are reported as n/a.

For comparison, the first run used only loads 0, 5, 20, and 50 ms and the four designs without `lock`; `python3 qnx_gate.py inject1.csv inject2.csv inject3.csv --deadline-ms 10` found first failure at 20 ms for sem, cv, and msg_fixed and no failure through 50 ms for msg.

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
python3 qnx_gate.py FILES --deadline-ms N [--stat p95|median|max] [--design all|sem|cv|msg_fixed|msg|lock] [--html report.html]
```

The script exits with code 1 if a selected design fails; otherwise it exits with code 0.

## Use it in your own project

```mermaid
flowchart LR
    A[Your QNX 8.0 experiment] --> B[CSV rows]
    B --> C[qnx_gate.py --deadline-ms N]
    C --> D[exit code 0 PASS or 1 FAIL]
    D --> E[CI step]
```

The CSV header is `mode,load_ms,iter,latency_us,load_ran_before_reply`.

- `mode`: design name.
- `load_ms`: tested CPU-load duration.
- `iter`: iteration number.
- `latency_us`: request/response latency in microseconds.
- `load_ran_before_reply`: 1 if the load thread started before the reply, otherwise 0.

```sh
python3 qnx_gate.py file1.csv file2.csv --deadline-ms 10 --stat p95
python3 qnx_gate.py file1.csv --deadline-ms 10 --design sem
python3 qnx_gate.py file1.csv --deadline-ms 10 --stat median --design all --html report.html
```

The included `.github/workflows/latency-gate.yml` shows how this repo uses the gate in CI: lock and msg pass at 10 ms, while sem is expected to fail.

The gate only judges the numbers in the CSV; it does not run QNX by itself.

## Honest Limits

- Measured on QEMU TCG, not real hardware.
- The inject trigger is a deliberately constructed worst case.
- Max values are unreliable because of emulator stalls; use median and p95.
- The fine run tested only loads 0, 2, 4, 6, 8, 10, 12, 16, 20, and 50 ms. "first FAIL at 8 ms" means the first observed failure is between 6 and 8 ms and is not resolved finer than the tested loads.
- The first 4-load run tested only loads 0, 5, 20, and 50 ms.
- Lock conclusions are based on inject mode only.
- In timer mode, the lock design has a possible race: the load thread can start before the server takes the mutex, so priority inheritance is not active yet. Timer-mode lock numbers are not summarized here.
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
- `fine_inject1.csv`
- `fine_inject2.csv`
- `fine_inject3.csv`
- `fine_timer1.csv`
- `fine_timer2.csv`
- `fine_timer3.csv`
- `report_fine.html`

The sample CSVs `inject1.csv`, `inject2.csv`, `inject3.csv`, `timer1.csv`, `timer2.csv`, and `timer3.csv` are included.

License: MIT.
