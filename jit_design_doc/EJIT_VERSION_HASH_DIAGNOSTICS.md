# Preserved-dimension PGO and multiversion code hashes

## Purpose

Separate dimension preservation from physical code sharing when investigating
multicell performance. `ejit_init_pgo_preserved(config)` runs ordinary per-member
online PGO with dimension arguments left live and without cross-member sharing.
It retains the representative mode's authorized-load-only specialization policy.
The goal is parity for authorized field reads, not identical IR: ordinary
specialization also substitutes dimension arguments into control flow, stores
and calls, whereas the preserved policy deliberately keeps those uses dynamic.

The preserved policy now also evaluates authorized scalar loads rooted in a
registered global pointer, or an absolute address tied to that registration.
The compiler-provided pointee layout, field width, selected period instance and
registration must agree. Explicit bounds remain authoritative; stale or short
bounds are not rescued through another alias. Missing or ambiguous evidence
keeps the load live. For an unknown-size pointer, the existing anchored-element
witness contract applies, not arbitrary heap probing.

Only authorized load results are replaced. Integers through 128 bits, float,
double and native integral pointers are supported. An explicitly marked pointer
slot may become a constant pointer (including null) when its registration and
period dependency agree. Unmarked pointer roots remain live. Pointer values use
real dimension facts, not a representative free-dim index: freezing an arbitrary
object selection would change live stores and calls. Bounded PHI alternatives
must agree on the replacement value. Vectors, aggregates, non-native pointer
layouts, volatile and atomic reads are not admitted by this policy.

Cell/TRP arguments themselves are never replaced. This restores covered
`pointer[cell].field[slot % N]` folds without returning to ordinary argument
specialization. Different folded pointer or scalar values remain differences in
the final code identity; a candidate hash match alone does not authorize sharing.
No new product option is needed.

Flattened rows such as `p[cell * N + slot % N].field` are recognized even when
the pointee layout describes one physical element rather than an entire row.
The selected entry's real period argument establishes the row coefficient; a
matching bounded inner remainder establishes its width. Element indexing and
equivalent byte arithmetic are covered. The complete inner range, not just its
free-dim witness, must fit that row. Bare `cell * 2`, a shifted next-row access,
nonlinear dimension/remainder products and explicit short bounds remain live.
This is an additional acceptance path after the original member check fails;
it does not tighten the existing element-zero scalar witness contract.
`free_dim` promises value invariance, not a fixed runtime index. The new path
does not infer that contract for an unannotated memory-loaded index, and does
not extend scalar representative-value permissions to pointer-result folding.

Inference follows the selected entry's closed direct-call region. Unrelated
declarations, function bodies, arguments and calls no longer trigger a
whole-module size veto. A helper's inference budget only leaves its unproved
facts dynamic; it does not erase entry or sibling facts. Referenced entries,
external callers and recursive regions still require a valid closed-context
proof. The change does not promise that every formerly skipped site will fold:
its own registration, authorization and address checks still apply.

Use the same initialization entry on the compiler and business cores. Mixed
preserved/ordinary policies reject attachment instead of silently using the
worker's policy. Repeating the same entry is allowed. The C configuration ABI,
AOT wrapper ABI and required SDK symbols are unchanged. Existing init entries
retain their behavior. No new product Clang option is required.

## Board use

1. Replace `ejit_init_pgo(cfg)` with `ejit_init_pgo_preserved(cfg)` on both core 6
   and the owner cores. Keep the existing init-array, registration, activation
   and PGO lifecycle. The worker automatically enables capture.
2. Run real traffic through the existing wrapper. Every logical member retains
   its own ordinary PGO session, 64-call quota and independent T2.
3. On core 6, after warmup, call:

```c
ejit_print_version_hash_summary(NULL);
/* Print all records captured at the start of this call. */
ejit_print_version_hashes(NULL, 0, 0);
/* Or print pages of 128 records. */
ejit_print_version_hashes(NULL, 0, 128);
/* Continue with the printed next index; use the same capture generation. */
ejit_print_version_hashes(NULL, 128, 128);
ejit_print_version_hash_summary("entry_name");
ejit_print_version_hashes("entry_name", 0, 128);
```

In a shell accepting function plus positional arguments, `NULL` is `0`.
For a full dump use `ejit_print_version_hashes 0,0,0`; for a 128-record page
use `ejit_print_version_hashes 0,0,128`. Pass all three arguments explicitly.
Limit 0 prints all remaining matching records in the call's initial snapshot;
a nonzero limit is the maximum number of matching records, with no 256-row cap.
This replaces the old limit-0 default of 128 records.
Name may be null or `"*"` for all entries. Start and the printed `next` are raw
record indices, even with a name filter. Continue with the reported `next`
until `done=1`, using the same capture generation.

