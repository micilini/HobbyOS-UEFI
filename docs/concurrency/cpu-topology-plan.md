# Descriptive CPU topology implementation and validation plan

## Authority and preserved interfaces

The accepted parent is `1b7aebab61834ce0d3234ca4a6c99f03975bc7a9` on
`feat/smp-concurrency`. Keep the MADT slot/APIC/ACPI mapping, `SmpCpuInfo` and
`cpu_local_t` layouts, clock selection and scheduler decisions unchanged.
Permanent topology metadata lives in separate bounded storage. Runtime readers
copy immutable data; they acquire no global lock and execute no new CPUID.
The legacy `[CPU][SUMMARY]` schema remains supported and local in meaning.

The pre-edit inventories identify 153 CPU-record references, 34 online-state
references, 159 CPUID-helper references and 195 decoder/summary references.
The only ONLINE release writer is `smp_mark_cpu_online`; AP boot also writes
STARTING/FAILED. Existing stack, RAM and CPU-local layout tools consume
`SmpCpuInfo`; keeping its definition byte-identical avoids changing their ABI.
The architectural CPUID helper's false/zero-output contract stays unchanged.

## Architectural sources

Consulted Intel SDM combined edition 325462-089US, October 2025, obtained from
https://cdrdv2-public.intel.com/868137/325462-089-sdm-vol-1-2abcd-3abcd-4.pdf
(SHA-256 `1eb81360c636a723fb34610a1deef276e98e1fc331ac08b380114079664add20`).
The rules used are Volume 1, Chapter 21, Tables 21-14 (04H), 21-31/32 (0BH),
21-62 (1AH), 21-69/70 (1FH), and Volume 3A section 10.9.4 for APIC partitioning.
This identifies the consulted edition/sections, not authentication of the entire
manual. Linux's x86 topology documentation and Intel's hybrid architecture guide
are conceptual references only; no implementation is copied.

## Bounded collection and publication

Use `HOBBYOS_MAX_CPUS` (currently 32), eight raw topology subleaves per leaf
including a terminator, sixteen deterministic cache entries plus one terminator,
and four domain masks per CPU. Mask words are derived from the central CPU limit.
There are no dynamic allocations and no unbounded enumeration or boot retries.
An absent terminator within the fixed storage is a recorded rejection.

Prepare storage after MADT discovery and GS binding on the BSP. BSP/AP collectors
require IF=0, validated local slot/APIC and the pre-runtime boot context. AP
collection follows GDT, main root and GS setup and precedes ONLINE. Each slot
releases a completed record; no CPU borrows the BSP's data. After all discovered
CPUs are ONLINE at the existing barrier, the BSP acquires every local record,
reconciles domains and releases one final generation. Global publication precedes
clock selection/release and does not change either protocol. A missing record,
changed generation or contradiction with architectural/MADT identity rejects
publication. No topology mutation or recollection is accepted after publication.

An internal leaf-bounded query retains raw terminating registers; it does not
change the existing public CPUID helper. Collection is bounded to the relevant
basic leaves and runs only in the documented non-switching boot context.

## Decode and consistency policy

Prefer a usable 1FH leaf; absent/zero 1FH permits an independent 0BH decode.
Malformed advertised 1FH is retained as rejected, rather than spliced with 0BH.
Recognize logical-processor, core, module, tile, die and die-group semantics by
type. Preserve additional valid levels and use the last cumulative shift for
package identity. Unknown types, repeated levels, incoherent shifts or missing
termination produce explicitly labelled descriptive fallback. Zero/equal widths
are permitted where consistent. Diagnostic CPUID counts never enumerate CPUs.

Use complete unsigned 32-bit APIC prefixes, not slots or count division. A core
key retains its entire enclosing prefix and shift. Compare package/SMT relations
in both directions; conflicting claims cause conservative global fallback:
one operational core per discovered CPU and one synthetic package. No missing
CPU is omitted and no fabricated sibling is introduced. Physical and synthetic
identities are distinguished in every summary/API record.

Cache geometry uses checked 64-bit products of incremented architectural fields.
The sharing width is ceil(log2(EAX[25:14]+1)); it is zero for capacity one.
Cache keys include package identity, level, type, width and full APIC prefix.
Known sharing requires matching descriptors and symmetric membership across the
observed slots. Cache absence, malformed geometry, cross-package widths or
inconsistent reports leave cache domains explicitly unknown/rejected, without
discarding raw observations or degrading otherwise valid CPU identity. The
initial conservative policy rejects global cache-domain authority if any local
cache set cannot be reconciled. It never invents a shared L2/LLC. L2 and LLC use
unified/data caches; the last observed data/unified level defines LLC, even when
it is L1 or L2. Split/ambiguous instances at a selected level are rejected.

