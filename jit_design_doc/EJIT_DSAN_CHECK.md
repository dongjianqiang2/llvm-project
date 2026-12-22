# EJIT-DSAN: Drift Sanitizer for EJIT annotations

EJIT-DSAN checks whether a field marked stable changes during its
declared time window. It is independent of LLVM's AddressSanitizer.
In DSAN mode the JIT keeps the real loads instead of relying on those
annotations for constant folding. It reports drift without changing
the business result.

It has three complementary parts:

- **The worker probe** re-reads, on the shared worker's idle rounds, the
  compile-time snapshot addresses of folded watches. In DSAN mode
  nothing folds, so this tier goes quiet (its machinery stays for the
  dormant folded protocol; the full-scope scan below is the worker-side
  evidence).
- **The entry stub** observes the annotated fields reached through a
  `bound_ptr` argument: a `bound_ptr` parameter is a promise that certain
  period_const members are CONSISTENT across every pointer the product
  may pass for the specialization's lifetime. Only the entry of the
  specialized function can see the current pointer, so the stub loads
  the annotated fields through the ACTUAL argument and reports the value
  it saw. Every function with its own bound records gets a stub.
- **The drift observer** watches the annotated fields the version kept
  real (which, under no-fold, is all of them): the merged entry stub
  observes the bound-anchored ones; the worker's full-scope scan samples
  every annotated field of every registered object,
  compile-independent and version-independent. A value that moves is
  not a fault — it is evidence the annotation does not hold.

All parts report through the same dump; rows carry their source
(`kind=`, `src=`).

## Configure and enable

```text
-DEJIT_DSAN=ON            (requires EJIT_DIAG_ENABLE; defaults OFF)
```

| CMake knob | default | meaning |
|---|---|---|
| `EJIT_DSAN_IDLE_TICKS` | 5000 | worker-probe: one probe slice every Nth worker idle round (~5 s at 1 tick ~ 1 ms) |
| `EJIT_DSAN_STEP_BUDGET` | 32 | worker-probe: max probe/full-scope steps per slice |
| `EJIT_DSAN_YIELD_EVERY` | 8 | worker-probe: in-slice yield cadence |
| `EJIT_DSAN_MAX_WATCHES` | 81920 | worker-probe: global watch budget; overrun trims the NEWEST capture |
| `EJIT_DSAN_MAX_VERSIONS` | 1024 | worker-probe: simultaneous tracked-version budget |
| `EJIT_DSAN_SCAN_INTERVAL` | 6400 | entry scan: calls a core skips between two scans of the active function (0 = every call scans) |
| `EJIT_DSAN_SCANS_PER_FUNCTION` | 128 | entry scan: scans a core serves a function before handing the core to the next function |
| `EJIT_DSAN_WATCHDOG_CALLS` | 50000 | entry scan: bounced calls (calls of non-served functions) a core tolerates without a scan before the gate force-rotates to the next live function; resets on every scan, 0 = off |
| `EJIT_DSAN_MAX_SLOTS` | 192 | entry stub: rotation function-slot table capacity |
| `EJIT_DSAN_MAX_CORES` | 64 | entry stub: display-mirror capacity (in [1, 256]); on the board every core scans regardless, cores at or above it just get no rotation-status line |
| `EJIT_DSAN_MAX_SITES` | 20000 | entry stub: emitted-site budget; monotonic per boot, overrun drops the NEWEST capture with a log. Sites are slim (32B: the slot table holds the names) — the blob is ~1.44MB at the defaults |
| `EJIT_DSAN_MAX_FULLSITES` | 4096 | full-scope drift watch: registered field-instance budget, merged per boot, dedup by address; overrun drops the capture's remaining sites with a log |

## Memory footprint

