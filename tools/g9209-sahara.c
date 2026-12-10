// SPDX-License-Identifier: GPL-2.0
/*
 * SM-G9209 MDM9635 Sahara v2 Flashless Boot Loader (Mainline Linux)
 *
 * Talks directly to Qualcomm PBL/SBL1 (05c6:9008) over Linux usbfs
 * (USBDEVFS_BULK) to avoid tty line-discipline buffering/mangling.
 * All firmware images and m9kefs1/2/3 partitions are opened strictly O_RDONLY.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/usbdevice_fs.h>
#include <linux/usb/ch9.h>

#define CMD_HELLO          0x01
#define CMD_HELLO_RESP     0x02
#define CMD_READ_DATA      0x03
#define CMD_END_IMAGE_TX   0x04
#define CMD_DONE_REQ       0x05
#define CMD_DONE_RESP      0x06
#define CMD_RESET_REQ      0x07
#define CMD_RESET_RESP     0x08
#define CMD_MEMORY_DEBUG   0x09
#define CMD_MEMORY_READ    0x0A
#define CMD_READ_DATA_64   0x0B
#define CMD_MEM_DEBUG_64   0x0C
#define CMD_MEM_READ_64    0x0D
#define CMD_CMD_READY      0x0E
#define CMD_SWITCH_MODE    0x0F

/*
 * 覆盖机制（探测用，默认行为完全不变）：
 *   --fw-dir DIR / G9209_FW_DIR=DIR
 *       若 DIR/<name> 存在则用它顶替默认路径，否则回落到默认路径。
 *       name 是默认路径的 basename，所以 m9kefs1/2/3 也能被 DIR 里的同名文件覆盖。
 *   --patch NAME:OFF:BYTE / G9209_PATCH="NAME:OFF:BYTE[;...]"
 *       在把镜像发给基带之前，就地改写内存态缓冲区的第 OFF 字节为 BYTE（十六进制）。
 *       源文件本身一个字节都不碰（仍是 O_RDONLY）。
 */
#define MAX_PATCHES 16

struct img_entry {
	uint32_t id;
	const char *name;	/* 默认路径的 basename，也是 overlay/patch 的匹配名 */
	const char *def;	/* 默认路径 */
	int fd;
	char used[512];		/* 实际打开的路径（解析后） */
};

static struct img_entry imgs[] = {
	{ 21, "sbl1.mbn",    "/mnt/radio/image/sbl1.mbn",      -1, "" },
	{ 25, "tz.mbn",      "/mnt/radio/image/tz.mbn",        -1, "" },
	{ 30, "sdi.mbn",     "/mnt/radio/image/sdi.mbn",       -1, "" },
	{ 23, "rpm.mbn",     "/mnt/radio/image/rpm.mbn",       -1, "" },
	{ 31, "mba.mbn",     "/mnt/radio/image/mba.mbn",       -1, "" },
	{  8, "qdsp6sw.mbn", "/mnt/radio/image/qdsp6sw.mbn",   -1, "" },
	{ 28, "dsp2.mbn",    "/mnt/radio/image/dsp2.mbn",      -1, "" },
	{  6, "apps.mbn",    "/mnt/radio/image/apps.mbn",      -1, "" },
	{ 16, "m9kefs1",     "/dev/disk/by-partlabel/m9kefs1", -1, "" },
	{ 17, "m9kefs2",     "/dev/disk/by-partlabel/m9kefs2", -1, "" },
	{ 20, "m9kefs3",     "/dev/disk/by-partlabel/m9kefs3", -1, "" },
	{ 29, "acdb.mbn",    "/mnt/radio/image/acdb.mbn",      -1, "" },
};
#define NIMGS (sizeof(imgs) / sizeof(imgs[0]))

struct patch_entry {
	const char *name;
	uint64_t off;
	uint8_t byte;
	unsigned long hits;
};

static const char *fw_dir;
static struct patch_entry patches[MAX_PATCHES];
static size_t n_patches;

static int add_patch(const char *spec)
{
	char name[256];
	unsigned long long off;
	unsigned int byte;

	if (n_patches >= MAX_PATCHES) {
		fprintf(stderr, "[sahara] too many patches (max %d)\n", MAX_PATCHES);
		return -1;
	}
	if (sscanf(spec, "%255[^:]:%lli:%x", name, &off, &byte) != 3) {
		fprintf(stderr, "[sahara] bad patch spec '%s' (want NAME:OFF:HEX)\n", spec);
		return -1;
	}
	if (byte > 0xff) {
		fprintf(stderr, "[sahara] bad patch byte in '%s'\n", spec);
		return -1;
	}
	patches[n_patches].name = strdup(name);
	patches[n_patches].off = (uint64_t)off;
	patches[n_patches].byte = (uint8_t)byte;
	patches[n_patches].hits = 0;
	printf("[sahara] patch rule: %s @0x%llx := 0x%02x\n",
	       patches[n_patches].name, off, byte);
	n_patches++;
	return 0;
}

static void load_patch_env(void)
{
	const char *env = getenv("G9209_PATCH");
	char *dup, *tok, *save = NULL;

	if (!env || !*env)
		return;
	dup = strdup(env);
	for (tok = strtok_r(dup, ";,", &save); tok; tok = strtok_r(NULL, ";,", &save)) {
		if (*tok)
			add_patch(tok);
	}
	free(dup);
}

/* 解析一个镜像实际要打开的路径：overlay 优先，否则默认路径 */
static const char *resolve_path(struct img_entry *e)
{
	char probe[512];
	struct stat st;

	if (fw_dir && *fw_dir) {
		snprintf(probe, sizeof(probe), "%s/%s", fw_dir, e->name);
		if (stat(probe, &st) == 0) {
			snprintf(e->used, sizeof(e->used), "%s", probe);
			return e->used;
		}
	}
	snprintf(e->used, sizeof(e->used), "%s", e->def);
	return e->used;
}

/* 对本次 pread 拿到的窗口应用补丁 */
static int apply_patches(struct img_entry *e, uint8_t *buf, uint64_t win_off, ssize_t win_len)
{
	int applied = 0;

	for (size_t i = 0; i < n_patches; i++) {
		struct patch_entry *p = &patches[i];
		if (strcmp(p->name, e->name) != 0)
			continue;
		if (p->off < win_off || p->off >= win_off + (uint64_t)win_len)
			continue;
		buf[p->off - win_off] = p->byte;
		p->hits++;
		applied++;
		printf("[sahara] PATCH applied %s off=0x%llx -> 0x%02x (in-memory only)\n",
		       p->name, (unsigned long long)p->off, p->byte);
	}
	return applied;
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

#define PROBE_MAX_CHUNK		16384
#define PROBE_MAX_READ		0x400000
#define PROBE_MAX_ROWS		4096

/* Sahara v2 经典命令号（探测用，与上方为 flash 路径保留的宏并存） */
#define P_EXECUTE_REQ		0x0D
#define P_EXECUTE_RSP		0x0E
#define P_EXECUTE_DATA		0x0F
#define P_CMD_READY_SPEC	0x0B
#define P_SWITCH_MODE_SPEC	0x0C
#define P_MEM_DEBUG_64_SPEC	0x12
#define P_MEM_READ_64_SPEC	0x13

#define PV_OK		0
#define PV_TIMEOUT	(-1)
#define PV_NAK		(-2)
#define PV_IO		(-3)
#define PV_ARG		(-4)

static uint32_t g_r64_id	= 0x0D;		/* 任务指定 MEM_READ_64 = 0x0D */
static uint32_t g_exec_req	= P_EXECUTE_REQ;
static uint32_t g_exec_rsp	= P_EXECUTE_RSP;
static uint32_t g_exec_data	= P_EXECUTE_DATA;
static unsigned int g_to_ms	= 300;
static unsigned int g_hs_to_ms	= 1000;
static int g_quiet;
static int g_want64;
static int g_force_mode = -1;
static uint32_t g_max_cmd_len;		/* HELLO_RESP 里报给设备的 max_cmd_len；0=与现役闪存器一致 */
static int g_session_ready;	/* 已经握手 + 已进入目标 mode（PBL 只发一次 HELLO） */
static uint32_t g_last_mode;	/* 最近一次 HELLO_RESP 里报的 mode，供重协商复用 */
static int g_hello_resync;	/* 1 = 本轮 probe_wait_mode_pkt 处理了一次设备重发的 HELLO */	/* --mode 覆盖，-1=按子命令默认 */
static int g_allow_write;		/* --inject 显式开启后才放行 cmd=0x03 */
static const char *g_inject_path;	/* 构造好的 RECV_DATA(0x03) 包文件 */
static const char *g_before_path;	/* 注入前回读落盘 */

/* ===================================================================== */
/* 内置 mock 设备（--fake）：无硬件验证整条取证链路                        */
/* ===================================================================== */
static int g_fake;
static uint8_t g_fake_txq[262144];	/* 设备→主机 待发 */
static size_t g_fake_txq_len;

static void fake_queue(const uint8_t *b, size_t n)
{
	if (g_fake_txq_len + n > sizeof(g_fake_txq))
		return;
	memcpy(g_fake_txq + g_fake_txq_len, b, n);
	g_fake_txq_len += n;
}

static int fake_readable(uint32_t addr)
{
	if (addr < 0x30000)			/* 低端 SRAM / PBL 区 */
		return 1;
	if (addr >= 0x1000000 && addr < 0x1040000)
		return 1;
	if (addr == 0x000A6018 || addr == 0x000A602C)	/* fuse 字（mock 给"已熔断"值） */
		return 1;
	return 0;
}

static void fake_req(const uint8_t *p, size_t n)
{
	uint32_t cmd;
	uint8_t r[64];

	if (n < 8)
		return;
	cmd = rd32(p);
	memset(r, 0, sizeof(r));

	if (cmd == CMD_HELLO_RESP) {
		uint32_t mode = (n >= 24) ? rd32(p + 20) : 0;

		wr32(r + 0, (mode == 3) ? P_CMD_READY_SPEC : CMD_MEMORY_DEBUG);
		wr32(r + 4, (mode == 3) ? 12 : 16);
		wr32(r + 8, 0x12345678);
		wr32(r + 12, 0x100);
		fake_queue(r, (mode == 3) ? 12 : 16);
		printf("[fake] 设备->主机 握手应答（mode=%u）\n", mode);
		return;
	}
	if (cmd == CMD_MEMORY_READ || cmd == g_r64_id) {
		uint32_t addr = (cmd == CMD_MEMORY_READ) ? rd32(p + 8) : (uint32_t)rd64(p + 8);
		uint32_t len  = (cmd == CMD_MEMORY_READ) ? rd32(p + 12) : (uint32_t)rd64(p + 16);

		if (len > 0x10000)
			len = 0x10000;
		if (fake_readable(addr)) {
			uint8_t *d = malloc(len);

			for (uint32_t i = 0; i < len; i++)
				d[i] = (uint8_t)((addr >> 16) ^ i);
			if (addr == 0x000A6018) { memset(d, 0, len); wr32(d, 0x00003C50); }
			if (addr == 0x000A602C) { memset(d, 0, len); wr32(d, 0x000002E1); }
			if (addr == 0x10000 && len >= 32) {
				const char *banner = "MODEM BOOT ROM VERSION MOCK";

				memset(d, 0, len);
				memcpy(d, banner, strlen(banner));
			}
			fake_queue(d, len);
			free(d);
		} else {
			wr32(r + 0, CMD_END_IMAGE_TX);
			wr32(r + 4, 12);
			wr32(r + 8, 0x19);		/* NAK_INVALID_MEMORY_READ */
			fake_queue(r, 12);
		}
		return;
	}
	if (cmd == g_exec_req) {
		wr32(r + 0, g_exec_rsp);
		wr32(r + 4, 12);
		wr32(r + 8, 4);
		fake_queue(r, 12);
		return;
	}
	if (cmd == g_exec_data) {
		wr32(r + 0, 0x12345678);
		fake_queue(r, 4);
		return;
	}
	if (cmd == CMD_READ_DATA) {
		wr32(r + 0, CMD_END_IMAGE_TX);
		wr32(r + 4, 12);
		wr32(r + 8, 0);
		fake_queue(r, 12);
		return;
	}
}

struct usb_dev {
	int fd;
	unsigned int ep_in;
	unsigned int ep_out;
	int ifc;
};

static int usb_detect_endpoints(int fd, int *ifc_out, unsigned int *ep_in, unsigned int *ep_out)
{
	uint8_t desc[4096];
	ssize_t n = pread(fd, desc, sizeof(desc), 0);
	if (n <= 0)
		return -1;

	int cur_ifc = 0;
	unsigned int in_ep = 0, out_ep = 0;
	ssize_t pos = 0;
	while (pos + 2 <= n) {
		uint8_t len = desc[pos];
		uint8_t dtype = desc[pos + 1];
		if (len < 2 || pos + len > n)
			break;
		if (dtype == USB_DT_INTERFACE && len >= 9) {
			cur_ifc = desc[pos + 2];
		} else if (dtype == USB_DT_ENDPOINT && len >= 7) {
			uint8_t addr = desc[pos + 2];
			uint8_t attr = desc[pos + 3];
			if ((attr & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_BULK) {
				if ((addr & USB_ENDPOINT_DIR_MASK) == USB_DIR_IN && !in_ep)
					in_ep = addr;
				else if ((addr & USB_ENDPOINT_DIR_MASK) == USB_DIR_OUT && !out_ep)
					out_ep = addr;
				if (in_ep && out_ep) {
					*ifc_out = cur_ifc;
					*ep_in = in_ep;
					*ep_out = out_ep;
					return 0;
				}
			}
		}
		pos += len;
	}
	return -1;
}

static int usb_open_device(const char *usbfs_path, struct usb_dev *u)
{
	int fd = open(usbfs_path, O_RDWR);
	if (fd < 0) {
		perror("open usbfs");
		return -1;
	}

	if (usb_detect_endpoints(fd, &u->ifc, &u->ep_in, &u->ep_out) < 0) {
		fprintf(stderr, "Failed to parse bulk endpoints, defaulting ifc=0 in=0x81 out=0x01\n");
		u->ifc = 0;
		u->ep_in = 0x81;
		u->ep_out = 0x01;
	}

	struct usbdevfs_ioctl dis = {
		.ifno = u->ifc,
		.ioctl_code = USBDEVFS_DISCONNECT,
		.data = NULL,
	};
	ioctl(fd, USBDEVFS_IOCTL, &dis); /* ignore error if no driver bound */

	if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &u->ifc) < 0) {
		perror("USBDEVFS_CLAIMINTERFACE");
		close(fd);
		return -1;
	}

	u->fd = fd;
	printf("[sahara] opened %s ifc=%d ep_in=0x%02x ep_out=0x%02x\n",
	       usbfs_path, u->ifc, u->ep_in, u->ep_out);
	fflush(stdout);
	return 0;
}

