/* Host fixture against mapped PE images supplied as positional arguments.
 * clang -arch x86_64 -Iinclude tests/unit/ldr_resource.c -o build/ldr-resource-test */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#undef __unused
#undef __used
#include "../../kernel/nt/ldr_resource.c"

static UmProcess process;
static UmRegion region;
static uintptr_t inaccessible_page;
static bool kernel_view;

UmProcess *UmCurrent(void) { return &process; }
void bkl_acquire(void) { assert(0); }
void bkl_release(void) { assert(0); }
NtDriver *NtDrvByAddress(UINT64 address) { (void)address; return NULL; }
bool UmKernelImageViewRange(const void *base, size_t *bytes)
{
    if (!kernel_view || (uintptr_t)base != region.base) return false;
    *bytes = region.size;
    return true;
}
void um_lock_shared(UmRwLock *lock) { assert(lock == &process.lock); }
void um_unlock_shared(UmRwLock *lock) { assert(lock == &process.lock); }
UmRegion *um_region_find(UmProcess *p, UINT64 address)
{
    assert(p == &process);
    return address >= region.base && address - region.base < region.size ? &region : NULL;
}

bool um_read(UmProcess *p, UINT64 address, void *target, UINT64 length)
{
    assert(p == &process);
    memcpy(target, (const void *)(uintptr_t)address, length);
    return true;
}

NT_API UINT8 nt_KeGetCurrentIrql(void) { return 0; }
NT_API UINT8 nt_MmIsAddressValid(void *address)
{
    return ((uintptr_t)address & ~(uintptr_t)0xfff) != inaccessible_page;
}

NT_API NT_STATUS nt_RtlUpcaseUnicodeString(NT_UNICODE_STRING *out, const NT_UNICODE_STRING *in, UINT8 allocate)
{
    assert(!allocate && out->MaximumLength >= in->Length);
    for (UINT16 i = 0; i < in->Length / 2; i++) {
        NT_WCHAR ch = in->Buffer[i];
        out->Buffer[i] = ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch;
    }
    out->Length = in->Length;
    return NT_STATUS_SUCCESS;
}

static UINT8 *map_pe(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f && !fseek(f, 0, SEEK_END));
    long length = ftell(f);
    assert(length > 0 && !fseek(f, 0, SEEK_SET));
    UINT8 *file = malloc((size_t)length);
    assert(file && fread(file, 1, (size_t)length, f) == (size_t)length);
    fclose(f);
    const IMAGE_DOS_HEADER *dos = (const void *)file;
    assert(dos->e_magic == IMAGE_DOS_SIGNATURE && (size_t)dos->e_lfanew < (size_t)length);
    const IMAGE_NT_HEADERS64 *pe = (const void *)(file + dos->e_lfanew);
    size_t headers = pe->OptionalHeader.SizeOfHeaders;
    size_t image_size = pe->OptionalHeader.SizeOfImage;
    UINT8 *image = calloc(1, image_size);
    assert(image && headers <= image_size && headers <= (size_t)length);
    memcpy(image, file, headers);
    const IMAGE_SECTION_HEADER *sections = IMAGE_FIRST_SECTION(pe);
    for (UINT16 i = 0; i < pe->FileHeader.NumberOfSections; i++) {
        const IMAGE_SECTION_HEADER *s = &sections[i];
        assert(s->VirtualAddress <= image_size && s->SizeOfRawData <= image_size - s->VirtualAddress &&
               s->PointerToRawData <= (size_t)length && s->SizeOfRawData <= (size_t)length - s->PointerToRawData);
        memcpy(image + s->VirtualAddress, file + s->PointerToRawData, s->SizeOfRawData);
    }
    region = (UmRegion){.base = (uintptr_t)image, .size = image_size, .section = (UmObject *)&region};
    free(file);
    return image;
}

static void check(const char *path)
{
    static const NT_WCHAR version_name[] = {'V','S','_','V','E','R','S','I','O','N','_','I','N','F','O',0};
    UINT8 *image = map_pe(path);
    const NT_WCHAR *type = (const NT_WCHAR *)16, *name = (const NT_WCHAR *)1;
    void *data;
    UINT64 length;
    assert(nt_LdrResFindResource(image, type, name, NULL, &data, &length, NULL, NULL, 0x10) == NT_STATUS_SUCCESS);
    assert(length >= 0x5c && !memcmp((const UINT8 *)data + 6, version_name, sizeof(version_name)));
    void *same;
    UINT64 same_length;
    assert(nt_LdrResFindResource(image, type, name, (const NT_WCHAR *)0x0409, &same, &same_length,
                                NULL, NULL, 0) == NT_STATUS_SUCCESS && same == data && same_length == length);
    kernel_view = true;
    assert(nt_LdrResFindResource(image, type, name, NULL, &same, &same_length,
                                NULL, NULL, 0x10) == NT_STATUS_SUCCESS && same == data && same_length == length);
    kernel_view = false;
    inaccessible_page = (uintptr_t)data & ~(uintptr_t)0xfff;
    assert(nt_LdrResFindResource(image, type, name, NULL, &same, &same_length, NULL, NULL, 0) ==
           STATUS_INVALID_IMAGE_FORMAT && !same && !same_length);
    inaccessible_page = 0;
    assert(nt_LdrResFindResource(image, type, name, (const NT_WCHAR *)0x0411, &same, &same_length,
                                NULL, NULL, 0) == STATUS_RESOURCE_LANG_NOT_FOUND);
    assert(nt_LdrResFindResource(image, type, (const NT_WCHAR *)0xffff, NULL, &same, &same_length,
                                NULL, NULL, 0) == STATUS_RESOURCE_NAME_NOT_FOUND);
    assert(nt_LdrResFindResource(image, (const NT_WCHAR *)0xffff, name, NULL, &same, &same_length,
                                NULL, NULL, 0) == STATUS_RESOURCE_TYPE_NOT_FOUND);
    if (strstr(path, "dxgkrnl.sys")) {
        const NT_WCHAR mui[] = {'m','u','i',0};
        assert(nt_LdrResFindResource(image, mui, name, NULL, &same, &same_length, NULL, NULL, 0x10) ==
               NT_STATUS_SUCCESS && same_length == 232);
    }
    IMAGE_DOS_HEADER *dos = (void *)image;
    IMAGE_NT_HEADERS64 *nt = (void *)(image + dos->e_lfanew);
    nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE].Size = 17;
    assert(nt_LdrResFindResource(image, type, name, NULL, &same, &same_length, NULL, NULL, 0) ==
           STATUS_INVALID_IMAGE_FORMAT);
    free(image);
}

int main(int argc, char **argv)
{
    assert(argc >= 2);
    for (int i = 1; i < argc; i++) check(argv[i]);
    return 0;
}
