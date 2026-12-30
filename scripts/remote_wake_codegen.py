"""Inspect the linked x86-64 remote wake transaction, including inlined helpers.

Use instruction addresses for edges. Names select entry points and distinguish
the different operations inside schedule_impl_at. Cold fail-stop branches are
terminal. This is a check of the supported compiler output, not a timing test.
"""
import re
import subprocess

import memory_evidence as E
import registry_accounting_codegen as registry

TERMINAL = {'kpanic', 'assertion_bug_report', '__stack_chk_fail'}
CLAIM = re.compile(r'lock (?:btr|and) QWORD PTR')
PUBLICATION = re.compile(r'lock (?:bts|or) QWORD PTR')


def unique(values, reason):
    items = list(values)
    E.require(len(items) == 1, 'REMOTE_ELF_' + reason)
    return items[0]


class Code:
    def __init__(self, path):
        text = subprocess.check_output(['objdump', '-d', '-M', 'intel',
                                        '--no-show-raw-insn', str(path)], text=True)
        self.entry, self.owner, self.ins, self.branch = {}, {}, {}, {}
        owner = None
        for line in text.splitlines():
            header = re.fullmatch(r'([0-9a-f]+) <([^>]+)>:', line)
            if header:
                owner = int(header[1], 16)
                self.entry[owner] = header[2]
                continue
            row = re.match(r'\s*([0-9a-f]+):\s+(.+)', line)
            if not row or owner is None:
                continue
            pc = int(row[1], 16)
            instruction = ' '.join(row[2].split())
            self.owner[pc], self.ins[pc] = owner, instruction
            direct = re.match(r'(?:call|j\w+) ([0-9a-f]+) <', instruction)
            if direct:
                self.branch[pc] = int(direct[1], 16)
        self.next = dict(zip(self.ins, list(self.ins)[1:]))
        # A cold .part helper ending with a direct panic has no fallthrough
        # into the next basic block at the call site. Check its instructions.
        self.traps = set()
        for pc, name in self.entry.items():
            if '.part.' not in name:
                continue
            while pc in self.ins:
                if self.callee(pc) in TERMINAL:
                    self.traps.add(self.owner[pc])
                    break
                if self.ins[pc].startswith(('call ', 'j', 'ret', 'ud2', 'hlt')):
                    break
                following = self.next.get(pc)
                if self.owner.get(following) != self.owner[pc]:
                    break
                pc = following

    def name(self, pc):
        return self.entry[self.owner[pc]].split('.')[0]

    def callee(self, pc):
        target = self.branch.get(pc)
        if target in self.owner and (self.ins[pc].startswith('call ') or
                                     self.owner[pc] != self.owner[target]):
            return self.name(target)
        return None

    def edges(self, pc):
        op = self.ins[pc].split()[0]
        if (op.startswith('ret') or op in ('ud2', 'hlt') or self.callee(pc) in TERMINAL or
                self.branch.get(pc) in self.traps):
            return
        if op.startswith('j') and not self.callee(pc) and pc in self.branch:
            yield self.branch[pc]
        if op != 'jmp' and self.owner.get(self.next.get(pc)) == self.owner[pc]:
            yield self.next[pc]

    def reach(self, start, stop=()):
        seen, pending = set(), [start]
        while pending:
            pc = pending.pop()
            if pc in seen or pc in stop:
                continue
            seen.add(pc)
            pending.extend(self.edges(pc))
        return seen

    def functions(self, start, expand):
        """Walk actual direct calls and tail branches, including GCC clones."""
        seen, todo = set(), [(start, [])]
        while todo:
            pc, chain = todo.pop()
            if pc in seen:
                continue
            seen.add(pc)
            chain = chain + [self.entry[self.owner[pc]]]
            body = self.reach(pc)
            yield chain, body
            for site in sorted(body, reverse=True):
                name = self.callee(site)
                if name and name not in TERMINAL and expand(name):
                    todo.append((self.branch[site], chain))

    def witness(self, root, wrappers, pattern):
        matches = []
        for pc, name in self.entry.items():
            if name == root:
                for chain, body in self.functions(pc, wrappers.__contains__):
                    matches.extend((chain, body, p) for p in body if pattern.match(self.ins[p]))
        return unique(matches, root.upper())

    def reject_wait(self, body, chain):
        for pc in body:
            op = self.ins[pc]
            if op.startswith('xchg BYTE PTR') and any(pc in self.reach(n) for n in self.edges(pc)):
                raise ValueError('REMOTE_ADMISSION_RETRY ' + ' -> '.join(chain) + ' ' + hex(pc))
        E.require(all(self.ins[p] != 'pause' and self.callee(p) not in
                      ('spin_lock', 'spin_lock_irqsave', 'task_registry_enter') for p in body),
                  'REMOTE_ELF_BLOCKING_CALL ' + ' -> '.join(chain))


