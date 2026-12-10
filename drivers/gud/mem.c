// SPDX-License-Identifier: GPL-2.0
/*
 * MobiCore Driver WSM / LPAE MMU table management (Linux 7.4 port for Exynos 7420).
 */
#include "main.h"
#include "debug.h"
#include "mem.h"

#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/kthread.h>
#include <linux/pagemap.h>
#include <linux/device.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <asm/barrier.h>

#ifdef LPAE_SUPPORT
#define MMU_TYPE_PAGE	(3ULL << 0)
#define MMU_BUFFERABLE	(1ULL << 2)  /* AttrIndx[0] */
#define MMU_CACHEABLE	(1ULL << 3)  /* AttrIndx[1] */
#define MMU_NS		(1ULL << 5)
#define MMU_AP_RW_ALL	(1ULL << 6)  /* AP[2:1], RW, at any privilege level */
#define MMU_EXT_SHARED	(3ULL << 8)  /* SH[1:0], inner shareable */
#define MMU_EXT_AF	(1ULL << 10) /* Access Flag */
#define MMU_EXT_NG	(1ULL << 11)
#define MMU_EXT_XN	(1ULL << 54) /* XN */
#define MMU_PHYS_MASK	(((1ULL << 40) - 1) & ~((1ULL << 12) - 1))
#else
#error "Exynos 7420 requires LPAE_SUPPORT"
#endif

struct mc_mem_context mem_ctx;

static int lock_pages(struct task_struct *task, void *virt_start_page_addr,
		      int pages_no, struct page **pages)
{
	long locked_pages;

	if (!task || !task->mm)
		return -EINVAL;

	mmap_read_lock(task->mm);
	locked_pages = pin_user_pages_remote(
			task->mm,
			(unsigned long)virt_start_page_addr,
			pages_no,
			FOLL_WRITE | FOLL_LONGTERM,
			pages,
			NULL);
	mmap_read_unlock(task->mm);

	if (locked_pages != pages_no) {
		MCDRV_DBG_ERROR(mcd, "pin_user_pages_remote() failed, locked=%ld want=%d",
				locked_pages, pages_no);
		if (locked_pages > 0)
			unpin_user_pages(pages, locked_pages);
		return -ENOMEM;
	}

	return 0;
}

static void *get_mmu_table_kernel_virt(struct mc_mmu_table *table)
{
	if (WARN(!table || !table->set || !table->set->kernel_virt,
		 "Invalid MMU table"))
		return NULL;

	return &table->set->kernel_virt->table[table->idx];
}

static struct mc_mmu_table *find_mmu_table(unsigned int handle)
{
	struct mc_mmu_table *table;

	list_for_each_entry(table, &mem_ctx.mmu_tables, list) {
		if (table->handle == handle)
			return table;
	}
	return NULL;
}

static struct mc_mmu_table *find_mmu_table_by_phys_addr(phys_addr_t phys)
{
	struct mc_mmu_table *table;

	list_for_each_entry(table, &mem_ctx.mmu_tables, list) {
		if (table->phys == phys)
			return table;
	}
	return NULL;
}

