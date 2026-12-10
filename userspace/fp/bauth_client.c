/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Native Linux glibc client for Samsung Galaxy S6 (SM-G9209) TrustZone
 * Fingerprint Trustlet (t-base-302A / Validity VFS7xxx).
 *
 * Uses official Trustonic libMcClient.so to talk to mcDriverDaemon and
 * /dev/vfsspi (vfs7xxx-pwr.ko) for REE power, SPI4 clock, reset, and DRDY.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "MobiCoreDriverApi.h"
#include "vfs7xxx_uapi.h"
#include "bauth_client.h"

/* Exact 0x24-byte TCI layout verified from libbauthtzcommon.so */
struct __attribute__((packed)) fp_tci_msg {
	uint32_t cmd_id;        /* 0x00 */
	uint64_t inp_vaddr;     /* 0x04 */
	uint64_t pa;            /* 0x0C */
	uint32_t rsp_id;        /* 0x14 */
	uint64_t out_vaddr;     /* 0x18 */
	uint32_t ret_code;      /* 0x20 */
};

_Static_assert(sizeof(struct fp_tci_msg) == 0x24, "fp_tci_msg must be 0x24 bytes");

/* UUIDs: Secure SPI4 Driver & FP Trustlet */
static const mcUuid_t UUID_FP_DRIVER = {
	.value = { 0xff, 0xff, 0xff, 0xff, 0xd0, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e }
};

static const mcUuid_t UUID_FP_TA = {
	.value = { 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
		   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e }
};

struct bauth_ctx {
	int vfs_fd;
	bool dev_open;
	bool dr_open;
	bool ta_open;

	mcSessionHandle_t dr_sess;
	mcSessionHandle_t ta_sess;

	uint8_t *fpdr_tci;
	struct fp_tci_msg *fp_tci;

	uint8_t *inp_buf;
	uint8_t *out_buf;
	mcBulkMap_t inp_map;
	mcBulkMap_t out_map;
	bool inp_mapped;
	bool out_mapped;

	char store_dir[128];
	bool verbose;
	volatile sig_atomic_t cancel_req;

	bauth_event_cb_t event_cb;
	void *event_user;
};

static void blog(struct bauth_ctx *ctx, const char *fmt, ...)
{
	va_list ap;

	if (!ctx || !ctx->verbose)
		return;
	fprintf(stderr, "[bauth] ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
}

static void emit_event(struct bauth_ctx *ctx, const char *ev, uint32_t a1, uint32_t a2)
{
	if (ctx && ctx->event_cb)
		ctx->event_cb(ev, a1, a2, ctx->event_user);
}

static uint32_t read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static bool validate_bauth_blob(const uint8_t *buf, uint32_t len)
{
	if (!buf || len < 0x74)
		return false;
	return (read_be32(buf) + 0x74U) == len;
}

/* --- /dev/vfsspi helpers --- */

static int vfs_set_clk(struct bauth_ctx *ctx, uint16_t khz)
{
	return ioctl(ctx->vfs_fd, VFSSPI_IOCTL_SET_CLK, &khz);
}

static int vfs_disable_clk(struct bauth_ctx *ctx)
{
	return ioctl(ctx->vfs_fd, VFSSPI_IOCTL_DISABLE_SPI_CLOCK, 0);
}

static int vfs_set_drdy_int(struct bauth_ctx *ctx, uint16_t en)
{
	return ioctl(ctx->vfs_fd, VFSSPI_IOCTL_SET_DRDY_INT, &en);
}

static int vfs_reset(struct bauth_ctx *ctx)
{
	return ioctl(ctx->vfs_fd, VFSSPI_IOCTL_DEVICE_RESET, 0);
}

static int vfs_power_ctrl(struct bauth_ctx *ctx, bool on)
{
	if (!on) {
		ioctl(ctx->vfs_fd, VFSSPI_IOCTL_DEVICE_SUSPEND, 0);
		ioctl(ctx->vfs_fd, VFSSPI_IOCTL_POWER_OFF, 0);
		ioctl(ctx->vfs_fd, VFSSPI_IOCTL_DISABLE_SPI_CLOCK, 0);
	} else {
		vfs_set_clk(ctx, 9600);
		ioctl(ctx->vfs_fd, VFSSPI_IOCTL_POWER_ON, 0);
		vfs_reset(ctx);
	}
	return 0;
}

static void drain_sigusr2(void)
{
	sigset_t set;
	struct timespec zero = { 0, 0 };

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	while (sigtimedwait(&set, NULL, &zero) > 0)
		;
}

/*
 * Wait for DRDY SIGUSR2.
 * Returns: 0 on DRDY received, 1 on timeout, 2 on cancel, <0 on error.
 */
static int vfs_wait_drdy(struct bauth_ctx *ctx, uint32_t timeout_ms)
{
	sigset_t set;
	struct timespec ts;
	int ret;

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);

	if (timeout_ms == 0xFFFFFFFFU) {
		/* Infinite wait: poll in 100ms slices so cancel works responsively */
		while (!ctx->cancel_req) {
			ts.tv_sec = 0;
			ts.tv_nsec = 100 * 1000 * 1000L;
			ret = sigtimedwait(&set, NULL, &ts);
			if (ret == SIGUSR2)
				return 0;
			if (ret < 0 && errno != EAGAIN && errno != EINTR)
				return -errno;
		}
		return 2;
	}

	ts.tv_sec = timeout_ms / 1000U;
	ts.tv_nsec = (long)(timeout_ms % 1000U) * 1000000L;
	while (!ctx->cancel_req) {
		ret = sigtimedwait(&set, NULL, &ts);
		if (ret == SIGUSR2)
			return 0;
		if (ret < 0) {
			if (errno == EAGAIN)
				return 1; /* timeout */
			if (errno == EINTR)
				continue;
			return -errno;
		}
	}
	return 2;
}

