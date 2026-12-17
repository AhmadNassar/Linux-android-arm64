/* Read-only native futex continuations adapted from enenH/enkernel @
 * 82d88ed6b09686938279626ead25fac9db51a2b0 (introduced in b443a7d960e8256d).
 * Matching uses the Linux syscall ABI, the retained mm identity (mm_count only)
 * and the kernel's actual futex sleep site, never application instruction
 * addresses, thread names, mutex encodings or queue layouts.
 * The lsdriver dispatcher passes private requests and mapped kernel output;
 * no client userspace pointer is dereferenced by this service kthread.
 */
#ifndef SGAME_FUTEX_HOST_TEST
#include <linux/errno.h>
#include <linux/kallsyms.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/version.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/syscall.h>
#include <asm/thread_info.h>
#endif

#include "internal.h"

#ifndef SGAME_FUTEX_LEGACY_STATE
#ifdef __KERNEL__
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 14, 0)
#define SGAME_FUTEX_LEGACY_STATE 1
#else
#define SGAME_FUTEX_LEGACY_STATE 0
#endif
#else
#define SGAME_FUTEX_LEGACY_STATE 0
#endif
#endif

#ifndef SGAME_FUTEX_CHECK_FP_TYPE
#ifdef __KERNEL__
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
#define SGAME_FUTEX_CHECK_FP_TYPE 1
#else
#define SGAME_FUTEX_CHECK_FP_TYPE 0
#endif
#else
#define SGAME_FUTEX_CHECK_FP_TYPE 0
#endif
#endif

MODULE_INFO(sgame_futex_continuation, "1");
MODULE_INFO(sgame_futex_source, "enkernel-82d88ed6b09686938279626ead25fac9db51a2b0");

#define SGAME_FUTEX_TASK_LIMIT    1024U
#define SGAME_FUTEX_OUTPUT_LIMIT  DFM_FUTEX_MAX_THREADS
#define SGAME_AARCH64_NR_FUTEX    98

struct futex_context {
    struct task_struct *task;
    struct mm_struct *mm;
    u64 identity;
};

static DEFINE_MUTEX(futex_context_lock);
static struct futex_context active_context;
static u64 next_context_id;

struct futex_symbol_span {
    unsigned long start;
    unsigned long size;
};

static const char *const futex_sleep_names[] = {
    "futex_wait_queue",
    "futex_wait_queue_me",
    "futex_do_wait",
    "__futex_wait",
    "futex_wait",
    "futex_wait.cold",
    "futex_wait_queue.cold",
    "__futex_wait.cold",
    "do_futex",
    "do_futex.cold",
};

#define SGAME_FUTEX_SLEEP_MAX_SPANS 10U

static DEFINE_MUTEX(futex_symbols_lock);
static typeof(&wait_task_inactive) futex_wait_inactive_fn;
static typeof(&put_task_stack) futex_put_stack_fn;
static typeof(&get_wchan) futex_get_wchan_fn;
static struct futex_symbol_span futex_sleep_spans[SGAME_FUTEX_SLEEP_MAX_SPANS];
static unsigned int futex_sleep_span_count;

static struct task_struct *futex_find_get_task(pid_t pid)
{
    struct task_struct *task;

    if (pid <= 0)
        return NULL;
    rcu_read_lock();
    task = pid_task(find_vpid(pid), PIDTYPE_PID);
    if (task)
        get_task_struct(task);
    rcu_read_unlock();
    return task;
}

static bool context_alive(const struct futex_context *context)
{
    return context && context->task && context->mm &&
           pid_alive(context->task) && !READ_ONCE(context->task->exit_state) &&
           READ_ONCE(context->task->mm) == context->mm;
}

static void free_context_locked(void)
{
    if (active_context.mm)
        mmdrop(active_context.mm);
    if (active_context.task)
        put_task_struct(active_context.task);
    active_context.task = NULL;
    active_context.mm = NULL;
    active_context.identity = 0;
}

/* Retain only mm_count between queries: the identity cannot be recycled, while
 * mm_users can reach zero and tear down the target's mappings on exit/exec.
 * Sampling only compares this pointer; it never dereferences its address space.
 * No task/mm address is exported. Rebinding retires the old context_id. */
