// SPDX-License-Identifier: GPL-2.0-only
/* Samsung S5K2P2 (0x2102 / f001) behind the S5C73C2 on SM-G9209. */
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/unaligned.h>

#include <media/v4l2-async.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#include "g9209-camera-board.h"

#define S5K2P2_REG_FRAME_COUNT	CCI_REG8(0x0005)
#define S5K2P2_REG_STREAM	CCI_REG8(0x0100)
#define S5K2P2_REG_LANES	CCI_REG16(0x0114)
#define S5K2P2_REG_EXPOSURE	CCI_REG16(0x0202)
#define S5K2P2_REG_GAIN		CCI_REG16(0x0204)
#define S5K2P2_REG_VTS		CCI_REG16(0x0340)
#define S5K2P2_REG_HTS		CCI_REG16(0x0342)
#define S5K2P2_REG_WIDTH	CCI_REG16(0x034c)
#define S5K2P2_REG_HEIGHT	CCI_REG16(0x034e)
#define S5K2P2_REG_RESET	CCI_REG16(0x6010)
#define S5K2P2_REG_INIT		CCI_REG16(0x6226)
#define S5K2P2_MBUS_CODE	MEDIA_BUS_FMT_SGRBG10_1X10
#define S5K2P2_PIXEL_RATE	560000000
#define S5K2P2_EXPOSURE_MARGIN	8
#define S5K2P2_EXPOSURE_DEFAULT	256

static bool sensor_only;
module_param(sensor_only, bool, 0400);
MODULE_PARM_DESC(sensor_only, "Check frame counters without registering a receiver or using DMA");
static bool test_lens;
module_param(test_lens, bool, 0400);
MODULE_PARM_DESC(test_lens, "Also check the AK7345 and Rumba in sensor_only mode");

struct s5k2p2_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts;
	u8 id;
	u8 freq_index;
	u32 crc;
	const char *firmware;
};

/* Pixel array is clocked at 560 MHz. Use extra blanking for 30 fps preview. */
static const struct s5k2p2_mode s5k2p2_modes[] = {
	{ 2664, 1500, 5880, 3172, 6, 0, 0xf68eafa4, G9209_F0_BIN },
	{ 5328, 3000, 5880, 3168, 0, 1, 0xf82a283f, G9209_F0_FULL },
};

static const s64 s5k2p2_link_freq[] = { 348000000, 702000000 };

struct s5k2p2 {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	const struct s5k2p2_mode *mode;
	struct v4l2_ctrl *link_freq;
	struct rear_board *board;
	struct regmap *regmap;
	int stop_error;
	bool controls_live;
	bool prepared;
};

static inline struct s5k2p2 *to_s5k2p2(struct v4l2_subdev *sd)
{
	return container_of(sd, struct s5k2p2, sd);
}

static int s5k2p2_power_on(struct device *dev)
{
	struct s5k2p2 *sensor = to_s5k2p2(dev_get_drvdata(dev));

	return g9209_board_power_on(sensor->board);
}

static int s5k2p2_power_off(struct device *dev)
{
	struct s5k2p2 *sensor = to_s5k2p2(dev_get_drvdata(dev));

	g9209_board_power_off(sensor->board);
	return 0;
}

static int s5k2p2_read_frame_count(struct s5k2p2 *sensor)
{
	u64 value;
	int ret;

	ret = cci_read(sensor->regmap, S5K2P2_REG_FRAME_COUNT, &value, NULL);
	return ret ? ret : value;
}

/* The wrong setfile also reports the correct dimensions, but leaves INIT at 0. */
static int s5k2p2_verify_mode(struct s5k2p2 *sensor)
{
	const struct s5k2p2_mode *mode = sensor->mode;
	u64 width, height, hts, vts, lanes, init;
	int ret = 0;

	cci_read(sensor->regmap, S5K2P2_REG_WIDTH, &width, &ret);
	cci_read(sensor->regmap, S5K2P2_REG_HEIGHT, &height, &ret);
	cci_read(sensor->regmap, S5K2P2_REG_HTS, &hts, &ret);
	cci_read(sensor->regmap, S5K2P2_REG_VTS, &vts, &ret);
	cci_read(sensor->regmap, S5K2P2_REG_LANES, &lanes, &ret);
	cci_read(sensor->regmap, S5K2P2_REG_INIT, &init, &ret);
	if (ret)
		return ret;
	/* Preview initially uses the factory 60 Hz program, before VBLANK. */
	if (width != mode->width || height != mode->height || hts != mode->hts ||
	    vts != (mode->id == 6 ? 1586 : 3168) || lanes != 0x0300 || init != 1) {
		dev_err(sensor->sd.dev,
			"mode %u mismatch %llux%llu timing %llux%llu lanes=%#llx init=%#llx\n",
			mode->id, width, height, hts, vts, lanes, init);
		return -EIO;
	}
	return 0;
}

