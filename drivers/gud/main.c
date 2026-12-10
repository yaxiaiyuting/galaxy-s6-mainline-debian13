// SPDX-License-Identifier: GPL-2.0
/*
 * MobiCore Driver Kernel Module (Linux 7.4 port for Exynos 7420 / SM-G9209).
 */
#include <linux/miscdevice.h>
#include <linux/interrupt.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/kthread.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/ioctl.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/completion.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/cdev.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/irqdomain.h>
#include <linux/uaccess.h>
#include <net/net_namespace.h>
#include <net/sock.h>
#include <net/tcp_states.h>
#include <net/af_unix.h>

#include "main.h"
#include "fastcall.h"
#include "arm.h"
#include "mem.h"
#include "ops.h"
#include "pm.h"
#include "debug.h"
#include "logging.h"
#include "build_tag.h"

struct device *mcd;

#define MC_DEV_MAX 2

static dev_t mc_dev_admin, mc_dev_user;
static struct cdev mc_admin_cdev, mc_user_cdev;
static struct class *mc_device_class;
static unsigned int mc_ssiq_irq;
static struct mc_context ctx;

static bool switch_core_on_init;
module_param(switch_core_on_init, bool, 0444);
MODULE_PARM_DESC(switch_core_on_init, "Migrate t-base to NONBOOT_LITTLE_CORE on init");

static struct mc_instance *get_instance(struct file *file)
{
	return (struct mc_instance *)(file->private_data);
}

uint32_t mc_get_new_handle(void)
{
	uint32_t handle;
	struct mc_buffer *buffer;

	mutex_lock(&ctx.cont_bufs_lock);
retry:
	handle = atomic_inc_return(&ctx.handle_counter);
	if ((handle << (PAGE_SHIFT + 1)) == 0) {
		atomic_set(&ctx.handle_counter, 1);
		handle = 1;
	}
	list_for_each_entry(buffer, &ctx.cont_bufs, list) {
		if (buffer->handle == handle)
			goto retry;
	}
	mutex_unlock(&ctx.cont_bufs_lock);
	return handle;
}

static inline void free_contiguous_pages(void *addr, unsigned int order)
{
	free_pages((unsigned long)addr, order);
}

static int free_buffer(struct mc_buffer *buffer)
{
	if (buffer->handle == 0 || !buffer->addr)
		return -EINVAL;

	if (!atomic_dec_and_test(&buffer->usage))
		return 0;

	list_del(&buffer->list);
	free_contiguous_pages(buffer->addr, buffer->order);
	kfree(buffer);
	return 0;
}

static int mc_find_cont_wsm_addr(struct mc_instance *instance, void *uaddr,
				 void **addr, uint32_t len)
{
	int ret = -EINVAL;
	struct mc_buffer *buffer;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;

	mutex_lock(&instance->lock);
	mutex_lock(&ctx.cont_bufs_lock);
	list_for_each_entry(buffer, &ctx.cont_bufs, list) {
		if (buffer->uaddr == uaddr && buffer->len == len) {
			*addr = buffer->addr;
			ret = 0;
			break;
		}
	}
	mutex_unlock(&ctx.cont_bufs_lock);
	mutex_unlock(&instance->lock);
	return ret;
}

bool mc_check_owner_fd(struct mc_instance *instance, int32_t fd)
{
	struct file *fp;
	struct socket *sock;
	struct sock *s;
	struct task_struct *peer = NULL;
	struct pid *peer_pid = NULL;
	bool ret = false;
	int err = 0;

	if (!instance)
		return false;

	if (is_daemon(instance))
		return true;

	fp = fget_raw(fd);
	if (!fp)
		return false;

	sock = sock_from_file(fp);
	if (sock && sock->sk && sock->ops && sock->ops->family == PF_UNIX) {
		s = sock->sk;
		spin_lock(&s->sk_peer_lock);
		peer_pid = get_pid(s->sk_peer_pid[PIDTYPE_TGID] ?:
				   s->sk_peer_pid[PIDTYPE_PID]);
		spin_unlock(&s->sk_peer_lock);
	}
	fput(fp);

	if (!peer_pid) {
		MCDRV_DBG(mcd, "Owner peer_pid not found for fd=%d", fd);
		return false;
	}

	peer = get_pid_task(peer_pid, PIDTYPE_PID);
	if (!peer)
		peer = get_pid_task(peer_pid, PIDTYPE_TGID);
	put_pid(peer_pid);
	if (!peer) {
		MCDRV_DBG(mcd, "Owner task not found for fd=%d", fd);
		return false;
	}

	task_lock(peer);
	if (peer->files) {
		struct fdtable *fdt;
		unsigned int i;

		rcu_read_lock();
		fdt = files_fdtable(peer->files);
		for (i = 0; i < fdt->max_fds; i++) {
			struct file *pf = rcu_dereference(fdt->fd[i]);
			if (pf && pf->private_data == instance) {
				ret = true;
				break;
			}
		}
		rcu_read_unlock();
	}
	task_unlock(peer);
	put_task_struct(peer);

	(void)err;
	if (!ret)
		MCDRV_DBG(mcd, "Owner instance not matched for fd=%d", fd);
	return ret;
}

