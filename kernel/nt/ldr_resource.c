/* Bounded resource lookup in a mapped PE32+ image (RVA layout). */
#include "nt.h"
#include "../ke/smp.h"
#include "../ldr/ldr.h"
#include "../lib/string.h"
#include "../um/um_internal.h"

#define STATUS_RESOURCE_DATA_NOT_FOUND ((NT_STATUS)0xc0000089)
#define STATUS_RESOURCE_TYPE_NOT_FOUND ((NT_STATUS)0xc000008a)
#define STATUS_RESOURCE_NAME_NOT_FOUND ((NT_STATUS)0xc000008b)
#define STATUS_RESOURCE_LANG_NOT_FOUND ((NT_STATUS)0xc0000204)
#define STATUS_INVALID_DEVICE_STATE ((NT_STATUS)0xc0000184)
#define LDR_RES_MODE_A_SEARCH 0x100u
#define LDR_RES_OPTIMIZE_SMALL_A 0x8u
#define LDR_RES_OPTIMIZE_SMALL_B 0x10u
#define PE_RESOURCE_TAG 0x80000000u

typedef struct {
    UINT32 characteristics, timestamp;
    UINT16 major, minor, names, ids;
} PeResourceDirectory;

typedef struct { UINT32 name, child; } PeResourceEntry;
typedef struct { UINT32 rva, length, code_page, reserved; } PeResourceData;

typedef struct {
    uintptr_t base;
    UINT64 size;
    UmProcess *process;
    IMAGE_DATA_DIRECTORY directory;
} PeResourceView;

_Static_assert(sizeof(PeResourceDirectory) == 16, "PE resource directory");
_Static_assert(sizeof(PeResourceEntry) == 8, "PE resource directory entry");
_Static_assert(sizeof(PeResourceData) == 16, "PE resource data entry");

NT_API UINT8 nt_KeGetCurrentIrql(void);
NT_API UINT8 nt_MmIsAddressValid(void *address);
NT_API NT_STATUS nt_RtlUpcaseUnicodeString(NT_UNICODE_STRING *, const NT_UNICODE_STRING *, UINT8);

static bool memory_present(uintptr_t address, UINT64 size)
{
    if (!size) return true;
    if (size - 1 > UINTPTR_MAX - address) return false;
    uintptr_t last = address + size - 1;
    if (address < PHYSMAP_BASE && last >= UINT64_C(0x0000800000000000)) return false;
    if (!nt_MmIsAddressValid((void *)address)) return false;
    for (uintptr_t page = address & ~(uintptr_t)0xfff; page < (last & ~(uintptr_t)0xfff);) {
        page += 0x1000;
        if (!nt_MmIsAddressValid((void *)page)) return false;
    }
    return true;
}

static bool key_read(const PeResourceView *view, uintptr_t address, NT_WCHAR *ch)
{
    if (address < PHYSMAP_BASE)
        return view->process && address < USER_ADDRESS_MAX &&
               um_read(view->process, address, ch, sizeof(*ch));
    if (!memory_present(address, sizeof(*ch))) return false;
    memcpy(ch, (const void *)address, sizeof(*ch));
    return true;
}

static bool image_read(const PeResourceView *view, UINT64 offset, void *target, UINT64 length)
{
    if (offset > view->size || length > view->size - offset) return false;
    uintptr_t address = view->base + offset;
    if (view->process) return um_read(view->process, address, target, length);
    if (!memory_present(address, length)) return false;
    memcpy(target, (const void *)address, length);
    return true;
}

static bool resource_read(const PeResourceView *view, UINT32 offset, void *target, UINT32 length)
{
    return offset <= view->directory.Size && length <= view->directory.Size - offset &&
           image_read(view, (UINT64)view->directory.VirtualAddress + offset, target, length);
}

static NT_STATUS pe_resource_directory(PeResourceView *view)
{
    IMAGE_DOS_HEADER dos;
    if (!image_read(view, 0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        dos.e_lfanew < (INT32)sizeof(dos))
        return STATUS_INVALID_IMAGE_FORMAT;
    UINT32 pe = (UINT32)dos.e_lfanew;
    IMAGE_NT_HEADERS64 nt;
    const UINT32 optional = __builtin_offsetof(IMAGE_NT_HEADERS64, OptionalHeader);
    const UINT32 directory = __builtin_offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory);
    if (!image_read(view, pe, &nt, optional) || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || nt.FileHeader.SizeOfOptionalHeader < directory ||
        !image_read(view, (UINT64)pe + optional, &nt.OptionalHeader, directory) ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.OptionalHeader.SizeOfImage > view->size || nt.OptionalHeader.SizeOfHeaders > nt.OptionalHeader.SizeOfImage ||
        (UINT64)pe + optional + nt.FileHeader.SizeOfOptionalHeader > nt.OptionalHeader.SizeOfHeaders)
        return STATUS_INVALID_IMAGE_FORMAT;
    if (nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_RESOURCE)
        return STATUS_RESOURCE_DATA_NOT_FOUND;
    UINT32 entry = directory + IMAGE_DIRECTORY_ENTRY_RESOURCE * sizeof(IMAGE_DATA_DIRECTORY);
    if (nt.FileHeader.SizeOfOptionalHeader < entry + sizeof(view->directory) ||
        !image_read(view, (UINT64)pe + optional + entry, &view->directory, sizeof(view->directory)))
        return STATUS_INVALID_IMAGE_FORMAT;
    view->size = nt.OptionalHeader.SizeOfImage;
    if (!view->directory.VirtualAddress || !view->directory.Size)
        return STATUS_RESOURCE_DATA_NOT_FOUND;
    if (view->directory.VirtualAddress >= view->size ||
        view->directory.Size > view->size - view->directory.VirtualAddress)
        return STATUS_INVALID_IMAGE_FORMAT;
    return NT_STATUS_SUCCESS;
}