static int s5k2p2_load_mode(struct s5k2p2 *sensor)
{
	struct i2c_client *client = v4l2_get_subdevdata(&sensor->sd);
	const struct s5k2p2_mode *mode = sensor->mode;
	const struct firmware *fw;
	size_t off;
	int ret;

	ret = request_firmware(&fw, mode->firmware, sensor->sd.dev);
	if (ret)
		return ret;
	ret = -EBADMSG;
	if (fw->size < 6 || fw->size > SZ_4K || memcmp(fw->data, "S2P2\x01", 5) ||
	    fw->data[5] != mode->id || (crc32_le(~0U, fw->data, fw->size) ^ ~0U) != mode->crc)
		goto done;

	ret = cci_write(sensor->regmap, S5K2P2_REG_RESET, 1, NULL);
	if (ret)
		goto done;
	fsleep(3000);
	for (off = 6; off < fw->size;) {
		u16 len;

		ret = -EBADMSG;
		if (fw->size - off < 2)
			goto done;
		len = get_unaligned_be16(fw->data + off);
		off += 2;
		if (len < 3 || len > 266 || len > fw->size - off)
			goto done;
		ret = i2c_master_send(client, fw->data + off, len);
		if (ret != len) {
			if (ret >= 0)
				ret = -EIO;
			goto done;
		}
		off += len;
	}
	ret = s5k2p2_verify_mode(sensor);
	if (!ret)
		ret = g9209_c2_set_mode(sensor->board, mode->id);
done:
	release_firmware(fw);
	return ret;
}

static int s5k2p2_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k2p2 *sensor = container_of(ctrl->handler, struct s5k2p2, ctrls);
	u32 vts = sensor->mode->height + ctrl->val;
	int ret;

	if (ctrl->id == V4L2_CID_VBLANK) {
		u32 max_exposure = vts - S5K2P2_EXPOSURE_MARGIN;

		ret = __v4l2_ctrl_modify_range(sensor->exposure, 4, max_exposure, 1,
					       min_t(u32, S5K2P2_EXPOSURE_DEFAULT,
						     max_exposure));
		if (ret)
			return ret;
	}

	if (!sensor->controls_live)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		return cci_write(sensor->regmap, S5K2P2_REG_VTS, vts, NULL);
	case V4L2_CID_EXPOSURE:
		return cci_write(sensor->regmap, S5K2P2_REG_EXPOSURE, ctrl->val, NULL);
	case V4L2_CID_FOCUS_ABSOLUTE:
		return g9209_focus(sensor->board, ctrl->val);
	case V4L2_CID_IMAGE_STABILIZATION:
		return g9209_ois_enable(sensor->board, ctrl->val);
	case V4L2_CID_ANALOGUE_GAIN:
		return cci_write(sensor->regmap, S5K2P2_REG_GAIN, ctrl->val, NULL);
	default:
		return -EINVAL;
	}
}

static const struct v4l2_ctrl_ops s5k2p2_ctrl_ops = {
	.s_ctrl = s5k2p2_set_ctrl,
};

/* Keep slow SPI and I2C setup outside the shared SYSMMU bypass window. */
static int s5k2p2_prepare(struct s5k2p2 *sensor)
{
	struct device *dev = sensor->sd.dev;
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;
	ret = g9209_board_prepare(sensor->board);
	if (!ret)
		ret = s5k2p2_load_mode(sensor);
	if (ret)
		pm_runtime_put_sync_suspend(dev);
	return ret;
}

static int s5k2p2_pre_streamon(struct v4l2_subdev *sd, u32 flags)
{
	struct s5k2p2 *sensor = to_s5k2p2(sd);
	int ret;

	if (flags)
		return -EACCES;
	mutex_lock(sensor->ctrls.lock);
	if (sensor->prepared || sensor->controls_live) {
		ret = -EBUSY;
	} else {
		ret = s5k2p2_prepare(sensor);
		sensor->prepared = !ret;
		sensor->stop_error = 0;
	}
	mutex_unlock(sensor->ctrls.lock);
	return ret;
}

