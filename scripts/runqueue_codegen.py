"""Current queue ownership and emitted mechanisms; not guest execution credit."""
import re
import memory_evidence as E
import per_cpu_evidence as V
import tlb_current as T


def dispatch_lock_contract(scheduler_text, queue_text):
    """Check the closed blocking/try-only call path in the actual C view."""
    def bodies(text):
        text = re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)
        return {name: re.sub(r'\s+', '', body) for name, body in T.functions(text).items()}
    scheduler, queue = bodies(scheduler_text), bodies(queue_text)

    def require(body, tokens, reason):
        E.require(all(body.count(token) == 1 for token in tokens), reason)

    require(scheduler['schedule_impl_at'], (
        'scheduler_select_dispatch(slot,wait_for_lock,pass!=0,&budget,&dispatch)',
        'if(!budget)break;--budget;if(!scheduler_probe_queue(slot,&cpu->runqueue,recheck,false,&dispatch))break;',
        'boollocal_delivery=!pass&&notification_boundary&&cpu->notification.due&&'
        'cpu->inbox.consumed!=consumed_before&&dispatch.source==&cpu->runqueue&&dispatch.rank!=SCHED_SELECT_IDLE;',
        'recheck=dispatch.rank;scheduler_dispatch_abort(&dispatch);if(!local_delivery)break;',
        'if(wait_for_lock)scheduler_coordination_lock();else if(!scheduler_coordination_trylock())'.replace(' ', ''),
    ), 'RUNQUEUE_DISPATCH_LOCK_MODE')
    require(scheduler['scheduler_select_dispatch'], (
        'for(uint32_trank=0;rank<(interactive_only?1u:2u);++rank){',
        'if(!available)continue;',
        'scheduler_probe_queue(slot,&g_scheduler_cpus[source].runqueue,(scheduler_selection_rank_t)rank,blocking,out)',
        'scheduler_probe_queue(slot,&cpu->runqueue,SCHED_SELECT_IDLE,blocking,out)',
    ), 'RUNQUEUE_SELECTION_LOCK_MODE')
    E.require(not any(token in scheduler['scheduler_select_dispatch'] for token in
              ('scheduler_coordination_', 'g_interactive_available')),
              'RUNQUEUE_SELECTION_LOCK_MODE')
    # Eligibility fails before the pair try. A contended nonblocking try
    # additionally reports PROBE_BUSY before returning the pending request.
    probe = scheduler['scheduler_probe_queue']
    ineligible = (
        'if(!task_affinity_allows(&next->affinity,slot)||!scheduler_local_admission(slot)){'
        'scheduler_dispatch_abort(&selected);out->busy=1;returnfalse;}')
    contended = (
        'scheduler_dispatch_abort(&selected);out->outcome=PROBE_BUSY;out->busy=1;returnfalse;}')
    require(probe, (
        ineligible,
        'scheduler_runqueue_pair_enter(local,source,!blocking,&selected.queues)',
        'task_state_result_tstate_result=scheduler_runqueue_try_tasks(&selected.queues,local,prev,next,&selected.states);',
        'if(state_result==TASK_STATE_BUSY&&!blocking){',
        contended,
        'if(state_result!=TASK_STATE_BUSY)scheduler_state_require(state_result);else{scheduler_registry_require(task_registry_get(',
        'task_state_pair_enter(prev,next,false,&selected.states)',
    ), 'RUNQUEUE_PROBE_LOCK_MODE')
    require(probe, (
        'if(blocking){scheduler_observe_before_write(prev);if(next!=prev)scheduler_observe_before_write(next);}'
        'elseif(!scheduler_try_observe_selection(prev,next)){out->busy=1;scheduler_dispatch_abort(&selected);returnfalse;}',
    ), 'RUNQUEUE_SELECTION_PREIMAGE')
    preserve = scheduler['scheduler_try_observe_selection']
    require(preserve, (
        'if(!__atomic_load_n(&g_task_observation_cut.active,__ATOMIC_SEQ_CST))returntrue;',
        'task_registry_result_tacquired=task_registry_try_enter(&registry);'
        'if(acquired==TASK_REGISTRY_BUSY)returnfalse;scheduler_registry_require(acquired);',
        'task_observation_cut_preserve(&g_task_observation_cut,scheduler_task_identity(prev),scheduler_delivery_preimage,prev);'
        'if(status==TASK_OBSERVE_OK&&next!=prev)status=task_observation_cut_preserve(&g_task_observation_cut,'
        'scheduler_task_identity(next),scheduler_delivery_preimage,next);scheduler_registry_leave(&registry);',
    ), 'RUNQUEUE_SELECTION_PREIMAGE')
    E.require(preserve.count('task_registry_try_enter(')==1 and
              not re.search(r'\b(?:spin_lock|task_registry_enter|scheduler_registry_enter|scheduler_coordination_lock)\(',preserve),
              'RUNQUEUE_SELECTION_PREIMAGE')
    E.require(probe.index(ineligible) < probe.index('scheduler_runqueue_try_tasks(') <
              probe.index('if(state_result==TASK_STATE_BUSY&&!blocking)') <
              probe.index(contended) <
              probe.index('task_registry_get(') < probe.index('scheduler_runqueue_reserve(') <
              probe.index('scheduler_runqueue_pair_leave(') <
              probe.index('task_state_pair_enter(') < probe.rindex('scheduler_runqueue_pair_enter('),
              'RUNQUEUE_PROBE_LOCK_MODE')
    require(queue['scheduler_runqueue_pair_enter'], (
        'scheduler_runqueue_enter(a,try_only,&pair.guards[0])',
        'scheduler_runqueue_enter(b,try_only,&pair.guards[1])',
    ), 'RUNQUEUE_PAIR_LOCK_MODE')
    require(queue['scheduler_runqueue_enter'], (
        'if(try_only){if(!spin_trylock(&queue->lock))returnSCHED_RUNQ_BUSY;}elsespin_lock(&queue->lock);',
    ), 'RUNQUEUE_PRIMITIVE_LOCK_MODE')
    require(queue['scheduler_runqueue_try_tasks'], (
        'task_state_pair_enter(outgoing,incoming,true,out)',
    ), 'RUNQUEUE_TASK_TRY_MODE')
    blocking = scheduler['scheduler_coordination_lock']
    trying = scheduler['scheduler_coordination_trylock']
    E.require(blocking.count('spin_lock(&g_scheduler_lock)') == 1 and
              trying.count('spin_trylock(&g_scheduler_lock)') == 1 and
              'spin_lock(' not in trying and 'scheduler_coordination_lock(' not in trying,
              'RUNQUEUE_COORDINATION_TRY_MODE')
    return dict(status='PASS', selection_mode_forwarded=True, queue_pair_try_only=True,
                task_pair_try_only=True, coordination_try_only=True,
                voluntary_task_admission='ONE_CERTIFIED_TRY_THEN_PINNED_BUSY_FALLBACK',
                preview='BOUNDED_QUEUE_HINTS_WITH_EXACT_CLASS_COMMIT',
                authority='Static current C call-path fence; not execution credit.')


