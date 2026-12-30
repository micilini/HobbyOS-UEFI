/* Actual EFI filesystem entry; protocol calls are bounded hosted seams. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include BOOT_FILE_SOURCE

EFI_BOOT_SERVICES *BS;
EFI_SYSTEM_TABLE *SystemTable;
static EFI_BOOT_SERVICES services;
static EFI_LOADED_IMAGE loaded;
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
static EFI_FILE root_file, role_file, payload_file;
static unsigned opened, closed;
static int missing;
static CHAR16 observed[96];
static unsigned char node[512] __attribute__((aligned(8)));

UINTN Print(const CHAR16 *fmt, ...) { (void)fmt; return 0; }
static EFI_STATUS EFIAPI close_root(EFI_FILE *self)
{ assert(self == &root_file); ++closed; return EFI_SUCCESS; }
static EFI_STATUS EFIAPI open_file(EFI_FILE *self, EFI_FILE **out, CHAR16 *name,
                                   UINT64 mode, UINT64 attributes)
{
    assert(mode == EFI_FILE_MODE_READ && attributes == 0);
    ++opened;
    if (self == &root_file) {
        unsigned i = 0;
        do { assert(i < 96); observed[i] = name[i]; } while (name[i++]);
        if (missing) return EFI_NOT_FOUND;
        *out = &role_file;
    } else {
        assert(self == &role_file && name[0] == L'k');
        *out = &payload_file;
    }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *self, EFI_FILE **out)
{ assert(self == &fs); *out = &root_file; return EFI_SUCCESS; }
static EFI_STATUS EFIAPI handle(EFI_HANDLE h, EFI_GUID *g, void **out)
{
    (void)g;
    if (h == (EFI_HANDLE)1) *out = &loaded;
    else { assert(h == (EFI_HANDLE)2); *out = &fs; }
    return EFI_SUCCESS;
}
static void path(const char *name)
{
    memset(node, 0, sizeof(node));
    size_t n = strlen(name);
    assert(n < 96);
    EFI_DEVICE_PATH *p = (EFI_DEVICE_PATH *)node;
    p->Type = MEDIA_DEVICE_PATH; p->SubType = MEDIA_FILEPATH_DP;
    unsigned bytes = 4 + (unsigned)(n + 1) * 2;
    p->Length[0] = bytes; p->Length[1] = bytes >> 8;
    CHAR16 *w = ((FILEPATH_DEVICE_PATH *)p)->PathName;
    for (size_t i = 0; i < n; ++i) w[i] = (unsigned char)name[i];
    EFI_DEVICE_PATH *end = (EFI_DEVICE_PATH *)(node + bytes);
    end->Type = END_DEVICE_PATH_TYPE; end->SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
    end->Length[0] = 4;
    loaded.FilePath = p;
}
static void split_path(const char *directory, const char *filename)
{
    path(directory);
    EFI_DEVICE_PATH *p = NextDevicePathNode(loaded.FilePath);
    size_t n = strlen(filename);
    assert(n < 96);
    p->Type = MEDIA_DEVICE_PATH; p->SubType = MEDIA_FILEPATH_DP;
    unsigned bytes = 4 + (unsigned)(n + 1) * 2;
    p->Length[0] = bytes; p->Length[1] = bytes >> 8;
    CHAR16 *w = ((FILEPATH_DEVICE_PATH *)p)->PathName;
    for (size_t i = 0; i <= n; ++i) w[i] = (unsigned char)filename[i];
    EFI_DEVICE_PATH *end = NextDevicePathNode(p);
    end->Type = END_DEVICE_PATH_TYPE; end->SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
    end->Length[0] = 4; end->Length[1] = 0;
}
static void check_directory(const char *expected)
{
    size_t n = strlen(expected);
    for (size_t i = 0; i <= n; ++i) assert(observed[i] == (unsigned char)expected[i]);
}
int main(int argc, char **argv)
{
    int test = argc > 1 ? atoi(argv[1]) : 0;
    services.HandleProtocol = handle; BS = &services;
    loaded.DeviceHandle = (EFI_HANDLE)2; fs.OpenVolume = open_volume;
    root_file.Open = open_file; root_file.Close = close_root;
    role_file.Open = open_file;
    path("\\HobbyOS\\roles\\c3\\EFI\\BOOT\\BOOTX64.EFI");
    if (test == 1) path("\\EFI\\BOOT\\BOOTX64.EFI");
    if (test == 2) path("\\hObByOs\\rOlEs\\current-1\\efi\\boot\\bootx64.efi");
    if (test == 3) path("\\HobbyOS\\roles\\..\\EFI\\BOOT\\BOOTX64.EFI");
    if (test == 4) path("\\Other\\roles\\c3\\EFI\\BOOT\\BOOTX64.EFI");
    if (test == 5) path("\\HobbyOS\\roles\\c3\\EFI\\BOOT\\other.EFI");
    if (test == 6) loaded.FilePath->Length[0] = 3;
    if (test == 7) loaded.FilePath->Type = HARDWARE_DEVICE_PATH;
    if (test == 8) loaded.FilePath = NULL;
    if (test == 9) missing = 1;
    if (test == 10) path("\\HobbyOS\\roles\\1234567890123456789012345\\EFI\\BOOT\\BOOTX64.EFI");
    if (test == 11) path("\\HobbyOS\\roles\\a\\b\\EFI\\BOOT\\BOOTX64.EFI");
    if (test == 12) node[DevicePathNodeLength(loaded.FilePath) - 2] = 'x';
    if (test == 13) NextDevicePathNode(loaded.FilePath)->SubType = END_INSTANCE_DEVICE_PATH_SUBTYPE;
    if (test >= 14) split_path("\\HobbyOS\\roles\\c3\\EFI\\BOOT", "BOOTX64.EFI");
    if (test == 15) split_path("\\EFI\\BOOT", "BOOTX64.EFI");
    if (test == 16) split_path("\\HobbyOS\\roles\\c3\\EFI\\BOOT\\", "BOOTX64.EFI");
    if (test == 17) split_path("\\HobbyOS\\roles\\..\\EFI\\BOOT", "BOOTX64.EFI");
    if (test == 18) split_path("\\HobbyOS\\roles\\c3\\EFI\\BOOT", "other.EFI");
    if (test == 19) NextDevicePathNode(loaded.FilePath)->Length[0] = 3;
    if (test == 20) ((FILEPATH_DEVICE_PATH *)NextDevicePathNode(loaded.FilePath))->PathName[3] = 0;
    if (test == 21) NextDevicePathNode(NextDevicePathNode(loaded.FilePath))->SubType = END_INSTANCE_DEVICE_PATH_SUBTYPE;
    if (test == 22) NextDevicePathNode(NextDevicePathNode(loaded.FilePath))->Type = MEDIA_DEVICE_PATH;
    if (test == 23) split_path("\\HobbyOS\\roles\\1234567890123456789012345678901234567890123456789012345678901234567890\\EFI\\BOOT", "BOOTX64.EFI");
    if (test == 24) split_path("\\HobbyOS\\roles\\c3\\EFI\\BOOT", "");
    EFI_FILE *result = open_root_volume((EFI_HANDLE)1);
#ifdef HOBBYOS_BOOT_MENU
    if (test == 1 || test == 15) assert(result == &root_file && !opened && !closed);
    else if (test == 0 || test == 2 || test == 14 || test == 16) {
        assert(result == &role_file && opened == 1 && closed == 1);
        assert(load_file(result, L"kernel.elf") == &payload_file && opened == 2);
        check_directory(test == 2 ? "\\hObByOs\\rOlEs\\current-1" : "\\HobbyOS\\roles\\c3");
    } else assert(result == NULL && closed == 1 && opened == (test == 9));
#else
    (void)check_directory;
    assert(result == &root_file && !opened && !closed);
#endif
    printf("EFI_MENU_PATH %d PASS\n", test);
    return 0;
}
