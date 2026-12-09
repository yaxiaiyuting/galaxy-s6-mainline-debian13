/*
 * g9209-hsic-companion.c - Zero-CPU Event-Driven HSIC + GPIO Companion for SM-G9209 MDM9635
 *
 * Replaces busy-polling USB timeouts and gpioget subprocesses with:
 *   1. Async USBDEVFS_SUBMITURB + poll() + USBDEVFS_REAPURBNDELAY on 05c6:909e:
 *      - ifc 7 (ipc_bridge, EP 0x8a INT IN) + GET_ENCAPSULATED_RESPONSE
 *      - ifc 5 (mdm_bridge, EP 0x86 INT IN) + GET_ENCAPSULATED_RESPONSE
 *      - ifc 6 (qc_csvt,    EP 0x88 INT IN) + GET_ENCAPSULATED_RESPONSE
 *      - ifc 3 (efs_hsic_bridge, EP 0x84/0x04 BULK) Sahara mode=2/mode=0 EFS sync
 *   2. Kernel GPIO v2 edge interrupts (GPIO_V2_GET_LINE_IOCTL):
 *      - MDM2AP_STATUS   (falling edge -> modem reset/crash)
 *      - MDM2AP_ERRFATAL (rising edge  -> modem fatal error)
 *
 * Safety invariant:
 *   EFS sync images received via Sahara mode=2 are written EXCLUSIVELY to RAM tmpfs
 *   (/run/g9209-modem/efs-sync/) and NEVER touch /dev/disk/by-partlabel/m9kefs1/2/3.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define EFS_RAM_DIR "/run/g9209-modem/efs-sync"

#define SAHARA_HELLO_ID        1
#define SAHARA_HELLO_RESP_ID   2
#define SAHARA_READ_DATA_ID    3
#define SAHARA_END_IMAGE_TX_ID 4
#define SAHARA_DONE_ID         5
#define SAHARA_DONE_RESP_ID    6
#define SAHARA_RESET_REQ_ID    7
#define SAHARA_RESET_RESP_ID   8
#define SAHARA_MEM_DEBUG_ID    9
#define SAHARA_MEM_READ_ID     10

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void log_ts(const char *msg)
{
	time_t now = time(NULL);
	struct tm tm;
	char tbuf[32];

	localtime_r(&now, &tm);
	strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &tm);
	printf("[%s] [hsic-companion] %s\n", tbuf, msg);
	fflush(stdout);
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

static int usb_bulk_sync(int fd, unsigned int ep, void *buf, size_t len, unsigned int timeout_ms)
{
	struct usbdevfs_bulktransfer bt;

	memset(&bt, 0, sizeof(bt));
	bt.ep = ep;
	bt.len = (unsigned int)len;
	bt.timeout = timeout_ms;
	bt.data = buf;
	return ioctl(fd, USBDEVFS_BULK, &bt);
}

static int usb_get_encap(int fd, uint16_t ifc, uint8_t *buf, uint16_t max_len)
{
	struct usbdevfs_ctrltransfer ct;

	memset(&ct, 0, sizeof(ct));
	ct.bRequestType = 0xa1;
	ct.bRequest = 0x01; /* USB_CDC_GET_ENCAPSULATED_RESPONSE */
	ct.wValue = 0;
	ct.wIndex = ifc;
	ct.wLength = max_len;
	ct.timeout = 500;
	ct.data = buf;
	return ioctl(fd, USBDEVFS_CONTROL, &ct);
}

