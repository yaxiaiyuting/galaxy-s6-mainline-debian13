// SPDX-License-Identifier: GPL-2.0-only
/* Print RAW10 statistics only. No frames are written to storage. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "stability.h"

static volatile sig_atomic_t interrupted;

static void request_stop(int sig)
{
	interrupted = sig;
}

static void xioctl(int fd, unsigned long cmd, void *data, const char *what)
{
	int ret;
	do {
		if (interrupted)
			exit(128 + interrupted);
		ret = ioctl(fd, cmd, data);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		perror(what);
		exit(1);
	}
}
static void require(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "%s\n", what);
		exit(1);
	}
}
static int sub, video;
static struct v4l2_subdev_format saved_mbus;
static struct v4l2_format saved_fmt;
static struct v4l2_control saved[] = {
	{ .id = V4L2_CID_VBLANK },
	{ .id = V4L2_CID_EXPOSURE },
	{ .id = V4L2_CID_ANALOGUE_GAIN },
};
static struct {
	void *ptr;
	size_t size;
} mapped[6];
static int streaming;
static int own_buffers;
static int timing_only;
static int changed_format;
static int changed_sensor;
static int exposure;
static int rear;
static int gaps;
static int stability;
static int flat_field;
static int focus_code;
static struct v4l2_control saved_focus = { .id = V4L2_CID_FOCUS_ABSOLUTE };
static struct v4l2_control ois_off = { .id = V4L2_CID_IMAGE_STABILIZATION };

static void unmap_buffers(void)
{
	for (unsigned i = 0; i < 6; ++i) {
		if (mapped[i].ptr && mapped[i].ptr != MAP_FAILED)
			munmap(mapped[i].ptr, mapped[i].size);
		mapped[i].ptr = NULL;
	}
}

static int restore(void)
{
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	struct v4l2_requestbuffers req = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = timing_only ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP,
	};
	int failed = 0;

	if (video < 0)
		return 0;
	if (streaming && stability && ioctl(sub, VIDIOC_S_CTRL, &ois_off))
		failed = 1;
	if (streaming && ioctl(video, VIDIOC_STREAMOFF, &type))
		failed = 1;
	unmap_buffers();
	/* Keep ownership of the video queue while restoring the linked sensor. */
	if (changed_sensor) {
		if (stability && ioctl(sub, VIDIOC_S_CTRL, &ois_off))
			failed = 1;
		if (stability && ioctl(sub, VIDIOC_S_CTRL, &saved_focus))
			failed = 1;
		if (ioctl(sub, VIDIOC_SUBDEV_S_FMT, &saved_mbus))
			failed = 1;
		for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i)
			if (ioctl(sub, VIDIOC_S_CTRL, &saved[i]))
				failed = 1;
	}
	if (own_buffers && ioctl(video, VIDIOC_REQBUFS, &req))
		failed = 1;
	if (changed_format && ioctl(video, VIDIOC_S_FMT, &saved_fmt))
		failed = 1;
	close(sub);
	close(video);
	video = -1;
	if (failed)
		fprintf(stderr, "could not restore all camera settings\n");
	return failed;
}

static void cleanup(void)
{
	restore();
}

/* Positions refer to the sensor readout, independent of display rotation. */
static void patch_quantiles(const uint16_t *pixels, unsigned width, unsigned x0, unsigned y0,
			    unsigned side)
{
	const unsigned n = side * side / 4;
	unsigned hist[4][1024] = {};
	const unsigned pct[] = { 10, 50, 90 };

	for (unsigned y = y0; y < y0 + side; ++y) {
		for (unsigned x = x0; x < x0 + side; ++x) {
			unsigned phase = (y & 1) * 2 + (x & 1);
			unsigned value = pixels[y * width + x];

			++hist[phase][value];
		}
	}
	for (unsigned i = 0; i < sizeof(pct) / sizeof(pct[0]); ++i) {
		printf(",\"p%u\":[", pct[i]);
		for (int phase = 0; phase < 4; ++phase) {
			unsigned count = 0, level = 0;

			while (level < 1023) {
				count += hist[phase][level];
				if (count * 100 >= n * pct[i])
					break;
				++level;
			}
			printf("%s%u", phase ? "," : "", level);
		}
		printf("]");
	}
}

