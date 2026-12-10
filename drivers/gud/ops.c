// SPDX-License-Identifier: GPL-2.0
/*
 * MobiCore Driver SMC / FastCall operations (Linux 7.4 port for Exynos 7420).
 */
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/workqueue.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/moduleparam.h>
#include <linux/sched/clock.h>
#include <linux/interrupt.h>
#include <linux/irq.h>

#include "main.h"
#include "fastcall.h"
#include "ops.h"
#include "mem.h"
#include "pm.h"
#include "debug.h"

static struct mc_context *ctx;

#ifdef TBASE_CORE_SWITCHER
static uint32_t active_cpu;
static enum cpuhp_state mc_cpuhp_state;
#endif

static inline long smc(union fc_generic *fc)
{
	if (ctx && ctx->mcp && ctx->mcp->flags.sleep_mode.sleep_req) {
		if (fc->as_in.cmd == MC_SMC_N_YIELD)
			return MC_FC_RET_ERR_INVALID;
	}
	return _smc(fc);
}

struct fastcall_work {
	struct kthread_work work;
	void *data;
};

static struct kthread_worker *fastcall_worker;
static void fastcall_work_func(struct kthread_work *work);

bool mc_fastcall(void *data)
{
	struct fastcall_work fc_work = {
		.data = data,
	};

	if (!fastcall_worker)
		return false;

	kthread_init_work(&fc_work.work, fastcall_work_func);
	if (!kthread_queue_work(fastcall_worker, &fc_work.work))
		return false;
	kthread_flush_work(&fc_work.work);
	return true;
}

#ifdef TBASE_CORE_SWITCHER
static int __mc_switch_core(uint32_t core_num);

static int mc_cpu_online_cb(unsigned int cpu)
{
	/* Keep active_cpu stable; do not forcibly migrate away from CPU 0 */
	return 0;
}

static int mc_cpu_teardown_cb(unsigned int cpu)
{
	mutex_lock(&ctx->core_switch_lock);
	if (active_cpu == cpu) {
		unsigned int i;

		for_each_online_cpu(i) {
			if (i == cpu)
				continue;
			MCDRV_DBG(mcd, "CPU %u going offline, switching t-base to CPU %u",
				  cpu, i);
			__mc_switch_core(i);
			break;
		}
	}
	mutex_unlock(&ctx->core_switch_lock);
	return 0;
}
#endif

int mc_fastcall_init(struct mc_context *context)
{
	int ret;

	ctx = context;
	active_cpu = 0;

	fastcall_worker = kthread_create_worker(0, "mc_fastcall");
	if (IS_ERR(fastcall_worker)) {
		ret = PTR_ERR(fastcall_worker);
		fastcall_worker = NULL;
		MCDRV_DBG_ERROR(mcd, "cannot create fastcall worker (%d)", ret);
		return ret;
	}

	/* t-base boots on logical CPU 0 (MPIDR 0x100) */
	ret = set_cpus_allowed_ptr(fastcall_worker->task, cpumask_of(0));
	if (ret)
		MCDRV_DBG_WARN(mcd, "set_cpus_allowed_ptr(cpu0) returned %d", ret);

#ifdef TBASE_CORE_SWITCHER
	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, "mobicore:online",
					mc_cpu_online_cb, mc_cpu_teardown_cb);
	if (ret < 0) {
		MCDRV_DBG_ERROR(mcd, "cpuhp_setup_state failed (%d)", ret);
		kthread_destroy_worker(fastcall_worker);
		fastcall_worker = NULL;
		return ret;
	}
	mc_cpuhp_state = ret;
#endif
	return 0;
}

void mc_fastcall_destroy(void)
{
#ifdef TBASE_CORE_SWITCHER
	if (mc_cpuhp_state) {
		cpuhp_remove_state_nocalls(mc_cpuhp_state);
		mc_cpuhp_state = 0;
	}
#endif
	if (fastcall_worker) {
		kthread_destroy_worker(fastcall_worker);
		fastcall_worker = NULL;
	}
}

static void fastcall_work_func(struct kthread_work *work)
{
	struct fastcall_work *fc_work =
		container_of(work, struct fastcall_work, work);
	union fc_generic *fc_generic = fc_work->data;
#ifdef TBASE_CORE_SWITCHER
	uint32_t cpu_swap = 0, new_cpu = 0;
	static const uint32_t cpu_id[COUNT_OF_CPUS] = CPU_IDS;
#endif

	if (!fc_generic)
		return;

#ifdef TBASE_CORE_SWITCHER
	if (fc_generic->as_in.cmd == MC_FC_SWITCH_CORE) {
		cpu_swap = 1;
		new_cpu = fc_generic->as_in.param[0];
		if (new_cpu >= COUNT_OF_CPUS)
			new_cpu = 0;
		fc_generic->as_in.param[0] = cpu_id[new_cpu];
	}
#endif

	smc(fc_work->data);

#ifdef TBASE_CORE_SWITCHER
	if (cpu_swap) {
		if (fc_generic->as_out.ret == 0) {
			active_cpu = new_cpu;
			pr_info("MobiCore: CoreSwap ok cpu%d -> cpu%u (MPIDR 0x%x)\n",
				raw_smp_processor_id(), active_cpu,
				cpu_id[active_cpu]);
			set_cpus_allowed_ptr(fastcall_worker->task,
					     cpumask_of(active_cpu));
		} else {
			pr_warn("MobiCore: CoreSwap failed cpu%d -> cpu%u (mpidr=0x%x ret=0x%x)\n",
				raw_smp_processor_id(), new_cpu,
				fc_generic->as_in.param[0],
				fc_generic->as_out.ret);
		}
	}
#endif
}