static int alloc_mmu_table_store(void)
{
	unsigned long store;
	struct mc_mmu_tables_set *mmutable_set;
	struct mc_mmu_table *mmutable, *mmutable2;
	struct page *page;
	int ret = 0, i;
	LIST_HEAD(temp);

	store = get_zeroed_page(GFP_KERNEL);
	if (!store)
		return -ENOMEM;

	page = virt_to_page((void *)store);

	mmutable_set = kzalloc(sizeof(*mmutable_set), GFP_KERNEL);
	if (!mmutable_set) {
		ret = -ENOMEM;
		goto free_store;
	}

	mmutable_set->kernel_virt = (void *)store;
	mmutable_set->page = page;
	mmutable_set->phys = virt_to_phys((void *)store);
	atomic_set(&mmutable_set->used_tables, 0);

	INIT_LIST_HEAD(&mmutable_set->list);
	list_add(&mmutable_set->list, &mem_ctx.mmu_tables_sets);

	for (i = 0; i < MMU_TABLES_PER_PAGE; i++) {
		mmutable = kzalloc(sizeof(*mmutable), GFP_KERNEL);
		if (!mmutable) {
			ret = -ENOMEM;
			goto free_temp_list;
		}

		mmutable->set = mmutable_set;
		mmutable->idx = i;
		mmutable->virt = get_mmu_table_kernel_virt(mmutable);
		mmutable->phys = mmutable_set->phys + i * sizeof(struct mmutable);
		atomic_set(&mmutable->usage, 0);

		INIT_LIST_HEAD(&mmutable->list);
		list_add_tail(&mmutable->list, &temp);
	}

	list_splice_tail(&temp, &mem_ctx.free_mmu_tables);
	return 0;

free_temp_list:
	list_for_each_entry_safe(mmutable, mmutable2, &temp, list)
		kfree(mmutable);
	list_del(&mmutable_set->list);
	kfree(mmutable_set);
free_store:
	free_page(store);
	return ret;
}

static struct mc_mmu_table *alloc_mmu_table(struct mc_instance *instance)
{
	int ret;
	struct mc_mmu_table *table;

	if (list_empty(&mem_ctx.free_mmu_tables)) {
		ret = alloc_mmu_table_store();
		if (ret) {
			MCDRV_DBG_ERROR(mcd, "Failed to allocate new store!");
			return ERR_PTR(-ENOMEM);
		}
		if (list_empty(&mem_ctx.free_mmu_tables))
			return ERR_PTR(-EFAULT);
	}

	table = list_first_entry(&mem_ctx.free_mmu_tables,
				 struct mc_mmu_table, list);
	list_move_tail(&table->list, &mem_ctx.mmu_tables);

	table->handle = mc_get_new_handle();
	table->owner = instance;
	table->is_user_pages = false;
	table->pages = 0;
	table->type = 0;

	atomic_inc(&table->set->used_tables);
	atomic_inc(&table->usage);

	return table;
}

static void free_mmu_table(struct mc_mmu_table *table)
{
	struct mc_mmu_tables_set *mmutable_set;

	if (WARN(!table || !table->set, "Invalid table"))
		return;

	mmutable_set = table->set;
	list_move_tail(&table->list, &mem_ctx.free_mmu_tables);

	if (atomic_dec_and_test(&mmutable_set->used_tables)) {
		struct mc_mmu_table *tmp;

		list_del(&mmutable_set->list);
		list_for_each_entry_safe(table, tmp, &mem_ctx.free_mmu_tables, list) {
			if (table->set == mmutable_set) {
				list_del(&table->list);
				kfree(table);
			}
		}

		free_page((unsigned long)mmutable_set->kernel_virt);
		kfree(mmutable_set);
	}
}