def transfer_identity_contract(scheduler_source, state_source):
    scheduler=T.functions(scheduler_source)
    state=T.functions(state_source)
    dispatch=scheduler['schedule_impl_at']
    switch=scheduler['scheduler_switch_locked']
    finish=scheduler['scheduler_finish_switch']
    observe=state['task_state_transfer_observe']
    begin=state['task_state_transfer_begin_observed']
    E.require(all(part in observe for part in (
        'previous_sequence == UINT64_MAX', 'irq_is_enabled() || preempt_count()',
        'cpu_local_current_slot(&slot)', 'uint32_t apic = lapic_get_id();',
        'apic != cpu_local_apic_raw()', '.previous_sequence=previous_sequence',
        '.slot=slot, .apic=apic, .active=1')),
        'RUNQUEUE_DEPARTURE_OBSERVATION')
    E.require(dispatch.index('irq_flags_t flags = irq_save();') <
              dispatch.index('task_state_transfer_observe(') <
              dispatch.index('scheduler_select_dispatch(') <
              dispatch.index('scheduler_switch_locked(') and
              'scheduler_switch_locked(slot,dispatch.next,&dispatch,&departure' in dispatch and
              'departure.slot==slot' in dispatch and 'departure.apic==cpu->apic_id' in dispatch,
              'RUNQUEUE_DEPARTURE_SCOPE')
    E.require('departure->previous_sequence!=handoff->sequence' in switch and
              switch.index('departure->previous_sequence!=handoff->sequence') <
              switch.index('scheduler_dispatch_end_reservation(dispatch,true)') <
              switch.index('queue_detach_locked(next)') < switch.index('++handoff->sequence'),
              'RUNQUEUE_DEPARTURE_REVALIDATION')
    E.require(all(part in begin for part in (
        'transfer_ready(pair,outgoing,incoming,sequence)', 'witness->active != 1',
        'witness->previous_sequence == UINT64_MAX', 'sequence != witness->previous_sequence + 1u',
        'witness->slot != pair->slot', 'witness->slot != cpu_local_slot_raw()',
        'witness->apic != cpu_local_apic_raw()', '!handle_matches(witness->outgoing,outgoing)',
        'transfer_publish(pair,outgoing,incoming,sequence,witness->apic)', 'witness->active = 0;')) and
        'lapic_get_id(' not in begin, 'RUNQUEUE_DEPARTURE_CONSUMPTION')
    E.require('transfer_publish(pair,outgoing,incoming,sequence,lapic_get_id())' in
              state['task_state_transfer_begin'] and
              'pair->apic != lapic_get_id()' in state['task_state_transfer_finish'] and
              switch.index('task_state_transfer_begin_observed(') <
              switch.index('handoff->owner_apic_id=handoff->state_pair.apic;') <
              switch.index('switch_context(') and
              finish.index('task_state_transfer_finish(') <
              finish.index('if (!state_transfer_valid) failed|=FF_TASK_STATE;') <
              finish.index('if (handoff->owner_apic_id != handoff->state_pair.apic) failed |= FF_WRONG_APIC;') <
              finish.index('if(failed)') < finish.index('scheduler_accounting_switch(') and
              'lapic_get_id(' not in switch and 'lapic_get_id(' not in finish,
              'RUNQUEUE_PHYSICAL_WITNESS_BOUNDARY')
    E.require('pair_members(pair, outgoing, incoming)' in state['transfer_ready'] and
              'preempt_count() == pair->count + 1u' in state['transfer_ready'] and
              'transfer_ready(pair,outgoing,incoming,sequence)' in state['task_state_transfer_begin'] and
              'pair_members(pair, outgoing, incoming)' in state['task_state_transfer_finish'] and
              'preempt_count() != pair->count + 1u' in state['task_state_transfer_finish'],
              'RUNQUEUE_EXACT_TASK_TRANSFER')
    return dict(status='PASS',departure='SINGLE_USE_PHYSICAL_ENTRY_WITNESS',
                arrival='INDEPENDENT_PHYSICAL_READ',continuous_local_scope='IF_CLEAR',
                authority='Current source boundary checks; separate C and guest execution required.')


