# Announcement draft

**lock-whatif: predict how much faster a program gets if you fix one lock**

Lock profilers tell you where threads wait. I wanted to know what fixing a lock would buy, so this
tool records an unmodified program with a preloaded library and replays the recording with that lock
split or held for less time. It needs no root and no kernel support.

I checked it by making the changes for real. Over eight small programs the mean error of the predicted
speedup was 8% and the worst 35%. For LevelDB's cache shards it was 6% and 0% off with 4 and 8 threads,
and 23% off with 2. It is weak where critical sections last under a microsecond, and it says so.

The part I found most interesting was that a mutex under load behaves quite differently from what I
assumed: https://github.com/Hellblazer704/lock-whatif/blob/main/docs/write-up.md

I would like to hear about programs where the prediction is wrong.
