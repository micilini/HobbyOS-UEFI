# Per-CPU allocator reservations

The queued spinlock implementation at c2b55b8be7e73609e6f82f41b60ad1d4e3e88b0b
is the accepted parent. Its four-byte lock, reference ticket implementation,
handoff, task and wait lifetime, CPU selection, timer service and clock
contracts continue to apply. The design uses the existing bitmap and
split/coalesce list. It introduces no new IPI or lock class.

## Capacity and selection

A separate instrumented global build recorded exact successful allocations
and frees inside existing heap transactions. The bounded buffer held 16384
records per window. Printing occurred after disabling the recorder. The
seven windows ran normal task creation/reap, timer reference races, modal
stress, allocator hardening, wake churn, CPU batches and mixed priorities.
The review inputs contain the individual request, obtained capacity,
alignment, slot, address, operation distance and TSC delta for matched
pairs. A TSC delta between different CPUs has no timing authority. Lifetimes
crossing the window remain unmatched. No temporal or workload weighting
entered the ranking. Exact 16-byte rounding selects the four most frequent
ordinary capacities through 2048. The transfer includes the selection plan
and per-window distributions.

| Requests | Rounded | Occurrences | Maximum padding per request | Maximum retained extent per CPU |
|---|---:|---:|---:|---:|
| 17 to 32 | 32 | 1428 | 15 | 512 |
| 97 to 112 | 112 | 10238 | 15 | 1152 |
| 257 to 272 | 272 | 60 | 15 | 2432 |
| 673 to 688 | 688 | 248 | 15 | 5760 |

One 128-byte lane holds eight 16-byte directory entries, including live
registrations. On an eligible miss with a vacant entry, reserve the request
and up to three spares in the same backend transaction. Stop at the first
failed search. No space or metadata is needed after the successful search.
Each already registered spare remains usable. A full directory leaves the
new client entirely global. Empty is the low watermark. Above six retired
keys release up to four to leave room for the next burst. Drain also uses
batches of four. Each registered block has the exact rounded capacity.
For a bound class request the usual first-fit walk remembers the first
unsplittable fit and looks for an exact or splittable fit. If none exists,
the caller gets the remembered global block at its full capacity, including
up to 48 extra bytes. No extra growth or failure is required. A speculative
refill stops there. An oversized block never enters the directory.
The table includes each 32-byte header. Thus the heap extent bound
is 9856 bytes per CPU and 315392 bytes across 32 CPUs. An independent lane
holds up to eight 4096-byte frames per CPU, 1 MiB across 32 CPUs. Permanent
BSS comprises five lanes per slot and two CacheDomain instances including
event counts. The compiled inventory records exact sizes and alignment.
Storage needs no recursive preparation.

## Authority and ordering

Each directory word contains the exact aligned numeric address and one tag.
Zero means global. A backend lock serializes registration, withdrawal and
changes to physical backing. Each registered key has a fixed capacity until
withdrawn. Each lane has one local consumer identified by a bound runtime
slot. The CPU-local runtime release publication activates the zeroed banks
once, without modifying the CPU-local structure. The first identity access
and all local operations are between irq_save and restoration of the exact
flags. The backend resolves the slot again after acquiring its IRQ-save
lock. A saved index supplied to drain explicitly names a permanent bank,
independent of migration. No GS pointer escapes. Panic, exception and NMI
contexts have no allocator service contract. Pre-bind and pre-release boot
use only the global paths. A hosted unit with no CPU binding exercises this
same fallback. The focal host supplies the explicit architectural seam.

| Transition | Authority and linearization |
|---|---|
| Global to registered client or spare | Backend reserves bitmap bit or list block, initializes capacity and publishes the full key with release ordering. Allocation accounting commits under the same lock. |
| Retired to live | Owner acquire-release CAS of the full key. Objects first take temporary ownership, check the registered header and then publish live. |
| Live to retired | Local frame CAS. Local object CAS to returning, exact metadata validation, validator retirement of the entire capacity, then release publication. |
| Live to global | Under the backend lock claim any registered live key by CAS. Retire an object once, remove its registration and release its backing. A remote free uses this policy even when its owner is idle. |
| Retired to global | Backend CAS to returning excludes a concurrent hit. Clear the registration and return the reservation in that locked transaction. There is no second client retirement. |

Loads of published keys are acquire operations. A failed claim never owns
the bytes. Local pointer matching searches permanent entries before any
header access. The trusted registration originates at a known list block
inside an owned region. The three former padding bytes bind owner, entry
and aligned origin. Global free still finds the enclosing region and list
block before reading a header. Aligned allocations bypass every lane.
A raw alias and a forged interior header on an ordinary block are refused.
The alignment exponent, exact user location, raw pointer and canary must
match. Header creation and invalidation occur under heap ownership.
Validator rejection for a live or pending embedded lock is terminal.
Production has the existing caller lifetime contract and no graph.
A pure address cannot distinguish an old client after legitimate reissue.

