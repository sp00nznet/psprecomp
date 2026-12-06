# Threading modes

`PSPRECOMP_REAL_THREADS` is **OFF by default**. Without it,
`sceKernelStartThread` runs the guest entry inline, saves/restores the caller's
registers, and returns after that entry has ended. Sleep/delay calls do not
wait in host time; an unsatisfied semaphore/event/pool wait returns a timeout
without scheduling another guest. The callback, sub-interrupt and pool HLE
added alongside the scheduler is available in both modes.

To opt into experimental cooperative scheduling:

```sh
cmake -S . -B build-threads -DPSPRECOMP_REAL_THREADS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-threads --config Release
ctest --test-dir build-threads -C Release --output-on-failure
```

For the default mode use a separate build directory and omit the option (or
set it explicitly to `OFF`). CMake exports the selected `0`/`1` definition to
consumers of the `psprecomp` target. Do not mix runtime libraries and test
binaries from different configurations. A failed build must stop before tests.

## Opt-in execution

Each guest thread has a 16 MiB host stack and its own saved register context.
Only the holder of a shared CPU baton executes guest code. `StartThread`
returns before the new guest entry runs; waits release the baton so a caller
can post work after starting its worker. This is cooperative, not preemptive:
a guest that never reaches a wait can starve every other guest.

Windows uses an original adapter over SRW locks, condition variables and
`_beginthreadex`; its selected code path includes neither pthreads nor
`clock_gettime`. POSIX systems use pthreads, linked through CMake's
`Threads::Threads`. Ended host threads are joined before deletion, restart or
reset, so their handles and synchronization objects can be reclaimed.

The host must call the runtime and generated code from the boot thread, not
from arbitrary concurrent host callbacks. Once `module_start` returns, a host
that wants pending guests to run must keep yielding with
`psp_threadman_yield()`. Wait for all guest threads to end before resetting
ThreadMan, resetting other HLE subsystems or releasing guest memory. ThreadMan
reset fails loudly if a guest host thread is still live; it is not a shutdown
or asynchronous cancellation API. Reset does not itself free guest stack
allocations; delete the threads or reset SysMem only after guests have ended.

## Fixed thread order

`psp_clock_set_fixed(1)` (before any guest thread starts) makes runs repeat.
Besides a constant epoch, it takes the choice of the next thread away from the
host's scheduler:

- The thread that parks picks the next one: of the threads that can run
  (started and never run, woken, or past the end of their park), the best PSP
  priority (lowest number), then the one that got the CPU least recently, then
  the lowest slot. The boot thread goes last. The CPU is handed to that thread
  directly; nothing waits in host time.
- When no thread can run, virtual time jumps to the earliest end of a park. So
  time passes once for all threads, as on one PSP core, instead of once per
  park, and a park of 1 ms by three threads takes 1 ms, not 3.
- Audio output waits (`sceAudioOutputBlocking`) follow virtual time too.

It is still cooperative: a thread runs until it parks, and a woken thread of
higher priority waits for that park. Without the fixed clock (the default),
the host's scheduler and host time still decide, and a vblank wait
(`psp_threadman_frame_wait`) ends at the next vblank of a 59.94 Hz grid on the
host clock, as on hardware, so a game runs at its own frame rate rather than
the host's. Either way a vblank wait counts as one frame of virtual time,
unless PSP speed is on.

## PSP speed

`psp_clock_set_psp_speed(1)` (off by default) makes a frame take as many
vblanks as its work would on a PSP, so a game slows down where the PSP did. The
work is counted in CPU cycles at 222 MHz: `psp_cycles` (`cpu.h`), which the
generated code adds to as it enters each stretch (`PSP_CYCLES`, see
[RECOMPILER.md](RECOMPILER.md)), plus `psp_ge_cycles` (`hle.h`), the GE's work
after PPSSPP's estimate: 2 per command, 20 per vertex (plus 10 with lighting
on, 7 per light on, 20 for generated texture coordinates, 5 per morph weight
when there is more than one) and w × h × bytes per pixel × 1.6 for a block
transfer.

- With the fixed clock, the work moves virtual time, so the clocks a game
  reads show it, and a vblank wait ends at the first vblank after the work
  done since the last one.
- In real time, virtual time also adds up every thread's park timeouts, so it
  can't time a frame. The wait takes the frame's work from the cycles run since
  the last vblank and ends at the first vblank of the host grid after it.
- In both, more than 8 frames of work at once (a load) is not caught up.
- `psp_threadman_frame_wait` returns how many vblanks the wait spanned, and
  `sceDisplayWaitVblank` adds them all to the vblank count.
- `PSPRECOMP_SPEED_LOG=1` logs each frame's work to stderr.
`tests/test_scheduler.c`
runs its lifecycle stress in both orders and checks the fixed order's turns
and times.

## Approximation boundaries

- `SleepThread` returns after one virtual tick even without a wakeup. A queued
  wakeup is consumed without that park; this is not faithful indefinite sleep.
- Semaphore, event, pool and thread-end waits retry, but an unbounded wait is
  capped at 500 iterations and reports a timeout. Their timeout handling remains
  the HLE approximation, not a complete PSP timeout-pointer implementation.
- Virtual time advances when guests park; it is not a wall-clock emulator.
  Individual POSIX condition waits request at most 400 microseconds. Windows
  rounds that request up to milliseconds. Host scheduling, timer resolution and
  CPU handover can add latency; neither bound is an execution-time guarantee.
- A CPU handover prefers already-waiting or newly-started guests, with a 20 ms
  host-time deadline. `psp_threadman_handover_expired()` counts fallback events.
  In this host order, priorities and suspend/resume metadata do not implement
  PSP priority scheduling or forced suspension; the fixed order uses priorities
  only to pick the next thread at a park. Termination is cooperative, not an OS
  thread kill.
- Callback/sub-interrupt delivery happens at explicit HLE checkpoints, not from
  an asynchronous hardware interrupt source. Both CB and non-CB waits currently
  deliver callbacks. Variable pools account capacity but do not reserve a
  separate contiguous region of guest memory.

## Regression coverage and validation scope

The HLE suite tests both selected execution contracts. The synthetic scheduler
suite posts work **after** starting four workers, checks that empty semaphore
waits cannot succeed early in opt-in mode, checks register/stack/exit-status
isolation, and exercises 320 create/start/wait/delete lifecycles and eight
restarts per run, with opt-in mode running them in both thread orders and then
checking the fixed order's turns and virtual times. Inline mode instead
asserts synchronous completion and the
would-block timeout. Neither configuration silently skips that suite.

CI is configured for Windows/MSVC, Linux and macOS, with both option values and
repeated scheduler tests. Configuring a Windows CI job is not evidence that it
has run: a native MSVC build/test result is still required before release.
No new Lumberjack or retail-game compatibility result is claimed by these
synthetic tests. Real scheduling stays opt-in pending title-level validation.