static int open_context_locked(pid_t pid)
{
    struct task_struct *task;
    struct mm_struct *mm;

    task = futex_find_get_task(pid);
    if (!task)
        return -ESRCH;
    if (task_tgid_vnr(task) != pid) {
        put_task_struct(task);
        return -EINVAL;
    }
    mm = get_task_mm(task);
    if (!mm) {
        put_task_struct(task);
        return -ESRCH;
    }
    if (context_alive(&active_context) &&
        active_context.task == task &&
        active_context.mm == mm) {
        mmput(mm);
        put_task_struct(task);
        return 0;
    }
    free_context_locked();
    mmgrab(mm);
    active_context.task = task;
    active_context.mm = mm;
    mmput(mm);
    ++next_context_id;
    if (!next_context_id)
        ++next_context_id;
    active_context.identity = next_context_id;
    return 0;
}

void sgame_sim_futex_reset(void)
{
    mutex_lock(&futex_context_lock);
    free_context_locked();
    mutex_unlock(&futex_context_lock);
}

static unsigned long futex_callable_symbol(const char *name)
{
    char cfi[KSYM_NAME_LEN];
    unsigned long address;

    /* Preserve the CFI jump-table entry for indirect calls on older GKI. */
    if (snprintf(cfi, sizeof(cfi), "%s.cfi_jt", name) >= (int)sizeof(cfi))
        return 0;
    address = sgame_sim_lookup_name(cfi);
    return address ? address : sgame_sim_lookup_name(name);
}

static int resolve_symbols(void)
{
    struct futex_symbol_span spans[SGAME_FUTEX_SLEEP_MAX_SPANS];
    typeof(&wait_task_inactive) inactive;
    typeof(&put_task_stack) put_stack;
    typeof(&get_wchan) read_wchan;
    unsigned int i, j, count = 0;
    int error = 0;

    BUILD_BUG_ON(sizeof(futex_sleep_names) / sizeof(futex_sleep_names[0]) !=
                 SGAME_FUTEX_SLEEP_MAX_SPANS);
    if (smp_load_acquire(&futex_sleep_span_count))
        return 0;
    mutex_lock(&futex_symbols_lock);
    if (futex_sleep_span_count)
        goto out;
    inactive = (void *)futex_callable_symbol("wait_task_inactive");
    put_stack = (void *)futex_callable_symbol("put_task_stack");
    read_wchan = (void *)futex_callable_symbol("get_wchan");
    /* Collect every present wait-chain sleep-site span: AutoFDO/LTO kernels
     * can inline futex_wait_queue into __futex_wait/futex_wait/do_futex (or
     * split a .cold section) while keeping an out-of-line futex_wait_queue. */
    for (i = 0; i < SGAME_FUTEX_SLEEP_MAX_SPANS; ++i) {
        unsigned long start, size = 0, offset = 0;
        bool duplicate = false;

        start = sgame_sim_lookup_name(futex_sleep_names[i]);
        if (!start || !sgame_sim_symbol_span(start, &size, &offset) ||
            offset || !size)
            continue;
        for (j = 0; j < count; ++j) {
            if (spans[j].start == start && spans[j].size == size) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            spans[count].start = start;
            spans[count].size = size;
            ++count;
        }
    }
    if (!inactive || !put_stack || !read_wchan || !count) {
        error = -EOPNOTSUPP;
        goto out;
    }
    futex_wait_inactive_fn = inactive;
    futex_put_stack_fn = put_stack;
    futex_get_wchan_fn = read_wchan;
    memcpy(futex_sleep_spans, spans, count * sizeof(spans[0]));
    smp_store_release(&futex_sleep_span_count, count);
out:
    mutex_unlock(&futex_symbols_lock);
    return error;
}

static bool wchan_in_futex_sleep(unsigned long wchan)
{
    unsigned int i, count = smp_load_acquire(&futex_sleep_span_count);

    if (!wchan)
        return false;
    for (i = 0; i < count; ++i) {
        if (wchan >= futex_sleep_spans[i].start &&
            wchan - futex_sleep_spans[i].start < futex_sleep_spans[i].size)
            return true;
    }
    return false;
}