static int mc_find_cont_wsm(struct mc_instance *instance, uint32_t handle,
			    int32_t fd, phys_addr_t *phys, uint32_t *len)
{
	int ret = -EINVAL;
	struct mc_buffer *buffer;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (WARN_ON(!is_daemon(instance)))
		return -EPERM;

	mutex_lock(&instance->lock);
	mutex_lock(&ctx.cont_bufs_lock);
	list_for_each_entry(buffer, &ctx.cont_bufs, list) {
		if (buffer->handle == handle) {
			if (mc_check_owner_fd(buffer->instance, fd)) {
				*phys = buffer->phys;
				*len = buffer->len;
				ret = 0;
			}
			break;
		}
	}
	mutex_unlock(&ctx.cont_bufs_lock);
	mutex_unlock(&instance->lock);
	return ret;
}

static int __free_buffer(struct mc_instance *instance, uint32_t handle,
			 bool unlock)
{
	int ret = 0;
	struct mc_buffer *buffer;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;

	mutex_lock(&ctx.cont_bufs_lock);
	list_for_each_entry(buffer, &ctx.cont_bufs, list) {
		if (buffer->handle == handle)
			goto found_buffer;
	}
	ret = -EINVAL;
	goto err;

found_buffer:
	if (!is_daemon(instance) && buffer->instance != instance) {
		ret = -EPERM;
		goto err;
	}
	mutex_unlock(&ctx.cont_bufs_lock);

	if (!unlock && buffer->uaddr != NULL) {
		ret = vm_munmap((unsigned long)buffer->uaddr, buffer->len);
		if (ret < 0) {
			MCDRV_DBG_ERROR(mcd, "Memory can't be unmapped (%d)", ret);
			return -EINVAL;
		}
	}

	mutex_lock(&ctx.cont_bufs_lock);
	list_for_each_entry(buffer, &ctx.cont_bufs, list) {
		if (buffer->handle == handle)
			goto del_buffer;
	}
	ret = -EINVAL;
	goto err;

del_buffer:
	if (is_daemon(instance) || buffer->instance == instance)
		ret = free_buffer(buffer);
	else
		ret = -EPERM;
err:
	mutex_unlock(&ctx.cont_bufs_lock);
	return ret;
}

int mc_free_buffer(struct mc_instance *instance, uint32_t handle)
{
	int ret;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;

	mutex_lock(&instance->lock);
	ret = __free_buffer(instance, handle, false);
	mutex_unlock(&instance->lock);
	return ret;
}

int mc_get_buffer(struct mc_instance *instance,
		  struct mc_buffer **buffer, unsigned long len)
{
	struct mc_buffer *cbuffer;
	void *addr;
	phys_addr_t phys;
	unsigned int order;
	int ret = 0;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (len == 0)
		return -ENOMEM;

	order = get_order(len);
	if (order > MAX_PAGE_ORDER)
		return -ENOMEM;

	if (mutex_lock_interruptible(&instance->lock))
		return -ERESTARTSYS;

	cbuffer = kzalloc(sizeof(*cbuffer), GFP_KERNEL);
	if (!cbuffer) {
		ret = -ENOMEM;
		goto end;
	}

	addr = (void *)__get_free_pages(GFP_USER | __GFP_ZERO, order);
	if (!addr) {
		ret = -ENOMEM;
		goto end;
	}

	phys = virt_to_phys(addr);
	cbuffer->handle = mc_get_new_handle();
	cbuffer->phys = phys;
	cbuffer->addr = addr;
	cbuffer->order = order;
	cbuffer->len = len;
	cbuffer->instance = instance;
	cbuffer->uaddr = NULL;
	atomic_set(&cbuffer->usage, 1);

