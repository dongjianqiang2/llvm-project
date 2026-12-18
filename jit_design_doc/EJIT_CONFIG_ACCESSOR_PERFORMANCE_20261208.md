# Configuration Accessors: Preserved-Dimension Performance Follow-up

Date: 2026-12-08

## Scope and baseline

This follows the sanitized static-trace, pointer-configuration accessor, static
capacity, and unbound-context examples supplied for the v14 investigation.
The fixtures model those patterns; they are not the confidential product source.

The before binaries were frozen from base `cfbf5f297283fa468977dcaf6d9ae8af04ef1135`.
The corresponding representative-sharing baseline was
`08250f6f33541a1b2b5b42deb81bd5868a75dda9`. Thus "old preserved" below means the
version immediately before this change, not the original v14 product package.

No product claim is made that the reported 7-8 percentage-point gap has closed.
These are native AArch64 function-body measurements, excluding product wrappers,
dispatch/cache lookup, scheduling, and the complete workload mix.

## Two confirmed opportunities

### 1. Pointer-returning accessors broke the field proof

```cpp
static const Config *get_cfg(unsigned cell, unsigned trp) {
  return &published_cfg[cell].trp[trp];
}

const Config *p = get_cfg(cell, trp);
if (p->enable == 1) {             // authorized period-constant field
  result += input * p->gain;      // authorized period-constant field
}
```

When the accessor survived AOT inlining, ordinary specialization folded the
two fields but preserved-dimension evaluation stopped at the call result.
The fixture deliberately uses `noinline` to exercise this boundary. If the
product accessor is already inlined, this particular defect does not explain
that product entry's performance gap.

The preserved evaluator now follows a closed, direct, single-block accessor's
pointer return. It does not replace the call's arguments or returned pointer
with a representative member's address. Existing all-caller argument proofs,
registration, lifecycle, field authorization, and bounds checks remain required.
Accessors containing calls, writes, volatile accesses, stack allocations, or
unresolved provenance are not given this new return alias. The walk is bounded.

### 2. A dead accessor call survived successful field folding

After the fields became constants, the accessor's result could be unused while
the call itself remained. Preserved code then still computed cell/TRP addresses
inside a call whose result was no longer needed.

After final folding/root materialization, modules with used local helpers now
run LLVM's `PostOrderFunctionAttrsPass`, followed by the existing cleanup passes.
LLVM, not the EJIT annotation alone, must prove the call removable. Writes,
volatile reads, opaque calls, and non-returning helpers remain observable.
This does not force inlining and does not add another full O2/O3 pipeline.
There is no additional EJIT field-reading pass after terminal root baking.

The cleanup applies to ordinary and preserved final pipelines. Tier-1 retains
its existing instrumentation pipeline; the shared Gen/Use prefix receives the
same return-witness analysis before the profile is generated or consumed.

## Native measurements

Host: AArch64 Neoverse-N2, O2, NEON enabled, SVE disabled, CPU 60 pinned.
The server was shared; other regression/build work was restricted to CPUs 0-7.
Three processes per input regime, two compilation orders/placements, four timed
cell/TRP combinations, 12 alternating forward/reverse timing rounds per variant.
All variants were checked against the same AOT reference.

Each JIT variant executes 64 real instrumented calls, synthesizes the real
counter/profile data, builds T2, checks its outputs, and measures the actual
linked T2 entry. Captured machine bytes come from the executed address, not
from regenerating assembly from the dumped IR. A separate heterogeneous check
executes all 36 cell/TRP combinations in both modes.

Warm input storage uses 64 frames (16 KiB); wide input storage uses 16384 frames
(4 MiB). These sizes describe allocated storage, not unique bytes read per call.
The following are medians in ns/call; do not convert them into product gains.

| Pattern | Old preserved | New preserved | Ordinary, same new pipeline |
| --- | ---: | ---: | ---: |
| Direct configuration `if` | 2.037 | 2.033 | 2.035 |
| Compound configuration condition | 2.040 | 2.035 | 2.034 |
| Configuration-derived loop bound | 2.356 | 2.353 | 2.349 |
| Pointer-returning accessor | 5.830 | 2.037 | 2.036 |
| Root null guard | 2.039 | 2.036 | 2.036 |
| Element null guard | 2.038 | 2.037 | 2.037 |
| Static capacity checks, offsets 5/95 | 7.281 | 7.285 | 7.284 |
| Trace gate inside the loop | 2.038 | 2.036 | 2.040 |
| Equal pointer-choice fields | 2.038 | 2.033 | 2.036 |
| Ordinary unbound input guard, negative control | 5.677 | 5.681 | 5.681 |
| Dynamic configuration-table element | 2.812 | 2.809 | 2.462 |
| Different fields on two pointer-choice arms | 2.987 | 2.987 | 2.361 |
| Compound equal choice with loop bound | 2.354 | 2.351 | 3.027 |
| Scalar-returning accessor, known ordinary limitation | 2.685 | 2.035 | 2.912 |