static void centre_patch(const uint16_t *pixels, unsigned width, unsigned height,
			 uint32_t fourcc)
{
	printf("{\"side\":\"%s\",\"size\":[%u,%u],\"format\":\"%.4s\","
	       "\"exposure\":%d,\"gain\":32", rear ? "rear" : "front", width, height,
	       (const char *)&fourcc, exposure);
	patch_quantiles(pixels, width, ((width - 128) / 2) & ~1U,
			((height - 128) / 2) & ~1U, 128);
	if (flat_field) {
		/* Sample the same Bayer phases in 63 small regions. Never dump
		 * image rows. The grid is opt-in and reserved for flat targets.
		 */
		printf(",\"flat48\":[");
		for (unsigned row = 0; row < 7; ++row) {
			unsigned y = (row * (height - 48) / 6) & ~1U;
			for (unsigned col = 0; col < 9; ++col) {
				unsigned x = (col * (width - 48) / 8) & ~1U;
				printf("%s{\"xy\":[%u,%u]", row || col ? "," : "", x, y);
				patch_quantiles(pixels, width, x, y, 48);
				printf("}");
			}
		}
		printf("]");
	}
	puts("}");
}

static void measure(const uint16_t *pixels, unsigned width, unsigned height)
{
	unsigned hist[4][1024] = {};
	uint64_t sums[4] = {}, delta[2] = {};
	const unsigned count = width * height / 4;
	const unsigned pct[] = { 1, 10, 50, 90, 99 };

	for (unsigned y = 0; y < height; y += 2) {
		for (unsigned x = 0; x < width; x += 2) {
			const uint16_t *p = pixels + y * width + x;

			delta[0] += abs(p[0] - p[width + 1]);
			delta[1] += abs(p[1] - p[width]);
			for (int phase = 0; phase < 4; ++phase) {
				unsigned v = p[(phase / 2) * width + phase % 2];

				++hist[phase][v];
				sums[phase] += v;
			}
		}
	}
	printf("exposure %d, diagonal differences %.2f %.2f\n", exposure,
	       (double)delta[0] / count, (double)delta[1] / count);
	for (int phase = 0; phase < 4; ++phase) {
		unsigned acc = 0, next = 0;

		printf("phase %d mean %.2f, p01/p10/p50/p90/p99", phase,
		       (double)sums[phase] / count);
		for (unsigned level = 0; level < 1024 && next < 5; ++level) {
			acc += hist[phase][level];
			while (next < 5 && (uint64_t)acc * 100 >= (uint64_t)count * pct[next]) {
				printf(" %u", level);
				++next;
			}
		}
		printf("\n");
	}
}

static void select_sensor(unsigned width, unsigned height)
{
	struct v4l2_subdev_format mbus = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.format = { .width = width, .height = height, .code = saved_mbus.format.code },
	};
	xioctl(sub, VIDIOC_SUBDEV_S_FMT, &mbus, "set sensor format");
	changed_sensor = 1;
	require(mbus.format.width == width && mbus.format.height == height &&
		mbus.format.code == saved_mbus.format.code, "unexpected sensor format");
}

/* Compare the current mode and the shutter range *before* handler_setup()
 * can hide a stale range by replaying VBLANK at stream start. */
static void check_timing(unsigned width, unsigned height)
{
	struct v4l2_query_ext_ctrl exp = { .id = V4L2_CID_EXPOSURE };
	struct v4l2_ext_control values[] = {
		{ .id = V4L2_CID_HBLANK }, { .id = V4L2_CID_VBLANK }, { .id = V4L2_CID_PIXEL_RATE },
	};
	struct v4l2_ext_controls ctrls = { .which = V4L2_CTRL_WHICH_CUR_VAL,
					   .count = 3, .controls = values };
	unsigned hts = rear ? 5880 : width == 1304 ? 5650 : 2920;
	unsigned vts = rear ? (width == 2664 ? 3172 : 3168) : width == 1304 ? 1060 : 2040;
	unsigned rate = rear ? 560000000 : 180000000;

	xioctl(sub, VIDIOC_G_EXT_CTRLS, &ctrls, "read sensor timing");
	xioctl(sub, VIDIOC_QUERY_EXT_CTRL, &exp, "query shutter range");
	printf("Timing %ux%u HTS %lld VTS %lld rate %lld exposure %lld..%lld lines\n",
	       width, height, (long long)width + values[0].value,
	       (long long)height + values[1].value, values[2].value64, exp.minimum, exp.maximum);
	require(values[0].value == (int)(hts - width) && values[1].value == (int)(vts - height) &&
		values[2].value64 == rate && exp.minimum == 4 && exp.maximum == vts - 8 &&
		exp.step == 1 && exp.default_value == 256, "inconsistent timing or exposure limits");
}

