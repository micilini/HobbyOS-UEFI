# Reschedule notification

## Protocol before implementation

The accepted wake publishes READY under the task lock, the unique ordered
runqueues and scheduler coordination. Under that same destination queue the
publisher checks its resident task. Idle needs notification for eligible work.
A running NORMAL needs notification for eligible INTERACTIVE work. A running
INTERACTIVE retains its quantum. Creation, duplicate wakes, capacity refusals
and on-CPU departure intents do not issue notifications. Off-CPU completion
uses the same publication site as an immediate wake. The source and destination
CPU slots, physical APIC destination and request sequence travel by value.

Each destination has permanent storage. Its published sequence, outstanding
remote sequence and locally received obligation start at zero. Destination Q
serializes sequence allocation. After READY, each remote publication exchanges
its sequence into the outstanding word with acquire/release ordering. Only a
producer that replaces zero owns an ICR submission. Each coalescing exchange
also releases its publication. The elected producer submits after dropping the
scheduler locks and references, with its CPU identity still stable. No sender
waits for an acknowledgement. The same-CPU path records a local request.

The receiver exchanges the outstanding sequence for zero with acquire/release
ordering. The returned sequence covers the preceding chain of exchanges.
A publication after the exchange elects a sender even when the receiver still
has a local scheduling obligation. Zero on receipt is a redundant interrupt.
Submission completion never writes the outstanding word. A receiver may finish
before the sender records submission. Only the destination with IF clear
updates the local obligation. A scheduling decision commits its observed
obligation before a physical transfer, or when selection validly keeps the
current task. A failed lock try leaves the obligation and local request set.
The receiver can defer while pinned, nested, in an exception or during boot.

Runtime admission checks slot range, online state, completed binding,
handoff and IRQ readiness and the physical destination. A partially started
CPU remains under its existing bootstrap protocol. The FIXED vector is D1h,
above the device vectors and below class E synchronous maintenance. The
existing xAPIC and x2APIC transports retain their width checks, local IRQ
exclusion, ordering fences and bounded ICR polling. A pre-trigger busy timeout
gets one bounded additional submission. The transport returns its typed
result and counts pre-trigger retries, ambiguous sends and other final
failures. The scheduler terminates after a final failure. READY stays visible.

The handler records reception, merges the local obligation and sends EOI.
After validator exit, an outermost external IRQ may mint a single epilogue
token. The non-timer boundary checks the interrupted IF and the destination's
task context. It attempts ordinary nonblocking selection without adding tick
debt. Nested delivery is serviced on outer return or at the existing
preemption-enable boundary. Only the LAPIC timer accounts a tick. The
receiver checks a pending request with IF clear before the adjacent STI/HLT
idle sequence on both BSP and AP. A sender racing this check either already
set the local obligation or has an interrupt pending for the processor.

## Validation and retention

Start with real hosted producers, interleaved threads and compiling controls
in normal, UBSan and ASan builds. Exercise pre-trigger refusal and ambiguous
delivery separately, release-before-send, local delivery, nested IRQ exit,
trylock refusal, a request during selection and idle admission. Check the
compiled stub, IDT, IRQ journal and exact handoff. The diagnostic fixture
must bind the same task, wait, destination, vector, decision and execution
and compare the destination's actual tick counter across that interval.

The focal command uses the existing SELFTEST binding with a NORMAL subject
on a non-BSP slot and a NORMAL producer on the BSP. A real idle return holds
IF clear after its final pending check, holding no lock. The producer observes
the off-CPU wait and publishes through the identity API. The target observes
the new vector in its own LAPIC IRR before STI/HLT. Both the timer journal and
scheduler tick/accounting counters bracket the physical dispatch. The admitted hold has a three-second
monotonic deadline plus a ten-million-iteration bound. Startup has five
seconds and terminal cleanup another five. The shell retains the fixture
storage until reboot. Timeout releases the idle hold and cancels the wait.
The forced xAPIC focal uses KVM/SMP4.

The first formal KVM/SMP8 boot of the unmasked preparation recorded the D1h
IRR bit and one reception. The physical decision had timer reason 2, and
both independent tick counters advanced once. That structured command
failed. Its raw records do not establish which lock or interrupt got there
first. In the successor the real idle entry on the bound non-BSP temporarily
masks only its periodic timer LVT. An already pending local timer returns
through the normal interrupt path before wake admission. At most eight such
drains fit under the original startup deadline. The initial count and divider
stay programmed. A resident producer keeps interrupts enabled while the
subject resumes, and the shell sleeps on the existing BSP deadline. The
subject reads both counters with IF clear and restores the exact LVT on its
own CPU. The BSP supervises the bounded hold against monotonic time. On
failure a single marked rescue can wake the target solely to restore its
timer. A missing restoration is terminal. The gate requires reason 4,
zero intervening ticks, original vector/count/divider and a matched mask and
restore, with zero rescue submissions. Production excludes every timer hook.

