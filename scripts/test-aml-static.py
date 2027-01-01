#!/usr/bin/env python3
"""Exercise static AML discovery with synthetic definition blocks and optional saved QEMU DSDTs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import shlex
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
C = 'kernel/src/acpi/aml_static.c'
HOST = 'scripts/aml-static-host.c'
STACK = 'scripts/check-stack-usage.py'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
FIRST = 0x100001003
SECOND = FIRST + 0x200000
OK, INVALID, UNSUPPORTED = 'ok', 'invalid', 'unsupported'
CONFLICT, SPACE = 'conflict', 'no_space'


def check(ok, why):
    if not ok:
        raise ValueError(why)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def save(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n')


def ns(text):
    prefix = bytearray()
    while text and text[0] in '\\^':
        prefix.append(ord(text[0]))
        text = text[1:]
    if not text:
        return bytes(prefix) + b'\0'
    parts = text.split('.')
    check(all(len(p) == 4 for p in parts), text)
    if len(parts) == 2:
        prefix.append(0x2e)
    elif len(parts) > 2:
        prefix.extend((0x2f, len(parts)))
    return bytes(prefix)+''.join(parts).encode('ascii')


def pkg(op, payload, width=0):
    for n in range(1, 5):
        length = len(payload) + n
        if width and n != width:
            continue
        if n == 1 and length < 64:
            return op+bytes([length])+payload
        if n > 1 and length < (1 << (4 + 8*(n-1))):
            lead = ((n-1) << 6) | (length & 15)
            return op+bytes([lead])+(length >> 4).to_bytes(n-1, 'little')+payload
    raise ValueError('package length')


def number(value, width=0):
    if not width and value in (0, 1):
        return bytes([value])
    for n, op in ((1, 10), (2, 11), (4, 12), (8, 14)):
        if (not width or n == width) and value < 1 << (8*n):
            return bytes([op])+value.to_bytes(n, 'little')
    raise ValueError('integer width')


def string(text):
    return b'\x0d'+text.encode('ascii')+b'\0'


def name(tag, data):
    return b'\x08'+ns(tag)+data


def scope(path, body):
    return pkg(b'\x10', ns(path)+body)


def device(path, body):
    return pkg(b'\x5b\x82', ns(path)+body)


def method(path, body):
    return pkg(b'\x14', ns(path)+b'\0'+body)


def items(*values):
    return pkg(b'\x12', bytes([len(values)])+b''.join(values))


def sleep(*values, path='_S5_', width=0):
    return name(path, items(*(number(n, width) for n in values)))


def buffer(payload):
    return pkg(b'\x11', number(len(payload))+payload)


def crs(payload, tail=b'\x79\0'):
    return name('_CRS', buffer(payload+tail))


def fixed_io(first, size):
    return struct.pack('<BHB', 0x4b, first, size)


def irq(index):
    return struct.pack('<BH', 0x22, 1 << index)


def large(tag, data):
    return struct.pack('<BH', tag, len(data))+data


def memory(first, size):
    return large(0x86, struct.pack('<BII', 1, first, size))


def address(width, first, size, io=False, flags=13, translation=0):
    values = [0, first, first+size-1, translation, size]
    data = bytes([int(io), flags, 0])+b''.join(n.to_bytes(width, 'little') for n in values)
    return large({2:0x88, 4:0x87, 8:0x8a}[width], data)


def row(path, hid='', uid='', status=OK, resources=(), deps=(), adr=None, source=FIRST, last=None):
    fields = ('DEVICE', path, status, source, last if last is not None else source, hid, uid,
              int(adr is not None), adr or 0, len(resources), len(deps))
    lines = ['|'.join(map(str, fields))]
    lines.extend(f'RESOURCE|{kind}|{first}|{size}' for kind, first, size in resources)
    lines.extend('DEP|'+path for path in deps)
    return '\n'.join(lines)


def case(label, bodies, devices=(), s5='absent', statuses=None, sources=None):
    if isinstance(bodies, bytes):
        bodies = [bodies]
    if sources is None:
        sources = [FIRST+0x200000*i for i in range(len(bodies))]
    if statuses is None:
        statuses = [OK]*len(bodies)
    check(len(statuses) == len(bodies) == len(sources), label)
    wire = bytearray()
    for source, data in zip(sources, bodies):
        wire += struct.pack('<QI', source, 0xffffffff if data is None else len(data))
        if data:
            wire += data
    lines = [f'TABLE|{i+1}|{s}' for i, s in enumerate(statuses)]
    result = (s5, 0, 0) if isinstance(s5, str) else (OK, *s5)
    lines.append('S5|'+'|'.join(map(str, result)))
    lines.extend(devices)
    lines.append(f'DONE|{len(bodies)}|{len(devices)}')
    return label, bytes(wire), ('\n'.join(lines)+'\n').encode('ascii')


def sleep_preparation():
    """Only the actual root hook and its state-5 path can qualify PM1."""
    def hook(path='_PTS', body=b'', flags=1):
        return pkg(b'\x14', ns(path)+bytes([flags])+body)

    def branch(predicate, yes, no=None):
        result = pkg(b'\xa0', predicate+yes)
        if no is not None:
            result += pkg(b'\xa1', no)
        return result

    state = sleep(7, 0, 0, 0)
    arg = b'\x68'
    same = b'\x93'+arg+number(5)
    write = b'\x70'+arg+ns('REG0')
    noop = b'\xa3'
    done = b'\xa4\x00'
    external = b'\x15_PTS\x08\x01'
    nested = noop
    for _ in range(8):
        nested = branch(same, nested)
    for label, body in [
            ('serialized', hook(flags=9)),
            ('if', hook(body=branch(same, noop, write))),
            ('else', hook(body=branch(b'\x92'+same, write, done))),
            ('not-pm1', hook(body=branch(b'\x93'+number(7)+arg, write))),
            ('greater', hook(body=branch(b'\x94'+arg+number(4), done, write))),
            ('less', hook(body=branch(b'\x95'+arg+number(6), noop, write))),
            ('both', hook('_TTS', branch(arg, noop))+hook(body=done)),
            ('absolute', scope('_SB_', hook(r'\_PTS', noop))),
            ('parent', scope('_SB_', hook('^_TTS', noop))),
            ('other-scope', scope('_SB_', hook(body=write))+hook()),
            ('hidden', method('TEST', hook(body=write))+name('DATA', buffer(hook(body=write)))),
            ('zero-guard', pkg(b'\xa0', b'\0'+hook(body=write))),
            ('depth', hook(body=nested)),
            ('steps', hook(body=noop*256)),
            ('external', external+hook()),
            ('root-field', pkg(b'\x5b\x81', b'REG0\x01\0\x40\x04FLD0\x08'))]:
        yield case('prepare-'+label, [body, state], s5=(7, 0))
    yield case('prepare-separate', [hook(), state, hook('_TTS', noop)], s5=(7, 0))
    yield case('prepare-separate-effect', [hook(), state, hook('_TTS', write)], s5=UNSUPPORTED)
    for label, body in [
            ('store', hook(body=write)), ('tts-store', hook('_TTS', write)),
            ('read', hook(body=branch(ns('REG0'), done))),
            ('call', hook(body=ns('HELP')+arg)),
            ('wait', hook(body=b'\x5b\x22\x01')),
            ('loop', hook(body=pkg(b'\xa2', arg+noop))),
            ('if-effect', hook(body=branch(same, write, done))),
            ('else-effect', hook(body=branch(b'\x92'+same, done, write))),
            ('following-effect', hook(body=branch(same, noop)+write)),
            ('nested-effect', hook(body=branch(arg, branch(same, write)))),
            ('absolute-effect', scope('_SB_', hook(r'\_PTS', write))),
            ('processor', pkg(b'\x5b\x83', ns('CPU0')+bytes(6)+hook(r'\_TTS', write))),
            ('thermal', pkg(b'\x5b\x85', ns('THM0')+hook('^_PTS', write))),
            ('power', pkg(b'\x5b\x84', ns('PWR0')+bytes(3)+hook('^_TTS', write))),
            ('scope-object', name('_PTS', b'\x00')),
            ('mutex', b'\x5b\x01_TTS\0'),
            ('root-field', pkg(b'\x5b\x81', b'REG0\x01_PTS\x08')),
            ('root-index-field', pkg(b'\x5b\x86', b'REG0REG1\x01_TTS\x08')),
            ('root-bank-field', pkg(b'\x5b\x87', b'REG0REG1\0\x01_PTS\x08')),
            ('external-missing', external),
            ('external-arity', external[:-1]+b'\x02'+hook()),
            ('arity-zero', hook(flags=0)), ('arity-two', hook(flags=2)),
            ('sync-level', hook(flags=0x19)),
            ('flags-missing', pkg(b'\x14', ns('_PTS'))),
            ('wrong-arg', hook(body=branch(b'\x69', done))),
            ('short-condition', hook(body=branch(b'\x93'+arg, b''))),
            ('short-return', hook(body=b'\xa4\x0a')),
            ('short-if', hook(body=b'\xa0\x04'+arg)),
            ('short-else', hook(body=branch(arg, noop)+b'\xa1\x03')),
            ('bare-else', hook(body=pkg(b'\xa1', noop))),
            ('wide', hook(body=branch(b'\x93'+arg+number(5, 8), noop))),
            ('depth', hook(body=branch(same, nested))),
            ('steps', hook(body=noop*257)),
            ('bytes', hook(body=branch(b'\0', noop*4096)))]:
        yield case('prepare-refuse-'+label, [state, body], s5=UNSUPPORTED)
    for label, first, second in [
            ('repeat', hook(), hook()),
            ('unsupported', hook(body=write), hook()),
            ('kind', name('_TTS', b'\0'), hook('_TTS')),
            ('event', hook(), b'\x5b\x02_PTS'),
            ('field', pkg(b'\x5b\x81', b'REG0\x01_TTS\x08'), hook('_TTS')),
            ('absolute', hook(), scope('_SB_', hook(r'\_PTS')))]:
        yield case('prepare-conflict-'+label, [first, state, second], s5=CONFLICT)
    yield case('prepare-table-truncated', [state, hook(body=write)[:-1]],
               s5=INVALID, statuses=[OK, INVALID])


def bounded_loops():
    """Every executed guard and body shares the method's original budgets."""
    state = sleep(5, 3)
    arg, first, last = b'\x68', b'\x60', b'\x67'
    inc, dec = b'\x75'+first, b'\x76'+last
    done, write = b'\xa4\0', b'\x70\x01'+ns('REG0')
    maximum = number(0xffffffff)

    def proc(body, path='_PTS'):
        return pkg(b'\x14', ns(path)+b'\x01'+body)

    def store(value, target=first):
        return b'\x70'+value+target

    def loop(test, body):
        return pkg(b'\xa2', test+body)

    def branch(test, body):
        return pkg(b'\xa0', test+body)

    def verify(value, expected):
        return branch(b'\x93'+value+number(expected), done)+write

    def math(op, left, right):
        return bytes([op])+left+right+b'\0'

    def countdown(n, extra=0):
        return store(number(n), last)+loop(b'\x92'*extra+last, dec)

    up = store(b'\0')+loop(b'\x95'+first+arg, inc)
    down = store(arg, last)+loop(last, dec)
    result = b'\xa4'+items(number(5), number(3))
    nested = done
    for _ in range(8):
        nested = loop(arg, nested)
    # 1 Store + 128 guards + 127 decrements. The longer predicate
    # consumes 1 + 102 * 9 + 101 operands before the final four.
    exact = countdown(101, 8)
    for label, data in [
            ('pts', state+proc(up+verify(first, 5))),
            ('tts', state+proc(down+verify(last, 0), '_TTS')),
            ('s5', method('_S5_', countdown(5)+branch(b'\x93'+last+b'\0', result)+write)),
            ('s5-return', method('_S5_', loop(b'\x01', result)+write)),
            ('helper', state+proc(ns('PREP')+arg)+proc(up+verify(first, 5), 'PREP')),
            ('helper-locals', state+proc(store(b'\0')+loop(b'\x95'+first+arg,
                             ns('PREP')+arg+inc)+verify(first, 5))+proc(down, 'PREP')),
            ('nested', state+proc(store(b'\0')+loop(b'\x95'+first+arg,
                     store(arg, last)+loop(last, dec)+inc)+verify(first, 5))),
            ('zero', state+proc(loop(b'\0', write)+done)),
            ('steps', state+proc(countdown(127))),
            ('operands', state+proc(exact+branch(b'\x92'*3+arg, b''))),
            ('depth', state+proc(nested)),
            ('multiply', state+proc(verify(math(0x77, arg, number(7)), 35))),
            ('multiply-limit', state+proc(verify(math(0x77, maximum, b'\x01'), 0xffffffff))),
            ('shift-left', state+proc(verify(math(0x79, b'\x01', number(31)), 1 << 31))),
            ('shift-right', state+proc(verify(math(0x7a, maximum, number(31)), 1))),
            ('mod', state+proc(verify(math(0x85, maximum, number(4)), 3))),
            ('composed', state+proc(verify(math(0x85, math(0x77, arg, arg),
                                                math(0x79, arg, b'\x01')), 5))),
            ('computed-bound', state+proc(store(math(0x77, arg, arg), last)+
                                          loop(last, dec)+verify(last, 0)))]:
        yield case('bounded-'+label, data, s5=(5,3))
    for label, body in [
            ('empty-forever', loop(b'\x01', b'')),
            ('constant-guard', store(b'\0')+loop(arg, inc)),
            ('steps', countdown(128)),
            ('operands', exact+branch(b'\x92'*4+arg, b'')),
            ('depth', loop(arg, nested)),
            ('missing-test', loop(b'', b'')),
            ('truncated', b'\xa2\x07\0'),
            ('orphan-else', loop(b'\0', b'')+pkg(b'\xa1', b'')),
            ('missing-local', b'\x75'),
            ('uninitialized', inc),
            ('argument', b'\x76'+arg),
            ('namespace', b'\x75'+ns('REG0')),
            ('increment-limit', store(maximum)+inc),
            ('decrement-zero', store(b'\0', last)+dec),
            ('logical-width', store(b'\x92\0', last)+dec),
            ('mutating-guard', store(b'\x01', last)+loop(dec, b'')),
            ('late-effect', store(b'\0')+loop(b'\x95'+first+arg,
                            inc+branch(b'\x93'+first+number(5), write))),
            ('after', up+write),
            ('multiply-overflow', store(math(0x77, maximum, maximum))),
            ('shift-overflow', store(math(0x79, number(2), number(31)))),
            ('shift-wide', store(math(0x79, b'\x01', number(32)))),
            ('shift-invalid', store(math(0x7a, maximum, number(64)))),
            ('mod-zero', store(math(0x85, arg, b'\0'))),
            ('mod-computed-zero', store(math(0x85, arg, math(0x74, arg, arg))))]:
        yield case('bounded-refuse-'+label, state+proc(body), s5=UNSUPPORTED)
    for op in (0x77, 0x79, 0x7a, 0x85):
        for label, target in [('local', first), ('external', ns('REG0')), ('missing', b'')]:
            expr = bytes([op])+arg+b'\x01'+target
            yield case(f'bounded-target-{op}-{label}', state+proc(b'\xa4'+expr), s5=UNSUPPORTED)
    for label, data in [
            ('mutable', state+name('FLAG', b'\0')+proc(loop(ns('FLAG'), write))),
            ('tts-effect', state+proc(loop(arg, write), '_TTS')),
            ('s5-effect', method('_S5_', loop(b'\x01', write)+result)),
            ('helper-effect', state+proc(ns('PREP')+arg)+proc(loop(arg, write), 'PREP')),
            ('helper-budget', state+proc(ns('PREP')+arg)+proc(countdown(127), 'PREP'))]:
        yield case('bounded-refuse-'+label, data, s5=UNSUPPORTED)