static u64 futex_address(u64 address)
{
    return (u64)untagged_addr((unsigned long)address);
}

static bool same_process(const struct futex_context *context,
                         struct task_struct *task)
{
    return context_alive(context) && pid_alive(task) &&
           !READ_ONCE(task->exit_state) &&
           READ_ONCE(task->mm) == context->mm &&
           task_tgid_nr(task) == task_tgid_nr(context->task);
}

static bool wait_matches(const unsigned long args[6], u64 address, u32 bitset)
{
    u32 operation = (u32)args[1];
    u32 command = operation & 127U;

    if (!(operation & DFM_FUTEX_PRIVATE_FLAG) || (operation & ~0x1ffU) ||
        (command != DFM_FUTEX_WAIT && command != DFM_FUTEX_WAIT_BITSET) ||
        futex_address(args[0]) != address)
        return false;
    return command == DFM_FUTEX_WAIT || ((u32)args[5] & bitset) != 0;
}

/* A successful sample is bracketed by identical wait_task_inactive cookies.
 * try_get_task_stack protects the pt_regs storage even if the task exits.
 * Merely seeing nr=98 is insufficient: the task must be sleeping inside the
 * actual kernel futex wait-queue function, not in a fault or exit trace stop.
 * Return 1 for a sample, 0 for a non-matching task, negative for a matching
 * candidate whose state could not be proved. */
static int sample_waiter(const struct futex_context *context,
                         struct task_struct *task,
                         u64 address, u32 bitset,
                         struct dfm_futex_thread *out)
{
    struct pt_regs regs;
    unsigned long args[6];
    unsigned long before, after, wchan;
    unsigned int state;
    int result = 0;

    BUILD_BUG_ON(sizeof(regs.regs) != sizeof(out->x));
    BUILD_BUG_ON(sizeof(task->thread.uw.fpsimd_state.vregs) != sizeof(out->v));
    memset(out, 0, sizeof(*out));
    if (!same_process(context, task) || task == current)
        return 0;
#if SGAME_FUTEX_LEGACY_STATE
    state = (unsigned int)READ_ONCE(task->state);
#else
    state = READ_ONCE(task->__state);
#endif
    if (!(state & TASK_INTERRUPTIBLE) || READ_ONCE(task->on_cpu) ||
        READ_ONCE(task->on_rq))
        return 0;
    if (!try_get_task_stack(task))
        return 0;
    /* Preliminary copy is only a filter; nothing is returned until the
     * subsequent stable inactive interval is bracketed and verified. */
    memcpy(&regs, task_pt_regs(task), sizeof(regs));
    syscall_get_arguments(task, &regs, args);
    if (syscall_get_nr(task, &regs) != SGAME_AARCH64_NR_FUTEX ||
        !wait_matches(args, address, bitset))
        goto out;
    before = futex_wait_inactive_fn(task, state);
    if (!before) {
        result = -EAGAIN;
        goto out;
    }
    wchan = futex_get_wchan_fn(task);
    if (!wchan_in_futex_sleep(wchan))
        goto out;
    memcpy(&regs, task_pt_regs(task), sizeof(regs));
    syscall_get_arguments(task, &regs, args);
    if (syscall_get_nr(task, &regs) != SGAME_AARCH64_NR_FUTEX ||
        !wait_matches(args, address, bitset) ||
        !same_process(context, task)) {
        result = -EAGAIN;
        goto out;
    }
    if (!user_mode(&regs) || compat_user_mode(&regs)
#ifdef TIF_SVE
        || test_tsk_thread_flag(task, TIF_SVE)
#endif
#ifdef TIF_SME
        || test_tsk_thread_flag(task, TIF_SME)
#endif
#if SGAME_FUTEX_CHECK_FP_TYPE
        || READ_ONCE(task->thread.fp_type) != FP_STATE_FPSIMD
#endif
#ifdef CONFIG_ARM64_SME
        || READ_ONCE(task->thread.svcr) || READ_ONCE(task->thread.tpidr2_el0)
#endif
        ) {
        result = -EOPNOTSUPP;
        goto out;
    }
    out->pid = task_tgid_vnr(task);
    out->tid = task_pid_vnr(task);
    out->identity = READ_ONCE(task->start_boottime);
    out->sequence = before;
    out->context_id = context->identity;
    memcpy(out->x, regs.regs, sizeof(out->x));
    out->sp = regs.sp;
    out->pc = regs.pc;
    out->pstate = (u32)regs.pstate;
    out->tls = READ_ONCE(*task_user_tls(task));
    /* The native (non-compat) ARM64 tls_thread_switch ABI writes zero to
     * TPIDRRO_EL0. tp2_value/NT_ARM_TLS[1] must not be mistaken for it. */
    out->tpidrro = 0;
    memcpy(out->v, task->thread.uw.fpsimd_state.vregs, sizeof(out->v));
    out->fpcr = READ_ONCE(task->thread.uw.fpsimd_state.fpcr);
    out->fpsr = READ_ONCE(task->thread.uw.fpsimd_state.fpsr);
    out->syscall_nr = (u64)SGAME_AARCH64_NR_FUTEX;
    memcpy(out->args, args, sizeof(out->args));
    after = futex_wait_inactive_fn(task, state);
    if (after != before || !same_process(context, task) ||
        out->identity != READ_ONCE(task->start_boottime) ||
        out->tls != READ_ONCE(*task_user_tls(task))) {
        result = -EAGAIN;
        goto out;
    }
    if (out->pid <= 0 || out->tid <= 0 || !out->tls ||
        !out->sp || (out->sp & 15) || out->sp >= TASK_SIZE_64 ||
        !out->pc || (out->pc & 3) || out->pc >= TASK_SIZE_64) {
        result = -EOPNOTSUPP;
        goto out;
    }
    result = 1;
out:
    futex_put_stack_fn(task);
    memzero_explicit(&regs, sizeof(regs));
    if (result != 1)
        memzero_explicit(out, sizeof(*out));
    return result;
}

