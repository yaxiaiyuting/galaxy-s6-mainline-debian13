// SPDX-License-Identifier: LGPL-2.1-or-later
// Build with both the patched include and src/ipa/simple/algorithms paths.
#include <cassert>
#include <cmath>
#include <cstdio>

#include "linear_rgb.h"
#include "libcamera/internal/software_isp/debayer_params.h"

using namespace libcamera::ipa::soft::algorithms::linear_rgb;

static void testMatrix(double gainR, double gainB)
{
	libcamera::Raw10Colour c{};
	c.black = 64;
	c.matrix = s5k2p2Matrix(gainR, gainB);
	for (int i = c.black; i < 1024; ++i)
		c.curve[i] = std::lround(255 * srgb((i - c.black) / 959.0));

	for (int level = 0; level <= 800; ++level) {
		const int r = c.black + std::lround(level / gainR);
		const int g = c.black + level;
		const int b = c.black + std::lround(level / gainB);
		uint8_t bgr[4] = { 0, 0, 0, 0x55 };
		uint8_t rgb[4] = { 0, 0, 0, 0x55 };
		c.convert(bgr, b, g, r, false);
		c.convert(rgb, r, g, b, true);
		for (int k = 0; k < 3; ++k) {
			assert(bgr[2 - k] == rgb[k]);
			assert(std::abs(rgb[k] - c.curve[g]) <= (level < 32 ? 11 : 3));
		}
		assert(bgr[3] == 0x55 && rgb[3] == 0x55);
	}
	uint8_t out[3];
	c.convert(out, 61, 63, 64, false);
	assert(!out[0] && !out[1] && !out[2]);
	c.convert(out, 64, 64, 1023, false);
	assert(out[2] == 255 && out[1] == 0 && out[0] < 90);
	c.convert(out, 1023, 64, 64, false);
	assert(out[0] == 255 && !out[1] && !out[2]);
	uint8_t previous[3] = {};
	for (int i = 895; i <= 1023; ++i) {
		c.convert(out, i, i, i, false);
		for (int k = 0; k < 3; ++k) {
			assert(out[k] >= previous[k]);
			previous[k] = out[k];
		}
	}
	assert(out[0] == 255 && out[1] == 255 && out[2] == 255);
}

int main()
{
	constexpr uint64_t n = 327680;
	constexpr uint64_t dark = n * 64;
	double r = 1.0, b = 1.0;

	// No samples, dark frames and sensor noise must not produce coloured blacks.
	assert(!updateRaw10Gains(0, 64, 0, 0, 0, true, r, b));
	assert(!updateRaw10Gains(n, 64, dark - n, dark, dark, true, r, b));
	assert(!updateRaw10Gains(n, 64, dark, dark + n, dark + n, true, r, b));
	assert(r == 1.0 && b == 1.0);
	assert(updateRaw10Gains(n, 64, dark + 40 * n, dark + 80 * n,
				dark + 20 * n, true, r, b));
	assert(r == 2.0 && b == 4.0);
	assert(index(26, 16, r, 1024) == index(36, 16, 1.0, 1024));
	assert(index(21, 16, b, 1024) == index(36, 16, 1.0, 1024));
	assert(!updateRaw10Gains(n, 64, dark - n, dark - n, dark - n, false, r, b));
	assert(r == 2.0 && b == 4.0);
	assert(updateRaw10Gains(n, 64, dark + 32 * n, dark + 32 * n,
				dark + 32 * n, false, r, b));
	assert(r == 1.875 && b == 3.625);
	assert(updateRaw10Gains(n, 64, dark + 800 * n, dark + 32 * n,
				dark + 2 * n, true, r, b));
	assert(r == 0.5 && b == 4.0);
	for (double gain : { 0.5, 1.0, 1.5, 2.0, 4.0 }) {
		unsigned int previous = 0;
		for (unsigned int i = 0; i < 256; i++) {
			unsigned int slot = index(i, 16, gain, 1024);
			assert(slot >= previous && slot < 1024);
			assert(i > 16 || slot == 0);
			previous = slot;
		}
		assert(previous == 1023);
	}
	assert(srgb(0.0) == 0.0);
	assert(std::lround(srgb(0.18) * 255.0) == 118);
	assert(std::lround(srgb(1.0) * 255.0) == 255);
	assert(std::abs(srgb(0.0031308) - 0.040449936) < 1e-8);
	std::array<double, 9> front{ 1.3, -0.2, -0.1, -0.1, 1.2, -0.1, 0, -0.3, 1.3 };
	assert(validFrontMatrix(front));
	for (double invalid : { 0.0, 2.6, 1.301, std::nan(""), HUGE_VAL }) {
		auto broken = front;
		broken[0] = invalid;
		assert(!validFrontMatrix(broken));
	}
	assert(!validFrontMatrix({ 0.6, 0.4, 0, 0.4, 0.6, 0, 0, 0, 1 }));
	for (int i = 1; i <= 1023; ++i)
		assert(srgb(i / 1023.0) >= srgb((i - 1) / 1023.0));
	testMatrix(1.782239, 1.273557); // D65
	testMatrix(0.956700, 2.690737); // A
	testMatrix(1.320000, 1.800000); // Interpolated
	std::puts("RAW10 dark hold, gains, neutral ramp, RGB/BGR, D65/A matrices and sRGB passed");
}
