/* hsic-diag.c —— 通过 HSIC 05c6:909e interface 0 直连 MDM9635 的 DIAG，做 NV 读/写
 *
 * 起因：MHI 的 /dev/wwan0qcdm0 无响应，但 usbfs 扫到 **ifc 0 说 DIAG**（回 version 字符串）。
 *      QMI 侧 --dms-validate-service-programming-code=000000 已验证 SPC=000000。
 *      有了 DIAG + SPC，就能读写 NV item（CTC 锁状态就在 NV 0x278C / 0x135E 一带）。
 *
 * 编译： aarch64-linux-gnu-gcc -O2 -o hsic-diag hsic-diag.c
 * 用法：
 *   ./hsic-diag /dev/bus/usb/001/002 version
 *   ./hsic-diag <dev> secmode
 *   ./hsic-diag <dev> spc 000000
 *   ./hsic-diag <dev> nvread 0x278C
 *   ./hsic-diag <dev> nvwrite 0x278C 00        # 单字节/多字节 hex
 *   ./hsic-diag <dev> raw 4B 1300 0000         # 任意 DIAG 子命令
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>
#include <linux/usb/ch9.h>

static int ufd = -1;
static unsigned ep_in, ep_out;
static int ifc_no = 0;

/* ---------- CRC（X-25，DIAG 默认） ---------- */
static uint16_t crc_x25(const uint8_t *p, size_t n)
{
	uint16_t crc = 0xffff;
	for (size_t i = 0; i < n; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
	}
	return (uint16_t)~crc;
}

static size_t hdlc_frame(const uint8_t *in, size_t n, uint8_t *out)
{
	size_t o = 0;
	out[o++] = 0x7e;
	uint16_t crc = 0xffff;
#define PUT(b) do { uint8_t _b = (b); \
	if (_b == 0x7e || _b == 0x7d) { out[o++] = 0x7d; out[o++] = _b ^ 0x20; } \
	else out[o++] = _b; } while (0)
	for (size_t i = 0; i < n; i++) { PUT(in[i]); }
	for (int b = 0; b < 8; b++)
		crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
	crc = (uint16_t)~crc;
	PUT(crc & 0xff); PUT(crc >> 8);
#undef PUT
	out[o++] = 0x7e;
	return o;
}

static int bulk(unsigned ep, void *buf, size_t len, unsigned ms)
{
	struct usbdevfs_bulktransfer t = { ep, (unsigned)len, ms, buf };
	return ioctl(ufd, USBDEVFS_BULK, &t);
}

