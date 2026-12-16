/* Exercise production mapping_walk.h across 4K and 16K granules with kernel stubs. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../lsdriver/sgame_simulation/abi.h"

#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define PAGE_MASK (~(PAGE_SIZE - 1UL))
#define PMD_SHIFT (PAGE_SHIFT + (PAGE_SHIFT - 3))
#define PMD_SIZE  (1UL << PMD_SHIFT)
#define PMD_MASK  (~(PMD_SIZE - 1UL))
#define PUD_SHIFT (PMD_SHIFT + (PAGE_SHIFT - 3))
#define PUD_SIZE  (1UL << PUD_SHIFT)
#define PUD_MASK  (~(PUD_SIZE - 1UL))
#define TASK_SIZE_64 (1UL << 48)

#define VM_READ     (1UL << 0)
#define VM_WRITE    (1UL << 1)
#define VM_EXEC     (1UL << 2)
#define VM_SHARED   (1UL << 3)
#define VM_MAYSHARE (1UL << 7)
#define VM_IO       (1UL << 14)
#define VM_PFNMAP   (1UL << 10)
#define VM_MIXEDMAP (1UL << 28)
#define VM_HUGETLB  (1UL << 22)

#define PTE_VALID         (1ULL << 0)
#define PTE_USER          (1ULL << 6)
#define PTE_ATTRINDX(t)   ((uint64_t)(t) << 2)
#define PTE_ATTRINDX_MASK (7ULL << 2)
#define MT_DEVICE_nGnRnE  0
#define MT_NORMAL         4
#define MT_NORMAL_NC      5
#define MT_NORMAL_TAGGED  6
#define PTE_PFN_SHIFT     12
#define PTE_PFN_MASK      (((1ULL << 36) - 1ULL) << PTE_PFN_SHIFT)
#define MAKE_PTE(pfn, mt, flags) ((((uint64_t)(pfn) << PTE_PFN_SHIFT) & PTE_PFN_MASK) | PTE_ATTRINDX(mt) | (flags))

typedef struct { uint64_t v; } pgd_t;
typedef struct { uint64_t v; } p4d_t;
typedef struct { uint64_t v; } pud_t;
typedef struct { uint64_t v; } pmd_t;
typedef struct { uint64_t v; } pte_t;
typedef struct { int held; } spinlock_t;

struct vm_area_struct {
    unsigned long vm_start, vm_end, vm_flags;
};
struct mm_struct {
    struct vm_area_struct *vma;
    pgd_t pgd;
    p4d_t p4d;
    pud_t pud;
    pmd_t pmd;
    pte_t pte;
    spinlock_t pud_lk, pmd_lk, pte_lk;
    int mmap_locked;
    int rcu_depth;
    bool race_pmd;
    uint64_t race_pmd_val;
    bool pmd_offset_under_pud_lock;
};

static struct mm_struct *g_mm;
#define READ_ONCE(x) (x)
#define rcu_read_lock() (++g_mm->rcu_depth)
#define rcu_read_unlock() do { assert(g_mm->rcu_depth > 0); --g_mm->rcu_depth; } while (0)
#define mmap_read_lock(m) do { assert(!(m)->mmap_locked); (m)->mmap_locked = 1; } while (0)
#define mmap_read_unlock(m) do { assert((m)->mmap_locked); (m)->mmap_locked = 0; } while (0)
static void spin_lock(spinlock_t *l)
{
    assert(!l->held && g_mm->rcu_depth > 0);
    l->held = 1;
    if (l == &g_mm->pte_lk && g_mm->race_pmd)
        g_mm->pmd.v = g_mm->race_pmd_val;
}
static void spin_unlock(spinlock_t *l) { assert(l->held); l->held = 0; }
static struct vm_area_struct *find_vma(struct mm_struct *mm, unsigned long addr)
{
    (void)addr;
    return mm->vma;
}
static pgd_t *pgd_offset(struct mm_struct *mm, unsigned long a) { (void)a; assert(mm->rcu_depth > 0); return &mm->pgd; }
static p4d_t *p4d_offset(pgd_t *p, unsigned long a) { (void)p; (void)a; return &g_mm->p4d; }
static pud_t *pud_offset(p4d_t *p, unsigned long a) { (void)p; (void)a; return &g_mm->pud; }
static pmd_t *pmd_offset(pud_t *p, unsigned long a)
{
    (void)p; (void)a;
    g_mm->pmd_offset_under_pud_lock = (g_mm->pud_lk.held != 0);
    return &g_mm->pmd;
}
static pte_t *pte_offset_kernel(pmd_t *p, unsigned long a) { (void)p; (void)a; return &g_mm->pte; }
static spinlock_t *pud_lock(struct mm_struct *m, pud_t *p) { (void)p; spin_lock(&m->pud_lk); return &m->pud_lk; }
static spinlock_t *pmd_lock(struct mm_struct *m, pmd_t *p) { (void)p; spin_lock(&m->pmd_lk); return &m->pmd_lk; }
static spinlock_t *pte_lockptr(struct mm_struct *m, pmd_t *p) { (void)p; return &m->pte_lk; }

static int pgd_none(pgd_t x) { return x.v == 0; }
static int pgd_bad(pgd_t x) { return x.v == 2; }
static int p4d_none(p4d_t x) { return x.v == 0; }
static int p4d_bad(p4d_t x) { return x.v == 2; }
static int pud_none(pud_t x) { return x.v == 0; }
static int pud_bad(pud_t x) { return x.v == 2; }
static int pud_leaf(pud_t x) { return (x.v & (1ULL << 50)) != 0; }
static uint64_t pud_val(pud_t x) { return x.v; }
static uint64_t pud_pfn(pud_t x) { return (x.v & PTE_PFN_MASK) >> PTE_PFN_SHIFT; }
static int pmd_none(pmd_t x) { return x.v == 0; }
static int pmd_bad(pmd_t x) { return x.v == 2; }
static int pmd_leaf(pmd_t x) { return (x.v & (1ULL << 50)) != 0; }
static uint64_t pmd_val(pmd_t x) { return x.v; }
static uint64_t pmd_pfn(pmd_t x) { return (x.v & PTE_PFN_MASK) >> PTE_PFN_SHIFT; }
static int pmd_same(pmd_t a, pmd_t b) { return a.v == b.v; }
static pte_t __pte(uint64_t v) { pte_t p = {v}; return p; }
static uint64_t pte_val(pte_t x) { return x.v; }
static int pte_valid(pte_t x) { return (x.v & PTE_VALID) != 0; }
static uint64_t pte_pfn(pte_t x) { return (x.v & PTE_PFN_MASK) >> PTE_PFN_SHIFT; }

#include "../../lsdriver/sgame_simulation/mapping_walk.h"

static void check_balanced(struct mm_struct *mm)
{
    assert(!mm->rcu_depth && !mm->pud_lk.held && !mm->pmd_lk.held &&
           !mm->pte_lk.held && !mm->mmap_locked);
}

int main(void)
{
    struct vm_area_struct vma = {0x10000000UL, 0x20000000UL, VM_READ | VM_WRITE | VM_SHARED | VM_MIXEDMAP};
    struct mm_struct mm;
    struct mem_query_mapping_req req;
    struct mem_query_access_req areq;

    memset(&mm, 0, sizeof(mm));
    mm.vma = &vma;
    mm.pgd.v = 1; mm.p4d.v = 1; mm.pud.v = 1; mm.pmd.v = 1;
    mm.pte.v = MAKE_PTE(0xafab1, MT_NORMAL, PTE_VALID | PTE_USER);
    g_mm = &mm;

    /* VM_MIXEDMAP normal RAM (e.g. KGSL) returns physical identity & VM_SHARED without VM_MAYSHARE. */
    memset(&req, 0, sizeof(req));
    assert(mem_mapping_locked(&mm, 0x10000123UL, &req) == 0);
    assert(mm.pmd_offset_under_pud_lock);
    assert(req.out_phys_addr == ((uint64_t)0xafab1 << PAGE_SHIFT) + 0x123);
    assert(req.out_page_size == PAGE_SIZE);
    assert(req.out_flags == (MEM_MAPPING_F_READ | MEM_MAPPING_F_WRITE | MEM_MAPPING_F_SHARED));
    check_balanced(&mm);

    /* VM_MAYSHARE alone (read-only shared) also reports MEM_MAPPING_F_SHARED. */
    vma.vm_flags = VM_READ | VM_MAYSHARE | VM_PFNMAP;
    mm.pte.v = MAKE_PTE(0xafab1, MT_NORMAL_NC, PTE_VALID | PTE_USER);
    assert(mem_mapping_locked(&mm, 0x10000000UL, &req) == 0);
    assert(req.out_flags == (MEM_MAPPING_F_READ | MEM_MAPPING_F_SHARED));
    check_balanced(&mm);

    /* MT_NORMAL_TAGGED accepted on driver VMAs. */
    mm.pte.v = MAKE_PTE(0x1234, MT_NORMAL_TAGGED, PTE_VALID | PTE_USER);
    assert(mem_mapping_locked(&mm, 0x10000000UL, &req) == 0);
    assert(req.out_phys_addr == ((uint64_t)0x1234 << PAGE_SHIFT));
    check_balanced(&mm);

    /* Device memory attribute rejected even when PTE is valid + user. */
    vma.vm_flags = VM_READ | VM_WRITE | VM_IO;
    mm.pte.v = MAKE_PTE(0x5000, MT_DEVICE_nGnRnE, PTE_VALID | PTE_USER);
    assert(mem_mapping_locked(&mm, 0x10000000UL, &req) == -EOPNOTSUPP);
    check_balanced(&mm);
    assert(mem_query_access_mm(&mm, 0x10000000UL, &areq) == 0);
    assert(areq.out_state == MEM_ACCESS_UNSUPPORTED);
    check_balanced(&mm);

    /* VM_HUGETLB rejected directly. */
    vma.vm_flags = VM_READ | VM_HUGETLB;
    mm.pte.v = MAKE_PTE(0x5000, MT_NORMAL, PTE_VALID | PTE_USER);
    assert(mem_mapping_locked(&mm, 0x10000000UL, &req) == -EOPNOTSUPP);
    check_balanced(&mm);

    /* Non-user or invalid PTE -> -ENODATA / NONRESIDENT. */
    vma.vm_flags = VM_READ | VM_SHARED;
    mm.pte.v = MAKE_PTE(0x5000, MT_NORMAL, PTE_VALID);
    assert(mem_query_access_mm(&mm, 0x10000000UL, &areq) == 0);
    assert(areq.out_state == MEM_ACCESS_NONRESIDENT);
    assert(areq.out_permissions == (MEM_MAPPING_F_READ | MEM_MAPPING_F_SHARED));
    check_balanced(&mm);

    /* PMD concurrent change -> -EAGAIN with locks/RCU balanced. */
    mm.pte.v = MAKE_PTE(0x5000, MT_NORMAL, PTE_VALID | PTE_USER);
    mm.race_pmd = true; mm.race_pmd_val = 9;
    assert(mem_mapping_locked(&mm, 0x10000000UL, &req) == -EAGAIN);
    mm.race_pmd = false; mm.pmd.v = 1;
    check_balanced(&mm);

    /* PUD/PMD leaf handling. */
    mm.pmd.v = MAKE_PTE(0x400, MT_NORMAL, PTE_VALID | PTE_USER) | (1ULL << 50);
    assert(mem_mapping_locked(&mm, 0x10000000UL + 0x55, &req) == 0);
    assert(req.out_page_size == PMD_SIZE);
    check_balanced(&mm);
    mm.pmd.v = 0;
    assert(mem_mapping_locked(&mm, 0x10000000UL, &req) == -ENODATA);
    check_balanced(&mm);

    /* No VMA -> -ENOENT / UNMAPPED. */
    assert(mem_mapping_locked(&mm, 0x05000000UL, &req) == -ENOENT);
    assert(mem_query_access_mm(&mm, 0x05000000UL, &areq) == 0 && areq.out_state == MEM_ACCESS_UNMAPPED);
    check_balanced(&mm);

    printf("mapping (PAGE_SHIFT=%d): VM_MIXEDMAP/PFNMAP/device/hugetlb/shared/RCU passed\n", PAGE_SHIFT);
    return 0;
}