	INIT_LIST_HEAD(&cbuffer->list);
	mutex_lock(&ctx.cont_bufs_lock);
	list_add(&cbuffer->list, &ctx.cont_bufs);
	mutex_unlock(&ctx.cont_bufs_lock);

	*buffer = cbuffer;
end:
	if (ret)
		kfree(cbuffer);
	mutex_unlock(&instance->lock);
	return ret;
}

static int __lock_buffer(struct mc_instance *instance, uint32_t handle)
{
	int ret = -EINVAL;
	struct mc_buffer *buffer;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (WARN_ON(!is_daemon(instance)))
		return -EPERM;

	mutex_lock(&ctx.cont_bufs_lock);
	list_for_each_entry(buffer, &ctx.cont_bufs, list) {
		if (buffer->handle == handle) {
			atomic_inc(&buffer->usage);
			ret = 0;
			break;
		}
	}
	mutex_unlock(&ctx.cont_bufs_lock);
	return ret;
}

static phys_addr_t get_mci_base_phys(unsigned int len)
{
	unsigned int order;

	if (ctx.mci_base.phys)
		return ctx.mci_base.phys;

	order = get_order(len);
	ctx.mcp = NULL;
	ctx.mci_base.order = order;
	ctx.mci_base.addr = (void *)__get_free_pages(GFP_USER | __GFP_ZERO, order);
	ctx.mci_base.len = (1U << order) * PAGE_SIZE;
	if (!ctx.mci_base.addr) {
		memset(&ctx.mci_base, 0, sizeof(ctx.mci_base));
		return 0;
	}
	ctx.mci_base.phys = virt_to_phys(ctx.mci_base.addr);
	return ctx.mci_base.phys;
}

int mc_register_wsm_mmu(struct mc_instance *instance,
			void *buffer, uint32_t len,
			uint32_t *handle, phys_addr_t *phys)
{
	int ret = 0;
	struct mc_mmu_table *table = NULL;
	struct task_struct *task = current;
	void *kbuff = NULL;
	uint32_t index, nb_of_1mb_section;
	uint64_t *mmu_table = NULL;
	unsigned int offset, page_number, tmp_len;
	unsigned int *handles = NULL;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (len == 0)
		return -EINVAL;

	offset = (unsigned int)(((unsigned long)buffer) & ~PAGE_MASK);
	page_number = (offset + len) / PAGE_SIZE;
	if (((offset + len) & ~PAGE_MASK) != 0)
		page_number++;

	nb_of_1mb_section = (page_number * PAGE_SIZE) / SZ_1M;
	if (((page_number * PAGE_SIZE) & (SZ_1M - 1)) != 0)
		nb_of_1mb_section++;

	if (nb_of_1mb_section > SZ_4K / sizeof(uint64_t))
		return -ENOMEM;

	if (nb_of_1mb_section > 1) {
		if (!is_daemon(instance))
			return -EPERM;
		mmu_table = (uint64_t *)get_zeroed_page(GFP_KERNEL);
		if (!mmu_table)
			return -ENOMEM;
	}

	if (!mc_find_cont_wsm_addr(instance, buffer, &kbuff, len)) {
		buffer = kbuff;
		task = NULL;
	}

	handles = kcalloc(nb_of_1mb_section, sizeof(unsigned int), GFP_KERNEL);
	if (!handles) {
		ret = -ENOMEM;
		goto err;
	}

	tmp_len = (len + offset > SZ_1M) ? (SZ_1M - offset) : len;
	for (index = 0; index < nb_of_1mb_section; index++) {
		table = mc_alloc_mmu_table(instance, task, buffer, tmp_len, 0);
		if (IS_ERR(table)) {
			ret = -EINVAL;
			goto err;
		}
		handles[index] = table->handle;
		if (mmu_table)
			mmu_table[index] = table->phys;

		buffer += tmp_len;
		len -= tmp_len;
		tmp_len = (len > SZ_1M) ? SZ_1M : len;
	}

	if (mmu_table) {
		table = mc_alloc_mmu_table(instance, NULL, mmu_table,
					   nb_of_1mb_section * sizeof(uint64_t),
					   MC_MMU_TABLE_TYPE_WSM_FAKE_L1);
		if (IS_ERR(table)) {
			ret = -EINVAL;
			goto err;
		}
	}

	*handle = table->handle;
	*phys = is_daemon(instance) ? table->phys : 0;
	kfree(handles);
	return 0;

err:
	if (handles) {
		for (index = 0; index < nb_of_1mb_section; index++)
			if (handles[index])
				mc_free_mmu_table(instance, handles[index]);
		kfree(handles);
	}
	if (mmu_table)
		free_page((unsigned long)mmu_table);
	return ret;
}