def helper_arguments():
    """A callee gets its declared arguments, no inherited locals or state."""
    def proc(tag, argc, body):
        return pkg(b'\x14', ns(tag)+bytes([argc])+body)

    def branch(test, body):
        return pkg(b'\xa0', test+body)

    def hook(body):
        return proc('_PTS', 1, body)

    def expect(value, n):
        return branch(b'\x92\x93'+value+number(n), write)

    state = sleep(5, 3)
    arg = [bytes([0x68+i]) for i in range(7)]
    call, done, local = ns('PREP'), b'\xa4\0', b'\x60'
    write = b'\x70\x01'+ns('FLD0')
    external = b'\x15'+call+b'\x08'
    all_args = b''.join(number(9+i) for i in range(7))
    verify = b''.join(expect(arg[i], 9+i) for i in range(7))
    for n in range(2, 8):
        args = b''.join(number(9+i) for i in range(n))
        checks = b''.join(expect(arg[i], 9+i) for i in range(n))
        yield case(f'args-{n}', [state+hook(call+args), proc('PREP', n, checks)], s5=(5,3))
        yield case(f'args-short-{n}', state+hook(call+args[:-2])+proc('PREP', n, done),
                   s5=UNSUPPORTED)
        extra = bytes([0x68+n])
        yield case(f'args-invalid-{n}', state+hook(call+args)+proc('PREP', n, b'\xa4'+extra),
                   s5=UNSUPPORTED)

    pair = call+arg[0]+arg[0]
    # Model the two D8XH invocations with private data only. A field
    # update of the kind required by the real method remains excluded.
    dispatch = ns('D8XH')+b'\0'+arg[0]+ns('D8XH')+b'\x01\0'
    validate = branch(arg[0], expect(arg[1], 0))+branch(b'\x92'+arg[0], expect(arg[1], 5))
    # 146 calls of seven operands plus one call of two operands.
    budget = (call+all_args)*146+ns('LAST')+b'\x01\0'
    for label, data in [
            ('repeat', state+hook(pair)+proc('PREP', 2, done)),
            ('serialized', state+hook(dispatch)+proc('D8XH', 10, validate)),
            ('external', [state+external+b'\x07'+hook(call+all_args), proc('PREP', 7, verify)]),
            ('caller', state+hook(b'\x70\x01'+local+call+local+b'\x72'+arg[0]+local+b'\0')+
                       proc('PREP', 2, expect(arg[0], 1)+expect(arg[1], 6))),
            ('forward', state+hook(call+all_args)+proc('PREP', 7, ns('NEXT')+arg[6]+arg[0])+
                        proc('NEXT', 2, expect(arg[0], 15)+expect(arg[1], 9))),
            ('s5', method('_S5_', call+all_args+b'\xa4'+items(number(5),number(3)))+
                   proc('PREP', 7, verify)),
            ('budget', state+hook(budget)+proc('PREP', 7, b'')+proc('LAST', 2, b''))]:
        yield case('args-'+label, data, s5=(5,3))
    for label, data in [
            ('external', external+b'\x06'+hook(call+all_args)+proc('PREP', 7, done)),
            ('sync', hook(call+all_args)+proc('PREP', 0x17, done)),
            ('target', hook(pair)+proc('PREP', 2, b'\x70\0'+arg[1])),
            ('effect', hook(dispatch)+proc('D8XH', 10, branch(arg[0], write))),
            ('uninitialized', hook(call+arg[0]+local)+proc('PREP', 2, done)),
            ('mutable', name('FLAG', b'\0')+hook(call+arg[0]+ns('FLAG'))+proc('PREP', 2, done)),
            ('operand-effect', hook(call+arg[0]+write)+proc('PREP', 2, done)),
            ('cycle', hook(pair)+proc('PREP', 2, call+arg[1]+arg[0])),
            ('budget', hook(budget+b'\xa4\0')+proc('PREP', 7, b'')+proc('LAST', 2, b''))]:
        yield case('args-refuse-'+label, state+data, s5=UNSUPPORTED)


