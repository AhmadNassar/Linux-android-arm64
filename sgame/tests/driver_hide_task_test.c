/* Exercise the production task hiding matchers, kill/pidfd hooks and lifecycle. */
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#if FIXTURE_KERNEL_612
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 12, 0)
#else
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 11, 0)
#endif

#define PIDFD_NONBLOCK (1U << 0)
#define PIDFD_THREAD (1U << 1)
#define READ_ONCE(value) (value)
#define WRITE_ONCE(value, next) ((value) = (next))
#define DEFINE_MUTEX(name) int name
#define TRAMP_REPLAY_INST_INDEX 0
#define HOOK_ENTRY(name, work) { .target_sym = (name), .work_fn = (work) }

struct pt_regs { unsigned long regs[31]; };
struct task_struct { pid_t tgid; };
struct file;
struct dir_context;
struct hook_entry {
    const char *target_sym;
    int (*work_fn)(struct pt_regs *);
    bool installed;
    unsigned long trampoline;
};

static int rcu_depth;
static int install_calls;
static int remove_calls;
static int install_result;
static struct task_lookup_entry {
    pid_t pid;
    struct task_struct task;
} task_entries[] = {
    { 100, { .tgid = 100 } },
    { 101, { .tgid = 100 } },
    { 200, { .tgid = 200 } },
    { 201, { .tgid = 200 } },
    { 300, { .tgid = 300 } },
};
static int (*fn_proc_pid_readdir)(struct file *, struct dir_context *);

static void mutex_lock(int *lock) { assert(*lock == 0); ++*lock; }
static void mutex_unlock(int *lock) { assert(*lock == 1); --*lock; }
static void rcu_read_lock(void) { ++rcu_depth; }
static void rcu_read_unlock(void) { assert(rcu_depth > 0); --rcu_depth; }
static struct task_struct *find_task_by_vpid(pid_t pid)
{
    for (size_t i = 0; i < sizeof(task_entries) / sizeof(task_entries[0]); ++i)
        if (task_entries[i].pid == pid) return &task_entries[i].task;
    return NULL;
}

static int unused_hook_work(struct pt_regs *regs) { (void)regs; return 0; }
#define proc_pid_readdir_hook_work unused_hook_work
#define proc_pid_lookup_hook_work unused_hook_work
#define pid_revalidate_hook_work unused_hook_work
#define hide_task_cpu_clock_hook_work unused_hook_work
#define getpriority_hook_work unused_hook_work
#define cgroup_seqfile_show_hook_work unused_hook_work
#define hide_task_cpu_timer_create_hook_work unused_hook_work
#define hide_task_security_fcntl_hook_work unused_hook_work
#define hide_task_binder_ioctl_hook_work unused_hook_work

static int inline_hook_install(struct hook_entry *entries);
static void inline_hook_remove(struct hook_entry *entries);
#define ls_log_always_tag(...) ((void)0)

#include HIDE_TASK_PRODUCTION

static int inline_hook_install(struct hook_entry *entries)
{
    ++install_calls;
    assert(fn_proc_pid_readdir == NULL);
    if (install_result) return install_result;
    size_t count = sizeof(g_hide_task_hooks) / sizeof(g_hide_task_hooks[0]);
    assert(entries == g_hide_task_hooks);
    for (size_t i = 0; i < count; ++i)
    {
        entries[i].installed = true;
        entries[i].trampoline = (unsigned long)(install_calls * 0x1000) + i * 0x100;
    }
    return 0;
}

static void inline_hook_remove(struct hook_entry *entries)
{
    ++remove_calls;
    size_t count = sizeof(g_hide_task_hooks) / sizeof(g_hide_task_hooks[0]);
    assert(entries == g_hide_task_hooks);
    for (size_t i = 0; i < count; ++i)
    {
        assert(entries[i].installed);
        entries[i].installed = false;
    }
}

static void assert_balanced(void)
{
    assert(rcu_depth == 0);
    assert(g_hide_task_lock == 0);
}

static void reset_fixture(void)
{
    memset(g_hidden_tgids, 0, sizeof(g_hidden_tgids));
    for (size_t i = 0; i < sizeof(g_hide_task_hooks) / sizeof(g_hide_task_hooks[0]); ++i)
    {
        g_hide_task_hooks[i].installed = false;
        g_hide_task_hooks[i].trampoline = 0;
    }
    fn_proc_pid_readdir = NULL;
    rcu_depth = 0;
    install_calls = remove_calls = install_result = 0;
    assert_balanced();
}

