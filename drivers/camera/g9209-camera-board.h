/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef G9209_CAMERA_BOARD_H
#define G9209_CAMERA_BOARD_H

#include <linux/i2c.h>

#define G9209_C2_FW	"samsung/companion_fw_2p2_evt1.bin"
#define G9209_F0_BIN	"samsung/s5k2p2-f0-2664x1500.bin"
#define G9209_F0_FULL	"samsung/s5k2p2-f0-5328x3000.bin"

struct rear_board;
struct rear_board *g9209_board_get(struct i2c_client *client);
int g9209_board_power_on(struct rear_board *board);
int g9209_board_prepare(struct rear_board *board);
void g9209_board_power_off(struct rear_board *board);
int g9209_c2_set_mode(struct rear_board *board, u8 mode);
int g9209_c2_stream(struct rear_board *board, bool enable);
int g9209_lens_test(struct rear_board *board);
int g9209_focus(struct rear_board *board, unsigned int position);
int g9209_ois_enable(struct rear_board *board, bool enable);

extern struct i2c_driver s5k2p2_driver;
int g9209_register_receiver(struct i2c_client *client);

#endif
