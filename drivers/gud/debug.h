/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MC_DEBUG_H_
#define _MC_DEBUG_H_

#include <linux/printk.h>

extern struct device *mcd;

#define MCDRV_DBG_ERROR(dev, txt, ...) \
	pr_err("MobiCore %s() ### ERROR: " txt "\n", __func__, ##__VA_ARGS__)

#define DUMMY_FUNCTION()	do {} while (0)

#if defined(DEBUG)

#if defined(DEBUG_VERBOSE)
#define MCDRV_DBG_VERBOSE	MCDRV_DBG
#else
#define MCDRV_DBG_VERBOSE(...)	DUMMY_FUNCTION()
#endif

#define MCDRV_DBG(dev, txt, ...) \
	pr_info("MobiCore %s(): " txt "\n", __func__, ##__VA_ARGS__)

#define MCDRV_DBG_WARN(dev, txt, ...) \
	pr_warn("MobiCore %s() WARNING: " txt "\n", __func__, ##__VA_ARGS__)

#define MCDRV_ASSERT(cond) \
	WARN_ON(unlikely(!(cond)))

#else

#define MCDRV_DBG_VERBOSE(...)	DUMMY_FUNCTION()
#define MCDRV_DBG(...)		DUMMY_FUNCTION()
#define MCDRV_DBG_WARN(...)	DUMMY_FUNCTION()
#define MCDRV_ASSERT(...)	DUMMY_FUNCTION()

#endif

#endif /* _MC_DEBUG_H_ */