static int invoke_hook(int (*work)(struct pt_regs *), bool null_sys_regs,
                       unsigned long pid, unsigned long argument, bool expected_consumed)
{
    struct pt_regs sys_regs = { .regs = { pid, argument } };
    struct pt_regs hook_regs = { .regs = { null_sys_regs ? 0 : (unsigned long)&sys_regs } };
    unsigned long original = hook_regs.regs[0];
    int consumed = work(&hook_regs);
    assert(consumed == expected_consumed);
    if (consumed) assert(hook_regs.regs[0] == (unsigned long)-ESRCH);
    else assert(hook_regs.regs[0] == original);
    assert_balanced();
    return consumed;
}

static bool is_hidden(pid_t tgid)
{
    for (int i = 0; i < HIDE_TASK_MAX_TGIDS; ++i)
        if (g_hidden_tgids[i] == tgid) return true;
    return false;
}

static void check_hook_table(void)
{
    assert(!strcmp(g_hide_task_hooks[0].target_sym, "proc_pid_readdir"));
    bool pidfd = false, kill = false;
    for (size_t i = 0; i < sizeof(g_hide_task_hooks) / sizeof(g_hide_task_hooks[0]); ++i)
    {
        if (!strcmp(g_hide_task_hooks[i].target_sym, "__arm64_sys_pidfd_open")) pidfd = true;
        if (!strcmp(g_hide_task_hooks[i].target_sym, "__arm64_sys_kill")) kill = true;
    }
    assert(pidfd && kill);
}

int main(void)
{
    check_hook_table();
    reset_fixture();

    install_result = -EIO;
    int result = hide_task_install(100);
    assert(result == -EIO && !is_hidden(100));
    assert(install_calls == 1 && remove_calls == 0);
    assert_balanced();

    reset_fixture();
    assert(hide_task_install(100) == 0);
    assert_balanced();
    assert(is_hidden(100) && install_calls == 1 && remove_calls == 0);
    assert(hide_task_install(100) == 0);
    assert_balanced();
    assert(install_calls == 1);

    invoke_hook(pidfd_open_hook_work, false, 100, 0, true);
    invoke_hook(pidfd_open_hook_work, false, 101, 0, true);
    invoke_hook(kill_hook_work, false, 100, 0, true);
    invoke_hook(kill_hook_work, false, 101, 0, true);
    assert((int)0x100000000ULL == 0);
    invoke_hook(kill_hook_work, false, 100, 0x100000000ULL, true);
    invoke_hook(kill_hook_work, false, 101, 0x100000000ULL, true);

    invoke_hook(kill_hook_work, false, 100, SIGTERM, false);
    invoke_hook(kill_hook_work, false, 100, SIGKILL, false);
    invoke_hook(kill_hook_work, false, 100, (unsigned long)-1, false);
    invoke_hook(kill_hook_work, false, 0, 0, false);
    invoke_hook(kill_hook_work, false, (unsigned long)-1, 0, false);
    invoke_hook(kill_hook_work, false, (unsigned long)(long)-100, 0, false);
    invoke_hook(kill_hook_work, false, 300, 0, false);
    invoke_hook(kill_hook_work, false, 9999, 0, false);
    invoke_hook(kill_hook_work, true, 100, 0, false);

    assert(hide_task_install(200) == 0);
    assert_balanced();
    assert(install_calls == 1 && is_hidden(100) && is_hidden(200));
    invoke_hook(kill_hook_work, false, 200, 0, true);
    hide_task_remove(100);
    assert_balanced();
    assert(!is_hidden(100) && is_hidden(200) && remove_calls == 0);
    invoke_hook(kill_hook_work, false, 100, 0, false);
    invoke_hook(pidfd_open_hook_work, false, 100, 0, false);
    invoke_hook(kill_hook_work, false, 200, 0, true);
    invoke_hook(pidfd_open_hook_work, false, 200, 0, true);

    hide_task_remove(200);
    assert_balanced();
    assert(!is_hidden(200) && remove_calls == 1);
    assert(fn_proc_pid_readdir == NULL);
    invoke_hook(kill_hook_work, false, 200, 0, false);
    invoke_hook(pidfd_open_hook_work, false, 200, 0, false);

    assert(hide_task_install(100) == 0);
    assert_balanced();
    assert(install_calls == 2 && is_hidden(100));
    assert((unsigned long)(uintptr_t)fn_proc_pid_readdir == 0x2000UL);
    hide_task_remove(100);
    assert_balanced();
    assert(!is_hidden(100) && remove_calls == 2 && fn_proc_pid_readdir == NULL);

    printf("PASS: production hide_task hooks and lifecycle for Linux %s\n",
           FIXTURE_KERNEL_612 ? "6.12+" : "pre-6.12");
    return 0;
}