int mc_unregister_wsm_mmu(struct mc_instance *instance, uint32_t handle)
{
	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	mc_free_mmu_table(instance, handle);
	return 0;
}

static int mc_lock_handle(struct mc_instance *instance, uint32_t handle)
{
	int ret;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (WARN_ON(!is_daemon(instance)))
		return -EPERM;

	mutex_lock(&instance->lock);
	ret = mc_lock_mmu_table(instance, handle);
	if (ret == -EINVAL)
		ret = __lock_buffer(instance, handle);
	mutex_unlock(&instance->lock);
	return ret;
}

static int mc_unlock_handle(struct mc_instance *instance, uint32_t handle)
{
	int ret;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (WARN_ON(!is_daemon(instance)))
		return -EPERM;

	mutex_lock(&instance->lock);
	ret = mc_free_mmu_table(instance, handle);
	if (ret == -EINVAL)
		ret = __free_buffer(instance, handle, true);
	mutex_unlock(&instance->lock);
	return ret;
}

static phys_addr_t mc_find_wsm_mmu(struct mc_instance *instance,
				   uint32_t handle, int32_t fd)
{
	if (WARN(!instance, "No instance data available") ||
	    WARN_ON(!is_daemon(instance)))
		return 0;

	return mc_find_mmu_table(handle, fd);
}

static int mc_clean_wsm_mmu(struct mc_instance *instance)
{
	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (WARN_ON(!is_daemon(instance)))
		return -EPERM;

	mc_clean_mmu_tables();
	return 0;
}

