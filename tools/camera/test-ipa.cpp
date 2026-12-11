// SPDX-License-Identifier: LGPL-2.1-or-later
/* Exercise the built software IPA, debayer, statistics and tuning files using memfd. */
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/v4l2-controls.h>

#include <libcamera/base/shared_fd.h>
#include <libcamera/camera.h>
#include <libcamera/control_ids.h>
#include <libcamera/controls.h>
#include <libcamera/formats.h>
#include <libcamera/framebuffer.h>
#include <libcamera/ipa/soft_ipa_interface.h>
#include <libcamera/ipa/soft_ipa_proxy.h>
#include <libcamera/stream.h>

#include "libcamera/internal/ipa_module.h"
#include "debayer_cpu.h"
#include "colour_metadata.h"
#include "g9209_timing.h"
#include "ppm_writer.h"

#ifdef NDEBUG
#error These tests require assertions
#endif

using namespace libcamera;
static std::string ipaPath;
static std::string scriptDir;
static unsigned completed[2];

/* Only replace the object providing camera->controls(). Use the unmodified
 * cam YAML parser and this run's signed IPA control map, without a device.
 */
namespace libcamera {
struct ScriptCamera {
	explicit ScriptCamera(const ControlInfoMap &map) : map_(map) {}
	const ControlInfoMap &controls() const { return map_; }
	const ControlInfoMap &map_;
};
} /* namespace libcamera */
#define Camera ScriptCamera
#include "capture_script.cpp"
#undef Camera

struct Memory {
	explicit Memory(unsigned int len)
		: fd(memfd_create("test-isp", MFD_CLOEXEC)), size(len)
	{
		assert(fd.isValid() && ftruncate(fd.get(), len) == 0);
		ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
		assert(ptr != MAP_FAILED);
	}
	~Memory() { munmap(ptr, size); }
	SharedFD fd;
	unsigned int size;
	void *ptr;
};

