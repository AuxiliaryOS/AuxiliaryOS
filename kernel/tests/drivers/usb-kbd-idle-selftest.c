/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * QEMU xHCI + usb-kbd idle red-green selftest:
 * verifies an idle USB HID boot keyboard emits no xHCI wait-timeout WARN
 * messages, triggers zero idle CPU wakeups on its worker task, and freezes
 * cleanly across a scheduler handoff cycle.
 */

#define TAG "usb-kbd-idle-test"
#include<defines.h>
#include<errno.h>
#include<stdbool.h>
#include<stdint.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/interaction/input/input.h>
#include<kernel/task/handoff.h>
#include<kernel/task/task.h>
#include<kernel/tests/selftest.h>
#include<kernel/time/timer.h>

#define USB_KBD_ENUM_TIMEOUT_MS   10000U
#define USB_KBD_SETTLE_TIMEOUT_MS 2000U
#define USB_KBD_SETTLE_DELAY_MS   250U
#define USB_KBD_IDLE_WINDOW_MS    600U
#define USB_KBD_RESUME_WINDOW_MS  200U

static unsigned int passed, failed;

static bool check(bool ok, const char *description)
{
	if (ok)
		passed++;
	else {
		failed++;
		log_error("FAIL: %s", description);
	}
	return ok;
}

struct kbd_warn_scan {
	unsigned int xhci_warns;
	unsigned int timeout_warns;
};

static int kbd_warn_record(const log_record_info *record, void *priv)
{
	struct kbd_warn_scan *scan = priv;

	if (record->level != LOG_WARNING || !record->message)
		return 0;
	if (strstr(record->message, "xHCI transfer failed")) {
		scan->xhci_warns++;
		if (strstr(record->message, "Connection timed out"))
			scan->timeout_warns++;
	}
	return 0;
}

static int scan_xhci_warns(const log_state *before, struct kbd_warn_scan *out)
{
	size_t count = 0, lost = 0;
	uint64_t after = before->next_sequence ? before->next_sequence - 1U : 0;
	bool have_after = before->next_sequence != 0;
	int r;

	memzero(out, sizeof(*out));
	r = log_records_after(after, have_after, 512, kbd_warn_record, out,
			      &count, &lost, NULL);
	return r ? r : (lost ? EOVERFLOW : 0);
}

static task *find_task_by_name(const char *name, task_info_snapshot *info)
{
	task *batch[32];
	task_walk walk = {0};
	task *found = NULL;
	size_t n;

	while ((n = task_snapshot_next(batch, ARRAY_SIZE(batch), &walk)) > 0) {
		for (size_t i = 0; i < n; i++) {
			if (!found && task_info_get_task(batch[i], info) == 0 &&
			    strcmp(info->name, name) == 0 &&
			    info->state != TASK_ZOMBIE &&
			    info->state != TASK_DEAD) {
				found = batch[i];
				continue;
			}
			task_put(batch[i]);
		}
		if (found)
			break;
	}
	return found;
}

static task *wait_for_usb_kbd_worker(task_info_snapshot *info)
{
	uint64_t deadline = timer_read_milliseconds() + USB_KBD_ENUM_TIMEOUT_MS;

	while (true) {
		if (input_count_typing_keyboards() > 0) {
			task *worker = find_task_by_name("usb-hid-keyboard", info);
			if (worker)
				return worker;
		}
		if (timer_read_milliseconds() >= deadline)
			return NULL;
		task_msleep(20);
	}
}

static bool wait_for_worker_sleep(task *worker, task_info_snapshot *info)
{
	uint64_t deadline = timer_read_milliseconds() + USB_KBD_SETTLE_TIMEOUT_MS;

	while (true) {
		if (task_info_get_task(worker, info) == 0 &&
		    (info->state == TASK_UNINTERRUPT || info->state == TASK_SLEEP))
			return true;
		if (timer_read_milliseconds() >= deadline)
			return false;
		task_msleep(5);
	}
}

