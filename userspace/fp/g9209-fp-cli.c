/* SPDX-License-Identifier: GPL-2.0 */
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bauth_client.h"

static struct bauth_ctx *g_ctx;
static bool g_machine;

static void on_sigint(int sig)
{
	(void)sig;
	if (g_ctx)
		bauth_request_cancel(g_ctx);
}

static void on_event(const char *ev, uint32_t a1, uint32_t a2, void *user)
{
	(void)user;
	if (g_machine) {
		printf("EV %s %u %u\n", ev, a1, a2);
		fflush(stdout);
		return;
	}
	if (strcmp(ev, "wait_finger") == 0) {
		printf(">>> Please place finger on sensor... (Ctrl-C to cancel)\n");
		fflush(stdout);
	} else if (strcmp(ev, "finger_down") == 0) {
		printf("  * Finger detected, capturing...\n");
		fflush(stdout);
	} else if (strcmp(ev, "capture_done") == 0) {
		printf("  * Capture complete, lift finger.\n");
		fflush(stdout);
	} else if (strcmp(ev, "remove_finger") == 0) {
		printf("  * Please lift finger off sensor.\n");
		fflush(stdout);
	} else if (strcmp(ev, "enroll_progress") == 0) {
		printf("  => Enrollment progress: %u%% (quality=0x%x)\n", a1, a2);
		fflush(stdout);
	} else if (strcmp(ev, "hint") == 0) {
		printf("  * Sensor hint opcode=0x%x\n", a1);
		fflush(stdout);
	}
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-v|-q] [-m] [-d store_dir] [-u user_id] <cmd> [args]\n"
		"Commands:\n"
		"  probe            Open TZ session, TypeCheck, and Prepare (calibrate)\n"
		"  recalib          Force fresh BAuth_Prepare calibration\n"
		"  gate6            Probe + test BAuth_Enroll_Init (Gate #6 HAT test)\n"
		"  enroll <1..4>    Interactive finger enrollment for slot 1..4\n"
		"  identify         Interactive finger verification\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *store_dir = "/var/lib/g9209-fp";
	const char *user_id = "0";
	bool verbose = true;
	int argi = 1;
	int ret = 0;

	while (argi < argc && argv[argi][0] == '-') {
		if (strcmp(argv[argi], "-v") == 0) {
			verbose = true;
		} else if (strcmp(argv[argi], "-q") == 0) {
			verbose = false;
		} else if (strcmp(argv[argi], "-m") == 0 ||
			   strcmp(argv[argi], "--machine") == 0) {
			g_machine = true;
			verbose = false;
		} else if (strcmp(argv[argi], "-d") == 0 && argi + 1 < argc) {
			store_dir = argv[++argi];
		} else if (strcmp(argv[argi], "-u") == 0 && argi + 1 < argc) {
			user_id = argv[++argi];
		} else {
			usage(argv[0]);
			return 2;
		}
		argi++;
	}

	if (argi >= argc) {
		usage(argv[0]);
		return 2;
	}

	const char *cmd = argv[argi++];
	signal(SIGINT, on_sigint);
	signal(SIGTERM, on_sigint);

	g_ctx = bauth_open(store_dir, verbose);
	if (!g_ctx) {
		if (g_machine) {
			printf("ERR open_failed\n");
			fflush(stdout);
		} else {
			fprintf(stderr, "FAILED to open BAuth TZ session / /dev/vfsspi\n");
		}
		return 1;
	}
	bauth_set_event_cb(g_ctx, on_event, NULL);

	if (strcmp(cmd, "probe") == 0 || strcmp(cmd, "recalib") == 0) {
		uint32_t stype = 0;
		ret = bauth_type_check(g_ctx, &stype);
		if (!g_machine)
			printf("TypeCheck: ret=%d sensor_type=%u\n", ret, stype);

		ret = bauth_prepare(g_ctx, strcmp(cmd, "recalib") == 0);
		if (g_machine) {
			printf("DONE probe %d %u\n", ret, stype);
			fflush(stdout);
		} else {
			printf("Prepare: ret=%d (0x%x)\n", ret, ret);
		}
	} else if (strcmp(cmd, "gate6") == 0) {
		uint32_t stype = 0;
		ret = bauth_type_check(g_ctx, &stype);
		printf("TypeCheck: ret=%d sensor_type=%u\n", ret, stype);

		ret = bauth_prepare(g_ctx, false);
		printf("Prepare: ret=%d (0x%x)\n", ret, ret);
		if (ret == 0) {
			ret = bauth_test_enroll_init(g_ctx, user_id, 1);
			printf("Gate #6 BAuth_Enroll_Init (no HAT): ret=%d (0x%x)\n", ret, ret);
		}
	} else if (strcmp(cmd, "enroll") == 0) {
		uint32_t finger_id = (argi < argc) ? (uint32_t)atoi(argv[argi]) : 1;
		uint32_t tmpl_len = 0;

		ret = bauth_prepare(g_ctx, false);
		if (ret != 0) {
			if (g_machine) {
				printf("DONE enroll %d 0\n", ret);
				fflush(stdout);
			} else {
				fprintf(stderr, "Prepare failed: %d\n", ret);
			}
		} else {
			if (!g_machine)
				printf("Starting enrollment for user='%s' finger=%u...\n", user_id, finger_id);
			ret = bauth_enroll(g_ctx, user_id, finger_id, &tmpl_len);
			if (g_machine) {
				printf("DONE enroll %d %u\n", ret, tmpl_len);
				fflush(stdout);
			} else {
				printf("Enroll finished: ret=%d tmpl_len=%u\n", ret, tmpl_len);
			}
		}
	} else if (strcmp(cmd, "identify") == 0) {
		uint32_t matched = 0, quality = 0;

		ret = bauth_prepare(g_ctx, false);
		if (ret != 0) {
			if (g_machine) {
				printf("DONE identify %d 0 0\n", ret);
				fflush(stdout);
			} else {
				fprintf(stderr, "Prepare failed: %d\n", ret);
			}
		} else {
			if (!g_machine)
				printf("Starting identify for user='%s'...\n", user_id);
			ret = bauth_identify(g_ctx, user_id, &matched, &quality);
			if (g_machine) {
				printf("DONE identify %d %u %u\n", ret, matched, quality);
				fflush(stdout);
			} else {
				printf("Identify finished: ret=%d matched_finger_id=%u quality=0x%x\n",
				       ret, matched, quality);
			}
		}
	} else {
		usage(argv[0]);
		ret = 2;
	}

	bauth_close(g_ctx);
	g_ctx = NULL;
	return ret == 0 ? 0 : 1;
}