static void mode_test(void)
{
	/* Reserve import slots only. Do not import, map or queue any buffer. */
	struct v4l2_requestbuffers req = {
		.count = 1, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_DMABUF,
	};
	xioctl(video, VIDIOC_REQBUFS, &req, "reserve video queue");
	own_buffers = 1;
	require(req.count > 0, "empty queue reservation");
	for (unsigned i = 0; i < 3; ++i) {
		unsigned width = rear ? 2664 : 1304, height = rear ? 1500 : 980;
		width <<= i % 2;
		height <<= i % 2;
		select_sensor(width, height);
		check_timing(width, height);
	}
}

static unsigned prepare_capture(unsigned width, unsigned height)
{
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	struct v4l2_format fmt = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.fmt.pix = { .width = width, .height = height,
			     .pixelformat = saved_fmt.fmt.pix.pixelformat, .field = V4L2_FIELD_NONE },
	};
	struct v4l2_requestbuffers req = {
		.count = width == 5328 ? 1 : 6,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = V4L2_MEMORY_MMAP,
	};
	/* Reject a busy capture node before touching any subdevice state. */
	xioctl(video, VIDIOC_S_FMT, &fmt, "set capture format");
	changed_format = 1;
	require(fmt.fmt.pix.width == width && fmt.fmt.pix.height == height &&
		fmt.fmt.pix.pixelformat == saved_fmt.fmt.pix.pixelformat &&
		fmt.fmt.pix.bytesperline == width * 2 &&
		fmt.fmt.pix.sizeimage == width * height * 2, "unexpected capture format");
	xioctl(video, VIDIOC_REQBUFS, &req, "request buffers");
	own_buffers = 1;
	require(req.count >= (width == 5328 ? 1U : 2U) && req.count <= 6,
		"unsupported buffer count");
	select_sensor(width, height);
	check_timing(width, height);
	printf("Capture buffers %u at %u bytes each\n", req.count, fmt.fmt.pix.sizeimage);
	for (unsigned i = 0; i < req.count; i++) {
		struct v4l2_buffer buf = { .type = type, .memory = V4L2_MEMORY_MMAP, .index = i };
		xioctl(video, VIDIOC_QUERYBUF, &buf, "query buffer");
		require(buf.length >= fmt.fmt.pix.sizeimage, "short mmap buffer");
		mapped[i].size = buf.length;
		mapped[i].ptr = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
				     video, buf.m.offset);
		require(mapped[i].ptr != MAP_FAILED, "mmap failed");
	}
	return req.count;
}

/* VB2 does not return a sensor or FLITE shutdown failure from STREAMOFF.
 * Read the exact char device still reserved by this process. The previous
 * front-only kernel has no stats. Do not start rear validation without them.
 */
static FILE *receiver_attr(const char *attr)
{
	char path[128];
	struct stat st;

	require(!fstat(video, &st) && S_ISCHR(st.st_mode), "invalid capture descriptor");
	snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/%s",
		 major(st.st_rdev), minor(st.st_rdev), attr);
	return fopen(path, "re");
}

static void check_stopped(unsigned minimum)
{
	FILE *file = receiver_attr("g9209_last_stop_status");
	uint64_t session, completed, discarded, errors;
	unsigned lost;
	int status;

	if (!file && !rear && errno == ENOENT)
		return;
	require(file && fscanf(file, "%d", &status) == 1, "cannot read receiver shutdown status");
	fclose(file);
	if (status)
		fprintf(stderr, "receiver shutdown status %d\n", status);
	require(!status, "receiver shutdown failed, review kernel logs before another stream");
	file = receiver_attr("g9209_frame_counts");
	require(file && fscanf(file, "%" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %u",
			       &session, &completed, &discarded, &errors, &lost) == 5,
		"cannot read receiver counters");
	fclose(file);
	require(!session && !lost && !errors && completed >= minimum, "unclean receiver counters");
	if (minimum)
		printf("Receiver completed %" PRIu64 ", discarded %" PRIu64 ", clean shutdown\n",
		       completed, discarded);
}

