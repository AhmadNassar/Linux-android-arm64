#ifndef SGAME_SIM_CLIENT_HPP
#define SGAME_SIM_CLIENT_HPP

#include <cerrno>
#include <cstring>
#include <mutex>
#include "abi.h"

namespace sgame::simulation {

namespace detail {
template<class LegacyDriver>
struct RequestLock {
    static auto &get(LegacyDriver &driver) { return driver.request_lock; }
};

/* Explicit member-pointer instantiation lets the upstream adapter share the
 * author's private mutex without changing that class or relying on offsets. */
template<class Tag, typename Tag::Type Member>
struct RequestLockMember {
    friend typename Tag::Type request_lock_member(Tag) { return Member; }
};
} // namespace detail

/* Attach after the author's Driver has completed its normal handshake.
 * All legacy calls and extension calls share that Driver's request_lock.
 * This class never loads a module, maps memory or opens a target fd. */
template<class LegacyDriver>
class Client {
public:
    using Request = typename LegacyDriver::request_obj;

    explicit Client(LegacyDriver &driver,
                    Request *shared = reinterpret_cast<Request *>(SGAME_SIM_SHARED_ADDRESS))
        : driver_(driver), shared_(shared) {}

    int capabilities(sgame_sim_caps &caps)
    {
        return exchange(SGAME_SIM_COMMAND_CAPS, &caps, sizeof(caps));
    }

    int set_task_hide(sgame_sim_task_hide_req &req)
    {
        return exchange(SGAME_SIM_COMMAND_TASK_HIDE, &req, sizeof(req));
    }

#define SGAME_SIM_METHOD(command, name, type) \
    int name(type &req) { return exchange(command, &req, sizeof(req)); }
    SGAME_SIM_MEMORY_COMMANDS(SGAME_SIM_METHOD)
#undef SGAME_SIM_METHOD

    int udp_init(udp_cap_init_req &req)
    {
        return exchange(UDP_IOC_INIT, &req, sizeof(req));
    }

    int udp_bind_fd(udp_cap_bind_req &req)
    {
        return exchange(UDP_IOC_BIND_FD, &req, sizeof(req));
    }

    /* buf stays zero on this transport. packets points to max_count local
     * entries; the driver returns the entire batch in mapped scratch. */
    int udp_read(udp_cap_read_req &req, udp_cap_packet *packets)
    {
        return udp_exchange(UDP_IOC_READ, req, packets);
    }

    int udp_read_v2(udp_cap_read_v2_req &req, udp_cap_packet *packets)
    {
        return udp_exchange(UDP_IOC_READ_V2, req, packets);
    }

    int udp_stop()
    {
        return exchange(UDP_IOC_STOP, nullptr, 0);
    }

    /* IDs must be positive, sorted and unique, as in enkernel. The kernel
     * snapshots all IDs before acquiring the target's one file reference. */
    /* out_threads stays zero on this transport; snapshots return via scratch. */
    int futex_waiters(dfm_futex_waiters_req &req, dfm_futex_thread *threads)
    {
        if (!threads || req.out_threads || !req.capacity ||
            req.capacity > DFM_FUTEX_MAX_THREADS)
            return -EINVAL;
        return exchange(MEM_IOC_FUTEX_WAITERS, &req, sizeof(req),
                        nullptr, 0, threads, req.capacity, sizeof(*threads));
    }

    /* snapshot stays zero on this transport; the caller copy uses scratch. */
    int futex_validate(dfm_futex_validate_req &req, const dfm_futex_thread &snapshot)
    {
        if (req.snapshot)
            return -EINVAL;
        return exchange(MEM_IOC_FUTEX_VALIDATE, &req, sizeof(req),
                        &snapshot, sizeof(snapshot));
    }

