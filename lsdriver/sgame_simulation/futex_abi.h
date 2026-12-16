/* Futex continuation ABI from enenH/enkernel @
 * 82d88ed6b09686938279626ead25fac9db51a2b0 (introduced in b443a7d960e8256d).
 * Command tags and request/snapshot layouts retain the upstream representation.
 * On the shared transport out_threads and snapshot must be zero; snapshots
 * travel through legacy vmem_info scratch instead of an untrusted user pointer.
 */
#ifndef SGAME_SIM_FUTEX_ABI_H
#define SGAME_SIM_FUTEX_ABI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define MEM_IOC_FUTEX_WAITERS     _IOWR('D', 39, struct dfm_futex_waiters_req)
#define MEM_IOC_FUTEX_VALIDATE    _IOWR('D', 40, struct dfm_futex_validate_req)

#define DFM_FUTEX_ABI_VERSION      1U
#define DFM_FUTEX_MAX_THREADS      64U
#define DFM_FUTEX_WAIT             0U
#define DFM_FUTEX_WAKE             1U
#define DFM_FUTEX_WAIT_BITSET      9U
#define DFM_FUTEX_WAKE_BITSET      10U
#define DFM_FUTEX_PRIVATE_FLAG     128U
#define DFM_FUTEX_BITSET_MATCH_ANY 0xffffffffU

/* An observed AArch64 waiter, never a stopped or modified target thread.
 * All registers and TLS come from one stable inactive interval. context_id
 * names an opaque client-owned task/mm-identity session, not a kernel address.
 * Validation must succeed before an emulated result using it is published. */
struct dfm_futex_thread {
    uint64_t x[31], sp, pc, tls, tpidrro;
    uint8_t v[32][16];
    uint32_t pstate, fpcr, fpsr;
    int32_t pid, tid;
    uint32_t reserved;
    uint64_t syscall_nr, args[6], identity, sequence, context_id;
};

struct dfm_futex_waiters_req {
    uint32_t version;
    int32_t pid;
    uint64_t address;
    uint32_t operation, bitset;
    uint64_t out_threads;
    uint32_t capacity, out_count;
    uint64_t reserved[2];
};

struct dfm_futex_validate_req {
    uint32_t version;
    int32_t pid;
    uint64_t snapshot;
    uint64_t reserved[2];
};

#endif
