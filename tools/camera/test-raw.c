// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the real RAW checker with simulated V4L2 ioctls and /dev/zero mappings. */
#include <assert.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <stdio.h>

static int fake_ioctl(int fd, unsigned long op, void *arg);
static int fake_poll(struct pollfd *fds, nfds_t n, int timeout);
#define ioctl fake_ioctl
#define poll fake_poll
static FILE *fake_fopen(const char *path, const char *mode);
#define fopen fake_fopen
#define main check_main
#include "g9209-camera-check.c"
#undef main
#undef fopen

enum fault { NONE, BUSY, NO_MEMORY, BAD_TIMING, STALE_RANGE, BAD_GAIN, INTERRUPT, SHORT_FRAME, ERROR_FRAME, GAP, OIS_ALREADY_ON, OIS_WRITE_ERROR, OIS_OFF_ERROR, OIS_FLAT, OIS_STALL, OIS_SIGNAL, STOP_TIMEOUT, DISCARD_ERROR, OLD_REAR };
static enum fault inject;
static unsigned in_use, starts, active, nframes, queued, image_size, initial, sensor_width, video_width;
static int focus = 44, servo, enables, disables;
static int controls[3] = { 70, 188, 47 };

static FILE *fake_fopen(const char *path, const char *mode)
{
	static char text[80];

	assert(!strcmp(mode, "re") && !active && in_use);
	if (inject == OLD_REAR || (!rear && !inject)) {
		errno = ENOENT;
		return NULL;
	}
	if (!strcmp(path, "/sys/dev/char/1:5/g9209_last_stop_status"))
		snprintf(text, sizeof(text), "%d\n", starts && inject == STOP_TIMEOUT ? -ETIMEDOUT : 0);
	else {
		assert(!strcmp(path, "/sys/dev/char/1:5/g9209_frame_counts"));
		snprintf(text, sizeof(text), "0 %u 2 %u 0\n", nframes, starts && inject == DISCARD_ERROR);
	}
	return fmemopen(text, strlen(text), "r");
}

/* A non-repeating target with vertical and horizontal detail. The red and
 * blue sites deliberately carry unrelated values, including saturation.
 */
static void target(uint16_t *raw, int w, int h, double dx, double dy, int bias, int stripe)
{
	for (int y = (h - ROI) / 2; y <= (h + ROI) / 2; ++y) {
		for (int x = (w - ROI) / 2; x <= (w + ROI) / 2; ++x) {
			double a = x - dx - w / 2, b = y - dy - h / 2;
			double value = 410 + bias + 72 * sin(a * .63);
			if (!stripe)
				value += 61 * cos(.47 * b) + 54 * sin(.29 * b - .25 * a) +
					 82 * cos(.38 * a + .43 * b);
			raw[y * w + x] = ((x + y) & 1) ? 1023 : (uint16_t)lround(value);
		}
	}
}

static void check_tracking(void)
{
	uint16_t raw[128 * 128];
	struct roi a, b;
	double x, y, error = 0;
	unsigned total = 0;

	target(raw, 128, 128, 0, 0, 0, 0);
	assert(green_roi(&a, raw, 128, 128));
	for (int dy = -8; dy <= 8; dy += 2) {
		for (int dx = -8; dx <= 8; dx += 2) {
			double tx = dx * .96, ty = dy * .97;
			target(raw, 128, 128, tx, ty, 24, 0);
			assert(green_roi(&b, raw, 128, 128));
			assert(displacement(&a, &b, &x, &y));
			error = fmax(error, hypot(x - tx, y - ty));
			++total;
		}
	}
	assert(error < 0.05);
	target(raw, 128, 128, 9, 0, 0, 0);
	assert(green_roi(&b, raw, 128, 128) && !displacement(&a, &b, &x, &y));
	target(raw, 128, 128, 0, 0, 0, 1);
	assert(green_roi(&a, raw, 128, 128) && !displacement(&a, &a, &x, &y));
	memset(raw, 0, sizeof(raw));
	assert(green_roi(&a, raw, 128, 128) && !displacement(&a, &a, &x, &y));
	for (unsigned i = 0; i < 128 * 128; ++i)
		raw[i] = 1023;
	assert(!green_roi(&a, raw, 128, 128));
	printf("OIS synthetic target: %u subpixel offsets, maximum error %.4f px; dark, clipped, stripe and boundary rejection passed\n",
	       total, error);
	fflush(stdout);
}

