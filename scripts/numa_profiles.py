#!/usr/bin/env python3
"""Finite NUMA VM geometries; preserve the historical C13 profiles exactly."""
import sys

PROFILES = {
    'c16-up-512': dict(cpus=1, mib=512, memory=[], cpu_nodes=[], distance=[]),
    'c16-up-1024': dict(cpus=1, mib=1024, memory=[], cpu_nodes=[], distance=[]),
    'c16-single-2': dict(cpus=2, mib=2048, memory=[2048], cpu_nodes=[0]*2, distance=[]),
    'c16-single-4': dict(cpus=4, mib=4096, memory=[4096], cpu_nodes=[0]*4, distance=[], lowmem_mib=2048),
    'c16-single-24': dict(cpus=24, mib=16384, memory=[16384], cpu_nodes=[0]*24, distance=[], lowmem_mib=2048),
    'c16-pair-default': dict(cpus=4, mib=512, memory=[128,384], cpu_nodes=[0,0,1,1], distance=[]),
    'c16-pair-slit': dict(cpus=4, mib=512, memory=[128,384], cpu_nodes=[0,0,1,1], distance=[[10,21],[37,10]]),
    'c16-four-default': dict(cpus=4, mib=1024, memory=[128,256,384,256], cpu_nodes=[0,1,2,3], distance=[]),
    'c16-four-slit': dict(cpus=4, mib=1024, memory=[128,256,384,256], cpu_nodes=[0,1,2,3],
                          distance=[[10,21,37,50],[31,10,45,28],[37,26,10,49],[40,35,27,10]]),
    'c16-four-inverted': dict(cpus=4, mib=1024, memory=[128,256,384,256], cpu_nodes=[0,1,2,3],
                              distance=[[10,37,21,50],[31,10,45,28],[37,26,10,49],[40,35,27,10]]),
    'c16-wide-33': dict(cpus=33, mib=4096, memory=[], cpu_nodes=[], distance=[], sockets=3, cores=11),
    'c16-wide-65': dict(cpus=65, mib=8192, memory=[], cpu_nodes=[], distance=[], sockets=5, cores=13),
    'c16-wide-129': dict(cpus=129, mib=12288, memory=[], cpu_nodes=[], distance=[], sockets=3, cores=43),
    'c16-ram-32': dict(cpus=2, mib=32768, memory=[32768], cpu_nodes=[0]*2, distance=[], lowmem_mib=2048),
    'c16-ram-64': dict(cpus=2, mib=65536, memory=[65536], cpu_nodes=[0]*2, distance=[], lowmem_mib=2048),
    'c16-ram-128': dict(cpus=2, mib=131072, memory=[131072], cpu_nodes=[0]*2, distance=[], lowmem_mib=2048),
    'c15-pair': dict(cpus=4, mib=512, memory=[128,384], cpu_nodes=[0,0,1,1],
                     distance=[[10,21],[37,10]]),
    'c15-four': dict(cpus=4, mib=768, memory=[192,192,192,192], cpu_nodes=[0,1,2,3],
                     distance=[[10,21,37,50],[31,10,45,28],[37,26,10,49],[40,35,27,10]]),
    'c15-single': dict(cpus=4, mib=512, memory=[512], cpu_nodes=[0,0,0,0], distance=[]),
    'c13-absent': dict(cpus=1, mib=512, memory=[], cpu_nodes=[], distance=[]),
    'c13-single': dict(cpus=2, mib=1024, memory=[1024], cpu_nodes=[0, 0], distance=[]),
    'c13-pair': dict(cpus=4, mib=2048, memory=[768, 1280], cpu_nodes=[0, 0, 1, 1], distance=[]),
    'c13-asymmetric': dict(cpus=4, mib=2048, memory=[768, 1280], cpu_nodes=[0, 0, 1, 1],
                           distance=[[10, 21], [37, 10]]),
    'c14-pair': dict(cpus=4, mib=512, memory=[128,384], cpu_nodes=[0,0,1,1],
                     distance=[[10,21],[37,10]]),
    'c14-four': dict(cpus=4, mib=768, memory=[192,192,192,192], cpu_nodes=[0,1,2,3],
                     distance=[[10,21,37,50],[31,10,45,28],[37,26,10,49],[40,35,27,10]]),
    'c14-inverted': dict(cpus=4, mib=768, memory=[192,192,192,192], cpu_nodes=[0,1,2,3],
                     distance=[[10,37,21,50],[31,10,45,28],[37,26,10,49],[40,35,27,10]]),
}


def geometry(profile):
    p = PROFILES[profile]
    sockets, threads = p.get('sockets', 1), p.get('threads', 1)
    cores = p.get('cores', p['cpus'])
    if sockets*cores*threads != p['cpus']:
        raise ValueError('NUMA profile geometry mismatch')
    return f"{p['cpus']},sockets={sockets},cores={cores},threads={threads}"


def machine(profile):
    p = PROFILES[profile]
    return 'q35'+(f",max-ram-below-4g={p['lowmem_mib']}M" if 'lowmem_mib' in p else '')


def arguments(profile, cpus, memory):
    p = PROFILES[profile]
    if int(cpus) != p['cpus'] or memory != str(p['mib'])+'M':
        raise ValueError('NUMA profile CPU/RAM mismatch')
    result = []
    for node, mib in enumerate(p['memory']):
        members = [i for i, n in enumerate(p['cpu_nodes']) if n == node]
        reserve = ',reserve=off' if profile.startswith('c16-') else ''
        result += ['-object', f'memory-backend-ram,id=numa{node},size={mib}M,prealloc=off'+reserve,
                   '-numa', f'node,nodeid={node},memdev=numa{node}'+''.join(f',cpus={c}' for c in members)]
    for src, distances in enumerate(p['distance']):
        for dst, value in enumerate(distances):
            result += ['-numa', f'dist,src={src},dst={dst},val={value}']
    return result


if __name__ == '__main__':
    try:
        if len(sys.argv)==3 and sys.argv[1] in ('geometry', 'machine'):
            print((geometry if sys.argv[1]=='geometry' else machine)(sys.argv[2]))
        else:
            assert len(sys.argv) == 4
            for arg in arguments(*sys.argv[1:]):
                print(arg)
    except (AssertionError, KeyError, ValueError) as exc:
        raise SystemExit('Invalid explicit NUMA profile: '+str(exc))
