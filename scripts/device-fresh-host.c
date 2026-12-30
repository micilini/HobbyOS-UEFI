/* Actual PTE installer: strict absent-to-present admission and atomic rejection. */
#define main inherited_mapping_main
#include "device-mapping-host.c"
#undef main
int main(void)
{
    CHECK(inherited_mapping_main()==0);
    uint64_t flags=PAGE_PRESENT|PAGE_RW, entry;
    CHECK(mapping_window_install_fresh(&window,1023,0xa00000,3,flags)==MAPPING_OK);
    CHECK(mapping_window_install_fresh(&window,1023,0xa00000,3,flags)==MAPPING_CONFLICT);
    CHECK(mapping_window_remove(&window,1023,0xa00000,3,flags)==MAPPING_OK);
    /* A matching leaf in the middle still prevents publication of the prefix. */
    CHECK(mapping_window_install(&window,1024,0xa01000,1,flags)==MAPPING_OK);
    CHECK(mapping_window_install_fresh(&window,1023,0xa00000,3,flags)==MAPPING_CONFLICT);
    CHECK(mapping_window_entry(&window,1023,&entry)&&!entry);
    CHECK(mapping_window_entry(&window,1025,&entry)&&!entry);
    CHECK(mapping_window_remove(&window,1024,0xa01000,1,flags)==MAPPING_OK);
    CHECK(mapping_window_install_fresh(&window,1023,0xb00000,3,flags)==MAPPING_OK);
    CHECK(mapping_window_entry(&window,1023,&entry)&&entry==(0xb00000|flags));
    CHECK(mapping_window_entry(&window,1025,&entry)&&entry==(0xb02000|flags));
    CHECK(mapping_window_remove(&window,1023,0xb00000,3,flags)==MAPPING_OK);
    printf("DEVICE_FRESH_HOST checks=%u status=PASS\n",checks);
    return 0;
}
