// SPDX-License-Identifier: LGPL-2.1-or-later
#include <cassert>
#include <cmath>
#include <cstdio>

#include "contrast_focus.h"

using libcamera::ipa::soft::ContrastFocus;

static int scan(ContrastFocus &af, int initial, int target, bool continuous, int &moves)
{
	int position = initial;
	moves = 0;
	for (int frame = 0; frame < 140; ++frame) {
		double defocus = (position - target) / 60.0;
		double score = 0.008 + 0.12 / (1.0 + defocus * defocus);
		auto result = af.update(std::lround(score * 10000000), 10000000, 1000, continuous);
		if (result) {
			assert(*result >= 0 && *result <= 511);
			position = *result;
			++moves;
		}
	}
	return position;
}

int main()
{
	ContrastFocus af;
	using State = ContrastFocus::State;
	int moves;
	assert(af.state() == State::Idle);
	af.trigger();
	assert(af.state() == State::Scanning);
	for (int i = 0; i < 500; ++i) {
		assert(!af.update(0, 0, 0, true));
		assert(!af.update(1000, 25000, 1000, true));
	}
	for (int peak = 0; peak <= 511; ++peak) {
		af.trigger();
		int code = scan(af, 0, peak, false, moves);
		assert(std::abs(peak - code) <= 8);
		assert(af.state() == State::Focused);
		assert(moves >= 10 && moves <= 17);
	}
	af.trigger();
	int code = scan(af, 0, 224, true, moves);
	assert(code == 224 && moves < 18);
	code = scan(af, code, 424, true, moves);
	assert(std::abs(code - 424) <= 8 && moves < 18);
	af.cancel();
	assert(af.state() == State::Idle);
	assert(scan(af, code, 85, true, moves) == code && !moves);

	// A featureless scene must restore the previous setting, then hold.
	af.trigger();
	int last = code;
	for (int i = 0; i < 240; ++i) {
		auto target = af.update(20000, 10000000, 1000, true);
		if (target) {
			last = *target;
			assert(i < 60);
		}
	}
	assert(last == code);
	assert(af.state() == State::Failed);
	// Continuous AF must become responsive again once genuine detail returns.
	code = scan(af, code, 248, true, moves);
	assert(std::abs(code - 248) <= 8 && moves >= 10 && moves <= 17);
	af.trigger();
	for (int i = 0; i < 18; ++i)
		af.update(64000, 10000000, 1000, true);
	for (int i = 0; i < 100; ++i) {
		auto restore = af.update(0, 0, 0, true);
		assert(i == 4 ? restore && *restore == code : !restore);
	}
	// A second failed scan must return to the same physical position.
	for (int i = 0; i < 18; ++i)
		af.update(64000, 10000000, 1000, true);
	for (int i = 0; i < 5; ++i) {
		auto restore = af.update(0, 0, 0, true);
		assert(i == 4 ? restore && *restore == code : !restore);
	}
	assert(af.state() == State::Failed);
	af.trigger();
	for (int i = 0; i < 20; ++i)
		assert(!af.update(0, 0, 0, false));
	assert(af.state() == State::Failed);
	assert(scan(af, code, 120, false, moves) == code && !moves);
	// Ramped I2C moves under load may take several request intervals.
	for (unsigned int lag : { 3U, 4U, 5U, 6U }) {
		af.trigger();
		int applied = 90, pending = 90;
		unsigned int remaining = 0;
		for (int i = 0; i < 190; ++i) {
			if (!remaining)
				applied = pending;
			else
				--remaining;
			double defocus = (applied - 304) / 60.0;
			double score = 0.008 + 0.12 / (1.0 + defocus * defocus);
			auto result = af.update(std::lround(score * 1e7), 10000000, 1000, false, applied);
			if (result) {
				assert(!remaining);
				pending = *result;
				remaining = lag;
			}
		}
		assert(applied == 304 && af.state() == State::Focused);
	}
	// An unaccepted lens write must not be mistaken for a contrast peak.
	af.trigger();
	for (int i = 0; i < 40; ++i) {
		auto result = af.update(10000, 1000000, 1000, false, 75);
		assert(i == 5 ? result && *result == 0 : !result);
	}
	assert(af.state() == State::Failed);
	std::puts("AK7345 targets 0..511, 3..6-frame latency, refocus, cancel, rejection, darkness and texture recovery passed");
}
