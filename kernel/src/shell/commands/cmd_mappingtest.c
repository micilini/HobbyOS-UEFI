#include "cmd_mappingtest.h"
#include "../../memory/mapping_probe.h"
#include "../../libc/string.h"
#include "../diagnostic_result.h"
int cmd_mappingtest(int argc, char **argv)
{
    if(argc==2 && !strcmp(argv[1],"reuse"))
        return diagnostic_result_complete("mappingtest reuse",mapping_reuse_probe_run());
    if(argc==2 && !strcmp(argv[1],"cache-report"))
        return diagnostic_result_complete("mappingtest cache-report",cache_mapping_probe_report());
    if(argc==2 && !strcmp(argv[1],"cache-acquire"))
        return diagnostic_result_complete("mappingtest cache-acquire",device_mapping_benchmark());
    if(argc==2 && !strcmp(argv[1],"cache"))
        return diagnostic_result_complete("mappingtest cache",cache_mapping_probe_run(false));
    if(argc==2 && !strcmp(argv[1],"cache-timeout"))
        return diagnostic_result_complete("mappingtest cache-timeout",cache_mapping_probe_run(true));
    if(argc==1 || (argc==2 && !strcmp(argv[1],"run")))
        return diagnostic_result_complete("mappingtest",mapping_fixture_run());
    if(argc==2 && !strcmp(argv[1],"framebuffer-copy"))
        return diagnostic_result_complete("mappingtest framebuffer-copy",framebuffer_copy_benchmark());
    return diagnostic_result_complete("mappingtest",1);
}