    int kgsl_query(dfm_kgsl_query_req &req, const uint32_t *excluded = nullptr)
    {
        if (req.excluded_ids || req.excluded_count > DFM_KGSL_QUERY_MAX_EXCLUDED_IDS ||
            (req.excluded_count && !excluded))
            return -EINVAL;
        return exchange(DFM_IOCTL_KGSL_QUERY, &req, sizeof(req),
                        excluded, req.excluded_count * sizeof(*excluded));
    }

private:
    template<class ReadRequest>
    int udp_exchange(uint32_t command, ReadRequest &req, udp_cap_packet *packets)
    {
        if (!packets || req.buf || !req.max_count || req.max_count > UDP_CAP_READ_MAX)
            return -EINVAL;
        return exchange(command, &req, sizeof(req), nullptr, 0,
                        packets, req.max_count, sizeof(*packets));
    }

    static uint32_t extra_received_count(uint32_t command, const void *payload)
    {
        if (command == UDP_IOC_READ)
            return static_cast<const udp_cap_read_req *>(payload)->out_count;
        if (command == UDP_IOC_READ_V2)
            return static_cast<const udp_cap_read_v2_req *>(payload)->out_count;
        return static_cast<const dfm_futex_waiters_req *>(payload)->out_count;
    }

    int exchange(uint32_t command, void *payload, uint32_t bytes,
                 const void *extra_in = nullptr, size_t extra_in_bytes = 0,
                 void *extra_out = nullptr, uint32_t extra_out_capacity = 0,
                 size_t extra_out_stride = 0)
    {
        static_assert(sizeof(shared_->vmemrw_info.user_buffer) >= sizeof(sgame_sim_packet));
        static_assert(sizeof(shared_->vmem_info) >= SGAME_SIM_EXTRA_BYTES);
        static_assert(DFM_FUTEX_MAX_THREADS * sizeof(dfm_futex_thread) <= SGAME_SIM_EXTRA_BYTES);
        static_assert(sizeof(shared_->op) == sizeof(uint32_t));
        std::scoped_lock lock(detail::RequestLock<LegacyDriver>::get(driver_));
        const sgame_sim_header header { SGAME_SIM_ABI_VERSION, command, bytes, 0 };
        auto *buffer = reinterpret_cast<unsigned char *>(shared_->vmemrw_info.user_buffer);

        std::memcpy(buffer, &header, sizeof(header));
        if (bytes)
            std::memcpy(buffer + sizeof(header), payload, bytes);
        if (extra_in_bytes)
            std::memcpy(&shared_->vmem_info, extra_in, extra_in_bytes);
        // An old module leaves an unknown operation's status untouched.
        __atomic_store_n(&shared_->status, -ENOTTY, __ATOMIC_RELAXED);
        const uint32_t operation = SGAME_SIM_REQUEST_OP;
        // Copy the representation: casting this extension value to the legacy
        // C++ enum would exceed that enum's specified value range.
        std::memcpy(const_cast<void *>(static_cast<const volatile void *>(&shared_->op)),
                    &operation, sizeof(operation));
        __atomic_store_n(&shared_->kernel, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&shared_->user, __ATOMIC_ACQUIRE)) {}
        int status = __atomic_load_n(&shared_->status, __ATOMIC_RELAXED);
        if (bytes)
            std::memcpy(payload, buffer + sizeof(header), bytes);
        if (!status && extra_out) {
            const uint32_t received = extra_received_count(command, payload);
            if (received > extra_out_capacity) {
                status = -EPROTO;
            } else if (received) {
                const size_t copy_bytes = received * extra_out_stride;
                std::memcpy(extra_out, &shared_->vmem_info, copy_bytes);
                if (command == MEM_IOC_FUTEX_WAITERS)
                    std::memset(&shared_->vmem_info, 0, copy_bytes);
            }
        }
        if (command == MEM_IOC_FUTEX_VALIDATE && extra_in_bytes)
            std::memset(&shared_->vmem_info, 0, extra_in_bytes);
        __atomic_store_n(&shared_->user, 0, __ATOMIC_RELAXED);
        return status;
    }

    LegacyDriver &driver_;
    Request *shared_;
};

} // namespace sgame::simulation
#endif