static int map_buffer(struct task_struct *task, void *wsm_buffer,
		      unsigned int wsm_len, struct mc_mmu_table *table)
{
	int ret = 0;
	unsigned int i, nr_of_pages, offset;
	void *virt_addr_page;
	struct page *page;
	struct mmutable *mmutable;
	struct page **page_array;

	if (WARN(!wsm_buffer || !wsm_len || !table, "Invalid WSM map params"))
		return -EINVAL;

	if (wsm_len > SZ_1M) {
		MCDRV_DBG_ERROR(mcd, "size > 1 MiB (%u)", wsm_len);
		return -EINVAL;
	}

	virt_addr_page = (void *)(((unsigned long)wsm_buffer) & PAGE_MASK);
	offset = (unsigned int)(((unsigned long)wsm_buffer) & ~PAGE_MASK);
	nr_of_pages = PAGE_ALIGN(offset + wsm_len) / PAGE_SIZE;

	if (nr_of_pages > MC_ARM_MMU_TABLE_ENTRIES) {
		MCDRV_DBG_ERROR(mcd, "WSM pages (%u) exceed table limit", nr_of_pages);
		return -EINVAL;
	}

	mmutable = table->virt;
	page_array = (struct page **)mmutable;

	if (task != NULL && !is_vmalloc_addr(wsm_buffer)) {
		ret = lock_pages(task, virt_addr_page, nr_of_pages, page_array);
		if (ret != 0)
			return ret;
		table->is_user_pages = true;
	} else if (task == NULL && !is_vmalloc_addr(wsm_buffer)) {
		void *uaddr = wsm_buffer;

		for (i = 0; i < nr_of_pages; i++) {
			page = virt_to_page(uaddr);
			if (!page)
				return -EINVAL;
			get_page(page);
			page_array[i] = page;
			uaddr += PAGE_SIZE;
		}
		table->is_user_pages = false;
	} else {
		void *uaddr = wsm_buffer;

		for (i = 0; i < nr_of_pages; i++) {
			page = vmalloc_to_page(uaddr);
			if (!page)
				return -EINVAL;
			get_page(page);
			page_array[i] = page;
			uaddr += PAGE_SIZE;
		}
		table->is_user_pages = false;
	}

	table->pages = nr_of_pages;

	/* Convert struct page* -> LPAE PTE in reverse order (in-place) */
	i = MC_ARM_MMU_TABLE_ENTRIES - 1;
	do {
		if (i < nr_of_pages) {
			uint64_t pte;

			page = page_array[i];
			if (!page) {
				MCDRV_DBG_ERROR(mcd, "page address is null");
				return -EFAULT;
			}
			pte = page_to_phys(page);
			pte |= MMU_EXT_XN
				| MMU_EXT_NG
				| MMU_EXT_AF
				| MMU_AP_RW_ALL
				| MMU_NS
				| MMU_CACHEABLE | MMU_BUFFERABLE
				| MMU_TYPE_PAGE
				| MMU_EXT_SHARED;
			mmutable->table_entries[i] = pte;
		} else {
			mmutable->table_entries[i] = 0;
		}
	} while (i-- != 0);

	/* Ensure PTE writes are visible to Secure World before SMC */
	dmb(ish);
	return 0;
}

static void unmap_buffers(struct mc_mmu_table *table)
{
	struct mmutable *mmutable;
	unsigned int i;

	if (WARN_ON(!table))
		return;

	mmutable = table->virt;
	for (i = 0; i < table->pages; i++) {
		phys_addr_t pa = mmutable->table_entries[i] & MMU_PHYS_MASK;
		struct page *page = phys_to_page(pa);

		if (WARN_ON(!page))
			continue;

		if (table->is_user_pages)
			unpin_user_pages_dirty_lock(&page, 1, true);
		else
			put_page(page);

		mmutable->table_entries[i] = 0;
	}

	table->pages = 0;
	table->is_user_pages = false;
}

static void unmap_mmu_table(struct mc_mmu_table *table)
{
	if (!atomic_dec_and_test(&table->usage))
		return;

	unmap_buffers(table);
	free_mmu_table(table);
}

int mc_free_mmu_table(struct mc_instance *instance, uint32_t handle)
{
	struct mc_mmu_table *table, *table2;
	int ret = 0;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;

	mutex_lock(&mem_ctx.table_lock);
	table = find_mmu_table(handle);
	if (!table) {
		ret = -EINVAL;
		goto err_unlock;
	}
	if (instance == table->owner) {
		table->owner = NULL;
	} else if (!is_daemon(instance)) {
		MCDRV_DBG_ERROR(mcd, "instance does not own handle %u", handle);
		ret = -EPERM;
		goto err_unlock;
	}

	if (table->type & MC_MMU_TABLE_TYPE_WSM_FAKE_L1) {
		int i = 0;
		uint64_t *pte = (uint64_t *)table->virt;
		uint64_t *va = phys_to_virt((*pte) & MMU_PHYS_MASK);

		if (va) {
			while ((va[i] != 0) && (i < (int)(SZ_4K / sizeof(uint64_t)))) {
				table2 = find_mmu_table_by_phys_addr((phys_addr_t)va[i]);
				if (table2)
					unmap_mmu_table(table2);
				i++;
			}
			free_page((unsigned long)va);
		}
	}

	unmap_mmu_table(table);
err_unlock:
	mutex_unlock(&mem_ctx.table_lock);
	return ret;
}

