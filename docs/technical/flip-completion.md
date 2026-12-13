# Flip Completion

> Part of the [Documentation Index](../INDEX.md)

**A plan, partly implemented**: the flip indices are in (see "Done so
far" under Order); the rest is not. It covers how a title's frame
ends under the toolkit: the swap, the vblank, the flip and what the title
waits on meanwhile. It says what is wrong today, what the code becomes,
and how that is tested before and after.

Scope (2026-12-12): the fork's games, on Windows. Upstream's titles and
the POSIX build are not constraints on this work.

## Why

Hangs in this area keep coming back: about 80 commits since October touch
it, and most of them fix a wait that never ended or ended at the wrong
time. They share one cause. The toolkit has two models of when a flip
completes, and both run at once.

**Model A, imitation.** No GPU interrupt reaches the title. The toolkit
decides when things are done and writes the answers into the title's own
D3D state:

- the fence mirror (`xbox_Nv2aMirrorFence`) and the counter mirror
  (`xbox_Nv2aMirrorCounter`);
- frame counters bumped on a clock or at each flip
  (`xbox_Nv2aFrameCounter`), with a rule that guesses whether the title
  counts them itself;
- D3D's wake event, set when software method 5 passes
  (`nv2a_pb_set_wake_event`);
- a flip held on the toolkit's own vblank count (`nv2a_flip_hold.c`).

**Model B, the title's own D3D.** Software methods trap to the title's
graphics interrupt (`RECOMP_PGRAPH_TRAP`), its vblank interrupt runs on
the one guest CPU, and its D3D keeps its own flip queue and counters, as
on the console. The toolkit plays the hardware only.

Model B came later and is on for every game of ours. Model A was never
turned off: one skip in the busy-bit table is the only place the code
asks whether traps are on. The two then disagree:

| The fact | Kept by | What went wrong |
|---|---|---|
| Frame count | the toolkit's bump, the title's vblank routine | a counter ran at the vblank rate plus the flip rate; video and loads ran fast |
| Vblank | the toolkit's count, the title's interrupt | a game's hook plus D3D's own wait made two vblanks a call; the ack loop cleared bits the title's routine needed |
| Flip interval | the forced interval, the title's swap | D3D numbered its flips three vblanks apart while the toolkit released them after one: a save load that took minutes |
| Flip completion | the toolkit's vblank count, the title's vblank routine | the count moves before the title's interrupt has completed the flip; the GPU ran ahead and D3D's flip queue overflowed: a hang at a level change |

Three faults in the structure keep producing these:

1. **No single owner of flip completion.** At `FLIP_STALL` the executor
   sets its own flip counters, bumps frame counters and presents, while
   the title's handler does the real thing later.
2. **Three wait loops on the GPU thread, each with its own subset of the
   same duties.** The ack loop, the trap's wait and the stall's wait
   differ on answering the PFB flush, polling the guest guard and the
   profile's phase. Each new wait has to remember all of them.
3. **Recovery by silent timeout.** A trap not serviced in 100 ms is
   cleared; a hold not released in 100 ms is dropped. Afterwards the
   toolkit's state and the title's are out of step and nothing brings
   them back.

Switches are a symptom. Each fix kept the old path behind one
(`RECOMP_FLIP_STOP`, `RECOMP_FLIP_INCREMENT`, `RECOMP_TRAP_SPIN`,
`RECOMP_PGRAPH_DECODE`, `RECOMP_KICK_ANSWER`), on top of two pushbuffer
walks and three pacing modes. One or two combinations are ever played;
the rest is untested code every later change must step around.

## The decision

- **Model B is the only model.** The toolkit is the hardware; the title's
  D3D does the rest. Model A's layers are deleted, not kept as a
  fallback.
- **An old path goes in the commit that replaces it.** A switch stays
  only when it is a user setting, a diagnostic, or an A/B for a change
  still being proven, with its removal planned.
- **What protects the games** is the tests below and a boot check of
  every game, not preserved code paths.

## The protocol

As the code and its comments have it today. Lines marked *(to measure)*
are not confirmed on a console and are questions for the lab title below.

One swap, in the order the pushbuffer carries it:

1. `NO_OPERATION` with a non-zero parameter: one of D3D's software
   methods. The GPU stops, latches the method and its value
   (`PGRAPH_TRAPPED_ADDR`, `PGRAPH_TRAPPED_DATA`) and raises the graphics
   interrupt. Method 1 is the swap: the frame buffer's address, the
   interval (1 to 3 vblanks) and IMMEDIATE.
2. The title's handler queues the flip for a vblank and acknowledges
   `PGRAPH_INTR` (write 1 to clear). It may close `PGRAPH_FIFO` while it
   works and read PGRAPH registers after the acknowledgement, so the GPU
   goes on only once the interrupt is clear and the FIFO is open again.
3. `FLIP_INCREMENT_WRITE`: the GPU's write counter moves on.
4. `FLIP_STALL`: the GPU waits while the read index equals the write
   index (measured, below). `DMA_GET` goes on about 100 commands ahead
   and the PFB flush bit clears as when idle.
5. At the flip's vblank the title's vblank routine completes the flip and
   writes `PGRAPH_INCREMENT` with READ_3D set. The stall ends.
   An increment before its stall (IMMEDIATE) means the stall does not
   wait; with none the stall stays for good.

What the title waits on meanwhile, all of it hardware the toolkit must
play in both directions (answer, and not answer while the GPU is
stalled):

- `DMA_GET`, the GPU's read position;
- the PFB flush bit D3D's KickOff sets and polls;
- the fence, written by the semaphore release method the executor runs;
- the vblank interrupt and its two status bits.

Invariants, the things that must never happen:

- a stall released before the title completed that flip;
- more flips outstanding than the console allows: the flip modulo less
  one (measured, below);
- a software method dropped without the title's handler seeing it;
- a wait with no bound, or a bound that passes without a log line and
  without the state being brought back in step.

## The tests, cheapest first

### 1. The state machine, every ordering

The toolkit's side of the protocol becomes one state machine with no
threads and no clock (below). Its test feeds it every order of the
events (trap, acknowledgement, increment write, stall, the title's
increment, vblank, kickoff, timeout) a few swaps deep and checks the
invariants after each step. The state is small, so the test is
exhaustive, deterministic and runs in milliseconds in
`tools/fork/test-all.py`.

Written first, against today's behaviour, it must fail on the known flaw
of the current release rule (after a timeout, the late increment lets the
next stall through early). A test that cannot show that is not the test.

**Written: `tests/flip_protocol`** (2026-12-12), first against the rule
of that day (`nv2a_flip_hold.c` as `nv2a_pb_exec.c` drove it) and a
stand-in for the title's D3D. It now drives the flip indices
(`nv2a_flip_counters.h`) with three buffers and two, and passes: the
title's queue never overflows, the GPU is never further ahead than the
console was measured to be, and every state reached can still finish.

What it found in the rule it was written against (the title's increment
counted by the flip hold, since removed):

1. **The GPU runs one flip ahead of the title, always.** The first stall
   passes at once (nothing to measure it from), and that flip's increment
   is kept for the second stall. Every stall after is released by the
   flip before its own. With no timeout the title's queue never
   overflows, but it is full, two flips, whenever a stall is held: there
   is no margin.
2. **One 100 ms wait is enough to overflow.** A stall held with two flips
   queued times out, the GPU goes on, and the next swap is the third in
   a two-entry queue. No late increment is needed, and not two timeouts
   as first thought.
3. **Before the first increment, the old rule still applies.** The vblank
   count releases the stalls until the title's first increment is seen,
   and three swaps can reach the title with none completed: the hang the
   title's release was added to fix, still open in the first frames.

The stand-in was then checked against one title's D3D, read in its
recompiled code (2026-12-12). It holds:

- The handler queues the flip for the last flip's vblank plus the
  interval, on the title's own vblank count, or for the next vblank when
  that one has passed. An IMMEDIATE swap that is late is queued for the
  current vblank and completed by the handler itself.
- The queue is a ring of two slots. The handler writes the next slot
  without checking for room, so a third flip overwrites the oldest one
  pending. The slot after it then holds a vblank that has passed, and the
  routine below only completes a flip whose vblank **equals** the count:
  nothing completes again. That is the hang, and it does not recover.
- The vblank routine adds one to the count, completes the head flip when
  the count equals its vblank, and writes `PGRAPH_INCREMENT`.
- A swap is pushed as: wait for idle, the swap method, FLIP_INCREMENT_WRITE,
  an empty NO_OPERATION, FLIP_STALL, then a fence.
- **The swap call waits first for the fence of the swap two before it.**
  So D3D lets the title run at most two swaps ahead of the GPU, and
  relies on the GPU's stall for the rest: with a GPU that stalls
  correctly, two slots are exactly enough. It bounds the title, not the
  GPU, so every sequence the test tries is one the title can submit, and
  findings 2 and 3 stand.

Two things this adds to the plan:

- The fence is part of flip pacing. A fence reported reached before the
  GPU has passed that swap's stall (what the fence mirror does while it
  is active) removes D3D's own two-swap limit.
