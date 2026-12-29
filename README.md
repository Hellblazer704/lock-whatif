# lock-whatif

[![CI](https://github.com/Hellblazer704/lock-whatif/actions/workflows/ci.yml/badge.svg)](https://github.com/Hellblazer704/lock-whatif/actions/workflows/ci.yml)

**How much faster would the whole program get if this one lock were fixed?**

`lock-whatif` records the locking of an unmodified Linux program, then replays the recording with
one lock changed: held for less time, or split into several. You get a predicted speedup of the
program for each lock, before you touch the code.

![Predicted and measured speedups for eleven cases](docs/img/validation.svg)

```sh
curl -L https://github.com/Hellblazer704/lock-whatif/releases/download/v0.1.0/lock-whatif-0.1.0-linux-x86_64.tar.gz | tar xz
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

Measured on 29 December 2026 on a 4-core KVM virtual machine (Intel Xeon 2.10 GHz, Linux 6.18,
glibc 2.39, GCC 13.3), median of 7 runs of each version, predictions the median of 3 recordings
with 5 replay seeds each. Reproduce with `lock-whatif validate --runs 7` and
`bench/leveldb/run.sh build/bin`.

| Program | Change | Predicted | Measured | Error |
|---|---|---:|---:|---:|
| cache | split 16 ways | 5.10x | 4.65x | +9.5% |
| logger | format outside the lock | 4.89x | 5.08x | -3.7% |
| queue (condition variables) | parse outside the lock | 3.51x | 3.62x | -3.0% |
| bank | one lock per account | 5.28x | 4.70x | +12.3% |
| phases (barrier) | 80% less work held | 1.43x | 1.39x | +2.9% |
| decoy | index outside the lock | 1.95x | 1.94x | +0.6% |
| stripes, 0.3 µs sections | split 8 ways | 1.53x | 1.13x | **+34.7%** |
| blocking | sleep outside the lock | 2.07x | 2.08x | -0.5% |
| LevelDB, 2 threads | 16 cache shards instead of 1 | 1.33x | 1.73x | -23.3% |
| LevelDB, 4 threads | same | 1.63x | 1.53x | +6.3% |
| LevelDB, 8 threads | same | 1.55x | 1.55x | +0.0% |

Small programs: mean error 8.4%, worst 34.7%. LevelDB: mean 9.9%, worst 23.3%.

The eight small programs were used while the model was being developed, so they say little about
new programs. The 4-thread LevelDB case was also looked at then, the other two were not. Between runs
on this machine a single error moves by several points.

**Another machine.** The same eight programs on a GitHub Actions runner (4 cores of an AMD EPYC 7763, 3
runs) gave a mean error of 6.7% and a worst of 23.4%, this time for `queue`. The table is in
[docs/results/validation-github-runner.txt](docs/results/validation-github-runner.txt). Every CI run
prints a new one.

**Programs the model had never seen.** After the model was finished, 30 programs were generated from
seeds 1 to 30, with random numbers of threads and locks, hold times and gaps, and a random fix. All 30
are listed in [docs/results/random.txt](docs/results/random.txt), and nothing was tuned afterwards.

| | Programs | Mean error | Median | Worst |
|---|---:|---:|---:|---:|
| all | 30 | 4.1% | 1.5% | 25.0% |
| fix changed the run time by 10% or more | 16 | 6.4% | 3.7% | 25.0% |

The two worst (25% and 21.5%) both predict too much from splitting a nearly always busy lock in
a program with more threads than cores. These programs are simple loops from one generator, so real
software will do worse; LevelDB is the better guide there. To repeat it, or to try new seeds, run
`python3 bench/random_programs.py build/bin 1 30`.

Recording slows a single thread down like this:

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

- **Critical sections under about 1 µs are predicted badly**, as `stripes` and LevelDB with 2 threads
  show. Recording itself makes such locks collide more, and the cost of moving cache lines between
  cores is not modelled. The report warns about these locks.
- Only pthread synchronization is visible. Spin locks, atomics, raw futexes (including
  `std::atomic::wait`, `std::counting_semaphore` and OpenMP), Go and Java locks are not. Time lost
  there is replayed unchanged and reported when it is large.
- **Splitting a saturated lock with more threads than cores is overestimated**, by up to 25% in the
  tests above. The cause has not been found.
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
