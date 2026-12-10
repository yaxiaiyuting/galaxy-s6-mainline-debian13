/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MC_ARM_H_
#define _MC_ARM_H_

#include "debug.h"

static inline bool has_security_extensions(void)
{
	return true;
}

static inline bool is_secure_mode(void)
{
	return false;
}

#endif /* _MC_ARM_H_ */