- In interlaced modes the title can also move its vblank count by one to
  match the field, from the swap path. With completion on equality, a
  count that steps over a queued flip's vblank would hang the same way.
  Not modelled, not seen; a case for the lab title.

Still not modelled, so the test says nothing about it: IMMEDIATE, a trap
the title does not service, and a vblank interrupt that is lost.

### 2. A flip lab title, on the console and under the toolkit

An nxdk title in the manner of `conformance/kernel_threads`: its own
minimal code pushes the swap method, the increment and the stall,
installs its own graphics and vblank interrupt routines, and logs
register values and times. Cases:

- the increment before the stall, and after it;
- two swaps in one segment;
- no increment: how long the GPU waits, and `DMA_GET` and the flush bit
  meanwhile;
- a kickoff during a stall;
- the flip counters read back at each step;
- a trap while the title holds the FIFO closed;
- intervals 1, 2 and 3, and IMMEDIATE, as the title's own routine would
  time them.

The console's log is the reference, kept beside the title. The same XBE
is recompiled and run under the toolkit, against the real ack loop,
vblank timer and guest CPU, and the logs are compared. This is the
end-to-end test, and it needs no game.

Its limit: the title's side is our code, not XDK D3D. It shows the
toolkit behaves as the hardware does, which under Model B is the
toolkit's whole job.

