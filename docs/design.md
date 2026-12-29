# Design

This document walks through the code in the order data flows through it.

## 1. Recording (`src/shim/shim.cpp`)

`lock-whatif record` starts the program with `LD_PRELOAD` pointing at the shim. The shim defines
`pthread_mutex_lock` and its relatives, so calls from the program and from libstdc++ reach it first;
`std::mutex` and `std::condition_variable` are thin wrappers over these functions.

**Lock.** The hook first tries `trylock`. If that works, it writes one event stamped after the
acquisition. If the lock is busy, it writes an event, blocks in the real function, and writes another.
So a contended acquisition is told apart from a free one without extra cost for the free one.

**Unlock.** The timestamp is taken before the real unlock. If the call then takes over 200 ns, a
second event marks the end: the release probably entered the kernel to wake somebody.

**Buffers.** Each thread owns a buffer of 65,536 events and writes it to its own file. It does so
when the buffer is three quarters full *and* it holds no lock, so the write does not stretch a
critical section. The time of the write is itself recorded and removed later.
There is no shared queue and no background thread.

**Clock.** `rdtscp` when the kernel uses the TSC as its clock source, `CLOCK_MONOTONIC` otherwise.
Two calibration pairs convert ticks to nanoseconds.

**Checkpoints.** At most every 0.5 ms, outside critical sections, a thread notes its CPU time and
its run-queue delay from `/proc/thread-self/schedstat`.

Details that are easy to get wrong:

- `dlsym(RTLD_NEXT, "pthread_cond_wait")` can return the obsolete 2.2.5 version on x86-64, whose
  condition variable has a different layout. The shim asks for `GLIBC_2.3.2` first.
- `backtrace()` allocates on its first call, so it is called once at start-up.
- A forked child shares the parent's file descriptors. It stops recording.
- `_exit` skips destructors, so it is wrapped too.
- At exit, other threads may still be recording. `finish_process` clears a flag and then waits for
  any thread that is recycling its buffer; that thread checks the flag after announcing itself, so one
  of the two always sees the other.

## 2. From events to work (`src/analyzer/trace.cpp`)

Each thread becomes a list of operations: compute, delay, lock, unlock, wait, signal, create,
join, barrier. Recorded waiting is dropped, because the simulator produces its own.

The time between two events is not always work. For the window between two checkpoints the analyzer
knows wall time, CPU time and run-queue delay. What is missing from CPU time was either pre-emption,
which is dropped because the simulator has its own scheduler, or sleep and I/O, which becomes a delay.
It is assigned to the longest gaps in the window. The total is reported as time without
a recorded cause.

**Condition variables.** Each wait is matched to the earliest signal in its interval that has not
woken anyone yet. In the replay the wait ends when that signal has happened. If it has happened
before the wait begins, the wait is skipped: the condition already holds.

**Costs.** Four numbers describe the machine: a futex call that returns at once, a wake-up call that
finds nobody, one that wakes somebody, and the distribution of wake-up latency. They are measured
before each recording, and replaced by values from the trace when it has at least 50 samples.

## 3. Replay (`src/analyzer/simulator.cpp`)

A priority queue of events in simulated time, a number of cores, and a first-in-first-out run queue with 3 ms
slices. A thread runs until it needs CPU time or blocks.

Locks follow `__lll_lock_wait` in glibc:

- A release makes the lock free. It is not handed to a waiter.
- `maybe_waiters` is the difference between 1 and 2 in the futex word. The fast path clears it.
- A thread that finds the lock busy sets it, then asks the kernel to sleep, which only happens if the
  word has not changed by then.

A `trylock` that succeeded in the recording may find its lock busy in the replay. If the thread holds
nothing else it waits. Otherwise it carries on as if it had the lock, because waiting could deadlock
where the real program would have backed off. This understates contention slightly.

Wake-up latencies are drawn with a seeded generator, so a result can be repeated. Predictions use the
median over several seeds, and the same seed for both sides of a comparison.

## 4. Changing a lock (`src/analyzer/whatif.cpp`)

A change edits the operation lists and nothing else.

- `shorten`: scale work between lock and unlock.
- `move-out`: the same, and add what was cut after the unlock.
- `split`: give each critical section one of N new locks at random; a recursive acquisition stays on
  the lock its thread already holds.

The simulator knows nothing about changes, which keeps both easy to test.

## 5. Naming (`src/analyzer/symbols.cpp`)

A lock inside a global variable gets the variable's name from the ELF symbol table. Any other lock is
named after the function that takes it most often. The stack is walked past library code and wrappers
such as `MutexLock`. Locks with the same name form one group, so 16 shards count as one lock.

## Questions worth asking

*Why not measure, like Coz?* Coz inserts delays while the program runs, so it needs no model of
the lock, but each answer needs many runs of the program. A replay needs one recording and can answer
"split 16 ways", which is not a delay of any kind. Its price is the model.

*Why simulate the scheduler?* Removing contention lets more threads run at once. On 4 cores the 5th
gains nothing, and predictions without a core limit promise too much.

*When is the answer wrong?* When the change alters what the program does (a different hit rate, a hot
shard), when synchronization is invisible, and when critical sections are so short that cache
effects dominate.
