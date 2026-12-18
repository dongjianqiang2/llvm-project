# Selective Multi-Version Compilation

See the [EJIT 字段折叠规格与验收](EJIT_FOLDING_SPEC.md) for per-mode field
folding expectations, runtime-only accesses, and board checks.

## Purpose

Let a selected set of entry functions specialize per dimension combination
(multi-version, dimensions folded into the IR) while other entries keep
dimension-preserving compilation and representative sharing. Existing
initialization APIs and AOT wrappers do not change.

## Usage

Compile every relevant translation unit with the same allowlist:

```sh
clang ... -mllvm -ejit-multi-version-funcs=multi-version.cfg
```

```text
# One exact entry linkage name per line.
ProcessCell
UpdateTrp
```

Listed entries compile one specialized version per dimension combination and
never join representative groups. Unlisted entries inherit the initialization
mode below; only representative mode attempts exact final-T2 sharing.

Whitespace, blank lines and full-line comments are allowed. Duplicate names are
harmless. C names normally match the source name; C++ names use their mangled
linkage spelling. This is not a wildcard/regex list and does not mark unannotated
functions as EJIT entries. A shared list can contain names defined in other TUs.

| Initialization | Listed entry | Unlisted entry |
| --- | --- | --- |
| `ejit_init_pgo` | Ordinary specialization | Ordinary specialization |
| `ejit_init_pgo_preserved` | Ordinary specialization | Preserve dimension arguments; no sharing |
| `ejit_init_representative` | Ordinary specialization; no representative admission | Preserve dimensions and attempt representative sharing |

The list carves multi-version entries out of the existing mode; it does not add
merging to an ordinary initialization. Both routes retain their normal online PGO
lifecycle, including the configured sample quota (normally 64) and T2 publication.

Without this option, all entries inherit the existing initialization policy.
An explicitly supplied empty file selects no entries, so every entry uses the
init-selected path; routing matches the no-option behavior, but the emitted
policy records still change the shared-core registration fingerprint, so keep
every core built with the same list file. An unreadable file is a
compiler error, never an implicit empty or all-functions list. Rebuild affected
product objects when the list changes; relinking the EJIT library alone cannot
change their embedded policies. Apply the option consistently: a list entry is
only pinned when its defining TU was compiled with the option, so an object
built without it leaves its entries on the init-selected route.

Clang includes the list in its `-MD`/`-MMD` and `-M`/`-MM` dependency output.
Builds that consume those dependencies rebuild affected TUs when only the list
contents change. Both joined and separate `-mllvm` value spellings are tracked,
including paths with spaces. Builds without dependency tracking must still
recompile the affected objects explicitly; no runtime file reader is involved.

## Registration and Linking

Each TU emits its own private registration array into the existing
`.ejit_bitcode` input section. The linker script already collects these arrays
between `__start_ejit_bitcode` and `__stop_ejit_bitcode` with `KEEP`.

This change adds one fixed-layout registration record per entry when a list is
supplied. It does not duplicate the embedded bitcode or add another section,
linker boundary, runtime file reader, or business-core lookup.

The existing `ejit_reg_entry_t` layout is unchanged:

```text
type  = EJIT_REG_VERSION_POLICY (8)
name1 = entry linkage name
name2 = null
ptr   = null
size  = 1 (traditional) or 2 (selected)
```

Constructor-based startup emits the equivalent
`ejit_register_version_policy(name, policy)` call. The callback is retained by
`lipo.py`. Policy 0 means inherit. Contradictory registrations fail initialization;
identical duplicates are idempotent. Policies freeze with normal registration.
The shared taskpool fingerprint includes the policies so different core-local
registrations cannot silently select incompatible compilation routes.

New allowlist-enabled objects require the updated EJIT runtime. An old runtime
can ignore an unknown static record, so mixing those versions is not a supported
deployment. Objects built without the new option retain their former behavior.

## Routing Requirements

- Listed entries must bypass representative candidate grouping, not merely
  decline final sharing after paying candidate or member wait costs.
