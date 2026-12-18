# Preserved select witnesses: validation and timing

Date: 2026-12-08. Scope: PR281 baseline and PR282 representative/hash-merge stack.

## Change

- Handle pointer PHIs simplified to `select`, including selects of pointer
  roots, selects of registered slots, and correlated pointer/offset selects.
- Replace a field only when every eligible live alternative gives the same
  value. Different values and unauthorized/unreadable alternatives stay live.
- Preserve real cell/TRP arguments. Scalar free_dim does not choose a live
  pointer arm. Existing traversal/witness limits and exact sharing remain.
- Distinguish an explicitly registered object's start from an adjacent
  object's one-past address. Overlapping bounds, stale registrations and
  actual one-past pointers remain checked.
- No frontend option, wrapper ABI, public C API or lipo export changes.
  Rebuild the EJIT runtime; this patch does not require replacing Clang.

## Verification

- Baseline: 1,091 passed, one existing configuration skip.
- Representative stack: 1,494 passed, three existing configuration skips.
- All 12 normally disabled microbench tests also passed.
- Five shuffled focused rounds per branch; five fresh capture/rejoin rounds.
- Native-target O2/O3 regression, actual 64-call T1 profiles and T2 execution,
  130 entries x 6 cells x 6 TRPs, concurrent callers, mixed sharing and retry
  paths passed. No scheduler, quota or publication policy was changed.
- Twelve big-endian EJIT objects compiled; both branches passed lipo checks.
- Eleven existing six-cell exact-identity scenarios had identical old/new
  group counts. Seven retained one group; four retained six groups.
- New select fixture: 36 equal members form one exact identity; 36 distinct
  field values remain 36 identities. This is not permission to merge unequal
  constants or observable pointers.

## Controlled timing

Actual AArch64 Neoverse-N2 machine code, pinned to CPU 60. O2, audit enabled,
64 real T1 calls per profile, then separately linked T2. Execution results
checked against the reference for all 36 members, including different field
values. No compilation, capture or printing is in the timed region.

Old uses optimizer sources at `f1dfcc148` in the previously verified frozen
executable, with common runtime support held fixed. New uses `d0675e3a2` plus
this patch. The ordinary-specialization reference is measured in both builds;
its folding policy is deliberately unchanged. This is a controlled optimizer
comparison, not a comparison of complete product releases.

Three fresh processes per build and input set; two compile orders/placements;
12 interleaved forward/reverse rounds; identical checksum-checked workloads.
14 completed processes, 2,688 verified T2 captures and 9,216 paired rounds,
zero correctness/profile/capture errors. An extra 576-T2 preflight also passed.

Median ns/call with hot 16 KiB input. Lower is better. Independent medians
are shown; ratios in the raw report are medians of paired ratios.

| Scenario | Old preserved | New preserved | Ordinary reference |
|---|---:|---:|---:|
| Direct configuration if | 2.014 | 2.015 | 2.015 |
| Compound configuration if | 2.014 | 2.016 | 2.014 |
| Configuration-derived loop bound | 2.365 | 2.364 | 2.363 |
| Equal PHI/select roots, then if | 5.962 | 2.014 | 5.667 |
| Equal PHI/select roots, compound if + loop | 8.562 | 2.362 | 8.481 |
| Different selected gain (negative control) | 5.962 | 3.059 | 5.668 |
| Configuration plus genuinely dynamic field index | 2.997 | 2.869 | 2.516 |
| Static trace gate | 2.015 | 2.014 | 2.013 |

With 4 MiB rotating input, equal-select if measured 6.625 / 3.001 / 6.418
ns, and equal-select compound if measured 9.260 / 4.100 / 9.415 ns in the
same old/new/ordinary order. The dynamic-index case was 3.872 / 3.737 /
3.571 ns. Common configuration-only cases remained approximately equal.

## Interpretation and limits

The two equal-select cases now have zero marked configuration loads and no
configuration branch in final T2; only the input computation remains. The
different-gain control still has one dynamic marked load. The genuinely
dynamic-index control also retains its load, as required.

The current ordinary reference still misses the equal-select folds (two or
four marked loads). Its slower result here is a known reference limitation,
not evidence that preserving dimensions is inherently faster. The patch
improves the measured preserved cases without changing that reference.

The dynamic-index case remains about 14.5% slower than ordinary with hot
input, and about 4.7% with rotating input. This patch does not erase every
runtime addressing cost. Measurements exclude wrapper/admission overhead and
are not product board acceptance, a prediction of the seven-point product
gap, or proof that the observed product 90% sharing rate is unchanged.
Constructed and existing sharing regressions show no decline.

Server artifacts under `ejit-local-support/preserved-version-hash-20261130`:
`select-*.log/xml`, `select-merge-probe-20261208`, and
`perf-select-if-20261208` (source/binary hashes, frozen old executable,
per-version final IR, real linked entry bytes, CSV and summaries).