| region | what | size |
|---|---|---|
| shared `.mc_shared` (one per boot, the blob) | `gEJitDsanState`: 20000 slim sites (72B each incl. sticky), 192 slots (name + period table + counters), 64 cell mirrors | **1.44MB** at the default knobs (assert-capped at 2MB; scales linearly with `EJIT_DSAN_MAX_SITES`, ~70KB per 1000 sites) |
| per-core private (every core, plain `.bss`) | `__ejit_dsan_cell`: the rotation schedule (active/bound/countdown/scans/nextRank/sweeps/checks/watchdog) | **64B** per core |
| worker-owner heap only | `fullSites_` full-scope table | **136B per watched field**, linear in coverage (4096 sites ≈ 544KB at the cap); the folded-watch table (352B/watch) stays empty in DSAN mode |
| worker-owner heap only | `live_`/`pending_` version records | linear in compiled versions (request + capture vectors; transient, bounded by `EJIT_DSAN_MAX_VERSIONS`) |
| per compiled function | entry-stub instructions in the JIT code pool | a handful of instructions: one load+cmp+br per call site, the scan block only on the served path |

Non-owner cores pay nothing beyond the 64B cell and the stub; everything
they need on the hot path (schedule word) is core-private and the evidence
they write lands in the shared blob only at scan frequency.

The aarch64_be preset pins all of the above. The build knob compiles the
feature in; USE is the mode itself — one step:

```c
ejit_init_dsan(0);                     // instead of ejit_init: the mode
```

The entry scans start as soon as functions compile; there is no serving
switch (the mode is the opt-in, and the per-call cost is small enough to
need none).

`ejit_init_dsan()` takes the same config as `ejit_init` and forces the
mode on for the boot. The mode has priority over online-PGO and the
profile-audit tier flow — every compile is a plain Baseline, no
Instrumented version and no Tier-2 recompile, even in builds with
`EJIT_SRE_PGO_BRANCH_AUDIT` (whose audit default would otherwise arm the
tier flow). The shared-pool parts (worker probe, full-scope scan) need
the Async compile mode; with `EJIT_COMPILE_OFF` nothing activates. A call
on an already-initialized runtime is a silent no-op that enables
nothing. Under plain `ejit_init()` the feature stays compiled-in but
inert: no probe slices, no scan, no stubs, and `ejit_dsan_dump()`
returns `EJIT_ERR_NOT_ACTIVE`. A build without the feature returns
`EJIT_ERR_DISABLED` without initializing.

Per instrumented call, the stub costs:

| caller | cost |
|---|---|
| a NON-served function (the vast majority) | one private load of the per-core schedule word, a compare, a branch, plus one private load/store counting the stall watchdog — no call, no shared traffic |
| the served function, between scans | one more private load and store (the skip countdown) |
| the served function, on a scan (every 6401st call at the default interval) | the gate call plus the field loads and hook calls |

The scheduling cell is per-core private (on the board a plain global gives
every core its own instance), so the skip-countdown writes never leave the
core's own cache line.

Batched-publish builds (`EJIT_CODE_POOL_BATCHED_PUBLISH`, pinned ON by the
board preset) normally stage every Baseline compile until
`ejit_publish_pending_code()` flushes the batch (see EJIT_SRE_CODE_POOL.md).
DSAN mode is exempt: its compiles are all plain Baseline (the tier flow is
suppressed), so the pool compiles them immediately instead of staging —
nothing in an DSAN deployment needs the explicit publication, and the demo
never calls it. The exemption gives up the batch's allocation sorting,
which a diagnostic mode does not need.

Business code needs no new Clang flag — normal spec5 annotations
(`ejit_entry`, `ejit_dim`, `ejit_bound_ptr`, `ejit_period_const`) suffice.

## Worker probe

One bounded probe slice every `EJIT_DSAN_IDLE_TICKS` idle rounds; a
mismatching probe only bumps the location's sticky record (the first
mismatch freezes the seen value; later mismatches only grow saturating
counters); normal scanning never prints. Every fold the capture could
not watch counts into `uncovered`; dropped or trimmed captures log at
compile time (`capture DROPPED` / `capture TRIMMED`, plus
`capture DROPPED: site budget full` / `full-scope site budget full` for
the two site budgets).

In DSAN mode no fold ever happens, so this tier starts with an empty
watch table and stays quiet — it is the machinery of the dormant folded
protocol (kept for the day a mode variant folds again) and the carrier
of the full-scope scan slice below.

## Entry stub and drift observer

