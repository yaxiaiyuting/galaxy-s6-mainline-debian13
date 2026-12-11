// SPDX-License-Identifier: GPL-2.0-only
/* Run the actual rear lens functions against a simulated I2C adapter. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint8_t u8;
typedef uint16_t u16;
#define I2C_M_RD 1
#define ARRAY_SIZE(a) (sizeof(a) / sizeof(*(a)))
#define clamp(value, lo, hi) ((value) < (lo) ? (lo) : (value) > (hi) ? (hi) : (value))
#define dev_info(dev, ...) ((void)sizeof(printf(__VA_ARGS__)))
struct i2c_client { unsigned addr; void *adapter; };
struct i2c_msg { unsigned addr, len, flags; u8 *buf; };
struct rear_board {
	struct i2c_client *vcm, *ois;
	unsigned int position;
	bool lens_active, servo, servo_uncertain;
};

static struct i2c_client vcm = { .addr = 0x0c }, ois = { .addr = 0x24 };
static struct rear_board board;
static int position, reads, steps, idle_polls, mode_writes, stage;
static bool lost_ack, bad_servo, stop_failure;
static bool bad_id, stuck, bad_focus, short_read, short_write, enabled, active;

static void put_unaligned_be16(u16 value, u8 *p)
{
	p[0] = value >> 8;
	p[1] = value;
}

static u16 get_unaligned_be16(const u8 *p)
{
	return (p[0] << 8) | p[1];
}

static void fsleep(int us)
{
	assert(us == 1000 || us == 10000 || us == 20000);
}

static int i2c_transfer(void *adapter, struct i2c_msg *msg, int count)
{
	assert(!adapter && count == 2 && msg[1].flags == I2C_M_RD && !msg[0].flags);
	assert(msg[0].addr == msg[1].addr);
	++reads;
	if (short_read)
		return 1;
	u8 *data = msg[1].buf;
	if (msg[0].addr == vcm.addr) {
		assert(msg[0].len == 1);
		if (*msg[0].buf == 2) {
			assert(msg[1].len == 1);
			data[0] = 0x40;
		} else {
			assert(!*msg[0].buf && msg[1].len == 2 && active);
			put_unaligned_be16((position + bad_focus) << 7, data);
		}
	} else {
		assert(msg[0].addr == ois.addr && msg[0].len == 2);
		switch (get_unaligned_be16(msg[0].buf)) {
		case 0xfc:
			assert(msg[1].len == 2);
			put_unaligned_be16(bad_id ? 0 : 0x931c, data);
			break;
		case 0:
			assert(msg[1].len == 2);
			data[0] = enabled && !bad_servo;
			data[1] = !enabled;
			break;
		case 1:
			assert(!enabled && msg[1].len == 1);
			++idle_polls;
			data[0] = !stuck && idle_polls >= 3;
			break;
		default:
			abort();
		}
	}
	return 2;
}

static int i2c_smbus_write_byte_data(struct i2c_client *client, u8 reg, u8 value)
{
	assert(client == &vcm && reg == 2 && !value);
	active = true;
	return 0;
}

static int i2c_transfer_buffer_flags(struct i2c_client *client, u8 *data, int len, int flags)
{
	assert(len == 3 && !flags);
	if (short_write)
		return 2;
	if (client == &vcm) {
		assert(active && data[0] == 0 && !(data[2] & 0x7f));
		int next = get_unaligned_be16(data + 1) >> 7;
		assert(next <= 511 && abs(next - position) <= 16);
		position = next;
		++steps;
	} else {
		assert(client == &ois && !data[0]);
		if (data[1] == 2) {
			assert(!data[2] && !enabled);
			++mode_writes;
			stage = 1;
		} else {
			assert(!data[1] && data[2] <= 1);
			if (data[2])
				assert(stage == 1);
			if (!data[2] && stop_failure)
				return -EIO;
			enabled = data[2];
			stage = 0;
			if (enabled && lost_ack)
				return -EIO;
		}
	}
	return 3;
}

#include "lens.h"

static void reset(void)
{
	board = (struct rear_board){ .vcm = &vcm, .ois = &ois };
	position = reads = steps = idle_polls = mode_writes = stage = 0;
	lost_ack = bad_servo = stop_failure = false;
	bad_id = stuck = bad_focus = short_read = short_write = enabled = active = false;
}

int main(void)
{
	reset();
	assert(!g9209_focus(&board, 0) && !reads);
	assert(g9209_focus(&board, 512) == -ERANGE && !reads);
	assert(!g9209_focus(&board, 511) && steps == 32 && position == 511);
	assert(!g9209_focus(&board, 0) && steps == 64 && !position);
	short_write = true;
	assert(g9209_focus(&board, 32) == -EIO && !board.position && !position);
	reset();
	assert(!g9209_lens_test(&board) && !board.position && !board.servo && !enabled);
	assert(steps == 4 && idle_polls == 3 && mode_writes == 1);
	reset();
	bad_id = true;
	assert(g9209_lens_test(&board) == -ENODEV && !mode_writes && !steps);
	reset();
	short_read = true;
	assert(g9209_lens_test(&board) == -EIO && !mode_writes && !steps);
	reset();
	short_write = true;
	assert(g9209_lens_test(&board) == -EIO && !board.servo && !enabled);
	reset();
	bad_focus = true;
	assert(g9209_lens_test(&board) == -EIO && steps == 2 && !position && !enabled);
	reset();
	bad_focus = true;
	assert(g9209_focus(&board, 160) == -EIO && position == 160);
	assert(g9209_focus(&board, 160) == -EIO);
	bad_focus = false;
	assert(!g9209_focus(&board, 0) && !position);
	reset();
	lost_ack = true;
	assert(g9209_ois_enable(&board, true) == -EIO && !board.servo && !enabled);
	assert(!board.servo_uncertain && idle_polls == 3);
	reset();
	bad_servo = true;
	assert(g9209_ois_enable(&board, true) == -EIO && !board.servo && !enabled);
	assert(!board.servo_uncertain && idle_polls == 3);
	reset();
	lost_ack = stop_failure = true;
	assert(g9209_ois_enable(&board, true) == -EIO && board.servo_uncertain && enabled);
	assert(g9209_ois_enable(&board, true) == -EIO && mode_writes == 1);
	stop_failure = false;
	assert(!g9209_ois_enable(&board, false) && !board.servo_uncertain && !enabled);
	reset();
	stuck = true;
	assert(g9209_lens_test(&board) == -ETIMEDOUT && board.servo && idle_polls == 20);
	stuck = false;
	assert(!g9209_ois_enable(&board, false) && !board.servo && idle_polls == 21);
	puts("Lens simulation: AK7345 ramp/park, Rumba ID and idle, register mismatch, lost ACK, short I2C, timeout and retry passed");
}
