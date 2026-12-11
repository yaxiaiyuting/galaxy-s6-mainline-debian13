// SPDX-License-Identifier: MIT
/* Run the actual SPA format builder, parser and transform map under ARM64. */
#include <cassert>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include "libcamera-source.cpp"

/* Reproduce a slow GNOME consumer with 2/4 completions in a single
 * eventfd burst. No PipeWire daemon or real camera is required.
 */
static void check_completions()
{
	for (unsigned n : { 2, 4 }) {
		struct port p(nullptr);
		p.n_buffers = n;
		for (unsigned i = 0; i < n; ++i)
			p.buffers[i].flags = BUFFER_FLAG_ALLOCATED;
		uint64_t wake;
		int old = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
		assert(old >= 0 && !(camera_event_flags(&p) & SPA_FD_EVENT_SEMAPHORE));
		for (unsigned i = 0; i < n; ++i)
			assert(eventfd_write(old, 1) == 0);
		assert(eventfd_read(old, &wake) == 0 && wake == n);
		assert(eventfd_read(old, &wake) == -1 && errno == EAGAIN);
		close(old);

		p.g9209_srgb = true;
		assert(camera_event_flags(&p) & SPA_FD_EVENT_SEMAPHORE);
		int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE);
		assert(fd >= 0);
		unsigned returned = 0, published = 0, dropped = 0;
		uint32_t id;
		for (unsigned burst = 0; burst < 64; ++burst) {
			for (unsigned i = 0; i < n; ++i) {
				camera_complete_slot(&p, i, i == burst % n);
				assert(eventfd_write(fd, 1) == 0);
			}
			for (unsigned i = 0; i < n; ++i) {
				assert(eventfd_read(fd, &wake) == 0 && wake == 1);
				int res = camera_next_slot(&p, &id);
				assert(id == i && res == (i != burst % n));
				res ? ++published : ++dropped;
			}
			assert(eventfd_read(fd, &wake) == -1 && errno == EAGAIN);
			assert(camera_next_slot(&p, &id) == -EAGAIN);
		}
		close(fd);
		assert(dropped == 64 && published == (n - 1) * 64);
		camera_complete_slot(&p, n, false);
		assert(camera_next_slot(&p, &id) == -EINVAL);

		/* Pause with one buffer held downstream, one pending in the ring,
		 * and (for the four-slot case) one queued for delivery. */
		p.buffers[0].flags |= BUFFER_FLAG_OUTSTANDING;
		camera_complete_slot(&p, 1, false);
		if (n == 4)
			spa_list_append(&p.queue, &p.buffers[2].link);
		assert(g9209_reset_queue(&p, [&](uint32_t i) {
			assert(i != 0 && !(returned & (1u << i)));
			assert(p.buffers[i].flags & BUFFER_FLAG_OUTSTANDING);
			returned |= 1u << i;
			return 0;
		}) == 0);
		assert(returned == (1u << n) - 2 && spa_list_is_empty(&p.queue));
		assert(camera_next_slot(&p, &id) == -EAGAIN);
		std::printf("SPA %u-buffer bursts: %u published, %u errors recycled, pause preserved client slot\n",
			    n, published, dropped);
	}
}

