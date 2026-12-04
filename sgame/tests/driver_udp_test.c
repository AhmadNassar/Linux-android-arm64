/* Exercise the production UDP capture source with kernel API substitutes.
 * Covers packet ownership, filtering, exact binding and concurrent draining. */
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../../lsdriver/sgame_simulation/udp_abi.h"

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint32_t kuid_t;
#define TEST_CPUS 3
struct pid { int refs; };
struct sock { int sk_type, sk_protocol, sk_family; kuid_t sk_uid; int refs; };
struct socket { int type; struct sock *sk; };
struct inode { unsigned int i_mode; };
struct file { struct inode inode; void *private_data; int refs; bool socket_file; };
struct fdtable { unsigned int max_fds; struct file **fd; };
struct files_struct { pthread_mutex_t file_lock; struct fdtable table; };
struct task_struct {
    int exit_state, refs;
    kuid_t uid;
    struct pid *tgid;
    struct files_struct *files;
    pthread_mutex_t lock;
};
struct sk_buff {
    uint16_t protocol;
    struct iphdr ip;
    struct udphdr udp;
    int body_len, copy_error;
    uint8_t payload[UDP_CAP_MAX_PAYLOAD + 128];
};
struct pt_regs { uintptr_t regs[31]; };
struct kprobe {
    const char *symbol_name;
    int (*pre_handler)(struct kprobe *, struct pt_regs *);
};

static _Thread_local int fixture_cpu;
static int allocations, allocation_failure, probe_error, missing_task;
static unsigned int rcu_depth;
static uint64_t monotonic_clock;
static pthread_rwlock_t probe_gate = PTHREAD_RWLOCK_INITIALIZER;
static struct kprobe *active_probe;
static struct pid identity = {1}, reused_identity = {1};
static struct sock sockets[2] = {
    {SOCK_DGRAM, IPPROTO_UDP, AF_INET, 10077, 1},
    {SOCK_DGRAM, IPPROTO_UDP, AF_INET6, 10077, 1},
};
static struct socket native_sockets[2] = {{SOCK_DGRAM, &sockets[0]}, {SOCK_DGRAM, &sockets[1]}};
static struct file files[2] = {{{S_IFSOCK}, &native_sockets[0], 1, true}, {{S_IFSOCK}, &native_sockets[1], 1, true}};
static struct file *descriptors[8] = {[3] = &files[0], [4] = &files[1]};
static struct files_struct target_files = {PTHREAD_MUTEX_INITIALIZER, {8, descriptors}};
static struct task_struct target = {0, 1, 10077, &identity, &target_files, PTHREAD_MUTEX_INITIALIZER};