def inspect(path, production):
    c = Code(path)
    ins = c.ins
    fields = registry.layout(production)['task']
    refs, busy, puts, state = (fields[n][0] for n in
        ('registry_references', 'registry_busy', 'registry_ref_releases', 'state'))

    def calls(body, name):
        return sorted(p for p in body if c.callee(p) == name)

    def one(body, name):
        return unique(calls(body, name), name.upper())

    def dominates(start, previous, dest, stops=()):
        E.require(dest in c.reach(previous, stops) and dest not in c.reach(start, {*stops, previous}),
                  'REMOTE_ELF_ORDER ' + hex(previous) + ' ' + hex(dest))

    sender, _, publish = c.witness('scheduler_deliver_notice',
                                    {'scheduler_publish_remote'}, PUBLICATION)
    notify = one(c.reach(publish), 'reschedule_ipi_publish')
    chain, body, claim = c.witness('schedule_impl_at',
                                   {'scheduler_remote_drain', 'scheduler_wake_consume'}, CLAIM)
    exits = set(calls(body, 'task_registry_leave') + calls(body, 'scheduler_registry_leave'))
    post = c.reach(claim, exits)
    # Check legacy release chains before requesting any new API. In particular
    # put_locked may tail-jump into a put whose admission loop was inlined.
    for site in sorted(post):
        name = c.callee(site)
        if name and name.startswith(('scheduler_wake_release', 'task_registry_', 'scheduler_reference_put')):
            for route, callee in c.functions(c.branch[site], lambda n: n.startswith(
                    ('task_registry_', 'admission_', 'scheduler_reference_', 'release_pin'))):
                c.reject_wait(callee, chain + route)
    c.reject_wait(post, chain)

    start = c.owner[claim]
    ordered = ['task_registry_try_enter', 'task_registry_head', 'task_registry_leave',
               'task_state_enter', 'scheduler_runqueue_enter', 'scheduler_coordination_trylock',
               'task_registry_try_enter', 'task_observation_cut_preserve', 'task_registry_delivery_try']
    sequence = []
    cursor = claim
    for name in reversed(ordered):
        candidates = [p for p in calls(body, name) if cursor not in c.reach(start, {p})]
        # Two R tries dominate the claim. Walk backwards through the nearest
        # dominator at each step, independent of basic block placement.
        site = unique((p for p in candidates if all(p == q or p not in c.reach(start, {q})
                                                   for q in candidates)), 'ORDER_' + name.upper())
        sequence.append(site)
        cursor = site
    sequence.reverse()
    for idx, reg in ((3, 'ecx'), (4, 'esi')):
        pc = sequence[idx]
        window = sorted(p for p in body if p < pc)[-16:]
        writes = [ins[p] for p in window if re.match(r'\w+ ' + reg + ',', ins[p])]
        E.require(writes and writes[-1] == 'mov ' + reg + ',0x1', 'REMOTE_ELF_TRY_ARGUMENT')
    for idx in (0, 5, 6):
        targets = c.functions(c.branch[sequence[idx]], lambda name: name == 'enter')
        E.require(any(calls(code, 'spin_trylock') for _, code in targets), 'REMOTE_ELF_ORDERED_TRIES')

    reserve = sequence[-1]
    entry = c.branch[reserve]
    gate = c.reach(entry)
    exchange = unique((p for p in gate if ins[p].startswith('xchg BYTE PTR')), 'SINGLE_ATTEMPT')
    setup = unique((p for p in gate if ins[p] == 'lea rdx,[rax+' + hex(busy) + ']'),
                   'GATE_OFFSET')
    E.require(ins[c.next[setup]] == 'mov ecx,0x1' and c.next[c.next[setup]] == exchange
              and ins[exchange] == 'xchg BYTE PTR [rdx],cl', 'REMOTE_ELF_GATE_ADDRESS')
    # An occupied gate must return BUSY and branch to the release of R,
    # without reaching the descriptor claim or a second exchange.
    result = c.next[exchange]
    branch = c.next[c.next[result]]
    E.require(ins[result] == 'mov edx,0x8' and ins[c.next[result]] == 'test cl,cl' and
              ins[branch].startswith('jne ') and ins[c.next[reserve]] == 'cmp eax,0x8',
              'REMOTE_ELF_TRY_BUSY')
    epilogue = c.reach(c.branch[branch])
    E.require({'ret', 'mov eax,edx'} <= {ins[p] for p in epilogue} and
              all(ins[p].startswith(('add rsp,', 'pop ', 'mov eax,edx', 'ret')) for p in epilogue),
              'REMOTE_ELF_BUSY_RETURN')
    # The sole success return must keep admission held. An invalid pin may
    # clear the gate, but must never reach the common success epilogue.
    success = unique((p for p in gate if ins[p] == 'xor edx,edx'), 'SUCCESS_RESULT')
    dominates(entry, exchange, success)
    E.require(c.branch[branch] in c.reach(success) and
              all(not (ins[p].startswith('mov BYTE PTR') and
                       (success in c.reach(p) or p in c.reach(success))) for p in gate),
              'REMOTE_ELF_EARLY_RELEASE')
    busy_exit = c.next[c.next[reserve]]
    E.require(ins[busy_exit].startswith('je '), 'REMOTE_ELF_BUSY_BRANCH')
    refusal = c.reach(c.branch[busy_exit], exits)
    E.require(claim not in refusal and reserve not in refusal and
              any(n in exits for pc in refusal for n in c.edges(pc)), 'REMOTE_ELF_BUSY_UNWIND')
    dominates(start, busy_exit, claim)

    # The same selected call chain must reach READY, the cell CAS and then
    # the actual pin decrement. Count operations even if release_pin is inline.
    ready = one(post, 'scheduler_wake_publish_locked')
    cell = unique((p for p in post if ins[p].startswith('lock cmpxchg QWORD PTR')), 'CELL_RELEASE')
    finish = one(post, 'task_registry_delivery_put')
    for previous, dest in ((ready, cell), (cell, finish)):
        dominates(claim, previous, dest, exits)
    E.require(not any(n in exits for pc in c.reach(claim, exits | {finish})
                      for n in c.edges(pc)), 'REMOTE_ELF_MISSING_PUT')
    critical = c.reach(c.next[reserve], exits | {finish})
    E.require(all(c.callee(p) in {None, 'scheduler_wake_publish_locked', *TERMINAL}
                  for p in critical), 'REMOTE_ELF_EXTRA_CALL')
    c.reject_wait(critical, chain)
    visited = set()
    trees = {}
    for site in (reserve, ready, finish):
        trees[site] = set()
        for route, code in c.functions(c.branch[site], lambda _: True):
            visited.update(route)
            c.reject_wait(code, route)
            for p in code:
                E.require(not ins[p].startswith(('call ', 'jmp ')) or p in c.branch,
                          'REMOTE_ELF_INDIRECT_GATE_EDGE')
            trees[site].update(code)
    E.require(calls(trees[ready], 'scheduler_runqueue_wake') and any(
        c.name(p) == 'scheduler_runqueue_wake' and
        re.match(r'mov DWORD PTR \[\w+\+' + hex(state) + r'\],0x0$', ins[p])
        for p in trees[ready]), 'REMOTE_ELF_READY')
    drop = trees[finish]
    decrement = unique((p for p in drop if re.match(
        r'lock sub DWORD PTR \[\w+\+' + hex(refs) + r'\],0x1$', ins[p])), 'PIN_DECREMENT')
    release = unique((p for p in drop if re.match(
        r'mov BYTE PTR \[\w+\+' + hex(busy) + r'\],', ins[p])), 'GATE_RELEASE')
    E.require(any(re.match(r'add QWORD PTR \[\w+\+' + hex(puts) + r'\],0x1$', ins[p])
                  for p in drop), 'REMOTE_ELF_PIN_ACCOUNTING')
    E.require(not any(ins[p].startswith('xchg BYTE PTR')
                      for p in drop | trees[ready] | critical | (trees[reserve] - {exchange})),
              'REMOTE_ELF_SECOND_ADMISSION')
    owner = c.branch[finish]
    point = decrement if c.owner[decrement] == owner else one(c.reach(owner), c.name(decrement))
    dominates(owner, point, release)
    E.require(not any(ins[p].startswith('ret') for p in c.reach(owner, {release})),
              'REMOTE_ELF_GATE_LEAK')
    return dict(elf=E.sha(path), sender=sender, drain=chain, publication=hex(publish),
                notification=hex(notify), tries=[[n, hex(p)] for n, p in zip(ordered, sequence)],
                exchange=hex(exchange), busy_exit=hex(c.branch[busy_exit]), claim=hex(claim),
                ready=hex(ready), cell_release=hex(cell), pin_put=hex(finish),
                decrement=hex(decrement), gate_release=hex(release), callees=sorted(visited))