**Written** (2026-12-12): the swap cases of the GPU lab title
(`ogxbox-gpu-lab/title/cases_swap.c`; its README lists the cases and the
console's results), lifted by `gpu-lab-recomp`. The title's routine takes
IRQ 3 from nxdk's pbkit while the cases run.

**Run on the console** (v11 and v12, kernel 5101; `console-hw-v12.txt`
beside the title is the reference, 192 exact lines).

What the console showed:

- **The stall is "the read index equals the write index", nothing
  more.** Pushed as D3D pushes it (an empty NO_OPERATION between the
  increment and the stall), FLIP_STALL waits exactly when the write
  index, after its increment, equals the read index. One write of
  `PGRAPH_INCREMENT` moves the read index on by one, modulo the modulo,
  and releases it. So the GPU lets modulo - 1 flips be outstanding: with
  three buffers the first swap's stall passes and each later one waits
  for the flip before its own; with two, each waits for its own.
- The increment and the stall pushed adjacent never stall. D3D does not
  push them so; the toolkit need not copy it.
- `PGRAPH_INCREMENT` moves the read index whatever the write index is,
  and reads back 0. The indices and the modulo are in `PGRAPH_SURFACE`.
- A software method: `PGRAPH_INTR` 0x00100000, `NSOURCE` 2, the method in
  `TRAPPED_ADDR`, the parameter in `TRAPPED_DATA`. **The GPU closes
  `PGRAPH_FIFO` itself at the trap**, and goes on only when 1 is written
  there; acknowledging `PGRAPH_INTR` alone does not start it.
- While PGRAPH is stopped the pushbuffer is still read, about 100
  commands ahead: `DMA_GET` reaches `DMA_PUT` for a short tail and stops
  short of a long one. The flush bit clears as when idle.
- A trap not acknowledged, its enable off, is not raised again.
- **A software method with `PGRAPH_INTR_EN` off still stops the GPU** and
  stays pending; the routine is called when the enable comes back. No
  method is lost.
- A stall nothing releases stays for good (500 ms watched), busy in
  `PGRAPH_STATUS`.
- **Whole swaps**, the title's routine standing in for D3D: with three
  buffers the first stall passes at once and each later one is passed
  at the vblank where the flip before its own completes, microseconds
  after that increment. One flip a vblank at interval 1, one every 2 or
  3 at those intervals; never more than two flips queued in the title.
  IMMEDIATE flips complete in the handler and never stall. With two
  buffers each stall waits for its own flip. Four swaps in one kickoff
  behave as four kicked off singly.
- The field pin alternates every vblank in 480p as well.

What this does to the plan:

- **The state machine is the hardware's three counters.** Read, write
  and modulo, set by their methods; FLIP_INCREMENT_WRITE; FLIP_STALL
  while they are equal; `PGRAPH_INCREMENT` from the title. That is the
  whole rule for when a stall ends, and it answers the invariant above:
  the console never has more than modulo - 1 flips outstanding. No
  vblank count, no "the title's next increment", no first-stall case.
  `tests/flip_protocol` now checks this rule.
- Today's "one flip ahead" is right for three buffers and wrong for two.
  Which modulo each game sets is not read yet.
- The trap's wait is "until 1 is written to `PGRAPH_FIFO`", with the
  toolkit closing it at the trap as the GPU does.

Where the toolkit (this branch, defaults) answers differently. None of
the 192 exact lines match yet, most of them only because the registers
below are not kept:

- `PGRAPH_SURFACE` reads 0 and `PGRAPH_INCREMENT` reads back 2: the
  indices are not kept where a title can read them, and no counter
  set-up stalls.
- A stall on equal indices is passed after 100 ms with no increment.
- **In the flows the title's routine is called for two vblanks within
  2 ms of each other, once a frame, while swaps are queued**: two flips
  complete and two swaps pass per frame, twice the console's rate. With
  no swaps queued it is called once per 16.68 ms. Not looked into.
- A software method that arrives with `PGRAPH_INTR_EN` off is dropped.
- `PGRAPH_INTR` 1 and `NSOURCE` 1 at a software method, not 0x00100000
  and 2. What a D3D handler tests of them is not checked.
- `PGRAPH_FIFO` stays 1 at a trap; an unacknowledged trap calls the
  routine again every 2 ms.
- With the FIFO held closed the GPU reads as busy; the console's reads
  as idle.
- The interrupt object holds the vector where the kernel keeps the bus
  level.

`gpu-lab-recomp/tools/compare.py` counts the matching lines per case
group; the work below is done when it says 192.

The translator did not resolve the jump table clang makes of a `switch`
in the title; its cases use if-chains. Not looked into.

### 3. The games

A boot check of every game after each removal, and two named
regressions replayed by route: the level change that overflowed D3D's
flip queue, and the save load under a forced interval.

## The code afterwards

- **One state machine for the GPU's side of a swap**, a file of its own
  like `nv2a_flip_hold.c`: trap latched, waiting for the acknowledgement,
  stalled, released. Times and events come in as arguments. It is the
  one owner of "the flip is complete", and it takes that from the title's
  writes, never from the toolkit's vblank count.
- **One wait routine for the GPU thread**, used wherever that thread
  waits for the guest (the trap, the stall, an idle pass). It holds the
  duties in one place: which requests are answered while waiting and
  which are not, the guest guard, the profile's phase, the bound.
- **A timeout is an event the state machine sees.** It logs, and it
  leaves the state consistent: a release that comes late is matched to
  the stall it belonged to, not to the next one.
- **The forced flip interval**, if it stays, rewrites the interval in the
  swap's parameter before the title's handler reads it, so the title and
  the toolkit hold one number.

## What goes, and the check before each

Each of these was added because a title hung without it, before traps
existed. Whether the title's own code now covers it is read from the
code, not yet run. One layer at a time, every game booted after each.

| Layer | Check before deleting |
|---|---|
| ~~The flip hold's vblank-count rule, `edge`, the hold's own interval arithmetic~~ (deleted 2026-12-13, with the due vblank handed to the back end and the DMA walk's stop at a held flip) | every game's route replays; the lab title's lines unchanged |
| ~~The frame counter bump and its ownership rule~~ (deleted 2026-12-13) | the one game that registered a counter replays its route without it |
| ~~`RECOMP_PGRAPH_TRAP`: traps are always on~~ (2026-12-13) | every game's route replays |
| ~~The vblank acknowledgement watch~~ (deleted 2026-12-13) | every game's route replays; the lab title's lines unchanged |
| ~~The wake event set by the toolkit on method 5~~ (deleted 2026-12-13, with the hook the games registered it through) | every game's route replays: each far-fence wait wakes from the title's own handler, whose KeSetEvent registers the event |
| ~~The fence mirror~~ (deleted 2026-12-13; the games registered it only for runs without the executor) | every game's route replays: each fence moves from the executor's semaphore release alone |
| ~~The counter mirror~~ (deleted 2026-12-13) | none of our games registered one |
| ~~The executor's own flip indices and the bump at the stall~~ (deleted 2026-12-13; its count of frames stays, for the reports) | nothing read them: every game's route replays |

Two gaps Model A covers silently today need a rule of their own first:
a software method that arrives while the title has not enabled the
graphics interrupt, and a trap the title does not service in time.

Switches, once their layer is gone or proven:

| Switch | Fate |
|---|---|
| `RECOMP_PGRAPH_DECODE`, `RECOMP_KICK_ANSWER` | removed with the path each keeps alive (`RECOMP_TRAP_SPIN`, `RECOMP_FLIP_INCREMENT`, `RECOMP_FLIP_STOP`: done) |
| ~~`RECOMP_FLIP_PACING` (`0`, `1`, `edge`)~~ | removed 2026-12-13: the title paces its own flips |
| `RECOMP_PGRAPH_TRAP` | removed as a switch: traps are how flips work |
| `RECOMP_FLIP_INTERVAL` | kept, a user setting (and `nv2a_pb_flip_interval_set()` for a title's own code): the interval is written into the swap's parameter before the title's handler reads it |
| `RECOMP_VBLANK`, `RECOMP_VBLANK_HZ`, `RECOMP_VBLANK_SPIN_US`, `RECOMP_PRESENT_VSYNC` | stay: the display's rate and the host's present mode |
| ~~`RECOMP_PB_WALK`~~ | removed 2026-12-13 with the segment scan: with traps always on, the DMA-engine walk's reason to be opt-in is gone, and it is the only walk |

## Order

1. This page: the protocol, with every *(to measure)* listed.
2. Test 1 against today's code. It fails on the known flaw.
3. The lab title; one run on the console answers the open lines. (Done:
   1 to 3.)
4. The state machine and the one wait routine; tests 1 and 2 pass; the
   games boot. (Partly done, below.)
5. Model A's layers out, one at a time, as in the table.
6. The switches out.

### Done so far (step 4)

- **The flip indices** (`nv2a_flip_counters.h`) live in `PGRAPH_SURFACE`
  when traps are on. The pushbuffer's flip methods set them, the title's
  write of `PGRAPH_INCREMENT` moves the read index (and reads back 0),
  and `FLIP_STALL` waits inside the walk while they are equal, with
  `PGRAPH_STATUS` busy. No bound: it says so once a second instead. The
  flip hold's count of the title's increments, its 100 ms release and the
  first-stall case are gone, and since 2026-12-13 the hold itself.
- **The forced flip interval is in the swap.** `nv2a_swap_force_interval`
  replaces the interval bits of the swap's software method (and drops
  IMMEDIATE) before the trap hands it to the title's handler, so the
  title queues its flip for the forced number of vblanks and its swap
  numbers and its vblank count stay one clock. Under the hold the title
  kept its own interval while the toolkit released on another, which is
  what let one title's swap numbers outrun its vblank count and spin for
  minutes on a save load. Checked 2026-12-13: three 30 fps titles forced
  to 60 ran at 59.9 fps through their recorded routes (that save load
  among them), and a 60 fps title forced to 30 held 29.97.
- **The GPU thread's per-pass duties are one routine**
  (`nv2a_thread_duties`), called by its main loop and by the stall's
  wait. The first run of the stall hung without it: the guest's tick
  count is advanced by that loop, so a GPU waiting inside a walk stopped
  the title's clock. The trap's wait calls it too.
- **The trap is the console's.** At a software method the GPU sets
  `PGRAPH_INTR` 0x00100000 and `NSOURCE` 2 and closes `PGRAPH_FIFO`
  itself; the walk goes on only when the title writes 1 there, with no
  bound (said once a second). The interrupt's line is `PGRAPH_INTR`
  masked by `PGRAPH_INTR_EN`: a method that arrives with the enable off
  stops the GPU and is delivered when the enable returns, and an
  unacknowledged trap with the enable off is not raised again.
  `RECOMP_TRAP_SPIN` is gone. In the lab title every trap case now reads
  as the console's but for the differences listed below.
- **`DMA_GET` follows the segment walk** while traps are on: it is the
  address of the command being read, the CALL's inside a subroutine. It
  moved only when a segment ended, and with the trap as the console's
  one title showed why that matters: its frames fill its ring, it wraps
  every frame and reads `DMA_GET` before writing at the start, and
  `DMA_GET` still at the segment's start (equal to `DMA_PUT` after the
  wrap) told it the ring was consumed. It wrote the next frame over
  commands not read; the walk read index data as a `NO_OPERATION` with a
  value, and the title's handler could not service that trap. (The
  segment walk is gone since 2026-12-13; the DMA-engine walk has always
  published `DMA_GET` per command.)