**Emission.** Every function whose capture holds bound records of its
OWN arguments gets a stub — there is no designation and no field cap
(the only budget is the boot-wide site table). At worker compile, the
final-module drift walk records the function's surviving annotated
bound loads (all of them, under no-fold) with the value the compile
observed as their baseline. At the very END of the optimization pipeline
— after the last StructFieldPass run and after the audit snapshot — the
emitter splits the function's entry block and emits one merged stub:

```text
head:   %act = load @__ejit_dsan_cell.active   ; private, one constant load
        %act == 0 or == this stub's slot+1?
        no  -> count the bounced call; at the watchdog threshold,
               call the gate (forced rotation)  ; else straight to cont
served: %cd = load @__ejit_dsan_cell.countdown ; private, plain access
        %cd != 0 -> store (%cd-1) -> cont      ; interval skip, no call
gate:   %sub = call i32 @__ejit_dsan_gate(i32 %slot)
        switch %sub, label %cont [ i32 0, label %check0 ]
                                        [ i32 1, label %check1 ] ...
checkK: the Kth bound argument's records:
        load the field (Acquire when the source load was atomic),
        report the value through the hook, rejoin
cont:   <original body>
```

Hosted builds emit the simpler `gate:` tail directly (the cell lives in an
indexed array there, so the stub cannot address it with one load; the gate
keeps the skip logic).

A scan of rank K checks ONE bound argument — ALL of its records — and
the ranks rotate across consecutive scans. The stub resolves
`__ejit_dsan_gate`/`__ejit_dsan_mismatch` through the same
absolute-symbol path as the value-profiling hooks (registered by
`ejit_init`; same-image/same-VA cross-core precondition).

**Rotation.** Each core runs its own serial schedule. A core arms the
CALLING function's live slot on its first call, scans immediately, then
skips `EJIT_DSAN_SCAN_INTERVAL` calls between two scans; after
`EJIT_DSAN_SCANS_PER_FUNCTION` scans of the active function it hands
the core to the next live slot, cyclically, and the next function's
first call scans immediately again. The per-scan rank rotation uses the
argument count snapshotted at arming; a later compile that raises a
slot's count takes effect at that core's next arming of the slot. Dead
slots (claimed but never registered) are never armed and are skipped at
handoff — a deliberate deviation from v1's "no dead-slot skip": a
completion-driven handoff that lands on a dead slot would wait forever
for scans that can never happen. Cores beyond `EJIT_DSAN_MAX_CORES`
keep scanning without a rotation-status line. The stall watchdog bounds
the cold-function wedge: `EJIT_DSAN_WATCHDOG_CALLS` bounced calls (calls
of functions the core is not serving — exactly what keeps arriving when
the served function goes cold) without a single scan force the same
rotation the scan budget performs, so a cold armed function holds the
core for at most that many calls. A progressing schedule resets the
counter on every scan and never trips it; a stuck `rotation core=N`
line is a scheduling observation only while no calls arrive at all. The
per-core display reads a scan-time
mirror (the cells themselves are per-core private); a line is current
as of that core's last scan.

**The drift walk.** At both final-code exits, before stub emission (the
stub's own observation loads match the metadata-free bound-field
fallback and must not be re-recorded), a fresh pass instance walks the
final module:

- A **bound-anchored surviving load** with a constant offset inside a
  listed bound field becomes a drift site: the stub observes the field
  through the current argument on every scan, and the value the compile
  saw is published as its baseline. Clang cannot attach
  `!ejit.period_const` to an atomic load — an annotated field read with
  atomic semantics (`__atomic_load_n` in source) therefore reaches the
  final module unmarked; the walk recognizes it through the bound
  metadata's field ranges, the same authority the substitution fallback
  trusts. Residue-driven survivors (`modulus > 1`) get no site (see
  Coverage).