All reserved, low and absent frames remain unavailable. An occupied
unreserved bit belongs to a global client unless the directory or DMA
run registry says otherwise. Active DMA runs are installed with the
constrained allocation under the PMM lock. Only a descriptor in private
preparation rollback or authorized release withdraws its guard. Ordinary
free cannot release those pages. All other extent pages return individually
to the global backend. Each bitmap change updates the existing incremental
observation prefix under the PMM lock. The direct-map activation and
ceiling precede runtime cache service. Mark-used can only acquire a clear
global bit. It cannot appropriate a retired key.

## Pressure and cuts

Fast sections announce themselves in a per-slot active word, then recheck
the domain close count with sequential consistency. They never enter a
backend or another cache, wait for a task, print, or switch. Validator
retirement uses the existing bounded internal graph gate. Its critical
section calls no allocator. A closer increments the count and waits outside
both backends for previously admitted, IRQ-excluded sections. The SC order
forces either the announcement to be visible or the recheck to observe
closure. New requests bypass admission. Each backend rechecks closure
before publishing spares. A refill already in progress shares the backend
lock with the first detach and cannot pass a drain unnoticed. Multiple
closers share the count until the last opens. No cache mutex, new nesting
edge, remote callback or acknowledgement is involved.

On a failed search, detach from every slot of the affected domain and
retry under that backend before reopening admission. Keep heap admission
closed through private growth, recheck and publication. Heap preparation,
unused run rollback and translation happen outside the heap lock. Frame
pressure never enters the heap. Heap regions remain PMM clients. A hard
IRQ freeing a timer or DPC uses local release or direct backend return.
High-water drain is bounded to one lane. No scheduler selector or periodic
timer scan performs pressure or a census. Restricted callers preserve IF
and any outer pins. Only the existing backend and short non-switching
sections can delay an allocation. There is no new refusal for contention.

The physical observation keeps its incremental prefix across 4096-frame
chunks, including the immutable eligible reservation domain. The reader
reopens local admission once the prefix is registered. A fast transition
changes no global bit. Keep the completed prefix registered across unlock,
closure outside the backend and reacquisition. Slow writers continue to
adjust this prefix in the gap. Validate its dimensions again. A final
locked cut checks every directory key against the bitmap, reservation,
ceiling and unique owner. PmmReachability.free_frames remains the global
bitmap count. Logical free memory includes cached frames. In the eligible
domain global free plus cached plus live equals the eligible population.
The separate above-ceiling and minimum fields keep the full represented
range distinct. pmm_is_frame_free reports logical availability to stack,
table, direct-map and TLB diagnostics. It grants no authority to free.

Optimistic heap scans release the lock every 128 blocks when IF permits.
Every list mutation advances the version. A changed version invalidates
the cursor before use. Local hits leave the reserved list unchanged. Close
for the final directory read and revalidate the version before accepting
the cut. After two invalidations by writers, close admission outside the
heap lock and perform the original uninterrupted integrity walk and the
directory read under the same lock. This guarantees progress during churn
at the cost of the original full-list interrupt exclusion plus the bounded
directory read. Structural errors refuse without changing the output.
HeapStats.used_bytes counts live capacity and blocks_free includes retired
reservations. The legacy free count includes headers. HeapCensus exposes
actual free payload, cached capacity, headers and registered blocks.
Largest free describes a global first fit. Retiring entries are inside
admission or backend ownership and transfers are zero at each accepted
cut. The two domains have separate cuts. Neither read adds heap bytes to
physical free space. The aggregate event reads are telemetry, independent
of the ownership census.

## Caller inventory

The delivery contains allocator-callers.json with file, function, source
line, arguments and nearby ownership operations for the parent. The table
fixes the context, failure and lifetime rules for those call sites.

