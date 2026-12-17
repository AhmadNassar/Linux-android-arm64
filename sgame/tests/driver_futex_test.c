/* Exercise production futex.c with explicit kernel API substitutes. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t pid_t;

#define SGAME_FUTEX_HOST_TEST
#define MODULE_INFO(k, v)
#define GFP_KERNEL 0
#define PIDTYPE_PID 0
#define KSYM_NAME_LEN 128
#define TASK_INTERRUPTIBLE 1U
#define TASK_SIZE_64 (1UL << 48)
#define TIF_SVE 22
#define TIF_SME 23
#define FP_STATE_FPSIMD 0U
#define FP_STATE_SVE 1U
#define CONFIG_ARM64_SME 1
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define READ_ONCE(x) (x)
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, v) (*(p) = (v))
#define memzero_explicit(p, n) memset((p), 0, (n))
#define untagged_addr(a) ((a) & 0x00ffffffffffffffUL)

struct fixture_lock { int held; };
#define DEFINE_MUTEX(name) struct fixture_lock name
static void mutex_lock(struct fixture_lock *l) { assert(!l->held); l->held = 1; }
static void mutex_unlock(struct fixture_lock *l) { assert(l->held); l->held = 0; }

struct pt_regs {
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    int syscallno;
    unsigned long args[6];
    bool is_user;
    bool is_compat;
};
struct mm_struct {
    int users;
    int count;
};
struct task_struct {
    pid_t pid, tgid;
    int refs;
    int stack_refs;
    int exit_state;
    bool alive;
    bool stack_ok;
    unsigned int on_cpu, on_rq;
#if SGAME_FUTEX_LEGACY_STATE
    long state;
#else
    unsigned int __state;
#endif
    u64 start_boottime;
    uint64_t tls;
    unsigned long flags;
    struct mm_struct *mm;
    struct task_struct *group_leader;
    struct task_struct *next_thread;
    struct pt_regs regs;
    struct {
        unsigned int fp_type;
        u64 svcr;
        u64 tpidr2_el0;
        struct {
            struct {
                uint8_t vregs[32][16];
                uint32_t fpcr, fpsr;
            } fpsimd_state;
        } uw;
    } thread;
};

static struct task_struct g_current = {.pid = 1, .tgid = 1, .refs = 1, .alive = true};
static struct task_struct *current = &g_current;
static struct task_struct *g_tasks[16];
static int g_ntasks;
static int g_rcu, g_allocs, g_fail_alloc;
static bool g_has_inactive = true, g_has_put_stack = true, g_has_wchan = true;
static bool g_has_wait_queue = true, g_has_wait_queue_me = false;
static bool g_has_futex_wait = false, g_has_futex_wait_cold = false;
static bool g_alias_do_futex = false, g_bad_wait_queue_offset = false;
static bool g_use_cfi_jt = true, g_span_ok = true;
static unsigned long g_cookie_before = 42, g_cookie_after = 42;
static int g_inactive_calls;
static unsigned long g_wchan_val = 0x10010;
static bool g_mutate_on_second;

static void rcu_read_lock(void) { ++g_rcu; }
static void rcu_read_unlock(void) { assert(g_rcu > 0); --g_rcu; }
static int find_vpid(pid_t pid) { assert(g_rcu > 0); return pid; }
static struct task_struct *pid_task(int pid, int type)
{
    assert(g_rcu > 0 && type == PIDTYPE_PID);
    for (int i = 0; i < g_ntasks; ++i)
        if (g_tasks[i]->pid == pid) return g_tasks[i];
    return NULL;
}
static void get_task_struct(struct task_struct *t) { ++t->refs; }
static void put_task_struct(struct task_struct *t) { assert(t->refs > 0); --t->refs; }
static bool pid_alive(const struct task_struct *t) { return t->alive; }
static pid_t task_tgid_vnr(const struct task_struct *t) { return t->tgid; }
static pid_t task_tgid_nr(const struct task_struct *t) { return t->tgid; }
static pid_t task_pid_vnr(const struct task_struct *t) { return t->pid; }
static struct mm_struct *get_task_mm(struct task_struct *t)
{
    if (!t->mm || t->mm->users <= 0) return NULL;
    ++t->mm->users;
    return t->mm;
}
static void mmput(struct mm_struct *m) { assert(m->users > 0); --m->users; }
static void mmgrab(struct mm_struct *m) { assert(m->count > 0); ++m->count; }
static void mmdrop(struct mm_struct *m) { assert(m->count > 0); --m->count; }
static bool try_get_task_stack(struct task_struct *t)
{
    if (!t->stack_ok) return false;
    ++t->stack_refs;
    return true;
}
static void put_task_stack(struct task_struct *t)
{
    assert(t->stack_refs > 0);
    --t->stack_refs;
}
static struct pt_regs *task_pt_regs(struct task_struct *t)
{
    assert(t->stack_refs > 0);
    return &t->regs;
}
static int syscall_get_nr(struct task_struct *t, struct pt_regs *r)
{
    (void)t;
    return r->syscallno;
}
static void syscall_get_arguments(struct task_struct *t, struct pt_regs *r, unsigned long args[6])
{
    (void)t;
    memcpy(args, r->args, sizeof(r->args));
}
static bool user_mode(const struct pt_regs *r) { return r->is_user; }
static bool compat_user_mode(const struct pt_regs *r) { return r->is_compat; }
static bool test_tsk_thread_flag(const struct task_struct *t, int bit) { return (t->flags & (1UL << bit)) != 0; }
static uint64_t *task_user_tls(struct task_struct *t) { return &t->tls; }
static unsigned long wait_task_inactive(struct task_struct *t,
#if SGAME_FUTEX_LEGACY_STATE
                                        long match_state
#else
                                        unsigned int match_state
#endif
)
{
    assert(match_state == TASK_INTERRUPTIBLE);
    ++g_inactive_calls;
    if ((g_inactive_calls & 1) == 1)
        return g_cookie_before;
    if (g_mutate_on_second)
        t->regs.regs[20] ^= 1;
    return g_cookie_after;
}
static unsigned long get_wchan(struct task_struct *t) { (void)t; return g_wchan_val; }
#define for_each_thread(leader, pos) for ((pos) = (leader); (pos); (pos) = (pos)->next_thread)

static void *kcalloc(size_t n, size_t sz, int gfp)
{
    (void)gfp;
    if (g_fail_alloc) return NULL;
    void *p = calloc(n, sz);
    assert(p);
    ++g_allocs;
    return p;
}
static void *kmalloc(size_t sz, int gfp) { return kcalloc(1, sz, gfp); }
static void *kzalloc(size_t sz, int gfp) { return kcalloc(1, sz, gfp); }
static void kfree(void *p) { if (p) { assert(g_allocs > 0); --g_allocs; free(p); } }

unsigned long sgame_sim_lookup_name(const char *name)
{
    if (!strcmp(name, "wait_task_inactive.cfi_jt"))
        return (g_has_inactive && g_use_cfi_jt) ? (unsigned long)(uintptr_t)wait_task_inactive : 0;
    if (!strcmp(name, "wait_task_inactive"))
        return g_has_inactive ? (unsigned long)(uintptr_t)wait_task_inactive : 0;
    if (!strcmp(name, "put_task_stack.cfi_jt"))
        return (g_has_put_stack && g_use_cfi_jt) ? (unsigned long)(uintptr_t)put_task_stack : 0;
    if (!strcmp(name, "put_task_stack"))
        return g_has_put_stack ? (unsigned long)(uintptr_t)put_task_stack : 0;
    if (!strcmp(name, "get_wchan.cfi_jt"))
        return (g_has_wchan && g_use_cfi_jt) ? (unsigned long)(uintptr_t)get_wchan : 0;
    if (!strcmp(name, "get_wchan"))
        return g_has_wchan ? (unsigned long)(uintptr_t)get_wchan : 0;
    if (!strcmp(name, "futex_wait_queue"))
        return g_has_wait_queue ? 0x10000UL : 0;
    if (!strcmp(name, "futex_wait_queue_me"))
        return g_has_wait_queue_me ? 0x10000UL : 0;
    if (!strcmp(name, "futex_wait"))
        return g_has_futex_wait ? 0x11000UL : 0;
    if (!strcmp(name, "futex_wait.cold"))
        return g_has_futex_wait_cold ? 0x12000UL : 0;
    if (!strcmp(name, "do_futex"))
        return g_alias_do_futex ? 0x11000UL : 0;
    return 0;
}
int sgame_sim_symbol_span(unsigned long addr, unsigned long *size, unsigned long *offset)
{
    if (!g_span_ok) return 0;
    if (addr == 0x10000UL) {
        *size = 0x80;
        *offset = g_bad_wait_queue_offset ? 4 : 0;
        return 1;
    }
    if (addr == 0x11000UL) {
        *size = 0x484;
        *offset = 0;
        return 1;
    }
    if (addr == 0x12000UL) {
        *size = 0x40;
        *offset = 0;
        return 1;
    }
    return 0;
}

#include "../../lsdriver/sgame_simulation/futex.c"

static void reset_resolved_symbols(void)
{
    futex_sleep_span_count = 0;
    memset(futex_sleep_spans, 0, sizeof(futex_sleep_spans));
}

static void set_state(struct task_struct *t, unsigned int st)
{
#if SGAME_FUTEX_LEGACY_STATE
    t->state = (long)st;
#else
    t->__state = st;
#endif
}

static void init_waiter(struct task_struct *t, pid_t tid, pid_t tgid, struct mm_struct *mm,
                        struct task_struct *leader, uint64_t addr, u32 op, u32 bitset)
{
    memset(t, 0, sizeof(*t));
    t->pid = tid; t->tgid = tgid; t->refs = 1; t->alive = true; t->stack_ok = true;
    set_state(t, TASK_INTERRUPTIBLE);
    t->start_boottime = 900000ULL + (u64)tid;
    t->tls = 0x7b00000040ULL + (u64)tid * 0x1000ULL;
    t->mm = mm; t->group_leader = leader;
    t->regs.syscallno = 98;
    t->regs.args[0] = addr;
    t->regs.args[1] = op;
    t->regs.args[5] = bitset;
    t->regs.sp = 0x7b00100000ULL;
    t->regs.pc = 0x7a2ab6b414ULL;
    t->regs.pstate = 0x60001000U;
    t->regs.is_user = true;
    for (int i = 0; i < 31; ++i) t->regs.regs[i] = 0x1000ULL * (u64)tid + (u64)i;
    for (int i = 0; i < 32; ++i) memset(t->thread.uw.fpsimd_state.vregs[i], i + tid, 16);
    t->thread.uw.fpsimd_state.fpcr = 0x11;
    t->thread.uw.fpsimd_state.fpsr = 0x22;
    t->thread.fp_type = FP_STATE_FPSIMD;
}

int main(void)
{
    struct mm_struct mm1 = {.users = 1, .count = 1};
    struct mm_struct mm2 = {.users = 1, .count = 1};
    struct task_struct leader, worker, other, p2;
    struct dfm_futex_thread out[4];
    struct dfm_futex_waiters_req wreq;
    struct dfm_futex_validate_req vreq;

    init_waiter(&leader, 100, 100, &mm1, &leader, 0x12340000ULL, DFM_FUTEX_WAIT | DFM_FUTEX_PRIVATE_FLAG, 0);
    set_state(&leader, 0); /* running, not sleeping */
    init_waiter(&worker, 101, 100, &mm1, &leader, 0xb400007e4e6c1008ULL, DFM_FUTEX_WAIT | DFM_FUTEX_PRIVATE_FLAG, 0);
    init_waiter(&other, 102, 100, &mm1, &leader, 0x7e4e6c1008ULL, DFM_FUTEX_WAIT_BITSET | DFM_FUTEX_PRIVATE_FLAG, 0x4);
    init_waiter(&p2, 200, 200, &mm2, &p2, 0x7e4e6c1008ULL, DFM_FUTEX_WAIT | DFM_FUTEX_PRIVATE_FLAG, 0);
    leader.next_thread = &worker;
    worker.next_thread = &other;
    g_tasks[0] = &leader; g_tasks[1] = &worker; g_tasks[2] = &other; g_tasks[3] = &p2;
    g_ntasks = 4;

    /* Invalid inputs */
    memset(&wreq, 0, sizeof(wreq));
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EINVAL);
    wreq.version = DFM_FUTEX_ABI_VERSION; wreq.pid = 100;
    wreq.address = 0x7e4e6c1008ULL;
    wreq.operation = DFM_FUTEX_WAKE | DFM_FUTEX_PRIVATE_FLAG;
    wreq.capacity = 4; wreq.out_threads = 0x1234;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EINVAL);
    wreq.out_threads = 0;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out) - 1) == -EMSGSIZE);
    assert(sgame_sim_futex_waiters(&wreq, NULL, sizeof(out)) == -EMSGSIZE);
    /* Non-leader tid rejected */
    wreq.pid = 101;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EINVAL);
    /* Non-private rejected */
    wreq.pid = 100; wreq.operation = DFM_FUTEX_WAKE;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EOPNOTSUPP);
    /* Context retains mm_count only (mm1.users stays 1, mm1.count becomes 2) */
    assert(mm1.users == 1 && mm1.count == 2 && leader.refs == 2);

    /* No sleep symbol present -> -EOPNOTSUPP */
    g_has_wait_queue = false;
    g_has_wait_queue_me = false;
    wreq.operation = DFM_FUTEX_WAKE | DFM_FUTEX_PRIVATE_FLAG;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EOPNOTSUPP);

    /* Fallback to futex_wait_queue_me */
    g_has_wait_queue_me = true;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0);
    assert(wreq.out_count == 2);
    assert(out[0].tid == 101 && out[0].pid == 100 && out[0].tpidrro == 0);
    assert(out[0].x[20] == 0x1000ULL * 101 + 20 && out[0].x[27] == 0x1000ULL * 101 + 27);
    assert(out[0].v[3][7] == (uint8_t)(3 + 101) && out[0].fpcr == 0x11 && out[0].fpsr == 0x22);
    assert(out[0].sequence == 42 && out[0].context_id == 1);
    assert(out[1].tid == 102 && out[1].context_id == 1);
    assert(worker.refs == 1 && worker.stack_refs == 0 && mm1.users == 1 && mm1.count == 2);

    /* Bitset filtering */
    wreq.operation = DFM_FUTEX_WAKE_BITSET | DFM_FUTEX_PRIVATE_FLAG;
    wreq.bitset = 0x2;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0);
    assert(wreq.out_count == 1 && out[0].tid == 101); /* WAIT matches any bitset */
    wreq.bitset = 0x4;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0);
    assert(wreq.out_count == 2);

    /* Validate succeeds while unchanged */
    memset(&vreq, 0, sizeof(vreq));
    vreq.version = DFM_FUTEX_ABI_VERSION; vreq.pid = 100;
    assert(sgame_sim_futex_validate(&vreq, &out[0]) == 0);
    vreq.snapshot = 1;
    assert(sgame_sim_futex_validate(&vreq, &out[0]) == -EINVAL);
    vreq.snapshot = 0;

    /* Validate returns -EAGAIN if register changed */
    worker.regs.regs[20] ^= 0xff;
    assert(sgame_sim_futex_validate(&vreq, &out[0]) == -EAGAIN);
    worker.regs.regs[20] ^= 0xff;

    /* Validate returns -EAGAIN if cookie mismatch (thread woke up) */
    g_cookie_after = 43;
    assert(sgame_sim_futex_validate(&vreq, &out[0]) == -EAGAIN);
    g_cookie_after = 42;

    /* wchan outside futex_wait_queue_me -> not matched */
    g_wchan_val = 0x20000;
    wreq.operation = DFM_FUTEX_WAKE | DFM_FUTEX_PRIVATE_FLAG;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 0);
    g_wchan_val = 0;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 0);

    /* Coexisting futex_wait_queue + inlined futex_wait + .cold + aliased do_futex */
    reset_resolved_symbols();
    g_has_wait_queue = true;
    g_has_wait_queue_me = false;
    g_has_futex_wait = true;
    g_has_futex_wait_cold = true;
    g_alias_do_futex = true;
    g_wchan_val = 0x11158; /* futex_wait+0x158/0x484 */
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 2);
    assert(futex_sleep_span_count == 3); /* do_futex alias deduplicated */
    g_wchan_val = 0x10010; /* futex_wait_queue+0x10/0x80 */
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 2);
    g_wchan_val = 0x12010; /* futex_wait.cold+0x10/0x40 */
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 2);
    g_wchan_val = 0x11484; /* one past end of futex_wait */
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 0);
    g_wchan_val = 0x20000;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 0);

    /* Invalid nonzero offset on futex_wait_queue is skipped when another span is valid */
    reset_resolved_symbols();
    g_bad_wait_queue_offset = true;
    g_wchan_val = 0x10010;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 0);
    assert(futex_sleep_span_count == 2);
    g_wchan_val = 0x11158;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 2);
    g_bad_wait_queue_offset = false;
    g_alias_do_futex = false;
    g_has_futex_wait = false;
    g_has_futex_wait_cold = false;
    reset_resolved_symbols();
    g_wchan_val = 0x10010;

    /* SVE / fp_type / SME / compat rejected */
    worker.flags = (1UL << TIF_SVE);
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EOPNOTSUPP);
    worker.flags = 0;
    worker.regs.is_compat = true;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EOPNOTSUPP);
    worker.regs.is_compat = false;