static int collect_waiters(const struct futex_context *context,
                           u64 address, u32 operation, u32 bitset,
                           struct dfm_futex_thread *out,
                           u32 capacity, u32 *count)
{
    struct task_struct **tasks, *task;
    struct dfm_futex_thread *sample;
    unsigned int total = 0, i;
    u32 command = operation & 127U;
    int error = 0;

    if (count)
        *count = 0;
    if (!count || !out || !capacity || capacity > SGAME_FUTEX_OUTPUT_LIMIT)
        return -EINVAL;
    memset(out, 0, (size_t)capacity * sizeof(*out));
    if (!context_alive(context))
        return -ESRCH;
    if (!(operation & DFM_FUTEX_PRIVATE_FLAG) || (operation & ~0xffU) ||
        (command != DFM_FUTEX_WAKE && command != DFM_FUTEX_WAKE_BITSET))
        return -EOPNOTSUPP;
    if (command == DFM_FUTEX_WAKE)
        bitset = DFM_FUTEX_BITSET_MATCH_ANY;
    if (!bitset)
        return -EINVAL;
    address = futex_address(address);
    if (!address || (address & 3) || address >= TASK_SIZE_64)
        return -EINVAL;
    error = resolve_symbols();
    if (error)
        return error;
    tasks = kcalloc(SGAME_FUTEX_TASK_LIMIT, sizeof(*tasks), GFP_KERNEL);
    sample = kmalloc(sizeof(*sample), GFP_KERNEL);
    if (!tasks || !sample) {
        error = -ENOMEM;
        goto done;
    }
    rcu_read_lock();
    for_each_thread(context->task->group_leader, task) {
        if (!same_process(context, task))
            continue;
        if (total == SGAME_FUTEX_TASK_LIMIT) {
            error = -E2BIG;
            break;
        }
        get_task_struct(task);
        tasks[total++] = task;
    }
    rcu_read_unlock();
    if (error)
        goto release;
    for (i = 0; i < total; ++i) {
        int rc = sample_waiter(context, tasks[i], address, bitset, sample);

        if (rc < 0) {
            error = rc;
            break;
        }
        if (!rc)
            continue;
        out[(*count)++] = *sample;
        if (*count == capacity)
            break;
    }
    if (!error && !context_alive(context))
        error = -ESTALE;
release:
    for (i = 0; i < total; ++i)
        put_task_struct(tasks[i]);
done:
    if (sample) {
        memzero_explicit(sample, sizeof(*sample));
        kfree(sample);
    }
    kfree(tasks);
    if (error) {
        memzero_explicit(out, (size_t)capacity * sizeof(*out));
        *count = 0;
    }
    return error;
}