/* Numeric keys are MAKEINTRESOURCE(WORD). Counted PE strings are matched
 * against the caller's NUL-terminated UTF-16 names. */
static NT_STATUS resource_name_matches(const PeResourceView *view, UINT32 offset,
                                        const NT_WCHAR *name, bool *match)
{
    UINT16 count;
    *match = false;
    if (!resource_read(view, offset, &count, sizeof(count)) ||
        (UINT32)count * sizeof(*name) > view->directory.Size - offset - sizeof(count))
        return STATUS_INVALID_IMAGE_FORMAT;
    offset += sizeof(count);
    for (UINT32 at = 0; at < count;) {
        NT_WCHAR image_text[32], key_text[32];
        UINT16 chars = count - at <= 32 ? count - at : 32;
        UINT16 bytes = chars * sizeof(*name);
        if (!resource_read(view, offset + at * sizeof(*name), image_text, bytes))
            return STATUS_INVALID_IMAGE_FORMAT;
        for (UINT16 i = 0; i < chars; i++) {
            uintptr_t address = (uintptr_t)name + (at + i) * sizeof(*name);
            if (address < (uintptr_t)name || !key_read(view, address, &key_text[i]))
                return NT_STATUS_ACCESS_VIOLATION;
            if (!key_text[i]) return NT_STATUS_SUCCESS;
        }
        NT_UNICODE_STRING left = {bytes, bytes, image_text}, right = {bytes, bytes, key_text};
        if (nt_RtlUpcaseUnicodeString(&left, &left, 0) != NT_STATUS_SUCCESS ||
            nt_RtlUpcaseUnicodeString(&right, &right, 0) != NT_STATUS_SUCCESS)
            return STATUS_INVALID_IMAGE_FORMAT;
        if (memcmp(image_text, key_text, bytes)) return NT_STATUS_SUCCESS;
        at += chars;
    }
    uintptr_t end = (uintptr_t)name + (UINT32)count * sizeof(*name);
    NT_WCHAR terminator;
    if (end < (uintptr_t)name || !key_read(view, end, &terminator))
        return NT_STATUS_ACCESS_VIOLATION;
    *match = !terminator;
    return NT_STATUS_SUCCESS;
}

static NT_STATUS find_child(const PeResourceView *view, UINT32 offset, uintptr_t key,
                            bool any, bool directory, NT_STATUS absent, UINT32 *child)
{
    PeResourceDirectory dir;
    PeResourceEntry entry;
    if (!resource_read(view, offset, &dir, sizeof(dir))) return STATUS_INVALID_IMAGE_FORMAT;
    UINT32 first = offset + sizeof(dir);
    UINT32 total = (UINT32)dir.names + dir.ids;
    if (total > (view->directory.Size - first) / sizeof(entry)) return STATUS_INVALID_IMAGE_FORMAT;
    bool named = key > UINT16_MAX;
    UINT32 begin = any || named ? 0 : dir.names;
    UINT32 end = any || !named ? total : dir.names;
    for (UINT32 i = begin; i < end; i++) {
        if (!resource_read(view, first + i * sizeof(entry), &entry, sizeof(entry)))
            return STATUS_INVALID_IMAGE_FORMAT;
        bool is_named = (entry.name & PE_RESOURCE_TAG) != 0;
        if (is_named != (i < dir.names) || (!is_named && entry.name > UINT16_MAX))
            return STATUS_INVALID_IMAGE_FORMAT;
        bool match = any || (!named && entry.name == key);
        if (!any && named) {
            NT_STATUS status = resource_name_matches(view, entry.name & ~PE_RESOURCE_TAG,
                                                    (const NT_WCHAR *)key, &match);
            if (status != NT_STATUS_SUCCESS) return status;
        }
        if (!match) continue;
        if (((entry.child & PE_RESOURCE_TAG) != 0) != directory)
            return STATUS_INVALID_IMAGE_FORMAT;
        *child = entry.child & ~PE_RESOURCE_TAG;
        return NT_STATUS_SUCCESS;
    }
    return absent;
}