- **One game stopped registering a frame counter** when traps are on:
  its own vblank handler counts that field and queues each flip for one
  exact count, which the toolkit's second count stepped over. It was the
  only game with one, so the layer has no user left with traps on.
- **`PCRTC_INTR` is write-1-to-clear** while traps are on, its page kept
  as the PGRAPH page is: the vblank latches the bit, masked or not, the
  title's write clears it, and the line in `PMC_INTR_0` follows. The
  line used to stay up for a deferred handler's acknowledgement, which a
  thread watched for; the lab title acknowledges in its routine, so a
  trap that called the routine microseconds later read as a second
  vblank. That was the routine "called twice within 2 ms", and the
  vblank number one too high. The flows now complete one flip a vblank
  on the console's vblank numbers, and the acknowledgement watch has no
  work with traps on.
- The lab title under the toolkit now stalls and is released as the
  console in every case pushed as D3D pushes it, and the flows complete
  with no overflow.

Still different from the console in the lab title (2026-12-13). With
`PGRAPH_SURFACE`'s low digit left aside wherever it is printed, 157 of
the 192 lines match; trap lines whose vblank number is one or two off
depend on the title's own sleeps and are not counted as a difference.
None is known to break a game. Each is left until a game is seen to
break on it; the lab title has the failing case to work against.

