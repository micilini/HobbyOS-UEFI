"""Install identical SELFTEST probes in an empty export of the accepted parent."""
import sys
import subprocess
from pathlib import Path

BASE='252fdd39bbf3b4e63c2c9d6fb57ce04fe33405fe'


def patch(root, parent):
    def append(name, anchor, addition, before=False):
        path=root/name
        text=path.read_text()
        assert text.count(anchor)==1 and addition not in text, name
        path.write_text(text.replace(anchor, addition+anchor if before else anchor+addition))

    file='kernel/src/core/task_registry.c'
    append(file,'static uint64_t g_registry_lease;', '''
#ifdef HOBBYOS_SELFTEST
uint64_t registry_test_leases[HOBBYOS_MAX_CPUS];
#endif''')
    append(file,'    __atomic_store_n(&g_registry_lease, ++lease, __ATOMIC_RELEASE);','''
#ifdef HOBBYOS_SELFTEST
    /* Per-slot successful R acquisitions. Bounded by the global lease. */
    __atomic_store_n(&registry_test_leases[slot],
        __atomic_load_n(&registry_test_leases[slot],__ATOMIC_RELAXED)+1,__ATOMIC_RELEASE);
#endif''')
    append('makefile','$(KERNEL_DIR)/src/core/timer_test.c',
           '$(KERNEL_DIR)/src/core/registry_contention_test.c '+chr(92)+'\n                         ',True)
    cmd='kernel/src/shell/commands/cmd_taskdiag.c'
    append(cmd,'    if (argc==2 && !strcmp(argv[1],"timer-bases"))',
           '    if (argc==2 && !strcmp(argv[1],"registry-contention")) return registry_test_contention();\n',True)
    if parent:
        append(cmd,'#include "../../core/timer_test.h"','\nint registry_test_contention(void);')
        probe=Path('kernel/src/core/registry_contention_test.c')
        (root/probe).write_text('#define HOBBYOS_REGISTRY_LOCKED_CAPTURE 1\n'+probe.read_text())


if __name__=='__main__':
    root=Path(sys.argv[1])
    assert not root.exists()
    subprocess.run(['git','clone','--quiet','--shared','--no-checkout','.',str(root)],check=True)
    subprocess.run(['git','-C',str(root),'checkout','--quiet','--detach',BASE],check=True)
    patch(root,True)
