# lock-whatif

[![CI](https://github.com/Hellblazer704/lock-whatif/actions/workflows/ci.yml/badge.svg)](https://github.com/Hellblazer704/lock-whatif/actions/workflows/ci.yml)

**How much faster would the whole program get if this one lock were fixed?**

`lock-whatif` records the locking of an unmodified Linux program, then replays the recording with
one lock changed: held for less time, or split into several. You get a predicted speedup of the
program for each lock, before you touch the code.

![Predicted against measured speedup for 90 random programs, simulated and estimated on paper](docs/img/validation.svg)

```sh
curl -L https://github.com/Hellblazer704/lock-whatif/releases/download/v0.1.1/lock-whatif-0.1.1-linux-x86_64.tar.gz | tar xz
```

The binaries need x86-64 Linux with glibc 2.35 or newer. To build from source (C++20 compiler, CMake):

```sh
git clone https://github.com/Hellblazer704/lock-whatif && cd lock-whatif
cmake -S . -B build && cmake --build build -j && sudo cmake --install build
```

## The problem

Threads that do not scale usually wait on locks, so the usual tools list locks by how long threads
waited for them. That is not the question you have. A lock can collect a lot of waiting in threads
that nothing depends on, while the lock that holds up the result is further down the list:

```
$ lock-whatif record -- ./lwi-workloads decoy before
$ lock-whatif report
Replay without changes: 631.7 ms, recorded: 635.6 ms (-0.6%)

                                                                       predicted program speedup if
  #  lock                                             waited    busy   1/2 out  split 8  all out
  1  stats_lock                                     777.9 ms    0.9%     1.00x    0.99x    0.98x
  2  index_lock                                     531.4 ms   93.5%     1.73x    1.77x    1.83x

Moving work out of #2 (index_lock) helps most, although threads wait longer for #1.
```

This program ships with the tool and was built to have that shape. Here, removing all contention on
the most awaited lock makes the program slightly slower, because the freed threads compete for cores.

## Why it matters

Splitting a lock or shrinking a critical section is risky work that is easy to get wrong. A
prediction tells you which lock is worth it, and whether any is.

## What is interesting in here

- **It replays instead of counting.** Every thread becomes a list of work, lock operations and
  signals with all waiting removed. A discrete-event simulator with a limited number of cores
  works the waiting out again, so effects such as a second lock becoming the bottleneck show up.
- **It models glibc's mutex, not an ideal one.** A free lock goes to whoever runs first, sleepers
  take about 10 µs to come back, and a thread that barges in erases the "somebody is waiting" mark.
  Without that last detail the replay ran up to twice as fast as the real program.
  [The write-up](docs/write-up.md) tells how that was found.
- **It beats arithmetic, and shows by how much.** `predict` prints the estimate on paper next to its own.
- **It checks itself.** Each report first replays the program unchanged and compares it with the
  recording. `lock-whatif validate` makes real changes on your machine and prints the errors.
- **The recorder takes no locks and allocates nothing in its hooks**, and needs no root,
  no kernel module and no `perf` access, so it works in ordinary containers.

## Architecture

```mermaid
flowchart LR
  P[your program] -->|pthread calls| S[preloaded shim]
  S -->|one buffer and file per thread| T[(trace directory)]
  T --> B[build per-thread work lists<br/>match signals to waits]
  B --> R[replay unchanged]
  B --> C[change one lock] --> R2[replay]
  R --> O[speedup]
  R2 --> O
```

| Part | Where |
|---|---|
| Preload shim | `src/shim/shim.cpp` |
| Trace reader, cost model | `src/analyzer/trace.cpp` |
| Simulator | `src/analyzer/simulator.cpp` |
| Lock changes, prediction | `src/analyzer/whatif.cpp` |
| Lock names from ELF symbols and stacks | `src/analyzer/symbols.cpp` |

C++20, CMake, no dependencies at build time. `addr2line` (binutils) is used at run time to name
locks that are not global variables. [docs/design.md](docs/design.md) explains each part.

## Usage

```sh
lock-whatif record -- ./server --threads 8     # writes lock-whatif.lwtrace/
lock-whatif report                             # rank the locks
lock-whatif report --html timeline.html        # and draw what the threads do
lock-whatif predict --split 2=16               # lock #2 as 16 locks
lock-whatif predict --move-out Cache::get=80%  # 80% of the work done after unlocking
lock-whatif predict --shorten 1=50% --cores 16 # half the work gone, on 16 cores
```

Columns of the report: `waited` is total time threads waited; `busy` is how often the lock was
taken already when a thread wanted it; `1/2 out` and `all out` move half or all of the work under the lock to after the
unlock; `split 8` makes 8 locks of it.

If the main thread sleeps for a fixed time while others work, as many benchmarks do, use
`--metric workers`. Compile with `-g` to see function names and lines for locks inside objects.

| Variable for `record` | Meaning |
|---|---|
| `LOCK_WHATIF_MAX_MB` | stop writing after this many MB (default 4096); lost events are counted and reported |
| `LOCK_WHATIF_STACKS=0` | do not capture call stacks |

![Timeline of the program above, as recorded and with half the work moved out](docs/img/timeline.png)

## Tests

```sh
cmake -S . -B build -DLOCK_WHATIF_TSAN_TEST=ON && cmake --build build -j
ctest --test-dir build --output-on-failure
```

Unit tests give the simulator programs whose timing can be worked out by hand. Shim tests run real
programs with and without recording and require identical output and exit status, across buffer
overflow, `fork`, timeouts, error-checking mutexes and exit with threads still running. The shim
is also run under ThreadSanitizer, the analyzer under ASan and UBSan.

## Results

Each number compares a predicted speedup with the one measured after really making the change. All
machines are 4-core virtual machines. Raw output is in [docs/results](docs/results).

### Programs the model had never seen

90 programs were generated from fixed seeds, with random numbers of threads and locks, hold times, gaps
and fixes. The model was not changed after the first of them ran, and every seed is listed. "On paper"
is the estimate one can make without a simulator: the largest of CPU time divided by cores, the time
the busiest lock is held, and the longest thread. (Xeon 2.60 GHz, median of 3 runs per version.)

| Programs | | Mean error | Median | Worst |
|---|---|---:|---:|---:|
| all 90 | simulated | 5.0% | 2.0% | 26.5% |
| | on paper | 14.8% | 10.3% | 61.3% |
| 49 where the fix changed the run time by 10% or more | simulated | **7.8%** | 4.2% | 26.5% |
| | on paper | 25.7% | 21.7% | 61.3% |

The estimate on paper misses that handing over a lock takes time, so it usually sees too little gain.
The simulator errs the other way: 9 of its 10 largest errors are too optimistic.

A separate check of 60 of these seeds on another 4-core Xeon machine found mean errors of 5.6% and
5.1%, and a worst case of 34.9%. To repeat it, or to try new seeds, run
`python3 bench/random_programs.py build/bin 1 30`.

### LevelDB

One cache shard changed to the released 16, `bench/leveldb/run.sh build/bin`, median of 7 runs. The
measured gain itself depends a lot on the machine:

| Threads | Xeon 2.10 GHz: predicted, measured | Error | Xeon 2.60 GHz: predicted, measured | Error |
|---:|---:|---:|---:|---:|
| 2 | 1.33x, 1.73x | -23.3% | 1.39x, 1.30x | +6.9% |
| 4 | 1.63x, 1.53x | +6.3% | 1.49x, 1.47x | +1.2% |
| 8 | 1.55x, 1.55x | +0.0% | 1.44x, 1.48x | -3.0% |

The separate check found -10.3%, +4.6% and +24.7%. So expect errors of up to about 25% here, at any number
of threads; the closest matches are partly luck. LevelDB holds this lock for about 0.2 µs.

### Small programs

`lock-whatif validate --runs 7`. These eight were used while the model was being developed, so they
say little about new programs, but you can run them on your machine in about a minute.

| Program | Change | Xeon 2.10 GHz | Xeon 2.60 GHz | EPYC 7763 |
|---|---|---:|---:|---:|
| cache | split 16 ways | +9.5% | -5.8% | +0.5% |
| logger | format outside the lock | -3.7% | -7.8% | -13.8% |
| queue (condition variables) | parse outside the lock | -3.0% | -7.7% | -23.4% |
| bank | one lock per account | +12.3% | +2.8% | -2.2% |
| phases (barrier) | 80% less work held | +2.9% | -2.0% | +2.3% |
| decoy | index outside the lock | +0.6% | -3.3% | -0.6% |
| stripes, 0.3 µs sections | split 8 ways | **+34.7%** | **+40.4%** | +10.9% |
| blocking | sleep outside the lock | -0.5% | -0.9% | -0.3% |
| mean error | | 8.4% | 8.8% | 6.7% |

The EPYC column is a GitHub Actions runner with 3 runs per version. `stripes` can be far worse than shown:
the separate check predicted 1.68x where nothing was gained (1.01x), an error of 67%.

### Cost of recording

Recording slows a single thread down like this (Xeon 2.10 GHz):

| Lock operations per second | Slowdown |
|---:|---:|
| 13 thousand | none measurable |
| 69 thousand | 1.7% |
| 334 thousand | 2.7% |
| 1.3 million | 13% |
| nothing but locking | 16x |

## Trade-offs

- **Recording every operation** instead of sampling costs time and disk (24 bytes per event), but a
  replay needs the full order of events.
- **Matching each wait to the signal that ended it** makes replays deterministic and free of lost
  wake-ups. In return a consumer that never had to wait is not known to depend on its producer.
- **Reporting a stuck replay** instead of guessing. If the change allows an order of locks that
  deadlocks, there is no prediction.

## Known limitations

- **Critical sections under about 1 µs are predicted badly**, as `stripes` and LevelDB show. Recording
  itself makes such locks collide more, and the cost of moving cache lines between cores is not
  modelled. The report warns about these locks.
- **Large errors are mostly too optimistic**, by 20% and more when a lock is nearly always busy and there
  are more threads than cores. The cause has not been found.
- `split` assumes that requests spread evenly. A hot key will do worse.
- A lock used with a condition variable cannot be split in a prediction.
- The program must be dynamically linked against glibc and must exit normally.
- 4 cores is all that was available for testing. `--cores` beyond that is untested against reality.
- Linux on x86-64 is tested. Other 64-bit architectures may work but have not been tried.

## Related tools

[Coz](https://github.com/plasma-umass/coz) answers the wider question of which *line* to speed up, by
slowing down everything else in live experiments. [BCOZ](https://www.usenix.org/system/files/osdi24-ahn.pdf)
extends that idea to blocked time with a modified kernel. Critical lock analysis
([Chen and Stenström, 2012](https://doi.org/10.1109/SC.2012.40)) ranks locks by their share of the
critical path. [lockspy](https://github.com/PragyaUniverse/lockspy) and
[ThreadLens](https://github.com/vedantharne24-bot/ThreadLens) use a preloaded library too, to find
deadlocks and contention. Use those if you want to find a deadlock or optimize code
outside locks.

## Future work

Reader-writer conversion as a what-if, uneven splits based on real keys, a cost for cache line
transfers, and semaphores.

MIT license.
