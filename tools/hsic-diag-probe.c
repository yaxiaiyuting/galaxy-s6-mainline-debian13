/* hsic-diag-probe.c —— 探测 05c6:909e 的 8 个 vendor 接口，哪个能说 DIAG/QCDM
 *
 * 背景：MHI 的 /dev/wwan0qcdm0 完全无响应，但手机侧 HSIC 还有 8 个 vendor 接口，
 *      其中 3=efs_hsic_bridge、5/6/7=ipc_bridge（已被 companion 占用），
 *      0/1/2/4 无驱动 —— 其中之一很可能就是 DIAG。
 *
 * 编译： aarch64-linux-gnu-gcc -O2 -o hsic-diag-probe hsic-diag-probe.c
 * 用法： ./hsic-diag-probe /dev/bus/usb/001/002 [iface...]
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

#define DIAG_VER_REQ_LEN 5
static const uint8_t diag_ver_x25[5] = { 0x7e, 0x00, 0x78, 0xf0, 0x7e };
static const uint8_t diag_ver_ccitt[5] = { 0x7e, 0x00, 0x0f, 0x1e, 0x7e };

struct ep { unsigned int in, out; };

static int find_eps(int fd, int ifc, struct ep *ep)
{
	uint8_t desc[4096];
	ssize_t n = pread(fd, desc, sizeof(desc), 0);
	if (n <= 0) return -1;
	int cur = -1;
	ep->in = ep->out = 0;
	for (ssize_t i = 0; i + 2 <= n; ) {
		uint8_t len = desc[i], type = desc[i + 1];
		if (len < 2 || i + len > n) break;
		if (type == USB_DT_INTERFACE && len >= 9)
			cur = desc[i + 2];
		else if (type == USB_DT_ENDPOINT && len >= 7 && cur == ifc) {
			uint8_t addr = desc[i + 2], attr = desc[i + 3];
			if ((attr & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_BULK) {
				if (!(addr & USB_ENDPOINT_DIR_MASK) && !ep->out) ep->out = addr;
				else if ((addr & USB_ENDPOINT_DIR_MASK) && !ep->in) ep->in = addr;
			}
		}
		i += len;
	}
	return (ep->in && ep->out) ? 0 : -1;
}

static int bulk(int fd, unsigned int ep, void *buf, size_t len, unsigned ms)
{
	struct usbdevfs_bulktransfer t = { ep, (unsigned)len, ms, buf };
	return ioctl(fd, USBDEVFS_BULK, &t);
}

static int try_iface(const char *dev, int ifc)
{
	int fd = open(dev, O_RDWR);
	if (fd < 0) { perror("open"); return -1; }
	struct ep ep;
	if (find_eps(fd, ifc, &ep) < 0) { printf("ifc %d: 无 bulk 端点\n", ifc); close(fd); return -1; }
	ioctl(fd, USBDEVFS_DISCONNECT_CLAIM, &ifc);   /* 无驱动时会失败，忽略 */
	if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &ifc) < 0) {
		printf("ifc %d: claim 失败 %s（in=0x%02x out=0x%02x）\n", ifc, strerror(errno), ep.in, ep.out);
		close(fd); return -1;
	}
	uint8_t resp[512];
	int best = -1;
	for (int k = 0; k < 3; k++) {
		const uint8_t *req = (k == 1) ? diag_ver_ccitt : diag_ver_x25;
		int w = bulk(fd, ep.out, (void *)req, DIAG_VER_REQ_LEN, 300);
		if (w < 0) { printf("ifc %d: TX 失败 %s\n", ifc, strerror(errno)); break; }
		for (int t = 0; t < 4; t++) {
			int r = bulk(fd, ep.in, resp, sizeof(resp), 250);
			if (r > 0) {
				printf("ifc %d: ★ RX %d 字节 (crc方案%d): ", ifc, r, k);
				for (int i = 0; i < r && i < 48; i++) printf("%02x ", resp[i]);
				printf("\n");
				best = r; break;
			}
		}
		if (best > 0) break;
	}
	if (best < 0) printf("ifc %d: 无响应（in=0x%02x out=0x%02x）\n", ifc, ep.in, ep.out);
	ioctl(fd, USBDEVFS_RELEASEINTERFACE, &ifc);
	close(fd);
	return best;
}

int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "用法: %s /dev/bus/usb/BBB/DDD [ifc...]\n", argv[0]); return 2; }
	if (argc > 2) {
		for (int i = 2; i < argc; i++) try_iface(argv[1], atoi(argv[i]));
		return 0;
	}
	/* 默认只探「无驱动」的 0/1/2/4，避免打扰 companion 占用的 3/5/6/7 */
	int cand[] = { 0, 1, 2, 4 };
	for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) try_iface(argv[1], cand[i]);
	return 0;
}