| Callers | Domain and context | Lifetime, failure and test |
|---|---|---|
| MADT, IOAPIC, GDT, interrupt context, SMP and initialization | Boot, IF clear, permanent arrays, descriptors and idle tasks | Global before publication, fail initialization on mandatory resource loss. Boot and topology controls. |
| Paging, table preparation, stack mapping, direct-map and TLB fixtures | Physical single pages or extents, possibly under paging protection | Numeric addresses, release on failed preparation or acknowledged retirement. Retain quarantined mappings. Stack and translation suites. |
| Heap preparation and unused regions | Physical contiguous, no heap lock across PMM | Translate full range, recheck first fit and return every unpublished page. Heap preparation races. |
| DMA and xHCI | Constrained, exclusive limit and alignment, private descriptor outside DMA lock | Fail without output, release after completion or rollback. In-flight, persistent and uncertain remain guarded. DMA and USB host tests. |
| Task creation, snapshots, cleanup and reaper | Ordinary heap, private and unpinned before publication | Retain through references, cleanup, notification, switch and stack retirement. Creation refusal unwinds. Registry, lifecycle and scheduler campaigns. |
| Timers, waits and DPC | Task or IF clear, timer allocation before base lock, release after dispatch or cancellation | Refusal before publication. No future task pointer, no retirement on cancellation miss. Timer, wake and OOM cases. |
| Modal UI, shell, input, TASKMAN, diagnostic and stress workers | Task, ordinary or aligned, worker handles and session token | Cleanup and reaping before reuse. Modal, memory, allocator hardening and task churn suites. |
| mem, mapping probes, heap drift and census readers | Copy-only task observation with explicit failure | Separate global and logical availability, retain original hardening predicates. Heap and PMM observation tests. |

## Verification

Run `python3 -B scripts/test-memory-page-counts.py` to check the shell
presentation alone. The allocator host suite also runs it before exercising
the backends. The test links the actual `mem` handler and kernel formatter,
then captures console and serial separately. Total, free and used start in
bytes. The global and cached frame counts are already in pages. The test
checks both units with positive and zero counts and requires a failed
summary when the physical census is unavailable.

Run scripts/test-per-cpu-allocator.sh with a fresh result directory.
The C tests include actual bitmap, split/coalesce, validator graph and
competing threads. Owned and pre-admission pending graph failure must reach
the terminal adapter. Mutation compilation and the exact refusal are both
required. The guest reader verifies eleven independent boots including
three UP, three KVM8, three multi-threaded TCG4 with xAPIC, one KVM24 and
one additional KVM8. A restricted one-page physical range retains real
memory on a peer without starving the guest of recording space. Demand
a failed initial search, drain, precise recovery and second real exhaustion.
The fixed workload uses one affinity-bound worker per slot and an explicit
handoff, warmup and 1024 rounds per worker. The INTERACTIVE command blocks
between readiness checks so every NORMAL worker can start, including on UP.
The original ten-second combined deadline remains the historical replay
contract. William authorized the `split-preparation-v1` fixture on 2026-12-29:
task creation, readiness and initial drains receive a separate thirty-second
bound. A failed or late preparation cannot start the work allowance. Ten
seconds then cover bypass, release and every worker's barriers, before the
unchanged steady rounds. Workers sleep on a private semaphore until release.
Export each worker's final barrier timestamp plus the preparation and reaping
boundaries, and require the independent reader to check the exact limits.
Reaping remains thirty seconds, CPU requests one second, and the command
observer 180 seconds. Original failures retain their original criterion.
Each round admits four object
pairs and one frame pair. Count only deltas in the same IF-clear operation
scope for the steady fraction. Require a majority separately. The all-call
window starts after worker startup and the initial drains. It includes
a live DMA reservation and release, a two-page contiguous request, large
and aligned objects, cross returns, warmup, constrained pressure, steady
work, reaping, final drains and concurrent activity. One DMA release
counts as one request. Individual extent page returns count separately.
Local counts exclude any operation that triggers a high-water drain.
Backend counts include every issue, return, retry and drain acquisition
in these paths, including empty drain batches. Integrity and observation
locks are separate. Only well-formed requests entering the allocator on
a bound CPU can be counted. Report the largest sampled occupancy across
pre, warm, active and post cuts separately from the absolute bound.
No physical timing or comparative speed conclusion follows.

## Task-state regression preparation

A task-state contention run on four emulated CPUs reached contender
readiness without starting the measured hold. Two workers could pin
themselves while the third still needed dispatch on one of those CPUs.
An actual-C control with delayed dispatch reproduces that ordering.
The serial record does not identify the missing worker's exact queue.

In the SELFTEST contention case each worker offers residency for up to
one millisecond with interrupts enabled. Until all three offers coincide,
a worker can withdraw only its own bit before unpinning and yielding.
The third arrival closes the set atomically. Each admitted worker retains
its pin through publication or the start of the hold. The probe still
runs on an AP with up to 128 preparation attempts. No affinity is imposed.
The existing three-second deadline includes preparation. The test still
requires three distinct observed CPUs, a real waiter, eight accounted
ticks, failed state tries and balanced registry references. The separate
queue experiment and eight lifetime and migration rounds are unchanged.