1. **`DMA_GET` does not read ahead.** The console's pusher runs ahead of
   a stopped GPU into its FIFO: behind a pending trap with nine methods
   queued after it, `DMA_GET` had reached `DMA_PUT` and
   `PGRAPH_STATUS` read 0 (the title's busy test says idle); at a stall
   with 3208 bytes queued after it, `DMA_GET` stopped 900 bytes past
   the stall and `PGRAPH_STATUS` read busy. Here `DMA_GET` is the
   command the GPU is stopped at, so the busy test reads busy at a
   pending trap, and the title sees up to 900 bytes less free ring at a
   stall. The direction is the safe one: the title waits, it never
   writes over commands not read. Doing it as the console needs the
   methods read ahead kept in a copy (the title may write over them
   once `DMA_GET` has passed) and `PGRAPH_STATUS` busy while they
   execute, in both walks. PFIFO's own copies of the two pointers
   (0x3240, 0x3244), which the lab title prints as `behind`, are not
   kept either: they read equal.
2. **An increment with the stall right behind it stalls here.** With no
   method between `FLIP_INCREMENT_WRITE` and `FLIP_STALL`, the console
   passes the stall, for a modulo of 2 and of 3 (`swap.cond.*.h0`).
   D3D always pushes an empty `NO_OPERATION` between the two, and every
   case pushed that way matches. (Listed until 2026-12-13 as two items,
   "two buffers" and "adjacent": they are the same six lines.)
3. **`PGRAPH_SURFACE`'s low bit** reads 0, the console's 1. Not known
   what sets it.
4. **The field pin's phase.** It alternates every vblank on both. On
   the console the title's first logged vblank read 1 in both runs
   taken; here it read 0 in four runs and 1 in one, as the title's
   count starts on either field. Not an inversion, and not known to be
   fixed on the console either: two runs.
5. **The interrupt object** holds the vector (51) where the kernel
   keeps the bus level (3).
6. **The encoder settings** read 0x00410104, the console's 0x00490104
   (the user's console and cable; a setting, not a behaviour).

One game run with it (2026-12-12): a route through one title's menus, a
level load and 35 s in the level. Every press landed as recorded, no
stall went unreleased, and the level ran at its 30 fps as before, each
stall waiting about 30 ms for the title's flip. The level change that
overflowed that title's flip queue was then played (the user, same day):
no hang, no stall unreleased, no trap timed out, 30 fps on both sides of
it. The other games: not run.

## Open questions

- Which flip modulo each game sets.
- How many flips the title's queue may hold, per XDK: two in the one
  title read so far; the other XDK builds are not read.
- Which XDK builds queue the flip in the trap handler and which in the
  swap call itself; whether any of our games has no swap method at all.
- Whether any game's start-up sends a software method before it enables
  the graphics interrupt.
- The cost of a trap per software method in a title that sends many a
  frame, once nothing else answers for the title.
