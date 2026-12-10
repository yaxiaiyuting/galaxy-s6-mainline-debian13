/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MC_DRV_PLATFORM_H_
#define _MC_DRV_PLATFORM_H_

/* MobiCore S-SIQ GIC SPI number (mapped dynamically via GIC fwnode) */
#define MC_INTR_SSIQ_SPI	214

/* Enable mobicore mem traces */
#define MC_MEM_TRACES

#define COUNT_OF_CPUS		8

/*
 * Verified on SM-G9209 mainline Linux 7.4 via read_cpuid_mpidr():
 *   cpu0      -> 0x0100 (Cortex-A53 #0, boot core)
 *   cpu1..4   -> 0x0000..0x0003 (Cortex-A57 cluster)
 *   cpu5..7   -> 0x0101..0x0103 (Cortex-A53 #1..3)
 */
#define CPU_IDS {0x0100, 0x0000, 0x0001, 0x0002, 0x0003, 0x0101, 0x0102, 0x0103}

#define MC_VM_UNMAP

/* Enable Fastcall worker thread */
#define MC_FASTCALL_WORKER_THREAD

/* Enable 64-bit LPAE WSM L2/L3 page table descriptors */
#define LPAE_SUPPORT

#define TBASE_CORE_SWITCHER

#define MC_AARCH32_FC

#define DEFAULT_LITTLE_CORE	0
#define NONBOOT_LITTLE_CORE	5
#define DEFAULT_BIG_CORE	1

#define DUMP_TBASE_HALT_STATUS

#endif /* _MC_DRV_PLATFORM_H_ */