- **Global-anchored survivors** cannot be observed at an entry (only
  bound arguments are visible there); they count into `drift_uncovered`
  with a reason — the replacement-failure taxonomy (`no-root-gv`,
  `gv-not-in-map`, `base-unresolved`, `non-const-offset`,
  `witness-out-of-bounds`, `unsupported-type`, `atomic`) plus
  `offset-not-in-field-metadata`, and, in DSAN mode, the systematic
  `fold-suppressed-dsan`: a recognized, foldable load the mode kept
  real on purpose (the field itself stays covered by the full-scope
  watch). Expect a nonzero `drift_uncovered` in every clean DSAN-mode
  compile — it is mode noise, not an annotation smell; the VERBOSE
  reason line tells the two apart. Volatile annotated loads stay out
  entirely (an observation load of our own would change the access
  pattern the program promised).
- **Full-scope enumeration**: every registered object's annotated fields
  (GV metadata, including nested struct members and expanded array
  slots; unions and bitfields are excluded at the frontend) are
  enumerated per walk — element-relative offset, DL-derived width
  (1/8/16/32/64-bit scalars only), registered instance count
  cross-checked against the IR array length — with the registered base
  resolved so instance addresses are `registryBase + instance * stride
  + offset`.

**Hook dispatch.** The mismatch hook keeps its historical name and
signature; the site's kind dispatches the protocol:

- A **drift** site records an OBSERVATION: every scan counts a sample;
  a value that differs from the last-seen baseline transfers `lastSeen`
  (a bounded 4-round CAS — under extreme multi-core flutter the retry
  gives up and under-counts rather than spins, a documented
  approximation) and counts one change; the first changed value and the
  diverging call's pointer freeze through the same CAS-elected single
  writer. An A→B→A flip entirely between two observations is physically
  invisible at any sampling rate.
- A **folded** site (the dormant protocol: unreachable while DSAN mode
  suppresses folds, kept compiled in as a safety net in case a future
  mode variant folds again) would record a MISMATCH: the first
  divergence against the baked constant freezes the seen value and the
  argument pointer; later mismatches only grow a saturating count.

**The full-scope scan.** The worker merges every compile's enumeration
into one boot-lifetime table, deduplicated by instance address — it is
independent of versions on purpose: retiring a version and resetting
these counters would destroy exactly the long-run evidence the tier
exists to collect. Each scan slice runs a second cursor over the table
with its own step budget. In DSAN mode nothing is folded, so nothing is
folded-covered: every enumerated instance is sampled directly
(`fullscope_folded` stays 0). At the default 32 steps per ~5 s slice a
full 4096-site round takes ~11 minutes — the cadence scales inversely
with the annotated-field count.

## Output model

`ejit_dsan_dump()` prints the report NOW, synchronously in the caller's
context (owner/worker core only): one scan slice, one row per recorded
location, then the stats line, each paced with fixed 20-tick yields; a
second call while printing returns `EJIT_ERR_NOT_ACTIVE`.

**DRIFT rows** (the evidence of DSAN mode). A changed site prints its
core row at INFO plus a forensic detail line at VERBOSE; a never-changed
site prints at VERBOSE only (the stats line carries the aggregate):

```text
[EJIT-DSAN] DRIFT period=dsan_cell fn=ejit_dsan_bound_probe
  object=bound@0x82f50020 offset=0x4 src=bound1 kind=drift initial=0x0
  last=0x3 changes=1 samples=30                        <- entry stub
[EJIT-DSAN] DRIFT-DETAIL fn=ejit_dsan_bound_probe offset=0x4 first=0x3
  tier=0 gen=3

[EJIT-DSAN] DRIFT period=dsan_cell object=gEJitDsanCells@0x82f40000
  offset=0x8 instance=0/2 src=metadata kind=drift initial=0x7 last=0x17
  changes=1 samples=40                                   <- full-scope scan
[EJIT-DSAN] DRIFT-DETAIL object=gEJitDsanCells@0x82f40000 offset=0x8
  instance=0/2 first=0x17
```

`object=bound@<arg>` on a stub row names the family member that moved;
`instance=i/n` on a full-scope row pins the registered array instance.
Offsets map to source members offline via DWARF on a `-g` image
(`llvm-dwarfdump --name=<symbol> board.elf`).

**MISMATCH rows** (the dormant folded protocol — production-unreachable
while DSAN mode suppresses folds; kept rendered for the day a mode
variant folds again):