def source_contract(root=E.ROOT):
    scheduler=T.functions((root/'kernel/src/core/scheduler.c').read_text())
    state=T.functions((root/'kernel/src/core/task_state.c').read_text())
    queue=T.functions((root/'kernel/src/core/scheduler_runqueue.c').read_text())
    transaction=scheduler['scheduler_task_enter_mode']
    E.require(transaction.index('irq_save()')<transaction.index('task_state_enter(')<
              transaction.index('scheduler_runqueue_enter(')<transaction.index('scheduler_coordination_lock('),
              'RUNQUEUE_TRANSACTION_ORDER')
    leave=scheduler['scheduler_task_leave_reference']
    E.require(leave.index('scheduler_coordination_unlock(')<leave.index('scheduler_task_release_queues(')<
              leave.index('task_state_leave(')<leave.index('scheduler_reference_put(')<leave.index('irq_restore('),
              'RUNQUEUE_LIFETIME_RELEASE_ORDER')
    release=scheduler['scheduler_task_release_queues']
    E.require(release.count('scheduler_runqueue_leave(')==1 and
              'scheduler_runqueue_leave(&transaction->queue)' in release and
              'wake_queues' not in release and
              'g_scheduler_cpus[local].runqueue,false,&transaction.queue' in scheduler['scheduler_wake_enter'],
              'RUNQUEUE_WAKE_LOCAL_RELEASE')
    selection=scheduler['scheduler_probe_queue']
    E.require(selection.index('task_registry_get(')<selection.index('scheduler_runqueue_reserve(')<
              selection.index('scheduler_runqueue_pair_leave(')<selection.index('task_state_pair_enter(')<
              selection.rindex('scheduler_runqueue_pair_enter(') and
              'scheduler_selection_matches(' in selection and
              'scheduler_runqueue_reserved(' in selection and
              'scheduler_runqueue_try_tasks(' in selection,'RUNQUEUE_RESERVATION_REVALIDATION')
    dispatch=scheduler['schedule_impl_at']
    scan=scheduler['scheduler_select_dispatch']
    E.require(scan.index('scheduler_runqueue_class_hint(')<scan.index('if (!available) continue;')<
              scan.index('scheduler_probe_queue('),'RUNQUEUE_EMPTY_AVAILABILITY_FILTER')
    hint=queue['scheduler_runqueue_class_hint']
    E.require('__atomic_load_n(&queue->class_hint,__ATOMIC_ACQUIRE)' in hint and
              not re.search(r'\b(?:spin_lock|spin_trylock|task_state_enter|clock_now_ns)\s*\(',hint),
              'RUNQUEUE_AVAILABILITY_READ_ONLY')
    E.require('3u*g_scheduler_online_count+1u' in dispatch and 'pass<2u' in dispatch and
              dispatch.index('scheduler_coordination_trylock(')<dispatch.index('scheduler_charge_pending_ticks_locked(') and
              'need_resched=1' in dispatch,'RUNQUEUE_BOUNDED_ADMISSION')
    switch=scheduler['scheduler_switch_locked']
    E.require(switch.index('next->task_class==TASK_CLASS_NORMAL &&\n        (g_interactive_available || g_wake_stats.interactive_pending)')<
              switch.index('scheduler_dispatch_end_reservation(dispatch,true)')<
              switch.index('scheduler_runqueue_move(')<switch.index('queue_detach_locked(next)') and
              switch.index('scheduler_reference_put(')<switch.index('scheduler_coordination_unlock(')<
              switch.index('else scheduler_runqueue_require(scheduler_runqueue_leave(guard))')<
              switch.index('task_state_transfer_begin_observed(')<switch.index('switch_context('),
              'RUNQUEUE_EXACT_HANDOFF_BOUNDARY')
    finish=scheduler['scheduler_finish_switch']
    E.require(finish.index('task_state_transfer_finish(')<finish.index('scheduler_accounting_switch(')<
              finish.index('cpu->current = next')<finish.index('prev->on_cpu = 0') and
              'handoff->queue_guard.queue==&cpu->runqueue' in finish and
              'handoff->queue_guard.holder==slot' in finish and
              finish.rindex('scheduler_runqueue_leave(')<finish.rindex('task_state_pair_leave(') and
              'scheduler_registry_enter' not in finish,'RUNQUEUE_PHYSICAL_COMMIT')
    watch=finish[finish.index('if (g_preempt_switch_reason[slot] >= 2u) {'):]
    E.require(watch.index('uint32_t transfer_references=preempt_count()') <
              watch.index('scheduler_coordination_lock()') <
              watch.index('g_preempt_watch_task.id == prev->id') <
              watch.index('scheduler_coordination_unlock()') <
              watch.index('g_preempt_switch_reason[slot] = 0;') and
              'g_preempt_watch_task.lifecycle_generation == prev->lifecycle_generation' in watch and
              '.lock_set_verified=state_transfer_valid' in watch,
              'RUNQUEUE_PREEMPTION_OBSERVATION_SCOPE')
    transfer_identity_contract((root/'kernel/src/core/scheduler.c').read_text(),
                               (root/'kernel/src/core/task_state.c').read_text())
    for name in ('scheduler_runqueue_enqueue','scheduler_runqueue_dequeue','scheduler_runqueue_move'):
        E.require('task_owned(' in queue[name] and 'g_scheduler_lock' not in queue[name] and
                  'scheduler_coordination_' not in queue[name],'RUNQUEUE_INDEPENDENT_MEMBERSHIP')
    E.require('if (b->slot < a->slot)' in queue['scheduler_runqueue_pair_enter'],
              'RUNQUEUE_SLOT_ORDER')
    account=scheduler['scheduler_account_local']
    E.require('scheduler_accounting_charge(' in account and not re.search(
        r'\b(?:spin_lock|spin_trylock|task_state_enter|scheduler_runqueue_enter|scheduler_coordination_lock)\s*\(',account),
        'RUNQUEUE_ACCOUNTING_INDEPENDENT')
    __import__('stack_current').verify_retirement(scheduler)
    cut=T.functions((root/'kernel/src/core/task_observation_cut.c').read_text())
    marker=scheduler['scheduler_cut_begin']
    E.require('task_observation_collect_at_cut(' in scheduler['scheduler_snapshot_tasks'] and
              marker.index('task_observation_cut_prepare(')<marker.index('irq_save()')<
              marker.index('scheduler_runqueue_enter(')<marker.index('task_observation_cut_activate(')<
              marker.index('scheduler_runqueue_leave(')<marker.index('irq_restore(') and
              'slot<g_cpu_count' in marker and
              not re.search(r'\b(?:task_state_enter|scheduler_registry_enter|scheduler_fill_snapshot_impl|kmalloc(?:_shared|_aligned)?|serial_write_all)\s*\(',marker) and
              transaction.index('scheduler_runqueue_enter(')<transaction.index('scheduler_observe_before_write(')<
              transaction.index('scheduler_coordination_lock(') and
              selection.rindex('scheduler_runqueue_pair_enter(')<selection.index('scheduler_observe_before_write(prev)') and
              'if (next!=prev) scheduler_observe_before_write(next);' in selection and
              '__atomic_load_n(&cut->users,__ATOMIC_SEQ_CST)' in cut['task_observation_cut_prepare'] and
              'sequence==__atomic_load_n(&cut->active,__ATOMIC_SEQ_CST)' in cut['task_observation_cut_preserve'] and
              cut['task_observation_cut_finish'].index('&cut->active,0')<
              cut['task_observation_cut_finish'].index('&cut->busy,0') and
              '#define TASK_OBSERVATION_ATTEMPTS 4u' in (root/'kernel/src/core/task_observation.h').read_text(),
              'RUNQUEUE_BOUNDED_SNAPSHOT')
    return dict(status='PASS',blocking_order='object -> identity ordered task states -> slot ordered queues -> class/lifecycle coordination -> registry',
        selection_budget='3 * online CPUs + 1',irq_pair_attempts=1,task_locks_cross_switch=2,
        irq_pair_scope='One try per probe. Pass two can recheck one fresh local head after delivered work lost S.',
        queue_locks_cross_switch=1,coordination_locks_cross_switch=0,registry_crosses_switch=False,
        global_queues=False,global_class_coordination=True,local_accounting_has_task_lock=False,
        snapshot_attempts=4,snapshot_protocol='COMMON_CUT_PREIMAGE',snapshot_marker_maximum_queues=32,
        authority='Current source call/commit order, supplemented by compiled code, actual C and separate guest populations.')