#define SGAME_UDP_HOST_TEST
#ifndef SGAME_UDP_LEGACY_SOCKET
#define SGAME_UDP_LEGACY_SOCKET 0
#endif
#define MODULE_INFO(key, value)
#define ETH_P_IP 0x0800
#define GFP_KERNEL 0
#define PIDTYPE_PID 0
#define READ_ONCE(value) __atomic_load_n(&(value), __ATOMIC_RELAXED)
#define WRITE_ONCE(value, input) __atomic_store_n(&(value), (input), __ATOMIC_RELAXED)
#define smp_load_acquire(value) __atomic_load_n(value, __ATOMIC_ACQUIRE)
#define smp_store_release(value, input) __atomic_store_n(value, input, __ATOMIC_RELEASE)
#define DEFINE_MUTEX(name) pthread_mutex_t name = PTHREAD_MUTEX_INITIALIZER
#define DEFINE_SPINLOCK(name) pthread_mutex_t name = PTHREAD_MUTEX_INITIALIZER
#define DEFINE_PER_CPU(type, name) type name[TEST_CPUS]
#define this_cpu_ptr(value) (&(*(value))[fixture_cpu])
#define per_cpu(value, cpu) ((value)[cpu])
#define for_each_possible_cpu(cpu) for ((cpu) = 0; (cpu) < TEST_CPUS; ++(cpu))
#define num_possible_cpus() TEST_CPUS
#define mutex_lock(lock) assert(!pthread_mutex_lock(lock))
#define mutex_unlock(lock) assert(!pthread_mutex_unlock(lock))
#define spin_lock(lock) mutex_lock(lock)
#define spin_unlock(lock) mutex_unlock(lock)
#define spin_lock_irqsave(lock, flags) do { (flags) = 0; spin_lock(lock); } while (0)
#define spin_unlock_irqrestore(lock, flags) do { (void)(flags); spin_unlock(lock); } while (0)
#define task_lock(task) mutex_lock(&(task)->lock)
#define task_unlock(task) mutex_unlock(&(task)->lock)
#define rcu_read_lock() (++rcu_depth)
#define rcu_read_unlock() (--rcu_depth)
#define rcu_dereference_raw(value) (value)
#define task_tgid(task) ((task)->tgid)
#define task_uid(task) ((task)->uid)
#define __kuid_val(value) (value)
#define files_fdtable(value) (&(value)->table)
#define file_inode(value) (&(value)->inode)
#define ip_hdr(skb) (&(skb)->ip)
#define udp_hdr(skb) (&(skb)->udp)
#define skb_transport_offset(skb) 0
#define NOKPROBE_SYMBOL(function)
#define pr_info(...) ((void)0)
#define pr_warn(...) ((void)0)
static int find_vpid(int pid) { assert(rcu_depth); return pid; }
static struct task_struct *pid_task(int pid, int type)
{
    assert(rcu_depth && type == PIDTYPE_PID);
    return pid == 77 && !missing_task ? &target : NULL;
}
static void get_task_struct(struct task_struct *task) { ++task->refs; }
static void put_task_struct(struct task_struct *task) { assert(task->refs > 1); --task->refs; }
static struct pid *get_pid(struct pid *pid) { ++pid->refs; return pid; }
static void put_pid(struct pid *pid) { assert(pid->refs > 1); --pid->refs; }
static void get_file(struct file *file) { ++file->refs; }
static void fput(struct file *file) { assert(file->refs > 1); --file->refs; }
static void sock_hold(struct sock *sk) { ++sk->refs; }
static void sock_put(struct sock *sk) { assert(sk->refs > 1); --sk->refs; }
#if SGAME_UDP_LEGACY_SOCKET
static struct socket *sock_from_file(struct file *file, int *error)
{
    if (!file->socket_file) { *error = -ENOTSOCK; return NULL; }
    return file->private_data;
}
#else
static struct socket *sock_from_file(struct file *file)
{
    return file->socket_file ? file->private_data : NULL;
}
#endif
static uint64_t ktime_get_ns(void) { return __atomic_add_fetch(&monotonic_clock, 1, __ATOMIC_RELAXED); }
static void *vzalloc(size_t bytes)
{
    if (allocation_failure && !--allocation_failure) return NULL;
    void *value = calloc(1, bytes);
    if (value) ++allocations;
    return value;
}
static void vfree(void *value) { if (value) { --allocations; free(value); } }
static int register_kprobe(struct kprobe *probe)
{
    assert(!active_probe && !strcmp(probe->symbol_name, "udp_queue_rcv_one_skb"));
    if (probe_error) return probe_error;
    assert(!pthread_rwlock_wrlock(&probe_gate));
    active_probe = probe;
    assert(!pthread_rwlock_unlock(&probe_gate));
    return 0;
}
static void unregister_kprobe(struct kprobe *probe)
{
    assert(!pthread_rwlock_wrlock(&probe_gate));
    assert(active_probe == probe);
    active_probe = NULL;
    assert(!pthread_rwlock_unlock(&probe_gate));
}
static int skb_copy_bits(struct sk_buff *skb, int offset, void *out, int bytes)
{
    assert(offset == sizeof(struct udphdr) && bytes >= 0 && bytes <= skb->body_len);
    if (skb->copy_error) return -EFAULT;
    memcpy(out, skb->payload, (size_t)bytes);
    return 0;
}
static void *fixture_copy(void *out, const void *in, size_t bytes);
#define memcpy fixture_copy
#include "../../lsdriver/sgame_simulation/udp_capture.c"
#undef memcpy

