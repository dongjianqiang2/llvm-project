# Preserved-Dimension Folding and Diagnostics

`ejit_init_pgo_preserved` keeps live cell/TRP arguments in the generated code.
The representative mode uses the same folding policy, then compares complete
prepared-code identities before sharing physical Tier-2 code.

## Pass Boundary

The optimizer selects exactly one field pass at each existing specialization
point: `EJitStructFieldPass` for ordinary specialization, or
`EJitPreservedFieldPass` for preserved dimensions. The latter owns its member
facts, closed-call-region inference, PHI reachability and rejection statistics.
It cannot fall through to ordinary pointer-root replacement.

Both use `EJitFieldFoldSupport` and the private field-fold utilities for metadata,
borrowed views, address evaluation, authorization and memory checks. Audit
instrumentation and representative frozen-value recording remain shared.
Pass placement, repetition and analysis invalidation are unchanged. Inference
now follows the entry's direct-call region; unrelated module size no longer
disables it. There is no new runtime option, SDK binding or Clang flag.

Direct C++ pass users that previously called `setPreservedDimensions` on
`EJitStructFieldPass` must use `EJitPreservedFieldPass` instead, then set the
context and rebuild module facts with `initFromModule` as before. The runtime C
initialization API is unchanged.

## What Is Specialized

Only authorized loads are evaluated using the current member's dimension
identity. Dimension arguments are not substituted in stores, addresses or calls.
Values derived from explicitly authorized loads may become constants, including
pointer values. Equal optimized results may share code; different results remain
independent. A dimension-dependent address is not, by itself, a reason to retain
an authorized load.

The built-in `static` period is dimensionless. A scalar object registered with
`ejit_group static` and the static-variable registry can supply an authorized
field without a cell/TRP lifecycle argument. The frontend encodes a static
structure pointer as `ejit_group_indexed`, `static`, count zero. That encoding
is also accepted with a matching named indexed registration of the pointer
slot. It selects only pointee element zero; it does not authorize a true static
array or a nonzero indexed count. Selecting a member generally requires its
lifecycle dependency. See the [root and field contract](EJIT_PRESERVED_ROOT_CONTRACT.md)
for common roots and the ordinary-compatible missing-period cases.

A registered static pointer can supply an authorized field in its first
pointee element. Its pointer layout, complete access range, alias restrictions
and registration shape must still validate. Pointee field-offset metadata alone
does not authorize replacing a root. A validated, directly registered stable
pointer slot can fold even without a per-load marker. An explicitly authorized
pointer-slot load can itself fold, including to null, without
reading the pointee. Pointer results use actual dimension facts, not a free-dim
representative index. Integers through 128 bits and native integral pointers
are now supported alongside float/double. Unregistered roots and unsupported or
unauthorized fields remain live; missing metadata does not authorize a read.

The first-element root case may use the existing registered readable-prefix
contract when no extent is available. This is not permission for an indirect
child pointer: a child pointee still needs positive readable-extent evidence.
Explicit containing bounds always constrain either path. A nonzero field
offset within element zero is distinct from selecting a nonzero element.

For example, folding a registered static configuration switch to zero allows
the standard optimizer to delete its guarded trace calls. This does not require
turning the cell parameter into a constant or baking a pointer into every use.

## Rejection Summary

With `EJIT_DIAG_ENABLE`, set log level 2 on the compiler worker. Search for
`preserved-fold-summary`. No business-core level change is required on a
deployment where logger state is core-private.

Example format:

```text
preserved-fold-summary func=entry marked=10 folded=7 stable_pointers=1 init=ok missing-or-invalid-pointer-layout=2 missing-lifecycle-dependency=1
```

Count `stable_pointers` separately from field folds. Baseline and T2 can also
report `preserved-root-finalize` after the last field pass. See the
[folding specification and board checks](EJIT_FOLDING_SPEC.md) for examples.

Each summary describes one function in one invocation of the field pass, not
the whole final pipeline. A later pass may remove a retained load through DCE.
Reasons count final rejected loads once, not failed candidates or successful
PHI retries. Unmarked, unauthorized loads do not enter this tally. There are
at most eleven named reason buckets plus an explicit `other-reasons` bucket.

Useful reasons include:

| Reason | Next check |
| --- | --- |
| `missing-lifecycle-dependency` | Missing member period identity; built-in static scalars and count-zero static pointer roots are exempt. |
| `gv-not-period-registered` | Global metadata/registration was not available to this pass. |
| `witness-root-not-registered` | Runtime registration is missing or does not match its metadata. |
| `missing-or-invalid-pointer-layout` | Inspect compiler-emitted field widths and element stride. |
| `untracked-pointer-element` | Address selects a different member; static must select element zero. |
| `explicit-alias-bounds` | Explicit containing ranges veto the complete access. |
| `explicit-pointer-slot-bounds` | The registered root or intermediate pointer slot cannot be read at full pointer width. |
| `layout-or-field-unauthorized` | The selected field is outside the declared folding contract. |
| `child-range-or-gep-rejected` | An indirect pointer's readable extent or address chain was not proved. |
| `witness-endian-mismatch` | Host pointer bytes cannot be interpreted using this target's endianness. |
| `outside-preserved-closure` | This helper is not in the proven closed call region. |
| `phi-values-differ` | Reachable incoming witnesses do not produce one common constant. |
| `unsupported-integer-width` | This materializer supports integers through 128 bits. |
| `unsupported-pointer-layout` | Pointer size/address space/integrality is not supported by the runtime reader. |
| `unsupported-vector-type` / `unsupported-scalar-type` | The value needs a different materializer; this is not a runtime enable switch. |
| `pointer-root-value-not-authorized` | Pointee field metadata alone cannot freeze the pointer slot. |

`init` reports invalid contexts and missing/non-closed entry contracts separately.
The previous whole-module function/call/argument vetoes have been removed.
Helper inference is bounded locally: an exhausted helper keeps unproved facts
dynamic without discarding established entry or sibling facts. Foreign callers
and recursive cycles cannot supply an all-caller proof. Old logs containing
`module-exceeds-function-budget` describe the prior policy, not an SDK limit.
Use the existing final period-constant audit to measure actual pipeline removal.

## Hashes and Lifecycle

Version hashes are diagnostic records of compilation products. They do not
poll memory, invalidate existing code or trigger recompilation. Physical sharing
still requires exact final-IR and binding comparison, not hash equality alone.

Configuration and pointer changes must follow the existing quiescent lifecycle
and cause a new compilation through that lifecycle. Built-in static data must
obey its existing stability contract; changing it while compiled code is active
is not made safe by enabling hash capture. A new compilation can record a new
hash, but the recording mechanism does not initiate that compilation.

This change does not alter T1's 64-dispatch quota, publication, admission, or
business-core wait behavior. Native tests and BE object checks do not replace
SDK final linking, multicore board validation or a controlled performance run.
