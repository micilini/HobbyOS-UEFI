#include "font.h"
#include "file.h"

#define PSF1_UNICODE 0x02u
#define PSF1_SEQUENCES 0x04u

static int psf_read(EFI_FILE *file, void *buffer, UINTN bytes)
{
    UINTN actual = bytes;
    return uefi_call_wrapper(file->Read, 3, file, &actual, buffer) == EFI_SUCCESS &&
           actual == bytes;
}

static void *psf_pool(UINTN bytes)
{
    void *block = NULL;
    return uefi_call_wrapper(BS->AllocatePool, 3, EfiLoaderData, bytes, &block)
           == EFI_SUCCESS ? block : NULL;
}

/* The console indexes glyphs directly. Verify the optional PSF1 directory
 * in small blocks without exporting it as part of the bitmap. */
static int psf_directory(EFI_FILE *file, UINT64 bytes, UINTN count, UINT8 mode)
{
    if (!(mode & (PSF1_UNICODE | PSF1_SEQUENCES)))
        return bytes == 0;
    if (bytes < count * sizeof(UINT16) || (bytes & 1u))
        return 0;

    UINT16 codes[256];
    int need_code = 0;
    while (bytes) {
        UINTN block = bytes < sizeof(codes) ? (UINTN)bytes : sizeof(codes);
        if (!psf_read(file, codes, block)) return 0;
        bytes -= block;
        for (UINTN i = 0; i < block / sizeof(UINT16); ++i) {
            if (!count) return 0;
            if (codes[i] == 0xffff) {
                if (need_code) return 0;
                --count;
            } else if (codes[i] == 0xfffe) {
                if (!(mode & PSF1_SEQUENCES) || need_code) return 0;
                need_code = 1;
            } else {
                need_code = 0;
            }
        }
    }
    return count == 0;
}

Psf1_Font *load_psf_font(EFI_FILE *directory, CHAR16 *path)
{
    if (!directory || !path) return NULL;
    EFI_FILE *file = load_file(directory, path);
    if (!file) return NULL;

    Psf1_Header header;
    UINT64 length, position;
    void *glyphs = NULL, *metadata = NULL, *descriptor = NULL;
    int complete = 0;
    if (uefi_call_wrapper(file->SetPosition, 2, file, UINT64_MAX) != EFI_SUCCESS ||
        uefi_call_wrapper(file->GetPosition, 2, file, &length) != EFI_SUCCESS ||
        length < sizeof(header) ||
        uefi_call_wrapper(file->SetPosition, 2, file, 0) != EFI_SUCCESS ||
        uefi_call_wrapper(file->GetPosition, 2, file, &position) != EFI_SUCCESS ||
        position != 0 || !psf_read(file, &header, sizeof(header)) ||
        header.magic[0] != 0x36 || header.magic[1] != 0x04 ||
        !header.charsize || header.mode > (PSF1_SEQUENCES | PSF1_MODE512))
        goto finish;

    UINTN count = (header.mode & PSF1_MODE512) ? 512u : 256u;
    UINTN bytes = count * header.charsize;
    if (bytes > length - sizeof(header)) goto finish;
    glyphs = psf_pool(bytes);
    if (!glyphs || !psf_read(file, glyphs, bytes) ||
        !psf_directory(file, length - sizeof(header) - bytes, count, header.mode))
        goto finish;
    metadata = psf_pool(sizeof(header));
    if (!metadata) goto finish;
    descriptor = psf_pool(sizeof(Psf1_Font));
    if (!descriptor) goto finish;
    *(Psf1_Header *)metadata = header;
    *(Psf1_Font *)descriptor = (Psf1_Font){.psf_header = metadata, .glyph_buffer = glyphs};
    complete = 1;

finish:
    if (uefi_call_wrapper(file->Close, 1, file) == EFI_SUCCESS && complete)
        return descriptor;
    if (descriptor) uefi_call_wrapper(BS->FreePool, 1, descriptor);
    if (metadata) uefi_call_wrapper(BS->FreePool, 1, metadata);
    if (glyphs) uefi_call_wrapper(BS->FreePool, 1, glyphs);
    Print(L"[-] PSF1 font unavailable or invalid.\n");
    return NULL;
}