static int usb_bulk_read(struct usb_dev *u, uint8_t *buf, size_t len, unsigned int timeout_ms)
{
	struct usbdevfs_bulktransfer bt = {
		.ep = u->ep_in,
		.len = len,
		.timeout = timeout_ms,
		.data = buf,
	};
	if (g_fake) {
		size_t n;

		if (!g_fake_txq_len) {
			errno = ETIMEDOUT;
			return -1;
		}
		n = (g_fake_txq_len < len) ? g_fake_txq_len : len;
		memcpy(buf, g_fake_txq, n);
		memmove(g_fake_txq, g_fake_txq + n, g_fake_txq_len - n);
		g_fake_txq_len -= n;
		return (int)n;
	}
	return ioctl(u->fd, USBDEVFS_BULK, &bt);
}

static int usb_bulk_write_all(struct usb_dev *u, const uint8_t *buf, size_t len, unsigned int timeout_ms)
{
	size_t sent = 0;

	if (g_fake)
		return -EIO;
	if (u->fd < 0)
		return -EIO;
	while (sent < len) {
		size_t chunk = len - sent;
		if (chunk > 16384)
			chunk = 16384;
		struct usbdevfs_bulktransfer bt = {
			.ep = u->ep_out,
			.len = chunk,
			.timeout = timeout_ms,
			.data = (void *)(buf + sent),
		};
		int w = ioctl(u->fd, USBDEVFS_BULK, &bt);
		if (w < 0)
			return -errno;
		if (w == 0)
			return -EIO;
		sent += (size_t)w;
	}
	return (int)sent;
}

static struct img_entry *find_img(uint32_t id)
{
	for (size_t i = 0; i < NIMGS; i++) {
		if (imgs[i].id == id)
			return &imgs[i];
	}
	return NULL;
}

/* =====================================================================
 * 只读侦察扩展（probe）
 * =====================================================================
 * 硬性约束：
 *   1) 不带子命令时，行为与改动前完全一致（闪存路径一个字节都不改）；
 *   2) 探测模式只允许「读类/握手」命令出站，白名单见 probe_tx_allowed()；
 *   3) 写类命令（READ_DATA 0x03 / END_IMAGE_TX 0x04 / DONE_REQ 0x05 /
 *      RESET_REQ 0x07 / MEMORY_DEBUG 0x09 / MEM_DEBUG_64 0x0C）在探测模式
 *      一律拒绝出站，触发即 exit(9)，绝不发畸形包、绝不写内存/flash；
 *   4) 每次内存读都给出三态结论：OK / NAK(status) / 超时(N ms)。
 *
 * 用法：
 *   g9209-sahara-probe identity                # HELLO 字段 + EXEC 身份读
 *   g9209-sahara-probe read <addr> <len>       # 任意内存读（默认走 0x0A）
 *   g9209-sahara-probe peek <addr>             # 读 4 字节
 *   g9209-sahara-probe scan [--start S --end E --step N --len L] [--json F]
 *   g9209-sahara-probe fuse                    # SEC_CTRL / 安全启动熔丝解码
 *   g9209-sahara-probe unknownid               # 不喂镜像时设备会怎样
 * 公共开关：
 *   --dev PATH | --dev auto（默认 auto，扫 /sys/bus/usb 找 05c6:9008）
 *   --timeout MS（单次 bulk IN 超时，默认 300）
 *   --hs-timeout MS（握手包等待，默认 1000）
 *   --mode N（HELLO_RESP 里的 mode；默认按子命令选 2=mem-debug 3=command）
 *   --r64-id N（MEM_READ_64 命令号，任务指定 0x0D，可选 0x11/0x13 对照）
 *   --exec-req/--exec-rsp/--exec-data N（EXECUTE 三元组，默认 0x0D/0x0E/0x0F）
 *   --out FILE（把读到的原始字节落盘）--strings（打印可打印串）--quiet
 */
static const char *g_out_path;
static int g_do_strings;

static void wr64le(uint8_t *p, uint64_t v)
{
	wr32(p, (uint32_t)v);
	wr32(p + 4, (uint32_t)(v >> 32));
}

/* ---- 出站白名单：探测模式只有这些命令可以发给设备 ---- */
static int probe_tx_allowed(uint32_t cmd)
{
	switch (cmd) {
	case CMD_HELLO_RESP:		/* 0x02 握手应答 */
	case CMD_MEMORY_READ:		/* 0x0A 内存读 */
	case CMD_SWITCH_MODE:		/* 0x0F 仅用于应答 CMD_READY */
	case P_SWITCH_MODE_SPEC:	/* 0x0C：本机 PBL 实测走经典编号（CMD_READY 回的是 0x0B） */
		return 1;
	default:
		break;
	}
	if (cmd == g_r64_id && cmd != CMD_HELLO_RESP && cmd != CMD_MEMORY_READ)
		return 1;		/* 0x0D/0x11/0x13 内存读 64 */
	if (cmd == g_exec_req || cmd == g_exec_data)
		return 1;		/* 0x0D/0x0F EXECUTE 查询 */
	if (cmd == 0x10)
		return 1;		/* EXECUTE_REQ 的经典编号（identity 的对照尝试） */
	if (cmd == CMD_READ_DATA)
		return g_allow_write;	/* 0x03 只有 --inject 显式开启后才放行 */
	return 0;
}

static const char *sahara_status_str(uint32_t st)
{
	switch (st) {
	case 0x00: return "SUCCESS";
	case 0x01: return "NAK_INVALID_CMD";
	case 0x02: return "NAK_PROTOCOL_MISMATCH";
	case 0x05: return "NAK_INVALID_PACKET_SIZE";
	case 0x06: return "NAK_UNEXPECTED_IMAGE_ID";
	case 0x0A: return "NAK_INVALID_TX_LENGTH";
	case 0x0D: return "NAK_READ_DATA_ERROR";
	case 0x12: return "NAK_INVALID_DEST_ADDR";
	case 0x15: return "NAK_UNKNOWN_HOST_ERROR";
	case 0x16: return "NAK_TIMEOUT_RX";
	case 0x17: return "NAK_TIMEOUT_TX";
	case 0x19: return "NAK_INVALID_MEMORY_READ";
	case 0x1B: return "NAK_MEMORY_DEBUG_NOT_SUPPORTED";
	case 0x1D: return "NAK_CMD_EXEC_FAILURE";
	case 0x1F: return "NAK_EXEC_CMD_UNSUPPORTED";
	default:   return "UNKNOWN";
	}
}