int main(int argc, char **argv)
{
	assert(argc == 2 || argc == 3);
	check_completions();
	auto so = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!so)
		std::fprintf(stderr, "%s\n", dlerror());
	assert(so);
	using Enum = int (*)(const spa_handle_factory **, uint32_t *);
	auto enumerate = reinterpret_cast<Enum>(dlsym(so, "spa_handle_factory_enum"));
	assert(enumerate);
	uint32_t index = 0;
	const spa_handle_factory *factory = nullptr;
	for (auto name : { SPA_NAME_API_LIBCAMERA_ENUM_MANAGER, SPA_NAME_API_LIBCAMERA_DEVICE,
			   SPA_NAME_API_LIBCAMERA_SOURCE }) {
		assert(enumerate(&factory, &index) == 1 && !std::strcmp(factory->name, name));
	}
	assert(enumerate(&factory, &index) == 0 && dlclose(so) == 0);
	assert(g9209_model("s5k4e6") && g9209_model("s5k2p2") && !g9209_model("uvcvideo"));
	assert(libcamera_orientation_to_spa_transform_value(orientationFromRotation(90)) ==
	       SPA_META_TRANSFORMATION_270);
	assert(libcamera_orientation_to_spa_transform_value(orientationFromRotation(270)) ==
	       SPA_META_TRANSFORMATION_90);
	const std::array<std::pair<PixelFormat, uint32_t>, 6> layouts = {{
		{ formats::BGR888, SPA_VIDEO_FORMAT_RGB }, { formats::RGB888, SPA_VIDEO_FORMAT_BGR },
		{ formats::XBGR8888, SPA_VIDEO_FORMAT_RGBx }, { formats::XRGB8888, SPA_VIDEO_FORMAT_BGRx },
		{ formats::ABGR8888, SPA_VIDEO_FORMAT_RGBA }, { formats::ARGB8888, SPA_VIDEO_FORMAT_BGRA },
	}};
	unsigned int layoutIndex = 0;
	if (argc == 3) {
		FILE *output = std::fopen((std::string(argv[2]) + "/transforms").c_str(), "wx");
		assert(output);
		for (int rotation : { 90, 270 })
			std::fprintf(output, "%u\n",
				     libcamera_orientation_to_spa_transform_value(orientationFromRotation(rotation)));
		assert(std::fclose(output) == 0);
	}
	for (const auto &[pix, fmt] : layouts) {
		assert(video_format_to_info(pix)->format == fmt);
		struct port p(nullptr);
		p.current_format.emplace();
		auto &info = *p.current_format;
		info.media_type = SPA_MEDIA_TYPE_video;
		info.media_subtype = SPA_MEDIA_SUBTYPE_raw;
		info.info.raw.format = static_cast<spa_video_format>(fmt);
		info.info.raw.size = SPA_RECTANGLE(1920, 1080);
		info.info.raw.framerate = SPA_FRACTION(30, 1);
		StreamConfiguration cfg;
		cfg.pixelFormat = pix;
		cfg.size = Size(1920, 1080);
		cfg.colorSpace = ColorSpace::Srgb;
		assert(g9209_layout(cfg, pix, info.info.raw.size));
		cfg.size.width -= 4;
		assert(!g9209_layout(cfg, pix, info.info.raw.size));
		cfg.size.width += 4;
		cfg.colorSpace = ColorSpace::Raw;
		assert(!g9209_layout(cfg, pix, info.info.raw.size));
		for (bool srgb : { false, true }) {
			p.g9209_srgb = srgb;
			alignas(8) uint8_t buf[1024];
			spa_pod_builder builder = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
			spa_pod *param = nullptr;
			assert(port_get_format(nullptr, &p, 0, nullptr, &param, &builder) == 1 && param);
			spa_video_info_raw raw{};
			assert(spa_format_video_raw_parse(param, &raw) >= 0);
			assert(raw.size.width == 1920 && raw.size.height == 1080 && raw.format == fmt);
			assert(raw.framerate.num == 30 && raw.framerate.denom == 1);
			assert(g9209_compatible(raw));
			assert((raw.color_range == SPA_VIDEO_COLOR_RANGE_0_255) == srgb);
			assert((raw.color_matrix == SPA_VIDEO_COLOR_MATRIX_RGB) == srgb);
			assert((raw.transfer_function == SPA_VIDEO_TRANSFER_SRGB) == srgb);
			assert((raw.color_primaries == SPA_VIDEO_COLOR_PRIMARIES_BT709) == srgb);
			if (srgb && argc == 3) {
				/* Supply a real ARM64 Format POD matching the 6x4 chart. */
				info.info.raw.size = SPA_RECTANGLE(192, 128);
				spa_pod_builder_init(&builder, buf, sizeof(buf));
				assert(port_get_format(nullptr, &p, 0, nullptr, &param, &builder) == 1 && param);
				std::string path = std::string(argv[2]) + "/format-" +
						   std::to_string(layoutIndex++) + ".pod";
				FILE *out = std::fopen(path.c_str(), "wbx");
				assert(out && std::fwrite(param, 1, SPA_POD_SIZE(param), out) == SPA_POD_SIZE(param));
				assert(std::fclose(out) == 0);
			}
			raw.color_range = SPA_VIDEO_COLOR_RANGE_16_235;
			assert(!g9209_compatible(raw));
			raw.color_range = SPA_VIDEO_COLOR_RANGE_0_255;
			raw.transfer_function = SPA_VIDEO_TRANSFER_BT709;
			assert(!g9209_compatible(raw));
		}
	}
	SharedFD fd(memfd_create("spa-stats", MFD_CLOEXEC));
	assert(fd.isValid() && ftruncate(fd.get(), 4096) == 0);
	FrameBuffer frame({ { fd, 0, 4096 } });
	auto &meta = const_cast<FrameMetadata &>(frame.metadata());
	meta.status = FrameMetadata::FrameSuccess;
	meta.planes()[0].bytesused = 4096;
	meta.timestamp = 1000;
	assert(g9209_complete(meta, 4096));
	meta.status = FrameMetadata::FrameError;
	assert(!g9209_complete(meta, 4096));
	meta.status = FrameMetadata::FrameSuccess;
	meta.planes()[0].bytesused = 4095;
	assert(!g9209_complete(meta, 4096));
	std::puts("SPA ARM64: three plugin factories, six formats, full-range sRGB, rotation, layout and error checks passed");
}