static void exercise(const std::string &directory, const std::string &model, PixelFormat format,
		     Size inputSize = { 132, 96 }, Size outputSize = { 128, 96 },
		     std::string chart = {}, int black = 64, bool threaded = false, int timingTest = 0,
		     bool frontMatrix = false, bool rejectTuning = false)
{
	constexpr auto direction = ControlId::Direction::In;
	Control<int32_t> exp(V4L2_CID_EXPOSURE, "Exposure", "v4l2", direction);
	Control<int32_t> gain(V4L2_CID_ANALOGUE_GAIN, "Gain", "v4l2", direction);
	Control<int32_t> focus(V4L2_CID_FOCUS_ABSOLUTE, "Focus", "v4l2", direction);
	const bool rear = model == "s5k2p2";
	const bool full = inputSize.width == (rear ? 5328U : 2608U) || timingTest == 2;
	const Size rawMode = rear ? (full ? Size(5328, 3000) : Size(2664, 1500))
				  : (full ? Size(2608, 1960) : Size(1304, 980));
	const int hts = rear ? 5880 : full ? 2920 : 5650;
	const int vts = rear ? (full ? 3168 : 3172) : full ? 2040 : 1060;
	const int64_t rate = rear ? 560000000 : 180000000;
	const int maxLines = vts - 8;
	Control<int64_t> pixel(V4L2_CID_PIXEL_RATE, "Rate", "v4l2", direction);
	Control<int32_t> hblank(V4L2_CID_HBLANK, "HBlank", "v4l2", direction);
	Control<int32_t> vblank(V4L2_CID_VBLANK, "VBlank", "v4l2", direction);
	ControlIdMap ids = { { exp.id(), &exp }, { gain.id(), &gain }, { pixel.id(), &pixel },
			     { hblank.id(), &hblank }, { vblank.id(), &vblank } };
	ControlInfoMap::Map map;
	map.emplace(&pixel, ControlInfo(rate, rate, rate));
	map.emplace(&hblank, ControlInfo(0, 65535, 0));
	map.emplace(&vblank, ControlInfo(0, 65535, 0));
	map.emplace(&exp, ControlInfo(4, maxLines, 256));
	map.emplace(&gain, ControlInfo(32, 512, 32));
	if (rear) {
		ids[focus.id()] = &focus;
		map.emplace(&focus, ControlInfo(0, 511, 0));
	}
	ControlInfoMap sensor(std::move(map), ids);
	ControlInfoMap ipaControls;
	Thread worker;
	auto stats = std::make_unique<SwStatsCpu>();
	SwStatsCpu *statsSource = stats.get();
	stats->enableFocusStats(rear);
	DebayerCpu cpu(std::move(stats));
	StreamConfiguration input, output;
	input.pixelFormat = formats::SGRBG10;
	input.size = inputSize;
	input.stride = inputSize.width * 2;
	input.frameSize = input.stride * inputSize.height;
	output.pixelFormat = format;
	output.size = outputSize;
	std::tie(output.stride, output.frameSize) = cpu.strideAndFrameSize(format, output.size);
	assert(cpu.configure(input, { std::ref(output) }) == 0);
	Memory shared(sizeof(DebayerParams));
	DebayerParams *params = static_cast<DebayerParams *>(shared.ptr);
	/* Go through the same generated proxy as the signed in-process pipeline.
	 * Directly calling ipaCreate() would hide asynchronous frame ordering bugs.
	 */
	IPAModule module(ipaPath);
	assert(module.isValid());
	auto ipa = std::make_unique<ipa::soft::IPAProxySoft>(&module, false);
	assert(ipa->isValid());
	const int init = ipa->init({ directory + "/" + model + ".yaml", model },
				   cpu.getStatsFD(), shared.fd, sensor, &ipaControls);
	if (rejectTuning) {
		assert(init == -EINVAL);
		std::puts("Rejected invalid colour tuning");
		return;
	}
	assert(init == 0);
	assert((ipaControls.count(&controls::AfMode) > 0) == rear);
	assert((ipaControls.count(&controls::AfState) > 0) == rear);
	assert((ipaControls.count(&controls::FocusFoM) > 0) == rear);
	assert(ipaControls.count(&controls::AwbEnable) && ipaControls.count(&controls::ColourGains));
	assert(ipaControls.count(&controls::AeEnable) && ipaControls.count(&controls::ExposureValue));
	assert(ipaControls.count(&controls::ExposureTime) && ipaControls.count(&controls::AnalogueGain));
	assert(ipaControls.count(&controls::AeFlickerPeriod));
	assert(ipaControls.at(&controls::AeFlickerMode).values().size() == 2);
	G9209Timing timing;
	ControlList clocks(sensor);
	clocks.set(pixel, rate);
	clocks.set(hblank, hts - int(rawMode.width));
	clocks.set(vblank, vts - int(rawMode.height));
	assert(!timing.configure({ rawMode.width, rawMode.height + 1 }, clocks, sensor));
	assert(timing.configure(rawMode, clocks, sensor));
	assert(ipa->configure({ sensor, timing.lineUs() }) == 0);
	assert(ipa->start() == 0);
	assert(params->colour.enabled && params->colour.separateLuts == (!rear && !frontMatrix));
	ControlList initial(controls::controls);
	setRaw10Metadata(*params, initial);
	assert(initial.get(controls::AfState).has_value() == rear);
	if (rear) {
		assert(initial.get(controls::AfMode) == controls::AfModeContinuous);
		assert(initial.get(controls::AfState) == controls::AfStateScanning);
	}
	assert(params->colour.black == black && params->colour.curve[black] == 0);
	assert(params->colour.curve[black + 1] == 3 && params->colour.curve[black + 2] == 7);
	assert(params->red[16] == 0 && params->blue[16] == 0 && params->green[59] > 100);
	Memory src(input.frameSize), dst(output.frameSize);
	FrameBuffer in({ { src.fd, 0, src.size } }), out({ { dst.fd, 0, dst.size } });
	/* Emulate a successful DQBUF. A newly constructed FrameBuffer has
	 * no capture metadata until a producer supplies it. */
	FrameMetadata &inputMeta = const_cast<FrameMetadata &>(in.metadata());
	inputMeta.status = FrameMetadata::FrameSuccess;
	inputMeta.timestamp = 13579000000ULL;
	inputMeta.sequence = 47;
	inputMeta.planes()[0].bytesused = input.frameSize;
	/* Tests run serially and join the worker before starting the next mode. */
	cpu.outputBufferReady.connect(&completed[rear], [rear, size = output.frameSize](FrameBuffer *buf) {
		const auto &m = buf->metadata();
		assert(m.status == FrameMetadata::FrameSuccess);
		assert(m.timestamp == 13579000000ULL && m.sequence == 47);
		assert(m.planes().size() == 1 && m.planes()[0].bytesused == size);
		++completed[rear];
	});
	ControlList applied(sensor);
	applied.set(exp, 256);
	applied.set(gain, 32);
	int nextExposure = 0, nextGain = 0, position = 0;
	unsigned int changes = 0, updates = 0;
	ipa->setSensorControls.connect(&updates, [&](const ControlList &c) {
		++updates;
		nextExposure = c.get(exp.id()).get<int32_t>();
		nextGain = c.get(gain.id()).get<int32_t>();
		assert(nextExposure >= 4 && nextExposure <= maxLines && nextGain >= 32 && nextGain <= 512);
		if (c.contains(focus.id())) {
			assert(rear);
			position = c.get(focus.id()).get<int32_t>();
			assert(position >= 0 && position <= 511);
			++changes;
		}
	});
	const unsigned int cpp = format == formats::RGB888 || format == formats::BGR888 ? 3 : 4;
	const bool swapped = format == formats::BGR888 || format == formats::XBGR8888 ||
			     format == formats::ABGR8888;
	if (timingTest) {
		auto camera = std::make_shared<ScriptCamera>(ipaControls);
		CaptureScript manual(camera, scriptDir + "/manual.yaml");
		CaptureScript mains(camera, scriptDir + "/mains.yaml");
		assert(manual.valid() && mains.valid());
		const auto &locked = manual.frameControls(0);
		assert(locked.get(controls::AeEnable) == false && locked.get(controls::AwbEnable) == false);
		assert(locked.get(controls::ExposureTime) == 10000 && locked.get(controls::AnalogueGain) == 2.02f);
		const auto wb = locked.get(controls::ColourGains);
		assert(wb && (*wb)[0] == 1.6f && (*wb)[1] == 2.0f);
		assert(mains.frameControls(0).get(controls::AeFlickerMode) == controls::FlickerManual);
		assert(mains.frameControls(0).get(controls::AeFlickerPeriod) == 8333);
		assert(mains.frameControls(0).get(controls::ExposureValue) == -0.5f);
		assert(manual.frameControls(1).empty() && mains.frameControls(1).empty());
		const double line = double(hts) * 1e6 / rate;
		const uint64_t period = std::llround(line * vts * 1000);
		const uint64_t base = 42000000000ULL;
		const int duration = rear ? (full ? 33264 : 33306) : (full ? 33093 : 33272);
		assert(std::abs(line - timing.lineUs()) < 1e-8);
		assert(int((period + 500) / 1000) == duration);
		ControlList metadata(controls::controls);
		if (rear)
			applied.set(focus, 72);
		assert(!timing.reset(ControlList(sensor)) && timing.reset(applied));
		ControlList changed(sensor);
		changed.set(exp, 512);
		changed.set(gain, 48);
		timing.record(base + period / 2, changed);
		assert(timing.capture(0, base + period, metadata));
		assert(metadata.get(controls::ExposureTime) == std::lround(256 * line));
		assert(metadata.get(controls::AnalogueGain) == 1.0f);
		assert(metadata.get(controls::FrameDuration) == duration);
		assert(timing.capture(1, base + period * 7, metadata));
		assert(metadata.get(controls::ExposureTime) == std::lround(512 * line));
		assert(metadata.get(controls::AnalogueGain) == 1.5f);
		auto fresh = timing.take(1);
		assert(fresh && fresh->get(exp) == 512 && (!rear || fresh->get(focus) == 72));
		assert(!timing.take(1) && timing.take(0)->get(exp) == 256);
		assert(timing.capture(2, base + period * 8, metadata));
		assert(timing.capture(2 + kSwIspHistory, base + period * 9, metadata));
		assert(!timing.take(2) && timing.take(2 + kSwIspHistory));
		timing.record(base + period * 10, ControlList(sensor));
		assert(!timing.capture(3, base + period * 13, metadata));
		assert(timing.reset(applied) && !timing.take(0));

		auto raw = static_cast<uint16_t *>(src.ptr);
		std::fill(raw, raw + src.size / 2, uint16_t{ 236 });
		unsigned frame = 0;
		auto process = [&](const ControlList &state) {
			ipa->computeParams(frame);
			cpu.process(frame, &in, &out, *params);
			ipa->processStats(frame++, 0, state);
			assert(updates == frame);
		};
		ControlList fixed(controls::controls), medium(controls::controls), reset(controls::controls);
		fixed.set(controls::AeEnable, false);
		fixed.set(controls::AwbEnable, false);
		fixed.set(controls::ExposureTime, 10000);
		fixed.set(controls::AnalogueGain, 2.02f);
		if (rear)
			fixed.set(controls::AfMode, controls::AfModeManual);
		medium.set(controls::ExposureTime, 1);
		medium.set(controls::AnalogueGain, 20.0f);
		reset.set(controls::AeEnable, true);
		reset.set(controls::ExposureTime, 0);
		reset.set(controls::AnalogueGain, 0.0f);
		/* A scalar-only desktop bridge may provide a malformed colour pair. */
		ControlList scalar(controls::controls);
		scalar.set(controls::ColourGains.id(), 2.5f);
		ipa->queueRequest(0, fixed);
		ipa->queueRequest(1, scalar);
		ipa->queueRequest(2, medium);
		ipa->queueRequest(3, reset);
		for (int i = 0; i < 2; ++i) {
			process(applied);
			assert(nextExposure == std::lround(10000 / line) && nextGain == 65);
			assert(params->colour.redGain == 1 && params->colour.blueGain == 1);
		}
		process(applied);
		assert(nextExposure == 4 && nextGain == 512);
		process(applied);
		assert(nextExposure == 256 && nextGain == 32);
		ControlList priority(controls::controls);
		if (!rear && full) {
			CaptureScript desktop(camera, scriptDir + "/front-1080.yaml");
			assert(desktop.valid() && desktop.frameControls(1).empty());
			priority = desktop.frameControls(0);
			assert(priority.get(controls::ExposureTime) == 32964 && maxLines == 2032);
		} else {
			priority.set(controls::ExposureTime, 33333);
		}
		ipa->queueRequest(frame, priority);
		process(applied);
		assert(nextExposure == maxLines && nextGain == 32);
		if (!rear && full)
			std::puts("cam YAML front 1080p shutter 32964 us reached 2032 sensor lines");
		priority.set(controls::AeEnable, true);
		priority.set(controls::ExposureTime, 0);
		priority.set(controls::AnalogueGain, 2.0f);
		ipa->queueRequest(frame, priority);
		process(applied);
		assert(nextExposure == 128 && nextGain == 64);
		ipa->queueRequest(frame, reset);
		process(applied);
		assert(nextExposure == 256 && nextGain == 32);

		/* Simulate rolling-shutter integration of a sinusoidal light.
		 * The input has a mean grey of 18% at 15 ms and unity gain.
		 * No hardware or measurements of ambient light are involved.
		 */
		for (int mains : { 50, 60 }) {
			int us = mains == 50 ? 10000 : 8333;
			double cycle = 500000.0 / mains;
			double ripple[2] = {};
			for (int enabled = 0; enabled <= 1; ++enabled) {
				ControlList setting(controls::controls);
				setting.set(controls::AeFlickerMode, enabled ? controls::FlickerManual : controls::FlickerOff);
				setting.set(controls::AeFlickerPeriod, us);
				ipa->queueRequest(frame, setting);
				assert(timing.reset(applied));
				uint64_t sof = base;
				int low = 1023, high = 0;
				for (int i = 0; i < 64; ++i) {
					if (i)
						ipa->queueRequest(frame, ControlList(controls::controls));
					ControlList meta(controls::controls);
					assert(timing.capture(frame, sof, meta));
					auto state = timing.take(frame);
					assert(state);
					double shutter = line * state->get(exp).value();
					double amp = state->get(gain).value() / 32.0;
					assert(meta.get(controls::ExposureTime) == std::lround(shutter));
					assert(meta.get(controls::AnalogueGain) == amp);
					double x = M_PI * shutter / cycle;
					double wave = 0.7 * std::sin(x) / x;
					for (int y = 0; y < 96; ++y) {
						double t = sof / 1000.0 + (y + 0.5) * line * rawMode.height / 96;
						double luma = 1 + wave * std::sin(2 * M_PI * t / cycle);
						int value = std::min(1023L, std::lround(64 + 173 * luma * shutter * amp / 15000));
						std::fill(raw + y * 132, raw + (y + 1) * 132, uint16_t(value));
						if (i >= 52) {
							low = std::min(low, value);
							high = std::max(high, value);
						}
					}
					process(*state);
					setRaw10Metadata(*params, meta);
					assert(meta.get(controls::AeFlickerPeriod) == us);
					assert(meta.get(controls::AeFlickerMode) == enabled);
					changed.set(exp, nextExposure);
					changed.set(gain, nextGain);
					timing.record(sof + period + period / 4, changed);
					sof += period * (full ? 3 : i == 32 ? 6 : 1);
					if (enabled && i >= 52)
						assert(std::abs(shutter - us) <= line / 2 + 0.01);
				}
				ripple[enabled] = high - low;
				if (enabled)
					assert(low >= 224 && high <= 249);
			}
			std::printf("%s %ux%u %d Hz, period %d us, exposure %d lines, gain %d/32, simulated RAW span %.0f -> %.0f\n",
				    model.c_str(), rawMode.width, rawMode.height, mains, duration,
				    nextExposure, nextGain, ripple[0], ripple[1]);
			assert(ripple[0] > 12 && ripple[1] <= 4);
		}

		ipa->stop();
		assert(ipa->start() == 0);
		assert(!params->colour.periodUs && !params->colour.flickerMode);
		assert(params->colour.ae && params->colour.awb);
		ipa->stop();
		std::printf("%s %ux%u controls, delayed writes, dropped frames and %u exposure frames passed\n",
			    model.c_str(), rawMode.width, rawMode.height, frame);
		return;
	}
	if (threaded) {
		/* Hold the caller's event loop while the worker processes a burst.
		 * Alternate white points so reusing the most recent page is visible.
		 */
		assert(format == formats::BGR888);
		constexpr unsigned burst = 4;
		Object receiver;
		Thread *owner = Thread::current();
		std::array<std::unique_ptr<Memory>, burst> images;
		std::array<std::unique_ptr<FrameBuffer>, burst> outputs;
		for (unsigned i = 0; i < burst; ++i) {
			images[i] = std::make_unique<Memory>(output.frameSize);
			std::vector<FrameBuffer::Plane> planes{ { images[i]->fd, 0, images[i]->size } };
			outputs[i] = std::make_unique<FrameBuffer>(planes);
		}
		auto raw = static_cast<uint16_t *>(src.ptr);
		std::fill(raw, raw + src.size / 2, 220);
		unsigned statsCount = 0, done = 0, returned = 0, scored = 0;
		cpu.focusReady.connect(&receiver, [&](FrameBuffer *buffer, int32_t score) {
			assert(rear && Thread::current() == owner && statsCount == scored + 1);
			assert(scored < burst && buffer == outputs[scored].get() && !score);
			++scored;
		});
		statsSource->statsReady.connect(&receiver, [&](uint32_t f, uint32_t id) {
			assert(Thread::current() == owner && f == statsCount && !id);
			ipa->processStats(f, id, applied);
			++statsCount;
		});
		cpu.outputBufferReady.connect(&receiver, [&](FrameBuffer *buffer) {
			assert(Thread::current() == owner && statsCount == done + 1);
			assert(scored == (rear ? done + 1 : 0));
			assert(done < burst && buffer == outputs[done].get());
			auto p = static_cast<uint8_t *>(images[done]->ptr) + 48 * output.stride + 64 * 3;
			assert(done % 2 ? p[2] > p[0] + 20 : p[0] > p[2] + 20);
			++done;
		});
		cpu.inputBufferReady.connect(&receiver, [&](FrameBuffer *buffer) {
			assert(Thread::current() == owner && buffer == &in && done == returned + 1);
			++returned;
		});
		cpu.moveToThread(&worker);
		for (int cycle = 0; cycle < 4; ++cycle) {
			if (cycle)
				assert(ipa->start() == 0);
			/* A restarted stream must not inherit manual controls. */
			assert(params->colour.awb && params->colour.ae && !params->colour.ev);
			assert(params->colour.redGain == 1 && params->colour.blueGain == 1);
			if (rear)
				assert(params->afMode == controls::AfModeContinuous);
			worker.start();
			statsCount = done = returned = scored = 0;
			for (unsigned i = 0; i < burst; ++i) {
				ControlList request(controls::controls);
				request.set(controls::AwbEnable, false);
				request.set(controls::AeEnable, false);
				request.set(controls::ExposureValue, 1.0f);
				request.set(controls::ColourGains, { i % 2 ? 1.0f : 2.0f, i % 2 ? 2.0f : 1.0f });
				if (rear)
					request.set(controls::AfMode, controls::AfModeManual);
				ipa->queueRequest(i, request);
				ipa->computeParams(i);
				assert(!params->colour.awb && params->colour.redGain == (i % 2 ? 1 : 2));
				assert(!rear || params->afState == controls::AfStateIdle);
				cpu.invokeMethod(&DebayerCpu::process, ConnectionTypeQueued,
						 i, &in, outputs[i].get(), *params);
			}
			cpu.invokeMethod(&DebayerCpu::drain, ConnectionTypeBlocking);
			worker.exit();
			worker.wait();
			assert(!done && !returned && !statsCount);
			owner->dispatchMessages(Message::Type::InvokeMessage);
			assert(done == burst && returned == burst && statsCount == burst);
			assert(updates == (cycle + 1) * burst && !changes);
			ipa->stop();
		}
		std::printf("%s IPA proxy and worker: 4 restarts x 4 alternating WB requests passed\n",
			    model.c_str());
		return;
	}
	if (black != 64) {
		/* A non-multiple of four catches an accidental 8-bit pedestal. */
		auto raw = static_cast<uint16_t *>(src.ptr);
		for (int frame = 0; frame <= 4; ++frame) {
			for (unsigned y = 0; y < input.size.height; ++y)
				for (unsigned x = 0; x < input.size.width; ++x) {
					bool red = (x & 1U) != 0;
					int value = !(y & 1) && red ? 80 : (y & 1) && !red ? 120 : 160;
					raw[y * input.size.width + x] = black + (frame < 4 ? frame - 1 : value);
				}
			ipa->queueRequest(frame, ControlList(controls::controls));
			ipa->computeParams(frame);
			cpu.process(frame, &in, &out, *params);
			auto pixel = static_cast<uint8_t *>(dst.ptr) + 48 * output.stride + 64 * cpp;
			if (frame < 4) {
				const int expected[] = { 0, 0, 3, 7 };
				for (int i = 0; i < 3; ++i)
					assert(std::abs(pixel[i] - expected[frame]) <= 1);
			}
			ipa->processStats(frame, 0, applied);
		}
		ipa->queueRequest(5, ControlList(controls::controls));
		ipa->computeParams(5);
		ControlList metadata(controls::controls);
		setRaw10Metadata(*params, metadata);
		auto levels = metadata.get(controls::SensorBlackLevels).value();
		assert(std::all_of(levels.begin(), levels.end(), [black](int v) { return v == black * 64; }));
		auto gains = metadata.get(controls::ColourGains).value();
		assert(std::abs(gains[0] - 2.0) < 1e-5 && std::abs(gains[1] - 4.0 / 3) < 1e-5);
		assert(updates == 5);
		std::printf("%s RAW10 pedestal %d, shadow ramp, AWB and metadata passed\n",
			    model.c_str(), black);
		ipa->stop();
		return;
	}
	if (!chart.empty()) {
		assert(format == formats::BGR888);
		FILE *fixture = std::fopen((chart + ".raw").c_str(), "rb");
		assert(fixture);
		std::array<float, 2> white{};
		assert(std::fread(white.data(), sizeof(float), 2, fixture) == 2);
		assert(std::fread(src.ptr, 1, src.size, fixture) == src.size);
		assert(std::fgetc(fixture) == EOF && std::fclose(fixture) == 0);
		ControlList request(controls::controls);
		request.set(controls::AwbEnable, false);
		request.set(controls::ColourGains, { white[0], white[1] });
		request.set(controls::AeEnable, false);
		ipa->queueRequest(0, request);
		ipa->computeParams(0);
		ControlList metadata(controls::controls);
		setRaw10Metadata(*params, metadata);
		assert(!metadata.get(controls::AwbEnable).value() && !metadata.get(controls::AeEnable).value());
		auto levels = metadata.get(controls::SensorBlackLevels).value();
		assert(std::all_of(levels.begin(), levels.end(), [](int value) { return value == 4096; }));
		auto gains = metadata.get(controls::ColourGains).value();
		assert(gains[0] == white[0] && gains[1] == white[1]);
		auto matrix = metadata.get(controls::ColourCorrectionMatrix).value();
		for (unsigned i = 0; i < 9; i += 3) {
			assert(std::abs(matrix[i] + matrix[i + 1] + matrix[i + 2] - 1.0) < 0.002);
			assert((rear || frontMatrix) ? matrix[i + i / 3] > 1 : matrix[i + i / 3] == 1);
		}
		if (frontMatrix) {
			std::printf("FRONT_CCM");
			for (float value : matrix)
				std::printf(" %.8f", value);
			std::puts("");
		}
		cpu.process(0, &in, &out, *params);
		ipa->processStats(0, 0, applied);
		assert(updates == 1);
		assert(PPMWriter::write((chart + ".ppm").c_str(), output,
					{ static_cast<uint8_t *>(dst.ptr), dst.size }) == 0);
		ipa->stop();
		return;
	}
	if (inputSize.width != 132) {
		assert(cpp == 4 && outputSize.width % 4 == 0 && outputSize.height % 4 == 0);
		auto raw = static_cast<uint16_t *>(src.ptr);
		std::fill(raw, raw + input.frameSize / 2, uint16_t{ 236 });
		std::memset(dst.ptr, 0xa5, dst.size);
		ipa->queueRequest(0, ControlList(controls::controls));
		cpu.process(0, &in, &out, *params);
		void *mem = mmap(nullptr, sizeof(SwIspStats), PROT_READ, MAP_SHARED,
				 cpu.getStatsFD().get(), 0);
		assert(mem != MAP_FAILED);
		auto stats = static_cast<const SwIspStats *>(mem);
		unsigned expected = outputSize.width / 4 * (outputSize.height / 4);
		std::printf("%s %ux%u -> %ux%u %s samples %u/%u focus %u\n", model.c_str(),
			    inputSize.width, inputSize.height, outputSize.width, outputSize.height,
			    format.toString().c_str(), stats->awbCount, expected, stats->focusSamples);
		assert(stats->awbCount == expected && (stats->focusSamples > 0) == rear);
		assert(stats->awbR == 236ULL * expected && stats->awbG == stats->awbR &&
		       stats->awbB == stats->awbR);
		munmap(mem, sizeof(SwIspStats));
		for (unsigned y = 0; y < outputSize.height; ++y) {
			auto pixel = static_cast<uint8_t *>(dst.ptr) + y * output.stride;
			for (unsigned x = 0; x < outputSize.width; ++x, pixel += cpp)
				assert(std::abs(pixel[0] - 118) <= 2 && pixel[0] == pixel[1] &&
				       pixel[1] == pixel[2] && pixel[3] == 255);
		}
		ipa->processStats(0, 0, applied);
		assert(updates == 1);
		ipa->stop();
		return;
	}
	for (unsigned int frame = 0; frame < 5; ++frame) {
		auto raw = static_cast<uint16_t *>(src.ptr);
		for (unsigned y = 0; y < 96; ++y)
			for (unsigned x = 0; x < 132; ++x) {
				unsigned level = frame == 0 ? 236 : frame == 4 ? 64 : 1023;
				if (frame == 1 || frame == 2) {
					bool redColumn = (x & 1U) != 0;
					level = !(y & 1) && redColumn ? 464 :
						((y & 1) && !redColumn ? 164 : 264);
				}
				raw[y * 132 + x] = level;
			}
		std::memset(dst.ptr, 0xa5, dst.size);
		ipa->queueRequest(frame, ControlList(controls::controls));
		if (frame)
			ipa->computeParams(frame);
		cpu.process(frame, &in, &out, *params);
		auto pixel = static_cast<uint8_t *>(dst.ptr) + 48 * output.stride + 64 * cpp;
		int r = pixel[swapped ? 0 : 2], g = pixel[1], b = pixel[swapped ? 2 : 0];
		std::printf("%s %s frame %u RGB %d %d %d\n", model.c_str(), format.toString().c_str(),
			    frame, r, g, b);
		assert(cpp == 3 || pixel[3] == 255);
		if (frame == 0)
			assert(std::abs(r - 118) <= 2 && std::abs(g - 118) <= 2 && std::abs(b - 118) <= 2);
		if (frame == 1)
			assert(r > g && g > b);
		if (frame == 3)
			assert(r == 255 && g == 255 && b == 255);
		if (frame == 4)
			assert(!r && !g && !b);
		ipa->processStats(frame, 0, applied);
		if (frame == 0)
			assert(nextExposure == 256 && nextGain == 32);
		if (frame == 3)
			assert(nextExposure < 256);
		if (frame == 4)
			assert(nextExposure > 256);
	}
	assert(updates == 5 && !changes);

	/* Queue distinct white points before rendering the first of them. */
	ControlList first(controls::controls), second(controls::controls), automatic(controls::controls);
	first.set(controls::AwbEnable, false);
	first.set(controls::ColourGains, { 2.0f, 2.0f });
	second.set(controls::ColourGains, { 1.0f, 1.0f });
	automatic.set(controls::AwbEnable, true);
	ipa->queueRequest(5, first);
	ipa->queueRequest(6, second);
	ipa->queueRequest(7, automatic);
	auto raw = static_cast<uint16_t *>(src.ptr);
	for (unsigned y = 0; y < 96; ++y)
		for (unsigned x = 0; x < 132; ++x) {
			bool green = ((x ^ y) & 1U) == 0;
			raw[y * 132 + x] = green ? 240 : 152;
		}
	for (unsigned frame = 5; frame <= 7; ++frame) {
		ipa->computeParams(frame);
		cpu.process(frame, &in, &out, *params);
		auto pixel = static_cast<uint8_t *>(dst.ptr) + 48 * output.stride + 64 * cpp;
		int r = pixel[swapped ? 0 : 2], g = pixel[1], b = pixel[swapped ? 2 : 0];
		if (frame == 5)
			assert(std::abs(r - g) <= 2 && std::abs(b - g) <= 2);
		if (frame == 6)
			assert(g > r + 20 && g > b + 20);
		ipa->processStats(frame, 0, applied);
	}
	ipa->queueRequest(8, ControlList(controls::controls));
	ipa->computeParams(8);
	DebayerParams before = *params;
	/* A clipped colour patch must not move the estimated white point. */
	for (unsigned y = 0; y < 96; ++y)
		for (unsigned x = 0; x < 132; ++x)
			raw[y * 132 + x] = !(y & 1) && (x & 1) ? 1023 : 256;
	cpu.process(8, &in, &out, *params);
	ipa->processStats(8, 0, applied);
	ipa->queueRequest(9, ControlList(controls::controls));
	ipa->computeParams(9);
	assert(params->red == before.red && params->blue == before.blue &&
	       params->colour.matrix == before.colour.matrix);
	cpu.process(9, &in, &out, *params);
	ipa->processStats(9, 0, applied);
	assert(updates == 10);
	std::printf("%s %s exposure response, manual WB and highlight hold passed\n",
		    model.c_str(), format.toString().c_str());

	if (rear && (format == formats::RGB888 || format == formats::BGR888)) {
		/* Check both texture directions. Only green sites carry the pattern. */
		const bool horizontal = format == formats::BGR888;
		const int target = horizontal ? 336 : 272;
		int32_t best = 0, last = -1;
		unsigned scored = 0;
		cpu.focusReady.connect(&scored, [&](FrameBuffer *buffer, int32_t score) {
			assert(buffer == &out && score >= 0);
			best = std::max(best, score);
			last = score;
			++scored;
		});
		changes = 0;
		CaptureScript scan(std::make_shared<ScriptCamera>(ipaControls), scriptDir + "/rear-af.yaml");
		assert(scan.valid());
		for (unsigned frame = 10; frame < 120; ++frame) {
			double blur = (position - target) / 60.0;
			int amplitude = std::lround(60.0 / (1 + blur * blur));
			for (unsigned y = 0; y < 96; ++y)
				for (unsigned x = 0; x < 132; ++x)
					raw[y * 132 + x] = ((x ^ y) & 1) ? 256 :
						256 + (((horizontal ? y : x) & 2) ? amplitude : -amplitude);
			const ControlList &request = scan.frameControls(frame - 10);
			if (frame == 10) {
				assert(request.get(controls::AfMode) == controls::AfModeAuto);
				assert(request.get(controls::AfTrigger) == controls::AfTriggerStart);
			} else {
				assert(request.empty());
			}
			ipa->queueRequest(frame, request);
			ipa->computeParams(frame);
			ControlList metadata(controls::controls);
			setRaw10Metadata(*params, metadata);
			assert(metadata.get(controls::AfMode) == controls::AfModeAuto);
			if (frame == 10)
				assert(metadata.get(controls::AfState) == controls::AfStateScanning);
			if (frame == 119)
				assert(metadata.get(controls::AfState) == controls::AfStateFocused);
			cpu.process(frame, &in, &out, *params);
			std::printf("AF_SAMPLE %d %u %d %d %d\n", target, frame - 10,
				    *metadata.get(controls::AfState), last, position);
			applied.set(focus, position);
			ipa->processStats(frame, 0, applied);
			assert(nextExposure == 256 && nextGain == 32);
		}
		std::printf("AF %s stripes, target %d, result %d in %u commands at 256 lines and 1x gain\n",
			    horizontal ? "horizontal" : "vertical", target, position, changes);
		assert(updates == 120 && std::abs(position - target) <= 8 && changes >= 10 && changes <= 17);
		assert(scored == 110 && best > 100000 && best == last);
		cpu.focusReady.disconnect(&scored);
	}
	if (format == formats::RGB888) {
		unsigned int seq = updates;
		const unsigned int firstSeq = seq;
		using RGB = std::array<int, 3>;
		auto fill = [&](RGB chart, RGB field, unsigned int halfSize) {
			for (int y = 0; y < 96; ++y)
				for (int x = 0; x < 132; ++x) {
					bool redColumn = (x & 1) != 0;
					int phase = !(y & 1) && redColumn ? 0 :
						    (y & 1) && !redColumn ? 2 : 1;
					auto &sample = std::abs(x - 66) < int(halfSize) ? chart : field;
					raw[y * 132 + x] = sample[phase];
				}
		};
		auto render = [&]() {
			ipa->computeParams(seq);
			cpu.process(seq, &in, &out, *params);
			ipa->processStats(seq++, 0, applied);
			auto p = static_cast<uint8_t *>(dst.ptr) + 48 * output.stride + 64 * 3;
			return RGB{ p[2], p[1], p[0] };
		};
		auto frame = [&]() {
			ipa->queueRequest(seq, ControlList(controls::controls));
			return render();
		};
		ControlList hold(controls::controls), minus(controls::controls), plus(controls::controls);
		hold.set(controls::AeEnable, false);
		hold.set(controls::AwbEnable, false);
		hold.set(controls::ColourGains, { 1.0f, 1.0f });
		if (rear)
			hold.set(controls::AfMode, controls::AfModeManual);
		minus.set(controls::AeEnable, true);
		/* Release the fixed shutter and gain from the preceding lens scan. */
		minus.set(controls::ExposureTime, 0);
		minus.set(controls::AnalogueGain, 0.0f);
		minus.set(controls::ExposureValue, -1.0f);
		plus.set(controls::ExposureValue, 1.0f);
		ipa->queueRequest(seq, hold);
		ipa->queueRequest(seq + 1, minus);
		ipa->queueRequest(seq + 2, plus);
		fill({}, { 64, 64, 64 }, 0);
		render();
		assert(nextExposure == 256 && nextGain == 32);
		fill({}, { 236, 236, 236 }, 0);
		render();
		assert(nextExposure < 200 && nextGain == 32);
		render();
		assert(nextExposure > 330 && nextGain == 32);

		// The last request's controls must not affect frames already queued.
		ControlList neutral(controls::controls), contrast(controls::controls);
		neutral.set(controls::ExposureValue, 0.0f);
		neutral.set(controls::Contrast, 1.0f);
		contrast.set(controls::Contrast, 1.4f);
		ipa->queueRequest(seq, neutral);
		ipa->queueRequest(seq + 1, contrast);
		auto normal = render();
		auto darker = render();
		assert(std::abs(normal[1] - 118) <= 2 && darker[1] < normal[1] - 20);

		// Close the loop with a two-frame delay, including the analogue-gain range.
		ipa->queueRequest(seq, neutral);
		render();
		for (double light : { 0.68, 0.015, 7.8, 0.11 }) {
			std::array<int, 2> lines = { 256, 256 }, gains = { 32, 32 };
			int low = 255, high = 0;
			for (unsigned i = 0; i < 48; ++i) {
				int index = i % 2;
				applied.set(exp, lines[index]);
				applied.set(gain, gains[index]);
				int v = std::min(1023L, std::lround(64 + light * lines[index] * gains[index] / 32));
				fill({}, { v, v, v }, 0);
				int y = frame()[1];
				if (i >= 38) {
					low = std::min(y, low);
					high = std::max(y, high);
				}
				lines[index] = nextExposure;
				gains[index] = nextGain;
			}
			std::printf("%s AE light %.3f, grey %d..%d, exposure %d, gain %d/32\n",
				    model.c_str(), light, low, high, nextExposure, nextGain);
			assert(low >= 113 && high <= 122 && high - low <= 2);
			assert((light * maxLines < 0.18 * 959 * 0.955) == (nextGain > 32));
		}
		applied.set(exp, 256);
		applied.set(gain, 32);
		// A 6% bright patch should protect highlights. A single glint should not.
		fill({ 1023, 220, 150 }, { 160, 160, 160 }, 4);
		frame();
		assert(nextExposure < 256);
		fill({ 1023, 220, 150 }, { 160, 160, 160 }, 1);
		frame();
		assert(nextExposure > 256);
		ControlList autoWb(controls::controls);
		autoWb.set(controls::AwbEnable, true);
		ipa->queueRequest(seq, autoWb);
		render();
		for (RGB patch : { RGB{ 164, 242, 204 }, RGB{ 250, 242, 130 } }) {
			// Only the centre strip is neutral. The rest is a large red object.
			fill(patch, { 612, 240, 112 }, 12);
			RGB rgb{};
			for (int i = 0; i < 64; ++i)
				rgb = frame();
			std::printf("%s AWB simulated %s + red field, centre RGB %d %d %d\n",
				    model.c_str(), patch[0] == 164 ? "D65" : "A", rgb[0], rgb[1], rgb[2]);
			assert(std::abs(rgb[0] - rgb[1]) <= 4 && std::abs(rgb[2] - rgb[1]) <= 4);
			// The last neutral statistics first take effect at the following prepare().
			fill({}, { 524, 214, 114 }, 0);
			frame();
			DebayerParams locked = *params;
			for (RGB field : { RGB{ 524, 214, 114 }, RGB{ 112, 218, 528 },
					   RGB{ 108, 560, 120 }, RGB{ 69, 70, 67 } }) {
				fill({}, field, 0);
				for (int i = 0; i < 16; ++i)
					frame();
				assert(params->red == locked.red && params->blue == locked.blue &&
				       params->colour.matrix == locked.colour.matrix);
			}
		}
		if (rear) {
			// A queued cancel must not erase a trigger that precedes it.
			ControlList begin(controls::controls), end(controls::controls);
			begin.set(controls::AfMode, controls::AfModeAuto);
			begin.set(controls::AfTrigger, controls::AfTriggerStart);
			end.set(controls::AfTrigger, controls::AfTriggerCancel);
			fill({}, { 240, 240, 240 }, 0);
			changes = 0;
			ipa->queueRequest(seq, begin);
			for (unsigned i = 1; i < 6; ++i)
				ipa->queueRequest(seq + i, ControlList(controls::controls));
			ipa->queueRequest(seq + 6, end);
			for (unsigned i = 0; i < 7; ++i) {
				render();
				assert(params->afState == (i == 6 ? controls::AfStateIdle : controls::AfStateScanning));
			}
			for (unsigned i = 0; i < 10; ++i)
				frame();
			assert(changes == 1 && position == 0);
		}
		assert(seq == updates);
		// Let the worker finish three frames before the IPA handles any statistics.
		for (int value : { 64, 1023, 236 }) {
			fill({}, { value, value, value }, 0);
			ControlList req(controls::controls);
			req.set(controls::AwbEnable, false);
			req.set(controls::ColourGains, { 1.0f, 1.0f });
			ipa->queueRequest(seq, req);
			ipa->computeParams(seq);
			cpu.process(seq++, &in, &out, *params);
		}
		ipa->processStats(seq - 3, 0, applied);
		assert(nextExposure > 256);
		ipa->processStats(seq - 2, 0, applied);
		assert(nextExposure < 256);
		ipa->processStats(seq - 1, 0, applied);
		assert(nextExposure == 256 && seq == updates);
		std::printf("%s passed %u extra exposure, AWB and request-order frames\n",
			    model.c_str(), seq - firstSeq);
	}
	ipa->stop();
}

