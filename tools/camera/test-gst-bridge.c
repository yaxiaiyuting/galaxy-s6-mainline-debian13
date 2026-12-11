// SPDX-License-Identifier: MIT
/* Parse the Format emitted by the ARM64 SPA plugin with the matching
 * PipeWire GStreamer adapter, then resolve GStreamer's RGB defaults. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <gst/video/video.h>
#include <spa/buffer/meta.h>
#include "gstpipewireformat.h"
#include "transform.inc"

int main(int argc, char **argv)
{
	_Alignas(8) uint8_t buf[1024];
	const struct spa_pod *pod = (const struct spa_pod *)buf;
	GstVideoInfo info;
	GstCaps *caps;
	unsigned front, rear;
	FILE *f;
	size_t n;

	gst_init(&argc, &argv);
	assert(argc == 3);
	f = fopen(argv[2], "r");
	assert(f && fscanf(f, "%u%u", &front, &rear) == 2);
	fclose(f);
	f = fopen(argv[1], "rb");
	assert(f);
	n = fread(buf, 1, sizeof(buf), f);
	assert(feof(f) && n >= sizeof(*pod) && n == SPA_POD_SIZE(pod));
	fclose(f);
	caps = gst_caps_from_format(pod);
	assert(caps && gst_caps_is_fixed(caps));
	assert(gst_video_info_from_caps(&info, caps));
	assert(info.width == 192 && info.height == 128 && info.fps_n == 30 && info.fps_d == 1);
	assert(gst_video_colorimetry_matches(&info.colorimetry, GST_VIDEO_COLORIMETRY_SRGB));
	gchar *text = gst_caps_to_string(caps);
	printf("%s\n%s\n%s\n", text, spa_transform_value_to_gst_image_orientation(front),
	       spa_transform_value_to_gst_image_orientation(rear));
	g_free(text);
	gst_caps_unref(caps);
	return 0;
}
