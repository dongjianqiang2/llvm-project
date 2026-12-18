# Worker-side T2 fold snapshots

## Purpose

Explain which linked T2 versions physically share code, and compare the actual
constants substituted by EJIT field folding. This is diagnostic data, not a new
merge policy, a verifier, or business-call instrumentation.

The preserved-dimension and representative-sharing modes use the same capture.
Live cell/TRP arguments remain live. Existing 64-call PGO admission, sampling,
publication and exact final-code comparison are unchanged.

## Board commands

Run on the compiler core (normally core 6), after runtime initialization and
before starting compilation. No new Clang flags or SDK binding macros:

```c
ejit_fold_snapshot_config(1, 0);       /* enable; default 64 MiB */
ejit_print_fold_snapshot_summary(0);  /* all entries */
ejit_print_fold_snapshot_diff(0, 0, 0);
ejit_print_fold_snapshot_values(0, 0, 0);
```

Shells accepting positional arguments can enter the same function names with
`1,0` or `0,0,0`. Null and "*" select all entries; a function name filters exactly.
For the two detailed printers, start is a raw version-hash row, not a function
index. Limit 0 prints all remaining rows. There is no 64-row print cap. Large
dumps are throttled; prefer a named function when investigating one mismatch.

```c
ejit_print_fold_snapshot_diff("entry_name", 0, 0);
ejit_print_fold_snapshot_values("entry_name", 0, 0);
ejit_fold_snapshot_reset();           /* diagnostics only */
ejit_fold_snapshot_config(0, 0);       /* disable and release snapshots */
```

Capture is off by default. Configuration resets the snapshot epoch. Hash reset
also clears snapshots. Enabling capture cannot recover folds from already
compiled T2 versions: use a fresh run or a legitimate configuration generation,
not fake business lifecycle changes. Capture enables version-hash storage.
Disabling snapshots does not disable separately enabled version hashes.

## Interpretation

- Summary distinguishes physical shared roots from equal normalized code hashes.
  Equal hashes are candidates, not proof that a version reused an object.
  Fully shared means all observed members in every comparable scope share a
  root. It does not imply that all registered cells/TRPs have finished compiling;
  members with only T1 or no captured T2 are outside this observation set.
- Only successful linked/reused T2 artifacts establish BASE. BASE is the first
  successful completion in a comparison scope, not the first compile started.
  Retries do not silently replace it.
- Comparison scopes separate source bitcode digest, entry, owner generation,
  period names/versions, optimization level and diagnostic reset generation.
- The latest attempt for a member determines current diagnostic coverage.
  Pending or failed rows are not successes.
- Linked is not published, active or executed. These statistics describe captured
  artifacts, not complete product execution coverage.
- Per-field output includes source site, function, global/pointer-root label,
  object-relative offset when recoverable, LLVM type and substituted value.
  Absolute addresses with no recoverable object origin report unknown offset.
- BASE_ONLY/MEMBER_ONLY means only one snapshot recorded that substitution, not
  proof that the other version still loads it. LLVM can delete or clone code.
- Value differences are observations, not a proof of the merge rejection cause.
  Equal folded values do not prove equal IR, bindings or machine code.
- Missing captures, duplicated/ambiguous sites, budget exhaustion and resets are
  explicit. They must not be interpreted as identical empty snapshots.
  If optimization loses a site's origin, its actual folded value is retained
  as site=0/ambiguous instead of inventing a matching source field.

## Cost and lifetime

Only compiler-side folding records values; no extra load, counter or branch is
inserted into generated business code. Printing reads saved constants, never
current business memory. It remains usable after the original configuration
storage changes.

The budget is conservative accounting for snapshot-owned records and strings,
not an RSS or LLVM heap limit. Default 64 MiB; range 1 KiB through 1 GiB.
In-progress capture reserves capacity before allocation; readers keep their
reservation across reset until the last reader releases it. Insufficient
capacity rejects capture, not compilation.
Each compilation can retain at most 8 MiB / 16,384 field records. The separate
version table has 2,000 rows (`VersionHashCapacity` in `EJitVersionHashes.h`).
Truncation is reported rather than evicting BASE silently.
LLVMContext-owned metadata, temporary compiler structures and print-time copies
add memory beyond the snapshot-data budget. Detaching private metadata does not
necessarily release its allocation until the LLVM context is destroyed.

Capture adds compile time, allocations and memory traffic on the worker. Printing
also consumes compiler-core time and output bandwidth. Business hot-path work is
unchanged, but total system impact is not zero.

Private site metadata is removed before final IR identity and code generation.
Tests compare enabled/disabled final IR and cover snapshots independently of
PGO quota and representative lifecycle tests.