static void set_checked(unsigned id, int value)
{
	struct v4l2_control ctrl = { .id = id, .value = value };
	xioctl(sub, VIDIOC_S_CTRL, &ctrl, "set test control");
	xioctl(sub, VIDIOC_G_CTRL, &ctrl, "read test control");
	require(ctrl.value == value, "adjusted test control");
}

/* One stream and four equal windows. The settling interval also flushes
 * queued buffers acquired before a servo change. Reject gaps, unobservable
 * targets and excessive motion rather than filtering out the largest shifts.
 */
static void stability_test(unsigned count)
{
	enum { WARMUP = 10, PAIRS = 30 };
	const unsigned flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TSTAMP_SRC_SOE;
	struct roi patches[2];
	struct pollfd pfd = { .fd = video, .events = POLLIN };
	uint64_t last_us = 0;
	uint32_t seq = 0;
	double energy[2] = {};
	const int states[] = { 0, 1, 1, 0 };

	for (int phase = 0; phase < 4; ++phase) {
		int on = states[phase];
		double sum_x = 0, sum_y = 0, max_step = 0;

		if (phase == 1 || phase == 3)
			set_checked(V4L2_CID_IMAGE_STABILIZATION, on);
		for (int frame = -WARMUP; frame <= PAIRS; ++frame) {
			struct v4l2_buffer buf = {
				.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
			};
			require(poll(&pfd, 1, 2000) > 0 && pfd.revents == POLLIN, "OIS frame wait failed");
			xioctl(video, VIDIOC_DQBUF, &buf, "OIS dequeue frame");
			uint64_t us = (uint64_t)buf.timestamp.tv_sec * 1000000 + buf.timestamp.tv_usec;
			require(buf.index < count && buf.bytesused == 2664 * 1500 * 2 &&
				!(buf.flags & V4L2_BUF_FLAG_ERROR) &&
				(buf.flags & (V4L2_BUF_FLAG_TIMESTAMP_MASK |
					      V4L2_BUF_FLAG_TSTAMP_SRC_MASK)) == flags,
				"invalid OIS frame");
			require(us && (!last_us || (buf.sequence == seq + 1 &&
				us - last_us > 24980 && us - last_us < 41632)), "OIS cadence changed");
			seq = buf.sequence;
			last_us = us;
			if (frame >= 0)
				require(green_roi(&patches[frame & 1], mapped[buf.index].ptr, 2664, 1500),
					"clipped or corrupted OIS sample");
			xioctl(video, VIDIOC_QBUF, &buf, "OIS requeue frame");
			if (frame > 0) {
				double dx, dy;
				require(displacement(&patches[(frame - 1) & 1], &patches[frame & 1],
						     &dx, &dy), "weak, ambiguous or excessive motion");
				sum_x += dx * dx;
				sum_y += dy * dy;
				max_step = fmax(max_step, hypot(dx, dy));
			}
		}
		printf("OIS window %d enabled %d pairs %d rms_xy_px %.4f %.4f max_px %.4f\n",
		       phase + 1, on, PAIRS, sqrt(sum_x / PAIRS), sqrt(sum_y / PAIRS), max_step);
		energy[on] += sum_x + sum_y;
	}
	printf("OIS adjacent-frame motion, focus %d, 256 lines, 1x, off %.4f px RMS, on %.4f px RMS\n",
	       focus_code, sqrt(energy[0] / (2 * PAIRS)), sqrt(energy[1] / (2 * PAIRS)));
}