static int mc_fd_mmap(struct file *file, struct vm_area_struct *vmarea)
{
	struct mc_instance *instance = get_instance(file);
	unsigned long len = vmarea->vm_end - vmarea->vm_start;
	uint32_t handle = vmarea->vm_pgoff;
	struct mc_buffer *buffer = NULL;
	int ret = 0;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (len == 0)
		return -ENOMEM;

	if (handle) {
		mutex_lock(&ctx.cont_bufs_lock);
		list_for_each_entry(buffer, &ctx.cont_bufs, list) {
			if (buffer->handle == handle &&
			    buffer->instance == instance) {
				if (buffer->len > len)
					break;
				if (!buffer->uaddr)
					goto found;
				break;
			}
		}
		mutex_unlock(&ctx.cont_bufs_lock);
		MCDRV_DBG_ERROR(mcd, "handle %u not found", handle);
		return -EINVAL;
found:
		buffer->uaddr = (void *)vmarea->vm_start;
		vm_flags_set(vmarea, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
		ret = remap_pfn_range(vmarea, vmarea->vm_start,
				      page_to_pfn(virt_to_page(buffer->addr)),
				      buffer->len, vmarea->vm_page_prot);
		if (ret)
			buffer->uaddr = NULL;
		mutex_unlock(&ctx.cont_bufs_lock);
	} else {
		if (!is_daemon(instance))
			return -EPERM;
		if (!ctx.mci_base.addr)
			return -EFAULT;
		if (len != ctx.mci_base.len)
			return -EINVAL;

		vm_flags_set(vmarea, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
		ret = remap_pfn_range(vmarea, vmarea->vm_start,
				      page_to_pfn(virt_to_page(ctx.mci_base.addr)),
				      len, vmarea->vm_page_prot);
	}
	return ret;
}

static inline int ioctl_check_pointer(unsigned int cmd, void __user *uarg)
{
	if ((_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) &&
	    !access_ok(uarg, _IOC_SIZE(cmd)))
		return -EFAULT;
	return 0;
}

static long mc_fd_user_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct mc_instance *instance = get_instance(file);
	void __user *uarg = (void __user *)arg;
	int ret = -EINVAL;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (ioctl_check_pointer(cmd, uarg))
		return -EFAULT;

	switch (cmd) {
	case MC_IO_FREE:
		ret = mc_free_buffer(instance, (uint32_t)arg);
		break;

	case MC_IO_REG_WSM: {
		struct mc_ioctl_reg_wsm reg;
		phys_addr_t phys = 0;

		if (copy_from_user(&reg, uarg, sizeof(reg)))
			return -EFAULT;

		ret = mc_register_wsm_mmu(instance,
					  (void *)(uintptr_t)reg.buffer,
					  reg.len, &reg.handle, &phys);
		reg.table_phys = phys;
		if (!ret && copy_to_user(uarg, &reg, sizeof(reg))) {
			ret = -EFAULT;
			mc_unregister_wsm_mmu(instance, reg.handle);
		}
		break;
	}
	case MC_COMPAT_REG_WSM: {
		struct mc_compat_ioctl_reg_wsm reg;
		phys_addr_t phys = 0;

		if (copy_from_user(&reg, uarg, sizeof(reg)))
			return -EFAULT;

		ret = mc_register_wsm_mmu(instance,
					  (void *)(uintptr_t)reg.buffer,
					  reg.len, &reg.handle, &phys);
		reg.table_phys = phys;
		if (!ret && copy_to_user(uarg, &reg, sizeof(reg))) {
			ret = -EFAULT;
			mc_unregister_wsm_mmu(instance, reg.handle);
		}
		break;
	}
	case MC_IO_UNREG_WSM:
		ret = mc_unregister_wsm_mmu(instance, (uint32_t)arg);
		break;

	case MC_IO_VERSION:
		ret = put_user(mc_get_version(), (uint32_t __user *)uarg);
		break;

	case MC_IO_MAP_WSM: {
		struct mc_ioctl_map map;
		struct mc_buffer *buffer = NULL;

		if (copy_from_user(&map, uarg, sizeof(map)))
			return -EFAULT;

		if (mc_get_buffer(instance, &buffer, map.len))
			return -EFAULT;

		map.handle = buffer->handle;
		map.phys_addr = (uint64_t)buffer->handle << PAGE_SHIFT;
		map.reused = 0;
		ret = copy_to_user(uarg, &map, sizeof(map)) ? -EFAULT : 0;
		break;
	}
	default:
		MCDRV_DBG_ERROR(mcd, "unsupported user ioctl cmd=0x%x", cmd);
		ret = -ENOIOCTLCMD;
		break;
	}

#ifdef MC_MEM_TRACES
	mobicore_log_read();
#endif
	return ret;
}

static long mc_fd_admin_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	struct mc_instance *instance = get_instance(file);
	void __user *uarg = (void __user *)arg;
	int ret = -EINVAL;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (WARN_ON(!is_daemon(instance)))
		return -EPERM;
	if (ioctl_check_pointer(cmd, uarg))
		return -EFAULT;

	switch (cmd) {
	case MC_IO_INIT: {
		struct mc_ioctl_init init;

		ctx.mcp = NULL;
		if (!ctx.mci_base.phys) {
			MCDRV_DBG_ERROR(mcd, "Cannot init MobiCore without MCI!");
			return -EINVAL;
		}
		if (copy_from_user(&init, uarg, sizeof(init)))
			return -EFAULT;

		ctx.mcp = ctx.mci_base.addr + init.mcp_offset;
		ret = mc_init(ctx.mci_base.phys, init.nq_length,
			      init.mcp_offset, init.mcp_length);
		break;
	}
	case MC_IO_INFO: {
		struct mc_ioctl_info info;

		if (copy_from_user(&info, uarg, sizeof(info)))
			return -EFAULT;

		ret = mc_info(info.ext_info_id, &info.state, &info.ext_info);
		if (!ret && copy_to_user(uarg, &info, sizeof(info)))
			ret = -EFAULT;
		break;
	}
	case MC_IO_YIELD:
		ret = mc_yield();
		break;
	case MC_IO_NSIQ:
		ret = mc_nsiq();
		break;
	case MC_IO_LOCK_WSM:
		ret = mc_lock_handle(instance, (uint32_t)arg);
		break;
	case MC_IO_UNLOCK_WSM:
		ret = mc_unlock_handle(instance, (uint32_t)arg);
		break;
	case MC_IO_CLEAN_WSM:
		ret = mc_clean_wsm_mmu(instance);
		break;
	case MC_IO_RESOLVE_WSM: {
		phys_addr_t phys;
		struct mc_ioctl_resolv_wsm wsm;

		if (copy_from_user(&wsm, uarg, sizeof(wsm)))
			return -EFAULT;
		phys = mc_find_wsm_mmu(instance, wsm.handle, wsm.fd);
		if (!phys)
			return -EINVAL;
		wsm.phys = phys;
		ret = copy_to_user(uarg, &wsm, sizeof(wsm)) ? -EFAULT : 0;
		break;
	}
	case MC_IO_RESOLVE_CONT_WSM: {
		struct mc_ioctl_resolv_cont_wsm cont_wsm;
		phys_addr_t phys = 0;
		uint32_t len = 0;

		if (copy_from_user(&cont_wsm, uarg, sizeof(cont_wsm)))
			return -EFAULT;
		ret = mc_find_cont_wsm(instance, cont_wsm.handle, cont_wsm.fd,
				       &phys, &len);
		if (!ret) {
			cont_wsm.phys = phys;
			cont_wsm.length = len;
			if (copy_to_user(uarg, &cont_wsm, sizeof(cont_wsm)))
				ret = -EFAULT;
		}
		break;
	}
	case MC_IO_MAP_MCI: {
		struct mc_ioctl_map map;
		phys_addr_t phys_addr;

		if (copy_from_user(&map, uarg, sizeof(map)))
			return -EFAULT;
		map.reused = (ctx.mci_base.phys != 0);
		phys_addr = get_mci_base_phys(map.len);
		if (!phys_addr)
			return -EFAULT;
		map.phys_addr = 0;
		ret = copy_to_user(uarg, &map, sizeof(map)) ? -EFAULT : 0;
		break;
	}
	case MC_IO_LOG_SETUP:
#ifdef MC_MEM_TRACES
		ret = mobicore_log_setup();
#else
		ret = 0;
#endif
		break;
	default:
		ret = mc_fd_user_ioctl(file, cmd, arg);
		break;
	}

#ifdef MC_MEM_TRACES
	mobicore_log_read();
#endif
	return ret;
}