def helper_results():
    """Only an unambiguous, pure Return may suspend a scalar expression."""
    def proc(tag, argc, body):
        return pkg(b'\x14', ns(tag)+bytes([argc])+body)

    def hook(body):
        return proc('_PTS', 1, body)

    def branch(test, body):
        return pkg(b'\xa0', test+body)

    def store(value):
        return b'\x70'+value+local

    def verify(value, expected):
        return branch(b'\x93'+value+number(expected), done)+write

    state = sleep(5, 3)
    symbol, arg, local, ret = ns('VALU'), b'\x68', b'\x60', b'\xa4'
    done, write = ret+b'\0', b'\x70\x01'+ns('REG0')
    five = method('VALU', ret+number(5))
    add = proc('VALU', 2, ret+b'\x72\x68\x69\0')
    seven = proc('VALU', 15, ret+b'\x6e')
    many = symbol+b''.join(number(i) for i in range(7))
    external = b'\x15'+symbol+b'\x08'
    shadow = scope('_PTS', name('VALU', b'\0'))
    steps = store(symbol)*128
    operands = store(many)*113+store(b'\0')*7
    chain = hook(ns('ONE_'))+method('ONE_', ns('TWO_'))
    for label, data in [
            ('zero', state+hook(verify(symbol, 5))+five),
            ('store', state+hook(store(symbol)+verify(local, 5))+five),
            ('arguments', [state+external+b'\x02'+hook(verify(symbol+arg+b'\x01', 6)), add]),
            ('seven', state+hook(verify(many, 6))+seven),
            ('same-caller', state+hook(store(number(7))+verify(symbol+local+b'\x77'+arg+
                                         b'\x0a\x02\0', 17))+add),
            ('siblings', state+hook(verify(b'\x74'+symbol+arg+arg+symbol+arg+b'\x01\0', 4))+add),
            ('return', state+hook(ret+symbol)+five),
            ('root', state+hook(verify(ns(r'\VALU'), 5))+shadow+five),
            ('package-guard', method('_S5_', branch(symbol, ret+items(number(5),number(3)))+
                                     write)+five),
            ('loop', state+hook(store(b'\0')+pkg(b'\xa2', b'\x95'+local+symbol+b'\x75'+local)+
                                verify(local, 5))+five),
            ('argument-to-procedure', state+hook(ns('NEXT')+arg+symbol)+five+
                                      proc('NEXT', 2, verify(b'\x72\x68\x69\0', 10))),
            ('calls', state+chain+method('TWO_', store(symbol))+five),
            ('steps', state+hook(steps)+five),
            ('operands', state+hook(operands)+seven),
            ('depth', state+hook(store(b'\x92'*7+symbol))+five)]:
        yield case('result-'+label, data, s5=(5,3))
    for label, data in [
            ('missing', hook(store(symbol))),
            ('undefined-external', hook(store(symbol))+external+b'\0'),
            ('arity', hook(store(symbol))+external+b'\x01'+five),
            ('argument', hook(store(symbol+arg))+add),
            ('mutable', hook(store(symbol))+name('VALU', b'\0')),
            ('field', hook(store(symbol))+method('VALU', ret+ns('REG0'))),
            ('name-instead-of-method', hook(store(symbol))+name('VALU', items(b'\x01'))),
            ('shadow', hook(store(symbol))+shadow+five),
            ('conflict', hook(store(symbol))+five+five),
            ('cycle', hook(store(symbol))+method('VALU', ret+symbol)),
            ('return-call', hook(store(symbol))+method('VALU', ret+ns('MORE'))+
                            method('MORE', done)),
            ('argument-call', hook(store(symbol+arg+ns('MORE')))+add+method('MORE', done)),
            ('receiver', hook(store(local+symbol))+five),
            ('early-effect', hook(store(symbol))+method('VALU', write+done)),
            ('trailing-effect', hook(store(symbol))+method('VALU', done+write)),
            ('trailing-data', hook(store(symbol))+method('VALU', done+b'\0')),
            ('missing-return', hook(store(symbol))+method('VALU', b'\xa3')),
            ('missing-value', hook(store(symbol))+method('VALU', ret)),
            ('mutating-return', hook(store(symbol))+method('VALU', ret+b'\x72\0\x01'+local)),
            ('missing-target', hook(store(symbol))+method('VALU', ret+b'\x72\0\x01')),
            ('short-circuit', hook(store(b'\x91\x01'+symbol))+method('VALU', write)),
            ('leaked-local', hook(store(arg)+store(symbol))+method('VALU', ret+local)),
            ('leaked-arg', hook(store(symbol))+method('VALU', ret+arg)),
            ('logical-width', hook(store(b'\x72'+symbol+b'\0\0'))+method('VALU',ret+b'\x92\0')),
            ('branch', hook(branch(symbol, write))+five),
            ('calls', chain+method('TWO_', ns('THR_'))+method('THR_', store(symbol))+five),
            ('steps', hook(steps+b'\xa3')+five),
            ('operands', hook(operands+store(b'\0'))+seven),
            ('depth', hook(store(b'\x92'*8+symbol))+five),
            ('combined-depth', hook(store(b'\x92'*7+symbol))+method('VALU', ret+b'\x92\0'))]:
        yield case('result-refuse-'+label, state+data, s5=UNSUPPORTED)