static int s5k2p2_post_streamoff(struct v4l2_subdev *sd)
{
	struct s5k2p2 *sensor = to_s5k2p2(sd);
	int ret = 0;

	mutex_lock(sensor->ctrls.lock);
	if (!sensor->prepared || sensor->controls_live)
		ret = -EINVAL;
	else {
		sensor->prepared = false;
		ret = pm_runtime_put_sync_suspend(sd->dev);
		if (ret >= 0)
			ret = sensor->stop_error;
	}
	mutex_unlock(sensor->ctrls.lock);
	return ret;
}

static int s5k2p2_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct s5k2p2 *sensor = to_s5k2p2(sd);
	int ret;

	if (!sensor->prepared) {
		ret = s5k2p2_prepare(sensor);
		if (ret)
			return ret;
	}

	sensor->controls_live = true;
	ret = __v4l2_ctrl_handler_setup(&sensor->ctrls);
	if (!ret)
		ret = g9209_c2_stream(sensor->board, true);
	cci_write(sensor->regmap, S5K2P2_REG_STREAM, 1, &ret);
	if (!ret)
		return 0;

	g9209_c2_stream(sensor->board, false);
	sensor->controls_live = false;
	if (!sensor->prepared)
		pm_runtime_put_sync_suspend(sd->dev);
	return ret;
}

static int s5k2p2_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct s5k2p2 *sensor = to_s5k2p2(sd);
	int count, ret, off;
	u32 timeout_us;

	ret = cci_write(sensor->regmap, S5K2P2_REG_STREAM, 0, NULL);
	if (!ret) {
		timeout_us = DIV_ROUND_UP_ULL((u64)sensor->mode->hts *
				(sensor->mode->height + sensor->vblank->val) * USEC_PER_SEC,
				S5K2P2_PIXEL_RATE) + 20000;
		ret = read_poll_timeout(s5k2p2_read_frame_count, count,
					count < 0 || count == 0xff, 1000,
					timeout_us, false, sensor);
		if (!ret && count < 0)
			ret = count;
	}

	if (ret)
		dev_warn(sd->dev, "could not confirm sensor standby: %d\n", ret);

	off = g9209_c2_stream(sensor->board, false);
	if (off)
		dev_warn(sd->dev, "companion stop failed: %d\n", off);
	sensor->controls_live = false;
	/*
	 * The core only clears its enabled stream bits on success. Once the
	 * controls are quiesced we must release those bits, then report any
	 * standby failure through post_streamoff after the power-down.
	 */
	sensor->stop_error = ret ?: off;
	if (!sensor->prepared)
		pm_runtime_put_sync_suspend(sd->dev);
	return 0;
}

static int s5k2p2_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->pad || code->index)
		return -EINVAL;
	code->code = S5K2P2_MBUS_CODE;
	return 0;
}

static int s5k2p2_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	const struct s5k2p2_mode *mode;

	if (fse->pad || fse->index >= ARRAY_SIZE(s5k2p2_modes) ||
	    fse->code != S5K2P2_MBUS_CODE)
		return -EINVAL;

	mode = &s5k2p2_modes[fse->index];
	fse->min_width = fse->max_width = mode->width;
	fse->min_height = fse->max_height = mode->height;
	return 0;
}

static int s5k2p2_set_fmt(struct v4l2_subdev *sd,
			   const struct v4l2_subdev_client_info *ci,
			   struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	struct s5k2p2 *sensor = to_s5k2p2(sd);
	const struct s5k2p2_mode *mode;
	u32 hblank, vblank;
	int ret;

	if (fmt->pad)
		return -EINVAL;
	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE && (sensor->controls_live || sensor->prepared))
		return -EBUSY;

	mode = v4l2_find_nearest_size(s5k2p2_modes, ARRAY_SIZE(s5k2p2_modes),
				      width, height, fmt->format.width, fmt->format.height);
	fmt->format = (struct v4l2_mbus_framefmt) {
		.width = mode->width,
		.height = mode->height,
		.code = S5K2P2_MBUS_CODE,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
		.xfer_func = V4L2_XFER_FUNC_NONE,
	};
	*v4l2_subdev_state_get_format(state, 0) = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		sensor->mode = mode;
		ret = __v4l2_ctrl_s_ctrl(sensor->link_freq, mode->freq_index);
		if (ret)
			return ret;
		hblank = mode->hts - mode->width;
		vblank = mode->vts - mode->height;
		ret = __v4l2_ctrl_modify_range(sensor->hblank, hblank, hblank, 1, hblank);
		if (ret)
			return ret;
		ret = __v4l2_ctrl_modify_range(sensor->vblank, vblank,
					       U16_MAX - mode->height, 1, vblank);
		if (ret)
			return ret;
		ret = __v4l2_ctrl_s_ctrl(sensor->vblank, vblank);
		if (ret)
			return ret;

		/* An unchanged VBLANK skips s_ctrl even when image height
		 * changed. Publish the new shutter range before STREAMON.
		 */
		return __v4l2_ctrl_modify_range(sensor->exposure, 4,
						mode->vts - S5K2P2_EXPOSURE_MARGIN,
						1, S5K2P2_EXPOSURE_DEFAULT);
	}

	return 0;
}