static ssize_t mc_fd_read(struct file *file, char __user *buffer,
			  size_t buffer_len, loff_t *pos)
{
	int ssiq_counter;
	struct mc_instance *instance = get_instance(file);

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;
	if (WARN_ON(!is_daemon(instance)))
		return -EPERM;
	if (buffer_len < sizeof(unsigned int))
		return -EINVAL;

	for (;;) {
		if (wait_for_completion_interruptible(&ctx.isr_comp))
			return -ERESTARTSYS;

		ssiq_counter = atomic_read(&ctx.isr_counter);
		if (ssiq_counter != ctx.evt_counter) {
			ctx.evt_counter = ssiq_counter;
			break;
		}
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (signal_pending(current))
			return -ERESTARTSYS;
	}

	if (copy_to_user(buffer, &ctx.evt_counter, sizeof(unsigned int)))
		return -EFAULT;
	return sizeof(unsigned int);
}

struct mc_instance *mc_alloc_instance(void)
{
	struct mc_instance *instance;

	instance = kzalloc(sizeof(*instance), GFP_KERNEL);
	if (!instance)
		return NULL;
	instance->handle = atomic_inc_return(&ctx.instance_counter);
	mutex_init(&instance->lock);
	return instance;
}

int mc_release_instance(struct mc_instance *instance)
{
	struct mc_buffer *buffer, *tmp;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;

	mutex_lock(&instance->lock);
	mc_clear_mmu_tables(instance);

	mutex_lock(&ctx.cont_bufs_lock);
	list_for_each_entry_safe(buffer, tmp, &ctx.cont_bufs, list) {
		if (buffer->instance == instance) {
			buffer->instance = NULL;
			free_buffer(buffer);
		}
	}
	mutex_unlock(&ctx.cont_bufs_lock);
	mutex_unlock(&instance->lock);
	kfree(instance);
	return 0;
}

static int mc_fd_user_open(struct inode *inode, struct file *file)
{
	struct mc_instance *instance = mc_alloc_instance();

	if (!instance)
		return -ENOMEM;
	file->private_data = instance;
	return 0;
}