```text
[EJIT-DSAN] MISMATCH tier=0 gen=3 period=dsan_cell fn=ejit_dsan_bound_probe
  object=bound@0x82f50020 offset=0x0 src=bound1 kind=entry
  expected=0x7 first=0x9 count=12                        <- entry stub
```

**The monitored roster.** A VERBOSE dump prints every registered
annotated field — the roster for "which fields are we watching": a
`kind=drift changes=0` row is stable, `changes>=1` is unstable, and
`samples=0` means the scan cursor has not reached the site yet. Stable =
in the roster without a change row. Never in any row: fields rejected
at enumeration (compile-time VERBOSE logs only), call-site-only
bound_ptr objects (stub rows only, for the instrumenting version's
lifetime), annotated globals in never-compiled modules, and fields the
frontend excludes (volatile, union, bitfield).

Stats lines: the `drift:` line carries the live evidence:
`entry_checks` (scans served, aggregated through the display mirror),
`entry_sites=<used>/<cap>` (the site-budget watermark; a ` FULL` marker
and `entry_sites_dropped=` answer "was the budget enough" — sizing
sufficient means no FULL and a watermark well under the cap),
`entry_folded_sites`,
`entry_drift_sites` (every published drift site), `entry_drift_changed`
(sites with a frozen record), `entry_drift_checks` (drift observations),
`fullscope_sites=<n>/<cap>` (FULL marker), `fullscope_folded`,
`fullscope_changed`, `fullscope_samples`, `fullscope_sweeps` (completed
passes over the full-scope table) and `fullscope_cursor=<pos>/<n>` (the
current sweep position — the worker-scan progress percentage),
`drift_uncovered` (includes the
expected `fold-suppressed-dsan` noise in DSAN mode), `drift_dropped`.
A `probe:` line with the dormant folded tier's aggregates (`versions`,
`staged`, `watches`, `checked_active`, `checks`, `mismatch_samples`,
`rate`, `recorded`, `uncovered`, `dropped`, `blocked_root`, `retired`)
appears only when that tier has something to report — never in no-fold
DSAN mode.

`ejit_dsan_rotation_status()`: read-only, any core, any time. The
header, the per-slot lines, and the per-core lines all print at INFO
(and are throttled like every other dump loop):

```text
[EJIT-DSAN] rotation slots=2/192 sites=8 drift_sites=8
[EJIT-DSAN] rotation slot=0(ejit_dsan_bound_probe) bound=1 sites=2 scans=4521
[EJIT-DSAN] rotation slot=1(fn_c) bound=2 sites=6 scans=3310 inflight=43/128 core=16
[EJIT-DSAN] rotation core=16 slot=1(fn_c) bound=2 rank_next=1
  scans=43/128 sweeps=1 checks=1543
```

The per-slot line carries the per-function scan status: the aggregate
scans every core has served for it, plus — while some core is armed on
the slot — that core's in-flight progress toward the handoff budget
(`inflight=x/128 core=N`). The per-core line carries the core's active
function, its next argument rank, the scan progress toward the handoff
budget, completed sweeps, and the scans served. The live skip countdown
and watchdog are per-core private state that only changes between
scans, so they are not mirrored and not printed.

Each core publishes its diagnostic row only on a scan. The reader accepts
a row only if its sequence stays even and unchanged throughout the copy.
After four unsuccessful attempts, the core line reports
`rotation core=N snapshot=unavailable` and no partial row is used for
in-flight progress. This does not mean the core has stopped scanning.
The dump sums the atomic per-core check counters independently of row
availability; it is not a simultaneous snapshot of all cores.

## Coverage and contract

**Business immunity (the v4 contract).** An DSAN-mode version never
bakes an annotation-driven value: the business computation always runs
on the real, loaded data, so a wrong annotation (or a broken pointer
family) costs performance, never correctness. The evidence answers
"which annotations lie": a field with `changes>=1` moved; the observed
value itself is what the business computed with.