#ifdef DUMP_TBASE_HALT_STATUS
static void mc_info_ext(uint32_t ext_info_id, uint32_t *ext_info)
{
	union mc_fc_info fc_info;

	memset(&fc_info, 0, sizeof(fc_info));
	fc_info.as_in.cmd = MC_FC_INFO;
	fc_info.as_in.ext_info_id = ext_info_id;
	mc_fastcall(&fc_info.as_generic);
	*ext_info = fc_info.as_out.ext_info;
}

static void mc_dump_halt_status(uint32_t *flag, uint32_t *halt_code,
				uint32_t *fault_thread, uint8_t *uuid)
{
	uint32_t ext_info, ext_info1;
	uint8_t ext_info_uuid[UUID_LENGTH] = { 0 };

	pr_err("MobiCore: Dump <t-base internal status:\n");
	mc_info_ext(MC_EXT_INFO_ID_FLAGS, &ext_info);
	pr_err("MobiCore:   Flag = 0x%08x\n", ext_info);
	*flag = ext_info;
	mc_info_ext(MC_EXT_INFO_ID_HALT_CODE, &ext_info);
	pr_err("MobiCore:   Halt code = 0x%08x\n", ext_info);
	*halt_code = ext_info;
	mc_info_ext(MC_EXT_INFO_ID_HALT_IP, &ext_info);
	pr_err("MobiCore:   Halt IP = 0x%08x\n", ext_info);

	mc_info_ext(MC_EXT_INFO_ID_FAULT_CNT, &ext_info);
	pr_err("MobiCore:   Fault cnt = 0x%08x\n", ext_info);
	mc_info_ext(MC_EXT_INFO_ID_FAULT_CAUSE, &ext_info);
	pr_err("MobiCore:   Fault cause = 0x%08x\n", ext_info);
	mc_info_ext(MC_EXT_INFO_ID_FAULT_META, &ext_info);
	pr_err("MobiCore:   Fault meta = 0x%08x\n", ext_info);
	mc_info_ext(MC_EXT_INFO_ID_FAULT_THREAD, &ext_info);
	pr_err("MobiCore:   Fault thread = 0x%08x\n", ext_info);
	*fault_thread = ext_info;
	mc_info_ext(MC_EXT_INFO_ID_FAULT_IP, &ext_info);
	pr_err("MobiCore:   Fault IP = 0x%08x\n", ext_info);
	mc_info_ext(MC_EXT_INFO_ID_FAULT_SP, &ext_info);
	pr_err("MobiCore:   Fault SP = 0x%08x\n", ext_info);

	mc_info_ext(MC_EXT_INFO_ID_FAULT_ARCH_DFSR, &ext_info);
	pr_err("MobiCore:   DFSR = 0x%08x\n", ext_info);
	mc_info_ext(MC_EXT_INFO_ID_FAULT_ARCH_DFAR, &ext_info);
	pr_err("MobiCore:   DFAR = 0x%08x\n", ext_info);
	mc_info_ext(MC_EXT_INFO_ID_FAULT_ARCH_IFSR, &ext_info);
	pr_err("MobiCore:   IFSR = 0x%08x\n", ext_info);
	mc_info_ext(MC_EXT_INFO_ID_FAULT_ARCH_IFAR, &ext_info);
	pr_err("MobiCore:   IFAR = 0x%08x\n", ext_info);

	mc_info_ext(MC_EXT_INFO_ID_MC_EXC_UUID_0, (uint32_t *)&ext_info_uuid[0]);
	mc_info_ext(MC_EXT_INFO_ID_MC_EXC_UUID_1, (uint32_t *)&ext_info_uuid[4]);
	mc_info_ext(MC_EXT_INFO_ID_MC_EXC_UUID_2, (uint32_t *)&ext_info_uuid[8]);
	mc_info_ext(MC_EXT_INFO_ID_MC_EXC_UUID_3, (uint32_t *)&ext_info_uuid[12]);
	pr_err("MobiCore:   ExcH UUID = %*phN\n", UUID_LENGTH, ext_info_uuid);
	memcpy(uuid, ext_info_uuid, UUID_LENGTH);

	mc_info_ext(39, &ext_info);
	mc_info_ext(40, &ext_info1);
	pr_err("MobiCore:   Last ctx switch = 0x%08x -> 0x%08x\n", ext_info, ext_info1);
}
#endif