static int fake_poll(struct pollfd *fds, nfds_t n, int timeout)
{
	assert(active && n == 1 && fds->fd == video && timeout > 0);
	if ((inject == INTERRUPT && nframes == 1) || (inject == OIS_SIGNAL && servo))
		raise(SIGTERM);
	fds->revents = POLLIN;
	return 1;
}

static int fake_ioctl(int fd, unsigned long op, void *arg)
{
	struct v4l2_buffer *buf = arg;
	struct v4l2_format *fmt = arg;
	struct v4l2_subdev_format *mbus = arg;
	struct v4l2_control *ctrl = arg;
	struct v4l2_capability *cap = arg;
	struct v4l2_requestbuffers *req = arg;

	assert(fd == video || fd == sub);
	switch (op) {
	case VIDIOC_QUERYCAP:
		strcpy((char *)cap->driver, "exynos7420-cam");
		strcpy((char *)cap->card, rear ? "Exynos 7420 Rear Camera" : "Exynos 7420 Front Camera");
		return 0;
	case VIDIOC_SUBDEV_QUERYCAP:
		return 0;
	case VIDIOC_SUBDEV_G_FMT:
		mbus->format.width = sensor_width;
		mbus->format.code = MEDIA_BUS_FMT_SGRBG10_1X10;
		return 0;
	case VIDIOC_G_FMT:
		fmt->fmt.pix.width = video_width;
		fmt->fmt.pix.pixelformat = V4L2_PIX_FMT_SGRBG10;
		return 0;
	case VIDIOC_S_FMT:
		assert(!in_use && !active);
		if (inject == BUSY) {
			errno = EBUSY;
			return -1;
		}
		video_width = fmt->fmt.pix.width;
		fmt->fmt.pix.bytesperline = video_width * 2;
		image_size = fmt->fmt.pix.sizeimage = video_width * fmt->fmt.pix.height * 2;
		return 0;
	case VIDIOC_REQBUFS:
		assert(!active && (!in_use || !req->count));
		assert(req->memory == (timing_only ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP));
		if (inject == NO_MEMORY || (inject == BUSY && timing_only)) {
			errno = ENOMEM;
			return -1;
		}
		if (!req->count)
			assert(sensor_width == initial && controls[1] == 188 && controls[2] == 47);
		in_use = req->count;
		return 0;
	case VIDIOC_SUBDEV_S_FMT:
		assert(in_use && !active);
		sensor_width = mbus->format.width;
		controls[0] = rear ? (sensor_width == 2664 ? 1672 : 168) : 80;
		return 0;
	case VIDIOC_G_EXT_CTRLS: {
		struct v4l2_ext_controls *ext = arg;
		int hts = rear ? 5880 : sensor_width == 1304 ? 5650 : 2920;
		assert(fd == sub && !active && ext->count == 3);
		assert(ext->controls[0].id == V4L2_CID_HBLANK &&
		       ext->controls[1].id == V4L2_CID_VBLANK &&
		       ext->controls[2].id == V4L2_CID_PIXEL_RATE);
		ext->controls[0].value = hts - sensor_width;
		ext->controls[1].value = controls[0];
		ext->controls[2].value64 = inject == BAD_TIMING ? 0 : rear ? 560000000 : 180000000;
		return 0;
	}
	case VIDIOC_QUERY_EXT_CTRL: {
		struct v4l2_query_ext_ctrl *query = arg;
		assert(fd == sub && query->id == V4L2_CID_EXPOSURE && !active);
		query->default_value = 256;
		query->minimum = 4;
		query->maximum = rear ? (sensor_width == 2664 ? 3164 : 3160) :
				 sensor_width == 1304 || inject == STALE_RANGE ? 1052 : 2032;
		query->step = 1;
		return 0;
	}
	case VIDIOC_G_CTRL:
	case VIDIOC_S_CTRL:
		if (ctrl->id == V4L2_CID_FOCUS_ABSOLUTE) {
			assert(stability && rear && !active);
			if (op == VIDIOC_G_CTRL)
				ctrl->value = focus;
			else
				focus = ctrl->value;
			return 0;
		}
		if (ctrl->id == V4L2_CID_IMAGE_STABILIZATION) {
			assert(stability && rear);
			if (op == VIDIOC_G_CTRL) {
				ctrl->value = inject == OIS_ALREADY_ON ? 1 : servo;
				return 0;
			}
			assert(in_use);
			if (ctrl->value) {
				assert(active && nframes == 41 && !servo && focus == 271);
				++enables;
				if (inject == OIS_WRITE_ERROR) {
					errno = EIO;
					return -1;
				}
			} else if (servo) {
				assert(active);
				if (++disables == 1 && inject == OIS_OFF_ERROR) {
					errno = EIO;
					return -1;
				}
			}
			servo = ctrl->value;
			return 0;
		}
		for (unsigned i = 0; i < 3; ++i) {
			if (ctrl->id != saved[i].id)
				continue;
			if (op == VIDIOC_G_CTRL)
				ctrl->value = in_use && i == 2 && inject == BAD_GAIN ? 65 : controls[i];
			else {
				assert(in_use && !active);
				controls[i] = ctrl->value;
			}
			return 0;
		}
		abort();
	case VIDIOC_QUERYBUF:
		assert(!timing_only && buf->index < in_use);
		buf->length = image_size;
		return 0;
	case VIDIOC_QBUF:
		assert(!timing_only && buf->index < in_use && !(queued & (1U << buf->index)));
		queued |= 1U << buf->index;
		return 0;
	case VIDIOC_STREAMON:
		assert(!timing_only && !active && in_use && queued == (1U << in_use) - 1);
		assert(sensor_width == video_width && controls[1] == exposure && controls[2] == 32);
		++starts;
		nframes = 0;
		active = 1;
		return 0;
	case VIDIOC_DQBUF: {
		assert(active && queued);
		buf->index = nframes % in_use;
		queued &= ~(1U << buf->index);
		buf->bytesused = image_size - (inject == SHORT_FRAME ? 2 : 0);
		buf->flags = inject == ERROR_FRAME ? V4L2_BUF_FLAG_ERROR : 0;
		buf->sequence = nframes++ * (inject == GAP ? 3 : 1);
		uint16_t *pixels = mapped[buf->index].ptr;
		if (stability) {
			assert(focus == 271 && exposure == 256);
			assert(servo == (nframes > 41 && nframes <= 123));
			buf->flags |= V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TSTAMP_SRC_SOE;
			uint64_t us = nframes * 33306 + (servo && inject == OIS_STALL ? 50000 : 0);
			buf->timestamp.tv_sec = us / 1000000;
			buf->timestamp.tv_usec = us % 1000000;
			if (inject == OIS_FLAT && servo)
				memset(pixels, 0, image_size);
			else
				target(pixels, 2664, 1500, nframes % 2 ? (servo ? 0.6 : 2.5) : 0, 0, 0, 0);
			return 0;
		}
		for (unsigned j = 0; j < image_size / 2; ++j)
			pixels[j] = 64 + exposure / 4;
		return 0;
	}
	case VIDIOC_STREAMOFF:
		assert(active && !servo);
		active = queued = 0;
		return 0;
	default:
		abort();
	}
}