/* --- File storage helpers --- */

static int ensure_dir(const char *path)
{
	struct stat st;

	if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
		return 0;
	return mkdir(path, 0700);
}

static int read_file_buf(const char *path, uint8_t *buf, uint32_t max_len, uint32_t *out_len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	*out_len = 0;
	if (fd < 0)
		return -errno;
	n = read(fd, buf, max_len);
	close(fd);
	if (n < 0)
		return -errno;
	*out_len = (uint32_t)n;
	return 0;
}

static int write_file_buf(const char *path, const uint8_t *buf, uint32_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, buf, len);
	close(fd);
	if (n != (ssize_t)len)
		return -EIO;
	return 0;
}

/* --- Low-level TrustZone communication --- */

static int tlc_communicate(struct bauth_ctx *ctx, uint32_t expected_cmd)
{
	mcResult_t mc_ret;

	mc_ret = mcNotify(&ctx->ta_sess);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcNotify failed: 0x%x\n", mc_ret);
		return -EIO;
	}

	mc_ret = mcWaitNotification(&ctx->ta_sess, MC_INFINITE_TIMEOUT);
	if (mc_ret != MC_DRV_OK) {
		int32_t err_code = 0;

		mcGetSessionErrorCode(&ctx->ta_sess, &err_code);
		fprintf(stderr, "[bauth] mcWaitNotification failed: 0x%x (sessionErr=0x%x)\n",
			mc_ret, err_code);
		return -EIO;
	}

	if (ctx->fp_tci->rsp_id != expected_cmd) {
		fprintf(stderr, "[bauth] unexpected rsp_id: got 0x%x expected 0x%x\n",
			ctx->fp_tci->rsp_id, expected_cmd);
		return 0x14;
	}

	return (int)ctx->fp_tci->ret_code;
}

int bauth_get_mode(struct bauth_ctx *ctx, uint8_t *mode_out)
{
	int ret;

	ctx->inp_buf[0] = 0;
	ctx->out_buf[0] = 0;
	ctx->fp_tci->cmd_id = BAUTH_CMD_GET_MODE;
	ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
	ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

	ret = tlc_communicate(ctx, BAUTH_CMD_GET_MODE);
	if (ret == 0 && mode_out)
		*mode_out = ctx->out_buf[0];
	blog(ctx, "bAuthGetMode -> ret=%d mode=%u", ret, ctx->out_buf[0]);
	return ret;
}

int bauth_set_pa(struct bauth_ctx *ctx, uint64_t pa)
{
	int ret;

	ctx->fp_tci->pa = pa;
	ctx->fp_tci->cmd_id = BAUTH_CMD_SET_PA;

	ret = tlc_communicate(ctx, BAUTH_CMD_SET_PA);
	blog(ctx, "bAuthSetPA(pa=%llu) -> ret=%d", (unsigned long long)pa, ret);
	return ret;
}

int bauth_type_check(struct bauth_ctx *ctx, uint32_t *sensor_type)
{
	uint32_t *in = (uint32_t *)ctx->inp_buf;
	uint32_t *out = (uint32_t *)ctx->out_buf;
	int ret;

	memset(in, 0, 8);
	memset(out, 0, 8);
	ctx->fp_tci->cmd_id = BAUTH_CMD_TYPE_CHECK;
	in[0] = BAUTH_CMD_TYPE_CHECK;
	in[1] = sensor_type ? *sensor_type : 0;
	ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
	ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

	ret = tlc_communicate(ctx, BAUTH_CMD_TYPE_CHECK);
	if (ret == 0 && sensor_type)
		*sensor_type = out[1];
	blog(ctx, "BAuth_Type_Check -> ret=%d type=%u", ret, out[1]);
	return ret;
}

int bauth_cancel(struct bauth_ctx *ctx, uint32_t op)
{
	uint32_t *in = (uint32_t *)ctx->inp_buf;
	uint32_t *out = (uint32_t *)ctx->out_buf;
	int ret;

	memset(in, 0, 8);
	memset(out, 0, 8);
	ctx->fp_tci->cmd_id = BAUTH_CMD_CANCEL;
	in[0] = BAUTH_CMD_CANCEL;
	in[1] = op;
	ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
	ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

	ret = tlc_communicate(ctx, BAUTH_CMD_CANCEL);
	blog(ctx, "BAuth_Cancel(op=0x%x) -> ret=%d out_op=%u", op, ret, out[0]);
	return ret;
}

