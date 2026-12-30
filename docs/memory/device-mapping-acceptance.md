# Device mapping acceptance and comparison limits

## Maintainer decision recorded on 2026-10-16 UTC

The maintainer explicitly accepts the device-mapping cache work and authorizes
development to proceed. The acceptance state is
`APPROVED_WITH_TIMING_LIMITATION`, and approved roadmap progress is **2/13**.
This is a new maintainer decision, not an independent review verdict or a
retroactive change to any measurement. It supersedes the earlier requirement
to remain at 1/13 while waiting for qualified virtual timing comparisons.

Repeated finite investigations did not establish the required temporal authority
in the available QEMU/KVM environment. This does not establish that measurement
is universally impossible, that the clock is defective, that every excess comes
from the host, or that HobbyOS matches Linux latency. The measurement state
remains `BLOCKED_TIMING_AUTHORITY` / `INCOMPLETE_QUALIFIED_SERIES`; it no longer
blocks development by itself under this explicit decision. Original failures
and rejected probes retain their original results.

Continue comparisons against Debian/Linux in QEMU when equivalent boundaries,
workloads, identities and measurement authority are available. If a comparison
cannot be measured with sufficient authority in that environment, document the
specific missing capability and classify that comparison as optional and
nonblocking. Do not repeat the same population until a favorable sample appears.
Keep mechanism counts, operation durations, complete IRQ-disabled windows and
user-visible behavior distinct.

This exception concerns unavailable qualified comparisons. Functional, integrity,
concurrency, production and regression tests remain mandatory. A concrete runtime
defect is not excused, existing oracles are not relaxed, and missing timing data
cannot be invented. Future experiments need a discriminating hypothesis and a
finite plan. Physical capture remains `PENDING_PHYSICAL_CAPTURE`, reserved for
the maintainer at the planned physical closure.

The next per-CPU/preemption work may now proceed under its own roadmap contract.
This acceptance/handoff changes documentation only and does not implement it,
change scheduling or clocks, or authorize unrelated host changes.

## Accepted implementation

Branch: `feat/smp-concurrency`. Runtime:
`ee56ce1be0413dacae5b76ddb71d92763c073c08`, tree
`7b5101ba4de21fc5bf3fa514d70957c98940e7b1`, predecessor
`07227e6d0b39778b9a0cbcf3d9e1e20c5db1965b`. C/build input digest:
`fe18a8f08203755c0bb4e7c522c370f6c6bccfdc56b1136e06d0eb4830d11a51`.
Validator/documentation continuation began at
`66bce97308e083b3806aa15c46021abc692406ef` and reached
`45afba5ed6323c84a1524f75def4e45867ff2295` before this decision. There is no
difference in `kernel/`, `bootloader/`, `shared/` or `makefile` between that
runtime and the pre-decision head.

Physical cache history, live-alias conflicts, capacity/size fallback, range
maintenance with completion fences and bootstrap flushes are preserved. Fresh
installation requires the real seal and zero leaves before publication. Clean
acquisition emits no synchronization request. Release/drain emits one synchronous
request and checks every required CPU acknowledgement before reuse; late failure
retains quarantine and backing lifetime.

Functional closure contains 39 ordinary boots across thirteen conditions and
1,014 structured commands: 38 new boots and one compatible adoption. Seventeen
native families, production/readback and additional roles are covered. The ten
specialized records remain separate, with six final mechanism boots and one VM
shared with the ordinary matrix. Original collector failures and later native
replays remain distinct; replay does not create additional boots.

Clean-cycle request counts changed from 4 in the global-writeback baseline to
3 in the predecessor and 1 in the accepted runtime. Clean acquisition changed
from 3 to 2 to 0 requests. The measured Debian implementation also had 0 on
acquisition and 1 for its cycle. A 75% reduction in cycle request count is not
a demonstrated 75% speedup, equal latency or whole-system superiority.

## Measurement history and limits

The original twelve timing slots closed without retries: reference-before 2/3
qualified, current acquisition 0/3, current primitives 1/3, reference-after 1/3.
None supplies the complete qualified comparison. Their offline trace retains
49,152 attempts, 48,935 eligible probes, 217 invalid probes and fourteen
post-calibration envelope refusals.

Later host/guest tracing, boundary diagnostics and the explicitly authorized
isolated host boot narrowed some causes without resolving all excesses. The
last four guest diagnostics retain 16,384 attempts, 16,262 eligible probes and
122 invalid probes. Four of 8,128 eligible post probes exceed their unchanged
allowances: three boots were refused, one qualified in its diagnostic role.
Two traced excesses have complete local coverage but no demonstrated
outside-guest intersection; their cause remains unassigned. No panic/fatal
marker was found in those four VM log sets. This is not proof that rare delays
cannot recur or affect a future workload.

The subsequent Intel PT preflight executed three owned host helpers and no
guest boots. Offline executable closure yielded native instruction decoding
without indicated loss or decode errors. This proves host-helper replay, not
guest causality, continuous residency or a guest/host clock bridge. The same-boot
vDSO reconstruction remains explicitly identified as derived input.

The three retained Debian 6.12.111 boots provide 27 measurements. Their nine
valid 16-KiB BAR cycles span 15,381–169,209 ns, and acquisitions 577–2,110 ns.
They do not implement the same observer qualification or full IRQ-disabled
boundary. No qualified latency ranking follows. An observer envelope of a few
microseconds is not the complete mapping duration, a measured user-visible
pause, or a guarantee of imperceptibility.

## Handoff and authorized retirement

The maintainer explicitly authorized replacing old `backups/` contents with a
compact final review delivery to free disk. Preserve current source, authentic
Git identities, functional replay dependencies, selected diagnostic inputs,
failure history and this decision before retiring superseded copies. Verify
the declared replay with original roots inaccessible before deletion. The
availability ledger must distinguish included bytes from retired historical
raw data; old local paths are historical locations, not continued availability.
This is a one-time replacement authorization, not permission to delete future
evidence routinely.

The external handoff includes the visible maintainer message as a hashed UTF-8
conversation transcription, not an uploaded original file. Historical instructions
and receipts retain their original bytes and older acceptance fields. The present
decision applies separately and chronologically.