Entry-stub coverage: every function's OWN bound records — every bound
argument (rank rotation), every field of the argument, uncapped — with
a constant offset (`modulus == 1`) and a width the hook can observe
(1/8/16/32/64). Full-scope coverage: every annotated field of every
registered object, sampled directly (nothing is folded-covered in DSAN
mode). Not covered: volatile annotated loads; residue-driven bound
addresses (`modulus > 1`) — under no-fold these lose their only
evidence channel (the fold-time residue watch), a known v4 regression
until residue-enumerated surviving sites exist; annotated fields wider
than 64 bits or non-scalar; registered objects whose base cannot be
resolved at walk time; bound-anchored annotated loads owned by a
non-entry function (a callee formal — no stub observes them and no
worker watch exists; they surface only as VERBOSE drift lines); the
sampling blind spots (A→B→A between two observations; the skip cadence
between scans). Clang's frontend excludes unions, bitfields and
volatile fields from the annotation, and nested struct members ARE
enumerated (element-relative offsets) and resolved (recursive layout
descent).

The product contract for bound pointers is unchanged (heap memory,
lifetime spanning the version, updates coherent across cores) plus the
family rule the evidence reports. A family break no longer poisons the
business result — the calls keep returning the REAL values, and the
stub's DRIFT row names the member that moved.

## Board smoke

Link only `ejit_test/ejit_dsan_sre_test.c` with normal spec5 build flags
(board-only demo; not enrolled in `build.sh ALL_TESTS`). The EJIT-DSAN
runtime entry symbols are lipo GC roots (`ejit_dsan_dump`,
`ejit_init_dsan`, `ejit_dsan_rotation_status`,
`__ejit_dsan_gate`, `__ejit_dsan_mismatch`) — verify the trimmed image still defines them
(`nm -g board.elf | grep ejit_dsan`). No new external symbols were added
by the drift observer. The engine also defines the two hooks itself when
loading a specialization (pipeline-emitted references, the same class as
the libcalls), so the bare-metal symbol provider does not have to expose
them.

1. Core 6: `test_ejit_dsan_start` — initializes with the entry mode
   (`ejit_init_dsan`; PGO off).
2. Core 16: `test_ejit_dsan_sample` — worker-probe demo (waits for the
   global probe's compile; the annotated loads survive unfolded).
3. Core 6: `ejit_dsan_dump` — the drift stats line shows
   `entry_checks=0` (the bound probe has not compiled yet),
   `fullscope_sites=0/4096` (the
   probe's loads are residue-indexed — the documented residue
   regression), and `drift_uncovered=2` (the two surviving loads:
   expected mode noise).
4. Core 16: `test_ejit_dsan_bound_sample` — compiles the bound probe
   from the family exemplar (FamilyA, scale=7, probeBias=0); calls
   return the real 7·input+1.
5. Core 16: `test_ejit_dsan_bound_inject` — 6600 calls (one interval plus
   margin) with the divergent
   member FamilyB. Every call returns the REAL computation (9·input+1):
   the wrong-answer symptom is gone by construction; the stub's scans
   record the family break as drift evidence instead.
6. Core 16: `test_ejit_dsan_drift_inject` — moves FamilyB's probeBias
   (read with atomic semantics) to 3 and calls 6600 times: every call
   returns the REAL value (9i+1+3).
7. Core 16: `test_ejit_dsan_drift_fullscope_inject` — changes cell 0's
   `slot5[2].value` to 23. No row follows: this demo shape seeds no
   full-scope sites (see step 3).
8. Core 6: `ejit_dsan_dump` (after ~10 s, two scan slices) — one stub
   `kind=drift` row for the bound scale field
   (`object=bound@<FamilyB> offset=0x0 initial=0x7 last=0x9
   changes>=1`, its samples growing one per skip interval), one stub
   `kind=drift` row for probeBias (`offset=0x4 initial=0x0 last=0x3`),
   NO `kind=entry` row (the folded protocol is dormant), and the stats
   reflecting `entry_drift_sites=2 entry_drift_changed=2
   entry_drift_checks>0` with the
   full-scope counters at zero (no seeded sites in this demo shape).
9. Any core: `ejit_dsan_rotation_status` — header with
   `drift_sites=2`, per-slot lines with `scans=` (and `inflight=` while
   served) at INFO, per-core `scans=/sweeps=/checks=` lines.

Reboot before repeating; the injection commands are diagnostic-only.
