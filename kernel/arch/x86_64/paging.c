/*
 * paging.c — kernel virtual memory / page table management
 *
 * At this point the bootloader has given us:
 *   - A PML4 whose physical address is in CR3
 *   - Identity mapping for the first 4 GiB
 *   - A 64 GiB physmap at PHYSMAP_BASE
 *   - The kernel image mapped at KERNEL_VIRT_BASE
 *
 * We take ownership, enable NX, and provide the mapping API.
 * The PMM is the source of physical pages for new page table entries.
 */

#include "paging.h"
#include "cpu.h"
#include "../../mm/pmm.h"
#include "../../ke/printf.h"
#include "../../ke/smp.h"
#include "../../ke/spinlock.h"
#include "../../include/types.h"

#define PAGE_1GB (1024UL * 1024 * 1024)
#define PTE_PAT_LARGE (UINT64_C(1) << 12)

/* Current kernel PML4 (virtual address, via physmap) */
static pte_t *kernel_pml4;
static KSpinLock g_direct_map_lock = KSPINLOCK_INIT;
static bool g_pat;

/* Set after CR4.SMAP is enabled; assembly uses this to guard STAC/CLAC on
 * processors that do not implement the feature. */
UINT8 g_smap_on;

/* -----------------------------------------------------------------------
 * Internal helpers
 * ----------------------------------------------------------------------- */

/* Convert a physical PTE address to a virtual pointer via physmap */
static pte_t *pte_phys_to_virt(uintptr_t phys)
{
    return (pte_t *)(PHYSMAP_BASE + phys);
}

/* Allocate a zeroed page table page from the PMM */
static pte_t *alloc_table(void)
{
    uintptr_t pa = pmm_alloc_page();
    if (!pa) return NULL;
    pte_t *t = pte_phys_to_virt(pa);
    __builtin_memset(t, 0, PAGE_SIZE);
    return t;
}

/* Physical address of a page table from its virtual address */
static uintptr_t table_phys(pte_t *t)
{
    return (uintptr_t)t - PHYSMAP_BASE;
}

/* Get (or create) the next-level page table pointer from a PTE entry. */
static pte_t *get_or_create_table(pte_t *parent, int idx, bool create)
{
    pte_t entry = parent[idx];
    if (entry & PTE_PRESENT) {
        /* If the existing entry is a huge page, we can't descend into it */
        if (entry & PTE_HUGE) return NULL;
        return pte_phys_to_virt(entry & PTE_ADDR_MASK);
    }
    if (!create) return NULL;

    pte_t *child = alloc_table();
    if (!child) return NULL;

    parent[idx] = table_phys(child) | PTE_PRESENT | PTE_WRITE;
    return child;
}

/* Convert MapFlags to PTE flags */
static uint64_t map_flags_to_pte(MapFlags mf)
{
    uint64_t pte = PTE_PRESENT;
    if (mf & MAP_WRITABLE)  pte |= PTE_WRITE;
    if (mf & MAP_USER)      pte |= PTE_USER;
    if (mf & MAP_NO_CACHE)  pte |= PTE_CD;
    if (mf & MAP_NO_EXEC)   pte |= PTE_NX;
    if (mf & MAP_GLOBAL)    pte |= PTE_GLOBAL;
    if (mf & MAP_WRITE_COMBINE) pte |= PTE_PAT_4K;
    return pte;
}

/* -----------------------------------------------------------------------
 * Map a single 4 KiB page
 * ----------------------------------------------------------------------- */
