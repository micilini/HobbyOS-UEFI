"""Finite descriptive-topology roles; ordinary launch geometry is unchanged."""
import argparse
import os

NAME = 'descriptive-cpu-topology'
GEOMETRIES = {'intel-main': (1, 4, 2), 'intel-up': (1, 1, 1),
              'intel-two-packages': (2, 2, 2), 'intel-cores': (1, 4, 1),
              'intel-six': (1, 3, 2), 'intel-leaf-b': (1, 2, 2),
              'intel-no-leaves': (1, 2, 2)}
COMMANDS = ['cpu topology', 'cpulocal check', 'lockdiag check', 'irq check',
            'irq controllers', 'irq routes', 'irq boot', 'cpu topology']


def launch(profile, accel, cpus):
    if profile not in GEOMETRIES or accel not in ('tcg', 'kvm'):
        raise ValueError('TOPOLOGY_LAUNCH_PROFILE')
    sockets, cores, threads = GEOMETRIES[profile]
    if cpus != sockets * cores * threads:
        raise ValueError('TOPOLOGY_LAUNCH_POPULATION')
    cpu = 'max,vendor=GenuineIntel' if accel == 'tcg' else 'host'
    if profile == 'intel-leaf-b':
        cpu += ',level=11,min-level=11,full-cpuid-auto-level=off'
    if profile == 'intel-no-leaves':
        cpu += ',level=7,min-level=7,full-cpuid-auto-level=off,cpuid-0xb=off'
    if accel == 'tcg' and profile in ('intel-leaf-b', 'intel-no-leaves'):
        # Disabling automatic basic-leaf growth also disables extended-leaf
        # growth in the max model. Preserve its observed extended range.
        cpu += ',xlevel=2147483658,min-xlevel=2147483658'
    return cpu, f'{cpus},sockets={sockets},cores={cores},threads={threads}'


def role_name(profile, accel, repeat):
    suffix = '-extended' if accel == 'tcg' and profile in ('intel-leaf-b', 'intel-no-leaves') else ''
    return f'{accel}-{profile}{suffix}-{repeat}'


def model_properties(profile, props):
    """Check a QMP expansion before launching either masked TCG role."""
    if profile not in ('intel-leaf-b', 'intel-no-leaves'):
        raise ValueError('TOPOLOGY_MODEL_PROFILE')
    if props.get('xlevel') != 0x8000000a or props.get('min-xlevel') != 0x8000000a:
        raise ValueError('TOPOLOGY_MODEL_EXTENDED_RANGE')
    if not all(props.get(name) is True for name in ('msr', 'pae', 'pat', 'lm', 'nx')):
        raise ValueError('TOPOLOGY_MODEL_REQUIRED_FEATURES')
    level = 11 if profile == 'intel-leaf-b' else 7
    if (props.get('level') != level or props.get('min-level') != level or
            props.get('vendor') != 'GenuineIntel' or props.get('full-cpuid-auto-level') is not False or
            props.get('cpuid-0xb') is not (profile == 'intel-leaf-b')):
        raise ValueError('TOPOLOGY_MODEL_BASIC_RANGE')


def roles():
    return [{'name': role_name(profile, accel, repeat), 'profile': profile,
             'accel': accel, 'sockets': geometry[0], 'cores': geometry[1],
             'threads': geometry[2], 'cpus': geometry[0]*geometry[1]*geometry[2],
             'repeat': repeat, 'commands': COMMANDS,
             'launch': list(launch(profile, accel, geometry[0]*geometry[1]*geometry[2]))}
            for accel in ('kvm', 'tcg') for profile, geometry in GEOMETRIES.items()
            for repeat in range(1, (3 if profile == 'intel-main' else 1) + 1)]


def verify_roles(value):
    if value != roles():
        raise ValueError('TOPOLOGY_FOCAL_PLAN')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('profile', choices=GEOMETRIES)
    parser.add_argument('accel', choices=('tcg', 'kvm'))
    parser.add_argument('cpus', type=int)
    args = parser.parse_args()
    if os.environ.get('CPU_TOPOLOGY_CONTRACT') != NAME:
        parser.error('Explicit descriptive topology contract required')
    print('\n'.join(launch(args.profile, args.accel, args.cpus)))
