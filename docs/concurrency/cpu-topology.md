# Descriptive CPU topology

The topology service describes the CPUs already discovered through MADT and
activated by the SMP boot protocol. It does not enumerate processors from CPUID
capacity fields and does not influence task placement, scheduling classes,
affinity, timers, clocksource selection or lock ownership.

## Storage and publication

`cpu_topology.h` is the copy-only public interface. Permanent metadata occupies
separate bounded storage; `SmpCpuInfo` and `cpu_local_t` keep their previous
layouts. Capacity derives from `HOBBYOS_MAX_CPUS`, defaulting to 2048.
See [CPU and RAM capacity](cpu-memory-capacity.md) for admission. Each CPU has
37 raw query slots: four basic feature queries, eight slots for each of 1FH and
0BH, and sixteen deterministic cache entries plus a terminator. Query status is
0 for unissued, 1 for a completed query and 2 for a query failure. Raw terminating
registers are retained. The existing public CPUID helper remains unchanged.

The BSP prepares identities after its GS binding. Each BSP/AP then collects its
own registers with IF clear, a validated GS slot and matching architectural APIC
ID, before the CPU-local runtime scope becomes available. AP collection follows
GDT, root, GS and CPU/cache policy initialization and precedes ONLINE. No caller
may collect through this interface after the boot context has ended.

Each slot moves from unclaimed to collecting to complete. A release store
publishes the complete local record. At the existing boot barrier the BSP checks
all MADT identities, ONLINE states, the participating count and absence of failed
CPUs, acquires every completed record, decodes and reconciles domains, then
publishes generation 1 with release ordering. This precedes the existing
clocksource selection and interrupt release. A missing participant, changed
generation or architectural identity contradiction prevents publication.

Public readers acquire that generation before copying data. They may migrate
because the source is immutable and has boot lifetime. No heap, runtime lock,
per-tick CPUID, rebuild or hotplug protocol is introduced. Recollection and a
second publication are rejected. The real-C threaded test uses eight simultaneous
writers and an observing reader; this is separate from guest CPU evidence.

## Intel hierarchy and physical identities

A usable 1FH hierarchy takes priority. An absent or zero 1FH permits an independent
0BH decode. A malformed advertised hierarchy is retained as rejected rather than
combined with another leaf. Types determine SMT, core, module, tile, die and
die-group semantics; unknown/repeated types, invalid subleaf numbers, reserved
fields, decreasing widths and missing termination are rejected. Zero and equal
widths are permitted when consistent. All valid topology entries must report the
complete established APIC ID. No eight-bit truncation is allowed.

Shifts describe address fields, while advertised counts describe capacity.
Observed population may be smaller or sparse. Package identity uses the last
cumulative shift, including additional valid levels. Core identity retains the
entire prefix above the SMT field. Local `thread_id` and package-local `core_id`
are explanatory fields, never globally unique keys by themselves.

Physical keys are **composite**:

| Domain | Physical identity components |
| --- | --- |
| SMT/core | `(smt_shift, core_key)` where `core_key = apic_id >> smt_shift` |
| Package | `(package_shift, package_key)` where `package_key = apic_id >> package_shift` |
| Cache | Package identity, cache type, level, sharing shift and full APIC prefix |

Always retain the width with the prefix. Numeric prefixes alone can coincide for
disjoint address ranges of different widths, including asymmetric SMT. The
builder compares the complete address partitions in both directions. It counts
domains from their member sets, not from prefix numbers alone. Supplemental
normal/UBSan/ASan actual-C fixtures exercise both equal numeric core prefixes with
different SMT widths and equal numeric package prefixes with different package
widths. Their distinct masks and counts remain correct.

Slots remain dense MADT indices in their original order. Masks use those slots,
not APIC bit positions. They contain only observed CPUs and include each known
domain's own slot. Group membership is symmetric and transitive. No logical
renumbering or fabricated sibling fills an APIC hole.

## Cache and hybrid information

Leaf 4 supplies cache type, level, geometry and maximum addressable sharing
capacity. Size is the checked 64-bit product of incremented architectural fields.
Sharing width is `ceil(log2(capacity))`, with zero width for capacity one.
The low sharing bits are removed from the full APIC ID. Matching size alone is
insufficient: all observed members must agree on the descriptor and membership,
remain within the package, and satisfy the announced capacity.

L2 and LLC select data/unified caches. LLC is the highest observed data/unified
level and may be L1 or L2. Split or duplicate candidates at a selected level are
rejected. L2 membership must be contained in LLC membership; equality is allowed.
No L2 or LLC is invented from core count, package membership or a missing leaf.
The conservative current policy discards global cache-domain authority when any
local cache observation cannot be reconciled. Raw observations and decoded
descriptors remain available with their rejection status; membership masks are
cleared and domain queries return UNAVAILABLE.

Leaf 7 hybrid capability and leaf 1AH core type/native model ID are local
observations. Recognized types 0x20 and 0x40 are informational. Absent or unknown
types remain unknown. Neither commercial names nor frequency imply a core type,
and no scheduler preference uses these fields. Unsupported vendors receive the
descriptive fallback; this is not an AMD support declaration.