int bauth_control_op(struct bauth_ctx *ctx, uint32_t *op, const char *user_id,
		     const void *in_data, uint32_t in_len,
		     void *out_data, uint32_t *out_len)
{
	uint32_t *in = (uint32_t *)ctx->inp_buf;
	uint32_t *out = (uint32_t *)ctx->out_buf;
	uint32_t req_op = *op;
	int ret;

	memset(in, 0, 0x78110);
	memset(out, 0, 0x78010);

	ctx->fp_tci->cmd_id = BAUTH_CMD_CONTROL_OP;
	in[0] = BAUTH_CMD_CONTROL_OP;
	in[2] = req_op;
	out[0x1E003] = out_len ? *out_len : 0;

	if (user_id) {
		size_t n = strnlen(user_id, 0x100);
		memcpy(in + 3, user_id, n);
	}
	in[0x1E043] = in_len;
	if (in_data && in_len > 0 && in_len <= 0x78000)
		memcpy(in + 0x43, in_data, in_len);

	ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
	ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

	ret = tlc_communicate(ctx, BAUTH_CMD_CONTROL_OP);
	if (ret == 0 || ret > 0) {
		*op = out[0];
		if (out_len) {
			uint32_t rlen = out[0x1E003];
			if (out_data && rlen <= 0x78000 && rlen <= *out_len)
				memcpy(out_data, out + 3, rlen);
			*out_len = rlen;
		}
	}
	blog(ctx, "BAuth_Control_OP(op=0x%x) -> ret=%d out_op=0x%x out_len=%u",
	     req_op, ret, out[0], out[0x1E003]);
	return ret;
}

int bauth_hat_op(struct bauth_ctx *ctx, uint32_t *op, const uint8_t hat[BAUTH_HAT_SIZE],
		 const void *in_data, uint32_t in_len,
		 void *out_data, uint32_t *out_len)
{
	uint8_t *in_b = ctx->inp_buf;
	uint32_t *in = (uint32_t *)ctx->inp_buf;
	uint32_t *out = (uint32_t *)ctx->out_buf;
	uint32_t req_op = *op;
	int ret;

	memset(in, 0, 0x451);
	memset(out, 0, 0x40C);

	ctx->fp_tci->cmd_id = BAUTH_CMD_HAT_OP;
	in[0] = BAUTH_CMD_HAT_OP;
	if (hat)
		memcpy(in_b + 4, hat, BAUTH_HAT_SIZE);
	*(uint32_t *)(in_b + 0x49) = req_op;
	*(uint32_t *)(in_b + 0x44D) = in_len;
	if (in_data && in_len > 0 && in_len <= 0x400)
		memcpy(in_b + 0x4D, in_data, in_len);

	ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
	ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

	ret = tlc_communicate(ctx, BAUTH_CMD_HAT_OP);
	if (ret == 0 || ret > 0) {
		*op = out[0];
		if (out_data && out_len && out[0x102] <= 0x400 && out[0x102] <= *out_len) {
			memcpy(out_data, out + 2, out[0x102]);
			*out_len = out[0x102];
		}
	}
	blog(ctx, "BAuth_Hat_OP(op=0x%x) -> ret=%d out_op=0x%x out_len=%u",
	     req_op, ret, out[0], out[0x102]);
	return ret;
}

/*
 * Check opcode returned by TA and execute the requested REE hardware action.
 * stage: 0=prepare, 1=enroll, 2=identify
 * phase: 0=init, 1=do, 2=final
 * Returns: 0 = continue loop, 1 = done (opcode 0), 2 = error, 3 = canceled
 */
static int check_opcode(struct bauth_ctx *ctx, uint32_t *opcode, int func_ret,
			int stage, int phase, uint32_t timeout_ms)
{
	blog(ctx, "check_opcode: stage=%d phase=%d func_ret=%d opcode=%u(0x%x) timeout=%u",
	     stage, phase, func_ret, *opcode, *opcode, timeout_ms);

	if (func_ret != 0) {
		if (func_ret == 0x1C && stage == 0)
			return 0; /* prepare HMAC error -> retry recalib */
		return 2;
	}

	switch (*opcode) {
	case BAUTH_OP_DONE:
		if (phase == 0 && (stage == 1 || stage == 2))
			emit_event(ctx, "ready", stage, 0);
		return 1;

	case BAUTH_OP_WAIT_REMOVE_FINGER: {
		int wret;

		emit_event(ctx, "remove_finger", timeout_ms, 0);
		drain_sigusr2();
		vfs_set_drdy_int(ctx, 1);
		wret = (timeout_ms != 0) ? vfs_wait_drdy(ctx, timeout_ms) : 0;
		vfs_set_drdy_int(ctx, 0);
		if (wret == 2) {
			bauth_cancel(ctx, 0x19);
			return 3;
		}
		return 0;
	}

	case BAUTH_OP_WAIT_INTERRUPT: {
		int wret;

		if (timeout_ms == 0xFFFFFFFFU)
			emit_event(ctx, "wait_finger", stage, phase);
		drain_sigusr2();
		vfs_set_drdy_int(ctx, 1);
		vfs_disable_clk(ctx);
		wret = (timeout_ms != 0) ? vfs_wait_drdy(ctx, timeout_ms) : 1;
		vfs_set_clk(ctx, 9600);
		vfs_set_drdy_int(ctx, 0);

		if (wret == 2 || ctx->cancel_req) {
			bauth_cancel(ctx, 0x19);
			return 3;
		}
		if (wret == 1) {
			if (stage == 0 || ((stage == 1 || stage == 2) && phase == 0))
				*opcode = BAUTH_OP_TIMEOUT;
		}
		return 0;
	}

	case BAUTH_OP_FINGER_DETECTED:
		emit_event(ctx, "finger_down", stage, 0);
		return 0;

	case BAUTH_OP_CAPTURE_DONE:
		emit_event(ctx, "capture_done", stage, 0);
		return 0;

	case BAUTH_OP_SLEEP: {
		uint32_t ms = timeout_ms;
		if (phase == 2 && ms == 0)
			ms = 100;
		if (ms > 0)
			usleep(ms * 1000U);
		return 0;
	}

	case BAUTH_OP_RESET:
		vfs_reset(ctx);
		if (timeout_ms > 0)
			usleep(timeout_ms * 1000U);
		return 0;

	case BAUTH_OP_POWER_CYCLE:
		vfs_power_ctrl(ctx, false);
		if (timeout_ms > 0)
			usleep(timeout_ms * 1000U);
		vfs_power_ctrl(ctx, true);
		return 0;

	case 0x29:
	case 0x2A:
	case 0x33:
	case 0x37:
	case 0x38:
	case 0x39:
	case 0x3A:
	case 0x3B:
	case 0x3C:
		emit_event(ctx, "hint", *opcode, timeout_ms);
		return 0;

	default:
		fprintf(stderr, "[bauth] unknown opcode: %u (0x%x)\n", *opcode, *opcode);
		return 2;
	}
}

