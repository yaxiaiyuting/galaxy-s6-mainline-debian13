// SPDX-License-Identifier: GPL-2.0
/*
 * SM-G9209 MDM9635 Sahara v2 Flashless Boot Loader (Mainline Linux)
 *
 * Talks directly to Qualcomm PBL/SBL1 (05c6:9008) over Linux usbfs
 * (USBDEVFS_BULK) to avoid tty line-discipline buffering/mangling.
 * All firmware images and m9kefs1/2/3 partitions are opened strictly O_RDONLY.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
	return ioctl(u->fd, USBDEVFS_BULK, &bt);
}

static int usb_bulk_write_all(struct usb_dev *u, const uint8_t *buf, size_t len, unsigned int timeout_ms)
{
	size_t sent = 0;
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

int main(int argc, char **argv)
{
	const char *usbfs = NULL;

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