Keep local hybrid capability, raw core type and native model ID. Recognized
types are informational; missing/unrecognized values remain UNKNOWN. Unsupported
vendors receive descriptive fallback, not support certification or an AMD parser.

## Export and independent verification

Expose a bounded global summary plus per-CPU domains in `cpu`. Extensive raw
leaf/cache records are an explicit SELFTEST-only diagnostic option using the
same command entry, not a new canonical command. Production keeps real topology
and its normal summary. Each serial record is formatted and emitted atomically.
Copy APIs reject invalid/unpublished inputs without modifying caller outputs;
unknown caches are distinguishable from invalid slots and synthetic domains.
The raw-query API checks its compile-time storage bound directly. New serial
records include an atomic leading line boundary, so an interrupted fragmented
reaper message cannot become the prefix of a topology record. The historical
CPU summary format remains unchanged.

The existing separate native-production terminal readback also copies topology
storage and the separate MADT CPU array. Their layouts come from compiled real
type definitions, not handwritten offsets. A second read-only GDB transaction
occurs while that guest is already stopped, disconnects without resuming it,
and independently confirms stopped QMP identity. This shares one diagnostic VM
and gives no ordinary boot or uninterrupted-clock credit. Hosted production C
exports the same storage for three sanitizer-mode positives and byte-mutation
controls before the guest collector uses the decoder.

`scripts/test-cpu-topology.sh` will compose the existing collectors and native
regression gate. Its documented modes are plan, host, build, enumeration,
domains, fallback, regression, production, fixtures, verify, report and all.
Offline verify recomputes sets/bitfields from raw registers with an independent
oracle, binds candidates and framed command results, and never trusts PASS JSON.

Hosted normal/UBSan/ASan runs compile the actual collector/parser/builder and
publication implementation with only hardware/context boundaries substituted.
Fixed fixtures cover all input-instruction categories, including sparse/high
APICs, extra levels, hybrid asymmetric SMT, cache overflow and asymmetric cache
claims. Threaded publication tests distinguish hosted concurrency from guest
CPUs. Causal compiling mutants cover slot/APIC confusion, floor/ceil width,
package aliasing, BSP cloning, premature publication, invented LLC, fallback
authority, unsafe context, omitted CPU and legacy-summary drift. Compilation
errors and host timeouts never count as killed causal mutants.

## Finite guest population and inherited dependencies

Installed QEMU is 8.2.2. Before guest collection, record supported model/property
queries and freeze concrete launch strings. Planned focal geometries are
1x1x1, 1x4x2, 2x2x2, 1x4x1 and 1x3x2 (sockets x cores x threads), with three
distinct valid boots of the main 1x4x2 condition for both KVM and TCG, and one
boot of each remaining supported geometry/accelerator. Explicit leaf-B and
missing-leaf roles are separate and use only confirmed supported controls.
Unavailable guest leaf paths retain hosted coverage, with the limit declared;
no hybrid or physical topology is inferred from a model name. Any new failure
stops its finite role for diagnosis; there is no automatic replacement loop.

The inherited campaign remains 39 ordinary boots, 13 conditions, 1014 commands,
17 native families, complete scheduler positives/negatives and long soaks,
CPU-local/GS/preemption, locks, timers, workloads, native TSC, snapshot, memory,
mappings/ACK/quarantine, production and independent readback. Build candidates
are separate roles with exact flags, ELF, FAT and five payload identities.
No closed guest campaign is reused for a changed runtime. Source-only consumer
corrections, if necessary, retain their original rejection and causal controls.

## Storage and delivery admission

Initial free space is about 4 GiB on the durable filesystem and 3.6 GiB in the
existing tmpfs; memory availability is about 16 GiB. This is an inventory, not
admission for a complete campaign. Keep the accepted logical ZIP, all seven
parts, Git and essential evidence. Reuse existing lossless transport/checkpoint
and resource-admission code. Before expensive collection, measure declared
candidate/raw growth, active VM disk, four-GiB native/replay provisions and
64-MiB receipt reserve. Retire only task-owned reproducible temporary staging
or exactly reconstructible expanded scratch after authenticating its retained
compact inputs and checking active users; keep an exact retirement inventory.
No historical backup archive is authorized for deletion by this instruction.

The final ignored UTC backup directory contains source, authentic Git, complete
diff, received authority bytes, plans, candidates, raw proofs, negative/failure
inputs and declared FULL/PARTIAL/LOCAL_ONLY/NOT_REPLAYED availability. Validate
CRC, paths, types, modes and manifests, then replay under unprivileged isolated
consumers with original roots inaccessible and rehash after consumption. Common
ZIP envelopes below 100 MiB must reconstruct the exact logical ZIP. Transport
acceptance and maintainer acceptance remain separate.
