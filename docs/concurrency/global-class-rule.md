# System-wide class admission and service

The accepted remote queue, the D1h transport and the synchronous bounded
selector already exist. The policy remains INTERACTIVE before NORMAL, FIFO
within each eligible queue, with quanta of 5 and 20 ms. This extension
directs the existing selector to useful work when local placement would
leave capacity unused. There is no general idle pull or periodic balancer.

## Ownership before implementation

T protects one task and Q its execution queue. S serializes class admission.
R protects the registry. The order remains object, identity-ordered T,
slot-ordered Q, S, R. Lookup drops R before T. The closed Q to try-T window
and the exact two T and local Q physical transfer are unchanged.

| State | Authority and lifetime | Transfer |
| --- | --- | --- |
| Running INTERACTIVE | Current execution, T and local Q. The owner publishes resident class with release ordering | Physical finish replaces current. No remote selector borrows its pointer |
| Eligible READY | T, Q, S and registered membership. Each queue contributes its eligible FIFO prefix to g_interactive_available | Movement refreshes both queues under the same S. A reversible selection retains membership and its reference until commit or abort |
| Admitted off-CPU wake | T and S, generation-checked value, registry pin and exclusive stack cell. interactive_pending covers completion and remote delivery | Only the original destination inserts READY. The same S transaction retires pending, pin and cell |
| Committed INTERACTIVE | S transfers one detached READY to interactive_assignment and g_interactive_assigned. The exact handoff owns both tasks | Only the physical finish publishes the new resident and retires that assignment |
| Departing on CPU | Execution lifetime, transferred T and Q. A winning DEPARTURE also has a pin | No new demand before physical exit. Finish publishes COMPLETION under S or requeues a still runnable outgoing task after clearing on_cpu |
| Class service | S protects one request per eligible CPU, represented by permanent per-slot generations. A request carries no task or reference | The destination settles only its own observed request at a coordinated decision. A late publisher cannot be acknowledged by an earlier decision |

At a coordinated cut unassigned demand equals available plus pending.
Assignments equal the sum of committed incoming INTERACTIVE flags. They
have already left availability. Running tasks and departures contribute zero
extra demand. Arrival counts partition pending by immutable destination.
Unfinished selection and service reservations subtract nothing from demand.
The existing common cut saves each task before mutation under T and Q.
Its four attempts, typed pending rows and copy-only accounting remain intact.

NORMAL entry and successful continuation both require zero unassigned demand
under S. A prior lawful decision may already be in flight when new work
arrives. It then owes reconsideration through the new notification, including
when the previous task first becomes eligible at physical finish. A failed
try retains the request. No new permission to continue follows from BUSY.

## Placement and notification

An INTERACTIVE winner prefers its online last slot, then the producer, then
other online slots in ascending slot order. Exclude committed assignments,
resident INTERACTIVE and slots already covering demand when capacity remains.
Check pending arrivals under the same S before committing another winner.
With all slots covered, keep the existing fallback and leave the descriptor
immutable. NORMAL retains its existing placement. Acquisition of the remote
Q by a producer is forbidden. Slot bindings determine physical APIC IDs.

Every remote descriptor already has its own delivery notification after
release publication. At READY publication reconsider actual service capacity
under S. This covers local and remote semaphore, input, timer, identity,
cooperative cancellation and finish winners. Creation retains initial local
membership. Both creation and runnable finish requeue offer service after
publication. Opening a laboratory FIFO prefix also requires reconsideration.
A newly suitable CPU at finish or boot can cover older uncovered work.
A stale placement is repaired by ordered selection of the existing READY
node. Its original descriptor is consumed exactly once. A competing selector
may commit the same service first. Redundant notices then settle safely.
A voluntary reservation that aborts keeps demand visible.

Bound each search by HOBBYOS_MAX_CPUS. Keep at most one unpaid request per
CPU. Rank available service ahead of a slot with an incoming descriptor.
Only uncovered READY demand earns a new request. A producer carries the
destination set by value and submits after releasing scheduler guards, with
IF clear. Remote signals share the existing acquire-release binary latch,
rearm, one PRE_TIMEOUT retry and terminal refusal semantics. A local drain
already leads to selection. A local notification uses owner-local debt,
with a single edge for an incoming NORMAL returning through a fresh stack
when required. No lock retry sends a stream of self interrupts.

A hard handler receives the latch and records debt, with EOI and selection
at their existing boundaries. Outer IRQ return, preempt enable, IRQ restore,
voluntary entry and the final IF-clear idle check provide service without
periodic discovery. An idle observation with unresolved work preserves
the request. A CPU running INTERACTIVE keeps its quantum. The prior bounded
drain, try-only IRQ selection and tick accounting are independent. Under
sustained contention another eligible boundary can still be needed.
No fixed latency, fictitious charge or global instantaneous stop is implied.

The arrival population cannot exceed the live stack lanes. A permanent
destination bit cannot fill up on a second request. A serial must never wrap
into a live identity. Exhaustion or corruption is terminal. Failed wake
preflight, obsolete generation and reversible reservation create no debt or
new owner. Reaping retains every existing terminal, membership and lifetime
condition.

## Late admission contention after delivery

An eligible non-tick notification may finish an actual inbox delivery,
preview a local candidate and lose the try on S. The handoff has not
committed and no accounting debt has been charged. The existing second
selection pass may then spend one remaining queue probe on that local
class. This is mutually exclusive with the INTERACTIVE promotion pass.
Only the rank survives the first preview. Release every T and Q, discard
the candidate, take a fresh local FIFO head and try the ordered task pair
once for that probe. Validate global admission under S again. Even a
new INTERACTIVE publication between probes prohibits NORMAL entry.
A withdrawn candidate, a Q or T miss, or persistent S contention returns
debt to the next eligible boundary. The notification remains outstanding.
There is no new ticket wait, scan, drain, request, timer charge or IPI.
The original two passes, 3N+1 queue probes, one task pair try per probe
and eight delivery attempts remain the bounds. Only an actual switch in
the interrupt return can satisfy the direct-dispatch test.

## Observed service

On 2026-12-15 the executor verified seven distinct guests against the current
build. The producer, prior CPU and non-idle NORMAL destination differed
on each. D1h entered and returned once at the destination. The first switch
after the census resumed the matching subject by task, lifecycle and wait.
Neither timer nor accounting advanced inside the measured hold. Each record
has one new settled generation and zero rescue. The xAPIC load separately
records progress by all four workers.