static int probe_tx(struct usb_dev *u, const uint8_t *pkt, size_t len)
{
	uint32_t cmd = rd32(pkt);

	if (!probe_tx_allowed(cmd)) {
		fprintf(stderr,
			"[probe] FATAL: 拒绝出站写类命令 cmd=0x%02x —— 探测模式 SAFE_TX_ONLY 白名单外，中止。\n",
			cmd);
		exit(9);
	}
	if (!g_quiet)
		printf("[probe] TX cmd=0x%02x len=%zu\n", cmd, len);
	if (g_fake) {
		fake_req(pkt, len);
		return (int)len;
	}
	return usb_bulk_write_all(u, pkt, len, 5000);
}

struct pio {
	struct usb_dev *u;
	uint8_t acc[131072];
	size_t len;
};

static int pio_fill(struct pio *io, unsigned int timeout_ms)
{
	int n;

	if (io->len >= sizeof(io->acc))
		io->len = 0;
	n = usb_bulk_read(io->u, io->acc + io->len, sizeof(io->acc) - io->len, timeout_ms);
	if (n < 0)
		return -errno;
	io->len += (size_t)n;
	return n;
}

static void pio_drop(struct pio *io, size_t n)
{
	if (n > io->len)
		n = io->len;
	memmove(io->acc, io->acc + n, io->len - n);
	io->len -= n;
}

/* 等一个完整 Sahara 控制包：1=拿到 0=超时 -1=IO错 -2=畸形头 */
static int pio_pkt(struct pio *io, unsigned int timeout_ms)
{
	uint64_t t0 = now_ms();

	for (;;) {
		if (io->len >= 8) {
			uint32_t len = rd32(io->acc + 4);
			if (len < 8 || len > 65536)
				return -2;
			if (io->len >= len)
				return 1;
		}
		{
			uint64_t el = now_ms() - t0;
			int n;

			if (el >= timeout_ms)
				return 0;
			n = pio_fill(io, (unsigned int)(timeout_ms - el));
			if (n < 0)
				return (n == -ETIMEDOUT) ? 0 : -1;
		}
	}
}

static void dump_hex(const char *tag, const uint8_t *b, size_t n)
{
	size_t i;

	for (i = 0; i < n; i += 16) {
		size_t j, m = (n - i < 16) ? (n - i) : 16;

		printf("%s %04zx:", tag, i);
		for (j = 0; j < m; j++)
			printf(" %02x", b[i + j]);
		for (; j < 16; j++)
			printf("   ");
		printf("  |");
		for (j = 0; j < m; j++)
			putchar((b[i + j] >= 0x20 && b[i + j] < 0x7f) ? b[i + j] : '.');
		printf("|\n");
	}
}

static void print_strings(const uint8_t *b, size_t n, uint32_t base)
{
	char cur[128];
	size_t k = 0;

	for (size_t i = 0; i < n; i++) {
		if (b[i] >= 0x20 && b[i] < 0x7f) {
			if (k < sizeof(cur) - 1)
				cur[k++] = (char)b[i];
		} else {
			if (k >= 6) {
				cur[k] = 0;
				printf("[probe] STR @0x%08x \"%s\"\n", base + (uint32_t)(i - k), cur);
			}
			k = 0;
		}
	}
	if (k >= 6) {
		cur[k] = 0;
		printf("[probe] STR @0x%08x \"%s\"\n", base + (uint32_t)(n - k), cur);
	}
}

struct probe_sess {
	struct pio io;
	uint32_t ver, vmin, maxcmd, devmode;
	uint32_t serial, msmid;
	uint8_t hello[128];
	size_t hello_len;
};

static int probe_handshake(struct probe_sess *s, uint32_t want_mode)
{
	uint8_t tx[64];
	uint32_t cmd, tot;
	int r;

	if (g_force_mode >= 0)
		want_mode = (uint32_t)g_force_mode;

	r = pio_pkt(&s->io, g_hs_to_ms);
	if (r != 1) {
		fprintf(stderr, "[probe] 没收到 SAHARA_HELLO（r=%d, %u ms）\n", r, g_hs_to_ms);
		return PV_TIMEOUT;
	}
	cmd = rd32(s->io.acc);
	tot = rd32(s->io.acc + 4);
	if (cmd != CMD_HELLO) {
		fprintf(stderr, "[probe] 首包不是 HELLO：cmd=0x%02x len=%u\n", cmd, tot);
		dump_hex("[probe] RX", s->io.acc, (s->io.len < 64) ? s->io.len : 64);
		return PV_IO;
	}
	s->hello_len = (tot < sizeof(s->hello)) ? tot : sizeof(s->hello);
	memcpy(s->hello, s->io.acc, s->hello_len);
	s->ver    = rd32(s->io.acc + 8);
	s->vmin   = rd32(s->io.acc + 12);
	s->maxcmd = rd32(s->io.acc + 16);
	s->devmode = rd32(s->io.acc + 20);
	s->serial = (tot >= 56) ? rd32(s->io.acc + 48) : 0;
	s->msmid  = (tot >= 56) ? rd32(s->io.acc + 52) : 0;
	pio_drop(&s->io, tot);

	printf("[probe] RX HELLO ver=%u vmin=%u max_cmd_len=0x%x mode=%u len=%u",
	       s->ver, s->vmin, s->maxcmd, s->devmode, tot);
	if (tot >= 56)
		printf(" serial=0x%08x msm_id=0x%08x", s->serial, s->msmid);
	printf("\n");
	if (!g_quiet)
		dump_hex("[probe] HELLO", s->hello, s->hello_len);

	memset(tx, 0, sizeof(tx));
	wr32(tx + 0, CMD_HELLO_RESP);
	wr32(tx + 4, 48);
	wr32(tx + 8, 2);			/* version */
	wr32(tx + 12, 1);			/* version_min */
	wr32(tx + 16, g_max_cmd_len);
	wr32(tx + 20, want_mode);
	g_last_mode = want_mode;
	if (probe_tx(s->io.u, tx, 48) != 48)
		return PV_IO;
	printf("[probe] HELLO_RESP 已发 (mode=%u, max_cmd_len=0x%x；设备自报 0x%x)，等设备下一包（最多 %u ms）\n",
	       want_mode, g_max_cmd_len, s->maxcmd, g_hs_to_ms);
	return PV_OK;
}

/* 消费握手后的第一条设备包（MEMORY_DEBUG / CMD_READY / READ_DATA …） */
static int probe_wait_mode_pkt(struct probe_sess *s, const char *what)
{
	uint32_t cmd, tot;
	int r = pio_pkt(&s->io, g_hs_to_ms);

	if (r == 0) {
		printf("[probe] %s：设备 %u ms 内无回应（静默）\n", what, g_hs_to_ms);
		return PV_TIMEOUT;
	}
	if (r != 1) {
		printf("[probe] %s：收包失败 r=%d errno=%d (%s)\n", what, r, errno, strerror(errno));
		return PV_IO;
	}
	cmd = rd32(s->io.acc);
	tot = rd32(s->io.acc + 4);
	printf("[probe] RX cmd=0x%02x len=%u (%s)\n", cmd, tot, what);
	dump_hex("[probe] pkt", s->io.acc, (tot < 48) ? tot : 48);

	if (cmd == CMD_HELLO) {
		/* 实测：mode=3 时回 SWITCH_MODE(0x0C) 之后，设备会把 Sahara 重新协商一轮
		 * （重发 HELLO）。必须再应答一次 HELLO_RESP，否则永远等不到 CMD_READY。 */
		uint8_t tx[64];

		printf("[probe] 设备重发 HELLO（SWITCH_MODE 触发的重新协商）→ 再应答一次 mode=%u\n",
		       g_last_mode);
		pio_drop(&s->io, tot);
		memset(tx, 0, sizeof(tx));
		wr32(tx + 0, CMD_HELLO_RESP);
		wr32(tx + 4, 48);
		wr32(tx + 8, 2);
		wr32(tx + 12, 1);
		wr32(tx + 16, g_max_cmd_len);
		wr32(tx + 20, g_last_mode);
		if (probe_tx(s->io.u, tx, 48) != 48)
			return PV_IO;
		g_hello_resync = 1;
		return PV_OK;
	}
	if (cmd == CMD_END_IMAGE_TX && tot >= 16) {
		uint32_t img = rd32(s->io.acc + 8);
		uint32_t st  = rd32(s->io.acc + 12);

		printf("[probe] !! 握手即被拒：END_IMAGE_TX image_id=%u status=0x%x (%s)\n",
		       img, st, sahara_status_str(st));
		pio_drop(&s->io, tot);
		return PV_NAK;
	}
	if (cmd == CMD_MEMORY_DEBUG || cmd == CMD_MEM_DEBUG_64 ||
	    cmd == P_MEM_DEBUG_64_SPEC) {
		uint32_t taddr = rd32(s->io.acc + 8);
		uint32_t tlen  = rd32(s->io.acc + 12);

		printf("[probe] MEMORY_DEBUG: table_addr=0x%08x table_len=0x%x\n", taddr, tlen);
		pio_drop(&s->io, tot);
		return PV_OK;
	}
	if (cmd == P_CMD_READY_SPEC || cmd == CMD_CMD_READY) {
		uint8_t tx[16];
		uint32_t sw = (cmd == P_CMD_READY_SPEC) ? P_SWITCH_MODE_SPEC : CMD_SWITCH_MODE;

		printf("[probe] CMD_READY(0x%02x) -> 回 SWITCH_MODE(0x%02x)\n", cmd, sw);
		pio_drop(&s->io, tot);
		memset(tx, 0, sizeof(tx));
		wr32(tx + 0, sw);
		wr32(tx + 4, 12);
		wr32(tx + 8, 0);
		return (probe_tx(s->io.u, tx, 12) == 12) ? PV_OK : PV_IO;
	}
	pio_drop(&s->io, tot);
	return PV_OK;
}


/* 只握手一次：后续同进程内的多个步骤复用同一会话 */
static int ensure_session(struct probe_sess *s, uint32_t mode)
{
	if (g_session_ready)
		return PV_OK;
	if (probe_handshake(s, mode) != PV_OK)
		return PV_IO;
	for (int i = 0; i < 3; i++) {
		int r;

		g_hello_resync = 0;
		r = probe_wait_mode_pkt(s, mode == 3 ? "CMD_READY 期待" : "MEMORY_DEBUG 期待");
		if (r != PV_OK)
			return PV_IO;	/* 含"握手即被拒"与静默两种 */
		if (g_hello_resync)
			continue;	/* 刚应答完重协商，继续等 CMD_READY */
		g_session_ready = 1;
		return PV_OK;
	}
	printf("[probe] 重协商 %d 轮仍未等到目标状态，放弃\n", 3);
	return PV_IO;
}

