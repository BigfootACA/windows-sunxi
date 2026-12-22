/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pvr_mmu.h"

static void ZeroBytes(void *ptr, size_t n)
{
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static bool AddrValid4k(uint64_t addr)
{
    return (addr & 0xFFFULL) == 0ULL && addr < PVR_MMU_VA_MAX;
}

bool PvrMmuInit(PVR_MMU_CONTEXT *mmu, const PVR_MMU_ALLOCATOR *alloc)
{
    if (!mmu || !alloc || !alloc->alloc_page || !alloc->free_page ||
        !alloc->alloc_meta || !alloc->free_meta) {
        return false;
    }
    ZeroBytes(mmu, sizeof(*mmu));
    mmu->alloc = *alloc;

    if (!mmu->alloc.alloc_page(mmu->alloc.ctx, &mmu->pc_page) ||
        !mmu->pc_page.cpu_ptr || !AddrValid4k(mmu->pc_page.phys_addr)) {
        return false;
    }
    ZeroBytes(mmu->pc_page.cpu_ptr, PVR_MMU_PAGE_SIZE);
    if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &mmu->pc_page);
    mmu->initialized = true;
    return true;
}

void PvrMmuDestroy(PVR_MMU_CONTEXT *mmu)
{
    if (!mmu || !mmu->initialized) return;

    for (uint32_t pc = 0u; pc < PVR_MMU_PC_ENTRIES; ++pc) {
        PVR_MMU_PD_NODE *pd = mmu->pds[pc];
        if (!pd) continue;
        for (uint32_t pdi = 0u; pdi < PVR_MMU_PD_ENTRIES; ++pdi) {
            PVR_MMU_PT_NODE *pt = pd->pts[pdi];
            if (!pt) continue;
            mmu->alloc.free_page(mmu->alloc.ctx, &pt->page);
            mmu->alloc.free_meta(mmu->alloc.ctx, pt);
            pd->pts[pdi] = 0;
        }
        mmu->alloc.free_page(mmu->alloc.ctx, &pd->page);
        mmu->alloc.free_meta(mmu->alloc.ctx, pd);
        mmu->pds[pc] = 0;
    }
    mmu->alloc.free_page(mmu->alloc.ctx, &mmu->pc_page);
    ZeroBytes(mmu, sizeof(*mmu));
}

uint64_t PvrMmuPcPhysAddr(const PVR_MMU_CONTEXT *mmu)
{
    return (mmu && mmu->initialized) ? mmu->pc_page.phys_addr : 0ULL;
}

bool PvrMmuMapPage(PVR_MMU_CONTEXT *mmu, uint64_t gpu_va, uint64_t phys_addr, uint32_t flags)
{
    if (!mmu || !mmu->initialized || !AddrValid4k(gpu_va) || !AddrValid4k(phys_addr)) {
        return false;
    }

    const uint32_t pc_idx = (uint32_t)((gpu_va >> 30) & 0x3FFu);
    const uint32_t pd_idx = (uint32_t)((gpu_va >> 21) & 0x1FFu);
    const uint32_t pt_idx = (uint32_t)((gpu_va >> 12) & 0x1FFu);

    PVR_MMU_PD_NODE *pd = mmu->pds[pc_idx];
    if (!pd) {
        pd = (PVR_MMU_PD_NODE *)mmu->alloc.alloc_meta(mmu->alloc.ctx, sizeof(PVR_MMU_PD_NODE));
        if (!pd) return false;
        ZeroBytes(pd, sizeof(*pd));
        if (!mmu->alloc.alloc_page(mmu->alloc.ctx, &pd->page) ||
            !pd->page.cpu_ptr || !AddrValid4k(pd->page.phys_addr)) {
            mmu->alloc.free_meta(mmu->alloc.ctx, pd);
            return false;
        }
        ZeroBytes(pd->page.cpu_ptr, PVR_MMU_PAGE_SIZE);
        if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &pd->page);

        mmu->pds[pc_idx] = pd;
        ((uint32_t *)mmu->pc_page.cpu_ptr)[pc_idx] = PvrMmuEncodePce(pd->page.phys_addr);
        if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &mmu->pc_page);
    }

    PVR_MMU_PT_NODE *pt = pd->pts[pd_idx];
    if (!pt) {
        pt = (PVR_MMU_PT_NODE *)mmu->alloc.alloc_meta(mmu->alloc.ctx, sizeof(PVR_MMU_PT_NODE));
        if (!pt) return false;
        ZeroBytes(pt, sizeof(*pt));
        if (!mmu->alloc.alloc_page(mmu->alloc.ctx, &pt->page) ||
            !pt->page.cpu_ptr || !AddrValid4k(pt->page.phys_addr)) {
            mmu->alloc.free_meta(mmu->alloc.ctx, pt);
            return false;
        }
        ZeroBytes(pt->page.cpu_ptr, PVR_MMU_PAGE_SIZE);
        if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &pt->page);

        pd->pts[pd_idx] = pt;
        pd->ref_count++;
        ((uint64_t *)pd->page.cpu_ptr)[pd_idx] = PvrMmuEncodePde4k(pt->page.phys_addr);
        if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &pd->page);
    }

    uint64_t *ptes = (uint64_t *)pt->page.cpu_ptr;
    const bool was_valid = (ptes[pt_idx] & PVR_MMU_PTE_VALID) != 0ULL;
    ptes[pt_idx] = PvrMmuEncodePte4k(phys_addr, flags);
    if (!was_valid) {
        pt->ref_count++;
        mmu->mapped_pages++;
    }
    if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &pt->page);
    return true;
}

