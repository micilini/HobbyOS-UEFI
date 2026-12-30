# Bounded dispatch from idle

## Entry inventory

Both the BSP loop in kernel/kernel.c and the AP loop in smp_boot.c call
scheduler_idle_wait on their own idle stacks. Panic and probe halts have
separate contracts. The BSP publishes interrupt readiness with IF clear
before releasing the APs. In irq_bootstrap_cpu_run_runtime each AP checks
a real LAPIC tick. The disabled preemption and handoff gates cause its
epilogue to return before consuming need_resched. The bootstrap voluntary
selection leaves this request intact through readiness publication. Idle
must service it even if the first actual attempt encounters contention.

Previously idle disabled interrupts, used deferred preemption for an inbox
retry and otherwise called the blocking voluntary path only for a visible
obligation. A quiet local CPU could therefore reach the D1h test hook and
halt without looking at remote NORMAL work. At schedule_impl_at the former
success result included early exits, a continued current task, an idle
observation and a whole trip through switch_context. Only the observation
can support a sleep decision. Even that requires a fresh check.

## Decision and progress

The new entry requires a started scheduler, live GS binding, matching slot,
scheduler and APIC, published readiness, bootstrap and IRQ gates, an active
preemption facility with zero nesting and no IRQ, exception, epilogue,
reservation, drain or handoff in progress. Only the running local idle owner
can enter. IF stays clear. The request exchange occurs after these guards.
The attempt runs even if the exchange found zero. No ticket fallback or
recursive voluntary call is allowed. A refused probe retains a request.
The outer boot loops give interrupts a delivery boundary between attempts.
A resumed switch leaves the idle decision entirely, so the next attempt
starts from GS and checks ownership again.

The existing synchronous selector uses one budget of 3N + 1 for N online
slots. At most 2N hints cover INTERACTIVE and NORMAL, local first and then
cyclic by slot. A refused NORMAL admission can use at most N further
INTERACTIVE hints. One credit remains for the local idle observation.
The second pass cannot certify absence of NORMAL. A missing credit, a
reversible reservation hiding work or a lost local preference requires
another boundary. An acquire hint can prune a queue. Membership comes
from Q, including the result of a stale positive hint. These are individual
cuts. A later remote NORMAL publication can wait for another opportunity,
including when the observer was already asleep. There is no global empty
snapshot or new wake policy.

T protects task state, Q protects queue membership and S serializes class
admission. The general order is object, T by identity, Q by slot, S and R.
A registry lookup drops R before acquiring T. The selector's closed Q to
try-T exception still never waits for T. Only voluntary contention enters
the synchronous reference, reservation and ordered revalidation fallback.
A reservation remains READY demand. NORMAL admission under S requires zero
available INTERACTIVE and zero pending INTERACTIVE. Assignment consumes READY
once. The existing move, detach, physical witness and preimage paths apply.
Only the local Q and two exact T guards cross switch_context. The incoming
stack performs mandatory finish, including existing S-protected INTERACTIVE
assignment completion after commitment. The try-only bound covers attempts
and retries up to irreversible assignment. It gives no time bound on physical
completion or on a contended system. Empty observation uses Q and S without
a task writer. Quanta remain 5 and 20 ms. Accounting samples time without
creating a tick and charges real pending ticks to the outgoing owner.

Remote publication can precede notice delivery. Idle checks pending even
without due and uses the existing two-scan drain sharing REMOTE_WAKE_BUDGET.
Failure leaves the cell and pin live. Idle cannot decide the notice on an
incomplete drain. The producer still avoids remote Q. The handler exchanges
outstanding and arms due. Only actual service or an authoritative decision
retires the corresponding obligation. S protects requested and settled
class generations against later publishers. Before sleep the owner reads
request, inbox due/draining/pending, class debt and notification due and
outstanding again with IF clear. The D1h fixture remains after that check.
There is no selection between its delivery hook and the adjacent STI and
HLT. Pending interrupts can wake the halted CPU and take the real return
path. No synthetic tick, self interrupt or second IRQ return drives a retry.

## Observation boundaries and evidence

The optional IRQ latency build uses the same interrupt save on entry. On
guard rejection the exact saved flags go back through irq_restore. On both
STI exits the observer completes a pending slot with local IF still clear.
The existing close path validates ownership and retires the masked identity.
The prepared tail stores both endpoint cells using the ordered local TSC,
then publishes the sequence with release ordering. Its calibrated endpoint
excludes time halted and cannot count an intervening interrupt as idle work.
The production profile has no observer. The controller test exercises early
inactivity, nested masking and repeated publication and drain. The ELF reader
checks both STI instruction pairs and the dedicated selector call.

The SELFTEST trial starts an unbound NORMAL subject, observes the exact live
blocked generation off CPU and prepares a pinned NORMAL peer for each slot
except one AP. The target differs from the last CPU. An INTERACTIVE shell
sleeps during the measured interval. All mappings exist before the timer
hold. The target checks its idle owner, zero local demand and no local debt.
After timer exclusion it releases the residents. Each must perform actual
work before the producer wakes the subject locally on its last CPU. A READY
snapshot precedes the release to the target. Only that target records the
bounded selection, move, dequeue, physical assignment and arrival. The
resumed subject supplies independent task and lifecycle evidence. The
timer must be restored exactly without rescue.

For N slots, source s and target d, the stable trial spends N INTERACTIVE
credits plus ((s + N - d) mod N) + 1 NORMAL credits on pass zero. Membership
advances once on move and once on detach. The assigned sequence follows the
previous sequence by one and equals finish. The target's received vector,
timer, received tick and accounting counts must be unchanged. The reader
checks topology, causal observations and handler status for all seven
distinct boots. The loaded xAPIC trial requires every resident to contribute
work during the hold. The independent inherited xAPIC class test only
demonstrates NORMAL progress around its INTERACTIVE interval.

Run scripts/idle-pull-host.py run with a fresh --evidence directory, then
verify that directory with its verify mode. The producer declares 29 actual-C
scenarios and 14 compiling mutations in each of three compiler modes.
The hosted resume hook checks the instruction choice. Only the compiled
interlock and separate D1h guest roles supply the corresponding machine
evidence. For the aggregate, scripts/reschedule-ipi.py accepts the same
--evidence root across plan, build, idle, classes, focal, loaded, host,
regression, production, fixtures and verify. Each gate retains its original
prerequisites, including source and workload identity.

## Collected evidence

The closed build input is `955f7e933e5e4f444a10f9d60008675255d9320e640fa662b7756e9b0bc2e779`.
Its seven independent quiet attempts are in idle-pull-boots. The corresponding
record reader uses the topology and framed command from each boot. The
isolated archive includes an independent idle record component, fresh
hosted idle execution and an exact hosted rebuild in the aggregate. The
external receipt records the outcome. Neither an offline reader nor a
fresh hosted case confers additional guest credit.