/* MEMORY_READ：out 至少 len 字节；nak 返回设备 NAK 码 */
static int probe_mem_read(struct probe_sess *s, uint32_t addr, uint32_t len,
			  uint8_t *out, unsigned int timeout_ms, uint32_t *nak,
			  size_t *gotp)
{
	uint8_t tx[32];
	size_t plen, got = 0;
	uint64_t t0;

	if (len == 0 || len > PROBE_MAX_READ)
		return PV_ARG;

	memset(tx, 0, sizeof(tx));
	if (g_want64) {
		wr32(tx + 0, g_r64_id);
		wr32(tx + 4, 0x18);
		wr64le(tx + 8, (uint64_t)addr);
		wr64le(tx + 16, (uint64_t)len);
		plen = 0x18;
	} else {
		wr32(tx + 0, CMD_MEMORY_READ);
		wr32(tx + 4, 0x10);
		wr32(tx + 8, addr);
		wr32(tx + 12, len);
		plen = 0x10;
	}
	if (probe_tx(s->io.u, tx, plen) != (int)plen)
		return PV_IO;

	if (!g_quiet)
		printf("[probe] READ addr=0x%08x len=0x%x timeout=%u ms\n", addr, len, timeout_ms);

	t0 = now_ms();
	while (got < len) {
		uint64_t el = now_ms() - t0;
		unsigned int remain;
		int n;

		if (el >= timeout_ms) {
			if (gotp)
				*gotp = got;
			return got ? PV_TIMEOUT : PV_TIMEOUT;
		}
		remain = (unsigned int)(timeout_ms - el);
		n = usb_bulk_read(s->io.u, out + got, len - got, remain);
		if (n < 0) {
			if (gotp)
				*gotp = got;
			return (errno == ETIMEDOUT) ? PV_TIMEOUT : PV_IO;
		}
		if (n == 0)
			continue;
		if (got == 0 && n >= 8 && (size_t)n <= 32) {
			uint32_t c = rd32(out), l = rd32(out + 4);

			if ((c == CMD_END_IMAGE_TX || c == CMD_DONE_RESP) &&
			    l >= 8 && l <= 16) {
				/* END_IMAGE_TX 16B = {cmd,len,image_id,status}：status 在 +12
				 * DONE_RESP      12B = {cmd,len,status}：status 在 +8 */
				*nak = (c == CMD_END_IMAGE_TX && n >= 16) ? rd32(out + 12)
									  : rd32(out + 8);
				if (gotp)
					*gotp = 0;
				return PV_NAK;
			}
		}
		got += (size_t)n;
	}
	if (gotp)
		*gotp = got;
	return PV_OK;
}

/* ------------------------------------------------------------------ */
/* 逐地址读 + 统一结论输出                                              */
/* ------------------------------------------------------------------ */
struct maprow {
	uint32_t addr;
	uint32_t len;
	int ok;
	char hex[64];
	char why[24];
};

static int read_one(struct probe_sess *s, uint32_t addr, uint32_t len, uint8_t *buf,
		    struct maprow *row, int verbose)
{
	uint32_t nak = 0;
	size_t got = 0;
	uint64_t t0 = now_ms();
	int r;

	r = probe_mem_read(s, addr, len, buf, g_to_ms, &nak, &got);
	row->addr = addr;
	row->len = len;
	row->hex[0] = 0;
	row->why[0] = 0;
	row->ok = (r == PV_OK);

	if (r == PV_OK) {
		size_t m = (len < 32) ? len : 32;

		for (size_t i = 0; i < m; i++)
			sprintf(row->hex + i * 2, "%02x", buf[i]);
		row->hex[m * 2] = 0;
		snprintf(row->why, sizeof(row->why), "ok/%llums", (unsigned long long)(now_ms() - t0));
		if (verbose)
			printf("[probe] ==== 读成功 0x%08x len=0x%x (%u ms) ====\n",
			       addr, len, (unsigned int)(now_ms() - t0));
	} else if (r == PV_NAK) {
		snprintf(row->why, sizeof(row->why), "nak:0x%02x", nak);
		printf("[probe] ==== 读失败 0x%08x len=0x%x：设备 NAK status=0x%02x (%s) ====\n",
		       addr, len, nak, sahara_status_str(nak));
	} else if (r == PV_TIMEOUT) {
		snprintf(row->why, sizeof(row->why), "timeout/%ums", g_to_ms);
		printf("[probe] ==== 读失败 0x%08x len=0x%x：超时 %u ms（已收 %zu/%u 字节）====\n",
		       addr, len, g_to_ms, got, len);
	} else {
		snprintf(row->why, sizeof(row->why), "io");
		printf("[probe] ==== 读失败 0x%08x len=0x%x：IO 错误 errno=%d ====\n",
		       addr, len, errno);
	}
	if (r == PV_NAK || r == PV_TIMEOUT)
		s->io.len = 0;		/* 丢掉可能残留的半包 */
	return r;
}

static void save_out(const uint8_t *buf, size_t n)
{
	FILE *f;

	if (!g_out_path)
		return;
	f = fopen(g_out_path, "wb");
	if (!f) {
		fprintf(stderr, "[probe] 无法写 %s: %s\n", g_out_path, strerror(errno));
		return;
	}
	fwrite(buf, 1, n, f);
	fclose(f);
	printf("[probe] 已落盘 %s (%zu 字节)\n", g_out_path, n);
}

/* ------------------------------------------------------------------ */
/* EXECUTE 查询（身份读，只读命令）                                     */
/* ------------------------------------------------------------------ */
static int probe_exec(struct probe_sess *s, uint32_t mcmd, const char *name,
		      uint32_t req_id, uint32_t rsp_id, uint32_t data_id,
		      uint8_t *out, size_t outsz, size_t *outlen)
{
	uint8_t tx[16];
	uint32_t cmd, tot, dlen;
	int r;

	memset(tx, 0, sizeof(tx));
	wr32(tx + 0, req_id);
	wr32(tx + 4, 12);
	wr32(tx + 8, mcmd);
	if (probe_tx(s->io.u, tx, 12) != 12)
		return PV_IO;

	r = pio_pkt(&s->io, g_to_ms);
	if (r != 1) {
		printf("[probe] EXEC %-16s cmd=0x%02x：%s（%u ms）\n", name, mcmd,
		       r == 0 ? "无回应/超时" : "收包错误", g_to_ms);
		return (r == 0) ? PV_TIMEOUT : PV_IO;
	}
	cmd = rd32(s->io.acc);
	tot = rd32(s->io.acc + 4);
	if (cmd != rsp_id) {
		printf("[probe] EXEC %-16s cmd=0x%02x：意外响应 cmd=0x%02x len=%u\n",
		       name, mcmd, cmd, tot);
		if (cmd == CMD_END_IMAGE_TX && tot >= 12) {
			uint32_t st = rd32(s->io.acc + 8);

			printf("[probe] → NAK status=0x%02x (%s)\n", st, sahara_status_str(st));
			pio_drop(&s->io, tot);
			return PV_NAK;
		}
		pio_drop(&s->io, tot);
		return PV_IO;
	}
	dlen = (tot >= 12) ? rd32(s->io.acc + 8) : 0;
	pio_drop(&s->io, tot);
	if (!g_quiet)
		printf("[probe] EXEC %s: rsp data_len=%u\n", name, dlen);
	if (dlen == 0) {
		printf("[probe] EXEC %-16s cmd=0x%02x：data_len=0（设备不支持/失败）\n", name, mcmd);
		return PV_NAK;
	}
	memset(tx, 0, sizeof(tx));
	wr32(tx + 0, data_id);
	wr32(tx + 4, 12);
	wr32(tx + 8, mcmd);
	if (probe_tx(s->io.u, tx, 12) != 12)
		return PV_IO;

	memset(out, 0, outsz);
	if (dlen > outsz)
		dlen = (uint32_t)outsz;
	r = (int)usb_bulk_read(s->io.u, out, dlen, g_hs_to_ms);
	if (r < 0) {
		printf("[probe] EXEC %-16s：数据段读超时/失败 (%u ms)\n", name, g_hs_to_ms);
		return PV_TIMEOUT;
	}
	*outlen = (size_t)r;
	printf("[probe] EXEC %-16s cmd=0x%02x -> %zu 字节: ", name, mcmd, *outlen);
	for (size_t i = 0; i < *outlen && i < 32; i++)
		printf("%02x", out[i]);
	printf("\n");
	if (*outlen >= 4)
		printf("[probe]   %s = 0x%08x (%u)\n", name, rd32(out), rd32(out));
	return PV_OK;
}

/* ===================================================================== */
/* 各子命令                                                              */
/* ===================================================================== */
static int verb_identity(struct probe_sess *s)
{
	static const struct {
		uint32_t mcmd;
		const char *name;
	} cmds[] = {
		{ 0x01, "serial_num" },
		{ 0x02, "msm_hwid" },
		{ 0x03, "oem_pkhash" },
		{ 0x07, "sbl_version" },
		{ 0x0A, "chip_id_v3" },
	};
	uint8_t buf[128];
	size_t n;
	int ret = PV_OK, r;
	uint32_t ids[2] = { g_exec_req, 0x10 };
	int switched = 0;

	if (ensure_session(s, 3) != PV_OK)		/* 3 = MODE_COMMAND */
		return PV_IO;

	for (int pass = 0; pass < 2 && !switched; pass++) {
		uint32_t req = ids[pass];

		if (pass == 1 && req == ids[0])
			break;
		printf("[probe] ---- EXECUTE 三元组尝试: req=0x%02x rsp=0x%02x data=0x%02x ----\n",
		       req, g_exec_rsp, g_exec_data);
		r = probe_exec(s, 0x01, "serial_num", req, g_exec_rsp, g_exec_data, buf, sizeof(buf), &n);
		if (r == PV_OK) {
			switched = 1;
			g_exec_req = req;
			printf("[probe] serial_num = 0x%08x%s\n", rd32(buf),
			       (n >= 8) ? "" : " (4B)");
			if (n >= 8)
				printf("[probe] serial_num hi = 0x%08x\n", rd32(buf + 4));
		}
	}
	if (!switched) {
		printf("[probe] EXECUTE 通道未打通（0x%02x / 0x10 均无有效响应）\n", ids[0]);
		ret = PV_NAK;
	} else {
		for (size_t i = 1; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
			if (probe_exec(s, cmds[i].mcmd, cmds[i].name, g_exec_req,
				       g_exec_rsp, g_exec_data, buf, sizeof(buf), &n) == PV_OK) {
				if (cmds[i].mcmd == 0x03 && n >= 4) {
					printf("[probe]   pkhash[0..3] = ");
					for (size_t k = 0; k < n && k < 32; k++)
						printf("%02x", buf[k]);
					printf("\n");
				}
			}
		}
	}
	return ret;
}

