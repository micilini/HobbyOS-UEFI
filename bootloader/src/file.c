#include "file.h"

static EFI_GUID LoadedImageProtocolGuid = LOADED_IMAGE_PROTOCOL;
static EFI_GUID FileSystemProtocolGuid = SIMPLE_FILE_SYSTEM_PROTOCOL;
static BootFailure failure;

BootFailure file_failure(void)
{
    return failure;
}

static EFI_FILE *unavailable(const char *operation, EFI_STATUS status)
{
    failure = (BootFailure){operation, status == EFI_SUCCESS ? EFI_PROTOCOL_ERROR : status};
    return NULL;
}

#ifdef HOBBYOS_BOOT_MENU
/* A GRUB chainload must keep each kernel with its own EFI/font/logo set.
 * Derive a bounded, read-only directory from this image's actual file path;
 * never select another volume or fall back after a malformed menu path. */
static CHAR16 path_lower(CHAR16 c)
{
    return c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c;
}

static int menu_directory(const EFI_DEVICE_PATH *device_path, CHAR16 path[96])
{
    static const CHAR16 suffix[] = L"\\EFI\\BOOT\\BOOTX64.EFI";
    static const CHAR16 prefix[] = L"\\HobbyOS\\roles\\";
    if (!device_path) return -1;
    UINTN size = 0;
    /* Firmware may provide one full filename. GRUB chainloader provides two
     * file-path nodes: directory and basename, without a separator between
     * the nodes. Join at most those two bounded components before validating
     * the complete canonical path; never treat a component as a new volume. */
    for (unsigned part = 0; part < 2; ++part) {
        if (device_path->Type != MEDIA_DEVICE_PATH ||
            device_path->SubType != MEDIA_FILEPATH_DP) return -1;
        UINTN bytes = DevicePathNodeLength(device_path);
        if (bytes < sizeof(EFI_DEVICE_PATH) + 4 || bytes > sizeof(EFI_DEVICE_PATH) + 192 ||
            (bytes - sizeof(EFI_DEVICE_PATH)) % 2) return -1;
        const CHAR16 *component = ((const FILEPATH_DEVICE_PATH *)device_path)->PathName;
        UINTN units = (bytes - sizeof(EFI_DEVICE_PATH)) / 2;
        if (component[units - 1] != 0) return -1;
        if (part && path[size - 1] != L'\\' && component[0] != L'\\') {
            if (size >= 95) return -1;
            path[size++] = L'\\';
        }
        if (units - 1 > 95 - size) return -1;
        for (UINTN i = 0; i < units - 1; ++i) {
            if (!component[i]) return -1;
            path[size++] = component[i];
        }
        device_path = NextDevicePathNode(device_path);
        if (IsDevicePathEnd(device_path)) break;
    }
    if (!IsDevicePathEnd(device_path) ||
        DevicePathNodeLength(device_path) != sizeof(EFI_DEVICE_PATH)) return -1;
    path[size] = 0;
    const CHAR16 *name = path;
    UINTN tail = sizeof(suffix) / sizeof(suffix[0]) - 1;
    if (size < tail) return -1;
    for (UINTN i = 0; i < tail; ++i)
        if (path_lower(name[size - tail + i]) != path_lower(suffix[i])) return -1;
    if (size == tail) return 0; /* The canonical single-image FAT layout. */
    UINTN head = sizeof(prefix) / sizeof(prefix[0]) - 1;
    if (size <= head + tail || size > head + 24 + tail) return -1;
    for (UINTN i = 0; i < head; ++i)
        if (path_lower(name[i]) != path_lower(prefix[i])) return -1;
    for (UINTN i = head; i < size - tail; ++i) {
        CHAR16 c = path_lower(name[i]);
        if (!((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-')) return -1;
    }
    path[size - tail] = 0;
    return 1;
}
#endif

EFI_FILE *open_root_volume(EFI_HANDLE ImageHandle)
{
    EFI_LOADED_IMAGE *loaded_image = NULL;
    EFI_STATUS status;

    status = uefi_call_wrapper(BS->HandleProtocol, 3, ImageHandle, &LoadedImageProtocolGuid, (void **)&loaded_image);

    if (status != EFI_SUCCESS || !loaded_image || !loaded_image->DeviceHandle)
    {
        Print(L"[-] Error: Could not get LoadedImageProtocol (Status: %r)\n", status);
        return unavailable("loaded-image", status);
    }

    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *FileSystem = NULL;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, loaded_image->DeviceHandle, &FileSystemProtocolGuid, (void **)&FileSystem);

    if (status != EFI_SUCCESS || !FileSystem || !FileSystem->OpenVolume)
    {
        Print(L"[-] Error: Could not get FileSystemProtocol (Status: %r)\n", status);
        return unavailable("filesystem", status);
    }

    EFI_FILE *Root = NULL;
    status = uefi_call_wrapper(FileSystem->OpenVolume, 2, FileSystem, &Root);

    if (status != EFI_SUCCESS || !Root || !Root->Open || !Root->Close)
    {
        Print(L"[-] Error: Could not open Root Volume (Status: %r)\n", status);
        return unavailable("open-volume", status);
    }

#ifdef HOBBYOS_BOOT_MENU
    CHAR16 directory[96];
    int menu = menu_directory(loaded_image->FilePath, directory);
    if (menu < 0) {
        uefi_call_wrapper(Root->Close, 1, Root);
        Print(L"[-] Invalid image path for menu boot.\n");
        return unavailable("menu-path", EFI_INVALID_PARAMETER);
    }
    if (menu) {
        EFI_FILE *selected = NULL;
        status = uefi_call_wrapper(Root->Open, 5, Root, &selected, directory,
                                  EFI_FILE_MODE_READ, 0ULL);
        uefi_call_wrapper(Root->Close, 1, Root);
        if (status != EFI_SUCCESS || !selected || !selected->Open) {
            Print(L"[-] Menu directory unavailable (Status: %r)\n", status);
            return unavailable("menu-directory", status);
        }
        return selected;
    }
#endif
    return Root;
}

EFI_FILE *load_file(EFI_FILE *Directory, CHAR16 *Path)
{
    EFI_FILE *file = NULL;
    if (!Directory || !Directory->Open || !Path)
        return unavailable("file-open", EFI_INVALID_PARAMETER);

    EFI_STATUS status = uefi_call_wrapper(Directory->Open, 5, Directory, &file, Path, EFI_FILE_MODE_READ, 0ULL);

    if (status != EFI_SUCCESS || !file)
    {
        Print(L"[-] Error: Could not open file %s (Status: %r)\n", Path, status);
        return unavailable(status == EFI_NOT_FOUND ? "file-not-found" : "file-open", status);
    }
    return file;
}
