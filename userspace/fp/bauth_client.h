/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _G9209_BAUTH_CLIENT_H_
#define _G9209_BAUTH_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BAUTH_BUF_SIZE       0x7D000U
#define BAUTH_CALIB_MAX      0xA000U
#define BAUTH_TMPL_MAX       0xC000U
#define BAUTH_MULTI_TMPL_MAX 0x78000U
#define BAUTH_META_MAX       0x400U
#define BAUTH_HAT_SIZE       0x45U

/* BAuth TA command IDs (verified from libbauthtzcommon.so) */
#define BAUTH_CMD_PREPARE         0x01U
#define BAUTH_CMD_ENROLL_INIT     0x02U
#define BAUTH_CMD_ENROLL_DO       0x03U
#define BAUTH_CMD_ENROLL_FINAL    0x04U
#define BAUTH_CMD_IDENTIFY_INIT   0x05U
#define BAUTH_CMD_IDENTIFY_DO     0x06U
#define BAUTH_CMD_IDENTIFY_FINAL  0x07U
#define BAUTH_CMD_SET_PASSWORD    0x08U
#define BAUTH_CMD_VERIFY_PASSWORD 0x09U
#define BAUTH_CMD_CANCEL          0x0AU
#define BAUTH_CMD_CONTROL_OP      0x0CU
#define BAUTH_CMD_HAT_OP          0x0DU
#define BAUTH_CMD_TMPL_MIGRATION  0x0EU
#define BAUTH_CMD_TYPE_CHECK      0x10U
#define BAUTH_CMD_GET_MODE        0x11U
#define BAUTH_CMD_SET_PA          0x12U

/* BAuth opcodes returned by TA in out[0] */
#define BAUTH_OP_DONE                0U
#define BAUTH_OP_WAIT_REMOVE_FINGER  3U
#define BAUTH_OP_WAIT_INTERRUPT      4U
#define BAUTH_OP_FINGER_DETECTED     5U
#define BAUTH_OP_CAPTURE_DONE        6U
#define BAUTH_OP_SLEEP               7U
#define BAUTH_OP_RESET               8U
#define BAUTH_OP_POWER_CYCLE         9U
#define BAUTH_OP_TIMEOUT             0x28U

typedef void (*bauth_event_cb_t)(const char *event, uint32_t arg1, uint32_t arg2, void *user);

struct bauth_ctx;

struct bauth_ctx *bauth_open(const char *store_dir, bool verbose);
void bauth_close(struct bauth_ctx *ctx);
void bauth_set_event_cb(struct bauth_ctx *ctx, bauth_event_cb_t cb, void *user);
void bauth_request_cancel(struct bauth_ctx *ctx);

/* Low-level TA operations */
int bauth_get_mode(struct bauth_ctx *ctx, uint8_t *mode_out);
int bauth_set_pa(struct bauth_ctx *ctx, uint64_t pa);
int bauth_type_check(struct bauth_ctx *ctx, uint32_t *sensor_type);
int bauth_cancel(struct bauth_ctx *ctx, uint32_t op);
int bauth_control_op(struct bauth_ctx *ctx, uint32_t *op, const char *user_id,
		     const void *in_data, uint32_t in_len,
		     void *out_data, uint32_t *out_len);
int bauth_hat_op(struct bauth_ctx *ctx, uint32_t *op, const uint8_t hat[BAUTH_HAT_SIZE],
		 const void *in_data, uint32_t in_len,
		 void *out_data, uint32_t *out_len);

/* High-level workflows */
int bauth_prepare(struct bauth_ctx *ctx, bool force_recalib);
int bauth_test_enroll_init(struct bauth_ctx *ctx, const char *user_id, uint32_t finger_idx);
int bauth_enroll(struct bauth_ctx *ctx, const char *user_id, uint32_t finger_idx,
		 uint32_t *out_tmpl_len);
int bauth_identify(struct bauth_ctx *ctx, const char *user_id,
		   uint32_t *matched_finger_id, uint32_t *quality_out);

#endif /* _G9209_BAUTH_CLIENT_H_ */