static int s5k2p2_get_selection(struct v4l2_subdev *sd,
				 const struct v4l2_subdev_client_info *ci,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_selection *sel)
{
	if (sel->pad)
		return -EINVAL;

	switch (sel->target) {
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP:
		sel->r = (struct v4l2_rect) { 0, 0, 5328, 3000 };
		return 0;
	default:
		return -EINVAL;
	}
}

static int s5k2p2_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.format.width = s5k2p2_modes[0].width,
		.format.height = s5k2p2_modes[0].height,
	};

	return s5k2p2_set_fmt(sd, NULL, state, &fmt);
}

static const struct v4l2_subdev_internal_ops s5k2p2_internal_ops = {
	.init_state = s5k2p2_init_state,
};

static const struct v4l2_subdev_video_ops s5k2p2_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
	.pre_streamon = s5k2p2_pre_streamon,
	.post_streamoff = s5k2p2_post_streamoff,
};

static const struct v4l2_subdev_pad_ops s5k2p2_pad_ops = {
	.enum_mbus_code = s5k2p2_enum_mbus_code,
	.enum_frame_size = s5k2p2_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = s5k2p2_set_fmt,
	.get_selection = s5k2p2_get_selection,
	.enable_streams = s5k2p2_enable_streams,
	.disable_streams = s5k2p2_disable_streams,
};

static const struct v4l2_subdev_ops s5k2p2_subdev_ops = {
	.video = &s5k2p2_video_ops,
	.pad = &s5k2p2_pad_ops,
};

static int s5k2p2_controls_init(struct s5k2p2 *sensor)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *ctrls = &sensor->ctrls;
	const struct s5k2p2_mode *mode = sensor->mode;
	u32 hblank = mode->hts - mode->width;
	u32 vblank = mode->vts - mode->height;
	struct v4l2_ctrl *link_freq;
	int ret;

	ret = v4l2_fwnode_device_parse(sensor->sd.dev, &props);
	if (ret)
		return ret;

	ret = v4l2_ctrl_handler_init(ctrls, 10);
	if (ret)
		return ret;

	link_freq = v4l2_ctrl_new_int_menu(ctrls, NULL, V4L2_CID_LINK_FREQ,
					  1, mode->freq_index, s5k2p2_link_freq);
	sensor->link_freq = link_freq;
	if (link_freq)
		link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(ctrls, NULL, V4L2_CID_PIXEL_RATE, S5K2P2_PIXEL_RATE,
			  S5K2P2_PIXEL_RATE, 1, S5K2P2_PIXEL_RATE);
	sensor->hblank = v4l2_ctrl_new_std(ctrls, NULL, V4L2_CID_HBLANK,
					   hblank, hblank, 1, hblank);
	if (sensor->hblank)
		sensor->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	sensor->vblank = v4l2_ctrl_new_std(ctrls, &s5k2p2_ctrl_ops, V4L2_CID_VBLANK,
					   vblank, U16_MAX - mode->height, 1, vblank);
	sensor->exposure = v4l2_ctrl_new_std(ctrls, &s5k2p2_ctrl_ops, V4L2_CID_EXPOSURE,
					     4, mode->vts - S5K2P2_EXPOSURE_MARGIN,
					     1, S5K2P2_EXPOSURE_DEFAULT);
	v4l2_ctrl_new_std(ctrls, &s5k2p2_ctrl_ops, V4L2_CID_ANALOGUE_GAIN, 32, 512, 1, 32);
	v4l2_ctrl_new_std(ctrls, &s5k2p2_ctrl_ops, V4L2_CID_FOCUS_ABSOLUTE, 0, 511, 1, 0);
	v4l2_ctrl_new_std(ctrls, &s5k2p2_ctrl_ops, V4L2_CID_IMAGE_STABILIZATION, 0, 1, 1, 0);
	v4l2_ctrl_new_fwnode_properties(ctrls, NULL, &props);
	if (ctrls->error) {
		ret = ctrls->error;
		v4l2_ctrl_handler_free(ctrls);
		return ret;
	}

	sensor->sd.ctrl_handler = ctrls;
	sensor->sd.state_lock = ctrls->lock;
	return 0;
}

