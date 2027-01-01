#include "bmp.h"
#include "file.h"

#pragma pack(push, 1)
typedef struct
{
    UINT16 bfType;
    UINT32 bfSize;
    UINT16 bfReserved1;
    UINT16 bfReserved2;
    UINT32 bfOffBits;
} BmpFileHeader;

typedef struct
{
    UINT32 biSize;
    INT32 biWidth;
    INT32 biHeight;
    UINT16 biPlanes;
    UINT16 biBitCount;
    UINT32 biCompression;
    UINT32 biSizeImage;
    INT32 biXPelsPerMeter;
    INT32 biYPelsPerMeter;
    UINT32 biClrUsed;
    UINT32 biClrImportant;
} BmpInfoHeader;
#pragma pack(pop)

static int bmp_seek(EFI_FILE *file, UINT64 offset)
{
    UINT64 position;
    return uefi_call_wrapper(file->SetPosition, 2, file, offset) == EFI_SUCCESS &&
           uefi_call_wrapper(file->GetPosition, 2, file, &position) == EFI_SUCCESS &&
           position == offset;
}

static int bmp_read(EFI_FILE *file, void *buffer, UINTN bytes)
{
    UINTN actual = bytes;
    return uefi_call_wrapper(file->Read, 3, file, &actual, buffer) == EFI_SUCCESS &&
           actual == bytes;
}

static void *bmp_pool(UINTN bytes)
{
    void *block = NULL;
    return uefi_call_wrapper(BS->AllocatePool, 3, EfiLoaderData, bytes, &block)
           == EFI_SUCCESS ? block : NULL;
}

/* SimpleImage describes tightly packed bottom-up BGR or BGRx. The renderer
 * infers the depth from Size and computes the four-byte threshold in UINT32. */
static int bmp_layout(const BmpFileHeader *header, const BmpInfoHeader *info,
                      UINT64 length, SimpleImage *image, UINTN *row_bytes)
{
    if (header->bfType != 0x4d42 || header->bfSize != length ||
        header->bfReserved1 || header->bfReserved2 || info->biSize != sizeof(*info) ||
        info->biPlanes != 1 || info->biCompression != 0 ||
        (info->biBitCount != 24 && info->biBitCount != 32) ||
        info->biWidth <= 0 || !info->biHeight || info->biHeight == INT32_MIN)
        return 0;

    UINT64 header_end = sizeof(*header) + sizeof(*info) + (UINT64)info->biClrUsed * 4;
    if (header->bfOffBits < header_end || header->bfOffBits > length)
        return 0;
    UINT32 width = (UINT32)info->biWidth;
    UINT32 height = (UINT32)(info->biHeight < 0 ? -info->biHeight : info->biHeight);
    UINT64 pixels = (UINT64)width * height;
    if (pixels > UINT32_MAX / 4u)
        return 0;
    UINTN row = (UINTN)width * (info->biBitCount / 8u);
    UINT64 stored = ((row + 3u) & ~(UINTN)3u) * height;
    if (stored > length - header->bfOffBits ||
        (info->biSizeImage && info->biSizeImage != stored))
        return 0;

    *image = (SimpleImage){.Width = width, .Height = height, .Size = (UINT32)(row * height)};
    *row_bytes = row;
    return 1;
}

static int bmp_pixels(EFI_FILE *file, SimpleImage *image, UINTN row, int top_down)
{
    UINT8 *data = image->PixelBuffer;
    UINTN padding = (4u - (row & 3u)) & 3u;
    if (!padding && !top_down)
        return bmp_read(file, data, image->Size);

    UINT8 discarded[3];
    for (UINTN i = 0; i < image->Height; ++i) {
        UINTN target = top_down ? image->Height - 1u - i : i;
        if (!bmp_read(file, data + target * row, row) ||
            (padding && !bmp_read(file, discarded, padding)))
            return 0;
    }
    return 1;
}

SimpleImage *load_bmp_image(EFI_FILE *directory, CHAR16 *path)
{
    if (!directory || !path) return NULL;
    EFI_FILE *file = load_file(directory, path);
    if (!file) return NULL;

    BmpFileHeader header;
    BmpInfoHeader info;
    SimpleImage layout;
    UINT64 length;
    UINTN row;
    void *pixels = NULL, *descriptor = NULL;
    int complete = 0;
    if (uefi_call_wrapper(file->SetPosition, 2, file, UINT64_MAX) != EFI_SUCCESS ||
        uefi_call_wrapper(file->GetPosition, 2, file, &length) != EFI_SUCCESS ||
        length < sizeof(header) + sizeof(info) || !bmp_seek(file, 0) ||
        !bmp_read(file, &header, sizeof(header)) || !bmp_read(file, &info, sizeof(info)) ||
        !bmp_layout(&header, &info, length, &layout, &row) || !bmp_seek(file, header.bfOffBits))
        goto finish;

    pixels = bmp_pool(layout.Size);
    if (!pixels) goto finish;
    layout.PixelBuffer = pixels;
    if (!bmp_pixels(file, &layout, row, info.biHeight < 0))
        goto finish;
    descriptor = bmp_pool(sizeof(layout));
    if (!descriptor) goto finish;
    *(SimpleImage *)descriptor = layout;
    complete = 1;

finish:
    if (uefi_call_wrapper(file->Close, 1, file) == EFI_SUCCESS && complete)
        return descriptor;
    if (descriptor) uefi_call_wrapper(BS->FreePool, 1, descriptor);
    if (pixels) uefi_call_wrapper(BS->FreePool, 1, pixels);
    Print(L"[-] BMP logo unavailable or invalid.\n");
    return NULL;
}
