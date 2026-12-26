// SPDX-License-Identifier: LGPL-3.0-or-later

#define TAG "adb-reboot-test"
#include "../../drivers/usb/gadget/adb/adb.h"
#include <kernel/tests/selftest.h>
#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/fs/filesystem.h>
#include <kernel/time/timer.h>
#include <stdlib.h>
#include <string.h>

static unsigned int passed, failed;

static bool check(bool success, const char *description)
{
	if (success)
		passed++;
	else {
		failed++;
		log_error("FAIL: %s", description);
	}
	return success;
}

static int run_reboot_request(bool stopped, bool root, bool stopped_by_unroot)
{
	adb_state *state = zalloc(sizeof(*state));
	adb_session *session = zalloc(sizeof(*session));
	int r = ENOMEM;

	if (!state || !session)
		goto done;
	state->configured = true;
	session->state = state;
	session->stopped = stopped;
	session->stopped_by_unroot = stopped_by_unroot;
	session->root = root;
	session->destination = strdup("reboot:--wtmp-only");
	if (!session->destination)
		goto done;
	r = adb_shell_service(session);
done:
	if (session)
		free(session->destination);
	free(session);
	free(state);
	return r;
}

static int selftest(void)
{
	if (cmdline_lookup("adb_reboot_test") < 0)
		return ENOTSUP;
	passed = failed = 0;
	check(!run_reboot_request(true, false, false),
	      "an unrooted reboot request survives its ADB session going away");
	check(!run_reboot_request(true, true, false),
	      "a root reboot request survives a transport disconnect");
	check(run_reboot_request(true, true, true) == ESHUTDOWN,
	      "a root reboot request closes when adb unroot stops its session");
	check(!run_reboot_request(false, false, false),
	      "a reboot request still completes with a live ADB session");
	log_info("ADB reboot self test done: %u passed, %u failed", passed,
		 failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(adb_reboot, "adb-reboot",
			 "ADB reboot request session lifetime",
			 selftest, SELFTEST_ALLOW_ENOTSUP);

struct adb_mac_probe {
	adb_state state;
	char context[96];
	size_t length;
	bool overflow;
};

static void adb_mac_ack(adb_state *state)
{
	struct adb_mac_probe *probe = container_of(state, struct adb_mac_probe, state);
	uintn_t flags = spinlock_lock_irqsave(&state->tx_lock);
	adb_tx_frame *frame = &state->tx_frames[state->tx_head];

	if (usb_get_le32(&frame->message.command) == ADB_COMMAND_WRTE) {
		if (frame->payload_length <= sizeof(probe->context) - probe->length) {
			memcpy(probe->context + probe->length, frame->payload, frame->payload_length);
			probe->length += frame->payload_length;
		} else {
			probe->overflow = true;
		}
		state->sessions[0].waiting_ack = false;
	}
	state->tx_head = (state->tx_head + 1) % ADB_TX_QUEUE_DEPTH;
	state->tx_count--;
	state->tx_active = false;
	spinlock_unlock_irqrestore(&state->tx_lock, flags);
}

static int adb_mac_shell_test(void)
{
	char command[] = "shell,raw:exec /bin/role-probe --mac-context";
	static const char expected[] = "system_u:system_r:adb_shell_t:s0";
	struct adb_mac_probe *probe = zalloc(sizeof(*probe));
	int r;

	if (!probe)
		return ENOMEM;
	adb_state *state = &probe->state;
	adb_session *session = &state->sessions[0];
	spinlock_init(&state->tx_lock);
	state->changed = (wait_queue)wait_queue_initiator("adb-mac-test");
	state->configured = state->connected = true;
	state->peer_payload = sizeof(probe->context);
	state->tx_notify = adb_mac_ack;
	session->state = state;
	session->local_id = 3;
	session->remote_id = 7;
	session->active = true;
	session->destination = command;
	r = adb_shell_service(session);
	if (r || probe->overflow || probe->length != sizeof(expected) ||
	    memcmp(probe->context, expected, sizeof(expected))) {
		log_error("ADB shell MAC context mismatch (error %d, length %zu)", r, probe->length);
		r = EIO;
	} else {
		log_info("ADB shell MAC context passed");
	}
	free(probe);
	return r;
}

#define ADB_CLOSED_TEST_MS 1000U

/* A shell the host closes at once: how long its service takes to be done with it. */
static uint64_t adb_closed_shell(char *command)
{
	struct adb_mac_probe *probe = zalloc(sizeof(*probe));
	uint64_t from = timer_read_milliseconds();
	int r;

	if (!probe)
		return UINT64_MAX;
	adb_state *state = &probe->state;
	adb_session *session = &state->sessions[0];
	spinlock_init(&state->tx_lock);
	state->changed = (wait_queue)wait_queue_initiator("adb-closed-test");
	state->configured = state->connected = true;
	state->peer_payload = sizeof(probe->context);
	state->tx_notify = adb_mac_ack;
	session->state = state;
	session->local_id = 3;
	session->remote_id = 7;
	session->active = true;
	session->close_requested = true;
	session->closed_ms = ADB_CLOSED_TEST_MS;
	session->destination = command;
	r = adb_shell_service(session);
	free(probe);
	return r == ESHUTDOWN ? timer_read_milliseconds() - from : UINT64_MAX;
}

static int adb_closed_shell_test(void)
{
	/*
	 * None says anything. The hangup ends the first ones, or they would take
	 * a second time as long. The last one does not mind it, and is left
	 * alone well before it ends by itself.
	 */
	static char commands[][48] = {
		"shell,raw:while :; do :; done",
		"shell,v2,raw:while :; do :; done",
		"shell,v2,pty:while :; do :; done",
		"exec:while :; do :; done",
		"shell,raw:trap '' HUP; sleep 8",
	};
	file *shell = NULL;
	int r = 0;

	if (file_open(NULL, &shell, "/bin/sh", FILE_READ))
		return ENOTSUP;
	file_close(shell);
	for (size_t i = 0; i < ARRAY_SIZE(commands); i++) {
		uint64_t least = ADB_CLOSED_TEST_MS, most = 2 * ADB_CLOSED_TEST_MS;
		uint64_t took = adb_closed_shell(commands[i]);

		if (i == ARRAY_SIZE(commands) - 1)
			least = most, most = 6 * ADB_CLOSED_TEST_MS;
		if (took >= least && took < most)
			continue;
		log_error("FAIL: closed '%s' took %llu ms", commands[i],
			  (unsigned long long)took);
		r = EIO;
	}
	return r;
}

REGISTER_DRIVER_SELFTEST(adb_closed_shell, "adb-closed-shell",
			 "ADB shells whose host is gone",
			 adb_closed_shell_test, SELFTEST_ALLOW_ENOTSUP);

REGISTER_DRIVER_SELFTEST(adb_mac_shell,"adb-mac-shell", "ADB shell MAC domain",
			 adb_mac_shell_test, SELFTEST_EXPLICIT);