static void capture(unsigned width, unsigned height, unsigned count)
{
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	struct pollfd pollfd = { .fd = video, .events = POLLIN };
	uint32_t previous = 0;
	struct v4l2_control exp = { .id = V4L2_CID_EXPOSURE, .value = exposure };
	struct v4l2_control gain = { .id = V4L2_CID_ANALOGUE_GAIN, .value = 32 };

	for (unsigned i = 0; i < count; ++i) {
		struct v4l2_buffer buf = { .type = type, .memory = V4L2_MEMORY_MMAP, .index = i };
		memset(mapped[i].ptr, 0xa5, mapped[i].size);
		xioctl(video, VIDIOC_QBUF, &buf, "queue buffer");
	}
	xioctl(sub, VIDIOC_S_CTRL, &exp, "exposure");
	xioctl(sub, VIDIOC_S_CTRL, &gain, "gain");
	xioctl(sub, VIDIOC_G_CTRL, &exp, "read exposure");
	xioctl(sub, VIDIOC_G_CTRL, &gain, "read gain");
	require(exp.value == exposure && gain.value == 32, "adjusted exposure or gain");
	if (stability)
		set_checked(V4L2_CID_FOCUS_ABSOLUTE, focus_code);
	xioctl(video, VIDIOC_STREAMON, &type, "start streaming");
	streaming = 1;
	if (stability)
		stability_test(count);
	for (unsigned i = 0; !stability && i < 5; i++) {
		struct v4l2_buffer buf = { .type = type, .memory = V4L2_MEMORY_MMAP };
		const uint16_t *pixels;
		size_t j;
		uint16_t low = 1023, high = 0;
		require(poll(&pollfd, 1, 5000) > 0 && (pollfd.revents & POLLIN), "frame wait failed");
		xioctl(video, VIDIOC_DQBUF, &buf, "dequeue frame");
		require(buf.index < count && !(buf.flags & V4L2_BUF_FLAG_ERROR) &&
			buf.bytesused == width * height * 2, "broken frame");
		if (i && buf.sequence != previous + 1) {
			require(buf.sequence > previous, "non-monotonic sequence");
			fprintf(stderr, "frame gap %u -> %u\n", previous, buf.sequence);
			++gaps;
		}
		previous = buf.sequence;
		pixels = mapped[buf.index].ptr;
		for (j = 0; j < buf.bytesused / 2; j++) {
			uint16_t v = pixels[j];
			require(v <= 1023, "pixel outside RAW10 range");
			if (v < low) low = v;
			if (v > high) high = v;
		}
		require(high > 0, "all-zero frame");
		printf("%ux%u frame %u, %u bytes, RAW10 sample range %u..%u\n",
		       width, height, buf.sequence, buf.bytesused, low, high);
		if (i == 4) {
			measure(pixels, width, height);
			centre_patch(pixels, width, height, saved_fmt.fmt.pix.pixelformat);
		}
		xioctl(video, VIDIOC_QBUF, &buf, "requeue buffer");
	}
	xioctl(video, VIDIOC_STREAMOFF, &type, "stop streaming");
	streaming = 0;
	check_stopped(stability ? 164 : 5);
}