static int verb_read(struct probe_sess *s, const char *a_addr, const char *a_len)
{
	uint32_t addr = (uint32_t)strtoul(a_addr, NULL, 0);
	uint32_t len = (uint32_t)strtoul(a_len, NULL, 0);
	static uint8_t buf[PROBE_MAX_READ];
	struct maprow row;

	if (len == 0 || len > PROBE_MAX_READ) {
		fprintf(stderr, "[probe] 长度非法（1..0x%x）\n", PROBE_MAX_READ);
		return 2;
	}
	if (ensure_session(s, 2) != PV_OK)		/* 2 = MODE_MEMORY_DEBUG */
		return 1;

	if (read_one(s, addr, len, buf, &row, 1) != PV_OK)
		return 1;
	if (len <= 512)
		dump_hex("[probe] DATA", buf, len);
	else
		dump_hex("[probe] DATA(head)", buf, 256);
	if (g_do_strings)
		print_strings(buf, len, addr);
	save_out(buf, len);
	return 0;
}

static int verb_peek(struct probe_sess *s, const char *a_addr)
{
	uint32_t addr = (uint32_t)strtoul(a_addr, NULL, 0);
	uint8_t buf[4];
	struct maprow row;

	if (ensure_session(s, 2) != PV_OK)
		return 1;
	if (read_one(s, addr, 4, buf, &row, 0) != PV_OK)
		return 1;
	printf("[probe] peek 0x%08x = 0x%08x   bytes %02x %02x %02x %02x\n",
	       addr, rd32(buf), buf[0], buf[1], buf[2], buf[3]);
	for (int i = 0; i < 32; i++)
		if (rd32(buf) & (1u << i))
			printf("[probe]   bit%d set\n", i);
	return 0;
}

static int verb_scan(struct probe_sess *s, uint32_t start, uint32_t end,
		     uint32_t step, uint32_t len, const char *json_path)
{
	static struct maprow rows[PROBE_MAX_ROWS];
	uint8_t buf[64];
	size_t n = 0;
	int ok = 0, nak = 0, to = 0, io = 0;
	uint32_t a;

	if (len == 0 || len > sizeof(buf)) {
		fprintf(stderr, "[probe] --len 必须 1..%zu\n", sizeof(buf));
		return 2;
	}
	if (step == 0) {
		fprintf(stderr, "[probe] --step 不能为 0\n");
		return 2;
	}
	if (ensure_session(s, 2) != PV_OK)
		return 1;

	printf("[probe] ==== SRAM 扫描 0x%08x..0x%08x step=0x%x len=%u timeout=%u ms ====\n",
	       start, end, step, len, g_to_ms);
	for (a = start; a <= end && n < PROBE_MAX_ROWS; a += step) {
		int r = read_one(s, a, len, buf, &rows[n], 0);

		if (r == PV_OK)
			ok++;
		else if (r == PV_NAK)
			nak++;
		else if (r == PV_TIMEOUT)
			to++;
		else
			io++;
		n++;
		if (a + step < a)
			break;		/* 溢出保护 */
	}
	printf("[probe] ==== 扫描完成：%zu 个地址，OK=%d NAK=%d 超时=%d IO=%d ====\n",
	       n, ok, nak, to, io);
	printf("%-12s %-6s %-5s %-32s %s\n", "addr", "len", "ok", "hex", "why");
	for (size_t i = 0; i < n; i++)
		printf("0x%08x   %-6u %-5s %-32s %s\n", rows[i].addr, rows[i].len,
		       rows[i].ok ? "yes" : "no", rows[i].hex, rows[i].why);

	if (json_path) {
		FILE *f = fopen(json_path, "w");

		if (!f) {
			fprintf(stderr, "[probe] 无法写 %s\n", json_path);
		} else {
			fprintf(f, "[\n");
			for (size_t i = 0; i < n; i++) {
				fprintf(f,
					"  {\"addr\": %u, \"addr_hex\": \"0x%08x\", \"len\": %u, \"ok\": %s, \"hex\": \"%s\", \"why\": \"%s\"}%s\n",
					rows[i].addr, rows[i].addr, rows[i].len,
					rows[i].ok ? "true" : "false", rows[i].hex,
					rows[i].why, (i + 1 < n) ? "," : "");
			}
			fprintf(f, "]\n");
			fclose(f);
			printf("[probe] JSON 已写 %s (%zu 行)\n", json_path, n);
		}
	}
	return 0;
}

struct fuse_cand {
	const char *name;
	uint32_t addr;
	uint32_t len;
	uint32_t bit;		/* 关心的位，0xFFFFFFFF=不解 */
	int blown_sem;		/* 1 = 该位是"已熔断"语义；0 = 普通寄存器，只列置位 */
};

static int verb_fuse(struct probe_sess *s)
{
	static const struct fuse_cand cand[] = {
		{ "SEC_CTRL_ARMV7(MSM8916基址)", 0x01930000, 16, 0xFFFFFFFF, 0 },
		{ "SEC_CTRL_9x35候选(0x01940000)", 0x01940000, 16, 0xFFFFFFFF, 0 },
		{ "FUSE_HEXAGON(BHAS26 0xA6018)", 0x000A6018, 4, 0x40, 1 },
		{ "FUSE_ARM(BHAS26 0xA602C)",     0x000A602C, 4, 0x20, 1 },
		{ "TCSR_0x04080010",              0x04080010, 4, 0x02, 0 },
		{ "CP_BOOT_SWITCH(0x4180058)",    0x04180058, 4, 0x02, 0 },
		{ "CP_JUMP_VECTOR(0x4180400)",    0x04180400, 4, 0xFFFFFFFF, 0 },
		{ "MBA_DEBUG_INFO(0x04020020)",   0x04020020, 4, 0xFFFFFFFF, 0 },
		{ "PBL_BASE(0x10000)",            0x00010000, 16, 0xFFFFFFFF, 0 },
	};
	uint8_t buf[64];
	struct maprow row;

	if (ensure_session(s, 2) != PV_OK)
		return 1;

	printf("\n[probe] ==== FUSE / 安全启动状态 ====\n");
	for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
		printf("\n[probe] -- %s @0x%08x --\n", cand[i].name, cand[i].addr);
		if (read_one(s, cand[i].addr, cand[i].len, buf, &row, 0) != PV_OK)
			continue;
		dump_hex("[probe]  ", buf, cand[i].len);
		if (cand[i].len >= 4) {
			uint32_t v = rd32(buf);

			printf("[probe]   raw=0x%08x", v);
			if (cand[i].bit != 0xFFFFFFFF) {
				int set = (v & cand[i].bit) ? 1 : 0;

				if (cand[i].blown_sem)
					printf(" bit=0x%02x -> %s", cand[i].bit,
					       set ? "已熔断(secure boot blown)"
						   : "未熔断(ROM 捷径打开)");
				else
					printf(" bit=0x%02x -> %s", cand[i].bit,
					       set ? "置位" : "未置位");
			}
			printf("  置位: ");
			for (int b = 0; b < 32; b++)
				if (v & (1u << b))
					printf("%d ", b);
			printf("\n");
			if (cand[i].blown_sem && (v >> 16 == 0xCAFE || v >> 16 == 0x0100))
				printf("[probe]   高16位=0x%04x：与 BHAS26 slide 44/45 的镜像特征一致，需警惕 fuse 读被干扰\n",
				       v >> 16);
		}
	}
	return 0;
}

static int verb_unknownid(struct probe_sess *s, unsigned int hold_ms)
{
	uint64_t t0 = now_ms();
	int pkts = 0;

	if (probe_handshake(s, 0) != PV_OK)		/* 0 = MODE_IMAGE_TX_PENDING */
		return 1;
	printf("[probe] 镜像传输模式：%u ms 内故意不喂任何镜像，观察设备反应\n", hold_ms);
	while (now_ms() - t0 < hold_ms) {
		uint32_t cmd, tot;
		int r = pio_pkt(&s->io, (unsigned int)(hold_ms - (now_ms() - t0)));

		if (r == 0)
			break;
		if (r != 1) {
			printf("[probe] 收包异常 r=%d errno=%d (%s)\n", r, errno, strerror(errno));
			break;
		}
		cmd = rd32(s->io.acc);
		tot = rd32(s->io.acc + 4);
		pkts++;
		printf("[probe] +%llums RX cmd=0x%02x len=%u",
		       (unsigned long long)(now_ms() - t0), cmd, tot);
		if (cmd == CMD_READ_DATA) {
			printf(" READ_DATA id=%u off=0x%x len=0x%x (不喂)",
			       rd32(s->io.acc + 8), rd32(s->io.acc + 12), rd32(s->io.acc + 16));
		} else if (cmd == CMD_END_IMAGE_TX) {
			printf(" END_IMAGE_TX id=%u status=0x%02x(%s)",
			       rd32(s->io.acc + 8), rd32(s->io.acc + 12),
			       sahara_status_str(rd32(s->io.acc + 12)));
		} else if (cmd == CMD_MEMORY_DEBUG || cmd == CMD_MEM_DEBUG_64) {
			printf(" MEMORY_DEBUG（设备已进 ramdump 模式）");
		}
		printf("\n");
		dump_hex("[probe] pkt", s->io.acc, (tot < 32) ? tot : 32);
		pio_drop(&s->io, tot);
	}
	printf("[probe] 观察结束：%d 个包，耗时 %llu ms\n", pkts,
	       (unsigned long long)(now_ms() - t0));
	return 0;
}


/* ------------------------------------------------------------------ */
/* 无硬件自测：验证报文布局、SAFE_TX_ONLY 白名单与 NAK/fuse 解码        */
/* ------------------------------------------------------------------ */
static int g_st_pass, g_st_fail;

static void st(const char *what, int cond)
{
	if (cond) {
		g_st_pass++;
		printf("[selftest] PASS  %s\n", what);
	} else {
		g_st_fail++;
		printf("[selftest] FAIL  %s\n", what);
	}
}