static void emit_skb(struct sock *sk, struct sk_buff *skb)
{
    struct pt_regs regs = {.regs = {(uintptr_t)sk, (uintptr_t)skb}};
    assert(!pthread_rwlock_rdlock(&probe_gate));
    if (active_probe) active_probe->pre_handler(active_probe, &regs);
    assert(!pthread_rwlock_unlock(&probe_gate));
}
static void emit(struct sock *sk, int bytes, uint8_t value)
{
    struct sk_buff skb = {
        .protocol = htons(ETH_P_IP), .ip = {.version = 4, .protocol = IPPROTO_UDP,
        .saddr = htonl(0xc0000201), .daddr = htonl(0xc0000202)},
        .udp = {.source = htons(7777), .dest = htons(8888), .len = htons(bytes + 8)},
        .body_len = bytes,
    };
    assert(bytes >= 0 && (size_t)bytes <= sizeof(skb.payload));
    memset(skb.payload, value, (size_t)bytes);
    emit_skb(sk, &skb);
}
static bool interleave_copy;
static void *fixture_copy(void *out, const void *in, size_t bytes)
{
    if (interleave_copy && out == g_udp_stage) {
        interleave_copy = false;
        for (unsigned i = 0; i < UDP_CAP_RING + 44; ++i)
            emit(&sockets[0], 32, 0xee);
    }
    return memcpy(out, in, bytes);
}
static void init_capture(uint16_t min, uint16_t max)
{
    struct udp_cap_init_req req = {.pid = 77, .min_payload = min, .max_payload = max};
    assert(!sgame_sim_udp_init(&req));
    assert(g_udp_enabled && g_udp_hooked && identity.refs == 2 && target.refs == 1);
}
static void balanced(void)
{
    assert(!rcu_depth && target.refs == 1 && files[0].refs == 1 && files[1].refs == 1);
    assert(identity.refs == 1 && reused_identity.refs == 1);
    assert(sockets[0].refs == 1 && sockets[1].refs == 1 && !active_probe);
}
static void ownership(void)
{
    bool seen[UDP_CAP_RING + UDP_CAP_READ_MAX + TEST_CPUS] = {false};
    struct udp_cap_packet *all[UDP_CAP_RING + UDP_CAP_READ_MAX + TEST_CPUS];
    unsigned n = 0;
    for (unsigned i = 0; i < UDP_CAP_RING; ++i) all[n++] = g_udp_ring[i];
    for (unsigned i = 0; i < UDP_CAP_READ_MAX; ++i) all[n++] = g_udp_read_slots[i];
    for (unsigned i = 0; i < TEST_CPUS; ++i) all[n++] = per_cpu(g_udp_scratch, i);
    for (unsigned i = 0; i < n; ++i) {
        ptrdiff_t index = all[i] - g_udp_pool;
        assert(index >= 0 && (size_t)index < sizeof(seen) && !seen[index]);
        seen[index] = true;
    }
}
static void test_payload_and_filters(void)
{
    init_capture(1, 24);
    struct sock wrong = sockets[0];
    wrong.sk_uid++;
    emit(&wrong, 32, 1);
    wrong = sockets[0]; wrong.sk_protocol = IPPROTO_TCP;
    emit(&wrong, 32, 1);
    wrong = sockets[0]; wrong.sk_type = SOCK_STREAM;
    emit(&wrong, 32, 1);
    assert(!g_udp_captured);
    emit(&sockets[0], 32, 0x5a);
    emit(&sockets[0], 2, 0x11);
    struct udp_cap_read_req req = {.max_count = 32};
    struct udp_cap_packet out[32];
    memset(out, 0xa5, sizeof(out));
    assert(!sgame_sim_udp_read(&req, out, sizeof(out)) && req.out_count == 2);
    assert(out[0].payload_len == 24 && out[0].flags == UDP_CAP_F_TRUNC);
    assert(out[0].src_ip == htonl(0xc0000201) && out[0].dst_ip == htonl(0xc0000202));
    assert(out[0].src_port == 7777 && out[0].dst_port == 8888 && out[0].sock_uid == 10077);
    assert(!out[0].reserved && out[1].payload_len == 2 && !out[1].flags);
    for (unsigned i = 0; i < UDP_CAP_MAX_PAYLOAD; ++i) {
        assert(out[0].payload[i] == (i < 24 ? 0x5a : 0));
        assert(out[1].payload[i] == (i < 2 ? 0x11 : 0));
    }
    assert(out[2].seq == 0xa5a5a5a5a5a5a5a5ULL);
    ownership();
    assert(!sgame_sim_udp_stop());
    balanced();
    init_capture(0, 0);
    emit(&sockets[0], 15, 1);
    struct sk_buff bad = {.protocol = htons(ETH_P_IP), .ip = {.version = 4, .protocol = IPPROTO_UDP},
        .udp = {.len = htons(40)}, .body_len = 32, .copy_error = 1};
    emit_skb(&sockets[0], &bad);
    bad.copy_error = 0; bad.protocol = htons(0x86dd);
    emit_skb(&sockets[0], &bad);
    assert(!g_udp_captured);
    emit(&sockets[0], UDP_CAP_MAX_PAYLOAD + 32, 0x7f);
    req = (struct udp_cap_read_req){.max_count = 1};
    assert(!sgame_sim_udp_read(&req, out, sizeof(out)) && req.out_count == 1);
    assert(out[0].payload_len == UDP_CAP_MAX_PAYLOAD && out[0].flags == UDP_CAP_F_TRUNC);
    assert(!sgame_sim_udp_stop());
    balanced();
}
static void test_exact_binding(void)
{
    init_capture(1, 0);
    emit(&sockets[0], 16, 1);
    struct udp_cap_bind_req req = {.version = 1, .pid = 77, .target_fd = 3};
    uint64_t old = g_udp_generation;
    assert(!sgame_sim_udp_bind_fd(&req) && req.out_generation != old && !g_udp_count);
    assert(sockets[0].refs == 2 && files[0].refs == 1);
    emit(&sockets[0], 16, 1); emit(&sockets[1], 16, 2);
    assert(g_udp_count == 1);
    old = req.out_generation;
    uint64_t proof = req.out_cutover_ns;
    assert(!sgame_sim_udp_bind_fd(&req));
    assert(req.out_generation == old && req.out_cutover_ns > proof && g_udp_count == 1);
    descriptors[3] = &files[1];
    emit(&sockets[0], 16, 3); emit(&sockets[1], 16, 4);
    assert(g_udp_count == 2); /* FD reuse does not change the pinned socket. */
    assert(!sgame_sim_udp_bind_fd(&req) && req.out_generation != old && !g_udp_count);
    assert(sockets[0].refs == 1 && sockets[1].refs == 2);
    emit(&sockets[1], 16, 5);
    struct udp_cap_read_v2_req read = {.version = 1, .max_count = 1};
    struct udp_cap_packet packet;
    assert(!sgame_sim_udp_read_v2(&read, &packet, sizeof(packet)));
    assert(read.out_count == 1 && read.out_flags == 3 && read.generation == req.out_generation);
    emit(&sockets[1], 16, 6);
    req.version = 0;
    assert(sgame_sim_udp_bind_fd(&req) == -EINVAL && g_udp_count == 1 && g_udp_enabled);
    req.version = 1; req.target_fd = 7;
    assert(sgame_sim_udp_bind_fd(&req) == -EBADF && !g_udp_enabled && !g_udp_count);
    descriptors[3] = &files[0];
    balanced();
    init_capture(1, 0);
    target.tgid = &reused_identity;
    req.target_fd = 3;
    assert(sgame_sim_udp_bind_fd(&req) == -ESRCH && !g_udp_enabled);
    target.tgid = &identity;
    balanced();
    init_capture(1, 0);
    files[0].socket_file = false; /* Socket-shaped inode is not sufficient. */
    assert(sgame_sim_udp_bind_fd(&req) == -ENOTSOCK && !g_udp_enabled);
    files[0].socket_file = true;
    balanced();
}
static void test_ring_and_detached_batch(void)
{
    init_capture(1, 0);
    for (unsigned i = 0; i < UDP_CAP_RING + 17; ++i) emit(&sockets[0], 16, 0x42);
    struct udp_cap_packet out[32];
    struct udp_cap_read_v2_req req = {.version = 1, .max_count = 32};
    assert(sgame_sim_udp_read_v2(&req, out, sizeof(out) - 1) == -EMSGSIZE);
    assert(g_udp_count == UDP_CAP_RING);
    req.buf = 0x1234;
    assert(sgame_sim_udp_read_v2(&req, out, sizeof(out)) == -EINVAL && g_udp_count == UDP_CAP_RING);
    req.buf = 0;
    assert(!sgame_sim_udp_read_v2(&req, out, sizeof(out)));
    assert(req.out_count == 32 && req.overflow == 17 && req.captured == UDP_CAP_RING + 17);
    assert(req.generation == g_udp_generation && req.out_flags == UDP_CAP_STATE_RUNNING);
    for (unsigned i = 0; i < 32; ++i) assert(out[i].seq == i + 18);
    ownership();
    init_capture(1, 0);
    for (unsigned i = 0; i < 32; ++i) emit(&sockets[0], 16, (uint8_t)i);
    interleave_copy = true;
    assert(!sgame_sim_udp_read_v2(&req, out, sizeof(out)));
    assert(!interleave_copy && req.out_count == 32 && req.captured == 32);
    assert(g_udp_captured == 32 + UDP_CAP_RING + 44);
    for (unsigned i = 0; i < 32; ++i) {
        assert(out[i].seq == i + 1 && out[i].payload[0] == i);
        for (unsigned j = 16; j < UDP_CAP_MAX_PAYLOAD; ++j) assert(!out[i].payload[j]);
    }
    ownership();
    assert(!sgame_sim_udp_stop());
    assert(!sgame_sim_udp_read_v2(&req, out, sizeof(out)) && !req.out_count && !req.out_flags);
    balanced();
}
static int producers_done;
static void *producer(void *argument)
{
    fixture_cpu = (int)(intptr_t)argument;
    for (unsigned i = 0; i < 2000; ++i) emit(&sockets[0], 32, (uint8_t)fixture_cpu);
    __atomic_add_fetch(&producers_done, 1, __ATOMIC_RELEASE);
    return NULL;
}
static void test_concurrent_capture(void)
{
    init_capture(1, 0);
    pthread_t producers[2];
    producers_done = 0;
    for (int i = 0; i < 2; ++i) assert(!pthread_create(&producers[i], NULL, producer, (void *)(intptr_t)i));
    struct udp_cap_packet out[32];
    struct udp_cap_read_v2_req req = {.version = 1, .max_count = 32};
    uint64_t drained = 0, last = 0;
    for (;;) {
        int done = __atomic_load_n(&producers_done, __ATOMIC_ACQUIRE);
        assert(!sgame_sim_udp_read_v2(&req, out, sizeof(out)));
        for (unsigned i = 0; i < req.out_count; ++i) {
            assert(out[i].seq > last && out[i].payload_len == 32);
            last = out[i].seq;
        }
        drained += req.out_count;
        if (done == 2 && !req.out_count) break;
        sched_yield();
    }
    for (int i = 0; i < 2; ++i) assert(!pthread_join(producers[i], NULL));
    assert(req.captured == 4000 && drained + req.overflow == req.captured);
    ownership();
    assert(!sgame_sim_udp_stop());
    balanced();
}
static void test_failures_and_cleanup(void)
{
    sgame_sim_udp_exit();
    assert(!allocations);
    struct udp_cap_init_req req = {.pid = 77};
    allocation_failure = 1;
    assert(sgame_sim_udp_init(&req) == -ENOMEM && !allocations);
    allocation_failure = 2;
    assert(sgame_sim_udp_init(&req) == -ENOMEM && !allocations);
    probe_error = -EOPNOTSUPP;
    assert(sgame_sim_udp_init(&req) == -EOPNOTSUPP && !g_udp_enabled);
    balanced();
    probe_error = 0;
    init_capture(1, 0);
    uint64_t generation = g_udp_generation;
    req.reserved0 = 1;
    assert(sgame_sim_udp_init(&req) == -EINVAL && g_udp_generation == generation && g_udp_enabled);
    req.reserved0 = 0; req.min_payload = 32; req.max_payload = 16;
    assert(sgame_sim_udp_init(&req) == -EINVAL && g_udp_generation == generation && g_udp_enabled);
    sgame_sim_udp_exit();
    sgame_sim_udp_exit();
    assert(!allocations && !g_udp_pool && !g_udp_stage);
    balanced();
}
int main(void)
{
    test_payload_and_filters();
    test_exact_binding();
    test_ring_and_detached_batch();
    test_concurrent_capture();
    test_failures_and_cleanup();
    puts("UDP: filtering, truncation, exact socket/PID identity, ring ownership, concurrent batches and teardown passed");
    return 0;
}