int main(int argc, char *argv[])
{
	struct v4l2_capability cap = {};
	struct v4l2_subdev_capability subcap = {};
	int full, requested_exposure = 0;

	require(argc >= 5 && argc <= 7,
		"usage: g9209-camera-check front|rear timing|preview|full /dev/videoN /dev/v4l-subdevN [EXPOSURE_LINES [flat]]\n"
		"       g9209-camera-check rear stability /dev/videoN /dev/v4l-subdevN FOCUS_CODE");
	rear = !strcmp(argv[1], "rear");
	full = !strcmp(argv[2], "full");
	timing_only = !strcmp(argv[2], "timing");
	flat_field = argc == 7;
	require(!flat_field || !strcmp(argv[6], "flat"), "expected flat target option");
	require(!timing_only || argc == 5, "timing test takes no exposure");
	require(rear || !strcmp(argv[1], "front"), "unknown camera");
	stability = !strcmp(argv[2], "stability");
	if (stability) {
		require(rear && argc == 6 && *argv[5] && strlen(argv[5]) <= 3 &&
			strspn(argv[5], "0123456789") == strlen(argv[5]) && atoi(argv[5]) <= 511,
			"rear stability requires a focus code in 0..511");
		focus_code = atoi(argv[5]);
	} else {
		require(timing_only || full || !strcmp(argv[2], "preview"), "unknown size");
		if (argc >= 6) {
			int max = rear ? (full ? 3160 : 3164) : (full ? 2032 : 1052);

			require(*argv[5] && strlen(argv[5]) <= 4 &&
				strspn(argv[5], "0123456789") == strlen(argv[5]),
				"expected exposure in whole lines");
			requested_exposure = atoi(argv[5]);
			require(requested_exposure >= 4 && requested_exposure <= max,
				"exposure out of range for sensor mode");
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	video = open(argv[3], O_RDWR | O_NONBLOCK);
	sub = open(argv[4], O_RDWR);
	require(video >= 0 && sub >= 0, "cannot open camera devices");
	xioctl(video, VIDIOC_QUERYCAP, &cap, "query camera capabilities");
	xioctl(sub, VIDIOC_SUBDEV_QUERYCAP, &subcap, "query subdev capabilities");
	require(!strcmp((const char *)cap.driver, "exynos7420-cam"), "unexpected camera");
	require(!strcmp((const char *)cap.card, rear ? "Exynos 7420 Rear Camera" :
			"Exynos 7420 Front Camera"), "incorrect camera side");
	saved_mbus.which = V4L2_SUBDEV_FORMAT_ACTIVE;
	saved_fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	xioctl(sub, VIDIOC_SUBDEV_G_FMT, &saved_mbus, "get sensor format");
	require(rear ? (saved_mbus.format.width == 2664 || saved_mbus.format.width == 5328) :
		       (saved_mbus.format.width == 1304 || saved_mbus.format.width == 2608),
		"incorrect subdevice");
	xioctl(video, VIDIOC_G_FMT, &saved_fmt, "get video format");
	uint32_t code = saved_mbus.format.code, fourcc = saved_fmt.fmt.pix.pixelformat;
	require((code == MEDIA_BUS_FMT_SBGGR10_1X10 && fourcc == V4L2_PIX_FMT_SBGGR10) ||
		(code == MEDIA_BUS_FMT_SRGGB10_1X10 && fourcc == V4L2_PIX_FMT_SRGGB10) ||
		(code == MEDIA_BUS_FMT_SGRBG10_1X10 && fourcc == V4L2_PIX_FMT_SGRBG10),
		"unsupported or mismatched Bayer order");
	if (stability) {
		struct v4l2_control before = ois_off;
		require(fourcc == V4L2_PIX_FMT_SGRBG10, "expected GRBG10 for OIS measurement");
		xioctl(sub, VIDIOC_G_CTRL, &saved_focus, "get initial focus");
		xioctl(sub, VIDIOC_G_CTRL, &before, "get initial OIS");
		require(!before.value, "disable existing OIS session before comparison");
	}
	printf("Active Bayer format %.4s\n", (const char *)&fourcc);
	for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i)
		xioctl(sub, VIDIOC_G_CTRL, &saved[i], "get control");
	struct sigaction action = { .sa_handler = request_stop };
	const int signals[] = { SIGHUP, SIGTERM, SIGINT, SIGPIPE };
	sigemptyset(&action.sa_mask);
	for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
		require(sigaction(signals[i], &action, NULL) == 0, "cannot install stop handler");
	require(atexit(cleanup) == 0, "cannot install cleanup");
	if (timing_only) {
		mode_test();
		if (restore())
			return 1;
		if (interrupted)
			return 128 + interrupted;
		puts("Sensor timing and restore passed without streaming");
		return 0;
	}
	unsigned width = rear ? (full ? 5328 : 2664) : (full ? 2608 : 1304);
	unsigned height = rear ? (full ? 3000 : 1500) : (full ? 1960 : 980);
	unsigned count = prepare_capture(width, height);
	if (rear)
		check_stopped(0);
	if (stability || requested_exposure) {
		exposure = stability ? 256 : requested_exposure;
		capture(width, height, count);
	} else {
		for (exposure = 4; exposure <= 256; exposure *= 64)
			capture(width, height, count);
	}
	if (restore())
		return 1;
	if (interrupted)
		return 128 + interrupted;
	printf("Capture completed, %d sequence gaps\n", gaps);
	return gaps && !(rear && full) ? 2 : 0;
}
