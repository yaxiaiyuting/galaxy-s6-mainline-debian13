// SPDX-License-Identifier: GPL-2.0
/*
 * MobiCore Driver Logging Subsystem (Linux 7.4 port for Exynos 7420).
 */
#include <linux/miscdevice.h>
#include <linux/moduleparam.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/device.h>
#include <linux/wait.h>

#include "main.h"
#include "debug.h"
#include "ops.h"
#include "logging.h"

#define LOG_BUF_SIZE			(64 * PAGE_SIZE)
#define LOG_LINE_SIZE			256

static uint32_t log_size = LOG_BUF_SIZE;
module_param(log_size, uint, 0444);
MODULE_PARM_DESC(log_size, "Size of the MobiCore log ringbuffer (256KB def)");

#define LOG_TYPE_MASK			(0x0007)
#define LOG_TYPE_CHAR			0
#define LOG_TYPE_INTEGER		1
#define LOG_LENGTH_MASK			(0x00F8)
#define LOG_LENGTH_SHIFT		3
#define LOG_EOL				(0x0100)
#define LOG_INTEGER_DECIMAL		(0x0200)
#define LOG_INTEGER_SIGNED		(0x0400)

struct logmsg_struct {
	uint16_t ctrl;
	uint16_t source;
	uint32_t log_data;
};

static uint16_t prev_source;
static uint32_t log_pos;
static struct mc_trace_buf *log_buf;
static struct task_struct *log_thread;
static char *log_line;
static uint32_t log_line_len;
static int thread_err;
static DECLARE_WAIT_QUEUE_HEAD(log_wq);

static void log_eol(uint16_t source)
{
	if (!strnlen(log_line, LOG_LINE_SIZE)) {
		log_line_len = 0;
		return;
	}
	if (prev_source)
		pr_info("MobiCore-SWd: %03x|%s\n", prev_source, log_line);
	else
		pr_info("MobiCore-SWd: %s\n", log_line);

	log_line_len = 0;
	log_line[0] = 0;
}

static void log_char(char ch, uint16_t source)
{
	if (ch == '\n' || ch == '\r') {
		log_eol(source);
		return;
	}

	if (log_line_len >= LOG_LINE_SIZE - 1 || source != prev_source)
		log_eol(source);

	log_line[log_line_len] = ch;
	log_line[log_line_len + 1] = 0;
	log_line_len++;
	prev_source = source;
}

static const uint8_t HEX2ASCII[16] = {
	'0', '1', '2', '3', '4', '5', '6', '7',
	'8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
};

static void dbg_raw_nro(uint32_t format, uint32_t value, uint16_t source)
{
	int digits = 1;
	uint32_t base = (format & LOG_INTEGER_DECIMAL) ? 10 : 16;
	int width = (format & LOG_LENGTH_MASK) >> LOG_LENGTH_SHIFT;
	int negative = 0;
	uint32_t digit_base = 1;

	if ((format & LOG_INTEGER_SIGNED) != 0 && ((signed int)value) < 0) {
		negative = 1;
		value = (uint32_t)(-(signed int)value);
		width--;
	}

	while (value / digit_base >= base) {
		digit_base *= base;
		digits++;
	}

	if (width > digits) {
		char ch = (base == 10) ? ' ' : '0';
		while (width > digits) {
			log_char(ch, source);
			width--;
		}
	}

	if (negative)
		log_char('-', source);

	while (digits-- > 0) {
		uint32_t d = value / digit_base;
		log_char(HEX2ASCII[d], source);
		value = value - d * digit_base;
		digit_base /= base;
	}
}

static void log_msg(struct logmsg_struct *msg)
{
	switch (msg->ctrl & LOG_TYPE_MASK) {
	case LOG_TYPE_CHAR: {
		uint32_t ch = msg->log_data;
		while (ch != 0) {
			log_char(ch & 0xFF, msg->source);
			ch >>= 8;
		}
		break;
	}
	case LOG_TYPE_INTEGER:
		dbg_raw_nro(msg->ctrl, msg->log_data, msg->source);
		break;
	default:
		break;
	}
	if (msg->ctrl & LOG_EOL)
		log_eol(msg->source);
}

static uint32_t process_log(void)
{
	uint32_t wpos = READ_ONCE(log_buf->write_pos);
	char *last_msg = log_buf->buff + wpos;
	char *buff = log_buf->buff + log_pos;
	char *end = (char *)log_buf + log_size;

	if (last_msg > end)
		return 0;

	while (buff != last_msg) {
		log_msg((struct logmsg_struct *)buff);
		buff += sizeof(struct logmsg_struct);
		if ((buff + sizeof(struct logmsg_struct)) > end)
			buff = log_buf->buff;
	}
	return buff - log_buf->buff;
}

