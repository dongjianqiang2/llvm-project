# Ordinary select field folding and three-way comparison

Date: 2026-12-08

This follows `02decf7a5` (preserved select folding) and is synchronized to
PR281 (`codex/spec5-preserved-version-hashes`) and PR282
(`codex/pr230-version-hash-stack`, previously `2b5d41d1d`).

## Fix and scope

Ordinary specialization also missed equal fields behind pointer PHIs/selects.
Its bounded witness entry point only collected integer PHIs, although the
shared address evaluator already understood selected pointer and select arms.
The native O2/O3 regression failed for ordinary mode before this change.

The ordinary entry point now collects pointer PHIs and scalar-condition
selects. Pointer and offset selects using the same condition take correlated
arms. Every enumerated arm must resolve through the existing registered-field
authorization and bounds checks and yield the same scalar constant. Different
values, unresolved arms and invalid accesses stay live. A free_dim scalar
witness cannot silently select only one live pointer arm. The existing
16-witness and bounded traversal limits remain in force.

Production changes are confined to `tryReplacePhiWitness` in
`EJitFieldFoldSupport.cpp`. No new pipeline, frontend option, public ABI, lipo
export, sampling quota, taskpool scheduler or merge policy is introduced.
Rebuild/relink EJIT; the business Clang and business objects need not change
for this patch.

## Timing method

- Same eight read-only configuration/if fixtures as the preceding comparison.
- Old preserved: frozen executable using optimizer `f1dfcc148`; it is not
  relinked against new internal class layouts. New preserved and ordinary:
  `02decf7a5` plus this patch. Old ordinary is retained as an additional control.
- Native AArch64 Neoverse-N2, CPU 60, O2, AdvSIMD with SVE disabled.
- Actual instrumented T1, exactly 64 executed samples, synthesized profile,
  actual linked T2, and reference/checksum checks, not IR-only simulation.
- 14 processes, 2,688 captured T2s and 9,216 interleaved timing rounds.
  Includes heterogeneous correctness checks over all 6 cells x 6 TRPs.
- Three repetitions per build/data span, two compilation orders/placements,
  forward/reverse execution order, and an unchanged AOT timing control.
- Warm input storage spans 16 KiB; wide storage spans 4 MiB. These are input
  address spans, not dimension counts or exact bytes read by each function.
- Values below are medians in ns/call. Lower is better. Timing excludes
  compilation, dumping, wrapper lookup and scheduling. This is not board or
  whole-product performance.
- Ordinary itself changed. Do not normalize old preserved to old ordinary
  and new preserved to new ordinary and label both one common reference.

## Warm results

| Fixture | Old preserved | New preserved | Fixed ordinary |
| --- | ---: | ---: | ---: |
| Direct config if | 2.014 | 2.015 | 2.015 |
| Compound config if | 2.014 | 2.015 | 2.013 |
| Config controls loop bound | 2.364 | 2.364 | 2.363 |
| Equal pointer choices + if | 5.961 | 2.015 | 2.015 |
| Equal pointer choices + compound if + loop | 8.560 | 2.360 | 3.025 |
| Different pointer-choice field values | 5.961 | 3.065 | 2.462 |
| Truly dynamic field index | 3.005 | 2.863 | 2.516 |
| Static trace gate | 2.015 | 2.015 | 2.014 |

For comparison, old ordinary took 5.667 ns for the simple equal-choice case
and 8.480 ns for the compound equal-choice case. The ordinary repair therefore
improves both reference cases, not just the preserved mode.

## Wide results

| Fixture | Old preserved | New preserved | Fixed ordinary |
| --- | ---: | ---: | ---: |
| Direct config if | 2.996 | 2.986 | 2.984 |
| Compound config if | 3.006 | 2.984 | 2.968 |
| Config controls loop bound | 4.158 | 4.143 | 4.145 |
| Equal pointer choices + if | 6.581 | 2.988 | 2.965 |
| Equal pointer choices + compound if + loop | 9.246 | 4.160 | 4.761 |
| Different pointer-choice field values | 6.582 | 3.882 | 3.287 |
| Truly dynamic field index | 3.876 | 3.809 | 3.635 |
| Static trace gate | 2.978 | 2.993 | 3.005 |