static NTSTATUS map_page_4k(uintptr_t va, uintptr_t pa, MapFlags flags)
{
    pte_t *pdpt = get_or_create_table(kernel_pml4, PML4_IDX(va), true);
    if (!pdpt) return STATUS_NO_MEMORY;

    pte_t *pd = get_or_create_table(pdpt, PDPT_IDX(va), true);
    if (!pd) return STATUS_NO_MEMORY;

    pte_t *pt = get_or_create_table(pd, PD_IDX(va), true);
    if (!pt) return STATUS_NO_MEMORY;

    pt[PT_IDX(va)] = (pa & PTE_ADDR_MASK) | map_flags_to_pte(flags);
    invlpg(va);
    return STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * Map a single 2 MiB huge page
 * ----------------------------------------------------------------------- */
static NTSTATUS map_page_2mb(uintptr_t va, uintptr_t pa, MapFlags flags)
{
    if (flags & MAP_WRITE_COMBINE) return STATUS_INVALID_PARAMETER;
    pte_t *pdpt = get_or_create_table(kernel_pml4, PML4_IDX(va), true);
    if (!pdpt) return STATUS_NO_MEMORY;

    pte_t *pd = get_or_create_table(pdpt, PDPT_IDX(va), true);
    if (!pd) return STATUS_NO_MEMORY;

    pd[PD_IDX(va)] = (pa & ~(HUGE_PAGE_SIZE - 1)) | map_flags_to_pte(flags) | PTE_HUGE;
    invlpg(va);
    return STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * paging_map — public API
 * ----------------------------------------------------------------------- */
NTSTATUS paging_map(uintptr_t va, uintptr_t pa, size_t size, MapFlags flags)
{
    bool use_huge = !!(flags & MAP_HUGE);
    size_t page_size = use_huge ? HUGE_PAGE_SIZE : PAGE_SIZE;

    /* Align inputs */
    uintptr_t va_aligned = ALIGN_DOWN(va, page_size);
    uintptr_t pa_aligned = ALIGN_DOWN(pa, page_size);
    size_t    aligned_sz = ALIGN_UP(va + size, page_size) - va_aligned;

    for (size_t offset = 0; offset < aligned_sz; offset += page_size) {
        NTSTATUS s;
        if (use_huge) {
            s = map_page_2mb(va_aligned + offset, pa_aligned + offset, flags);
        } else {
            s = map_page_4k(va_aligned + offset, pa_aligned + offset, flags);
        }
        if (!NT_SUCCESS(s)) return s;
    }
    return STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * paging_prepare
 * ----------------------------------------------------------------------- */
NTSTATUS paging_prepare(uintptr_t va, size_t size)
{
    for (uintptr_t cur = ALIGN_DOWN(va, PAGE_1GB); cur < va + size; cur += PAGE_1GB) {
        pte_t *pdpt = get_or_create_table(kernel_pml4, PML4_IDX(cur), true);
        if (!pdpt || !get_or_create_table(pdpt, PDPT_IDX(cur), true)) return STATUS_NO_MEMORY;
    }
    return STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * paging_unmap
 * ----------------------------------------------------------------------- */
void paging_unmap(uintptr_t va, size_t size)
{
    size_t aligned_sz = ALIGN_UP(va + size, PAGE_SIZE) - ALIGN_DOWN(va, PAGE_SIZE);
    uintptr_t va_cur  = ALIGN_DOWN(va, PAGE_SIZE);

    for (size_t offset = 0; offset < aligned_sz; offset += PAGE_SIZE) {
        uintptr_t cur = va_cur + offset;

        pte_t *pdpt = get_or_create_table(kernel_pml4, PML4_IDX(cur), false);
        if (!pdpt) { cur += PAGE_SIZE; continue; }

        pte_t *pd = get_or_create_table(pdpt, PDPT_IDX(cur), false);
        if (!pd) { cur += PAGE_SIZE; continue; }

        pte_t *pt = get_or_create_table(pd, PD_IDX(cur), false);
        if (!pt) { cur += PAGE_SIZE; continue; }

        pt[PT_IDX(cur)] = 0;
        invlpg(cur);
    }
}

/* -----------------------------------------------------------------------
 * paging_virt_to_phys
 * ----------------------------------------------------------------------- */
uintptr_t paging_virt_to_phys(uintptr_t va)
{
    pte_t *pdpt = get_or_create_table(kernel_pml4, PML4_IDX(va), false);
    if (!pdpt) return 0;

    pte_t pdpt_e = pdpt[PDPT_IDX(va)];
    if (!(pdpt_e & PTE_PRESENT)) return 0;
    if (pdpt_e & PTE_HUGE)  /* 1 GiB page */
        return (pdpt_e & PTE_ADDR_MASK) + (va & (PAGE_1GB - 1));

    pte_t *pd = pte_phys_to_virt(pdpt_e & PTE_ADDR_MASK);
    pte_t pd_e = pd[PD_IDX(va)];
    if (!(pd_e & PTE_PRESENT)) return 0;
    if (pd_e & PTE_HUGE)  /* 2 MiB page */
        return (pd_e & PTE_ADDR_MASK) + (va & (HUGE_PAGE_SIZE - 1));

    pte_t *pt = pte_phys_to_virt(pd_e & PTE_ADDR_MASK);
    pte_t pt_e = pt[PT_IDX(va)];
    if (!(pt_e & PTE_PRESENT)) return 0;
    return (pt_e & PTE_ADDR_MASK) + (va & (PAGE_SIZE - 1));
}

/* -----------------------------------------------------------------------
 * paging_init
 * ----------------------------------------------------------------------- */
void paging_init_cpu_pat(void)
{
    if (!(cpuid(1, 0).edx & (1u << 16))) return;
    /* Entry 4 is unused by our bootstrap tables. Leave entries 0–3,
     * including the firmware's WB and UC types, intact. */
    const uint64_t mask = UINT64_C(0xff) << 32;
    uint64_t pat = rdmsr(MSR_IA32_PAT);
    uint64_t new_pat = (pat & ~mask) | (UINT64_C(1) << 32);   /* WC */
    if (pat != new_pat) wrmsr(MSR_IA32_PAT, new_pat);
}

/* Preserve the entire old mapping while splitting. The large-page PAT
 * bit moves to bit 7 only on the final split. g_direct_map_lock held. */
static bool split_direct_leaf(pte_t *entry, size_t size, size_t child_size)
{
    pte_t old = *entry;
    if (!(old & PTE_PRESENT)) return false;
    if (!(old & PTE_HUGE)) return true;
    pte_t *child = alloc_table();
    if (!child) return false;
    uintptr_t base = old & PTE_ADDR_MASK & ~(size - 1);
    pte_t flags = (old & ~PTE_ADDR_MASK) | (old & PTE_PAT_LARGE);
    if (child_size == PAGE_SIZE)
        flags = (flags & ~(PTE_HUGE | PTE_PAT_LARGE)) | (old & PTE_PAT_LARGE ? PTE_PAT_4K : 0);
    for (size_t i = 0; i < 512; i++) child[i] = (base + i * child_size) | flags;
    __atomic_store_n(entry, table_phys(child) | PTE_PRESENT | PTE_WRITE, __ATOMIC_RELEASE);
    return true;
}

static pte_t *direct_leaf_4k(uintptr_t va, bool split)
{
    pte_t *pdpt = get_or_create_table(kernel_pml4, PML4_IDX(va), false);
    if (!pdpt) return NULL;
    if (split && !split_direct_leaf(&pdpt[PDPT_IDX(va)], PAGE_1GB, HUGE_PAGE_SIZE)) return NULL;
    pte_t *pd = get_or_create_table(pdpt, PDPT_IDX(va), false);
    if (!pd) return NULL;
    if (split && !split_direct_leaf(&pd[PD_IDX(va)], HUGE_PAGE_SIZE, PAGE_SIZE)) return NULL;
    pte_t *pt = get_or_create_table(pd, PD_IDX(va), false);
    return pt ? &pt[PT_IDX(va)] : NULL;
}

bool paging_frame_is_wc(PADDR frame)
{
    if (!g_pat || frame >= PHYSMAP_SIZE) return false;
    const pte_t *leaf = direct_leaf_4k(PHYSMAP_BASE + frame, false);
    return leaf && (*leaf & (PTE_PRESENT | PTE_PAT_4K | PTE_CD | PTE_WT)) == (PTE_PRESENT | PTE_PAT_4K);
}

bool paging_set_frames_wc(const PADDR *frames, size_t count, bool enable)
{
    if (!g_pat) return false;
    IrqState s = spin_lock_irqsave(&g_direct_map_lock);
    for (size_t i = 0; i < count; i++) {
        PADDR frame = frames[i];
        if (frame >= PHYSMAP_SIZE || !IS_ALIGNED(frame, PAGE_SIZE)) goto failed;
        pte_t *identity = direct_leaf_4k(frame, enable);
        pte_t *direct = direct_leaf_4k(PHYSMAP_BASE + frame, enable);
        const pte_t mask = PTE_ADDR_MASK | PTE_PRESENT | PTE_PAT_4K | PTE_CD | PTE_WT;
        pte_t expected = frame | PTE_PRESENT | (enable ? 0 : PTE_PAT_4K);
        if (!identity || !direct || (*identity & mask) != expected || (*direct & mask) != expected)
            goto failed;
    }

    /* Until the caller publishes the frames (or after all views are gone),
     * nobody can access them. Change both inherited aliases together. */
    for (size_t i = 0; i < count; i++) {
        pte_t *identity = direct_leaf_4k(frames[i], false);
        pte_t *direct = direct_leaf_4k(PHYSMAP_BASE + frames[i], false);
        pte_t bits = enable ? PTE_PAT_4K : 0;
        *identity = (*identity & ~PTE_PAT_4K) | bits;
        *direct = (*direct & ~PTE_PAT_4K) | bits;
    }
    spin_unlock_irqrestore(&g_direct_map_lock, s);
    smp_tlb_flush(0);
    write_cr3(read_cr3());       /* inherited aliases are nonglobal */
    smp_invalidate_caches();      /* evict WB lines or drain WC stores before reuse */
    return true;

failed:
    /* A completed split is equivalent to the original mapping. */
    spin_unlock_irqrestore(&g_direct_map_lock, s);
    return false;
}

void paging_init(void)
{
    /* Take ownership of the bootloader's PML4 via the physmap */
    uintptr_t cr3_phys = read_cr3() & PTE_ADDR_MASK;
    kernel_pml4 = pte_phys_to_virt(cr3_phys);
    g_pat = (cpuid(1, 0).edx & (1u << 16)) != 0;
    paging_init_cpu_pat();

    kprintf("[PAGING] Kernel PML4 at phys=0x%lx, virt=%p\n",
            cr3_phys, (void *)kernel_pml4);

    /* Enable NX (No-Execute) via EFER.NXE */
    uint64_t efer = rdmsr(MSR_IA32_EFER);
    if (!(efer & EFER_NXE)) {
        wrmsr(MSR_IA32_EFER, efer | EFER_NXE);
        kprintf("[PAGING] NX enabled (EFER.NXE set)\n");
    } else {
        kprintf("[PAGING] NX already enabled\n");
    }

    /* Mark the kernel image's pages global (the bootloader maps it with
     * 4 KiB pages; its mappings never change, and every process's PML4
     * shares them).  Done before CR4.PGE goes on, which flushes the TLB. */
    extern char __text_start[], __kernel_end[];
    size_t global = 0;
    for (uintptr_t va = (uintptr_t)__text_start; va < (uintptr_t)__kernel_end; va += PAGE_SIZE) {
        pte_t *pdpt = get_or_create_table(kernel_pml4, PML4_IDX(va), false);
        pte_t *pd   = pdpt ? get_or_create_table(pdpt, PDPT_IDX(va), false) : NULL;
        pte_t *pt   = pd   ? get_or_create_table(pd, PD_IDX(va), false)     : NULL;
        if (pt && (pt[PT_IDX(va)] & PTE_PRESENT)) {
            pt[PT_IDX(va)] |= PTE_GLOBAL;
            global++;
        }
    }

    /* Enable CR4.PGE (Page Global Enable) — kernel pages with PTE_GLOBAL
     * won't be flushed from TLB on CR3 switches (user context switches). */
    uint64_t cr4 = read_cr4();
    write_cr4(cr4 | CR4_PGE);
    kprintf("[PAGING] CR4.PGE enabled, %lu kernel image pages global\n", (unsigned long)global);

    /* SMEP: the kernel never runs code from a user page, so a jump to one
     * faults instead of running whatever a program put there.  The APs copy
     * CPU 0's CR4 and resume from sleep restores it, so they get it too. */
    if (cpuid(0, 0).eax >= 7 && (cpuid(7, 0).ebx & (1u << 7))) {
        write_cr4(read_cr4() | CR4_SMEP);
        kprintf("[PAGING] SMEP enabled\n");
    } else {
        kprintf("[PAGING] SMEP not supported by this CPU\n");
    }

    /* User memory is allowed only inside the user-copy helpers.  Until the
     * remaining direct kernel accesses are migrated, page-fault handling
     * diagnoses and retries those accesses; user-copy code uses STAC/CLAC. */
    if (cpuid(0, 0).eax >= 7 && (cpuid(7, 0).ebx & (1u << 20))) {
        g_smap_on = 1;
        write_cr4(read_cr4() | CR4_SMAP);
        kprintf("[PAGING] SMAP enabled (stray accesses reported)\n");
    } else {
        kprintf("[PAGING] SMAP not supported by this CPU\n");
    }

    kprintf("[PAGING] Virtual memory initialized\n");
}

/* -----------------------------------------------------------------------
 * paging_get_kernel_cr3
 * ----------------------------------------------------------------------- */
uintptr_t paging_get_kernel_cr3(void)
{
    return table_phys(kernel_pml4);
}

/* -----------------------------------------------------------------------
 * paging_clone_user_mappings
 *
 * Copies PML4 entries 0–255 (user lower half) from the kernel's PML4 into
 * the target process PML4.  The entries are shared at the PML4 level; they
 * point to the same PDPT pages as the kernel PML4.  This gives the process
 * a snapshot of all user-space mappings that were installed via paging_map().
 * ----------------------------------------------------------------------- */
void paging_clone_user_mappings(uintptr_t pt_phys)
{
    if (!pt_phys) return;
    pte_t *new_pml4 = pte_phys_to_virt(pt_phys);
    for (int i = 0; i < 256; i++)
        new_pml4[i] = kernel_pml4[i];
}

/* -----------------------------------------------------------------------
 * paging_create_process_pt
 *
 * Allocates a new PML4 and copies the upper-half kernel entries
 * (PML4 indices 256-511) so the new address space shares all kernel
 * mappings while having its own user-mode lower half (indices 0-255).
 * ----------------------------------------------------------------------- */
uintptr_t paging_create_process_pt(void)
{
    pte_t *new_pml4 = alloc_table();
    if (!new_pml4) return 0;

    /* Copy kernel upper-half entries (canonical hole is 128-255, kernel is 256+) */
    for (int i = 256; i < 512; i++)
        new_pml4[i] = kernel_pml4[i];

    return table_phys(new_pml4);
}

/* -----------------------------------------------------------------------
 * paging_map_in_pt
 *
 * Like map_page_4k but operates on an arbitrary PML4 (identified by
 * its physical address) rather than the kernel's PML4.
 * ----------------------------------------------------------------------- */
NTSTATUS paging_map_in_pt(uintptr_t pt_phys, uintptr_t va,
                            uintptr_t pa, MapFlags flags)
{
    pte_t *pml4 = pte_phys_to_virt(pt_phys);

    pte_t *pdpt = get_or_create_table(pml4,  PML4_IDX(va), true);
    if (!pdpt) return STATUS_NO_MEMORY;

    pte_t *pd   = get_or_create_table(pdpt,  PDPT_IDX(va), true);
    if (!pd)   return STATUS_NO_MEMORY;

    pte_t *pt   = get_or_create_table(pd,    PD_IDX(va),   true);
    if (!pt)   return STATUS_NO_MEMORY;

    pt[PT_IDX(va)] = (pa & PTE_ADDR_MASK) | map_flags_to_pte(flags);
    /* No invlpg — we're writing into a process PT that isn't loaded */
    return STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * paging_destroy_process_pt
 *
 * Recursively frees all page-table pages that cover the user-mode VA range
 * (PML4 indices 0-255, VA < 0x800000000000).
 * The PML4 itself is also freed.
 * Does NOT free the mapped physical data pages.
 * ----------------------------------------------------------------------- */
void paging_destroy_process_pt(uintptr_t pt_phys)
{
    if (!pt_phys) return;
    pte_t *pml4 = pte_phys_to_virt(pt_phys);

    for (int i = 0; i < 256; i++) {
        if (!(pml4[i] & PTE_PRESENT)) continue;
        pte_t *pdpt = pte_phys_to_virt(pml4[i] & PTE_ADDR_MASK);

        for (int j = 0; j < 512; j++) {
            if (!(pdpt[j] & PTE_PRESENT) || (pdpt[j] & PTE_HUGE)) continue;
            pte_t *pd = pte_phys_to_virt(pdpt[j] & PTE_ADDR_MASK);

            for (int k = 0; k < 512; k++) {
                if (!(pd[k] & PTE_PRESENT) || (pd[k] & PTE_HUGE)) continue;
                pmm_free_page(pd[k] & PTE_ADDR_MASK);  /* free PT page */
            }
            pmm_free_page(pdpt[j] & PTE_ADDR_MASK);   /* free PD page */
        }
        pmm_free_page(pml4[i] & PTE_ADDR_MASK);       /* free PDPT page */
    }
    pmm_free_page(pt_phys);                            /* free PML4 page */
}