static void log_exit(void)
{
	union fc_generic fc_log;

	if (!log_buf)
		return;

	memset(&fc_log, 0, sizeof(fc_log));
	fc_log.as_in.cmd = MC_FC_NWD_TRACE;

	MCDRV_DBG(mcd, "Unregister the trace buffer");
	mc_fastcall(&fc_log);
	MCDRV_DBG(mcd, "fc_log out ret=0x%08x", fc_log.as_out.ret);

	if (fc_log.as_out.ret == 0) {
		free_pages((unsigned long)log_buf, get_order(log_size));
		log_buf = NULL;
	}
}

static int log_worker(void *p)
{
	int ret = 0;

	if (!log_buf) {
		ret = -EFAULT;
		goto err_kthread;
	}

	while (!kthread_should_stop()) {
		wait_event_interruptible(log_wq,
			kthread_should_stop() ||
			(READ_ONCE(log_buf->write_pos) != log_pos));

		if (kthread_should_stop())
			break;

		if (READ_ONCE(log_buf->write_pos) == log_pos)
			continue;

		switch (READ_ONCE(log_buf->version)) {
		case 2:
			log_pos = process_log();
			break;
		default:
			MCDRV_DBG_ERROR(mcd, "Unknown Mobicore log version %u",
					READ_ONCE(log_buf->version));
			log_pos = READ_ONCE(log_buf->write_pos);
			ret = -EFAULT;
			goto err_kthread;
		}
	}

err_kthread:
	MCDRV_DBG(mcd, "Logging thread stopped");
	thread_err = ret;
	while (!kthread_should_stop())
		schedule_timeout_interruptible(msecs_to_jiffies(100));

	log_exit();
	return ret;
}

void mobicore_log_read(void)
{
	if (!log_thread || IS_ERR(log_thread))
		return;

	if (thread_err != 0)
		return;

	wake_up_interruptible(&log_wq);
}

long mobicore_log_setup(void)
{
	phys_addr_t phys_log_buf;
	union fc_generic fc_log;
	long ret;

	if (log_buf && log_thread)
		return 0;

	log_pos = 0;
	log_buf = NULL;
	log_thread = NULL;
	log_line = NULL;
	log_line_len = 0;
	prev_source = 0;
	thread_err = 0;

	if (log_size < PAGE_SIZE)
		return -EFAULT;
	log_size = PAGE_ALIGN(log_size);

	log_line = kzalloc(LOG_LINE_SIZE, GFP_KERNEL);
	if (!log_line) {
		MCDRV_DBG_ERROR(mcd, "failed to allocate log line!");
		return -ENOMEM;
	}

	log_buf = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO,
					   get_order(log_size));
	if (!log_buf) {
		MCDRV_DBG_ERROR(mcd, "Failed to get pages for logger!");
		ret = -ENOMEM;
		goto err_free_line;
	}
	phys_log_buf = virt_to_phys(log_buf);

	memset(&fc_log, 0, sizeof(fc_log));
	fc_log.as_in.cmd = MC_FC_NWD_TRACE;
	fc_log.as_in.param[0] = (uint32_t)phys_log_buf;
#ifdef CONFIG_PHYS_ADDR_T_64BIT
	fc_log.as_in.param[1] = (uint32_t)(phys_log_buf >> 32);
#endif
	fc_log.as_in.param[2] = log_size;

	MCDRV_DBG(mcd, "fc_log virt=%p phys=0x%llx size=0x%x",
		  log_buf, (u64)phys_log_buf, log_size);
	mc_fastcall(&fc_log);
	MCDRV_DBG(mcd, "fc_log out ret=0x%08x", fc_log.as_out.ret);

	if (fc_log.as_out.ret) {
		MCDRV_DBG_ERROR(mcd, "MobiCore shared traces setup failed!");
		free_pages((unsigned long)log_buf, get_order(log_size));
		log_buf = NULL;
		ret = -EIO;
		goto err_free_line;
	}

	log_thread = kthread_run(log_worker, NULL, "mc_log");
	if (IS_ERR(log_thread)) {
		MCDRV_DBG_ERROR(mcd, "MobiCore log thread creation failed!");
		log_thread = NULL;
		log_exit();
		ret = -EFAULT;
		goto err_free_line;
	}

	MCDRV_DBG(mcd, "fc_log Logger version %u", READ_ONCE(log_buf->version));
	return 0;

err_free_line:
	kfree(log_line);
	log_line = NULL;
	return ret;
}

void mobicore_log_free(void)
{
	if (log_thread && !IS_ERR(log_thread)) {
		kthread_stop(log_thread);
		log_thread = NULL;
	}
	kfree(log_line);
	log_line = NULL;
}
