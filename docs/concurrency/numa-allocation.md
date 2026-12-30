# C14 physical page proximity

William accepted C13 and authorized this phase on 2026-12-28. The native
software gates passed at runtime commit 764b0a1f7a4aafc683f5bd84f01f5d0149aa71a2.
The fresh extracted replay completed with original-project reads denied in
parent and child: PASS_TOTAL_EXECUTOR_C14. The packaged source predates that
result; its final companion receipt records completion. See
[c14-executor-closure.md](c14-executor-closure.md). No maintainer acceptance
of C14 follows automatically from executor validation.

Prepare an optional immutable allocation index from the C13 plan before AP
startup and before CPU-local cache admission. Copy CPU-to-node identity, retain
physical order for provenance, index ranges by node, and sort each node's
reachable memory alternatives by directed distance then dense node index.
Node indices follow sorted firmware domains. Skip memoryless destinations and
distance 255. Metadata failure preserves the global allocator, without reducing
the admitted CPU or RAM population. No ACPI parsing or allocation occurs under
the PMM lock. The fixed index budget is separate and explicitly reported.

An eligible CPU first takes its local frame cache, then searches its node's
eligible bitmap spans. On local exhaustion, close cache admission outside the
backend lock, drain retired entries, re-resolve the current CPU under the
IRQ-save PMM lock and search its prepared order. Cache only truly local frames;
remote clients retain address-derived provenance and do not seed local spares.
Before activation or without a valid CPU identity, use the global path.
DMA, contiguous, aligned and address-limited calls retain their global path.

Node census joins a chunked, writer-maintained bitmap observation to the closed
cache directory under the PMM lock. Writers update already observed prefixes;
local fast paths may proceed between chunks. Eligible equals global free plus
cached retired plus client frames, separately per node and in the global cut.
No live page becomes free merely because its owner CPU differs from its node.

Validation must cover actual physical provenance, data round trips, local
exhaustion, ordered remote fallback, return to local after release, inverted
distances, memoryless nodes, unreachable nodes, concurrent return, pressure,
OOM, reservations, constrained/DMA limits and coherent node/global counts.
Use actual-C hosted tests with normal/UBSan/ASan and compiling causal controls,
then local two/four-node QEMU. Physical i9 validation remains C16. Preserve all
failed candidates, unchanged legacy controls, production TX-only and no push.

Reference: Linux v6.19-rc5 `mm/page_alloc.c`, `find_next_best_node` and
`build_zonelists`, at commit 0f61b1860cc3f52aef9036d7235ed1f017632193.
Use the local-first and prepared-fallback concepts; HobbyOS keeps its bitmap,
ownership and existing pressure contracts rather than importing Linux zones.

## Implementation and validation boundary

`numa_alloc.c` prepares the immutable index during NUMA boot preparation,
before CPU-local runtime admission. The independent 2-MiB index budget reports
an explicit reason on optional allocation failure. It does not cap CPUs/RAM.
`pmm_numa_origin` accepts an eligible page-aligned physical address and leaves
the output untouched on refusal. The node remains its source node across free
and reuse by another CPU. No topology-dependent allocation occurs for invalid
CPU identity or constrained requests. Distance 255 is excluded from ordinary
preferred fallback; constrained global requests retain their original policy.

Per-node census uses the same chunked observation and final cache closure as
the global census, not independently sampled counters. Writers maintain both
the global and node prefixes while the observer releases the PMM lock between
4096-frame chunks. No backend lock is held while closing cache admission.
The PMM re-resolves the current CPU after the IRQ-save backend acquisition.

Native actual-C checks: 84 focal executions (16 positive cases and 12 compiling
faults in normal/UBSan/ASan with leak checking), 123 inherited allocator cases
(17 scenarios and 24 mutants across three modes), 23 discovery/PMM/boot/ACPI
checks, and 33 actual command-registry checks. The focal suite includes real
threads, fixed-address physical-window data checks, complete pool exhaustion,
concurrent cross-CPU frees, observations during mutation, metadata failure,
unreachable/memoryless nodes and 2048 logical CPUs with 512 nodes.

Six fresh KVM boots passed: two nodes, four nodes, four with two distances
inverted, absence of SRAT, production with four nodes, and production without
SRAT. The three focal guests each held 2807 local pages, selected a remote
page, read back every page, and recovered the exact local page returned by a
different CPU. The remote alternatives were nodes 1, 1 and 2 respectively.
Both alternative nodes had equal eligible supply in the paired four-node
profiles. All focal guests also ran the unchanged 1024-round-per-CPU allocator
fixture, hardening and IRQ checks. Every command returned zero under the
existing dispatcher observer. This GDB observation supplies no timing claim.

Global OOM was exercised against the actual PMM in hosted C. Guest exhaustion
uses the real local node, leaving other RAM for kernel services; guest OOM
uses one bounded physical page still owned by the fixture. No physical-i9
measurement, global guest-memory starvation or NUMA performance claim follows.
All six complete post-boot disks and serial/debug/trace captures are retained.
Production remains TX-only. The largest stack frame is 2000 bytes (limit 2048);
the new allocation/test code peaks at 640 bytes. Kernel and image builds use
the canonical targets. See the eventual c14-executor-closure.md for delivery.

Final native roles are qemu07 through qemu12 in the C14 evidence directory.
The first six functional runs are preserved separately: their collector omitted
the mandatory storage-admission receipt, so they supply no final campaign
credit. The successor invokes the existing conservative native admission
(4 GiB plus its working allowance and 64-MiB failure reserve) before launching.
The same frozen kernel/images and unchanged commands passed all six successor
roles. The isolated replay also admits the unchanged four-GiB provision.

Before that continuation, guarded retention removed 417 exact C12 preparation
copies from `040-lock-reconciliation-20261228/delivery-stage01`, recovering
2,147,446,784 observed bytes. The final C12 ZIP and its complete extraction
remain intact, together with all native C12 evidence. That preparation directory
is now partial; reconstruct it from the retained ZIP rather than using it as a
complete input. Two earlier selection attempts refused before any unlink.
The C14 package includes the retirement journal and identity proofs; the
underlying C12 archive is a local dependency outside the C14 offline replay.
