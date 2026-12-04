#ifndef SGAME_SIM_UDP_CAPTURE_H
#define SGAME_SIM_UDP_CAPTURE_H

#include "udp_abi.h"
#ifdef __KERNEL__
#include <linux/stddef.h>
#else
#include <stddef.h>
#endif

long sgame_sim_udp_init(struct udp_cap_init_req *req);
long sgame_sim_udp_bind_fd(struct udp_cap_bind_req *req);
long sgame_sim_udp_read(struct udp_cap_read_req *req, void *out, size_t bytes);
long sgame_sim_udp_read_v2(struct udp_cap_read_v2_req *req, void *out, size_t bytes);
long sgame_sim_udp_stop(void);
void sgame_sim_udp_exit(void);

#endif
