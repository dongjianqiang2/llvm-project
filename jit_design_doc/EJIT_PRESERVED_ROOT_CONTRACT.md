# Preserved-dimension root and field folding

This policy retains live cell/TRP arguments. It is independent of physical
version sharing: a folded value belongs to its logical version, and unequal
final identities must still use different physical code.

## Stable roots and fields

- A directly registered period-pointer slot may be materialized without a
  per-load may_const tag, matching the existing ordinary specialization
  contract. Reading this common slot does not select a member, so it needs
  neither a same-named entry dimension nor an instance in the specialization
  context. The named registration and metadata shape must match; native
  pointer representation, byte order and explicit slot bounds remain checked.
- Registration is an application stability contract, not an observation that
  arbitrary memory happens to have the same value during compilation. The
  existing deactivate/update/reactivate protocol still applies to updates.
- A missing tag on an intermediate pointer load can be recovered from the
  registered pointer-field layout. The slot must satisfy member selection,
  field width and bounds checks at real dimension values. A scalar free_dim
  witness must not choose which live pointer is returned or passed onward.
- The child load still needs its own field authorization and readable extent.
  Stable pointer identity does not make every child field constant.
- The stable common base may become constant. Derived live addresses,
  stores, call arguments and cell/TRP values are not replaced by a member's
  instance address.

## Ownership across optimization rounds

Fold authorized fields before materializing their registered roots. A root
with unresolved derived authorized reads remains in IR so later rounds cannot
lose its owning registration and borrow a different alias's field permission.
Follow proven closed helper aliases; defer pointer escapes, opaque helper
contexts and exhausted use-graph budgets. A stale owning pointee descriptor
cannot be rescued by another registration with a different base.

After the last field-folding round, a terminal root-only phase materializes
validated registered pointer slots even if a derived field remains dynamic.
It records the replacement in the value snapshot (and the representative
stack's frozen identity), then runs ordinary LLVM cleanup only. No EJIT field
witness evaluation may follow this phase: root provenance is no longer
available. Live indices, pointee reads and escaping instance addresses are
not replaced with representative values. T1 instrumentation is unchanged;
this terminal phase runs for Baseline and profile-use T2.

## Pointer PHI witnesses

Preserved folding accepts bounded acyclic pointer PHIs as address witnesses,
alongside integer PHIs. Each reachable predecessor retains its own registered
root, field authorization, readable extent and alignment proof. PHIs in the
same block select the same predecessor, including correlated pointer/offset
pairs. The field folds only if all authorized alternatives produce the same
constant. This includes InstCombine's equivalent form that sinks the pointer
load below a PHI of registered slots. Only simple pointer loads are traversed;
ordinary scalar loads remain value boundaries, and pointer-slot selection uses
real dimension facts rather than scalar free_dim witnesses.
Different values, missing registration, stale/short/null roots,
ambiguous registrations, loop-carried PHIs and exhausted budgets remain
unfolded. The ordinary specialization PHI policy is unchanged.

### Selects produced by CFG simplification

The preserved pass also enumerates scalar-condition selects, including
`select(load @a, load @b)` and `load(select(@a, @b))`. Selects using the same
condition take correlated arms, including pointer/offset pairs. Each arm
retains its owning-root checks; only equal field results replace a load.
Only real dimension facts may eliminate an arm. A scalar free_dim marker
does not authorize freezing a pointer choice. Live dimensions, stores and
escaping addresses are not rewritten by this comparison. Combined PHI/select
enumeration retains the existing 16-witness and bounded traversal limits.

An explicit named registration beginning exactly at its current pointee
distinguishes a legitimate adjacent object from the preceding object's
one-past address. Other overlapping/containing bounds still apply, as do the
owning registration's full range checks. Without that exact registration,
one-past pointers remain rejected and cannot borrow neighbor or allocator
bounds. This does not relax unknown-root or stale-registration handling.

Coverage includes direct select forms, correlated and independent conditions,
real-dimension versus free_dim conditions, different values and invalid roots,
and the complete native-target O2/O3 pipeline. The representative stack also
compares final exact identities for 6 cells x 6 TRPs: equal fields form one
group, while 36 different field values remain 36 independent identities.

The v14-shaped static object reads at byte offsets 5 (i8) and 95 (i16,
align 1) already fold in the existing pipeline, including dependent branch
cleanup, in both modes and byte orders. Those shapes alone do not reproduce
the two reported zero-fold product entries. Their entry context, metadata,
registration and rejection reason are still needed to identify that cause.

## Entry references

For the selected exported entry, llvm.used/llvm.compiler.used are retention
references, not additional execution contexts. Remove those references and
bounded trivially dead internal caller chains before preserved analysis.
Keep real incoming calls, recursive contexts, observable function pointers
and retained callers subject to closure checks. Ordinary specialization is
unchanged. No new wrapper ABI, frontend flag or SDK callback is required.

## Missing dependencies and diagnostics

Do not infer a missing TRP dependency from an equal numeric cell instance.
For a validated owning pointer root without a matching entry dimension, reuse
the ordinary constant-address and lightweight scalar-witness contracts. Real
argument values may prove an element address without replacing the argument
in IR. An established scalar free_dim witness may prove a field value, but
cannot freeze a pointer-valued selection. Unknown runtime indices stay live.

This is compatibility with ordinary folding, not a new registration or SDK
requirement. Explicitly bounded field reads still use their existing strict
entry contract. Non-pointer objects and bound-pointer dependencies are not
changed. The legacy constant-offset field path retains its historical field
offset authorization; the lightweight path additionally checks pointer layout
and field width. The owning-root proof, full-map ambiguity checks, stale-base
and explicit alias bounds remain in effect.

Tests compare ordinary/preserved root reads and direct field reads for fixed,
real-dimension, runtime and free_dim indices, including explicit-bounds
negatives. Non-inlined helper coverage records its existing ordinary limits
separately; it is not a claim of parity for every opaque helper context.
Executable coverage checks a missing-entry-period root through T1, exactly
64 sampled calls and profile-guided T2, retaining live call arguments and
addresses.

The preserved-fold-summary distinguishes marked fields (marked/folded) from
additional stable pointer replacements (stable_pointers). Root rejections use
root_ prefixed reasons, including unresolved-derived-access, without counting
them again as failed may_const sites. Missing dependency, missing entry period
contract, stale root and child authorization failures remain distinguishable.
The terminal phase reports preserved-root-finalize with stable_pointers;
earlier unresolved-derived-access counts are intermediate, not final IR counts.

Native tests and big-endian object checks are not product board acceptance
and do not quantify recovered performance.