static void handoff_freeze_check(task *worker, task_info_snapshot *info)
{
	sched_handoff *handoff = sched_handoff_prepare();
	struct kbd_warn_scan warns;
	log_state after_resume;
	int error;

	if (!check(handoff != NULL, "prepare scheduler handoff with idle USB keyboard"))
		return;
	error = sched_handoff_begin(handoff, selftest_wait_budget());
	if (!error)
		error = sched_handoff_freeze(handoff, selftest_wait_budget());
	check(!error, "scheduler handoff freezes an idle event-driven USB keyboard worker");
	check(!sched_handoff_cancel(handoff),
	      "cancel scheduler handoff and resume the USB keyboard worker");
	check(!sched_handoff_destroy(handoff), "destroy scheduler handoff state");

	log_state_get(&after_resume);
	task_msleep(USB_KBD_RESUME_WINDOW_MS);
	check(task_info_get_task(worker, info) == 0 &&
	      (info->state == TASK_UNINTERRUPT || info->state == TASK_SLEEP),
	      "USB keyboard worker stays alive and parked after handoff rollback");
	check(scan_xhci_warns(&after_resume, &warns) == 0 && warns.xhci_warns == 0,
	      "resumed idle USB keyboard emits no xHCI transfer failure warnings");
}

static int usb_kbd_idle_selftest(void)
{
	task_info_snapshot *before_info = zalloc(sizeof(*before_info));
	task_info_snapshot *after_info = zalloc(sizeof(*after_info));
	task *worker = NULL;
	struct kbd_warn_scan warns;
	log_state before_log;
	uint64_t delta_switches;
	int log_r;

	passed = 0;
	failed = 0;
	if (!check(before_info && after_info, "allocate USB keyboard idle snapshots"))
		goto out;
	worker = wait_for_usb_kbd_worker(before_info);
	if (!check(worker != NULL, "QEMU usb-kbd enumerates and starts usb-hid-keyboard"))
		goto out;
	check(wait_for_worker_sleep(worker, before_info),
	      "usb-hid-keyboard settles into a sleeping wait");
	/* Allow any initial root-hub scan cycle to finish before measuring idle. */
	task_msleep(USB_KBD_SETTLE_DELAY_MS);
	if (!check(task_info_get_task(worker, before_info) == 0,
		   "snapshot usb-hid-keyboard counters before idle window"))
		goto out;

	log_state_get(&before_log);
	task_msleep(USB_KBD_IDLE_WINDOW_MS);

	if (!check(task_info_get_task(worker, after_info) == 0,
		   "snapshot usb-hid-keyboard counters after idle window"))
		goto out;
	log_r = scan_xhci_warns(&before_log, &warns);
	delta_switches = after_info->switches - before_info->switches;
	log_info("USB keyboard idle observation: window=%ums state=%u switches_delta=%llu xhci_warns=%u timeout_warns=%u",
		 USB_KBD_IDLE_WINDOW_MS, (unsigned int)after_info->state,
		 (unsigned long long)delta_switches, warns.xhci_warns,
		 warns.timeout_warns);
	check(log_r == 0 && warns.timeout_warns == 0 && warns.xhci_warns == 0,
	      "idle USB keyboard emits zero xHCI transfer timeout warnings");
	check(after_info->state == TASK_UNINTERRUPT,
	      "idle USB keyboard waits uninterruptibly on the xHCI event queue");
	check(delta_switches == 0,
	      "idle USB keyboard causes zero CPU wakeups during the idle window");

	handoff_freeze_check(worker, after_info);
out:
	if (worker)
		task_put(worker);
	free(after_info);
	free(before_info);
	log_info("USB keyboard idle self test done: %u passed, %u failed",
		 passed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(
	usb_kbd_idle, "usb-kbd-idle",
	"QEMU USB keyboard idle xHCI event-driven wait self test",
	usb_kbd_idle_selftest, SELFTEST_EXPLICIT
);