long sgame_sim_futex_waiters(struct dfm_futex_waiters_req *req,
                             void *out, size_t bytes)
{
    struct dfm_futex_thread *threads;
    size_t required;
    int error;

    BUILD_BUG_ON(sizeof(struct dfm_futex_thread) != 896);
    BUILD_BUG_ON(sizeof(struct dfm_futex_waiters_req) != 56);
    if (!req || req->version != DFM_FUTEX_ABI_VERSION || req->pid <= 0 ||
        req->reserved[0] || req->reserved[1] || req->out_threads ||
        !req->capacity || req->capacity > DFM_FUTEX_MAX_THREADS)
        return -EINVAL;
    required = (size_t)req->capacity * sizeof(*threads);
    if (!out || bytes < required)
        return -EMSGSIZE;
    threads = kcalloc(req->capacity, sizeof(*threads), GFP_KERNEL);
    if (!threads)
        return -ENOMEM;
    req->out_count = 0;
    mutex_lock(&futex_context_lock);
    error = open_context_locked(req->pid);
    if (!error)
        error = collect_waiters(&active_context, req->address, req->operation,
                                req->bitset, threads, req->capacity,
                                &req->out_count);
    mutex_unlock(&futex_context_lock);
    if (!error && req->out_count)
        memcpy(out, threads, (size_t)req->out_count * sizeof(*threads));
    memzero_explicit(threads, required);
    kfree(threads);
    return error;
}

long sgame_sim_futex_validate(struct dfm_futex_validate_req *req,
                              const struct dfm_futex_thread *snapshot)
{
    struct dfm_futex_thread *sample;
    struct task_struct *task = NULL;
    u32 command, bitset;
    int error;

    BUILD_BUG_ON(sizeof(struct dfm_futex_validate_req) != 32);
    if (!req || !snapshot || req->version != DFM_FUTEX_ABI_VERSION ||
        req->pid <= 0 || req->reserved[0] || req->reserved[1] || req->snapshot)
        return -EINVAL;
    if (snapshot->pid != req->pid || snapshot->tid <= 0 ||
        snapshot->reserved ||
        snapshot->syscall_nr != (u64)SGAME_AARCH64_NR_FUTEX ||
        !snapshot->context_id || !snapshot->sequence)
        return -EINVAL;
    sample = kzalloc(sizeof(*sample), GFP_KERNEL);
    if (!sample)
        return -ENOMEM;
    mutex_lock(&futex_context_lock);
    if (!context_alive(&active_context) ||
        active_context.identity != snapshot->context_id ||
        task_tgid_vnr(active_context.task) != req->pid) {
        error = -ESTALE;
        goto unlock;
    }
    error = resolve_symbols();
    if (error)
        goto unlock;
    task = futex_find_get_task(snapshot->tid);
    if (!task || !same_process(&active_context, task) ||
        task_tgid_vnr(task) != snapshot->pid ||
        READ_ONCE(task->start_boottime) != snapshot->identity) {
        error = -ESTALE;
        goto unlock;
    }
    command = (u32)snapshot->args[1] & 127U;
    bitset = command == DFM_FUTEX_WAIT_BITSET ? (u32)snapshot->args[5]
                                              : DFM_FUTEX_BITSET_MATCH_ANY;
    error = sample_waiter(&active_context, task,
                          futex_address(snapshot->args[0]), bitset, sample);
    if (error >= 0)
        error = (error == 1 && !memcmp(snapshot, sample, sizeof(*sample)))
                    ? 0
                    : -EAGAIN;
unlock:
    if (task)
        put_task_struct(task);
    mutex_unlock(&futex_context_lock);
    memzero_explicit(sample, sizeof(*sample));
    kfree(sample);
    return error;
}