static int mkdir_p(const char *path)
{
	char tmp[256];
	char *p;

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	return mkdir(tmp, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

static const char *efs_part_for_id(uint32_t id, const char **name_out)
{
	switch (id) {
	case 16: *name_out = "m9kefs1"; return "/dev/disk/by-partlabel/m9kefs1";
	case 17: *name_out = "m9kefs2"; return "/dev/disk/by-partlabel/m9kefs2";
	case 20: *name_out = "m9kefs3"; return "/dev/disk/by-partlabel/m9kefs3";
	default: *name_out = NULL; return NULL;
	}
}

static int handle_efs_sahara(int fd, const uint8_t *first_pkt, int first_len, unsigned int *sync_cnt)
{
	uint8_t rx[4096];
	uint8_t tx[64];
	int rlen = first_len;
	int cur_id = -1;
	uint8_t *cur_blob = NULL;
	size_t cur_blob_len = 0;
	char msg[512];

	if (rlen > (int)sizeof(rx))
		rlen = sizeof(rx);
	memcpy(rx, first_pkt, rlen);
	mkdir_p(EFS_RAM_DIR);

	while (!g_stop && rlen >= 8) {
		uint32_t cmd = get_le32(rx);

		if (cmd == SAHARA_HELLO_ID && rlen >= 24) {
			uint32_t ver = get_le32(rx + 8);
			uint32_t mode = get_le32(rx + 20);

			snprintf(msg, sizeof(msg), "EFS Sahara RX HELLO ver=%u mode=%u", ver, mode);
			log_ts(msg);
			memset(tx, 0, 48);
			put_le32(tx + 0, SAHARA_HELLO_RESP_ID);
			put_le32(tx + 4, 48);
			put_le32(tx + 8, 2);
			put_le32(tx + 12, 1);
			put_le32(tx + 16, 0);
			put_le32(tx + 20, mode);
			if (usb_bulk_sync(fd, 0x04, tx, 48, 3000) < 0)
				break;
		} else if (cmd == SAHARA_READ_DATA_ID && rlen >= 20) {
			uint32_t img_id = get_le32(rx + 8);
			uint32_t off = get_le32(rx + 12);
			uint32_t sz = get_le32(rx + 16);

			if ((int)img_id != cur_id) {
				const char *name = NULL;
				const char *part = efs_part_for_id(img_id, &name);
				char ram_path[256];
				const char *src;
				FILE *fp;
				struct stat st;

				free(cur_blob);
				cur_blob = NULL;
				cur_blob_len = 0;
				cur_id = (int)img_id;

				if (!part) {
					snprintf(msg, sizeof(msg), "WARN: unknown EFS read id=%u", img_id);
					log_ts(msg);
					break;
				}
				snprintf(ram_path, sizeof(ram_path), "%s/%s", EFS_RAM_DIR, name);
				src = (access(ram_path, R_OK) == 0) ? ram_path : part;
				fp = fopen(src, "rb");
				if (!fp || fstat(fileno(fp), &st) < 0) {
					if (fp) fclose(fp);
					break;
				}
				cur_blob_len = (size_t)st.st_size;
				cur_blob = malloc(cur_blob_len);
				if (!cur_blob || fread(cur_blob, 1, cur_blob_len, fp) != cur_blob_len) {
					fclose(fp);
					break;
				}
				fclose(fp);
				snprintf(msg, sizeof(msg), "Serving EFS id=%u from %s (read-only)", img_id, src);
				log_ts(msg);
			}
			if (!cur_blob || off + sz > cur_blob_len)
				break;
			if (usb_bulk_sync(fd, 0x04, cur_blob + off, sz, 3000) < 0)
				break;
		} else if (cmd == SAHARA_END_IMAGE_TX_ID) {
			put_le32(tx + 0, SAHARA_DONE_ID);
			put_le32(tx + 4, 8);
			if (usb_bulk_sync(fd, 0x04, tx, 8, 3000) < 0)
				break;
		} else if (cmd == SAHARA_DONE_RESP_ID) {
			log_ts("EFS Sahara RX DONE_RESP -> read complete");
			break;
		} else if (cmd == SAHARA_MEM_DEBUG_ID && rlen >= 16) {
			uint32_t addr = get_le32(rx + 8);
			uint32_t sz = get_le32(rx + 12);
			uint8_t *tbl = malloc(sz);
			uint32_t got_tbl = 0;

			if (!tbl)
				break;
			put_le32(tx + 0, SAHARA_MEM_READ_ID);
			put_le32(tx + 4, 16);
			put_le32(tx + 8, addr);
			put_le32(tx + 12, sz);
			if (usb_bulk_sync(fd, 0x04, tx, 16, 3000) < 0) {
				free(tbl);
				break;
			}
			int tbl_zlp = 0;
			while (got_tbl < sz) {
				uint32_t want = sz - got_tbl;
				if (want > 16384) want = 16384;
				int n = usb_bulk_sync(fd, 0x84, tbl + got_tbl, want, 3000);
				if (n < 0) break;
				if (n == 0) {
					if (++tbl_zlp > 4) break;
					continue;
				}
				tbl_zlp = 0;
				got_tbl += (uint32_t)n;
			}
			uint8_t *chunk_buf = malloc(16384);
			for (uint32_t off = 0; chunk_buf && off + 52 <= got_tbl; off += 52) {
				uint32_t mb = get_le32(tbl + off + 4);
				uint32_t ln = get_le32(tbl + off + 8);
				char fn[21];
				char safe[32];
				char out_path[256], tmp_path[272];
				FILE *fp;
				uint32_t got = 0;

				memcpy(fn, tbl + off + 32, 20);
				fn[20] = '\0';
				const char *base = strrchr(fn, '/');
				base = base ? base + 1 : fn;
				if (!base[0]) base = "efs.bin";
				snprintf(safe, sizeof(safe), "%s", base);
				snprintf(out_path, sizeof(out_path), "%s/%s", EFS_RAM_DIR, safe);
				snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", out_path);

				fp = fopen(tmp_path, "wb");
				if (!fp)
					continue;
				while (got < ln) {
					uint32_t chunk = ln - got;
					if (chunk > 65536) chunk = 65536;
					put_le32(tx + 0, SAHARA_MEM_READ_ID);
					put_le32(tx + 4, 16);
					put_le32(tx + 8, mb + got);
					put_le32(tx + 12, chunk);
					if (usb_bulk_sync(fd, 0x04, tx, 16, 3000) < 0)
						break;
					uint32_t rem = chunk;
					int zlp = 0;
					while (rem > 0) {
						uint32_t want = rem > 16384 ? 16384 : rem;
						int n = usb_bulk_sync(fd, 0x84, chunk_buf, want, 3000);
						if (n < 0) break;
						if (n == 0) {
							if (++zlp > 4) break;
							continue;
						}
						zlp = 0;
						fwrite(chunk_buf, 1, (size_t)n, fp);
						rem -= (uint32_t)n;
					}
					if (rem > 0) break;
					got += chunk;
				}
				fclose(fp);
				if (got == ln) {
					rename(tmp_path, out_path);
					snprintf(msg, sizeof(msg), "Synced %s (%u B) -> %s (RAM-only)",
						 safe, got, out_path);
					log_ts(msg);
				} else {
					snprintf(msg, sizeof(msg), "WARN: EFS sync %s short (%u/%u B, errno=%d)",
						 safe, got, ln, errno);
					log_ts(msg);
					unlink(tmp_path);
				}
			}
			free(chunk_buf);
			free(tbl);
			put_le32(tx + 0, SAHARA_RESET_REQ_ID);
			put_le32(tx + 4, 8);
			if (usb_bulk_sync(fd, 0x04, tx, 8, 3000) < 0)
				break;
		} else if (cmd == SAHARA_RESET_RESP_ID) {
			(*sync_cnt)++;
			snprintf(msg, sizeof(msg), "EFS Sahara RX RESET_RESP -> EFS sync #%u complete", *sync_cnt);
			log_ts(msg);
			break;
		} else {
			snprintf(msg, sizeof(msg), "WARN: EFS Sahara unexpected cmd=%u len=%d", cmd, rlen);
			log_ts(msg);
			break;
		}

		rlen = usb_bulk_sync(fd, 0x84, rx, sizeof(rx), 3000);
		if (rlen <= 0)
			break;
	}

	free(cur_blob);
	return 0;
}

static int open_gpio_irq(const char *chip_dev, uint32_t offset, uint64_t edge_flag, const char *consumer)
{
	int cfd = open(chip_dev, O_RDONLY | O_CLOEXEC);
	struct gpio_v2_line_request req;

	if (cfd < 0) {
		fprintf(stderr, "open(%s) failed: %s\n", chip_dev, strerror(errno));
		return -1;
	}
	memset(&req, 0, sizeof(req));
	req.offsets[0] = offset;
	req.num_lines = 1;
	snprintf(req.consumer, sizeof(req.consumer), "%s", consumer);
	req.config.flags = GPIO_V2_LINE_FLAG_INPUT | edge_flag;

	if (ioctl(cfd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
		fprintf(stderr, "GPIO_V2_GET_LINE_IOCTL(%s:%u) failed: %s\n",
			chip_dev, offset, strerror(errno));
		close(cfd);
		return -1;
	}
	close(cfd);
	return req.fd;
}

static int read_gpio_val(int lfd)
{
	struct gpio_v2_line_values vals;

	memset(&vals, 0, sizeof(vals));
	vals.mask = 1;
	if (ioctl(lfd, GPIO_V2_LINE_GET_VALUES_IOCTL, &vals) < 0)
		return -1;
	return (int)(vals.bits & 1);
}

struct async_ep {
	uint8_t ifc;
	uint8_t ep;
	uint8_t type;
	uint32_t buf_len;
	struct usbdevfs_urb urb;
	uint8_t *buf;
};

static int submit_ep(int usb_fd, struct async_ep *a)
{
	memset(&a->urb, 0, sizeof(a->urb));
	a->urb.type = a->type;
	a->urb.endpoint = a->ep;
	a->urb.buffer = a->buf;
	a->urb.buffer_length = (int)a->buf_len;
	a->urb.usercontext = a;
	return ioctl(usb_fd, USBDEVFS_SUBMITURB, &a->urb);
}

int main(int argc, char **argv)
{
	if (argc < 6) {
		fprintf(stderr,
			"Usage: %s <usbfs_909e> <status_chip> <status_off> <errfatal_chip> <errfatal_off>\n",
			argv[0]);
		return 1;
	}

	const char *usbfs_path = argv[1];
	const char *st_chip = argv[2];
	uint32_t st_off = (uint32_t)atoi(argv[3]);
	const char *ef_chip = argv[4];
	uint32_t ef_off = (uint32_t)atoi(argv[5]);

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	int usb_fd = open(usbfs_path, O_RDWR | O_CLOEXEC);
	if (usb_fd < 0) {
		fprintf(stderr, "open(%s) failed: %s\n", usbfs_path, strerror(errno));
		return 1;
	}

	const int ifcs[] = { 3, 5, 6, 7 };
	for (size_t i = 0; i < sizeof(ifcs) / sizeof(ifcs[0]); i++) {
		struct usbdevfs_ioctl ui = { .ifno = ifcs[i], .ioctl_code = USBDEVFS_DISCONNECT, .data = NULL };
		int ifc_num = ifcs[i];
		ioctl(usb_fd, USBDEVFS_IOCTL, &ui);
		if (ioctl(usb_fd, USBDEVFS_CLAIMINTERFACE, &ifc_num) < 0) {
			fprintf(stderr, "WARN: claim ifc %d failed: %s\n", ifc_num, strerror(errno));
		}
	}

	int st_fd = open_gpio_irq(st_chip, st_off, GPIO_V2_LINE_FLAG_EDGE_FALLING, "mdm-status-irq");
	int ef_fd = open_gpio_irq(ef_chip, ef_off, GPIO_V2_LINE_FLAG_EDGE_RISING, "mdm-errfatal-irq");
	if (st_fd < 0 || ef_fd < 0) {
		close(usb_fd);
		return 1;
	}

	struct async_ep eps[4] = {
		{ .ifc = 7, .ep = 0x8a, .type = USBDEVFS_URB_TYPE_INTERRUPT, .buf_len = 64 },
		{ .ifc = 5, .ep = 0x86, .type = USBDEVFS_URB_TYPE_INTERRUPT, .buf_len = 64 },
		{ .ifc = 6, .ep = 0x88, .type = USBDEVFS_URB_TYPE_INTERRUPT, .buf_len = 64 },
		{ .ifc = 3, .ep = 0x84, .type = USBDEVFS_URB_TYPE_BULK,      .buf_len = 4096 },
	};
	for (int i = 0; i < 4; i++) {
		eps[i].buf = malloc(eps[i].buf_len);
		if (!eps[i].buf || submit_ep(usb_fd, &eps[i]) < 0) {
			fprintf(stderr, "submit_ep ifc=%u ep=0x%02x failed: %s\n",
				eps[i].ifc, eps[i].ep, strerror(errno));
			return 1;
		}
	}

	unsigned int ipc_cnt = 0, efs_cnt = 0;
	uint8_t encap_buf[4096];
	char msg[512];
	struct timespec t_start;
	clock_gettime(CLOCK_MONOTONIC, &t_start);

	snprintf(msg, sizeof(msg),
		 "Event-driven companion active on %s (async URBs ifc 3/5/6/7 + GPIO v2 IRQ)",
		 usbfs_path);
	log_ts(msg);

	/* Immediate sanity check after arming IRQs */
	if (read_gpio_val(st_fd) == 0 || read_gpio_val(ef_fd) == 1) {
		log_ts("FATAL: Modem already in error state on startup!");
		return 2;
	}

	int exit_code = 0;
	while (!g_stop) {
		struct pollfd pfds[3] = {
			{ .fd = usb_fd, .events = POLLOUT },
			{ .fd = st_fd,  .events = POLLIN },
			{ .fd = ef_fd,  .events = POLLIN },
		};
		/* Zero-CPU sleep: wakes ONLY on USB URB completion, GPIO fault IRQ, or 5-min heartbeat */
		int rc = poll(pfds, 3, 300000);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			snprintf(msg, sizeof(msg), "poll error: %s", strerror(errno));
			log_ts(msg);
			exit_code = 2;
			break;
		}
		if (rc == 0) {
			struct timespec now;
			int st = read_gpio_val(st_fd);
			int ef = read_gpio_val(ef_fd);
			clock_gettime(CLOCK_MONOTONIC, &now);
			long el = (long)(now.tv_sec - t_start.tv_sec);
			snprintf(msg, sizeof(msg),
				 "[+%lds] Healthy (0%% poll): STATUS=%d ERRFATAL=%d ipc_drained=%u efs_syncs=%u",
				 el, st, ef, ipc_cnt, efs_cnt);
			log_ts(msg);
			if (st == 0 || ef == 1) {
				exit_code = 2;
				break;
			}
			continue;
		}

		if (pfds[1].revents & POLLIN) {
			struct gpio_v2_line_event ev;
			if (read(st_fd, &ev, sizeof(ev)) > 0) {
				snprintf(msg, sizeof(msg),
					 "FATAL: MDM2AP_STATUS falling edge IRQ! (STATUS=%d ERRFATAL=%d)",
					 read_gpio_val(st_fd), read_gpio_val(ef_fd));
				log_ts(msg);
				exit_code = 2;
				break;
			}
		}
		if (pfds[2].revents & POLLIN) {
			struct gpio_v2_line_event ev;
			if (read(ef_fd, &ev, sizeof(ev)) > 0) {
				snprintf(msg, sizeof(msg),
					 "FATAL: MDM2AP_ERRFATAL rising edge IRQ! (STATUS=%d ERRFATAL=%d)",
					 read_gpio_val(st_fd), read_gpio_val(ef_fd));
				log_ts(msg);
				exit_code = 2;
				break;
			}
		}
		if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			log_ts("FATAL: USB device disconnected (POLLERR/POLLHUP)");
			exit_code = 2;
			break;
		}
		if (pfds[0].revents & POLLOUT) {
			struct usbdevfs_urb *reaped = NULL;
			while (ioctl(usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0 && reaped) {
				struct async_ep *a = (struct async_ep *)reaped->usercontext;
				if (reaped->status == -ENODEV || reaped->status == -ESHUTDOWN ||
				    reaped->status == -EPROTO) {
					snprintf(msg, sizeof(msg),
						 "FATAL: USB URB lost on ifc=%u (status=%d)",
						 a->ifc, reaped->status);
					log_ts(msg);
					exit_code = 2;
					g_stop = 1;
					break;
				}
				if (reaped->status == 0 && reaped->actual_length > 0) {
					if (a->ifc == 3) {
						handle_efs_sahara(usb_fd, a->buf, reaped->actual_length, &efs_cnt);
					} else if (reaped->actual_length >= 2 && a->buf[1] == 0x01) {
						int n = usb_get_encap(usb_fd, a->ifc, encap_buf, sizeof(encap_buf));
						if (n > 0) {
							ipc_cnt++;
							snprintf(msg, sizeof(msg),
								 "Drained ifc %u RESPONSE_AVAILABLE (%d B, total=%u)",
								 a->ifc, n, ipc_cnt);
							log_ts(msg);
						}
					}
				}
				if (!g_stop && submit_ep(usb_fd, a) < 0) {
					snprintf(msg, sizeof(msg),
						 "FATAL: resubmit ifc=%u failed: %s",
						 a->ifc, strerror(errno));
					log_ts(msg);
					exit_code = 2;
					g_stop = 1;
					break;
				}
			}
		}
	}

	for (int i = 0; i < 4; i++) {
		ioctl(usb_fd, USBDEVFS_DISCARDURB, &eps[i].urb);
		free(eps[i].buf);
	}
	close(st_fd);
	close(ef_fd);
	close(usb_fd);
	return exit_code;
}
