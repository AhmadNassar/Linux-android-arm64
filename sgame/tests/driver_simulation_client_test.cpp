#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include "../../lsdriver/sgame_simulation/client.hpp"
extern "C" {
#include "../../lsdriver/sgame_simulation/internal.h"
void sgame_fixture_reset(void);
void sgame_fixture_memory_error(int error);
void sgame_fixture_udp_count(uint32_t count);
void sgame_fixture_futex_count(uint32_t count);
void sgame_fixture_futex_validate_result(int res);
}

class FixtureDriver {
public:
    enum request_op { none, read };
    struct request_obj {
        volatile int kernel = 0, user = 0;
        volatile request_op op = none;
        volatile int status = 0;
        struct { unsigned char user_buffer[4096]; } vmemrw_info {};
        unsigned char vmem_info[SGAME_SIM_EXTRA_BYTES] {};
    } shared;
    int legacy_read()
    {
        std::scoped_lock lock(request_lock);
        shared.op = read;
        __atomic_store_n(&shared.kernel, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&shared.user, __ATOMIC_ACQUIRE)) {}
        int status = __atomic_load_n(&shared.status, __ATOMIC_RELAXED);
        __atomic_store_n(&shared.user, 0, __ATOMIC_RELAXED);
        return status;
    }
private:
    std::mutex request_lock;
};

namespace sgame::simulation::detail {
struct FixtureRequestLock {
    using Type = std::mutex FixtureDriver::*;
    friend Type request_lock_member(FixtureRequestLock);
};
template struct RequestLockMember<FixtureRequestLock, &FixtureDriver::request_lock>;
template<>
struct RequestLock<FixtureDriver> {
    static std::mutex &get(FixtureDriver &driver)
    {
        return driver.*request_lock_member(FixtureRequestLock{});
    }
};
} // namespace sgame::simulation::detail

class DispatchWorker {
public:
    explicit DispatchWorker(FixtureDriver &driver, bool old_module = false)
        : worker_([this, &driver, old_module] {
            auto &r = driver.shared;
            while (!stop_.load()) {
                if (!__atomic_load_n(&r.kernel, __ATOMIC_ACQUIRE)) {
                    std::this_thread::yield();
                    continue;
                }
                __atomic_store_n(&r.kernel, 0, __ATOMIC_RELAXED);
                uint32_t op;
                std::memcpy(&op, const_cast<const void *>(
                    static_cast<const volatile void *>(&r.op)), sizeof(op));
                if (op == FixtureDriver::read) {
                    std::memset(r.vmem_info, 0xda, sizeof(r.vmem_info));
                    __atomic_store_n(&r.status, 0x5a, __ATOMIC_RELAXED);
                } else if (op == SGAME_SIM_REQUEST_OP && !old_module) {
                    int status = sgame_sim_dispatch(r.vmemrw_info.user_buffer,
                        sizeof(r.vmemrw_info.user_buffer), r.vmem_info, sizeof(r.vmem_info));
                    __atomic_store_n(&r.status, status, __ATOMIC_RELAXED);
                }
                __atomic_store_n(&r.user, 1, __ATOMIC_RELEASE);
            }
        }) {}
    ~DispatchWorker() { stop_.store(true); worker_.join(); }
private:
    std::atomic<bool> stop_ {false};
    std::thread worker_;
};

template class sgame::simulation::Client<FixtureDriver>;