- Listed entries must use the ordinary optimizer, including replacement of
  cell/TRP arguments by the requested instance values.
- Unlisted entries must retain the existing preserved/representative semantics,
  including value-based eligibility and independent fallback when appropriate.
- Both routes share the existing worker, request/cache infrastructure, T1 quota,
  code pools, publication and invalidation mechanisms.
- The wrapper fast path must not gain a policy test or extra runtime call.

## Acceptance

Verify absent/empty/mixed/invalid lists, duplicate and cross-TU names, constructor
and static registration, multiple object linking with section GC, policy
conflicts and shared-core fingerprint mismatch. Run mixed multi-version/preserved
entries across multiple cell/TRP values through actual 64-sample T1 completion
and T2 publication. Check generated IR as well as output and sharing counters:
listed entry arguments specialize, unlisted entry arguments remain live,
and listed entries create no representative groups. Include big-endian runtime
compilation and lipo symbol retention checks before board testing.

## Direction change (2026-12-09)

The original implementation on `codex/pr282-selective-multi-version` selected
listed entries for the preserved/representative route and left unlisted entries
on ordinary specialization. Branch `ejit_pr286_invert` flips that mapping: the
list now names the multi-version (ordinary-specialization) entries. Only the
frontend mapping in `EJitRegisterBitcode.cpp` changes; the runtime consumes
policy values and is direction-agnostic. The sections above describe the
inverted direction.

## Validation (2026-12-08)

Implemented on `codex/pr282-selective-multi-version`, based on #282 at
`f3cb59a8a` (`codex/pr230-version-hash-stack`).
The same runtime supports ordinary, preserved-only and representative init.

- Main runtime regression: 906 passed, 3 configuration skips, 0 failed;
  2 pre-existing disabled tests. The skipped cases require the native untrimmed
  engine rather than this SRE-code-pool fixture.
- Six selective-routing tests passed, including real 64-dispatch quotas,
  multiple cell/TRP identities, T1/T2 failure and retry, distinct IR policies,
  contradictory peer rejection, and unchanged no-list fingerprints.
- Formal-target routing/registration/init tests: 15 tests, randomized order,
  five repetitions, all passed. Formal representative-group tests: 8 passed.
- Existing 130-entry, six-cell/six-TRP sequential and concurrent pressure tests,
  plus mixed-sharing concurrent pressure: all passed.
- Standalone shared-token: 225 passed; fixed-worker: 246 passed;
  writable-T1 integration: 1 passed.
- Frontend: 7 LLVM pass tests and 2 Clang tests passed. A temporary Clang driver
  linked with the current frontend objects exercised actual `-mllvm` handling;
  no installed compiler was replaced.
- Two-TU ELF section-GC tests: omitted/selected/empty list with constructors
  enabled/disabled, six combinations passed; callback/static records agree.
- Eight affected big-endian objects compiled with the existing SRE preset;
  little- and big-endian lipo GC-root link tests passed.

This is server verification, not product board acceptance. The complete BE SDK
package and installed Clang have not been rebuilt or delivered in this change.
All builds used the shared serialized build limiter, at most `-j8`.

## Branch Maintenance

The three-layer review stack is:

1. #281: `codex/spec5-preserved-version-hashes`, the independent diagnostic base.
2. #282: `codex/pr230-version-hash-stack`, representative sharing on that base.
3. This change: `codex/pr282-selective-multi-version`, selective per-entry routing
   on #282. Its PR targets a mirror of the #282 source branch, not spec5 directly.

Propagate common optimizer/runtime/diagnostic fixes from #281 to #282 and then
to this branch. Sharing-only fixes go to #282 and then this branch. Allowlist-only
changes remain here; do not copy them backward into the independent comparisons.
Update the target mirrors by fast-forward only, keeping them at the reviewed
source revisions. Before publishing a synchronized revision, rerun the mixed
policy, 64-sample lifecycle, sharing and registration/ABI checks applicable to it.