int main(int argc, char **argv)
{
	assert(argc == 4 || argc == 5);
	ipaPath = argv[--argc];
	scriptDir = argv[2];
	if (argc == 4 && std::string(argv[1]).find("--chart-") == 0) {
		const std::string mode(argv[1]);
		const bool reject = mode == "--chart-reject";
		assert(reject || mode == "--chart-front" || mode == "--chart-corrected");
		exercise(argv[2], reject ? argv[3] : "s5k4e6", formats::BGR888,
			 { 196, 128 }, { 192, 128 }, argv[3], 64, false, 0,
			 mode == "--chart-corrected", reject);
		assert(completed[0] == (reject ? 0U : 1U) && !completed[1]);
		return 0;
	}
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	std::puts("Testing signed in-process IPAProxySoft and per-frame parameter delivery");
	for (const char *model : { "s5k4e6", "s5k2p2" }) {
		for (int mode : { 1, 2 })
			exercise(argv[1], model, formats::BGR888, { 132, 96 }, { 128, 96 }, {}, 64, false, mode);
		exercise(argv[1], model, formats::BGR888, { 132, 96 }, { 128, 96 }, {}, 64, true);
		exercise(argv[2], model, formats::BGR888, { 132, 96 }, { 128, 96 }, {}, 67);
	}
	exercise(argv[1], "s5k4e6", formats::ABGR8888, { 2608, 1960 }, { 1920, 1080 });
	exercise(argv[1], "s5k2p2", formats::ABGR8888, { 2664, 1500 }, { 1920, 1080 });
	exercise(argv[1], "s5k2p2", formats::ABGR8888, { 2664, 1500 }, { 640, 480 });
	exercise(argv[1], "s5k4e6", formats::ABGR8888, { 1304, 980 }, { 1300, 980 });
	exercise(argv[1], "s5k4e6", formats::ABGR8888, { 2608, 1960 }, { 2604, 1960 });
	exercise(argv[1], "s5k2p2", formats::ABGR8888, { 2664, 1500 }, { 2660, 1500 });
	exercise(argv[1], "s5k2p2", formats::ABGR8888, { 5328, 3000 }, { 5324, 3000 });
	for (const char *model : { "s5k4e6", "s5k2p2" })
		for (PixelFormat format : { formats::RGB888, formats::BGR888,
					    formats::XRGB8888, formats::XBGR8888,
					    formats::ARGB8888, formats::ABGR8888 })
			exercise(argv[1], model, format);
	if (argc == 4)
		for (const char *model : { "s5k4e6", "s5k2p2" })
			for (const char *light : { "D65", "A" })
				exercise(argv[1], model, formats::BGR888, { 196, 128 }, { 192, 128 },
					 std::string(argv[3]) + "/" + model + "-" + light);
	std::printf("Completed synthetic RAW10 frames: front %u, rear %u, total %u\n",
		    completed[0], completed[1], completed[0] + completed[1]);
}