def inspect(text,production):
    functions=V.module('per-cpu-codegen').bodies(text)
    required={'task_state_init','task_state_destroy','task_state_enter','task_state_read_enter',
        'task_state_leave','task_state_pair_enter','task_state_pair_leave','task_state_transfer_begin',
        'task_state_transfer_finish','task_state_transfer_observe','task_state_transfer_begin_observed',
        'task_registry_claim_reference','scheduler_runqueue_enter',
        'scheduler_runqueue_leave','scheduler_runqueue_pair_enter','scheduler_runqueue_enqueue',
        'scheduler_runqueue_dequeue','scheduler_runqueue_move','scheduler_runqueue_reserve',
        'scheduler_runqueue_unreserve','scheduler_runqueue_try_tasks','scheduler_account_local',
        'task_observation_collect_at_cut','task_observation_cut_prepare','task_observation_cut_activate',
        'task_observation_cut_preserve','task_observation_cut_read','task_observation_cut_finish',
        'scheduler_queue_snapshot','scheduler_runqueue_class_hint'}
    E.require(required<=functions.keys(),'RUNQUEUE_ELF_MECHANISM: '+','.join(sorted(required-functions.keys())))
    E.require('task_observation_cut_test_admission' not in functions,'RUNQUEUE_ELF_HOSTED_OBSERVATION_SEAM')
    entering='\n'.join(functions['scheduler_runqueue_enter'])
    hint='\n'.join(functions['scheduler_runqueue_class_hint'])
    E.require(not re.search(r'<(?:spin_|task_state_|scheduler_coordination_|clock_now)',hint),
              'RUNQUEUE_ELF_AVAILABILITY_READ_ONLY')
    E.require('<lapic_get_id>' in '\n'.join(functions['task_state_transfer_observe']) and
              '<lapic_get_id>' in '\n'.join(functions['task_state_transfer_finish']) and
              '<lapic_get_id>' not in '\n'.join(functions['task_state_transfer_begin_observed']),
              'RUNQUEUE_ELF_PHYSICAL_WITNESS')
    E.require('<spin_lock>' in entering and '<spin_trylock>' in entering,
              'RUNQUEUE_ELF_EXISTING_TICKET_ALGORITHM')
    local='\n'.join(functions['scheduler_account_local'])
    E.require('%gs:' in local and '<scheduler_accounting_charge>' in local and
              not re.search(r'<(?:spin_(?:lock|trylock)|task_state_|scheduler_runqueue_|scheduler_coordination_)',local),
              'RUNQUEUE_ELF_LOCAL_ACCOUNTING')
    for name in ('scheduler_runqueue_enqueue','scheduler_runqueue_dequeue','scheduler_runqueue_move'):
        E.require(not re.search(r'<(?:spin_lock|scheduler_coordination_|g_scheduler_lock)',
                               '\n'.join(functions[name])),'RUNQUEUE_ELF_MEMBERSHIP_AUTHORITY')
    labs={'scheduler_queue_test_member','scheduler_runqueue_test_run','scheduler_runqueue_test_dump',
          'scheduler_registry_test_state_run','scheduler_task_state_test_fault'}
    E.require(not labs.intersection(functions) if production else labs<=functions.keys(),
              'RUNQUEUE_ELF_LABORATORY_ROLE')
    return dict(status='PASS',required_symbols=sorted(required),production=production,
                laboratories=sorted(labs.intersection(functions)))