## Fallback and API results

Insufficient or inconsistent optional hierarchy information produces one
independent operational core per discovered CPU and a single explicitly
synthetic package. All CPUs remain represented. Source 0 denotes fallback;
sources 1, 2 and 3 denote Intel B, Intel 1F and a reconciled mixed parser set.
Fallback does not assert that the physical machine has one package. Cache
relationships are unknown in this representation. Contradictory architectural
identity is a publication failure, not optional information to hide in fallback.

| Result | Meaning |
| --- | --- |
| OK (0) | Requested record or qualified domain copied |
| FALLBACK (1) | Synthetic CPU/package description copied, explicitly labelled |
| UNAVAILABLE (2) | A valid CPU has no authoritative requested cache domain |
| INVALID (3) | Invalid pointer, slot, index, format or domain argument |
| IDENTITY (4) | Participant/generation or architectural identity contradiction |
| CAPACITY (5) | Requested storage exceeds the central limit |
| NOT_READY (6) | Preparation, local completion or global publication is incomplete |
| SEALED (7) | An already claimed/published instance cannot be rebuilt |

Failing public queries leave the destination unchanged. Level, raw-query and
cache-descriptor APIs copy observations, so their OK means a record was copied;
it does not override the CPU's source, cache status or rejection reason. Consumers
must inspect that authority or use `cpu_topology_domain`. Public APIs expose no
mutable storage pointer. `CPU_TOPOLOGY_NO_INDEX` denotes an unavailable selection.

Reasons distinguish vendor, absent leaf, query failure, terminator, type/order,
shift, reserved fields, APIC, cache type/overflow/duplicate/package/asymmetry,
hierarchy, context, generation and participant. The first local rejection is
retained. The global summary keeps the first local cause or reconciliation cause;
raw records preserve the original inputs for independent diagnosis.

## CPU command and schema

`cpu` retains the existing `[CPU][SUMMARY]` record and its local meaning. Its
legacy CPUID sequence is protected against migration and releases that scope
before printing. The new `[CPU_TOPOLOGY][SUMMARY]` and per-CPU records describe
the frozen global inventory. New records carry schema 1 and generation 1;
atomic leading/trailing line boundaries prevent fragmented unrelated output
from becoming a topology record's prefix.

SELFTEST builds additionally accept `cpu topology` to export bounded RAW, LEVEL,
CACHE, DOMAIN and member records through the same canonical command. Production
contains the topology service and normal summary, while extensive laboratory
exports are compiled out. No additional canonical shell command is introduced.

Independent verification recomputes bitfields, sizes and sets from the raw
registers. A separate production terminal readback copies topology storage and
MADT records while the existing diagnostic VM is already stopped. Layout offsets
come from compiled real types. The debugger disconnects without resuming; this
does not count as another ordinary boot or uninterrupted timing observation.

## Validation interface and limits

Use `scripts/test-cpu-topology.sh <mode> --evidence <directory>` with modes
`plan`, `host`, `build`, `enumeration`, `domains`, `fallback`, `regression`,
`production`, `fixtures`, `verify`, `report` or `all`. Only one collector owns a
VM at a time. An existing failed role is never silently retried. `verify` consumes
source-bound candidates and raw evidence rather than trusting PASS JSON.

The finite focal population uses both KVM and TCG, including three boots of each
main 1x4x2 geometry, plus one CPU, two packages, no SMT, six CPUs, B reserve and
absent-leaf fallback. QEMU's cache data describes the guest model, not the host's
physical cache. Hybrid fixtures and 1F hosted cases exercise production C and are
not claims of physical hardware capture. The ordinary 39-boot matrix and native
regression populations retain their existing launch profiles and predicates.

For QEMU 8.2.2 TCG `max`, disabling `full-cpuid-auto-level` also disables automatic
extended-leaf growth. The masked focal profiles explicitly retain the observed
extended limit 0x8000000A. QMP expansion checks and causal negatives guard this
requirement. The initial profile without that limit remains a rejected guest
attempt; its replacement has a distinct role identity and a bounded plan.

Architectural rules and the exact consulted Intel SDM edition/sections are in
`cpu-topology-plan.md`. The [integrated campaign](c16-executor-closure.md) records
the later guest and hardware results. Neither virtual validation nor executor completion
implies physical validation, comparative speed parity or maintainer approval.

## Historical ordinary-series bindings

The native matrix retains failed attempts and valid prefixes. The CPU-local
binding consumer checks every retained valid boot, including historical prefixes,
but credits only the final complete three-boot series for each of thirteen
conditions. A rejected attempt terminates the preceding series. VM and boot IDs
remain unique across both historical and current valid records. An invalid old
binding, incomplete final series or rejected final attempt cannot be hidden by
selecting later metadata. Historical valid records are returned separately and
do not inflate the current 39-boot requirement. The selection controls execute
the actual chronological consumer and native GS parser with explicitly synthetic
chronologies; they do not create guest credit or alter captured raw evidence.