Freeze a validated SELFTEST candidate and its production counterpart before
collecting the required roles. Collect three KVM/SMP8 and three TCG/SMP4
focals, plus a forced xAPIC focal if those six do not establish forced-mode
coverage. Keep their identities distinct from the 39 ordinary boots across
13 conditions with 26 commands per boot and 2 GiB RAM. Retain the 17 native
families, 11 scheduler positives/soaks, 43 negative/control roles, qualified
clock, waits, publication, class admission, accounting, production and
five-payload readback. Use the existing deadlines and one owned QEMU at a
time. Preserve a failed attempt and identify its cause or a finite successor
before recollection.

The first loaded trial stopped while the BSP was creating the producer's
stack. The maintenance record reported expected mask 0xf, acknowledged
mask 0xd and missing mask 0x2. The trace establishes the failed mapping.
The previous fixture allowed a parked subject to drive CPU 1 into its
IF-clear hold while the BSP still needed CPU 1's acknowledgement to finish
creating the sender. In the successor both mappings finish before the
fixture is armed. The BSP producer then enters a bounded preemption pin with
interrupts enabled before authorizing the hold. A real-thread preparation
control exercises both creation failures, a maintenance acknowledgement
during the second allocation and the interval before sender residency.
The first resident-sender preparation requested an INTERACTIVE task with a
SELFTEST slot binding. The real creation function refused it before allocation.
Both fixture workers now use the supported bound NORMAL system-worker path.
Hosted preparation checks the real creation policy through the first privileged
stack mapping. Slot binding and class admission retain their existing rules.

A separate forced-xAPIC KVM/SMP4 load role uses the canonical SELFTEST
image. Its first declaration started two bounded YIELD workers. Run-specific
status before and after the notification observes the same active workload.
The exact run must complete successfully. This eighth boot has
its own declaration and adds no ordinary or soak credit.

In development, two workers with one million yields each had already
completed at the second status observation. The notification itself passed
with zero intervening ticks. That boot failed the load evidence requirement.
The next load declaration uses four million yields per worker. It retains
both RUNNING observations and the 120-second asynchronous completion bound.

The four-million-yield development run passed with the load still running.
In its subsequent formal run the D1h return selected an already runnable
NORMAL load worker. The subject later resumed with unchanged tick counts.
The direct subject handoff failed. The next dedicated four-CPU load created
the same YIELD workers using the existing SELFTEST binding on the two APs
outside the sender and receiver. Both run-specific status commands observed
their lifetime identities, actual execution slots and task runtime. Ordinary YIELD and
the scheduling and FIFO rules keep their existing behavior.

With one bound worker per load AP both advanced during the direct handoff,
but both remained at the 120-second completion deadline. A voluntary
selector may choose local idle when the only eligible task is current.
The final capture does not record the sequence of all those choices.
The paired preparation gives each load AP two eligible NORMAL tasks,
all four running the original four million YIELD iterations. A member
that finishes first can give up at most four million additional turns
while its partner completes. The existing async wait requires the same
whole run to finish within its original 120-second budget. Both intervening
status commands require four live identities and advancing runtime on
the two APs separate from the sender and receiver.

The stopped production role also reads the shared IDT, its descriptor and
the permanent notification state through the existing read-only GDB capture.
The decoder uses production-compiled offsets, matches all 224 external gates
to ELF stubs, binds each mailbox to its discovered APIC and checks sequence
bounds that hold even in the middle of a publication. Altered descriptor,
gate and mailbox bytes must be rejected. The QMP UUID and stopped state bind
this observation to the same production capture. It carries no timing or
ordinary-boot credit.

The Intel APIC priority and IRR/ISR rules define why a pending D1h can be
observed while the timer is also pending and why class E maintenance retains
priority. Linux documents the ordering required across a wake/sleep pair and
its use of runqueue ownership in reschedule requests. Here, a separate
permanent destination sequence and the physical idle admission supply those
guarantees. [Intel SDM, volume 3A, sections 12.8.3 and 12.8.4](https://cdrdv2-public.intel.com/835754/253668-sdm-vol-3a.pdf)
[Linux memory barriers, v6.4](https://www.kernel.org/doc/html/v6.4/core-api/wrappers/memory-barriers.html)
[Linux scheduler, v6.4](https://github.com/torvalds/linux/blob/v6.4/kernel/sched/core.c#L981-L1002)

Keep the accepted wake ZIP and verified companions. Share immutable candidates
and pack completed raw data losslessly using the existing retention tools.
Record free space and the dependencies of any retirement before collection.
Retain raw serial and framed observations, actual tool identities, compiler
arguments, retrievable test sources, mutation recipes and exact statuses.
Re-extract the final review artifact and run its declared consumers in
isolation with original roots inaccessible.

## Reschedule executor evidence

The separate xAPIC load boot `9192e95e-2bbb-4050-9169-affb733a292c`
observed the destination's D1h gate and IRR bit, interrupt-return selection
and physical subject dispatch under unchanged timer and accounting counters.
The lab restored the destination LVT and all four load workers completed.
Ordinary, negative, soak and production roles kept their own boot identities.