int mc_lock_mmu_table(struct mc_instance *instance, uint32_t handle)
{
	int ret = 0;
	struct mc_mmu_table *table;

	if (WARN(!instance, "No instance data available"))
		return -EFAULT;

	mutex_lock(&mem_ctx.table_lock);
	table = find_mmu_table(handle);
	if (!table) {
		ret = -EINVAL;
		goto table_err;
	}
	if (instance != table->owner && !is_daemon(instance)) {
		ret = -EPERM;
		goto table_err;
	}
	atomic_inc(&table->usage);
table_err:
	mutex_unlock(&mem_ctx.table_lock);
	return ret;
}

struct mc_mmu_table *mc_alloc_mmu_table(struct mc_instance *instance,
	struct task_struct *task, void *wsm_buffer, unsigned int wsm_len,
	unsigned int type)
{
	int ret;
	struct mc_mmu_table *table;

	if (WARN(!instance, "No instance data available"))
		return ERR_PTR(-EFAULT);

	mutex_lock(&mem_ctx.table_lock);
	table = alloc_mmu_table(instance);
	if (IS_ERR(table)) {
		ret = PTR_ERR(table);
		goto err_no_mem;
	}

	ret = map_buffer(task, wsm_buffer, wsm_len, table);
	if (ret != 0) {
		unmap_mmu_table(table);
		goto err_no_mem;
	}
	table->type = type;

	mutex_unlock(&mem_ctx.table_lock);
	return table;

err_no_mem:
	mutex_unlock(&mem_ctx.table_lock);
	return ERR_PTR(ret);
}

phys_addr_t mc_find_mmu_table(uint32_t handle, int32_t fd)
{
	phys_addr_t ret = 0;
	struct mc_mmu_table *table;

	mutex_lock(&mem_ctx.table_lock);
	table = find_mmu_table(handle);
	if (!table) {
		MCDRV_DBG_ERROR(mcd, "entry not found %u", handle);
		goto table_err;
	}
	if (!mc_check_owner_fd(table->owner, fd)) {
		MCDRV_DBG_ERROR(mcd, "not valid owner %u (fd=%d)", handle, fd);
		goto table_err;
	}
	ret = table->phys;
table_err:
	mutex_unlock(&mem_ctx.table_lock);
	return ret;
}

void mc_clean_mmu_tables(void)
{
	struct mc_mmu_table *table, *tmp;

	mutex_lock(&mem_ctx.table_lock);
	list_for_each_entry_safe(table, tmp, &mem_ctx.mmu_tables, list) {
		if (table->owner == NULL)
			unmap_mmu_table(table);
	}
	mutex_unlock(&mem_ctx.table_lock);
}

void mc_clear_mmu_tables(struct mc_instance *instance)
{
	struct mc_mmu_table *table, *tmp;

	mutex_lock(&mem_ctx.table_lock);
	list_for_each_entry_safe(table, tmp, &mem_ctx.mmu_tables, list) {
		if (table->owner == instance) {
			table->owner = NULL;
			unmap_mmu_table(table);
		}
	}
	mutex_unlock(&mem_ctx.table_lock);
}

int mc_init_mmu_tables(void)
{
	INIT_LIST_HEAD(&mem_ctx.mmu_tables_sets);
	INIT_LIST_HEAD(&mem_ctx.mmu_tables);
	INIT_LIST_HEAD(&mem_ctx.free_mmu_tables);
	mutex_init(&mem_ctx.table_lock);
	return 0;
}

void mc_release_mmu_tables(void)
{
	struct mc_mmu_table *table;

	list_for_each_entry(table, &mem_ctx.mmu_tables, list) {
		pr_warn("MobiCore: WSM MMU still in use: phys=0x%llx pages=%u\n",
			(u64)table->phys, table->pages);
	}
}