/* Isolate the sensor/companion path from CAM0, shared display PHY and DMA. */
static int s5k2p2_check_sensor(struct s5k2p2 *sensor)
{
	struct device *dev = sensor->sd.dev;
	unsigned int i;
	int ret;

	ret = s5k2p2_power_on(dev);
	if (ret)
		return ret;
	ret = g9209_board_prepare(sensor->board);
	if (ret)
		goto power_off;
	if (test_lens) {
		ret = g9209_lens_test(sensor->board);
		if (ret)
			goto power_off;
	}

	for (i = 0; i < ARRAY_SIZE(s5k2p2_modes); ++i) {
		const struct s5k2p2_mode *mode = &s5k2p2_modes[i];
		int first, last, off, idle;

		sensor->mode = mode;
		ret = s5k2p2_load_mode(sensor);
		if (ret)
			break;
		idle = s5k2p2_read_frame_count(sensor);
		if (idle != 0xff) {
			ret = idle < 0 ? idle : -EBUSY;
			break;
		}
		ret = g9209_c2_stream(sensor->board, true);
		cci_write(sensor->regmap, S5K2P2_REG_STREAM, 1, &ret);
		if (ret) {
			g9209_c2_stream(sensor->board, false);
			break;
		}
		fsleep(85000);
		first = s5k2p2_read_frame_count(sensor);
		fsleep(118000);
		last = s5k2p2_read_frame_count(sensor);
		ret = cci_write(sensor->regmap, S5K2P2_REG_STREAM, 0, NULL);
		fsleep(50000);
		off = g9209_c2_stream(sensor->board, false);
		idle = s5k2p2_read_frame_count(sensor);
		if (!ret)
			ret = off;
		if (!ret && (first < 0 || last <= first || last == 0xff || idle != 0xff))
			ret = -EIO;
		dev_info(dev, "%ux%u sensor counters %d -> %d, standby %d, result %d\n",
			 mode->width, mode->height, first, last, idle, ret);
		if (ret)
			break;
	}
power_off:
	s5k2p2_power_off(dev);
	return ret;
}

static int s5k2p2_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s5k2p2 *sensor;
	int ret;

	if (test_lens && !sensor_only)
		return -EINVAL;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(sensor->regmap))
		return PTR_ERR(sensor->regmap);

	sensor->board = g9209_board_get(client);
	if (IS_ERR(sensor->board))
		return dev_err_probe(dev, PTR_ERR(sensor->board), "board resources unavailable\n");

	v4l2_i2c_subdev_init(&sensor->sd, client, &s5k2p2_subdev_ops);
	if (sensor_only)
		return s5k2p2_check_sensor(sensor);

	sensor->mode = &s5k2p2_modes[0];
	sensor->sd.internal_ops = &s5k2p2_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = s5k2p2_controls_init(sensor);
	if (ret)
		return ret;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto free_controls;
	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto cleanup_entity;

	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	ret = v4l2_async_register_subdev(&sensor->sd);
	if (ret)
		goto cleanup_pm;
	ret = g9209_register_receiver(client);
	if (ret) {
		v4l2_async_unregister_subdev(&sensor->sd);
		goto cleanup_pm;
	}
	return 0;

cleanup_pm:
	pm_runtime_disable(dev);
	v4l2_subdev_cleanup(&sensor->sd);
cleanup_entity:
	media_entity_cleanup(&sensor->sd.entity);
free_controls:
	v4l2_ctrl_handler_free(&sensor->ctrls);
	return ret;
}

static void s5k2p2_remove(struct i2c_client *client)
{
	struct s5k2p2 *sensor = to_s5k2p2(i2c_get_clientdata(client));

	if (sensor_only)
		return;
	v4l2_async_unregister_subdev(&sensor->sd);
	v4l2_subdev_cleanup(&sensor->sd);
	media_entity_cleanup(&sensor->sd.entity);
	v4l2_ctrl_handler_free(&sensor->ctrls);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		s5k2p2_power_off(&client->dev);
}

static const struct dev_pm_ops s5k2p2_pm_ops = {
	RUNTIME_PM_OPS(s5k2p2_power_off, s5k2p2_power_on, NULL)
};

static const struct i2c_device_id s5k2p2_ids[] = {
	{ "s5k2p2" },
	{ }
};

struct i2c_driver s5k2p2_driver = {
	.driver = {
		.name = "s5k2p2",
		.pm = pm_ptr(&s5k2p2_pm_ops),
	},
	.id_table = s5k2p2_ids,
	.probe = s5k2p2_probe,
	.remove = s5k2p2_remove,
};
