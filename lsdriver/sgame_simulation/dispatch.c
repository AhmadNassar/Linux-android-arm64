#ifndef SGAME_SIM_HOST_TEST
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/string.h>
#endif

#include "internal.h"

int sgame_sim_dispatch(void *buffer, size_t buffer_bytes,
                       void *extra, size_t extra_bytes)
{
    struct sgame_sim_packet local;
    uint32_t bytes;
    uint32_t *excluded = NULL;
    struct dfm_futex_thread *futex_snapshot = NULL;
    int ret;

    if (buffer_bytes < sizeof(local.header))
        return -EMSGSIZE;
    memcpy(&local.header, buffer, sizeof(local.header));
    if (local.header.abi_version != SGAME_SIM_ABI_VERSION)
        return -EPROTONOSUPPORT;
    if (local.header.reserved)
        return -EINVAL;
    bytes = sgame_sim_payload_bytes(local.header.command);
    if (!bytes && local.header.command != UDP_IOC_STOP)
        return -ENOTTY;
    if (local.header.payload_bytes != bytes ||
        buffer_bytes - sizeof(local.header) < bytes)
        return -EMSGSIZE;

    /* Never run a handler against mutable shared inputs. No handler dereferences
     * client userspace: the dispatch kthread has no client mm. */
    memset(&local.payload, 0, sizeof(local.payload));
    memcpy(&local.payload, (char *)buffer + sizeof(local.header), bytes);
    if (local.header.command == DFM_IOCTL_KGSL_QUERY) {
        const struct dfm_kgsl_query_req *kgsl = &local.payload.kgsl;
        size_t excluded_bytes;

        if (kgsl->excluded_ids ||
            kgsl->excluded_count > DFM_KGSL_QUERY_MAX_EXCLUDED_IDS)
            return -EINVAL;
        excluded_bytes = kgsl->excluded_count * sizeof(*excluded);
        if (excluded_bytes > extra_bytes)
            return -EMSGSIZE;
        if (excluded_bytes) {
            if (!extra)
                return -EMSGSIZE;
            excluded = kmemdup(extra, excluded_bytes, GFP_KERNEL);
            if (!excluded)
                return -ENOMEM;
        }
    } else if (local.header.command == MEM_IOC_FUTEX_VALIDATE) {
        if (local.payload.futex_validate.snapshot)
            return -EINVAL;
        if (!extra || extra_bytes < sizeof(*futex_snapshot))
            return -EMSGSIZE;
        futex_snapshot = kmemdup(extra, sizeof(*futex_snapshot), GFP_KERNEL);
        if (!futex_snapshot)
            return -ENOMEM;
    }

    switch (local.header.command) {
    case SGAME_SIM_COMMAND_CAPS:
        local.payload.caps = (struct sgame_sim_caps) {
            .abi_version = SGAME_SIM_ABI_VERSION,
            .version_code = SGAME_SIM_VERSION_CODE,
            .capabilities = SGAME_SIM_CAP_ALL,
            .packet_bytes = sizeof(local),
            .max_excluded_ids = DFM_KGSL_QUERY_MAX_EXCLUDED_IDS,
            .extra_bytes = SGAME_SIM_EXTRA_BYTES,
            .read_mode = SGAME_READ_NC ? SGAME_SIM_READ_NC : SGAME_SIM_READ_CACHED,
        };
        ret = 0;
        break;
#define SGAME_SIM_DISPATCH(command, name, type) \
    case command: ret = sgame_sim_mem_##name(&local.payload.name); break;
        SGAME_SIM_MEMORY_COMMANDS(SGAME_SIM_DISPATCH)
#undef SGAME_SIM_DISPATCH
    case DFM_IOCTL_KGSL_QUERY:
        ret = sgame_sim_kgsl_query(&local.payload.kgsl, excluded);
        break;
    case SGAME_SIM_COMMAND_TASK_HIDE:
        ret = sgame_sim_set_task_hide(&local.payload.task_hide);
        break;
    case UDP_IOC_INIT:
        ret = sgame_sim_udp_init(&local.payload.udp_init);
        break;
    case UDP_IOC_BIND_FD:
        ret = sgame_sim_udp_bind_fd(&local.payload.udp_bind_fd);
        break;
    case UDP_IOC_READ:
        ret = sgame_sim_udp_read(&local.payload.udp_read, extra, extra_bytes);
        break;
    case UDP_IOC_READ_V2:
        ret = sgame_sim_udp_read_v2(&local.payload.udp_read_v2, extra, extra_bytes);
        break;
    case UDP_IOC_STOP:
        ret = sgame_sim_udp_stop();
        break;
    case MEM_IOC_FUTEX_WAITERS:
        ret = sgame_sim_futex_waiters(&local.payload.futex_waiters, extra, extra_bytes);
        break;
    case MEM_IOC_FUTEX_VALIDATE:
        ret = sgame_sim_futex_validate(&local.payload.futex_validate, futex_snapshot);
        break;
    default:
        ret = -ENOTTY;
        break;
    }
    kfree(excluded);
    if (futex_snapshot) {
        memset(futex_snapshot, 0, sizeof(*futex_snapshot));
        kfree(futex_snapshot);
    }
    /* KGSL returns diagnostic stage information even on infrastructure errors.
     * Other failed queries have no defined output and must not retain old data. */
    if (ret && local.header.command != DFM_IOCTL_KGSL_QUERY)
        memset(&local.payload, 0, bytes);
    memcpy((char *)buffer + sizeof(local.header), &local.payload, bytes);
    return ret;
}
