#include "cmd_wxtest.h"
#include "../../memory/protection_probe.h"
#include "../../memory/image_snapshot_test.h"
#include "../../libc/string.h"
#include "../diagnostic_result.h"
int cmd_wxtest(int argc,char **argv)
{
    if (argc==2 && !strcmp(argv[1],"snapshot"))
        return diagnostic_result_complete("wxtest snapshot",image_snapshot_test_run());
    return diagnostic_result_complete("wxtest",argc==1 ? protection_probe_run() : 1);
}
