#!/usr/bin/env python3
"""Hosted xHCI register and completion checks against the real controller source."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shlex
import signal
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE = 'kernel/src/drivers/usb/xhci/xhci.c'
HOST = 'scripts/xhci-registers-host.c'
REQUIRED = ('controller_wait', 'xhci_reset_controller', 'xhci_bios_handoff',
            'xhci_alloc_dcbaa', 'xhci_init_command_ring', 'xhci_init_event_ring',
            'xhci_take_kbd_completion', 'controller_schedule', 'xhci_complete_command', 'xhci_bind_command')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address']}
LIFECYCLE = 'kernel/src/drivers/driver_lifecycle.c'
EXPECTED = {
    'admission': 'admission cases=6 reset_busy=3 budgets=3',
    'routing': 'routing cases=208 controllers=4 slots=1,2,63 activations=2',
    'mailbox': 'mailbox cases=4 burst=4096 permits=2',
    'polling': 'poll cases=8 frozen_limit=1000 exclusive_deadline=1',
    'resets': 'reset cases=21 halt=1000 reset=1000 ready=1000 mandatory_sleep=1 deadlines=10',
    'extensions': 'extensions cases=12 no_alias=1',
    'handoff': 'handoff cases=114 delays=0-100 refused_subviews=3 cap_limit=256',
    'commands': 'command cases=2 link=31 trbs=32 cycle=1 failed_allocations=1',
    'events': 'event cases=3 trbs=256 erst=1 failed_allocations=2',
    'dcbaa_success': 'dcbaa_success cases=1024 min=0 max=1023 scratchpad_buffers=523776 slots=1-63',
    'dcbaa_failures': 'dcbaa_failure cases=1135 shapes=6 register_publications=0',
    'keyboard': 'keyboard cases=547 claimed=256 duplicates=255 invalid=36 retired=3',
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def save(path, record):
    path.write_text(json.dumps(record, sort_keys=True, indent=2) + '\n')


def check(ok, detail):
    if not ok:
        raise ValueError(detail)


def mutants():
    # Only private copies are changed. Require compilation and an assertion in the named case.
    yield 'busy-reset', '!(command & USBCMD_HC_RESET) &&', 'command != UINT32_MAX &&', 'admission'
    yield 'busy-cnready', '!(xhci_read32(XHCI_OP_REG(UsbSts)) & USBSTS_NOT_READY)', 'hc < XHCI_CONTROLLER_LIMIT', 'admission'
    yield 'shared-budget', 'CONTROLLER_START_NS / count -', 'CONTROLLER_START_NS -', 'admission'
    yield 'inclusive-probe', 'return !limit || clock_monotonic_ns() < limit;', 'return !limit || clock_monotonic_ns() <= limit;', 'admission'
    yield 'wrong-slot','slot == cmd.slot && cmd.connection','slot != cmd.slot && cmd.connection','routing'
    yield 'wrong-epoch','slot_lifecycle[slot] == cmd.connection','slot_lifecycle[slot] != cmd.connection','routing'
    yield 'old-activation','activation == cmd.activation && address','address','routing'
    yield 'recycled-ring','activation == driver_lifecycle_generation(&controller_life[hc]);','activation != 0;', 'routing'
    yield 'early-disable','? XHCI_SLOT_DISABLING : XHCI_SLOT_ACTIVE','? XHCI_SLOT_ACTIVE : XHCI_SLOT_ACTIVE','routing'
    yield 'slot-bound','slot >= 64 ||\n        slot > xhci_driver','slot >= 63 ||\n        slot > xhci_driver','routing'
    yield 'duplicate-work','if (!prior && !sem_signal','if (prior != UINT64_MAX && !sem_signal','mailbox'
    yield 'lost-wakeup','event_pending[hc], ticket, __ATOMIC_ACQ_REL','event_pending[hc], 0, __ATOMIC_ACQ_REL','mailbox'
    yield 'shared-work','event_pending[hc], ticket, __ATOMIC_ACQ_REL','event_pending[0], ticket, __ATOMIC_ACQ_REL','mailbox'
    yield 'inclusive-deadline','i < attempts && clock_monotonic_ns() < deadline', \
        'i < attempts && clock_monotonic_ns() <= deadline','polling'
    yield 'missing-reg','if (value == UINT32_MAX) return false;\n        if ((value & mask)', \
        'if (value == UINT32_MAX) return true;\n        if ((value & mask)', 'polling'
    yield 'skip-not-ready','USBSTS_NOT_READY | USBSTS_HC_HALTED','USBSTS_HC_HALTED','resets'
    yield 'handoff-bound','linked < 256;', 'linked < 257;', 'handoff'
    yield 'overlap-command', 'offset < op + sizeof(xhci_op_regs_t)', 'offset < op', 'extensions'
    yield 'overlap-doorbell', 'offset < doorbell_end && end > bells', 'offset < doorbell_end && offset >= bells', 'extensions'
    yield 'short-legacy', 'xhci_extension_range(hc, address, 8)', 'xhci_extension_range(hc, address, 4)', 'extensions'
    yield 'missing-control','if (!control) return false;', 'if (!control) return true;', 'handoff'
    yield 'short-handoff','timer_sleep(10);','timer_sleep(9);','handoff'
    yield 'swap-halves','(sp_hi << 5) | sp_lo','(sp_lo << 5) | sp_hi','dcbaa_success'
    yield 'shift-high','(hcs2 >> 21) & 0x1F','(hcs2 >> 22) & 0x1F','dcbaa_success'
    yield 'skip-buffer','if (!buf_virt) return false;','if (!buf_virt) return true;','dcbaa_failures'
    yield 'link-toggle','(1 << 1) | (xhci_driver[hc].cmd_ring_cycle_bit & 1)', \
        '(0 << 1) | (xhci_driver[hc].cmd_ring_cycle_bit & 1)','commands'
    yield 'event-busy','intr->Erdp = ring_phys | (1ULL << 3);','intr->Erdp = ring_phys;','events'
    yield 'skip-erst','if (!erst_virt) return false;','if (!erst_virt) return true;', 'events'
    yield 'retiring-slot','xhci_driver[hc].slot_retiring[slot] != XHCI_SLOT_ACTIVE ||','', 'keyboard'
    yield 'kbd-link','param - base >= 255u * sizeof(xhci_trb_t)', \
        'param - base > 255u * sizeof(xhci_trb_t)','keyboard'
    yield 'stale-buffer','xhci_driver[hc].slot_kbd_trb_buf[slot][index] = NULL;', '', 'keyboard'
    yield 'pending-count','--xhci_driver[hc].slot_kbd_pending[slot];', '', 'keyboard'


def run(out):
    env = dict(PATH='/usr/bin:/bin', HOME=str(out), TMPDIR=str(out), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    inputs = {p:sha((ROOT/p).read_bytes()) for p in (SOURCE, HOST, LIFECYCLE, 'scripts/test-xhci-registers.py')}
    commands = []

    def call(tag, command, reject=False):
        proc = subprocess.run(command, cwd=out, env=env, timeout=60, capture_output=True)
        (out/(tag+'.stdout')).write_bytes(proc.stdout)
        (out/(tag+'.stderr')).write_bytes(proc.stderr)
        commands.append(dict(tag=tag, argv=[str(a).replace(str(ROOT), '$TREE') for a in command],
                             exit=proc.returncode, reject=reject,
                             stdout=sha(proc.stdout), stderr=sha(proc.stderr)))
        if reject:
            check(proc.returncode == -signal.SIGABRT and b'-host.c:' in proc.stderr
                  and b'Assertion' in proc.stderr and not proc.stdout,
                  f'{tag} did not trigger the C oracle, exit={proc.returncode}')
        else:
            check(not proc.returncode and not proc.stderr,
                  f'{tag} exit={proc.returncode} '+proc.stderr[:300].decode(errors='replace'))
        return proc.stdout.decode('utf-8')

    try:
        compiler = call('gcc', ['gcc','--version']).splitlines()[0]
        flags = ['gcc','-std=gnu11','-Wall','-Wextra','-Werror','-O2','-fno-pie','-no-pie',
                 '-fno-inline','-fno-strict-aliasing','-ffunction-sections','-fdata-sections',
                 '-Wl,--gc-sections','-DHOBBYOS_DEBUG_ASSERT=0','-DHOBBYOS_MAX_CPUS=2048u',
                 '-fno-omit-frame-pointer','-ffile-prefix-map='+str(ROOT)+'=TREE']
        executed = []
        for mode, extra in MODES.items():
            call(mode+'-build', [*flags,*extra,'-g','-MMD','-MF',mode+'.d',ROOT/LIFECYCLE,ROOT/HOST,'-o',mode])
            deps = (out/(mode+'.d')).read_text().replace('\\\n',' ').split(':',1)[1]
            for name in shlex.split(deps):
                path = Path(name).resolve()
                key = str(path.relative_to(ROOT))
                digest = sha(path.read_bytes())
                check(inputs.setdefault(key,digest)==digest, 'changed '+key)
            names = call(mode+'-symbols',['nm','--defined-only',mode])
            for symbol in REQUIRED:
                check(re.search(r' [tT] '+symbol+r'(?:\.\S+)?$',names,re.M),mode+' missing '+symbol)
            for case,expected in EXPECTED.items():
                tag = mode+'-'+case
                check(call(tag,['./'+mode,case])=='PASS '+expected+'\n',tag+' output mismatch')
                executed.append(tag)

        original = (ROOT/SOURCE).read_text()
        host = (ROOT/HOST).read_text()
        include = '#include "../'+SOURCE+'"'
        check(host.count(include)==1, 'host include')
        rejected = {}
        for key,before,after,case in mutants():
            check(original.count(before)==1,key+' mutation anchor')
            target = 'mutant-'+key
            path = out/(target+'.c')
            path.write_text(original.replace(before,after))
            harness = out/(target+'-host.c')
            harness.write_text(host.replace(include,'#include "'+path.name+'"'))
            call(target+'-build', [*flags,'-I',(ROOT/SOURCE).parent,harness.name,ROOT/LIFECYCLE,'-o',target])
            call(target,['./'+target,case],reject=True)
            rejected[key] = dict(case=case,source_sha256=sha(path.read_bytes()))
        for p,d in inputs.items():
            check(sha((ROOT/p).read_bytes())==d, 'changed '+p)
    finally:
        save(out/'inputs.json',inputs)
        save(out/'commands.json',commands)
    total = sum(int(row.split('cases=')[1].split()[0]) for row in EXPECTED.values())
    result = dict(status='PASS_XHCI_REGISTERS',compiler=compiler,inputs=inputs,modes=MODES,
                  executions=len(executed),executed=executed,oracles=EXPECTED,mutants=rejected,
                  cases_per_mode=total,hardware=False,commands_sha256=sha((out/'commands.json').read_bytes()))
    save(out/'result.json',result)
    print(result['status'],'executions',len(executed),'cases_per_mode',total,'mutants_refused',len(rejected))


def main():
    parser = argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--output',required=True,type=Path,help='new output directory')
    out = parser.parse_args().output.resolve()
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    out.mkdir(parents=True,exist_ok=False)
    try:
        run(out)
    except Exception as exc:
        save(out/'refusal.json',dict(status='REFUSED',error=str(exc)))
        print('REFUSED',exc,file=sys.stderr)
        return 1
    return 0


if __name__=='__main__':
    sys.exit(main())
