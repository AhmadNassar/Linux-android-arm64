/* Read-only mapping/access walkers from enenH/enkernel @
 * 679dc8a3d914b0942979ef9232af125566a93542.
 * Included by memory.c and the host mapping fixture (4K/16K). */
#ifndef SGAME_SIM_MAPPING_WALK_H
#define SGAME_SIM_MAPPING_WALK_H

/* Unlike the legacy read walker, mapping identities must be sampled with
 * mmap + leaf-table locks. Do not GUP/fault pages: resolving a COW fault here
 * would change precisely the identity the caller is trying to inspect. */
static int mem_mapping_leaf(struct mem_query_mapping_req *req,
                            struct vm_area_struct *vma, pte_t entry,
                            uint64_t phys, uint64_t granule)
{
    uint64_t attr = pte_val(entry) & PTE_ATTRINDX_MASK;

    /* pte_user() is unavailable on arm64 5.10/5.15. */
    if (!pte_valid(entry) || !(pte_val(entry) & PTE_USER))
        return -ENODATA;
    if (attr != PTE_ATTRINDX(MT_NORMAL) &&
        attr != PTE_ATTRINDX(MT_NORMAL_NC)
#ifdef MT_NORMAL_TAGGED
        && attr != PTE_ATTRINDX(MT_NORMAL_TAGGED)
#endif
        )
        return -EOPNOTSUPP;

    req->out_phys_addr = phys;
    req->out_page_size = granule;
    req->out_flags = 0;
    if (vma->vm_flags & VM_READ) req->out_flags |= MEM_MAPPING_F_READ;
    if (vma->vm_flags & VM_WRITE) req->out_flags |= MEM_MAPPING_F_WRITE;
    if (vma->vm_flags & VM_EXEC) req->out_flags |= MEM_MAPPING_F_EXEC;
    /* A read-only MAP_SHARED file can clear VM_SHARED but retains MAYSHARE. */
    if (vma->vm_flags & (VM_SHARED | VM_MAYSHARE))
        req->out_flags |= MEM_MAPPING_F_SHARED;
    return 0;
}

static int mem_mapping_locked(struct mm_struct *mm, unsigned long addr,
                              struct mem_query_mapping_req *req)
{
    struct vm_area_struct *vma;
    pgd_t *pgdp, pgd;
    p4d_t *p4dp, p4d;
    pud_t *pudp, pud;
    pmd_t *pmdp, pmd;
    pte_t *ptep, pte;
    spinlock_t *ptl;
    int ret = -ENODATA;

    vma = find_vma(mm, addr);
    if (!vma || addr < vma->vm_start)
        return -ENOENT;
    /* Hugetlb uses a different leaf locking protocol. Driver VMAs (such as
     * VM_MIXEDMAP / VM_PFNMAP) can also map normal memory. Inspect their locked
     * leaf for identity without dereferencing the PFN, and reject device
     * attributes in mem_mapping_leaf. */
    if (vma->vm_flags & VM_HUGETLB)
        return -EOPNOTSUPP;

    rcu_read_lock();
    pgdp = pgd_offset(mm, addr);
    pgd = READ_ONCE(*pgdp);
    if (pgd_none(pgd) || pgd_bad(pgd))
        goto out_rcu;
    p4dp = p4d_offset(pgdp, addr);
    p4d = READ_ONCE(*p4dp);
    if (p4d_none(p4d) || p4d_bad(p4d))
        goto out_rcu;
    pudp = pud_offset(p4dp, addr);
    ptl = pud_lock(mm, pudp);
    pud = READ_ONCE(*pudp);
    if (pud_leaf(pud)) {
        ret = mem_mapping_leaf(req, vma, __pte(pud_val(pud)),
                ((uint64_t)pud_pfn(pud) << PAGE_SHIFT) +
                    (addr & ~PUD_MASK), PUD_SIZE);
        goto out_ptl;
    }
    if (pud_none(pud) || pud_bad(pud))
        goto out_ptl;
    /* pmd_offset takes the live parent, including on folded page tables. */
    pmdp = pmd_offset(pudp, addr);
    spin_unlock(ptl);

    ptl = pmd_lock(mm, pmdp);
    pmd = READ_ONCE(*pmdp);
    if (pmd_leaf(pmd)) {
        ret = mem_mapping_leaf(req, vma, __pte(pmd_val(pmd)),
                ((uint64_t)pmd_pfn(pmd) << PAGE_SHIFT) +
                    (addr & ~PMD_MASK), PMD_SIZE);
        goto out_ptl;
    }
    if (pmd_none(pmd) || pmd_bad(pmd))
        goto out_ptl;
    spin_unlock(ptl);

    /* On arm64 the PTE table is lowmem. RCU protects a detached table
     * while we take its lock and revalidate the PMD, matching the
     * pte_offset_map_lock protocol without an unexported helper. */
    ptep = pte_offset_kernel(&pmd, addr);
    ptl = pte_lockptr(mm, &pmd);
    spin_lock(ptl);
    if (!pmd_same(pmd, READ_ONCE(*pmdp))) {
        ret = -EAGAIN;
    } else {
        pte = READ_ONCE(*ptep);
        ret = mem_mapping_leaf(req, vma, pte,
                ((uint64_t)pte_pfn(pte) << PAGE_SHIFT) + (addr & ~PAGE_MASK),
                PAGE_SIZE);
    }
    /* Each member of an arm64 contiguous group carries its own PFN. Using
     * that member avoids incorrectly treating a 16/64K native page or a
     * CONT_PTE/CONT_PMD group as a single emulator (4K) page. */
out_ptl:
    spin_unlock(ptl);
out_rcu:
    rcu_read_unlock();
    return ret;
}

static int mem_query_access_mm(struct mm_struct *mm, unsigned long addr,
                               struct mem_query_access_req *req)
{
    struct mem_query_mapping_req physical = {};
    struct vm_area_struct *vma;
    int ret = 0;

    req->out_start = req->out_end = 0;
    req->out_permissions = 0;
    req->out_state = MEM_ACCESS_UNMAPPED;
    mmap_read_lock(mm);
    vma = addr < TASK_SIZE_64 ? find_vma(mm, addr) : NULL;
    if (vma && addr >= vma->vm_start) {
        req->out_start = vma->vm_start;
        req->out_end = vma->vm_end;
        if (vma->vm_flags & VM_READ) req->out_permissions |= MEM_MAPPING_F_READ;
        if (vma->vm_flags & VM_WRITE) req->out_permissions |= MEM_MAPPING_F_WRITE;
        if (vma->vm_flags & VM_EXEC) req->out_permissions |= MEM_MAPPING_F_EXEC;
        if (vma->vm_flags & (VM_SHARED | VM_MAYSHARE))
            req->out_permissions |= MEM_MAPPING_F_SHARED;
        ret = mem_mapping_locked(mm, addr, &physical);
        if (!ret) req->out_state = MEM_ACCESS_RESIDENT;
        else if (ret == -ENODATA) req->out_state = MEM_ACCESS_NONRESIDENT;
        else if (ret == -EOPNOTSUPP) req->out_state = MEM_ACCESS_UNSUPPORTED;
        else goto out;
        ret = 0;
    }
out:
    mmap_read_unlock(mm);
    return ret;
}

#endif