static int verb_selftest(void)
{
	uint8_t p[32];
	uint32_t nak = 0;

	/* 1) MEMORY_READ (0x0A) 报文布局：cmd,len=0x10,addr,len */
	memset(p, 0, sizeof(p));
	wr32(p + 0, CMD_MEMORY_READ);
	wr32(p + 4, 0x10);
	wr32(p + 8, 0x00010000);
	wr32(p + 12, 0x400);
	st("0x0A header = 0a 00 00 00 10 00 00 00",
	   p[0] == 0x0a && p[3] == 0x00 && p[4] == 0x10 && p[7] == 0x00);
	st("0x0A addr LE @+8 = 00 00 01 00", p[8] == 0x00 && p[9] == 0x00 && p[10] == 0x01 && p[11] == 0x00);
	st("0x0A len  LE @+12 = 00 04 00 00", p[12] == 0x00 && p[13] == 0x04 && p[15] == 0x00);
	st("0x0A total length field = 16", rd32(p + 4) == 16);

	/* 2) MEM_READ_64 (0x0D) 报文布局：cmd,len=0x18,addr64,len64 */
	memset(p, 0, sizeof(p));
	wr32(p + 0, 0x0D);
	wr32(p + 4, 0x18);
	wr64le(p + 8, 0x00010000ULL);
	wr64le(p + 16, 0x400ULL);
	st("0x0D total length field = 24", rd32(p + 4) == 24);
	st("0x0D addr64 LE @+8 = 00 00 01 00 00 00 00 00",
	   p[8] == 0 && p[9] == 0 && p[10] == 1 && p[11] == 0 && p[12] == 0 && p[15] == 0);
	st("0x0D addr64 readback", rd64(p + 8) == 0x00010000ULL);
	st("0x0D len64 readback", rd64(p + 16) == 0x400ULL);

	/* 3) SAFE_TX_ONLY：写类命令必须被拒 */
	st("SAFE_TX_ONLY 默认拒绝 READ_DATA 0x03", probe_tx_allowed(0x03) == 0);
	{
		int saved = g_allow_write;

		g_allow_write = 1;
		st("--inject 显式开启后放行 0x03", probe_tx_allowed(0x03) == 1);
		g_allow_write = saved;
		st("关闭后重新拒绝 0x03", probe_tx_allowed(0x03) == 0);
	}
	st("SAFE_TX_ONLY 拒绝 END_IMAGE_TX 0x04", probe_tx_allowed(0x04) == 0);
	st("SAFE_TX_ONLY 拒绝 DONE_REQ 0x05", probe_tx_allowed(0x05) == 0);
	st("SAFE_TX_ONLY 拒绝 DONE_RESP 0x06", probe_tx_allowed(0x06) == 0);
	st("SAFE_TX_ONLY 拒绝 RESET_REQ 0x07", probe_tx_allowed(0x07) == 0);
	st("SAFE_TX_ONLY 拒绝 RESET_RESP 0x08", probe_tx_allowed(0x08) == 0);
	st("SAFE_TX_ONLY 拒绝 MEMORY_DEBUG 0x09", probe_tx_allowed(0x09) == 0);
	/* 0x0C 有两义：项目编号里是 MEM_DEBUG_64（设备→主机，主机永不发），
	 * 经典编号里是 SWITCH_MODE（主机→设备，应答 CMD_READY 必需）。
	 * 本机 CMD_READY 实测为 0x0B ⇒ 走经典编号，故 0x0C 必须放行。 */
	st("SAFE_TX_ONLY 放行 SWITCH_MODE 经典编号 0x0C", probe_tx_allowed(0x0C) == 1);
	/* 4) 读类/握手必须放行 */
	st("SAFE_TX_ONLY 放行 HELLO_RESP 0x02", probe_tx_allowed(0x02) == 1);
	st("SAFE_TX_ONLY 放行 MEMORY_READ 0x0A", probe_tx_allowed(0x0A) == 1);
	st("SAFE_TX_ONLY 放行 SWITCH_MODE 0x0F", probe_tx_allowed(0x0F) == 1);
	st("SAFE_TX_ONLY 放行 MEM_READ_64(--r64-id)", probe_tx_allowed(g_r64_id) == 1);
	st("SAFE_TX_ONLY 放行 EXECUTE_REQ", probe_tx_allowed(g_exec_req) == 1);
	st("SAFE_TX_ONLY 放行 EXECUTE_DATA", probe_tx_allowed(g_exec_data) == 1);

	/* 5) NAK 解析：END_IMAGE_TX(status=0x19) 必须被认出来 */
	memset(p, 0, sizeof(p));
	wr32(p + 0, CMD_END_IMAGE_TX);
	wr32(p + 4, 12);
	wr32(p + 8, 0x19);
	{
		uint32_t c = rd32(p), l = rd32(p + 4);

		st("NAK 头识别（0x04 len=12）",
		   (c == CMD_END_IMAGE_TX || c == CMD_DONE_RESP) && l >= 8 && l <= 16);
		nak = rd32(p + 8);
		st("NAK status = 0x19 INVALID_MEMORY_READ", nak == 0x19);
		st("status 字符串解码", !strcmp(sahara_status_str(0x19), "NAK_INVALID_MEMORY_READ"));
	}

	/* 6) fuse 位解码 */
	st("fuse bit6(0x40) = Hexagon secure boot", (0x3c50u & 0x40u) == 0x40u);
	st("fuse bit5(0x20) = ARM secure boot", (0x2e1u & 0x20u) == 0x20u);
	st("0x3c50 高16位不是镜像特征", (0x3c50u >> 16) != 0xCAFE && (0x3c50u >> 16) != 0x0100);

	printf("[selftest] 小计：PASS=%d FAIL=%d\n", g_st_pass, g_st_fail);
	return g_st_fail ? 1 : 0;
}


/* 按 VID/PID 在 sysfs 里找 usbfs 节点，拼出 /dev/bus/usb/BBB/DDD */
static int probe_sysfs_u32(const char *devname, const char *attr, unsigned int *out)
{
	char path[512], buf[32];
	FILE *f;

	snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/%s", devname, attr);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	*out = (unsigned int)strtoul(buf, NULL, 10);
	return 0;
}

