# The lock that was twice as slow as it should have been

I wanted a tool that answers one question: if I fix this lock, how much faster does my program get?
The plan was to record every lock operation, throw away the waiting, and let a simulator work the
waiting out again. Change one lock in the simulation, and the difference is the prediction.

The first version worked at once for some programs. For others the *unchanged* replay was wrong,
which is worse than a wrong prediction, because there is nothing to argue about. A program that
locks one shared cache from four threads took 817 ms. The replay said 594 ms. Another, which moves
money between accounts under one lock, took 665 ms, and the replay said 288 ms.

All numbers here come from one 4-core virtual machine, single recordings and work in progress: take them as
orders of magnitude.

## Something costs 10 microseconds

The critical section in the cache program lasts 4 µs, but on average the lock changed hands only
every 14 µs. The gap is the handoff: the releasing thread asks the kernel to wake a waiter, and the
waiter is not running until about 11 µs later. On this virtual machine the system call that does the
waking takes 7 to 8 µs of the releasing thread's time as well.

I had modelled that. The simulator drew its wake-up times from the recording: the time from a release
to the moment the next waiter had the lock. But many of these samples were tiny, some under a
microsecond. Nothing wakes that fast. They came from waiters that had been woken by an *earlier*
release, found the lock taken again, and happened to be awake when it was released the next time.

Counting only releases by threads that had themselves been woken brought the cache program from 594
to 777 ms. For the bank it did little, so I also started measuring wake-ups before each recording,
and now drop every sample below the fastest one. Physics is a good filter.

## A lock that forgets who is waiting

A third program, a logger, was still 24% too fast, and the reason was my idea of what a mutex does.
I had assumed that when a lock with sleepers is released, one of them is woken. glibc's default
mutex does not quite do that. Its state is a single number: 0 is free, 1 is locked, 2 is locked and
somebody may be asleep. A release calls the kernel only if it sees 2.

Now let a thread release the lock and wake a sleeper. While the sleeper is on its way, another
running thread takes the lock. That thread finds a 0 and writes a 1. The other sleepers are still
there, but the number no longer says so. When this thread releases the lock, it wakes nobody.

That is correct, because the first sleeper is still coming, and will write a 2 when it arrives. But it
means that only one sleeper is on its way at any time. My simulator woke a new one at every release,
so it kept several on their way, and one of them was always close by to take over. It simulated a
lock that is much better under load than the real one.

With this rule in the simulator, the logger's replay went from 565 to 719 ms, against 745 ms recorded.
Together with the measured minimum, the bank went from 320 to 674 ms, against 665 ms.

| Unchanged replay | first version | filtered wake-ups | with glibc's rule | both, plus the measured minimum | recorded |
|---|---:|---:|---:|---:|---:|
| cache | 594 ms | 777 ms | 877 ms | 925 ms | 817 ms |
| logger | 511 ms | 565 ms | 719 ms | 730 ms | 745 ms |
| bank | 288 ms | 320 ms | 333 ms | 674 ms | 665 ms |

The cache got worse in the last steps, and I kept them anyway. They describe what the kernel
and glibc do, and tuning until every row looked good would have fitted the model to three programs.

## What did not work

**Recording changes what it records.** My first shim took a CPU time reading, which is two system
calls, right after taking a lock, while holding it. For most programs that is invisible. For one with
0.3 µs critical sections it nearly doubled the run time. Moving the reading to after the unlock helped
a lot, but recording still slows that program by about half, and its prediction is still 35% off. The
tool now warns about locks held for under a microsecond.

**Halving the work is not halving the lock.** The first report ranked locks by "what if the work under
it took half as long". That made locks without any contention look promising, because less work is
always faster. The ranking now moves the work to after the unlock, so all that is left is the effect
of the lock. This also showed that an example I had built to demonstrate the tool was wrong: its
"important" lock gained 1.26x under the old question and 1.03x under the new one. I had to build a
better example.

**A second lock that was not really waited for.** `std::scoped_lock` with two mutexes takes the first
and *tries* the second. If that fails, it lets go of the first and starts again the other way round.
The recorded order is therefore not a safe order, and replaying it as if the thread had waited
deadlocked the simulation.

## Programs nobody tuned for

A model that fits the programs it was developed on proves little. So when it was done, I generated 90
random programs, predicted a random fix for each, and then ran the fixed versions. The mean error was
5.0% and the worst 26.5%. In 41 of them the fix made less than 10% difference, though, and "no gain" is
an easy answer. For the other 49 the mean error was 7.8%.

Is that good? There is a much simpler way to guess. A program cannot finish before its CPU time divided
by the cores, before its busiest lock has been held for as long as it is held in total, or before its
longest thread is through. Take the largest of the three before and after the fix. For the same 49
programs that is off by 25.7% on average. It has no idea that handing over a lock costs time, and on
these machines that is often most of the problem.

What is left has a direction: 9 of the 10 largest errors promise too much, mostly for locks that are very
busy or held very briefly. I do not know yet why the real programs gain less there.

## Somebody else's program

LevelDB keeps its block cache in 16 shards, each with a mutex. That makes a good test: rebuild it with one
shard, record that, and ask what 16 would bring. With 4 threads the prediction was 1.63x, and the released
version really was 1.53x faster. With 8 threads both were 1.55x.

I was pleased with that match until the test was repeated on other machines. With 8 threads the error was
then 3% on one and 25% on another. With 2 threads it had been 23% the first time and was 7% the next. The
critical sections there last about 0.2 µs, where the cost of moving cache lines between cores matters, and
the model has no idea of those. The honest summary is "within about 25%". In every run whose report I
kept, it did put the cache lock at the top.