static int mc_fd_admin_open(struct inode *inode, struct file *file)
{
	struct mc_instance *instance;

	pr_info("MobiCore: /dev/mobicore opened by PID(%d) comm(%s)\n",
		current->pid, current->comm);

	if (ctx.daemon_inst) {
		MCDRV_DBG_ERROR(mcd, "Daemon is already connected");
		return -EPERM;
	}
	if (mc_fd_user_open(inode, file))
		return -ENOMEM;

	instance = get_instance(file);
	ctx.daemon_inst = instance;
	ctx.daemon = current;
	instance->admin = true;
	init_completion(&ctx.isr_comp);
	ctx.evt_counter = atomic_read(&ctx.isr_counter);
	return 0;
}

static int mc_fd_release(struct inode *inode, struct file *file)
{
	struct mc_instance *instance = get_instance(file);

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;

	if (is_daemon(instance)) {
		pr_info("MobiCore: /dev/mobicore closed by PID(%d) comm(%s)\n",
			current->pid, current->comm);
		ctx.daemon_inst = NULL;
		ctx.daemon = NULL;
	}
	return mc_release_instance(instance);
}

static irqreturn_t mc_ssiq_isr(int intr, void *context)
{
	atomic_inc(&ctx.isr_counter);
	complete(&ctx.isr_comp);
#ifdef MC_MEM_TRACES
	mobicore_log_read();
#endif
	return IRQ_HANDLED;
}

static const struct file_operations mc_admin_fops = {
	.owner		= THIS_MODULE,
	.open		= mc_fd_admin_open,
	.release	= mc_fd_release,
	.unlocked_ioctl	= mc_fd_admin_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= mc_fd_admin_ioctl,
#endif
	.mmap		= mc_fd_mmap,
	.read		= mc_fd_read,
};

static const struct file_operations mc_user_fops = {
	.owner		= THIS_MODULE,
	.open		= mc_fd_user_open,
	.release	= mc_fd_release,
	.unlocked_ioctl	= mc_fd_user_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= mc_fd_user_ioctl,
#endif
	.mmap		= mc_fd_mmap,
};

static char *mc_devnode(const struct device *dev, umode_t *mode)
{
	if (mode) {
		if (MINOR(dev->devt) == 1)
			*mode = 0666;
		else
			*mode = 0660;
	}
	return NULL;
}

static int create_devices(void)
{
	struct device *dev_admin, *dev_user;
	int ret;

	cdev_init(&mc_admin_cdev, &mc_admin_fops);
	cdev_init(&mc_user_cdev, &mc_user_fops);

	mc_device_class = class_create("mobicore");
	if (IS_ERR(mc_device_class))
		return PTR_ERR(mc_device_class);
	mc_device_class->devnode = mc_devnode;

	ret = alloc_chrdev_region(&mc_dev_admin, 0, MC_DEV_MAX, "mobicore");
	if (ret < 0)
		goto err_class;
	mc_dev_user = MKDEV(MAJOR(mc_dev_admin), 1);

	mc_admin_cdev.owner = THIS_MODULE;
	ret = cdev_add(&mc_admin_cdev, mc_dev_admin, 1);
	if (ret)
		goto err_region;

	dev_admin = device_create(mc_device_class, NULL, mc_dev_admin, NULL,
				  MC_ADMIN_DEVNODE);
	if (IS_ERR(dev_admin)) {
		ret = PTR_ERR(dev_admin);
		goto err_admin_cdev;
	}
	mcd = dev_admin;

	mc_user_cdev.owner = THIS_MODULE;
	ret = cdev_add(&mc_user_cdev, mc_dev_user, 1);
	if (ret)
		goto err_admin_dev;

	dev_user = device_create(mc_device_class, NULL, mc_dev_user, NULL,
				 MC_USER_DEVNODE);
	if (IS_ERR(dev_user)) {
		ret = PTR_ERR(dev_user);
		goto err_user_cdev;
	}
	return 0;

err_user_cdev:
	cdev_del(&mc_user_cdev);
err_admin_dev:
	device_destroy(mc_device_class, mc_dev_admin);
	mcd = NULL;
err_admin_cdev:
	cdev_del(&mc_admin_cdev);
err_region:
	unregister_chrdev_region(mc_dev_admin, MC_DEV_MAX);
err_class:
	class_destroy(mc_device_class);
	return ret;
}