def power_namespace():
    """Only validated root inputs may influence either register or a taken branch."""
    ret, arg, local = b'\xa4', b'\x68', b'\x60'
    done = ret+b'\0'
    write = b'\x70'+arg+ns('FLD0')
    state = sleep(5, 3)
    packed = 0x305
    pair = items(number(5), number(3))
    one = items(number(packed))
    nums = name('TYPA', number(5))+name('TYPB', number(3))
    same = b'\x93'+arg+number(5)
    same_global = b'\x93'+arg+ns('TYPA')
    named_pair = items(ns('TYPA'), ns(r'\TYPB'))

    def proc(tag, body, flags=1):
        return pkg(b'\x14', ns(tag)+bytes([flags])+body)

    def guard(condition):
        return pkg(b'\xa0', condition+done)+write

    def hook(body):
        return proc('_PTS', body)

    def region(base, length=b'\x01', space=0):
        return b'\x5b\x80DEB0'+bytes([space])+base+length

    def ext(tag, kind, argc=0):
        return b'\x15'+ns(tag)+bytes([kind,argc])

    def var(count, data):
        return pkg(b'\x13',count+data)

    def chain(levels):
        names = ['_TTS']+[f'C{i:03}' for i in range(1, levels)]
        return b''.join(proc(a, ns(b)+arg) for a,b in zip(names,names[1:]))+proc(names[-1], done)

    yield case('packed-zero', sleep(0), s5=(0,0))
    yield case('packed-one-byte', sleep(7), s5=(7,0))
    for width in (2,4,8):
        yield case(f'packed-{width}', sleep(packed,width=width), s5=(5,3))
    for label, data in [('empty', sleep()), ('count-three', sleep(5,3,0)), ('type-a', sleep(8)),
                        ('type-b', sleep(0x805)), ('reserved', sleep(1<<16)), ('wide', sleep(1<<40)),
                        ('tail', name('_S5_',pkg(b'\x12', b'\x01\x01\x00'))),
                        ('missing',name('_S5_',pkg(b'\x12', b'\x01')))]:
        yield case('packed-reject-'+label, data, s5=INVALID)

    sum5 = b'\x72'+number(3)+number(2)+b'\0'
    local_guard = b'\x70'+sum5+local+guard(b'\x93'+arg+local)
    and_guard = b'\x90'+same+b'\x92\x95'+arg+number(4)
    named_region = name('DEPM',number(0xe06a0b40))+name('SIZE',number(32))
    field = pkg(b'\x5b\x81',ns('DEB0')+b'\x01DGPP\x08')
    max_names = b''.join(name(f'N{i:03}', number(3)) for i in range(256))
    large = b''.join(method(f'M{i:03}', b'\xa3'*4095) for i in range(4))
    fields = b''.join(ns(f'F{i:03X}')+b'\x08' for i in range(4096))
    field_list = pkg(b'\x5b\x81',ns('DEB0')+b'\x01'+fields)
    budget = pkg(b'\xa0', b'\x92'*3+arg)*256
    # The hardware write would become reachable after \_SB._INI changes
    # FLAG. Never decide a method predicate from an initial Name value.
    flag = ns('FLAG')
    initialized = (name('FLAG', b'\0') + region(number(0x80), space=1) +
                   pkg(b'\x5b\x81', ns('DEB0')+b'\x01FLD0\x08') +
                   scope('_SB_', method('_INI', b'\x70\x01'+ns(r'\FLAG'))))
    def write_if(test):
        return pkg(b'\xa0', test+b'\x70\x01'+ns('FLD0'))

    for label, data in [
            ('package-first', [name('_S5_',named_pair),nums]),
            ('package-last', [nums,name('_S5_',named_pair)]),
            ('constant', [name('TYP0',number(packed)),name('_S5_',items(ns('TYP0')))]),
            ('variable', name('_S5_',var(number(1),number(packed)))),
            ('variable-count', [name('_S5_',var(ns('CNT0'),number(5)+number(3))),name('CNT0',number(2))]),
            ('return', method('_S5_',ret+one)),
            ('return-name', [method('_S5_',ret+ns('PKG0')), name('PKG0',named_pair), nums]),
            ('return-absolute', scope('_SB_',method(r'\_S5_',ret+ns(r'\PKG0')))+name('PKG0',pair)),
            ('return-chosen', method('_S5_',pkg(b'\xa0',b'\x01'+ret+pair)+write)),
            ('return-other', method('_S5_',pkg(b'\xa0',b'\0'+write)+ret+pair)),
            ('serialized', proc('_S5_',ret+pair,8)),
            ('external', [ext('_S5_',8)+ext('PKG0',4)+ext('TYPA',1), nums,
                          method('_S5_',ret+ns('PKG0'))+name('PKG0',named_pair)]),
            ('external-data', ext('_S5_',4)+state),
            ('branch', [state, hook(guard(same)), nums]),
            ('nested', [state, nums, hook(guard(and_guard))]),
            ('logical', [state, nums, hook(guard(b'\x91'+b'\x00'+same))]),
            ('store', [state, hook(local_guard)]),
            ('locals', [state, proc('_TTS',b'\x70'+arg+b'\x67'+ret+b'\x67')]),
            ('call', [state, hook(ns('PREP')+arg), proc('PREP',guard(same)), nums]),
            ('call-zero', [state, ext('HELP',8)+hook(ns(r'\HELP')), method('HELP',done)]),
            ('call-depth', [state,chain(4)]),
            ('operand-budget',state+hook(budget)),
            ('field-capacity',field_list+nums+name('_S5_',named_pair)),
            ('call-isolation', [state,hook(b'\x70'+arg+local+ns('PREP')+guard(local)),
                                method('PREP',b'\x70\0'+local)]),
            ('named-region', [named_region,region(ns('DEPM'),ns('SIZE'))+field,state]),
            ('absolute-region', [named_region,scope('_SB_',region(ns(r'\DEPM'))),state]),
            ('unused-duplicate', [nums,nums,state]),
            ('unused-huge', [large,method('SKIP',write),state,hook(done)]),
            ('symbols-full', [max_names,name('_S5_',items(number(5),ns('N255')))]),
            ('symbols-over-unused', [max_names,name('DROP',number(5)),state,hook(done)])]:
        yield case('power-'+label, data, s5=(5,3))
    for label, data in [
            ('argument',proc('_S5_',ret+pair)),
            ('no-return',method('_S5_',b'\xa3')),
            ('return-trailing',method('_S5_',ret+pair+write)),
            ('return-scalar',method('_S5_',ret+b'\x01')),
            ('return-wrong-kind',method('_S5_',ret+ns('TYPA'))+nums),
            ('return-method',method('_S5_',ret+ns('PKG0'))+method('PKG0',write+ret+pair)),
            ('return-effect',method('_S5_',write+ret+pair)),
            ('return-hidden',scope('_SB_',method(r'\_S5_',ret+ns('PKG0')))+name('PKG0',pair)),
            ('package-missing',name('_S5_',named_pair)),
            ('package-wrong-kind',name('_S5_',items(ns('TYPA')))+name('TYPA',string('abc'))),
            ('package-variable',name('_S5_',var(arg,number(5)+number(3)))),
            ('package-field',name('_S5_',items(ns('DGPP')))+field),
            ('package-effect',name('_S5_',items(write))),
            ('package-external',ext('_S5_',4)),
            ('package-external-kind',ext('_S5_',8)+state),
            ('call-external-arity',ext('PREP',8)+proc('PREP',done)+state+hook(ns('PREP')+arg)),
            ('call-effect',state+hook(ns('PREP')+arg)+proc('PREP',write)),
            ('call-after',state+hook(ns('PREP')+arg+write)+proc('PREP',done)),
            ('call-missing',state+hook(ns('PREP'))),
            ('call-argument',state+hook(ns('PREP'))+proc('PREP',done)),
            ('call-recursive',state+hook(ns('_PTS')+arg)),
            ('call-cycle',state+hook(ns('PREP')+arg)+proc('PREP',ns('_PTS')+arg)),
            ('call-depth',state+chain(5)),
            ('call-budget',state+hook(ns('PREP')+arg)+proc('PREP',b'\xa3'*256)),
            ('call-arity',state+hook(ns('PREP')+arg+arg+arg)+proc('PREP',done,2)),
            ('local-before-store',state+hook(guard(local))),
            ('local-cross-call',state+hook(b'\x70'+arg+local+ns('PREP'))+method('PREP',guard(local))),
            ('local-cross-hook',state+proc('_TTS',b'\x70'+arg+local)+hook(guard(local))),
            ('target-arg',state+hook(b'\x70'+number(5)+arg)),
            ('target-global',state+nums+hook(b'\x70'+arg+ns('TYPA'))),
            ('arithmetic-global',state+hook(guard(sum5[:-1]+ns('FLD0')))),
            ('arithmetic-mutation',state+hook(guard(sum5[:-1]+local))),
            ('arithmetic-range',state+hook(guard(b'\x72'+number(0xffffffff)+arg+b'\0'))),
            ('arithmetic-underflow',state+hook(guard(b'\x74\0\x01\0'))),
            ('expression-depth',state+hook(guard(b'\x92'*10+arg))),
            ('operand-budget',state+hook(pkg(b'\xa0', b'\x92'*4+arg)*256)),
            ('field-capacity',field_list+field+state),
            ('field-shadow',state+nums+hook(guard(same_global))+scope('_PTS',field)),
            ('shadow',state+nums+hook(guard(same_global))+scope('_PTS',name('TYPA',number(1)))),
            ('named-guard', [state,hook(guard(same_global)),nums]),
            ('ini-pts',state+initialized+hook(write_if(flag))),
            ('ini-tts',state+initialized+proc('_TTS',write_if(ns(r'\FLAG')))),
            ('ini-s5',initialized+method('_S5_',write_if(flag)+ret+pair)),
            ('ini-local',state+initialized+hook(b'\x70'+flag+local+write_if(local))),
            ('ini-helper',state+initialized+hook(ns('PREP')+flag)+proc('PREP',write_if(arg))),
            ('ini-expression',state+initialized+hook(write_if(b'\x90'+arg+flag))),
            ('width-sensitive',state+hook(guard(b'\x93\x92\0'+number(0xffffffff)))),
            ('unknown-operand',state+hook(guard(b'\x91\x01'+ns('FLD0')))),
            ('memory-read',state+named_region+region(ns('DEPM'))+field+hook(guard(ns('DGPP')))),
            ('symbols-over-used',max_names+name('DROP',number(5))+name('_S5_',items(ns('DROP')))),
            ('bytes-over-used',large+name('DROP',number(5))+name('_S5_',items(ns('DROP'))))]:
        yield case('power-refuse-'+label,data,s5=UNSUPPORTED)
    for label, data in [
            ('type', [nums,name('_S5_',named_pair),nums]),
            ('hook', [hook(done),state,hook(done)]),
            ('package', [method('_S5_',ret+ns('PKG0')),name('PKG0',pair),name('PKG0',pair)]),
            ('redeclare', [method('_S5_',ret+pair),state]),
            ('external', [ext('_S5_',4),ext('_S5_',8),state]),
            ('field-first', [field,name('DGPP',number(3)),name('_S5_',items(ns('DGPP')))]),
            ('field-last', [name('DGPP',number(3)),name('_S5_',items(ns('DGPP'))),field]),
            ('region', [named_region,region(ns('DEPM')),state,named_region])]:
        yield case('power-conflict-'+label,data,s5=CONFLICT)
    for label, data, status in [
            ('unknown',region(ns('MISS')),UNSUPPORTED),
            ('system-io',named_region+region(ns('DEPM'),space=1),UNSUPPORTED),
            ('untyped',name('BASE',pair)+region(ns('BASE')),UNSUPPORTED),
            ('method',method('BASE',done)+region(ns('BASE')),UNSUPPORTED),
            ('range',name('BASE',number((1<<48)-1))+region(ns('BASE'),number(2)),INVALID),
            ('zero',named_region+region(ns('DEPM'),number(0)),INVALID),
            ('duplicate',named_region+named_region+region(ns('DEPM')),CONFLICT)]:
        yield case('power-region-'+label,[state,data],s5=status,statuses=[OK,status])
    yield case('power-no-failed-symbols',[named_region+b'\x08',region(ns('DEPM')),state],
               s5=INVALID,statuses=[INVALID,UNSUPPORTED,OK])
    # Exact SSDT body from test-uefi-power.py. Named SystemIO operands
    # must keep the S5 discovery incomplete in the firmware fallback guest.
    yield case('power-uefi-wtst', [state,b'\x08WTST\x0a\x80\x5b\x80WREG\x01WTST\x01'],
               s5=UNSUPPORTED,statuses=[OK,UNSUPPORTED])

    resource = name('PRSA',buffer(irq(3)+b'\x79\x00'))
    aliases = b''.join(b'\x06PRSA'+ns(f'P{i:03}') for i in range(16))
    yield case('alias-local',scope('_SB_',resource+aliases)+state,s5=(5,3))
    for label, body, status in [
            ('missing',b'\x06PRSAPRSC',UNSUPPORTED),
            ('unseen',resource+b'\x06PRSBPRSC',UNSUPPORTED),
            ('short',resource+b'\x06PRSAABC',INVALID),
            ('target',resource+b'\x06PRSAABC!',INVALID),
            ('source',resource+b'\x06\\PRSAABC0',UNSUPPORTED),
            ('root',resource+b'\x06PRSA\\_S5_',UNSUPPORTED),
            ('parent',resource+b'\x06PRSA^_PTS',UNSUPPORTED),
            ('property',resource+b'\x06PRSA_CRS',UNSUPPORTED),
            ('duplicate',resource+b'\x06PRSAABC0'*2,CONFLICT),
            ('chain',resource+b'\x06PRSAABC0\x06ABC0ABC1',UNSUPPORTED),
            ('same-name',resource+b'\x06PRSAPRSA',CONFLICT),
            ('over',resource+aliases+b'\x06PRSAABC0',SPACE),
            ('method',method('PRSA',done)+aliases,UNSUPPORTED)]:
        yield case('alias-refuse-'+label,[state,scope('_SB_',body)],s5=status,statuses=[OK,status])
    yield case('alias-root',resource+aliases+state,s5=UNSUPPORTED,statuses=[UNSUPPORTED])


