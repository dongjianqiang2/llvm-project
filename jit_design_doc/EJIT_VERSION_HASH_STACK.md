# Representative sharing on the version-hash baseline

This branch stacks the current representative-PGO implementation (previously
`codex/pr230-on-pr274`, commit `42a8a5d30`) on the independent baseline in #281.
The baseline itself does not enable representative sharing.

## Compare two runs

| Run | Initialization on worker and peers | Physical T2 policy |
| --- | --- | --- |
| Independent, preserved dimensions | `ejit_init_pgo_preserved(cfg)` | Separate member objects |
| Representative sharing | `ejit_init_representative(cfg)` | Reuse only after exact final identity comparison |

Both entries enable diagnostic hash capture when the compiler owner's engine
is created. Peers do not create an engine. Ordinary init and ordinary PGO init
do not arm capture. To suppress it for the current engine lifetime, call
`ejit_version_hash_enable(0)` on the compiler core after init. Repeating the
same init does not re-arm capture. After shutdown, the first new automatic
owner enables it again.

Hashes neither invalidate compiled code nor establish equality for merging.
Before changing a folded configuration field or replacing its pointer binding,
deactivate every affected instance and wait for outstanding uses to drain.
Update the configuration, then reactivate those instances. This lifecycle,
not a hash change, causes the runtime to reconsider the updated configuration.

Use identical product inputs, optimization level, diagnostic
settings and warmup boundaries. Representative PGO and independent PGO collect
profiles differently, so this is not a pure machine-code-layout-only experiment.

After warmup, on core 6:

```c
ejit_print_version_hash_summary(NULL);
ejit_print_version_hashes(NULL, 0, 128);
ejit_print_version_hashes("entry_name", 0, 128);
```

See `EJIT_VERSION_HASH_DIAGNOSTICS.md` for capacity, normalization limits and
paging. Existing `REUSE_DIAG` interfaces still explain sharing decisions.

## Candidate budget fallback

`GROUP_BUDGET` is a rejected classification, not a compiled version. The
candidate directory defaults are 4096 groups and 24 MiB of identity data;
either bound can reject a new group. `[REUSE_BUDGET]` prints which bound was
reached, current use, limits and the requested identity size. Exact matches
to existing groups are still admitted when the directory is full.

Only the first four candidate budget rejections per runtime automatically print
their candidate/admission diagnostics. The fourth also announces suppression.
Later rejections still contribute to `ejit_reuse_diag_print_summary()` and the
bounded recent-record capture printed by `ejit_reuse_diag_print()`. This is
console throttling, not a successful compilation or a global admission stop.

An exact rejected request stays on AOT without repeatedly entering the worker
queue. The rejection includes function, dimensions, configuration generations
and bound-pointer descriptors. It retains no source lease or PGO admission.
Deactivation/configuration change or owner reinitialization permits a fresh
attempt. The test-only capacity-reset hook requires a quiescent owner; this
patch does not add a product API for changing directory limits while running.

On core 6, `ejit_taskpool_print_stats()` includes:

```text
candidate_budget retained=1 suppressed=10000 evicted=0
```

`suppressed` counts avoided retries, not compilation failures or new versions.
Records reuse otherwise-free slots in the bounded request table. Active work
has priority and can evict a rejection if no other free slot remains; `evicted`
makes this loss of suppression visible. The default 8192-slot table covers
130 x 6 x 6 rejected identities without eviction. A budget rejection still
means that member has no JIT version; it does not silently switch to independent
compilation.

## Final-code identity budget

The final-code emitter has no aggregate 48 MiB cutoff. It retains exact
canonical IR, scope and effective bindings on demand for each distinct
physical T2 while any participating window is current. A digest alone never
authorizes reuse. The per-identity input guard (48 MiB including metadata),
1 MiB canonical IR limit and separate 24 MiB candidate directory are unchanged.

An actual enable/disable transition wakes a sweep on the next owner poll.
The owner checks the pool generation and every captured dimension version;
repeated activation without a change does not retire a window. A single
cell leaving cannot evict a shared identity still needed by another cell.
After the last window leaves, comparison data is freed, not the machine code,
diagnostic snapshots or frozen profile. A later member must establish an
exact identity again and may need a new physical object even for the same
configuration. Zero-dimensional identities last for the owner generation.

The 4096 physical-object limit is cumulative until engine shutdown. At
capacity exact hits still work. On a new object exceeding the limit, or
failure to allocate directory tracking nodes, the driver can attempt ordinary
independent compilation. FINAL reasons include `PHYSICAL_OBJECT_BUDGET`,
`PHYSICAL_ID_EXHAUSTED` and `PHYSICAL_IDENTITY_ALLOC`. This is not a limit on
peak compiler heap usage or a general recovery guarantee for allocator OOM.

Version-hash diagnostic capture is separate and defaults to 2000 records in
this branch. T1 and T2 both consume records. A full hash table skips additional
capture without blocking compilation, sampling or representative reuse.

This branch uses shared-pool ABI 33. Rebuild/relink the EJIT package consistently
on all participating cores and restart; do not mix different shared-pool ABIs.
The capacity change alone does not change Clang, AOT wrappers, initialization
signatures or lipo roots. The integrated [selective policy](EJIT_SELECTIVE_MULTI_VERSION.md)
does require the matching compiler and rebuilt objects to embed a new list.
Keep the diagnostic lipo roots when packaging the runtime.

## Interpret physical and logical records

- `stage=0`: IR captured, no completed link result yet.
- `stage=1`: actual linked code; not a publication or execution certificate.
- `stage=2`: failed compilation/materialization.
- `stage=3`: settled logical reuse. `reused_from` references the actual physical
  emission's sequence. Machine hashes are inherited, not measured from a new
  member emission. The member's own prepared IR hash is still recorded.
- `stage=4`: unavailable evidence, including reuse whose source was not captured
  or was cleared by reset. It must not be counted as a valid hash match.

A six-member shared group normally has one T1 record, one physically linked T2
and five T2 reuse records. An eligible group whose final objects cannot share
can have one T1 and six independent T2 records. The runtime regression covers
both, including the final-IR fallback that bypasses a second optimizer run.

The prepared-code emitter captures immediately before its real compile-layer
submission. A successful reuse records an alias only after the logical member
settles. Capturing diagnostics never re-optimizes a prepared module or changes
the sharing identity, admission, 64-call quota, publication or retry policy.

Preserved, ordinary and representative initialization policies must match across
cores. Do not mix these entries during one runtime lifetime. Existing ordinary
init remains non-sharing. New diagnostic APIs are retained by lipo.

No product performance conclusion follows merely from these hashes. In
particular, use the independent run to observe independently emitted member
code: identical inherited hashes in the shared run are expected by construction.