static unsigned int map_gic_spi_irq(unsigned int spi_num)
{
	struct device_node *gic_np;
	struct irq_fwspec fwspec;
	unsigned int virq;

	gic_np = of_find_compatible_node(NULL, NULL, "arm,gic-400");
	if (!gic_np)
		gic_np = of_find_compatible_node(NULL, NULL, "arm,cortex-a15-gic");
	if (!gic_np) {
		pr_err("MobiCore: GIC DT node not found!\n");
		return 0;
	}

	fwspec.fwnode = of_fwnode_handle(gic_np);
	fwspec.param_count = 3;
	fwspec.param[0] = 0; /* GIC_SPI */
	fwspec.param[1] = spi_num;
	fwspec.param[2] = IRQ_TYPE_EDGE_RISING;

	virq = irq_create_fwspec_mapping(&fwspec);
	of_node_put(gic_np);
	return virq;
}

static int __init mobicore_init(void)
{
	int ret;
	uint32_t state = 0, ext_info = 0;

	pr_info("MobiCore Driver (Linux 7.4 port for Exynos 7420), API v%u.%u, %s\n",
		MCDRVMODULEAPI_VERSION_MAJOR, MCDRVMODULEAPI_VERSION_MINOR,
		MOBICORE_COMPONENT_BUILD_TAG);

	atomic_set(&ctx.handle_counter, 1);
	atomic_set(&ctx.instance_counter, 1);
	atomic_set(&ctx.isr_counter, 0);
	INIT_LIST_HEAD(&ctx.cont_bufs);
	mutex_init(&ctx.cont_bufs_lock);
	mutex_init(&ctx.core_switch_lock);
	init_completion(&ctx.isr_comp);
	memset(&ctx.mci_base, 0, sizeof(ctx.mci_base));

	ret = mc_fastcall_init(&ctx);
	if (ret)
		return ret;

	/* Verify t-base liveness via MC_FC_INFO(0) before requesting IRQ */
	ret = mc_info(0, &state, &ext_info);
	pr_info("MobiCore: initial MC_FC_INFO(0): ret=%d state=0x%x ext_info=0x%x\n",
		ret, state, ext_info);
	if (ret)
		goto err_fc;

	mc_ssiq_irq = map_gic_spi_irq(MC_INTR_SSIQ_SPI);
	if (!mc_ssiq_irq) {
		pr_err("MobiCore: failed to map GIC_SPI %u\n", MC_INTR_SSIQ_SPI);
		ret = -ENODEV;
		goto err_fc;
	}
	pr_info("MobiCore: mapped GIC_SPI %u -> virq %u\n",
		MC_INTR_SSIQ_SPI, mc_ssiq_irq);

	ret = request_irq(mc_ssiq_irq, mc_ssiq_isr, IRQF_TRIGGER_RISING,
			  MC_ADMIN_DEVNODE, &ctx);
	if (ret) {
		pr_err("MobiCore: request_irq(%u) failed (%d)\n", mc_ssiq_irq, ret);
		goto err_irq_map;
	}

	ret = create_devices();
	if (ret)
		goto err_irq;

	mc_init_mmu_tables();

	if (switch_core_on_init)
		mc_switch_core(NONBOOT_LITTLE_CORE);

	pr_info("MobiCore: initialized (/dev/mobicore, /dev/mobicore-user)\n");
	return 0;

err_irq:
	free_irq(mc_ssiq_irq, &ctx);
err_irq_map:
	irq_dispose_mapping(mc_ssiq_irq);
	mc_ssiq_irq = 0;
err_fc:
	mc_fastcall_destroy();
	return ret;
}

static void __exit mobicore_exit(void)
{
#ifdef MC_MEM_TRACES
	mobicore_log_free();
#endif
	mc_release_mmu_tables();
	device_destroy(mc_device_class, mc_dev_user);
	device_destroy(mc_device_class, mc_dev_admin);
	cdev_del(&mc_user_cdev);
	cdev_del(&mc_admin_cdev);
	unregister_chrdev_region(mc_dev_admin, MC_DEV_MAX);
	class_destroy(mc_device_class);
	if (mc_ssiq_irq) {
		free_irq(mc_ssiq_irq, &ctx);
		irq_dispose_mapping(mc_ssiq_irq);
		mc_ssiq_irq = 0;
	}
	mc_fastcall_destroy();
	pr_info("MobiCore: unloaded\n");
}

bool mc_sleep_ready(void)
{
	return true;
}

module_init(mobicore_init);
module_exit(mobicore_exit);
MODULE_AUTHOR("Trustonic Limited / SM-G9209 Linux 7.4 port");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("MobiCore / t-base-302A driver for Exynos 7420");
