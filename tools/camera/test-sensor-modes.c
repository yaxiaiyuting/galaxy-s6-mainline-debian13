// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the actual ACTIVE/TRY paths with V4L2's unchanged-value behaviour. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <linux/v4l2-subdev.h>

typedef uint32_t u32;
typedef uint8_t u8;
#define U16_MAX UINT16_MAX
#define G9209_F0_BIN "preview"
#define G9209_F0_FULL "full"
#define S5K4E6_FW_BINNED "preview"
#define S5K4E6_FW_FULL "full"

#include "sensor-modes.h"

struct v4l2_ctrl {
	u32 val, min, max;
};
struct v4l2_subdev { int unused; };
struct v4l2_subdev_state { struct v4l2_mbus_framefmt format; };
struct v4l2_subdev_client_info;
#define FIELDS(mode_type) \
	const struct mode_type *mode; \
	bool controls_live, prepared; \
	struct v4l2_ctrl *exposure, *vblank, *hblank, *link_freq

struct s5k4e6 { FIELDS(s5k4e6_mode); };
struct s5k2p2 { FIELDS(s5k2p2_mode); };
static struct v4l2_ctrl exposure, vblank, hblank, freq;
#define INIT(modes) { .mode = modes, .exposure = &exposure, .vblank = &vblank, \
		      .hblank = &hblank, .link_freq = &freq }
static struct s5k4e6 front = INIT(s5k4e6_modes);
static struct s5k2p2 rear = INIT(s5k2p2_modes);
static bool back;
static struct v4l2_ctrl *reject;
#define to_s5k4e6(sd) (&front)
#define to_s5k2p2(sd) (&rear)
#define v4l2_find_nearest_size(modes, n, w, h, x, y) (&(modes)[(x) == (modes)[1].w])
#define v4l2_subdev_state_get_format(state, pad) (&(state)->format)

static int __v4l2_ctrl_s_ctrl(struct v4l2_ctrl *ctrl, u32 value)
{
	if (reject == ctrl)
		return -EIO;
	if (ctrl->val == value)
		return 0;
	ctrl->val = value;
	if (ctrl == &vblank) {
		exposure.max = (back ? rear.mode->height : front.mode->height) + value - 8;
		if (exposure.val > exposure.max)
			exposure.val = exposure.max;
	}
	return 0;
}

static int __v4l2_ctrl_modify_range(struct v4l2_ctrl *ctrl, u32 min, u32 max,
				    unsigned int step, u32 def)
{
	if (reject == ctrl)
		return -EIO;
	assert(min <= def && def <= max && step == 1);
	ctrl->min = min;
	ctrl->max = max;
	if (ctrl->val < min || ctrl->val > max)
		return __v4l2_ctrl_s_ctrl(ctrl, ctrl->val < min ? min : max);
	return 0;
}

#include "sensor-formats.h"

static int set_format(bool full, bool active)
{
	struct v4l2_subdev_state state = { 0 };
	struct v4l2_subdev_format fmt = {
		.which = active ? V4L2_SUBDEV_FORMAT_ACTIVE : V4L2_SUBDEV_FORMAT_TRY,
		.format.width = back ? (full ? 5328 : 2664) : (full ? 2608 : 1304),
		.format.height = back ? (full ? 3000 : 1500) : (full ? 1960 : 980),
	};
	int ret = back ? s5k2p2_set_fmt(NULL, NULL, &state, &fmt) :
			 s5k4e6_set_fmt(NULL, NULL, &state, &fmt);

	if (!ret)
		assert(state.format.width == fmt.format.width && state.format.height == fmt.format.height);
	return ret;
}

int main(void)
{
	for (int side = 0; side < 2; side++) {
		back = side;
		exposure = (struct v4l2_ctrl){ 256, 4, back ? 3164 : 1052 };
		vblank.val = back ? 1672 : 80;
		for (int i = 0; i < 32; ++i) {
			bool full = !(i % 2);
			u32 old = exposure.max;
			u32 expected = back ? (full ? 3160 : 3164) : (full ? 2032 : 1052);

			assert(!set_format(full, false) && exposure.max == old);
			assert(!set_format(full, true));
			if (exposure.max != expected) {
				fprintf(stderr, "%s %s exposure max %u, expected %u before STREAMON\n",
					back ? "rear" : "front", full ? "full" : "preview",
					exposure.max, expected);
				return 1;
			}
			assert(exposure.min == 4 && exposure.val <= expected);
			assert(vblank.val == (back ? (full ? 168 : 1672) : 80));
			assert(hblank.val == (back ? (full ? 552 : 3216) : (full ? 312 : 4346)));
			assert(!back || freq.val == full);
			exposure.val = expected;
			if (back && full) {
				/* Next mode can also keep the previous VBLANK. */
				assert(!__v4l2_ctrl_s_ctrl(&vblank, 1672));
			}
		}
		front.controls_live = rear.controls_live = true;
		assert(set_format(true, true) == -EBUSY && !set_format(true, false));
		front.controls_live = rear.controls_live = false;
		for (int j = 0; j < (back ? 4 : 3); ++j) {
			reject = (struct v4l2_ctrl *[]){ &exposure, &hblank, &vblank, &freq }[j];
			assert(set_format(true, true) == -EIO);
			reject = NULL;
		}
	}
	puts("Sensor modes: 64 ACTIVE switches, TRY isolation, equal VBLANK, limits and errors passed");
	return 0;
}