int mc_info(uint32_t ext_info_id, uint32_t *state, uint32_t *ext_info)
{
	int ret;
	union mc_fc_info fc_info;
#ifdef DUMP_TBASE_HALT_STATUS
	uint32_t flag = 0, halt_code = 0, fault_thread = 0;
	uint8_t uuid[UUID_LENGTH] = { 0 };
#endif

	memset(&fc_info, 0, sizeof(fc_info));
	fc_info.as_in.cmd = MC_FC_INFO;
	fc_info.as_in.ext_info_id = ext_info_id;

	MCDRV_DBG(mcd, "<- cmd=0x%08x, ext_info_id=0x%08x",
		  fc_info.as_in.cmd, fc_info.as_in.ext_info_id);

	mc_fastcall(&fc_info.as_generic);

	MCDRV_DBG(mcd, "-> r=0x%08x ret=0x%08x state=0x%08x ext_info=0x%08x",
		  fc_info.as_out.resp, fc_info.as_out.ret,
		  fc_info.as_out.state, fc_info.as_out.ext_info);

	ret = convert_fc_ret(fc_info.as_out.ret);
	*state = fc_info.as_out.state;
	*ext_info = fc_info.as_out.ext_info;

#ifdef DUMP_TBASE_HALT_STATUS
	if ((*state == MC_STATUS_HALT) ||
	    ((ext_info_id == 1) && (*ext_info & SYS_STATE_HALT))) {
		MCDRV_DBG_ERROR(mcd, "<t-base HALT detected in secure world (NOT panicking Linux)!");
		mc_dump_halt_status(&flag, &halt_code, &fault_thread, uuid);
		return -EFAULT;
	}
#endif
	return ret;
}

#ifdef TBASE_CORE_SWITCHER
uint32_t mc_active_core(void)
{
	return active_cpu;
}

static int __mc_switch_core(uint32_t core_num)
{
	union mc_fc_swich_core fc_switch_core;

	if (core_num >= COUNT_OF_CPUS || !cpu_online(core_num))
		return -EINVAL;

	if (core_num == active_cpu)
		return 0;

	memset(&fc_switch_core, 0, sizeof(fc_switch_core));
	fc_switch_core.as_in.cmd = MC_FC_SWITCH_CORE;
	fc_switch_core.as_in.core_id = core_num;

	pr_info("MobiCore: switching core %u -> %u\n", active_cpu, core_num);
	mc_fastcall(&fc_switch_core.as_generic);

	return convert_fc_ret(fc_switch_core.as_out.ret);
}

int mc_switch_core(uint32_t core_num)
{
	int ret;

	mutex_lock(&ctx->core_switch_lock);
	ret = __mc_switch_core(core_num);
	mutex_unlock(&ctx->core_switch_lock);
	return ret;
}
#endif

int mc_yield(void)
{
	union fc_generic yield;

	memset(&yield, 0, sizeof(yield));
	yield.as_in.cmd = MC_SMC_N_YIELD;
	mc_fastcall(&yield);
	return convert_fc_ret(yield.as_out.ret);
}

int mc_nsiq(void)
{
	union fc_generic nsiq;

	memset(&nsiq, 0, sizeof(nsiq));
	nsiq.as_in.cmd = MC_SMC_N_SIQ;
	mc_fastcall(&nsiq);
	return convert_fc_ret(nsiq.as_out.ret);
}

int _nsiq(void)
{
	union fc_generic nsiq;

	memset(&nsiq, 0, sizeof(nsiq));
	nsiq.as_in.cmd = MC_SMC_N_SIQ;
	_smc(&nsiq);
	return convert_fc_ret(nsiq.as_out.ret);
}

int mc_init(phys_addr_t base, uint32_t nq_length,
	    uint32_t mcp_offset, uint32_t mcp_length)
{
	union mc_fc_init fc_init;
	uint64_t base_addr = (uint64_t)base;
	uint32_t base_high = (uint32_t)(base_addr >> 32);

	memset(&fc_init, 0, sizeof(fc_init));
	fc_init.as_in.cmd = MC_FC_INIT;
	fc_init.as_in.base = (uint32_t)base_addr;
	fc_init.as_in.nq_info = ((base_high & 0xFFFF) << 16) | (nq_length & 0xFFFF);
	fc_init.as_in.mcp_info = (mcp_offset << 16) | (mcp_length & 0xFFFF);

	MCDRV_DBG(mcd, "cmd=0x%08x base=0x%08x nq_info=0x%08x mcp_info=0x%08x",
		  fc_init.as_in.cmd, fc_init.as_in.base,
		  fc_init.as_in.nq_info, fc_init.as_in.mcp_info);
	mc_fastcall(&fc_init.as_generic);
	MCDRV_DBG(mcd, "out resp=0x%08x ret=0x%08x",
		  fc_init.as_out.resp, fc_init.as_out.ret);

	return convert_fc_ret(fc_init.as_out.ret);
}

uint32_t mc_get_version(void)
{
	return MC_VERSION(MCDRVMODULEAPI_VERSION_MAJOR,
			  MCDRVMODULEAPI_VERSION_MINOR);
}