The limit counts version records, not functions or log lines: 128 records can
represent only 64 functions when each has one T1 and one T2. Multiple dimensions
and retries can add more records per function. There is no 64-function print cap;
the capture store remains bounded at 2,000 records. Summary counts are separate.
Detailed output now uses the existing SRE delay after each printed data line to
reduce serial-buffer drops. A full dump can be long and slow; run it after warmup
on the compiler core, not the business core. Records appended during printing
are not included in this snapshot; a later call can continue from `next`.

For ordinary-init or representative-init comparisons, enable collection on the
compiler core **before compilation** with `ejit_version_hash_enable(1)`.
`ejit_version_hash_enable(0)` stops new captures but completes issued tickets.
`ejit_version_hash_reset()` clears diagnostic records only: it does not reset
PGO, recompile cached code, or recover old hashes. Reset changes `capture`; do
not concatenate pages with different capture numbers. A reset during a page
or summary aborts that output explicitly.

These functions are retained by `lipo.py`. They do not require assembly dump
support and do not regenerate assembly through a second compiler pipeline.

## What is hashed

### Read the first line

`ejit_print_version_hash_summary(0)` now starts with a function-level T2 overview
before the existing per-entry detail. Example numbers (not a measured result):

```text
[VERSION_HASH_OVERVIEW] T2 functions=130 body_candidates=110/130 all_equal=90 partial_equal=20 different=15 single=3 unknown=2
```

- `body_candidates`: functions with at least two matching T2 entry-code bodies;
  equals `all_equal + partial_equal`, not a count of versions or actual reuses.
- `all_equal`: all captured comparable T2 members of this function have the same
  normalized entry-code hash, with at least two distinct members.
- `partial_equal`: some members match, but this function has multiple bodies.
- `different`: multiple comparable members and every body differs.
- `single`: only one comparable T2 member; no cross-member comparison yet.
- `unknown`: no T2, pending/failed/unsupported latest capture, truncated labels,
  or mixed optimization levels. It is not counted as a match or a difference.

The denominator is distinct recorded entry names selected by the name filter,
not every registered product function. T1-only names count as `unknown`.
The overview uses each member's latest captured T2 attempt (key plus dimension
names/values), so retries and older captures do not inflate the member count.
A newer failed or pending attempt does not borrow an older successful hash.
An unnamed reserved row could be a retry of any member: while such a row is
present, the overview reports named functions as `unknown`, even with a name
filter. Retry the summary after captures settle. T1-only truncation or an old
truncated dylib label does not invalidate a later complete, identified T2.
Potentially truncated T2 function/dimension identity remains `unknown` until
capture reset: a subsequent short label could be a different identity with the
same prefix, not a successful retry.
Truncated names can undercount real functions; the following line reports
truncated and unnamed records, and the existing summary reports storage overflow.

The basis is the normalized machine-code entry body from the actual link,
not the printed IR body or complete module. A match is a sharing candidate,
not semantic equivalence or confirmed physical reuse: helpers, bindings, private
state and runtime eligibility can still prevent sharing. Captured is not active
or published. The later detailed rows retain their historical-record counts.

The overview is immediately followed by the complete `all_equal` function list,
sorted by entry name, with one row per function (no 64-function limit):

```text
[VERSION_HASH_ALL_EQUAL] functions=2 evidence=body-match-only
[VERSION_HASH_ALL_EQUAL] entry=Foo t2_members=36 body_groups=1
[VERSION_HASH_ALL_EQUAL] entry=UpdateConfig t2_members=6 body_groups=1
```

These are illustrative names/counts. `t2_members` counts distinct latest
captured members, not retries or T1 records. The list follows the name filter
and excludes partial matches, different bodies, single members and unknowns
(including unsupported normalized targets). An empty list prints
`functions=0`. The list identifies fully matching observed T2 bodies, not
already merged physical functions; it uses the same candidate-only evidence as
the overview. Each output line uses the existing SRE print delay.

### Hash fields

| Field | Evidence |
| --- | --- |
| `ir_raw` | Module immediately after the actual optimization pipeline |
| `ir_norm` | Same module with dump/source names, debug information, SSA names and audit site IDs removed |
| `ir_entry_norm` | Printed entry body from that normalized module (metadata references, not all referenced node contents) |
| `entry_raw` | Actual entry symbol bytes after JITLink fixups |
| `exec_raw` | Executable blocks in that linked graph, including helpers/stubs, in address order |
| `entry_norm` | Entry bytes plus relocation evidence, with supported relocation fields normalized |