def synthetic():
    yield from power_namespace()
    yield from sleep_preparation()
    yield from bounded_loops()
    yield from helper_arguments()
    yield from helper_results()
    hid = name('_HID', string('ABC1234'))
    paths = [r'\_SB_.DEV0', r'\_SB_.PWR0', r'\_SB_.DEV2']
    a, b, c = paths
    ports = fixed_io(0x3f8, 8)+irq(4)
    expected = [('io', 0x3f8, 8), ('isa_irq', 4, 1)]
    provider = device('PWR0', name('_ADR', number(0x10100)))
    independent = device('DEV2', hid+crs(memory(0xfe000000, 4096)))
    third = row(c, 'ABC1234', resources=[('mmio', 0xfe000000, 4096)])
    primary = scope('_SB_', device('DEV0', hid+name('_UID', number(12345))))
    dep = name('_DEP', items(ns(b)))
    extra = scope(a, crs(ports)+dep)
    yield case('no-blocks', [])
    yield case('empty-block', b'')
    yield case('forward-complement', [primary, extra+scope('_SB_', provider)+sleep(5, 6)],
               [row(a, 'ABC1234', 12345, resources=expected, deps=[b], last=SECOND),
                row(b, adr=0x10100, source=SECOND)], (5, 6))
    yield case('reverse-complement', [extra, primary],
               [row(a, 'ABC1234', 12345, resources=expected, deps=[b], last=SECOND)])
    yield case('absolute-name-complement', [primary, name(a+'._CRS', buffer(ports+b'\x79\0'))],
               [row(a, 'ABC1234', 12345, resources=expected, last=SECOND)])
    for label, path in [('upward', 'PWR0'), ('parent', '^PWR0'), ('absolute', b)]:
        body = device('DEV0', hid+name('_DEP', items(ns(path))))+provider
        yield case('dependency-'+label, scope('_SB_', body),
                   [row(a, 'ABC1234', deps=[b]), row(b, adr=0x10100)])
    yield case('lexical-scope', [primary, name(a+'._DEP', items(ns('PWR0')))],
               [row(a, 'ABC1234', 12345, deps=[r'\PWR0'], last=SECOND)])
    yield case('late-supplier', [scope('_SB_', device('DEV0', hid+name('_DEP', items(ns('PWR0'))))),
                                 scope('_SB_', provider)],
               [row(a, 'ABC1234', deps=[b]), row(b, adr=0x10100, source=SECOND)])
    yield case('nearest-supplier', scope('_SB_', device('DEV0', hid + name('_DEP', items(ns('PWR0'))) +
                                                        provider)+provider),
               [row(a, 'ABC1234', deps=[a+'.PWR0']), row(a+'.PWR0', adr=0x10100),
                row(b, adr=0x10100)])
    yield case('cycle-edges', device(a, hid+dep)+device(b, hid+name('_DEP', items(ns(a)))),
               [row(a, 'ABC1234', deps=[b]), row(b, 'ABC1234', deps=[a])])
    yield case('eisa-uid', device(a, name('_HID', number(0x0105d041, 4)) +
                                  name('_UID', number((1<<64)-1, 8))),
               [row(a, 'PNP0501', (1<<64)-1)])
    yield case('static-status', device(a, hid+name('_STA', number(0x0b))+name('_UID', string('A B'))),
               [row(a, 'ABC1234', 'A B')])
    yield case('flags-disabled', device(a, hid+name('_STA', number(0))+crs(ports)),
               [row(a, 'ABC1234', status='disabled')])
    yield case('declaration-missing', scope(a, hid+crs(ports)),
               [row(a, 'ABC1234', status='incomplete')])
    yield case('identity-missing', device(a, crs(ports)), [row(a, status='incomplete')])
    yield case('same-claim-two-devices', device(a, hid+crs(ports))+device(b, hid+crs(ports)),
               [row(p, 'ABC1234', resources=expected) for p in (a,b)])
    yield case('duplicate-device', [device(a, hid), device(a, crs(ports))],
               [row(a, 'ABC1234', status=CONFLICT, last=SECOND)])
    yield case('duplicate-property', [primary, scope(a, hid)],
               [row(a, 'ABC1234', 12345, CONFLICT, last=SECOND)])
    yield case('duplicate-claim', device(a, hid+crs(ports+irq(4))),
               [row(a, 'ABC1234', status=CONFLICT)])
    yield case('duplicate-dep', device(a, hid+name('_DEP', items(ns(b), ns('^PWR0')))),
               [row(a, 'ABC1234', status=CONFLICT)])
    for obj in ('_CRS', '_STA', '_INI', 'HACK', '_DEP'):
        before = crs(ports) if obj != '_CRS' else dep
        bad = device('DEV0', hid+before+method(obj, sleep(7,7)+b'\xfe'))
        yield case('method-'+obj, scope('_SB_', bad+provider+independent),
                   [row(a, 'ABC1234', status=UNSUPPORTED), row(b, adr=0x10100), third])
    yield case('method-in-complement', [primary+scope(a, crs(ports)), scope(a, method('_STA', b''))],
               [row(a, 'ABC1234', 12345, UNSUPPORTED, last=SECOND)])
    yield case('duplicate-identity-method', device(a, hid+method('_HID', b'')),
               [row(a, 'ABC1234', status=CONFLICT)])
    raw = (address(2, 0x300, 4, True)+address(4, 0x10000000, 4096) +
           address(8, 0x100000000, 8192)+large(0x89, struct.pack('<BBI', 1,1,300)) +
           b'\x23\x01\x00\x01'+memory(0xfffff000, 4096)+fixed_io(65535,1))
    resources = [('io',768,4), ('mmio',0x10000000,4096), ('mmio',0x100000000,8192),
                 ('irq',300,1), ('isa_irq',0,1), ('mmio',0xfffff000,4096), ('io',65535,1)]
    tail = bytes([0x79, (-sum(raw)-0x79) & 255])
    yield case('resource-families', device(a, hid+crs(raw, tail)),
               [row(a, 'ABC1234', resources=resources)])
    # ISA line 4 needs MADT translation. An Extended IRQ of 4 is already a GSI.
    both = irq(4)+large(0x89,struct.pack('<BBI',1,1,4))
    yield case('isa-versus-gsi',device(a,hid+crs(both)),
               [row(a,'ABC1234',resources=[('isa_irq',4,1),('irq',4,1)])])
    yield case('resource-limit', device(a, hid+crs(b''.join(irq(i) for i in range(8)))),
               [row(a, 'ABC1234', resources=[('isa_irq',i,1) for i in range(8)])])
    bad_resources = {
        'irq-empty': (b'\x22\0\0', INVALID), 'irq-many': (b'\x22\x03\0', UNSUPPORTED),
        'irq-flags': (b'\x23\x01\0\x80', INVALID),
        'extended-irq-short': (large(0x89,b'\x01\x01'), INVALID),
        'extended-irq-producer': (large(0x89,b'\0\x01'+bytes(4)), UNSUPPORTED),
        'io-overflow': (fixed_io(65535,2), INVALID), 'io-zero': (fixed_io(1,0), INVALID),
        'io-choice': (b'\x47\x01\x20\0\x30\0\x01\x08', UNSUPPORTED),
        'memory-overflow': (memory(0xfffff000,4097), INVALID),
        'memory-limit': (address(8,(1<<48)-4096,8192), INVALID),
        'memory-short': (large(0x86, bytes(8)), INVALID),
        'large-type': (large(0x8c,b''), UNSUPPORTED),
        'producer': (address(4,0x1000,8,flags=12), UNSUPPORTED),
        'translated': (address(4,0x1000,8,translation=1), UNSUPPORTED),
        'small-type': (b'\x30', UNSUPPORTED), 'partial-descriptor': (b'\x86\xff\xff', INVALID),
    }
    for key, (payload, status) in bad_resources.items():
        body = device('DEV0', hid+dep+crs(ports+payload))
        yield case(key, scope('_SB_', body+independent), [row(a, 'ABC1234', status=status), third])
    for key, payload, status in [
            ('resource-over-limit',crs(b''.join(irq(i) for i in range(9))),SPACE),
            ('resource-trailer',crs(ports,b''),INVALID),
            ('resource-checksum',crs(ports,b'\x79\x55'),INVALID),
            ('after-end-tag',crs(ports,b'\x79\0\x79\0'),INVALID),
            ('buffer-length',name('_CRS',pkg(b'\x11', b'\0\x79\0')),INVALID),
            ('buffer-expression',name('_CRS',number(1)),UNSUPPORTED),
            ('dependency-count',name('_DEP',pkg(b'\x12',b'\x02'+ns(b))),INVALID),
            ('dependency-limit',name('_DEP',items(*(ns(b) for _ in range(5)))),SPACE),
            ('dependency-tail',name('_DEP',pkg(b'\x12',b'\0'+ns(b))),INVALID),
            ('uid-too-long',name('_UID',string('x'*32)),SPACE),
            ('uid-control',name('_UID',string('a\n')),INVALID),
            ('sta-too-wide',name('_STA',number(1<<32)),INVALID)]:
        yield case(key, device(a, hid+payload), [row(a, 'ABC1234', status=status)])
    for width in (1,2,4,8):
        yield case('s5-int-'+str(width), sleep(7,3,0,0,width=width), s5=(7,3))
    for width in (1,2,3,4):
        yield case('pkg-width-'+str(width), pkg(b'\x10', ns('\\')+sleep(1,0),width), s5=(1,0))
    yield case('s5-ssdt', [primary, sleep(0,1,0,0)], [row(a, 'ABC1234', 12345)], (0,1))
    yield case('s5-absolute', scope('_SB_',sleep(2,6,path=r'\_S5_')), s5=(2,6))
    yield case('s5-other-scope', scope('_SB_',sleep(7,7)), s5='absent')
    yield case('s5-nested-method', method('TEST', sleep(1,2)), s5='absent')
    yield case('s5-buffer', name('TEST',buffer(sleep(2,3))), s5='absent')
    yield case('s5-package', name('TEST',items(buffer(sleep(2,3)))), s5='absent')
    yield case('s5-zero-guard', pkg(b'\xa0', b'\0'+sleep(1,1)), s5='absent')
    yield case('s5-method', method('_S5_', b'\xa4'+items(b'\0',b'\0')), s5=(0,0))
    yield case('s5-repeated', [sleep(1,2),sleep(1,2)], s5=CONFLICT)
    yield case('s5-conflicting', [sleep(1,2),sleep(3,2)], s5=CONFLICT)
    yield case('s5-kind-conflict', sleep(1,2)+b'\x5b\x02_S5_', s5=CONFLICT)
    yield case('s5-unsupported', name('_S5_',buffer(b'\x01\x01')), s5=UNSUPPORTED)
    for key, data in [('range',sleep(1,8)), ('high',sleep((1<<32)+2,3)),
                      ('reserved',sleep(1,2,1,0)), ('count',sleep()),
                      ('trailing',name('_S5_',pkg(b'\x12',b'\x02\0\0\0'))),
                      ('short',name('_S5_',pkg(b'\x12',b'\x02\x0e\0\0')))]:
        yield case('s5-'+key, data, s5=INVALID)
    for key, data, status in [
            ('unknown-op',b'\xfe'+sleep(1,2),UNSUPPORTED),
            ('dynamic-branch',pkg(b'\xa0',b'\x01'+sleep(3,4)),UNSUPPORTED),
            ('package-short',b'\x10\x83\0',INVALID), ('package-self',b'\x10\x40\0',INVALID),
            ('package-reserved',b'\x10\x70\0',INVALID), ('package-tail',b'\x10\x3f\0',INVALID),
            ('package-max',b'\x10\xcf\xff\xff\xff',INVALID), ('extended-truncated',b'\x5b',INVALID),
            ('name-short',b'\x08AB',INVALID), ('name-leading-digit',b'\x081234\0',INVALID),
            ('name-upward',b'\x08^TEST\0',INVALID), ('name-empty-multi',b'\x08/\0',INVALID),
            ('name-short-multi',b'\x08/\x02TEST',INVALID),
            ('string-short',b'\x08TEST\x0dno_end',INVALID),
            ('method-empty',pkg(b'\x14',ns('TEST')),INVALID),
            ('opregion-dynamic',b'\x5b\x80TEST\0\xfe',UNSUPPORTED)]:
        # The earlier table survives. No part of the failed supplement,
        # including a valid device or _S5_ seen before the fault, may escape.
        yield case(key,[primary, extra+scope('_SB_',independent)+sleep(5,3)+data],
                   [row(a,'ABC1234',12345)],status,[OK,status])
    yield case('rollback-and-continue', [sleep(5,6),primary+b'\x08',device(a,hid)],
               [row(a,'ABC1234',source=SECOND+0x200000)], INVALID, [OK,INVALID,OK])
    nested = sleep(1,2)
    for _ in range(16):
        nested = scope('\\',nested)
    yield case('scope-limit',nested,s5=(1,2))
    yield case('scope-over',scope('\\',nested),s5=SPACE,statuses=[SPACE])
    yield case('path-over',device('.'.join(['APIC']*13),hid),s5=SPACE,statuses=[SPACE])
    devices = [f'D{i:03}' for i in range(257)]
    full = b''.join(device(p,hid) for p in devices[:-1])
    yield case('device-limit',full,[row('\\'+p,'ABC1234') for p in devices[:-1]])
    yield case('device-over',full+device(devices[-1],hid),s5=SPACE,statuses=[SPACE])
    yield case('term-limit',b'\xa3'*32768)
    yield case('term-over',b'\xa3'*32769,s5=SPACE,statuses=[SPACE])
    # The final named field consumes a term even at end of input. An
    # exhausted table must not publish the preceding device candidate.
    field_tail = (b'\x5b\x80REG0\x01\x0a\x80\x01' +
                  pkg(b'\x5b\x81', b'REG0\x01FLD0\x08'))
    yield case('field-term-limit', b'\xa3'*32764+sleep(5,3)+field_tail, s5=(5,3))
    yield case('field-term-over', b'\xa3'*32765+sleep(5,3)+field_tail, s5=SPACE,statuses=[SPACE])
    yield case('field-term-rollback', [sleep(5,3),b'\xa3'*32763+device('TEST',hid)+field_tail],
               s5=SPACE,statuses=[OK,SPACE])
    yield case('table-limit',[b'']*257)
    yield case('table-over',[b'']*258,s5=SPACE,statuses=[OK]*257+[SPACE])
    yield case('byte-over',bytes((1<<20)+1),s5=SPACE,statuses=[SPACE])
    block = name('TEST',pkg(b'\x11',bytes((1<<20)-9),3))
    check(len(block)==1<<20,'aggregate fixture')
    yield case('aggregate-limit',[block]*4)
    yield case('aggregate-over',[block]*4+[b'\xa3'],s5=SPACE,statuses=[OK]*4+[SPACE])
    yield case('missing-body',[None],s5=INVALID,statuses=[INVALID])
    yield case('missing-source',sleep(3,5),s5=INVALID,statuses=[INVALID],sources=[0])