/* --- Open / Close lifecycle --- */

struct bauth_ctx *bauth_open(const char *store_dir, bool verbose)
{
	struct bauth_ctx *ctx;
	struct vfsspi_ioctl_register_signal sig_req;
	sigset_t set;
	uint16_t zero = 0;
	mcResult_t mc_ret;
	uint8_t mode = 0;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;
	ctx->vfs_fd = -1;
	ctx->verbose = verbose;
	snprintf(ctx->store_dir, sizeof(ctx->store_dir), "%s",
		 store_dir ? store_dir : "/var/lib/g9209-fp");
	ensure_dir(ctx->store_dir);

	/* Block SIGUSR2 so sigtimedwait() receives DRDY race-free */
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	sigprocmask(SIG_BLOCK, &set, NULL);

	/* 1. Open /dev/vfsspi (powers on OCP_HIGH + LDO1/2 + 100ms settle) */
	ctx->vfs_fd = open("/dev/vfsspi", O_RDWR);
	if (ctx->vfs_fd < 0) {
		perror("[bauth] open(/dev/vfsspi)");
		goto fail;
	}

	if (ioctl(ctx->vfs_fd, VFSSPI_IOCTL_SET_DRDY_INT, &zero) < 0) {
		perror("[bauth] SET_DRDY_INT(0)");
		goto fail;
	}

	sig_req.user_pid = getpid();
	sig_req.signal_id = SIGUSR2;
	if (ioctl(ctx->vfs_fd, VFSSPI_IOCTL_REGISTER_DRDY_SIGNAL, &sig_req) < 0) {
		perror("[bauth] REGISTER_DRDY_SIGNAL");
		goto fail;
	}

	if (vfs_set_clk(ctx, 9600) < 0) {
		perror("[bauth] SET_CLK(9600)");
		goto fail;
	}
	blog(ctx, "/dev/vfsspi opened, DRDY SIGUSR2 registered, SPI4 clk = 9600 kHz");

