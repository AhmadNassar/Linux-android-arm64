/* Compile with the real, unchanged author header and Android NDK. */
#include "../../lsdriver/sgame_simulation/upstream_client.hpp"
#include <cstddef>

static_assert(sizeof(sgame_sim_header) == 16);
static_assert(sizeof(sgame_sim_caps) == 32);
static_assert(sizeof(sgame_sim_task_hide_req) == 8);
static_assert(sizeof(sgame_sim_packet) == 1312);
static_assert(sizeof(mem_get_tls_req) == 16);
static_assert(sizeof(mem_get_thread_tids_req) == 1296);
static_assert(sizeof(dfm_kgsl_query_req) == 120);
static_assert(sizeof(udp_cap_packet) == 2088);
static_assert(offsetof(udp_cap_packet, payload) == 40);
static_assert(sizeof(udp_cap_init_req) == 16);
static_assert(sizeof(udp_cap_read_req) == 40);
static_assert(sizeof(udp_cap_bind_req) == 48);
static_assert(sizeof(udp_cap_read_v2_req) == 64);
static_assert(UDP_IOC_INIT == 0x4010441aU);
static_assert(UDP_IOC_READ == 0xc028441bU);
static_assert(UDP_IOC_STOP == 0x441cU);
static_assert(UDP_IOC_BIND_FD == 0xc0304429U);
static_assert(UDP_IOC_READ_V2 == 0xc040442cU);
static_assert(sizeof(dfm_futex_thread) == 896);
static_assert(sizeof(dfm_futex_waiters_req) == 56);
static_assert(sizeof(dfm_futex_validate_req) == 32);
static_assert(MEM_IOC_FUTEX_WAITERS == 0xc0384427U);
static_assert(MEM_IOC_FUTEX_VALIDATE == 0xc0204428U);
static_assert(DFM_FUTEX_MAX_THREADS * sizeof(dfm_futex_thread) <= SGAME_SIM_EXTRA_BYTES);
static_assert(offsetof(dfm_kgsl_query_req, out_info) == 56);
static_assert(sizeof(Driver::request_obj::vmemrw_info.user_buffer) >= sizeof(sgame_sim_packet));
static_assert(sizeof(Driver::request_obj::vmem_info) >= SGAME_SIM_EXTRA_BYTES);
template class sgame::simulation::Client<Driver>;