def qemu_rows():
    """Expected inventory of the five captured q35 configurations."""
    sb = '\\_SB_.'
    pci = sb+'PCI0.'
    isa = pci+'SF8_.'
    result = [row(sb+'PCI0','PNP0A08',0,UNSUPPORTED), row(sb+'DRAC','PNP0C01',status=UNSUPPORTED)]
    for prefix, first in [('LNK',0),('GSI',16)]:
        for i, letter in enumerate('ABCDEFGH'):
            result.append(row(sb+prefix+letter, 'PNP0C0F', first+i, UNSUPPORTED))
    result.extend([
        row(sb+'HPET','PNP0103',0,UNSUPPORTED),
        row(pci+'PRES','PNP0A06','CPU Hotplug resources',UNSUPPORTED),
        row(sb+'CPUS','ACPI0010',status=UNSUPPORTED),
        row(pci+'GPE0','PNP0A06','GPE0 resources',resources=[('io',0x620,16)]),
        row(pci+'PHPR','PNP0A06','PCI Hotplug resources',resources=[('io',0xcc0,24)]),
        row(pci+'FWCF','QEMU0002',resources=[('io',0x510,12)]),
        row(pci+'S00_',adr=0), row(pci+'S08_',status=UNSUPPORTED,adr=0x10000),
        row(pci+'S10_',adr=0x20000), row(pci+'SF8_',adr=0x1f0000),
        row(isa+'KBD_','PNP0303',resources=[('io',0x60,1),('io',0x64,1),('isa_irq',1,1)]),
        row(isa+'MOU_','PNP0F13',resources=[('isa_irq',12,1)]),
        row(isa+'LPT1','PNP0400',1,resources=[('io',0x378,8),('isa_irq',7,1)]),
        row(isa+'COM1','PNP0501',1,resources=[('io',0x3f8,8),('isa_irq',4,1)]),
        row(isa+'RTC_','PNP0B00',resources=[('io',0x70,8),('isa_irq',8,1)]),
        row(pci+'SFA_',adr=0x1f0002),row(pci+'SFB_',adr=0x1f0003)])
    return result