#if SGAME_FUTEX_CHECK_FP_TYPE
    worker.thread.fp_type = FP_STATE_SVE;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EOPNOTSUPP);
    worker.thread.fp_type = FP_STATE_FPSIMD;
#endif
    worker.thread.svcr = 1;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == -EOPNOTSUPP);
    worker.thread.svcr = 0;

    /* Re-sample then rebind to p2 -> old context_id retired (-ESTALE) */
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 2);
    struct dfm_futex_thread saved = out[0];
    wreq.pid = 200;
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && wreq.out_count == 1);
    assert(out[0].context_id == 2 && mm1.count == 1 && leader.refs == 1 && mm2.count == 2 && p2.refs == 2);
    assert(sgame_sim_futex_validate(&vreq, &saved) == -ESTALE);

    /* Reset drops active context refs and retires context_id 2 */
    struct dfm_futex_thread saved2 = out[0];
    sgame_sim_futex_reset();
    assert(mm2.count == 1 && mm2.users == 1 && p2.refs == 1 && !g_allocs && !g_rcu);
    vreq.pid = 200;
    assert(sgame_sim_futex_validate(&vreq, &saved2) == -ESTALE);

    /* Reopen p2 gets monotonic context_id 3 */
    assert(sgame_sim_futex_waiters(&wreq, out, sizeof(out)) == 0 && out[0].context_id == 3);
    sgame_sim_futex_reset();
    assert(mm1.users == 1 && mm1.count == 1 && mm2.users == 1 && mm2.count == 1);
    assert(leader.refs == 1 && worker.refs == 1 && other.refs == 1 && p2.refs == 1);
    assert(!g_allocs && !g_rcu && !futex_context_lock.held && !futex_symbols_lock.held);
    printf("futex (legacy=%d fp_type=%d): discovery/validate/lifetime/refs/guards passed\n",
           SGAME_FUTEX_LEGACY_STATE, SGAME_FUTEX_CHECK_FP_TYPE);
    return 0;
}