Semantic attributes, branch weights, constants and external references are not
discarded from normalized IR. Executable-block hashes exclude unmapped gaps,
rodata and GOT contents; separate stub/GOT sizes and block counts are printed.
Linked is not published: hashes do not certify publication, permissions or that
a business core executed the version. Failed/unsupported/truncated records are
explicitly excluded from comparable summary groups.

Raw code can differ solely because its linked addresses differ. Normalization
supports known x86-64 and AArch64 fixups, retains kind/addend/target evidence,
and keeps external target identities. Unsupported fixups report the kind and
offset instead of declaring equality. Internal helper addresses and literal
pointer constants can still distinguish otherwise similar code. Normalized
hash equality is diagnostic evidence, **not** a replacement for exact sharing
eligibility checks or a correctness verifier.

Normalized-code schema v2 additionally includes bounded anonymous read-only
dependency blocks from the finalized LinkGraph, including literals, validated
GOT pointer cells and standard pointer-jump stubs. Placement changes alone do
not distinguish these dependencies; contents, slices, fixups, addends and named
binding identity still do. No arbitrary process-memory probing is performed.
Writable anonymous objects, unknown code templates, dependency cycles, escaping
addends and unsupported fixups remain unavailable. Dependencies are limited to
256 blocks, depth 32, 8,192 edges and 1 MiB of cumulative entry/dependency bytes.
Do not compare v1 and v2 normalized digests across package versions. This change
improves diagnostic coverage only; it does not relax physical sharing equality.

Summary groups by entry and tier. `same_module_ir_multi_code` counts normalized
module-IR groups with multiple normalized machine-code hashes; inspect those
rows and relocations first. It is not by itself a compiler miscompile count.
`same_entry_body_multi_code` is a weaker printed-entry-body comparison: metadata
node contents and helper definitions can differ even when the entry text matches.

## Bounds and correlation

The worker-local arena holds 2,000 append-only rows, approximately 1.63 MiB
with the current 64-bit record layout. The printer reports exact storage_bytes.
Optional per-T2 folded-value snapshots have a separate, disabled-by-default
budget; see [fold snapshots](EJIT_FOLD_SNAPSHOTS.md) for actual sharing and
BASE/member field diagnostics.
130 entries x 6 cells x 6 TRPs x 2 tiers requires 9,360 rows, so the default
capture does not cover that entire workload. Retries and later generations
consume additional rows. Full storage increments `full` without
overwriting earlier evidence; it never blocks compilation. IR and assembly
texts are not retained. IR cloning and summary maps use additional temporary
memory, so arena size is not peak memory.

Automatic capture is owned by the compiler engine and stops on its destruction
or failed creation. Explicit user arming persists until explicitly disabled.
Outstanding tickets are indexed separately from retained history; disabled
compilation and failed lookup do not scan all saved records.

Each new JITDylib has a process-unique attempt suffix, even when capture is off
or full. The optimization capture issues a one-use link ticket. Retry, disable,
reset and delayed failure callbacks cannot attach new machine code to an old
IR row. Limits and failures yield unknown/unavailable evidence, never zero
hashes counted as equal.

Hashing runs on the compiler core and adds diagnostic compilation cost. There
is no added hash call or record update in business JIT code. For performance
measurements compare steady state after compilation, use the same diagnostic
settings and separately control profile-collection policy. Independent PGO
and representative PGO collect different profiles; this comparison alone does
not attribute a measured 4% regression to merging.

## Validation scope

Native tests execute 130 x 36 independently linked T1/T2 pairs, exercise 64
T1 calls per pair (299,520 calls), check live dimension arguments, assert
4,680 distinct T2 pointers, and compare captured hashes with executable bytes.
Negative tests cover full storage, reset and stale callbacks, retry identity,
disabled capture, truncated labels, real unresolved-symbol failure/retry,
and compiler/peer policy mismatch. Big-endian object compilation and lipo root
checks complement native tests; SDK final linking and real multicore board
acceptance remain separate product validation.

Preserved-pointer regressions compare ordinary and preserved policies across
360 pipeline configurations (cell 0/1/5, slot periods 5/10, known/unknown bounds,
O2/O3 and compilation tiers). Separate native runs execute 64 real T1 calls,
consume their counters in T2, execute T2 and check the original cell/slot/address
arguments. The representative stack additionally checks six-member sharing,
unequal field values, dynamic writes and deactivate/update/reactivate. These are
correctness checks, not a measurement of recovered product performance.

Flattened-row regressions pair ordinary and preserved modes for cell/TRP 0..5,
periods 5/10, known/unknown bounds, O2/O3 and equivalent byte arithmetic. The
real 64-call T1-to-T2 comparison includes the flattened-pointer form and checks
live cell/slot/address observations. Hash tests finalize x86-64 and AArch64 LE/BE
fixups before comparing literal/stub/GOT evidence, with mutation, range, cycle
and budget negatives.