static int open_ifc(const char *dev, int ifc)
{
	ufd = open(dev, O_RDWR);
	if (ufd < 0) { perror("open"); return -1; }
	uint8_t desc[4096];
	ssize_t n = pread(ufd, desc, sizeof(desc), 0);
	if (n <= 0) return -1;
	int cur = -1; ep_in = ep_out = 0;
	for (ssize_t i = 0; i + 2 <= n; ) {
		uint8_t len = desc[i], type = desc[i + 1];
		if (len < 2 || i + len > n) break;
		if (type == USB_DT_INTERFACE && len >= 9) cur = desc[i + 2];
		else if (type == USB_DT_ENDPOINT && len >= 7 && cur == ifc) {
			uint8_t a = desc[i + 2], at = desc[i + 3];
			if ((at & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_BULK) {
				if (!(a & USB_ENDPOINT_DIR_MASK) && !ep_out) ep_out = a;
				else if ((a & USB_ENDPOINT_DIR_MASK) && !ep_in) ep_in = a;
			}
		}
		i += len;
	}
	ifc_no = ifc;
	if (!ep_in || !ep_out) { fprintf(stderr, "ifc %d 无 bulk 端点\n", ifc); return -1; }
	if (ioctl(ufd, USBDEVFS_CLAIMINTERFACE, &ifc_no) < 0 && errno != EBUSY) {
		fprintf(stderr, "claim ifc %d: %s\n", ifc, strerror(errno)); return -1;
	}
	return 0;
}

/* 发一帧，收一帧；自动识别「带 0x7E 包裹」或「裸响应」 */
static int diag_xfer(const uint8_t *cmd, size_t cmdlen, uint8_t *resp, size_t respsz)
{
	uint8_t frame[1024];
	size_t fl = hdlc_frame(cmd, cmdlen, frame);
	int w = bulk(ep_out, frame, fl, 500);
	if (w < 0) { perror("TX"); return -1; }
	/* 多次读，拼满一帧（DIAG 响应可能分段/延迟） */
	int r = 0, got = 0;
	for (int k = 0; k < 12; k++) {
		r = bulk(ep_in, resp + got, respsz - got, 700);
		if (r <= 0) { if (got) break; if (k > 1) break; continue; }
		got += r;
		if (got > 0 && resp[got - 1] == 0x7e) break;
		if (got >= (int)respsz) break;
	}
	r = got;
	if (r <= 0) { fprintf(stderr, "RX: 无响应\n"); return -1; }
	/* 去掉可能的 0x7E 头尾与转义 */
	if (resp[0] == 0x7e) {
		size_t o = 0;
		for (int i = 1; i < r && resp[i] != 0x7e; i++) {
			uint8_t b = resp[i];
			if (b == 0x7d && i + 1 < r) { i++; b = resp[i] ^ 0x20; }
			resp[o++] = b;
		}
		if (o >= 2) o -= 2;               /* 去掉 CRC */
		return (int)o;
	}
	return r;
}

static void hexdump(const char *tag, const uint8_t *p, int n)
{
	printf("%s (%d B):", tag, n);
	for (int i = 0; i < n; i++) printf(" %02x", p[i]);
	printf("\n   ascii: ");
	for (int i = 0; i < n; i++) putchar((p[i] >= 32 && p[i] < 127) ? p[i] : '.');
	printf("\n");
}

int main(int argc, char **argv)
{
	int ai = 1, want = 0;
	if (argc < 3) { fprintf(stderr, "用法: %s [-iN] <usbdev> <version|secmode|spc|nvread|nvwrite|raw> [args]\n", argv[0]); return 2; }
	if (argv[1][0] == '-' && argv[1][1] == 'i') { want = atoi(argv[1] + 2); ai = 2; }
	if (argc < ai + 2) { fprintf(stderr, "参数不足\n"); return 2; }
	if (open_ifc(argv[ai], want) < 0) return 1;
	uint8_t cmd[64], resp[2048];
	int n, r;
	const char *op = argv[ai + 1];
	int argbase = ai + 2;

	if (!strcmp(op, "version")) {
		n = 0; cmd[n++] = 0x00;
		r = diag_xfer(cmd, n, resp, sizeof(resp));
		if (r > 0) hexdump("VERSION resp", resp, r);
	} else if (!strcmp(op, "secmode")) {
		/* DIAG_SECURITY_MODE_F：读安全模式（老规范 0x2A / 新规范 0x4B subsys 0x12） */
		n = 0; cmd[n++] = 0x2a;
		r = diag_xfer(cmd, n, resp, sizeof(resp));
		if (r > 0) hexdump("SECMODE(0x2A) resp", resp, r); else printf("secmode 0x2A 无响应\n");
	} else if (!strcmp(op, "spc") && argc >= argbase + 1) {
		const char *s = argv[argbase];
		n = 0; cmd[n++] = 0x41;
		for (int i = 0; i < 6; i++) cmd[n++] = (i < (int)strlen(s)) ? (uint8_t)s[i] : '0';
		r = diag_xfer(cmd, n, resp, sizeof(resp));
		if (r > 0) hexdump("SPC resp", resp, r);
	} else if (!strcmp(op, "nvread") && argc >= argbase + 1) {
		unsigned id = (unsigned)strtoul(argv[argbase], NULL, 0);
		n = 0; cmd[n++] = 0x26; cmd[n++] = id & 0xff; cmd[n++] = (id >> 8) & 0xff;
		r = diag_xfer(cmd, n, resp, sizeof(resp));
		if (r > 0) hexdump("NV_READ resp", resp, r);
	} else if (!strcmp(op, "nvwrite") && argc >= argbase + 2) {
		unsigned id = (unsigned)strtoul(argv[argbase], NULL, 0);
		n = 0; cmd[n++] = 0x27; cmd[n++] = id & 0xff; cmd[n++] = (id >> 8) & 0xff;
		const char *h = argv[argbase + 1];
		for (size_t i = 0; h[i] && h[i + 1] && n < 60; i += 2) {
			char b[3] = { h[i], h[i + 1], 0 };
			cmd[n++] = (uint8_t)strtoul(b, NULL, 16);
		}
		r = diag_xfer(cmd, n, resp, sizeof(resp));
		if (r > 0) hexdump("NV_WRITE resp", resp, r);
	} else if (!strcmp(op, "raw") && argc >= argbase + 1) {
		n = 0;
		const char *h = argv[argbase];
		for (size_t i = 0; h[i] && h[i + 1] && n < 60; i += 2) {
			char b[3] = { h[i], h[i + 1], 0 };
			cmd[n++] = (uint8_t)strtoul(b, NULL, 16);
		}
		r = diag_xfer(cmd, n, resp, sizeof(resp));
		if (r > 0) hexdump("RAW resp", resp, r);
	} else if (!strcmp(op, "scan")) {
		int lo = (argc > argbase) ? (int)strtoul(argv[argbase], NULL, 0) : 0;
		int hi = (argc > argbase + 1) ? (int)strtoul(argv[argbase + 1], NULL, 0) : 0x2f;
		for (int c = lo; c <= hi; c++) {
			uint8_t c1 = (uint8_t)c;
			r = diag_xfer(&c1, 1, resp, sizeof(resp));
			if (r > 0) {
				printf("cmd 0x%02x -> %d B:", c, r);
				for (int i = 0; i < r && i < 12; i++) printf(" %02x", resp[i]);
				printf("\n");
			} else {
				printf("cmd 0x%02x -> 无响应\n", c);
			}
		}
	} else {
		fprintf(stderr, "未知操作 %s\n", op); return 2;
	}
	ioctl(ufd, USBDEVFS_RELEASEINTERFACE, &ifc_no);
	close(ufd);
	return 0;
}
