# The lock that was twice as slow as it should have been

lock-whatif answers one question: if this lock were fixed, how much faster would the program get? It works
by replay: record every lock operation, throw away the waiting, and let a simulator work the
waiting out again. Change one lock in the simulation, and the difference is the prediction. This article is
about what the simulator got wrong at first, and how far off it still is.

The first version handled some programs well. For others even the *unchanged* replay was wrong. A program that
locks one shared cache from four threads took 817 ms. The replay said 594 ms. Another, which moves
money between accounts under one lock, took 665 ms, and the replay said 288 ms.

The replay times in the next two sections were noted during development: single recordings on one 4-core
virtual machine, whose raw traces were not kept. The state before the fixes is commit `32d2af8`, so the
effect can be reproduced, though not to the millisecond. Everything from "Programs nobody tuned for"
onwards has its raw output in [docs/results](results).

## Something costs 10 microseconds

The critical section in the cache program lasts 4 µs, but on average the lock changed hands only
every 14 µs. The gap is the handoff: the releasing thread asks the kernel to wake a waiter, and the
waiter is not running until about 11 µs later. On this virtual machine the system call that does the
waking takes 7 to 8 µs of the releasing thread's time as well.

The first version already modelled that. It drew its wake-up times from the recording: the time from a release
to the moment the next waiter had the lock. But many of these samples were tiny, some under a
microsecond. Nothing wakes that fast. They came from waiters that had been woken by an *earlier*
release, found the lock taken again, and happened to be awake when it was released the next time.

Counting only releases by threads that had themselves been woken brought the cache program from 594
to 777 ms. For the bank it did little. So the recorder now also measures wake-ups before
each recording, and samples below the fastest of those are dropped.

## A lock that forgets who is waiting

A third program, a logger, was still 24% too fast, and the reason was a wrong idea of what a mutex does.
The simulator assumed that when a lock with sleepers is released, one of them is woken. glibc's default
mutex does not quite do that. Its state is a single number: 0 is free, 1 is locked, 2 is locked and
somebody may be asleep. A release calls the kernel only if it sees 2.

Now let a thread release the lock and wake a sleeper. While the sleeper is on its way, another
running thread takes the lock. That thread finds a 0 and writes a 1. The other sleepers are still
there, but the number no longer says so. When this thread releases the lock, it wakes nobody.

That is correct, because the first sleeper is still coming, and will write a 2 when it arrives. But it
means that only one sleeper is on its way at any time. The simulator woke a new one at every release,
so it kept several on their way, and one of them was always close by to take over. It simulated a
lock that is much better under load than the real one.

With this rule in the simulator, the logger's replay went from 565 to 719 ms, against 745 ms recorded.
Together with the measured minimum, the bank went from 320 to 674 ms, against 665 ms.

| Unchanged replay | first version | filtered wake-ups | with glibc's rule | both, plus the measured minimum | recorded |
|---|---:|---:|---:|---:|---:|
| cache | 594 ms | 777 ms | 877 ms | 925 ms | 817 ms |
| logger | 511 ms | 565 ms | 719 ms | 730 ms | 745 ms |
| bank | 288 ms | 320 ms | 333 ms | 674 ms | 665 ms |

The cache got worse in the last steps, and the steps were kept anyway. They describe what the kernel
and glibc do, and tuning until every row looked good would have fitted the model to three programs.

## What did not work

**Recording changes what it records.** The first recorder took a CPU time reading, which is two system
calls, right after taking a lock, while holding it. For most programs that is invisible. For one with
0.3 µs critical sections it nearly doubled the run time. Moving the reading to after the unlock helped
a lot, but recording still slows that program by 7% to 54%, depending on the machine, and its prediction
is still 11% to 67% off. The
tool now warns about locks held for under a microsecond.

**Halving the work is not halving the lock.** The first report ranked locks by "what if the work under
it took half as long". That made locks without any contention look promising, because less work is
always faster. The ranking now moves the work to after the unlock, so all that is left is the effect
of the lock. This also exposed a flaw in one of the bundled examples: its
"important" lock gained 1.26x under the old question and 1.03x under the new one. The
example was replaced.

**A second lock that was not really waited for.** `std::scoped_lock` with two mutexes takes the first
and *tries* the second. If that fails, it lets go of the first and starts again the other way round.
The recorded order is therefore not a safe order, and replaying it as if the thread had waited
deadlocked the simulation.

## Programs nobody tuned for

A model that fits the programs it was developed on proves little. So once it was finished, 90 random
programs were generated, a random fix was predicted for each, and the fixed versions were run. The mean error was
5.0% and the worst 26.5%. A repeat of 60 of them on another machine had a worst case of 34.9%. In 41 of them the fix made less than 10% difference, though, and "no gain" is
an easy answer. For the other 49 the mean error was 7.8%.

Is that good? There is a much simpler way to guess. A program cannot finish before its CPU time divided
by the cores, before its busiest lock has been held for as long as it is held in total, or before its
longest thread is through. Take the largest of the three before and after the fix. For the same 49
programs that is off by 25.7% on average. It has no idea that handing over a lock costs time, and on
these machines that is often most of the problem.

What is left has a direction: 9 of the 10 largest errors promise too much, mostly for locks that are very
busy or held very briefly. Why the real programs gain less there is still open.

## Somebody else's program

LevelDB keeps its block cache in 16 shards, each with a mutex. That makes a good test: rebuild it with one
shard, record that, and ask what 16 would bring. With 4 threads the prediction was 1.63x, and the released
version really was 1.53x faster. With 8 threads both were 1.55x.

That exact match did not survive a repeat on other machines. With 8 threads the error was then 3% on one and 25% on another. With 2 threads it had been 23% the first time and was 7% the next. The
critical sections there last about 0.2 µs, where the cost of moving cache lines between cores matters, and
the model has no idea of those. A fair summary is "within about 25%". The report
did put the cache lock at the top.