static void restored(void)
{
	if (inject == OIS_ALREADY_ON) {
		assert(!starts && !in_use && !enables && !disables);
		return;
	}
	assert(!active && !in_use && video < 0 && focus == 44 && !servo);
	if (stability) {
		assert(starts == 1 && enables == 1);
		assert(disables == (inject == OIS_OFF_ERROR ? 2 : inject == OIS_WRITE_ERROR ? 0 : 1));
		if (inject == NONE)
			assert(nframes == 164);
	}
	assert(sensor_width == initial && video_width == initial);
	assert(controls[0] == 70 && controls[1] == 188 && controls[2] == 47);
	assert(inject > BAD_GAIN || inject == NONE || !starts);
	if (inject == STOP_TIMEOUT || inject == DISCARD_ERROR)
		assert(starts == 1);
	if (inject == OLD_REAR)
		assert(!starts);
	assert((inject != BUSY && inject != NO_MEMORY) || !changed_sensor);
	for (unsigned i = 0; i < 6; ++i)
		assert(!mapped[i].ptr);
}

static void run(enum fault fault, int back, int full, char *which, int expected)
{
	pid_t child = fork();
	assert(child >= 0);
	if (!child) {
		char *args[] = { "check", back ? "rear" : "front", full == 3 ? "stability" : full == 2 ? "timing" : full ? "full" : "preview",
				 "/dev/zero", "/dev/zero", which, NULL };
		inject = fault;
		initial = sensor_width = video_width = back ? 2664 : 1304;
		assert(!atexit(restored));
		if (full != 3 || fault)
			assert(freopen("/dev/null", "w", stdout));
		if (fault)
			assert(freopen("/dev/null", "w", stderr));
		int ret = check_main(which ? 6 : 5, args);
		assert(starts == (full == 2 ? 0U : which ? 1U : 2U));
		exit(ret);
	}
	int status;
	assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
	assert(WEXITSTATUS(status) == expected);
}