For the pointer-returning accessor, the wide-input result is
6.169 -> 3.002 ns for preserved, versus 2.996 ns for ordinary.
An intermediate build with only the field-proof fix measured about 3.36 ns
warm: deleting the dead call is a separate, measurable improvement.

Across the full 16-pattern suite, 12 patterns have byte-identical ordinary and
preserved entry bodies in all 48 comparison pairs per pattern. The repaired
accessor produces 48-byte entries in both modes; previously its preserved entry
was 172 bytes. This comparison concerns entry bodies, not the entire module or
every helper's emitted bytes.

Construction/check timings include T1, 64 executions, T2, verification, and dump
I/O, so they are not a pure compiler CPU benchmark. The preserved accessor's
median changed from 22.881 to 20.052 ms. Single-entry cases do not run the new
interprocedural attributes pass. No business-call diagnostic work was added.

## Validation

- Base: 1094 passed, one existing configuration skip.
- Sharing stack: 1498 passed, three existing configuration skips.
- The six normally disabled tests in each build were also run separately: all 12 passed.
- Five shuffled focused repetitions passed in each build.
- New return-proof test: positive/negative cases at cell 0/5 and Baseline/T1/T2;
  conflicting callers, a real function-address escape, dynamic arguments,
  writes, volatile roots, and unregistered roots remain conservative.
- New post-fold cleanup test: ordinary/preserved and Baseline/T1/T2; pure and
  readonly unused calls disappear only in final pipelines, while effectful and
  non-returning calls survive.
- Existing alias-permission, stale/bounds, pointer/select/PHI, and real-64-sample
  tests passed. The new positive return-witness fixture failed before the fix.
- Exact final-identity matrix: 6 cells x 6 TRPs, equal fields -> one identity;
  all-distinct fields -> 36 identities. Frozen capture remains complete.
- Three additional fresh shuffled pressure rounds each passed the concurrent
  and mixed-sharing 130-entry x 6-cell x 6-TRP cases: 4680 logical ready T2s,
  131 sampling sessions including the injected retry, and 8384 real T1 dispatches
  (131 x 64). Sampling, publication, retry, and independent fallback assertions passed.
- Twelve relevant big-endian objects and existing lipo root/retention checks passed.

The frontend, public ABI, sampling limit, scheduler, merge policy, and lipo
public-entry list did not change. LLVM IPO is already a declared/runtime-package
dependency. Product BE final linking and physical multicore board acceptance
were not performed here.

## Remaining differences and next evidence

The four non-identical patterns must not be hidden in an average:

1. Dynamic element reads keep a genuine runtime index and member address.
2. Unequal choice arms cannot be replaced by one common constant. Per-arm
   constants/select formation is a separate possible optimization, not a reason
   to freeze both arms to the representative value.
3. Compound equal choices have no remaining configuration loads in either mode,
   but ordinary retains a short vector loop while preserved has an unrolled
   reduction. Preserved is faster in this fixture; the ordinary pipeline is not
   an absolute performance ceiling.
4. An ordinary scalar-returning helper still lacks the selected entry's period
   contract for an absolute field load. Preserved folds it. This pre-existing
   limitation is not the cause of preserved being slower and was not widened
   in this change.

Unbound `const void *` data remains runtime data in both modes. Changing the C
pointer spelling alone does not authorize folding or establish object lifetime.

For the product follow-up, compare the same hot entries at the exact tested
revision, including actual T2 bytes and surviving calls/conditions, not only the
count of marked loads. If the hot bodies already match, investigate wrapper,
dispatch, call-chain and code-layout/cache costs separately. A synthetic 12/16
byte-match result cannot establish that the product's 7-8 points are eliminated,
nor can it establish the product's approximately 90% merge rate.

## Artifacts

Server root:
`/home/chen/chen/workspace/ejit-local-support/preserved-version-hash-20261130/perf-config-extremes-20261208`

The directory retains source/reference fixtures, frozen before/intermediate/final
binaries, AOT objects, all timing CSVs, actual entry bytes, final IR, correctness
logs, full-suite XML/logs, pressure properties, BE/lipo logs, source hashes,
`summary.json`, and machine-checked `final-results.json`.