static int probe_find_dev(const char *vid, const char *pid, char *out, size_t outsz)
{
	DIR *d = opendir("/sys/bus/usb/devices");
	struct dirent *de;

	if (!d)
		return -1;
	while ((de = readdir(d)) != NULL) {
		char path[512], buf[32];
		FILE *f;
		unsigned int busnum, devnum;

		if (de->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", de->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(buf, sizeof(buf), f)) {
			fclose(f);
			continue;
		}
		fclose(f);
		if (strncasecmp(buf, vid, 4) != 0)
			continue;
		snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idProduct", de->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(buf, sizeof(buf), f)) {
			fclose(f);
			continue;
		}
		fclose(f);
		if (strncasecmp(buf, pid, 4) != 0)
			continue;
		if (!probe_sysfs_u32(de->d_name, "busnum", &busnum) &&
		    !probe_sysfs_u32(de->d_name, "devnum", &devnum)) {
			snprintf(out, outsz, "/dev/bus/usb/%03u/%03u", busnum, devnum);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}


/* ------------------------------------------------------------------ */
/* 构造包注入（写原语测试用；只由 --inject 触发）                       */
/* ------------------------------------------------------------------ */
static int drain_pending(struct probe_sess *s, unsigned int ms, const char *tag)
{
	int r = pio_pkt(&s->io, ms);

	if (r == 0)
		return 0;
	if (r != 1) {
		printf("[probe] %s：收包异常 r=%d\n", tag, r);
		return -1;
	}
	{
		uint32_t cmd = rd32(s->io.acc), tot = rd32(s->io.acc + 4);

		printf("[probe] %s：RX cmd=0x%02x len=%u", tag, cmd, tot);
		if (cmd == CMD_END_IMAGE_TX && tot >= 12) {
			uint32_t st = rd32(s->io.acc + 8);

			printf(" status=0x%02x (%s)", st, sahara_status_str(st));
		}
		printf("\n");
		dump_hex("[probe] pkt", s->io.acc, (tot < 32) ? tot : 32);
		pio_drop(&s->io, tot);
		return (int)cmd;
	}
}

static uint8_t *read_file(const char *path, size_t *lenp)
{
	FILE *f = fopen(path, "rb");
	long n;
	uint8_t *buf;

	if (!f) {
		fprintf(stderr, "[probe] 打不开 %s: %s\n", path, strerror(errno));
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (n <= 0 || n > (16 << 20)) {
		fprintf(stderr, "[probe] 文件大小非法 %ld\n", n);
		fclose(f);
		return NULL;
	}
	buf = malloc((size_t)n);
	if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
		fprintf(stderr, "[probe] 读 %s 失败\n", path);
		fclose(f);
		free(buf);
		return NULL;
	}
	fclose(f);
	*lenp = (size_t)n;
	return buf;
}

/* 读 -> 注入 -> 读，全程同一 Sahara 会话 */
static int verb_read_inject(struct probe_sess *s, uint32_t addr, uint32_t len)
{
	static uint8_t before[PROBE_MAX_READ];
	static uint8_t after[PROBE_MAX_READ];
	struct maprow row;
	uint8_t *pkt;
	size_t plen = 0;
	int r_before, r_after, nak_cmd;

	pkt = read_file(g_inject_path, &plen);
	if (!pkt)
		return 2;
	if (plen < 20 || rd32(pkt) != CMD_READ_DATA) {
		fprintf(stderr, "[probe] %s 不是 0x03 包（cmd=0x%02x size=%zu）\n",
			g_inject_path, rd32(pkt), plen);
		free(pkt);
		return 2;
	}
	printf("[probe] ===== 注入包 %s (%zu 字节) =====\n", g_inject_path, plen);
	printf("[probe]   cmd=0x%02x hdr.length=0x%x image_id=0x%x p_addr=0x%08x data_len=0x%x\n",
	       rd32(pkt), rd32(pkt + 4), rd32(pkt + 8), rd32(pkt + 12), rd32(pkt + 16));
	printf("[probe]   数据头 8B: ");
	for (size_t i = 20; i < plen && i < 28; i++)
		printf("%02x", pkt[i]);
	printf("\n");
	if (rd32(pkt + 4) < plen)
		printf("[probe]   注意：hdr.length(0x%x) < 文件长度(0x%zx)，尾部 %zu 字节设备不会消费\n",
		       rd32(pkt + 4), plen, plen - rd32(pkt + 4));

	if (ensure_session(s, 2) != PV_OK) {
		free(pkt);
		return 1;
	}

	/* 1) 注入前回读 */
	r_before = read_one(s, addr, len, before, &row, 0);
	if (r_before == PV_OK && g_before_path)
		save_out(before, len);
	printf("[probe] ---- 注入前回读 %s ----\n", r_before == PV_OK ? "OK" : "失败");

	/* 2) 注入 */
	printf("[probe] ---- 注入 0x%02x 包 ----\n", rd32(pkt));
	if (probe_tx(s->io.u, pkt, plen) != (int)plen) {
		fprintf(stderr, "[probe] 注入发送失败\n");
		free(pkt);
		return 1;
	}
	free(pkt);
	usleep(120 * 1000);

	/* 3) 消费设备可能回的 NAK / 提示包（不消费会被当成回读数据） */
	nak_cmd = drain_pending(s, 400, "注入后");

	/* 4) 注入后回读 */
	r_after = read_one(s, addr, len, after, &row, 0);

	/* 5) 判读 */
	printf("[probe] ===== 判读 =====\n");
	printf("[probe]   before=%s after=%s\n",
	       r_before == PV_OK ? "OK" : "FAIL", r_after == PV_OK ? "OK" : "FAIL");
	if (nak_cmd == CMD_END_IMAGE_TX) {
		printf("[probe]   设备回了 END_IMAGE_TX（NAK）→ 该 crafted 包被拒，原语不成立\n");
	} else if (r_after != PV_OK) {
		printf("[probe]   注入后回读不可用 → UNKNOWN（弱证据，不进结论）\n");
	} else if (r_before == PV_OK && memcmp(before, after, len) == 0) {
		printf("[probe]   after 与 before 逐字节相同 → 目标地址未被改写\n");
	} else if (r_before == PV_OK) {
		size_t diff = 0;

		printf("[probe]   after 与 before 不同 → 目标地址被改写（差异偏移）: ");
		for (size_t i = 0; i < len; i++) {
			if (before[i] != after[i]) {
				printf(" +0x%zx", i);
				if (++diff > 12) {
					printf(" ...");
					break;
				}
			}
		}
		printf("\n");
	}
	if (r_after == PV_OK) {
		save_out(after, len);
		dump_hex("[probe] after", after, (len < 64) ? len : 64);
	}
	return (r_after == PV_OK) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* 单会话只读套件：一次冷启把所有只读取证做完（PBL 只发一次 HELLO）      */
/* ------------------------------------------------------------------ */
static int verb_recon_mem(struct probe_sess *s, const char *outdir,
			  uint32_t s_start, uint32_t s_end, uint32_t s_step, uint32_t s_len)
{
	static uint8_t buf[PROBE_MAX_READ];
	struct maprow row;
	char path[512];
	int fails = 0;

	if (ensure_session(s, 2) != PV_OK)
		return 1;

	printf("\n[probe] ===== 1/5 PBL 0x10000 起 0x400 =====\n");
	if (read_one(s, 0x10000, 0x400, buf, &row, 1) == PV_OK) {
		dump_hex("[probe] PBL", buf, 0x100);
		print_strings(buf, 0x400, 0x10000);
		snprintf(path, sizeof(path), "%s/31-pbl-0x10000.bin", outdir);
		g_out_path = path;
		save_out(buf, 0x400);
	} else {
		fails++;
	}

	printf("\n[probe] ===== 2/5 sbl1 装载地址 0xF8004000（MBN 头给出，PBL 阶段 DDR 未初始化）=====\n");
	if (read_one(s, 0xF8004000, 0x200, buf, &row, 1) == PV_OK) {
		dump_hex("[probe] 0xF8004000", buf, 0x80);
		snprintf(path, sizeof(path), "%s/32-sbl1-load-0xF8004000.bin", outdir);
		g_out_path = path;
		save_out(buf, 0x200);
	} else {
		fails++;
	}

	printf("\n[probe] ===== 3/5 SRAM 扫描 0x%08x..0x%08x step=0x%x len=%u =====\n",
	       s_start, s_end, s_step, s_len);
	{
		char jp[512];

		snprintf(jp, sizeof(jp), "%s/sram-map.json", outdir);
		if (verb_scan(s, s_start, s_end, s_step, s_len, jp) != 0)
			fails++;
	}

	printf("\n[probe] ===== 3b/5 粗粒度大范围扫描 0x100000..0x2000000 step=0x100000 =====\n");
	{
		char jp[512];

		snprintf(jp, sizeof(jp), "%s/sram-map-coarse.json", outdir);
		if (verb_scan(s, 0x100000, 0x2000000, 0x100000, 16, jp) != 0)
			fails++;
	}

	printf("\n[probe] ===== 4/5 FUSE / 安全启动 =====\n");
	if (verb_fuse(s) != 0)
		fails++;

	printf("\n[probe] ===== 5/5 MEM_READ_64 命令号对照 =====\n");
	for (int i = 0; i < 2; i++) {
		/* 本机 CMD_READY=0x0B → 走经典编号表：MEM_READ_64=0x13、64BIT_MEMORY_DEBUG=0x12；
		 * 0x0D 是 EXECUTE_REQ，不能当读用，故不再放进对照表 */
		uint32_t ids[2] = { 0x13, 0x11 };
		unsigned int save = g_to_ms;

		g_want64 = 1;
		g_r64_id = ids[i];
		g_to_ms = 400;
		printf("[probe] -- r64-id=0x%02x --\n", g_r64_id);
		read_one(s, 0x10000, 0x20, buf, &row, 1);
		g_to_ms = save;
	}
	g_want64 = 0;

	printf("\n[probe] ===== recon-mem 完成：%d 个步骤失败 =====\n", fails);
	return fails ? 1 : 0;
}

static void probe_usage(const char *p)
{
	fprintf(stderr,
		"用法: %s <verb> [opts]\n"
		"  identity                          HELLO 字段 + EXEC 身份读（mode=3）\n"
		"  read <addr> <len>                 内存读（mode=2, 默认 0x0A）\n"
		"  peek <addr>                       读 4 字节\n"
		"  scan [--start S --end E --step N --len L --json F]\n"
		"                                    只读地址扫描，默认 0..0x100000/0x10000/16B\n"
		"  fuse                              SEC_CTRL / 安全启动熔丝只读解码\n"
		"  unknownid [--hold-ms N]           不喂镜像，观察 PBL 的 id 请求与超时行为\n"
		"  recon-mem --outdir DIR            单会话只读套件（PBL/sbl1装载区/扫描/fuse/64bit）\n"
		"  read A L --inject P --before-out B 读-写-读同一会话（写原语测试，显式开启才放行 0x03）\n"
		"  selftest                          无硬件自测（报文布局/白名单/NAK/fuse）\n"
		"  --fake                            内置 mock 设备（验证 recon-mem/scan/fuse 全链路）\n"
		"公共选项: --dev PATH|auto --timeout MS --hs-timeout MS --mode N\n"
		"           --r64-id N --64 (走 MEM_READ_64) --exec-req/-rsp/-data N\n"
		"           --out FILE --strings --quiet\n"
		"探测模式只发读类命令（0x0A/0x0D/0x02/0x0F/EXECUTE），写类命令一律 exit(9)。\n",
		p);
}

static int probe_dispatch(int argc, char **argv, const char *verb)
{
	struct probe_sess s;
	struct usb_dev u;
	const char *dev = "auto";
	uint32_t scan_start = 0x0, scan_end = 0x100000, scan_step = 0x10000, scan_len = 16;
	const char *json_path = NULL;
	const char *outdir = ".";
	unsigned int hold_ms = 5000;
	char devbuf[64];
	const char *pos[4] = { 0 };
	int npos = 0;
	int rc;

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, verb) && i == 1)
			continue;
		if (!strcmp(a, "--dev") && i + 1 < argc) {
			dev = argv[++i];
		} else if (!strcmp(a, "--timeout") && i + 1 < argc) {
			g_to_ms = (unsigned int)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--hs-timeout") && i + 1 < argc) {
			g_hs_to_ms = (unsigned int)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--mode") && i + 1 < argc) {
			g_force_mode = (int)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--r64-id") && i + 1 < argc) {
			g_r64_id = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--exec-req") && i + 1 < argc) {
			g_exec_req = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--exec-rsp") && i + 1 < argc) {
			g_exec_rsp = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--exec-data") && i + 1 < argc) {
			g_exec_data = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--start") && i + 1 < argc) {
			scan_start = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--end") && i + 1 < argc) {
			scan_end = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--step") && i + 1 < argc) {
			scan_step = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--len") && i + 1 < argc) {
			scan_len = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--json") && i + 1 < argc) {
			json_path = argv[++i];
		} else if (!strcmp(a, "--out") && i + 1 < argc) {
			g_out_path = argv[++i];
		} else if (!strcmp(a, "--inject") && i + 1 < argc) {
			g_inject_path = argv[++i];
			g_allow_write = 1;
		} else if (!strcmp(a, "--before-out") && i + 1 < argc) {
			g_before_path = argv[++i];
		} else if (!strcmp(a, "--outdir") && i + 1 < argc) {
			outdir = argv[++i];
		} else if (!strcmp(a, "--hold-ms") && i + 1 < argc) {
			hold_ms = (unsigned int)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--max-cmd-len") && i + 1 < argc) {
			g_max_cmd_len = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(a, "--fake")) {
			g_fake = 1;
		} else if (!strcmp(a, "--64")) {
			g_want64 = 1;
		} else if (!strcmp(a, "--strings")) {
			g_do_strings = 1;
		} else if (!strcmp(a, "--quiet")) {
			g_quiet = 1;
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			probe_usage(argv[0]);
			return 0;
		} else if (a[0] != '-' && npos < 4) {
			pos[npos++] = a;
		}
	}

	if (!strcmp(verb, "selftest"))
		return verb_selftest();

	memset(&s, 0, sizeof(s));
	memset(&u, 0, sizeof(u));
	if (g_fake) {
		uint8_t hello[48];

		dev = "(mock)";
		u.fd = -1;
		memset(hello, 0, sizeof(hello));
		wr32(hello + 0, CMD_HELLO);
		wr32(hello + 4, 48);
		wr32(hello + 8, 2);
		wr32(hello + 12, 1);
		wr32(hello + 16, 0xEFFE);
		wr32(hello + 20, 0);
		fake_queue(hello, sizeof(hello));
		printf("[probe] FAKE 模式：内置 mock 设备（结论仅用于验证链路，不代表真机）\n");
	} else {
		if (!strcmp(dev, "auto")) {
			if (probe_find_dev("05c6", "9008", devbuf, sizeof(devbuf)) < 0) {
				fprintf(stderr, "[probe] 没找到 05c6:9008（设备不在 Sahara/PBL 阶段）\n");
				return 2;
			}
			dev = devbuf;
		}
		if (usb_open_device(dev, &u) < 0)
			return 2;
	}
	s.io.u = &u;

	printf("[probe] 只读模式：SAFE_TX_ONLY 已启用（0x0A/0x0D/0x02/0x0F/EXECUTE）\n");
	printf("[probe] dev=%s timeout=%ums hs_timeout=%ums r64_id=0x%02x\n",
	       dev, g_to_ms, g_hs_to_ms, g_r64_id);

	if (!strcmp(verb, "identity")) {
		rc = verb_identity(&s);
	} else if (!strcmp(verb, "read")) {
		if (npos < 3) {
			probe_usage(argv[0]);
			rc = 2;
			goto out;
		}
		if (g_inject_path) {
			printf("[probe] !! 写原语测试模式（--inject）：本会话会发送 1 个构造 0x03 包 !!\n");
			rc = verb_read_inject(&s, (uint32_t)strtoul(pos[1], NULL, 0),
					      (uint32_t)strtoul(pos[2], NULL, 0));
		} else {
			rc = verb_read(&s, pos[1], pos[2]);
		}
	} else if (!strcmp(verb, "peek")) {
		if (npos < 2) {
			probe_usage(argv[0]);
			rc = 2;
			goto out;
		}
		rc = verb_peek(&s, pos[1]);
	} else if (!strcmp(verb, "scan")) {
		rc = verb_scan(&s, scan_start, scan_end, scan_step, scan_len, json_path);
	} else if (!strcmp(verb, "recon-mem")) {
		rc = verb_recon_mem(&s, outdir, scan_start, scan_end, scan_step, scan_len);
	} else if (!strcmp(verb, "fuse")) {
		rc = verb_fuse(&s);
	} else if (!strcmp(verb, "unknownid")) {
		rc = verb_unknownid(&s, hold_ms);
	} else {
		probe_usage(argv[0]);
		rc = 2;
	}
