# Contributing

```sh
cmake -S . -B build -G Ninja -DLOCK_WHATIF_WERROR=ON -DLOCK_WHATIF_TSAN_TEST=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

- A change to the shim must keep its rules: no allocation, no locks, `errno` preserved. They are
  listed at the top of `src/shim/shim.cpp`.
- A change to the replay model needs a reason from how glibc or the kernel works, not only a
  better number. Run `lock-whatif validate` before and after and put both tables in the pull
  request, including the cases that got worse.
- The most useful bug report is a real program where the prediction was wrong.