int main()
{
    sgame_fixture_reset();
    {
        FixtureDriver driver;
        DispatchWorker worker(driver);
        sgame::simulation::Client client(driver, &driver.shared);
        sgame_sim_caps caps {};
        assert(!client.capabilities(caps));
        assert(caps.version_code == SGAME_SIM_VERSION_CODE && caps.packet_bytes == 1312);
        assert((caps.capabilities & SGAME_SIM_CAP_TASK_HIDE) != 0);
        assert((caps.capabilities & SGAME_SIM_CAP_FUTEX_THREADS) != 0);
        assert((caps.capabilities & SGAME_SIM_CAP_OBSERVER_LIFETIME) != 0);
        assert((caps.capabilities & SGAME_SIM_CAP_DRIVER_MAPPING) != 0);
        sgame_sim_task_hide_req hide {};
        hide.enable = 1;
        assert(!client.set_task_hide(hide) && hide.out_active == 1);
        hide.enable = 0;
        assert(!client.set_task_hide(hide) && hide.out_active == 0);
        hide.enable = 2;
        assert(client.set_task_hide(hide) == -EINVAL);
        // Concurrent calls through the legacy API and the extension must serialize.
        std::thread reader([&] {
            for (int i = 0; i < 128; ++i) assert(driver.legacy_read() == 0x5a);
        });
        std::thread environment([&] {
            for (int i = 0; i < 128; ++i) {
                mem_get_tls_req tls {};
                tls.pid = 77;
                assert(!client.get_tls(tls) && tls.out_tls == 7700);
            }
        });
        reader.join();
        environment.join();
        dfm_kgsl_query_req query {};
        query.abi_version = DFM_KGSL_QUERY_ABI_VERSION;
        query.pid = 77;
        query.target_fd = 3;
        query.op = DFM_KGSL_QUERY_SYNCSOURCE_PEEK;
        query.min_id = 1;
        query.excluded_count = 3;
        const uint32_t excluded[] {1, 2, 3};
        assert(!client.kgsl_query(query, excluded) && query.out_id == 4);
        query.excluded_ids = 0x1234;
        assert(client.kgsl_query(query, excluded) == -EINVAL);

        udp_cap_init_req init {};
        init.pid = 77;
        assert(!client.udp_init(init));
        udp_cap_bind_req bind {};
        bind.version = UDP_CAP_BIND_ABI_VERSION;
        bind.pid = 77;
        bind.target_fd = 3;
        assert(!client.udp_bind_fd(bind));
        assert(bind.out_generation == 29 && bind.out_cutover_ns == 123456789);
        udp_cap_packet packets[UDP_CAP_READ_MAX + 1];
        std::memset(packets, 0xa5, sizeof(packets));
        udp_cap_read_v2_req batch {};
        batch.version = UDP_CAP_READ_ABI_VERSION;
        batch.max_count = UDP_CAP_READ_MAX;
        // Each concurrent legacy operation may use the same mapped scratch.
        std::thread concurrent([&] {
            for (int i = 0; i < 128; ++i) assert(driver.legacy_read() == 0x5a);
        });
        for (int iteration = 0; iteration < 128; ++iteration) {
            assert(!client.udp_read_v2(batch, packets));
            assert(batch.out_count == UDP_CAP_READ_MAX && batch.generation == 29);
            assert(batch.overflow == 5 && batch.captured == 37);
            assert(batch.cutover_ns == 987654321 && batch.out_flags == 3);
            for (unsigned i = 0; i < UDP_CAP_READ_MAX; ++i) {
                assert(packets[i].seq == i + 1);
                assert(packets[i].payload_len == UDP_CAP_MAX_PAYLOAD);
                for (auto value : packets[i].payload) assert(value == i);
            }
        }
        concurrent.join();
        assert(packets[UDP_CAP_READ_MAX].seq == 0xa5a5a5a5a5a5a5a5ULL);
        batch.buf = 0x1234;
        assert(client.udp_read_v2(batch, packets) == -EINVAL);
        batch.buf = 0;
        batch.max_count = UDP_CAP_READ_MAX + 1;
        assert(client.udp_read_v2(batch, packets) == -EINVAL);
        batch.max_count = UDP_CAP_READ_MAX;
        assert(client.udp_read_v2(batch, nullptr) == -EINVAL);
        sgame_fixture_udp_count(1);
        udp_cap_read_req legacy {};
        legacy.max_count = UDP_CAP_READ_MAX;
        std::memset(packets, 0xa5, sizeof(packets));
        assert(!client.udp_read(legacy, packets) && legacy.out_count == 1);
        assert(packets[0].seq == 1 && packets[1].seq == 0xa5a5a5a5a5a5a5a5ULL);
        sgame_fixture_udp_count(UDP_CAP_READ_MAX + 1);
        assert(client.udp_read(legacy, packets) == -EPROTO);
        assert(!client.udp_stop());
        dfm_futex_thread waiters[2] {};
        dfm_futex_waiters_req wreq {};
        wreq.version = DFM_FUTEX_ABI_VERSION; wreq.pid = 77; wreq.capacity = 2;
        assert(!client.futex_waiters(wreq, waiters) && wreq.out_count == 1 && waiters[0].x[20] == 0xdead0000ULL);
        /* Shared scratch is scrubbed after copying register snapshots out. */
        assert(driver.shared.vmem_info[0] == 0);
        dfm_futex_validate_req vreq {};
        vreq.version = DFM_FUTEX_ABI_VERSION; vreq.pid = 77;
        assert(!client.futex_validate(vreq, waiters[0]));
        sgame_fixture_futex_validate_result(-EAGAIN);
        assert(client.futex_validate(vreq, waiters[0]) == -EAGAIN);
        vreq.snapshot = 1;
        assert(client.futex_validate(vreq, waiters[0]) == -EINVAL);
        wreq.out_threads = 1;
        assert(client.futex_waiters(wreq, waiters) == -EINVAL);
        wreq.out_threads = 0;
        sgame_fixture_futex_count(3);
        assert(client.futex_waiters(wreq, waiters) == -EPROTO);
    }
    sgame_fixture_reset();
    {
        FixtureDriver driver;
        DispatchWorker old_worker(driver,true);
        sgame::simulation::Client client(driver,&driver.shared);
        sgame_sim_caps caps{};
        assert(client.capabilities(caps)==-ENOTTY);
        sgame_sim_task_hide_req hide{1, 0};
        assert(client.set_task_hide(hide)==-ENOTTY);
        assert(client.udp_stop()==-ENOTTY);
    }
    std::puts("simulation client: legacy concurrency, KGSL, complete UDP batches and old-module detection passed");
}