## Final IR and actual machine code

Both equal-choice fixtures now have zero marked configuration loads and zero
pointer loads in both new modes. Different field values retain their dependent
load; the truly dynamic field-index control also retains its load.

The simple equal-choice case has identical actual linked entry bytes in all
48 ordinary/preserved pairs (48 bytes each). This compares executing T2
memory, not assembly regenerated from dumped IR.

The compound case is **not** byte-identical: all 48 pairs have ordinary
64-byte entries versus preserved 60-byte entries. Actual disassembly shows
ordinary retaining a short vector loop with `subs` / `b.ne`; preserved has
an unrolled vector reduction without that loop branch. Neither still reads
the configuration. The faster preserved result is consistent with this
remaining loop-optimization/code-shape difference. This patch does not add a
second full optimization pipeline to force instruction-shape parity.

Equal field-fold coverage does not imply identical downstream optimization or
timing. Dynamic-index and different-value controls still show differences.
These measurements do not establish recovery of the product's seven-point gap.

## Validation

- Configured native suites: base 1,092 passed / 1 existing configuration skip;
  stack 1,495 passed / 3 existing configuration skips. No failures in final runs.
- All 12 normally disabled microbench tests passed when explicitly enabled.
- New ordinary direct-pass matrix: 26 little/big-endian positive/negative
  combinations. Full native pipeline matrix: both modes, simple/compound
  conditions, equal/different fields, cells 0/5, O2/O3 (32 combinations).
- Five shuffled focused rounds per branch and five fresh capture/rejoin runs.
- Actual 64-sample T1-to-T2 coverage, including the timing harness, passed.
- Formal 130-entry x 6-cell x 6-TRP tests, plus three additional fresh rounds
  of both concurrent and mixed-sharing pressure cases, passed. Each extra
  case published all 4,680 logical finals and recorded 131 sampling sessions
  with 8,384 real T1 dispatches (131 x 64). Injected T2 failure/retry and
  cleanup assertions remain enabled. No permission-preparation failures.
- All 11 six-cell old/new exact-identity grouping scenarios retain the same
  group count (seven one-group cases, four six-group cases).
- Select sharing matrix: 36 equal cell/TRP members form one identity; 36
  distinct field values stay distinct. This is synthetic merge coverage,
  not a measurement of the product's approximately 90% merge rate.
- Six big-endian EJIT objects per branch compiled; ELF endianness and both
  lipo regression scripts passed. Builds were serialized and limited to -j8.

One initial stack run exposed a test-fixture issue: a concurrent caller treated
a no-pointer/no-token `OffMode + readyButNotShareable + fastPathTerminal`
result as fatal, then abandoned its remaining identities. The existing retry
exception was limited to mixed/private-member tests. The fixture now retries
that exact cold-peer fallback for shared members too, keeps the original
deadline/final-count/quota assertions, records retries, and additionally
asserts zero execute-preparation failures. Runtime code is unchanged. The
first failed log/XML are retained. The three extra pressure rounds completed
without encountering that rare fallback again; they are not claimed as a
deterministic replay of the original race.

## Evidence

Server root: `/home/chen/chen/workspace/ejit-local-support/preserved-version-hash-20261130`.

- `ordinary-select-*.log`, `ordinary-select-*.xml`: build and regression logs.
- `ordinary-select-first-stack-pr230-tests.*`: original fixture failure.
- `ordinary-select-merge-probe-20261208/summary.json`: old/new grouping counts.
- `perf-ordinary-select-if-20261208/`: unchanged fixture sources, frozen old
  binary identity, source hashes, final IR, actual linked entry bytes, raw
  timings, summaries, and machine-code pair comparison.
- `ordinary-select-tested-{base,stack}.sha256`: tested working-patch identity.