/* Simulate the calibration target in the same order as the C logger. */
static void emit_flat_fields(void)
{
	exposure = 256;
	flat_field = 1;
	for (rear = 0; rear <= 1; ++rear) {
		for (unsigned scale = 1; scale <= 2; ++scale) {
			unsigned w = (rear ? 2664 : 1304) * scale;
			unsigned h = (rear ? 1500 : 980) * scale;
			uint16_t *raw = calloc(w * h, sizeof(*raw));
			assert(raw);
			for (int pass = -1; pass <= 1; ++pass) {
				for (unsigned row = 0; row < 7; ++row) {
					for (unsigned col = 0; col < 9; ++col) {
						unsigned x0 = (col * (w - 48) / 8) & ~1U;
						unsigned y0 = (row * (h - 48) / 6) & ~1U;
						double x = (col - 4.0) / 4, y = (row - 3.0) / 3;
						for (unsigned j = 0; j < 48; ++j) {
							for (unsigned k = 0; k < 48; ++k) {
								int phase = (j & 1) * 2 + (k & 1);
								char c = "GRBG"[phase];
								double falloff = c == 'R' ? 1.25 : c == 'B' ? 0.875 : 1;
								double light = 512 * exp2(-falloff * (x*x + y*y) / 2 +
											 pass * x * .04);
								raw[(y0+j)*w+x0+k] = 62 + phase + (pass ? lround(light) : 0);
							}
						}
					}
				}
				/* Fill the remaining centre for the larger 128x128 summary. */
				for (unsigned y = h/2-66; y < h/2+66; ++y)
					for (unsigned x = w/2-66; x < w/2+66; ++x)
						raw[y*w+x] = 62 + (y&1)*2 + (x&1) + (pass ? 512 : 0);
				centre_patch(raw, w, h, V4L2_PIX_FMT_SGRBG10);
			}
			free(raw);
		}
	}
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "--flat-fields")) {
		emit_flat_fields();
		return 0;
	}
	check_tracking();
	run(NONE, 1, 3, "271", 0);
	for (enum fault f = OIS_ALREADY_ON; f <= OIS_SIGNAL; ++f)
		run(f, 1, 3, "271", f == OIS_SIGNAL ? 128 + SIGTERM : 1);
	run(STOP_TIMEOUT, 1, 0, NULL, 1);
	run(DISCARD_ERROR, 1, 0, NULL, 1);
	run(OLD_REAR, 1, 0, NULL, 1);
	run(NONE, 0, 2, NULL, 0);
	run(NONE, 1, 2, NULL, 0);
	run(BUSY, 0, 2, NULL, 1);
	run(STALE_RANGE, 0, 2, NULL, 1);
	run(BAD_TIMING, 1, 2, NULL, 1);
	run(NONE, 0, 0, NULL, 0);
	run(NONE, 0, 1, "4", 0);
	run(NONE, 1, 0, "256", 0);
	run(GAP, 1, 1, "4", 0);
	run(GAP, 0, 0, "4", 2);
	for (enum fault f = BUSY; f <= ERROR_FRAME; ++f)
		run(f, 0, 1, NULL, f == INTERRUPT ? 128 + SIGTERM : 1);
	puts("RAW simulation: no-stream timing and stale ranges, four modes, single/dual exposure, gaps, busy, ENOMEM, invalid frame, SIGTERM, OIS retries, failed shutdown, hidden discard error and restore passed");
}