	/* 2. Open MobiCore device + FP Secure Driver + FP Trustlet */
	mc_ret = mcOpenDevice(MC_DEVICE_ID_DEFAULT);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcOpenDevice failed: 0x%x\n", mc_ret);
		goto fail;
	}
	ctx->dev_open = true;

	mc_ret = mcMallocWsm(MC_DEVICE_ID_DEFAULT, 0, 0x24, &ctx->fpdr_tci, 0);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcMallocWsm(fpdr_tci) failed: 0x%x\n", mc_ret);
		goto fail;
	}
	memset(ctx->fpdr_tci, 0, 0x24);

	mc_ret = mcMallocWsm(MC_DEVICE_ID_DEFAULT, 0, 0x24, (uint8_t **)&ctx->fp_tci, 0);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcMallocWsm(fp_tci) failed: 0x%x\n", mc_ret);
		goto fail;
	}
	memset(ctx->fp_tci, 0, 0x24);

	memset(&ctx->dr_sess, 0, sizeof(ctx->dr_sess));
	ctx->dr_sess.deviceId = MC_DEVICE_ID_DEFAULT;
	mc_ret = mcOpenSession(&ctx->dr_sess, &UUID_FP_DRIVER, ctx->fpdr_tci, 0x24);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcOpenSession(FP Secure Driver) failed: 0x%x\n", mc_ret);
		goto fail;
	}
	ctx->dr_open = true;
	blog(ctx, "Opened FP Secure Driver session (id=%u)", ctx->dr_sess.sessionId);

	memset(&ctx->ta_sess, 0, sizeof(ctx->ta_sess));
	ctx->ta_sess.deviceId = MC_DEVICE_ID_DEFAULT;
	mc_ret = mcOpenSession(&ctx->ta_sess, &UUID_FP_TA, (uint8_t *)ctx->fp_tci, 0x24);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcOpenSession(FP Trustlet) failed: 0x%x\n", mc_ret);
		goto fail;
	}
	ctx->ta_open = true;
	blog(ctx, "Opened FP Trustlet session (id=%u)", ctx->ta_sess.sessionId);

	/* 3. Allocate & mcMap two 0x7D000 WSM buffers (inp & out) */
	ctx->inp_buf = calloc(1, BAUTH_BUF_SIZE);
	ctx->out_buf = calloc(1, BAUTH_BUF_SIZE);
	if (!ctx->inp_buf || !ctx->out_buf) {
		fprintf(stderr, "[bauth] OOM allocating 2x512KB buffers\n");
		goto fail;
	}

	mc_ret = mcMap(&ctx->ta_sess, ctx->inp_buf, BAUTH_BUF_SIZE, &ctx->inp_map);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcMap(inp_buf) failed: 0x%x\n", mc_ret);
		goto fail;
	}
	ctx->inp_mapped = true;

	mc_ret = mcMap(&ctx->ta_sess, ctx->out_buf, BAUTH_BUF_SIZE, &ctx->out_map);
	if (mc_ret != MC_DRV_OK) {
		fprintf(stderr, "[bauth] mcMap(out_buf) failed: 0x%x\n", mc_ret);
		goto fail;
	}
	ctx->out_mapped = true;
	blog(ctx, "mcMap ok: inp_sva=0x%x out_sva=0x%x",
	     (uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr,
	     (uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr);

	/* 4. bAuthGetMode + bAuthSetPA(1) (Exynos 7420 dummy PA=1, no ION needed!) */
	if (bauth_get_mode(ctx, &mode) == 0) {
		if (mode == 1 || mode == 2)
			bauth_set_pa(ctx, 1);
	}

	return ctx;

fail:
	bauth_close(ctx);
	return NULL;
}

void bauth_close(struct bauth_ctx *ctx)
{
	if (!ctx)
		return;

	if (ctx->inp_mapped)
		mcUnmap(&ctx->ta_sess, ctx->inp_buf, &ctx->inp_map);
	if (ctx->out_mapped)
		mcUnmap(&ctx->ta_sess, ctx->out_buf, &ctx->out_map);
	free(ctx->inp_buf);
	free(ctx->out_buf);

	if (ctx->dr_open)
		mcCloseSession(&ctx->dr_sess);
	if (ctx->ta_open)
		mcCloseSession(&ctx->ta_sess);
	if (ctx->fp_tci)
		mcFreeWsm(MC_DEVICE_ID_DEFAULT, (uint8_t *)ctx->fp_tci);
	if (ctx->fpdr_tci)
		mcFreeWsm(MC_DEVICE_ID_DEFAULT, ctx->fpdr_tci);
	if (ctx->dev_open)
		mcCloseDevice(MC_DEVICE_ID_DEFAULT);

	if (ctx->vfs_fd >= 0) {
		vfs_disable_clk(ctx);
		close(ctx->vfs_fd);
	}
	free(ctx);
}

void bauth_set_event_cb(struct bauth_ctx *ctx, bauth_event_cb_t cb, void *user)
{
	if (ctx) {
		ctx->event_cb = cb;
		ctx->event_user = user;
	}
}

void bauth_request_cancel(struct bauth_ctx *ctx)
{
	if (ctx)
		ctx->cancel_req = 1;
}

/* --- High-level BAuth_Prepare --- */

int bauth_prepare(struct bauth_ctx *ctx, bool force_recalib)
{
	uint8_t *calib_in = calloc(1, BAUTH_CALIB_MAX);
	uint8_t *calib_out = calloc(1, BAUTH_CALIB_MAX);
	uint32_t calib_in_len = 0, calib_out_len = 0;
	char calib_path[256];
	uint32_t opcode = 2, base_op = 2, timeout_ms = 0;
	int ret = 0, chk, err_cnt = 0;

	if (!calib_in || !calib_out) {
		free(calib_in);
		free(calib_out);
		return -ENOMEM;
	}

	snprintf(calib_path, sizeof(calib_path), "%s/calib.dat", ctx->store_dir);
	if (!force_recalib && read_file_buf(calib_path, calib_in, BAUTH_CALIB_MAX, &calib_in_len) == 0 &&
	    calib_in_len > 0 && validate_bauth_blob(calib_in, calib_in_len)) {
		base_op = 1; /* existing calibration */
		blog(ctx, "Loaded existing calib.dat (%u bytes)", calib_in_len);
	} else {
		calib_in_len = 0;
		base_op = 2; /* fresh calibration */
		blog(ctx, "Running fresh sensor calibration (opcode=2)");
	}

	opcode = base_op;
	do {
		uint32_t *in = (uint32_t *)ctx->inp_buf;
		uint32_t *out = (uint32_t *)ctx->out_buf;

		if (ret == 0x1C) {
			blog(ctx, "Prepare HMAC mismatch -> clearing calib and retrying with opcode=2");
			memset(calib_in, 0, BAUTH_CALIB_MAX);
			calib_in_len = 0;
			base_op = 2;
			opcode = 2;
		} else if (opcode != BAUTH_OP_WAIT_INTERRUPT && opcode != BAUTH_OP_TIMEOUT) {
			opcode = base_op;
		}

		memset(in, 0, 0xA010);
		memset(out, 0, 0xA010);
		ctx->fp_tci->cmd_id = BAUTH_CMD_PREPARE;
		in[0] = BAUTH_CMD_PREPARE;
		in[2] = opcode;
		in[0x2803] = calib_in_len;
		if (calib_in_len > 0 && calib_in_len <= BAUTH_CALIB_MAX)
			memcpy(in + 3, calib_in, calib_in_len);
		ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
		ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

		ret = tlc_communicate(ctx, BAUTH_CMD_PREPARE);
		if (ret < 0)
			break;

		calib_out_len = out[0x2803];
		if (calib_out_len > 0 && calib_out_len <= BAUTH_CALIB_MAX)
			memcpy(calib_out, out + 3, calib_out_len);
		opcode = out[0];
		timeout_ms = out[2];

		blog(ctx, "BAuth_Prepare -> ret=%d out_op=%u timeout=%u calib_out_len=%u",
		     ret, opcode, timeout_ms, calib_out_len);

		if (opcode == BAUTH_OP_RESET || opcode == BAUTH_OP_POWER_CYCLE) {
			if (++err_cnt > 5) {
				fprintf(stderr, "[bauth] BAuth_Prepare too many resets (%d)\n", err_cnt);
				bauth_cancel(ctx, 0x19);
				ret = 0x26;
				break;
			}
		}

		chk = check_opcode(ctx, &opcode, ret, 0, 0, timeout_ms);
	} while (chk == 0);

	if (ret == 0 && calib_out_len > 0) {
		if (!validate_bauth_blob(calib_out, calib_out_len)) {
			fprintf(stderr, "[bauth] calib.dat size check failed: len=%u be32=%u\n",
				calib_out_len, read_be32(calib_out));
			ret = 0x3A;
		} else {
			write_file_buf(calib_path, calib_out, calib_out_len);
			blog(ctx, "Saved valid calib.dat (%u bytes, header=%u+0x74)",
			     calib_out_len, read_be32(calib_out));
		}
	}

	free(calib_in);
	free(calib_out);
	return ret;
}

/* --- Gate #6 probe: call BAuth_Enroll_Init directly --- */

int bauth_test_enroll_init(struct bauth_ctx *ctx, const char *user_id, uint32_t finger_idx)
{
	uint32_t *in = (uint32_t *)ctx->inp_buf;
	uint32_t *out = (uint32_t *)ctx->out_buf;
	uint32_t opcode = 1, timeout_ms = 0;
	int ret, chk;

	do {
		if (opcode != BAUTH_OP_WAIT_INTERRUPT && opcode != BAUTH_OP_TIMEOUT)
			opcode = 1;

		memset(in, 0, 0x178);
		memset(out, 0, 0x0C);
		ctx->fp_tci->cmd_id = BAUTH_CMD_ENROLL_INIT;
		in[0] = BAUTH_CMD_ENROLL_INIT;
		in[2] = opcode;
		in[0x43] = finger_idx;
		in[0x44] = 7;
		memcpy(in + 3, user_id, strnlen(user_id, 0x100));
		memcpy(in + 0x45, ctx->store_dir, strnlen(ctx->store_dir, 100));

		ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
		ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

		ret = tlc_communicate(ctx, BAUTH_CMD_ENROLL_INIT);
		opcode = out[0];
		timeout_ms = out[2];
		blog(ctx, "BAuth_Enroll_Init -> ret=%d (0x%x) out_op=%u timeout=%u",
		     ret, ret, opcode, timeout_ms);
		if (ret != 0)
			return ret;

		chk = check_opcode(ctx, &opcode, ret, 1, 0, timeout_ms);
	} while (chk == 0);

	/* Cancel cleanly since this is only a Gate #6 probe */
	bauth_cancel(ctx, 0x19);
	return (chk == 1) ? 0 : -EIO;
}

/* --- Full Enrollment --- */

int bauth_enroll(struct bauth_ctx *ctx, const char *user_id, uint32_t finger_idx,
		 uint32_t *out_tmpl_len)
{
	uint8_t *tmpl_buf = calloc(1, BAUTH_TMPL_MAX);
	uint8_t *meta_buf = calloc(1, BAUTH_CALIB_MAX);
	uint32_t tmpl_len = 0, progress = 0, quality = 0;
	uint32_t opcode = 1, timeout_ms = 0;
	int ret = 0, chk;

	if (!tmpl_buf || !meta_buf) {
		free(tmpl_buf);
		free(meta_buf);
		return -ENOMEM;
	}

	ctx->cancel_req = 0;

	while (progress < 100 && !ctx->cancel_req) {
		/* Phase 0: BAuth_Enroll_Init */
		opcode = 1;
		do {
			uint32_t *in = (uint32_t *)ctx->inp_buf;
			uint32_t *out = (uint32_t *)ctx->out_buf;

			if (opcode != BAUTH_OP_WAIT_INTERRUPT && opcode != BAUTH_OP_TIMEOUT)
				opcode = 1;

			memset(in, 0, 0x178);
			memset(out, 0, 0x0C);
			ctx->fp_tci->cmd_id = BAUTH_CMD_ENROLL_INIT;
			in[0] = BAUTH_CMD_ENROLL_INIT;
			in[2] = opcode;
			in[0x43] = finger_idx;
			in[0x44] = 7;
			memcpy(in + 3, user_id, strnlen(user_id, 0x100));
			memcpy(in + 0x45, ctx->store_dir, strnlen(ctx->store_dir, 100));

			ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
			ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

			ret = tlc_communicate(ctx, BAUTH_CMD_ENROLL_INIT);
			opcode = out[0];
			timeout_ms = out[2];
			if (ret != 0) {
				fprintf(stderr, "[bauth] BAuth_Enroll_Init failed: %d (0x%x)\n", ret, ret);
				goto out_cancel;
			}
			chk = check_opcode(ctx, &opcode, ret, 1, 0, timeout_ms);
		} while (chk == 0);

		if (chk != 1) {
			ret = (chk == 3) ? -ECANCELED : -EIO;
			goto out_done;
		}

		/* Phase 1: BAuth_Enroll_Do */
		do {
			uint32_t *in = (uint32_t *)ctx->inp_buf;
			uint32_t *out = (uint32_t *)ctx->out_buf;

			memset(in, 0, 0x0C);
			memset(out, 0, 0x11024);
			ctx->fp_tci->cmd_id = BAUTH_CMD_ENROLL_DO;
			in[0] = BAUTH_CMD_ENROLL_DO;
			in[2] = 1;
			ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
			ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

			ret = tlc_communicate(ctx, BAUTH_CMD_ENROLL_DO);
			opcode = out[0];
			timeout_ms = out[2];
			quality = out[3];
			progress = out[4];
			tmpl_len = out[0x3007];
			if (tmpl_len > 0 && tmpl_len <= BAUTH_TMPL_MAX)
				memcpy(tmpl_buf, out + 7, tmpl_len);

			blog(ctx, "BAuth_Enroll_Do -> ret=%d op=%u timeout=%u progress=%u%% quality=0x%x tmpl_len=%u",
			     ret, opcode, timeout_ms, progress, quality, tmpl_len);

			if (ret == 0x30)
				goto out_cancel;
			chk = check_opcode(ctx, &opcode, ret, 1, 1, timeout_ms);
		} while (chk == 0);

		emit_event(ctx, "enroll_progress", progress, quality);

		if (progress == 100 && tmpl_len > 0) {
			char path[256];
			uint32_t op_save = 0x2D;
			uint32_t meta_len = BAUTH_CALIB_MAX;

			if (!validate_bauth_blob(tmpl_buf, tmpl_len)) {
				fprintf(stderr, "[bauth] template size check failed: len=%u be32=%u\n",
					tmpl_len, read_be32(tmpl_buf));
				ret = 0x3A;
				goto out_cancel;
			}
			snprintf(path, sizeof(path), "%s/template_%s_%u.dat",
				 ctx->store_dir, user_id, finger_idx);
			write_file_buf(path, tmpl_buf, tmpl_len);
			if (out_tmpl_len)
				*out_tmpl_len = tmpl_len;
			blog(ctx, "Saved template to %s (%u bytes)", path, tmpl_len);

			/* Save SECAUTH_ID metadata (op 0x2D) */
			if (bauth_control_op(ctx, &op_save, user_id, NULL, 0,
					     meta_buf, &meta_len) == 0 && meta_len > 0) {
				snprintf(path, sizeof(path), "%s/secauth_%s.dat",
					 ctx->store_dir, user_id);
				write_file_buf(path, meta_buf, meta_len);
				blog(ctx, "Saved secauth metadata to %s (%u bytes)", path, meta_len);
			}
		}

		/* Phase 2: BAuth_Enroll_Final */
		do {
			uint32_t *in = (uint32_t *)ctx->inp_buf;
			uint32_t *out = (uint32_t *)ctx->out_buf;

			memset(in, 0, 0x0C);
			memset(out, 0, 0x5018);
			ctx->fp_tci->cmd_id = BAUTH_CMD_ENROLL_FINAL;
			in[0] = BAUTH_CMD_ENROLL_FINAL;
			in[2] = 1;
			ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
			ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

			ret = tlc_communicate(ctx, BAUTH_CMD_ENROLL_FINAL);
			opcode = out[0];
			timeout_ms = out[4];
			chk = check_opcode(ctx, &opcode, ret, 1, 2, timeout_ms);
		} while (chk == 0);
	}

	ret = (progress == 100) ? 0 : -ECANCELED;
	goto out_done;

out_cancel:
	vfs_set_drdy_int(ctx, 0);
	bauth_cancel(ctx, 0x19);
out_done:
	free(tmpl_buf);
	free(meta_buf);
	return ret;
}

/* --- Full Identify --- */

int bauth_identify(struct bauth_ctx *ctx, const char *user_id,
		   uint32_t *matched_finger_id, uint32_t *quality_out)
{
	uint8_t *multi_tmpl = calloc(1, BAUTH_MULTI_TMPL_MAX);
	uint8_t *meta_in = calloc(1, BAUTH_META_MAX);
	uint8_t *upd_tmpl = calloc(1, BAUTH_TMPL_MAX);
	uint8_t hat[BAUTH_HAT_SIZE];
	uint32_t multi_len = 0, meta_len = 0, upd_len = 0;
	uint32_t opcode = 1, timeout_ms = 0;
	uint32_t match_id = 0, match_info2 = 0, quality = 0;
	char path[256];
	int ret = 0, chk, i;

	if (!multi_tmpl || !meta_in || !upd_tmpl) {
		free(multi_tmpl);
		free(meta_in);
		free(upd_tmpl);
		return -ENOMEM;
	}

	/* Load templates 1..4 for user_id */
	for (i = 1; i <= 4; i++) {
		uint32_t flen = 0;
		snprintf(path, sizeof(path), "%s/template_%s_%d.dat", ctx->store_dir, user_id, i);
		if (read_file_buf(path, multi_tmpl + multi_len,
				  BAUTH_MULTI_TMPL_MAX - multi_len, &flen) == 0 && flen > 0) {
			blog(ctx, "Loaded %s (%u bytes)", path, flen);
			multi_len += flen;
		}
	}
	if (multi_len == 0) {
		fprintf(stderr, "[bauth] No enrolled templates found for user '%s' in %s\n",
			user_id, ctx->store_dir);
		ret = -ENOENT;
		goto out_done;
	}

	snprintf(path, sizeof(path), "%s/secauth_%s.dat", ctx->store_dir, user_id);
	read_file_buf(path, meta_in, BAUTH_META_MAX, &meta_len);

	memset(hat, 0, sizeof(hat));
	hat[0x19] = 2; /* HW_AUTH_FINGERPRINT */
	ctx->cancel_req = 0;

	/* Phase 0: BAuth_Identify_Init */
	opcode = 1;
	do {
		uint32_t *in = (uint32_t *)ctx->inp_buf;
		uint32_t *out = (uint32_t *)ctx->out_buf;

		if (opcode != BAUTH_OP_WAIT_INTERRUPT && opcode != BAUTH_OP_TIMEOUT)
			opcode = 1;

		memset(in, 0, 0x785BD);
		memset(out, 0, 0x1A0);
		ctx->fp_tci->cmd_id = BAUTH_CMD_IDENTIFY_INIT;
		in[0] = BAUTH_CMD_IDENTIFY_INIT;
		in[2] = opcode;
		memcpy(in + 3, user_id, strnlen(user_id, 0x100));
		in[0x1E043] = multi_len;
		memcpy(in + 0x43, multi_tmpl, multi_len);
		in[0x1E144] = meta_len;
		if (meta_len > 0)
			memcpy(in + 0x1E044, meta_in, meta_len);
		memcpy(in + 0x1E145, hat, BAUTH_HAT_SIZE);
		memcpy((uint8_t *)in + 0x78559, ctx->store_dir, strnlen(ctx->store_dir, 100));

		ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
		ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

		ret = tlc_communicate(ctx, BAUTH_CMD_IDENTIFY_INIT);
		opcode = out[0];
		timeout_ms = out[2];
		blog(ctx, "BAuth_Identify_Init -> ret=%d op=%u timeout=%u idlist_len=%u",
		     ret, opcode, timeout_ms, out[0x67]);
		if (ret != 0)
			goto out_cancel;
		chk = check_opcode(ctx, &opcode, ret, 2, 0, timeout_ms);
	} while (chk == 0);

	if (chk != 1) {
		ret = (chk == 3) ? -ECANCELED : -EIO;
		goto out_done;
	}

	/* Phase 1: BAuth_Identify_Do */
	do {
		uint32_t *in = (uint32_t *)ctx->inp_buf;
		uint32_t *out = (uint32_t *)ctx->out_buf;

		memset(in, 0, 0x0C);
		memset(out, 0, 0x11089);
		ctx->fp_tci->cmd_id = BAUTH_CMD_IDENTIFY_DO;
		in[0] = BAUTH_CMD_IDENTIFY_DO;
		in[2] = 1;
		ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
		ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

		ret = tlc_communicate(ctx, BAUTH_CMD_IDENTIFY_DO);
		opcode = out[0];
		timeout_ms = out[2];
		quality = out[3];
		match_info2 = out[4]; /* match score (e.g. 95..160 on match, 0 on fail) */
		match_id = out[5];    /* matched template finger_idx (1..4) */
		upd_len = out[0x300E];
		if (upd_len > 0 && upd_len <= BAUTH_TMPL_MAX)
			memcpy(upd_tmpl, out + 0x0E, upd_len);

		blog(ctx, "BAuth_Identify_Do -> ret=%d op=%u timeout=%u score=%u finger_id=%u quality=0x%x upd_len=%u",
		     ret, opcode, timeout_ms, match_info2, match_id, quality, upd_len);

		chk = check_opcode(ctx, &opcode, ret, 2, 1, timeout_ms);
	} while (chk == 0);

	/* If TA returned ret=0 without slot in out[5], fall back to out[4] if 1..4 */
	if (ret == 0 && !(match_id >= 1 && match_id <= 4) &&
	    (match_info2 >= 1 && match_info2 <= 4))
		match_id = match_info2;

	/* Adaptive template update */
	if (match_id >= 1 && match_id <= 4 && upd_len > 0 && validate_bauth_blob(upd_tmpl, upd_len)) {
		snprintf(path, sizeof(path), "%s/template_%s_%u.dat", ctx->store_dir, user_id, match_id);
		write_file_buf(path, upd_tmpl, upd_len);
		blog(ctx, "Updated adaptive template %s (%u bytes)", path, upd_len);
	}

	/* Phase 2: BAuth_Identify_Final */
	do {
		uint32_t *in = (uint32_t *)ctx->inp_buf;
		uint32_t *out = (uint32_t *)ctx->out_buf;

		memset(in, 0, 0x0C);
		memset(out, 0, 0x5018);
		ctx->fp_tci->cmd_id = BAUTH_CMD_IDENTIFY_FINAL;
		in[0] = BAUTH_CMD_IDENTIFY_FINAL;
		in[2] = 1;
		ctx->fp_tci->inp_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->inp_map.sVirtualAddr;
		ctx->fp_tci->out_vaddr = (uint64_t)(uint32_t)(uintptr_t)ctx->out_map.sVirtualAddr;

		int fret = tlc_communicate(ctx, BAUTH_CMD_IDENTIFY_FINAL);
		opcode = out[0];
		timeout_ms = out[4];
		chk = check_opcode(ctx, &opcode, fret, 2, 2, timeout_ms);
	} while (chk == 0);

	if (matched_finger_id)
		*matched_finger_id = match_id;
	if (quality_out)
		*quality_out = quality;
	goto out_done;

out_cancel:
	vfs_set_drdy_int(ctx, 0);
	bauth_cancel(ctx, 0x19);
out_done:
	free(multi_tmpl);
	free(meta_in);
	free(upd_tmpl);
	return ret;
}