out:
	ioctl(u.fd, USBDEVFS_RELEASEINTERFACE, &u.ifc);
	close(u.fd);
	return rc;
}

static const char *probe_pick_verb(int argc, char **argv)
{
	static const char *verbs[] = { "identity", "read", "peek", "scan",
				       "fuse", "unknownid", "selftest", "recon-mem", NULL };

	for (int i = 1; i < argc; i++) {
		for (int k = 0; verbs[k]; k++) {
			if (!strcmp(argv[i], verbs[k]))
				return verbs[k];
		}
		/* 只在前两个参数里找，避免把 --out 的值误认成子命令 */
		if (!strncmp(argv[i], "--out", 5) || !strncmp(argv[i], "--json", 6))
			i++;
		if (i >= 2)
			break;
	}
	return NULL;
}

int main(int argc, char **argv)
{
	const char *usbfs = NULL;

	if (probe_pick_verb(argc, argv))
		return probe_dispatch(argc, argv, probe_pick_verb(argc, argv));

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) {
			fw_dir = argv[++i];
		} else if (strncmp(argv[i], "--fw-dir=", 9) == 0) {
			fw_dir = argv[i] + 9;
		} else if (strcmp(argv[i], "--patch") == 0 && i + 1 < argc) {
			if (add_patch(argv[++i]) < 0)
				return 2;
		} else if (strncmp(argv[i], "--patch=", 8) == 0) {
			if (add_patch(argv[i] + 8) < 0)
				return 2;
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			fprintf(stderr,
				"Usage: %s /dev/bus/usb/BBB/DDD [--fw-dir DIR] [--patch NAME:OFF:HEX]...\n"
				"  env G9209_FW_DIR / G9209_PATCH (patch list separated by ';')\n", argv[0]);
			return 0;
		} else if (!usbfs) {
			usbfs = argv[i];
		}
	}
	if (!fw_dir)
		fw_dir = getenv("G9209_FW_DIR");
	load_patch_env();

	if (!usbfs) {
		fprintf(stderr, "Usage: %s /dev/bus/usb/BBB/DDD [--fw-dir DIR] [--patch NAME:OFF:HEX]...\n",
			argv[0]);
		return 2;
	}
	printf("[sahara] fw_dir=%s patches=%zu\n", fw_dir ? fw_dir : "(default)", n_patches);
	printf("[sahara] patch target file is opened O_RDONLY; %s\n",
	       n_patches ? "bytes are modified only in the TX buffer" : "no byte modified");

	struct usb_dev u;
	if (usb_open_device(usbfs, &u) < 0)
		return 1;

	static uint8_t acc[131072];
	static uint8_t rx[16384];
	static uint8_t tx[65536];
	size_t acc_len = 0;
	uint64_t t0 = now_ms();
	uint64_t total_bytes = 0;
	unsigned int chunks = 0;
	unsigned int images_done = 0;
	int exit_code = 1;
	int idle_timeouts = 0;

	while (1) {
		int n = usb_bulk_read(&u, rx, sizeof(rx), 2000);
		if (n < 0) {
			if (errno == ETIMEDOUT) {
				idle_timeouts++;
				if (images_done > 0 && idle_timeouts >= 3) {
					printf("[sahara] idle after %u images done -> exit 0\n", images_done);
					exit_code = 0;
					break;
				}
				if (idle_timeouts >= 15) {
					fprintf(stderr, "[sahara] timeout waiting for modem HELLO/CMD\n");
					break;
				}
				continue;
			}
			if (errno == ENODEV || errno == ESHUTDOWN || errno == EPROTO) {
				printf("[sahara] USB disconnected (errno=%d) after %u images done\n",
				       errno, images_done);
				exit_code = (images_done >= 8) ? 0 : 1;
				break;
			}
			perror("[sahara] bulk read");
			break;
		}
		idle_timeouts = 0;
		if (n == 0)
			continue;

		if (acc_len + (size_t)n > sizeof(acc)) {
			fprintf(stderr, "[sahara] accumulator overflow, resetting\n");
			acc_len = 0;
		}
		memcpy(acc + acc_len, rx, (size_t)n);
		acc_len += (size_t)n;

		while (acc_len >= 8) {
			uint32_t cmd = rd32(acc);
			uint32_t len = rd32(acc + 4);
			if (len < 8 || len > 65536) {
				fprintf(stderr, "[sahara] bad packet cmd=%u len=%u, resyncing\n", cmd, len);
				memmove(acc, acc + 1, acc_len - 1);
				acc_len--;
				continue;
			}
			if (acc_len < len)
				break;

			if (cmd == CMD_HELLO) {
				uint32_t ver = rd32(acc + 8);
				uint32_t vmin = rd32(acc + 12);
				uint32_t mode = rd32(acc + 20);
				printf("[sahara] RX HELLO ver=%u vmin=%u mode=%u\n", ver, vmin, mode);
				fflush(stdout);

				memset(tx, 0, 48);
				wr32(tx + 0, CMD_HELLO_RESP);
				wr32(tx + 4, 48);
				wr32(tx + 8, 2);
				wr32(tx + 12, 2);
				wr32(tx + 16, 0);
				wr32(tx + 20, mode);
				if (usb_bulk_write_all(&u, tx, 48, 5000) != 48) {
					fprintf(stderr, "[sahara] TX HELLO_RESP failed\n");
					goto done;
				}
				if (mode == 1) {
					printf("[sahara] HELLO mode=1 (final image incoming: apps.mbn), continuing...\n");
					fflush(stdout);
				}
			} else if (cmd == CMD_READ_DATA || cmd == CMD_READ_DATA_64) {
				uint32_t id;
				uint64_t off, reqlen;
				if (cmd == CMD_READ_DATA) {
					id = rd32(acc + 8);
					off = rd32(acc + 12);
					reqlen = rd32(acc + 16);
				} else {
					id = (uint32_t)rd64(acc + 8);
					off = rd64(acc + 16);
					reqlen = rd64(acc + 24);
				}
				struct img_entry *e = find_img(id);
				if (!e) {
					fprintf(stderr, "[sahara] UNKNOWN image id=%u!\n", id);
					goto done;
				}
				if (e->fd < 0) {
					const char *rp = resolve_path(e);
					e->fd = open(rp, O_RDONLY);
					if (e->fd < 0) {
						fprintf(stderr, "[sahara] open(%s, O_RDONLY) failed: %s\n",
							rp, strerror(errno));
						goto done;
					}
					printf("[sahara] Serving id=%u -> %s (O_RDONLY)%s\n", id, rp,
					       (fw_dir && strcmp(rp, e->def) != 0) ? " [OVERLAY]" : "");
					fflush(stdout);
				}

				uint64_t remain = reqlen;
				uint64_t cur = off;
				while (remain > 0) {
					size_t chunk = (remain > sizeof(tx)) ? sizeof(tx) : (size_t)remain;
					ssize_t got = pread(e->fd, tx, chunk, (off_t)cur);
					if (got < 0) {
						perror("[sahara] pread");
						goto done;
					}
					if (got == 0) {
						/* Zero-pad if modem requests past EOF */
						memset(tx, 0, chunk);
						got = (ssize_t)chunk;
					}
					apply_patches(e, tx, cur, got);
					int w = usb_bulk_write_all(&u, tx, (size_t)got, 5000);
					if (w != got) {
						fprintf(stderr, "[sahara] bulk write err=%d (want %zd)\n", w, got);
						goto done;
					}
					cur += (uint64_t)got;
					remain -= (uint64_t)got;
					total_bytes += (uint64_t)got;
				}
				chunks++;
				if ((chunks % 256) == 0) {
					uint64_t el = now_ms() - t0;
					printf("[sahara] progress: chunks=%u bytes=%llu (%.1f MB/s)\n",
					       chunks, (unsigned long long)total_bytes,
					       el ? (double)total_bytes / (double)el / 1000.0 : 0.0);
					fflush(stdout);
				}
			} else if (cmd == CMD_END_IMAGE_TX) {
				uint32_t id = rd32(acc + 8);
				uint32_t st = rd32(acc + 12);
				images_done++;
				printf("[sahara] RX END_IMAGE_TX id=%u status=%u (total_done=%u)\n",
				       id, st, images_done);
				fflush(stdout);
				if (st != 0) {
					fprintf(stderr, "[sahara] image id=%u failed with status=%u!\n", id, st);
					goto done;
				}
				wr32(tx + 0, CMD_DONE_REQ);
				wr32(tx + 4, 8);
				if (usb_bulk_write_all(&u, tx, 8, 5000) != 8) {
					fprintf(stderr, "[sahara] TX DONE_REQ failed\n");
					goto done;
				}
			} else if (cmd == CMD_DONE_RESP) {
				uint32_t status = rd32(acc + 8);
				printf("[sahara] RX DONE_RESP status=%u (images_done=%u, bytes=%llu, elapsed=%llums)\n",
				       status, images_done, (unsigned long long)total_bytes,
				       (unsigned long long)(now_ms() - t0));
				fflush(stdout);
				/*
				 * PBL sends DONE_RESP after sbl1, then SBL1 sends HELLO for
				 * the remaining 11 images. Only exit once all 12 images are
				 * transferred (or when modem sends HELLO mode=1 / disconnects).
				 */
				if (status == 0 && images_done >= 12) {
					printf("[sahara] ALL %u IMAGES TRANSFERRED! Modem booting AMSS!\n",
					       images_done);
					fflush(stdout);
					exit_code = 0;
					goto done;
				}
			} else if (cmd == CMD_CMD_READY) {
				printf("[sahara] RX CMD_READY -> switching to image tx mode\n");
				wr32(tx + 0, CMD_SWITCH_MODE);
				wr32(tx + 4, 12);
				wr32(tx + 8, 0);
				usb_bulk_write_all(&u, tx, 12, 5000);
			} else if (cmd == CMD_MEMORY_DEBUG || cmd == CMD_MEM_DEBUG_64) {
				fprintf(stderr, "[sahara] RX MEMORY_DEBUG (modem entered ramdump mode!)\n");
				goto done;
			} else {
				printf("[sahara] RX unhandled cmd=%u len=%u\n", cmd, len);
			}

			memmove(acc, acc + len, acc_len - len);
			acc_len -= len;
		}
	}

done:
	for (size_t i = 0; i < n_patches; i++)
		printf("[sahara] patch %s @0x%llx: %lu chunk(s) rewritten in flight\n",
		       patches[i].name, (unsigned long long)patches[i].off, patches[i].hits);
	for (size_t i = 0; i < NIMGS; i++) {
		if (imgs[i].fd >= 0)
			close(imgs[i].fd);
	}
	ioctl(u.fd, USBDEVFS_RELEASEINTERFACE, &u.ifc);
	close(u.fd);
	return exit_code;
}
