/* UDP ABI from enenH/enkernel @ b443a7d960e8256d7e101dd5760bba564df6036d.
 * Command tags and request/packet layouts retain the upstream representation.
 * On the shared transport buf must be zero; packets use vmem_info scratch.
 */
#ifndef SGAME_SIM_UDP_ABI_H
#define SGAME_SIM_UDP_ABI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define UDP_IOC_INIT     _IOW('D', 26, struct udp_cap_init_req)
#define UDP_IOC_READ     _IOWR('D', 27, struct udp_cap_read_req)
#define UDP_IOC_STOP     _IO('D', 28)
#define UDP_IOC_BIND_FD  _IOWR('D', 41, struct udp_cap_bind_req)
#define UDP_IOC_READ_V2  _IOWR('D', 44, struct udp_cap_read_v2_req)

#define UDP_CAP_MAX_PAYLOAD 2048U
#define UDP_CAP_READ_MAX 32U
#define UDP_CAP_F_TRUNC (1U << 0)
#define UDP_CAP_BIND_ABI_VERSION 1U
#define UDP_CAP_READ_ABI_VERSION 1U
#define UDP_CAP_STATE_RUNNING (1U << 0)
#define UDP_CAP_STATE_EXACT_BOUND (1U << 1)

/* IPv4 addresses retain network order; ports and lengths use host order. */
struct udp_cap_packet {
    uint64_t seq;
    uint64_t ts_ns;
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t payload_len;
    uint16_t flags;
    uint32_t sock_uid;
    uint32_t reserved;
    uint8_t payload[UDP_CAP_MAX_PAYLOAD];
};

struct udp_cap_init_req {
    int pid;
    uint32_t reserved0;
    uint16_t min_payload;
    uint16_t max_payload;
    uint32_t reserved1;
};

struct udp_cap_read_req {
    uint64_t buf;
    uint32_t max_count;
    uint32_t out_count;
    uint64_t overflow;
    uint64_t captured;
    uint32_t reserved;
};

struct udp_cap_bind_req {
    uint32_t version;
    int32_t pid;
    int32_t target_fd;
    uint32_t flags;
    uint64_t out_generation;
    /* Monotonic proof time, including an idempotent bind. A changed socket
     * starts a new generation; repeating the same socket keeps its backlog. */
    uint64_t out_cutover_ns;
    uint64_t reserved[2];
};

struct udp_cap_read_v2_req {
    uint32_t version, reserved;
    uint64_t buf;
    uint32_t max_count, out_count;
    /* cutover_ns is the monotonic time at which this batch was detached. */
    uint64_t overflow, captured, generation, cutover_ns;
    uint32_t out_flags, reserved2;
};

#endif