bool PvrMmuMapRange(
    PVR_MMU_CONTEXT *mmu,
    uint64_t gpu_va,
    const uint64_t *phys_pages,
    uint32_t page_count,
    uint32_t flags)
{
    if (!mmu || !mmu->initialized || !phys_pages || page_count == 0u) return false;
    if ((gpu_va & 0xFFFULL) != 0ULL) return false;
    if ((uint64_t)page_count * PVR_MMU_PAGE_SIZE > PVR_MMU_VA_MAX - gpu_va) return false;

    for (uint32_t i = 0u; i < page_count; ++i) {
        if (!PvrMmuMapPage(mmu, gpu_va + (uint64_t)i * PVR_MMU_PAGE_SIZE, phys_pages[i], flags)) {
            PvrMmuUnmapRange(mmu, gpu_va, i);
            return false;
        }
    }
    return true;
}

void PvrMmuUnmapRange(PVR_MMU_CONTEXT *mmu, uint64_t gpu_va, uint32_t page_count)
{
    if (!mmu || !mmu->initialized || page_count == 0u || (gpu_va & 0xFFFULL) != 0ULL || gpu_va >= PVR_MMU_VA_MAX) return;

    uint64_t i = 0ULL;
    while (i < (uint64_t)page_count) {
        const uint64_t va = gpu_va + i * PVR_MMU_PAGE_SIZE;
        if (va >= PVR_MMU_VA_MAX) break;

        const uint32_t pc_idx = (uint32_t)((va >> 30) & 0x3FFu);
        const uint32_t pd_idx = (uint32_t)((va >> 21) & 0x1FFu);
        const uint32_t pt_idx = (uint32_t)((va >> 12) & 0x1FFu);

        PVR_MMU_PD_NODE *pd = mmu->pds[pc_idx];
        if (!pd) {
            /* Skip directly to next 1 GiB PC boundary to prevent O(pages) DoS loops. */
            const uint64_t next_pc_va = ((uint64_t)(pc_idx + 1u)) << 30;
            const uint64_t skip = (next_pc_va - va) >> 12;
            i += (skip > 0ULL) ? skip : 1ULL;
            continue;
        }
        PVR_MMU_PT_NODE *pt = pd->pts[pd_idx];
        if (!pt) {
            /* Skip directly to next 2 MiB PD boundary. */
            const uint64_t next_pd_va = (((uint64_t)pc_idx << 30) + (((uint64_t)(pd_idx + 1u)) << 21));
            const uint64_t skip = (next_pd_va - va) >> 12;
            i += (skip > 0ULL) ? skip : 1ULL;
            continue;
        }

        uint64_t *ptes = (uint64_t *)pt->page.cpu_ptr;
        if ((ptes[pt_idx] & PVR_MMU_PTE_VALID) == 0ULL) {
            ++i;
            continue;
        }

        ptes[pt_idx] = 0ULL;
        if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &pt->page);
        if (pt->ref_count > 0u) pt->ref_count--;
        if (mmu->mapped_pages > 0ULL) mmu->mapped_pages--;

        /* Reclaim empty PT page */
        if (pt->ref_count == 0u) {
            ((uint64_t *)pd->page.cpu_ptr)[pd_idx] = 0ULL;
            if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &pd->page);
            mmu->alloc.free_page(mmu->alloc.ctx, &pt->page);
            mmu->alloc.free_meta(mmu->alloc.ctx, pt);
            pd->pts[pd_idx] = 0;
            if (pd->ref_count > 0u) pd->ref_count--;

            /* Reclaim empty PD page */
            if (pd->ref_count == 0u) {
                ((uint32_t *)mmu->pc_page.cpu_ptr)[pc_idx] = 0u;
                if (mmu->alloc.flush_page) mmu->alloc.flush_page(mmu->alloc.ctx, &mmu->pc_page);
                mmu->alloc.free_page(mmu->alloc.ctx, &pd->page);
                mmu->alloc.free_meta(mmu->alloc.ctx, pd);
                mmu->pds[pc_idx] = 0;
            }
        }
        ++i;
    }
}

bool PvrMmuLookup(const PVR_MMU_CONTEXT *mmu, uint64_t gpu_va, uint64_t *out_phys, uint64_t *out_pte)
{
    if (!mmu || !mmu->initialized || gpu_va >= PVR_MMU_VA_MAX) return false;
    const uint32_t pc_idx = (uint32_t)((gpu_va >> 30) & 0x3FFu);
    const uint32_t pd_idx = (uint32_t)((gpu_va >> 21) & 0x1FFu);
    const uint32_t pt_idx = (uint32_t)((gpu_va >> 12) & 0x1FFu);

    const PVR_MMU_PD_NODE *pd = mmu->pds[pc_idx];
    if (!pd) return false;
    const PVR_MMU_PT_NODE *pt = pd->pts[pd_idx];
    if (!pt) return false;
    const uint64_t pte = ((const uint64_t *)pt->page.cpu_ptr)[pt_idx];
    if ((pte & PVR_MMU_PTE_VALID) == 0ULL) return false;

    if (out_phys) *out_phys = (pte & PVR_MMU_PTE_PA_MASK) | (gpu_va & 0xFFFULL);
    if (out_pte)  *out_pte = pte;
    return true;
}
