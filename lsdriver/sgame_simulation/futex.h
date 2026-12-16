#ifndef SGAME_SIM_FUTEX_H
#define SGAME_SIM_FUTEX_H

#include "futex_abi.h"
#ifdef __KERNEL__
#include <linux/stddef.h>
#else
#include <stddef.h>
#endif

long sgame_sim_futex_waiters(struct dfm_futex_waiters_req *req,
                             void *out, size_t bytes);
long sgame_sim_futex_validate(struct dfm_futex_validate_req *req,
                              const struct dfm_futex_thread *snapshot);
void sgame_sim_futex_reset(void);

#endif