def run(out, capture):
    env = dict(PATH='/usr/bin:/bin', HOME=str(out), TMPDIR=str(out), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    commands = []
    inputs = {p:sha((ROOT/p).read_bytes()) for p in [C, HOST, STACK, 'scripts/test-aml-static.py']}

    def call(name, command, data=None):
        proc = subprocess.run(command, input=data, env=env, cwd=out, capture_output=True, timeout=90)
        (out/(name+'.stdout')).write_bytes(proc.stdout)
        (out/(name+'.stderr')).write_bytes(proc.stderr)
        commands.append(dict(name=name, command=[str(s).replace(str(ROOT), '$TREE') for s in command],
                             stdin=sha(data) if data is not None else None, exit=proc.returncode,
                             stdout=sha(proc.stdout), stderr=sha(proc.stderr)))
        if proc.returncode or proc.stderr:
            save(out/'commands.json', commands)
            raise ValueError(f'{name} exit={proc.returncode} '+proc.stderr[:500].decode(errors='replace'))
        return proc.stdout

    compiler = call('compiler', ['gcc', '--version']).decode().splitlines()[0]
    tests = list(synthetic())
    real = {}
    if capture:
        for role in ('single','numa2','numa4','duplicate','observation'):
            raw = (capture/role/'dsdt.bin').read_bytes()
            check(raw[:4]==b'DSDT' and 36 <= len(raw) <= 1<<20 and
                  int.from_bytes(raw[4:8],'little') == len(raw) and not sum(raw)%256, role+' DSDT')
            real[role] = sha(raw)
            tests.append(case('qemu-'+role,raw[36:],qemu_rows(),(0,0)))
    check(len(tests)==len({t[0] for t in tests}), 'duplicate test name')
    for key, data, expected in tests:
        (out/(key+'.bin')).write_bytes(data)
        (out/(key+'.expected')).write_bytes(expected)
    common = ['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-fno-pie','-fno-omit-frame-pointer',
              '-ffile-prefix-map='+str(ROOT)+'=TREE']
    (out/'stack').mkdir()
    call('kernel', [*common,'-ffreestanding','-mno-red-zone','-mgeneral-regs-only','-mcmodel=kernel',
                    '-fno-pic','-fno-strict-aliasing','-fno-stack-protector','-fno-delete-null-pointer-checks',
                    '-Wundef','-Wmissing-prototypes','-Wvla','-Wframe-larger-than=2048','-fstack-usage',
                    '-MMD','-MF','kernel.d','-c',ROOT/C,'-o','stack/aml_static.o'])
    deps=(out/'kernel.d').read_text().replace('\\\n',' ').split(': ',1)[1]
    for path in map(Path,shlex.split(deps)):
        inputs[str(path.resolve().relative_to(ROOT))]=sha(path.read_bytes())
    call('stack-check', ['python3','-IB',ROOT/STACK,'--root','stack','--limit','2048','--report','stack.txt'])
    stack = (out/'stack/aml_static.su').read_text().splitlines()
    check(stack and all(line.endswith('\tstatic') for line in stack),'nonstatic frame')
    largest = max(int(line.split('\t')[1]) for line in stack)
    size = call('size', ['size','stack/aml_static.o']).decode().splitlines()[1].split()
    defined = call('undefined',['nm','-u','stack/aml_static.o']).decode().splitlines()
    check(all(l.split()[-1] in ('memcpy','memset','memcmp') for l in defined),'unexpected runtime service')
    results = []
    for mode, flags in MODES.items():
        call(mode+'-build', [*common,'-g','-no-pie',*flags,ROOT/HOST,ROOT/C,'-o',mode])
        for key, data, expected in tests:
            tag = mode+'-'+key
            actual = call(tag,['./'+mode],data)
            if actual != expected:
                save(out/'commands.json',commands)
                a,b = actual.splitlines(),expected.splitlines()
                pos = next((i for i,(x,y) in enumerate(zip(a,b)) if x!=y),min(len(a),len(b)))
                raise ValueError(f'{tag} line {pos+1} wanted {b[pos:pos+1]} got {a[pos:pos+1]}')
            results.append(tag)
    check(all(sha((ROOT/path).read_bytes())==value for path,value in inputs.items()),'source drift')
    save(out/'commands.json',commands)
    result = dict(status='PASS_AML_STATIC',compiler=compiler,variants=MODES,inputs=inputs,
                  saved_dsdt=real,synthetic=len(tests)-len(real),executions=len(results),cases=results,
                  stack_max_bytes=largest,bss_bytes=int(size[2]),commands_sha256=sha((out/'commands.json').read_bytes()),
                  hardware=False)
    save(out/'result.json',result)
    print(result['status'],'synthetic',result['synthetic'],'saved_dsdt',len(real),
          'executions',len(results),'stack_max_bytes',largest,'bss_bytes',size[2])


def main():
    parser=argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--output',required=True,type=Path,help='new output directory')
    parser.add_argument('--qemu-acpi',type=Path,help='saved platform ACPI directory containing five role/dsdt.bin files')
    args=parser.parse_args()
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    out=args.output.resolve()
    out.mkdir(parents=True,exist_ok=False)
    try:
        run(out,args.qemu_acpi)
    except Exception as exc:
        save(out/'refusal.json',dict(status='REFUSED',error=str(exc)))
        print('REFUSED',exc,file=sys.stderr)
        return 1
    return 0


if __name__=='__main__':
    sys.exit(main())
