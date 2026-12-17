/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_PMP_H_
#define _LINUX_SOC_APPLE_PMP_H_

#include <linux/types.h>

#if IS_ENABLED(CONFIG_APPLE_PMP_C)
void apple_pmp_gpu_busy(bool busy);
#else
static inline void apple_pmp_gpu_busy(bool busy)
{
}
#endif

#endif