static NT_STATUS find_language(const PeResourceView *view, UINT32 offset, uintptr_t language,
                               UINT32 *child)
{
    NT_STATUS missing = STATUS_RESOURCE_LANG_NOT_FOUND;
    NT_STATUS status = find_child(view, offset, language, false, false, missing, child);
    if (status != missing || language > UINT16_MAX) return status;
    UINT16 neutral = language & 0x3ffu;                    /* primary language, SUBLANG_NEUTRAL */
    if (neutral && neutral != language) {
        status = find_child(view, offset, neutral, false, false, missing, child);
        if (status != missing) return status;
    }
    if (language) return find_child(view, offset, 0, false, false, missing, child);
    status = find_child(view, offset, 0x0409u, false, false, missing, child);
    if (status != missing) return status;
    return find_child(view, offset, 0, true, false, missing, child);
}

static NT_STATUS lookup(PeResourceView *view, uintptr_t type, uintptr_t name, uintptr_t language,
                        void **resource, UINT64 *length)
{
    NT_STATUS status = pe_resource_directory(view);
    UINT32 type_dir, name_dir, data_entry;
    if (status == NT_STATUS_SUCCESS)
        status = find_child(view, 0, type, false, true, STATUS_RESOURCE_TYPE_NOT_FOUND, &type_dir);
    if (status == NT_STATUS_SUCCESS)
        status = find_child(view, type_dir, name, false, true, STATUS_RESOURCE_NAME_NOT_FOUND, &name_dir);
    if (status == NT_STATUS_SUCCESS)
        status = find_language(view, name_dir, language, &data_entry);
    if (status != NT_STATUS_SUCCESS) return status;
    PeResourceData data;
    if (!resource_read(view, data_entry, &data, sizeof(data)) ||
        !data.rva || data.rva >= view->size || data.length > view->size - data.rva ||
        !memory_present(view->base + data.rva, data.length))
        return STATUS_INVALID_IMAGE_FORMAT;
    if (resource) *resource = (void *)(view->base + data.rva);
    if (length) *length = data.length;
    return NT_STATUS_SUCCESS;
}

NT_API NT_STATUS nt_LdrResFindResource(void *module, const NT_WCHAR *type, const NT_WCHAR *name,
                                     const NT_WCHAR *language, void **resource, UINT64 *length,
                                     void *culture, UINT32 *culture_length, UINT32 flags)
{
    if (resource) *resource = NULL;
    if (length) *length = 0;
    if (!module) return NT_STATUS_INVALID_PARAMETER;
    if ((uintptr_t)module & 3u || culture || culture_length ||
        (flags & ~(LDR_RES_MODE_A_SEARCH | LDR_RES_OPTIMIZE_SMALL_A | LDR_RES_OPTIMIZE_SMALL_B)))
        return NT_STATUS_NOT_SUPPORTED;
    if ((flags & (LDR_RES_OPTIMIZE_SMALL_A | LDR_RES_OPTIMIZE_SMALL_B)) ==
        (LDR_RES_OPTIMIZE_SMALL_A | LDR_RES_OPTIMIZE_SMALL_B))
        return NT_STATUS_INVALID_PARAMETER;
    if (nt_KeGetCurrentIrql()) return STATUS_INVALID_DEVICE_STATE;

    PeResourceView view = {.base = (uintptr_t)module};
    NT_STATUS status = STATUS_INVALID_IMAGE_FORMAT;
    size_t kernel_view_size;
    if (UmKernelImageViewRange(module, &kernel_view_size)) {
        /* The caller owns the view and must keep it mapped while using
         * the returned resource pointer, just as for a loaded module. */
        view.size = kernel_view_size;
        status = lookup(&view, (uintptr_t)type, (uintptr_t)name, (uintptr_t)language, resource, length);
    } else if (view.base >= PHYSMAP_BASE) {
        bkl_acquire();
        const NtDriver *driver = NtDrvByAddress(view.base);
        if (driver && driver->base == view.base) {
            view.size = driver->size;
            status = lookup(&view, (uintptr_t)type, (uintptr_t)name, (uintptr_t)language, resource, length);
        }
        bkl_release();
    } else if (view.base < USER_ADDRESS_MAX && (view.process = UmCurrent())) {
        um_lock_shared(&view.process->lock);
        const UmRegion *region = um_region_find(view.process, view.base);
        if (region && region->base == view.base && region->section) view.size = region->size;
        for (int i = 0; !view.size && i < view.process->nmodules; i++) {
            const UmModule *image = &view.process->modules[i];
            if (image->base == view.base) view.size = image->size;
        }
        if (view.size && view.size <= USER_ADDRESS_MAX - view.base)
            status = lookup(&view, (uintptr_t)type, (uintptr_t)name, (uintptr_t)language, resource, length);
        um_unlock_shared(&view.process->lock);
    }
    return status;
}
