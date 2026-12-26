// SPDX-License-Identifier: LGPL-3.0-or-later

#define TAG "xhci-transfer-test"
#include "../../drivers/usb/host/xhci-transfer/xhci-transfer.h"
#include <kernel/tests/selftest.h>
#include <kernel/core/log.h>
#include <kernel/soc/dma.h>
#include <kernel/task/task.h>
#include <kernel/task/sync.h>
#include <kernel/time/timer.h>

static unsigned int passed, failed;

static bool check(bool success, const char *description)
{
	if (success)
		passed++;
	else
		failed++, log_error("FAIL: %s", description);
	return success;
}

struct warn_scan {
	const char *needle;
	unsigned int matches;
};

static int warn_scan_record(const log_record_info *record, void *priv)
{
	struct warn_scan *scan = priv;

	if (record->level == LOG_WARNING && record->message &&
	    strstr(record->message, scan->needle))
		scan->matches++;
	return 0;
}

static unsigned int count_warnings_since(const log_state *before, const char *needle)
{
	struct warn_scan scan = { .needle = needle, .matches = 0 };
	size_t count = 0, lost = 0;
	uint64_t after = before->next_sequence ? before->next_sequence - 1U : 0;
	bool have_after = before->next_sequence != 0;
	int r = log_records_after(after, have_after, 256, warn_scan_record,
				  &scan, &count, &lost, NULL);

	if (r || lost)
		return UINT_MAX;
	return scan.matches;
}

struct event_wait_fixture {
	xhci_controller *xhci;
	xhci_device *xdev;
	xhci_ring *ring;
	usb_urb urb;
	xhci_trb event;
	completion done;
	int result;
};

static int event_wait_worker(void *arg)
{
	struct event_wait_fixture *fixture = arg;

	fixture->result = xhci_wait_transfer(
		fixture->xhci, fixture->xdev->slot_id, 3, 0,
		fixture->ring, fixture->ring->dma, fixture->ring->dma,
		&fixture->event, &fixture->urb, USB_NO_TIMEOUT);
	complete(&fixture->done);
	return 0;
}

static bool wait_worker_parked(task *worker, task_info_snapshot *info)
{
	bool parked = false;

	selftest_wait_while(!parked) {
		sched_lock_acquire();
		parked = worker->state == TASK_UNINTERRUPT &&
			 worker->handoff_waitable && !worker->oncpu;
		sched_lock_release();
		if (parked)
			break;
		task_msleep(1);
	}
	return parked && task_info_get_task(worker, info) == 0;
}

static void warn_policy_tests(xhci_controller *xhci, xhci_device *xdev)
{
	xhci_ring *ring = &xdev->endpoints[1].ring;
	device *dev = zalloc(sizeof(*dev));
	uint32_t regs[8] = { 0 };
	usb_urb urb;
	log_state before_log;
	size_t actual = 1;
	bool completed = true;
	int error;

	if (!check(dev != NULL, "allocate dummy xHCI device for WARN checks"))
		return;
	strlcpy(dev->id, "xhci-transfer-test", sizeof(dev->id));
	xhci->dev = dev;
	xhci->op = (uint8_t *)regs;
	xhci->hcd.event_wait = (wait_queue)wait_queue_initiator("xhci-transfer-wait");
	xhci->running = true;
	xhci->dead = false;
	xhci->irq.registered = false;
	xhci->irq_enabled = false;
	xhci->pending_events = NULL;
	xhci->pending_event_count = 0;
	xhci->pending_event_capacity = 0;

	log_state_get(&before_log);
	error = xhci_wait_td(xhci, xdev, ring, 1, ring->dma + 0x40,
			     ring->dma + 0x50, ring->dma + 0x50, 8,
			     &actual, &completed, NULL, 1);
	check(error == ETIMEDOUT && !completed && !actual,
	      "a timed transfer without completion returns ETIMEDOUT");
	check(count_warnings_since(&before_log,
				   "xHCI transfer failed at wait: Connection timed out") == 1U,
	      "genuine wait timeouts still log an xHCI transfer WARN");

	usb_init_urb(&urb);
	__atomic_store_n(&urb.cancel_requested, true, __ATOMIC_RELEASE);
	actual = 1;
	completed = true;
	log_state_get(&before_log);
	error = xhci_wait_td(xhci, xdev, ring, 1, ring->dma + 0x40,
			     ring->dma + 0x50, ring->dma + 0x50, 8,
			     &actual, &completed, &urb, USB_NO_TIMEOUT);
	check(error == ECANCELED && !completed && !actual,
	      "a software-cancelled URB exits wait with ECANCELED");
	check(count_warnings_since(&before_log, "xHCI transfer failed") == 0U,
	      "intentional software URB cancellation does not log an xHCI WARN");

	xhci->dev = NULL;
	xhci->op = NULL;
	free(dev);
}

static void event_driven_wait_test(xhci_controller *xhci, xhci_device *xdev)
{
	xhci_ring *ring = &xdev->endpoints[1].ring;
	struct event_wait_fixture *fixture = zalloc(sizeof(*fixture));
	task_info_snapshot *info = zalloc(sizeof(*info));
	uint32_t regs[8] = { 0 };
	xhci_trb pending_slot = { 0 };
	task *worker = NULL;
	uint64_t before_switches;

	if (!check(fixture && info, "allocate event-driven wait selftest state"))
		goto out;
	xhci->op = (uint8_t *)regs;
	xhci->running = true;
	xhci->dead = false;
	xhci->irq.registered = true;
	xhci->irq_enabled = true;
	xhci->irq_observed = true;
	xhci->irq_polling_fallback = false;
	xhci->hcd.event_wait = (wait_queue)wait_queue_initiator("xhci-transfer-wait");
	spinlock_init(&xhci->hcd.notifier_lock);
	xhci->hcd.event_admission = true;
	__atomic_store_n(&xhci->hcd.event_notifiers, 0, __ATOMIC_RELEASE);
	xhci->pending_events = &pending_slot;
	xhci->pending_event_count = 0;
	xhci->pending_event_capacity = 1;

	fixture->xhci = xhci;
	fixture->xdev = xdev;
	fixture->ring = ring;
	usb_init_urb(&fixture->urb);
	completion_init(&fixture->done, "xhci-event-wait-done");

	worker = task_create_kernel_ex("xhci-event-wait", event_wait_worker,
				       fixture, TASK_PRIORITY_DEFAULT, false);
	if (!check(worker != NULL, "create event-driven xHCI wait worker"))
		goto out;
	if (!check(!task_start(worker), "start event-driven xHCI wait worker")) {
		task_free(worker);
		worker = NULL;
		goto out;
	}
	check(wait_worker_parked(worker, info),
	      "event-driven USB_NO_TIMEOUT waiter parks uninterruptibly");
	before_switches = info->switches;
	task_msleep(50);
	check(task_info_get_task(worker, info) == 0 &&
	      info->switches == before_switches && !fixture->done.done,
	      "idle USB_NO_TIMEOUT xHCI waiter causes zero CPU wakeups");

	if (!mutex_lock_uninterruptible(&xhci->event_lock)) {
		xhci->pending_events[0] = (xhci_trb){
			.parameter_lo = (uint32_t)ring->dma,
			.parameter_hi = (uint32_t)(ring->dma >> 32),
			.status = (uint32_t)XHCI_COMP_SUCCESS << 24,
			.control = XHCI_TRB_TYPE(XHCI_TRB_TRANSFER_EVENT) |
				   ((uint32_t)xdev->slot_id << 24) |
				   (3U << 16) | XHCI_TRB_CYCLE,
		};
		xhci->pending_event_count = 1;
		mutex_unlock(&xhci->event_lock);
	}
	usb_hcd_notify_event(&xhci->hcd, false);
	check(!selftest_wait_completion(&fixture->done),
	      "event notification wakes a parked USB_NO_TIMEOUT waiter");
	check(!task_join(worker, NULL), "join event-woken xHCI waiter");
	worker = NULL;
	check(fixture->result == 0 &&
	      XHCI_TRB_GET_TYPE(fixture->event.control) == XHCI_TRB_TRANSFER_EVENT &&
	      XHCI_TRB_CC(fixture->event.status) == XHCI_COMP_SUCCESS,
	      "event-woken xHCI waiter receives the matching transfer event");

	memzero(&fixture->event, sizeof(fixture->event));
	usb_init_urb(&fixture->urb);
	completion_init(&fixture->done, "xhci-event-cancel-done");
	xhci->pending_event_count = 0;
	worker = task_create_kernel_ex("xhci-event-cancel", event_wait_worker,
				       fixture, TASK_PRIORITY_DEFAULT, false);
	if (!check(worker != NULL, "create cancellable xHCI wait worker"))
		goto out;
	if (!check(!task_start(worker), "start cancellable xHCI wait worker")) {
		task_free(worker);
		worker = NULL;
		goto out;
	}
	check(wait_worker_parked(worker, info),
	      "cancellable USB_NO_TIMEOUT waiter parks before cancellation");
	__atomic_store_n(&fixture->urb.cancel_requested, true, __ATOMIC_RELEASE);
	usb_hcd_notify_event(&xhci->hcd, false);
	check(!selftest_wait_completion(&fixture->done),
	      "URB cancellation wakes a parked USB_NO_TIMEOUT waiter");
	check(!task_join(worker, NULL), "join cancelled xHCI waiter");
	worker = NULL;
	check(fixture->result == ECANCELED,
	      "cancelled USB_NO_TIMEOUT waiter returns ECANCELED");

	memzero(&fixture->event, sizeof(fixture->event));
	usb_init_urb(&fixture->urb);
	completion_init(&fixture->done, "xhci-event-stop-done");
	xhci->hcd.bus.registered = true;
	xhci->pending_event_count = 0;
	worker = task_create_kernel_ex("xhci-event-stop", event_wait_worker,
				       fixture, TASK_PRIORITY_DEFAULT, false);
	if (!check(worker != NULL, "create stoppable xHCI wait worker"))
		goto out;
	if (!check(!task_start(worker), "start stoppable xHCI wait worker")) {
		task_free(worker);
		worker = NULL;
		goto out;
	}
	check(wait_worker_parked(worker, info),
	      "stoppable USB_NO_TIMEOUT waiter parks before controller stop");
	xhci_mark_stopped(xhci);
	check(!selftest_wait_completion(&fixture->done),
	      "xhci_mark_stopped wakes a parked USB_NO_TIMEOUT waiter");
	check(!task_join(worker, NULL), "join stopped xHCI waiter");
	worker = NULL;
	check(fixture->result == ENODEV,
	      "stopped controller waiter returns ENODEV");
out:
	if (worker) {
		__atomic_store_n(&fixture->urb.cancel_requested, true, __ATOMIC_RELEASE);
		usb_hcd_notify_event(&xhci->hcd, false);
		(void)task_join(worker, NULL);
	}
	xhci->hcd.bus.registered = false;
	xhci->pending_events = NULL;
	xhci->pending_event_count = 0;
	xhci->pending_event_capacity = 0;
	xhci->irq.registered = false;
	xhci->irq_enabled = false;
	xhci->irq_observed = false;
	xhci->irq_polling_fallback = false;
	xhci->op = NULL;
	free(info);
	free(fixture);
}

static void irq_unproven_fallback_test(xhci_controller *xhci, xhci_device *xdev)
{
	xhci_ring *ring = &xdev->endpoints[1].ring;
	struct event_wait_fixture *fixture = zalloc(sizeof(*fixture));
	task_info_snapshot *info = zalloc(sizeof(*info));
	device *dev = zalloc(sizeof(*dev));
	xhci_trb *event_trbs = NULL;
	dma_addr_t event_dma = 0;
	uint8_t *runtime = zalloc(0x40);
	uint32_t regs[8] = { 0 };
	task *worker = NULL;
	log_state before_log;

	if (!check(fixture && info && dev && runtime,
		   "allocate unproven-IRQ fallback selftest state"))
		goto out;
	strlcpy(dev->id, "xhci-irq-fallback", sizeof(dev->id));
	event_trbs = dma_alloc_coherent(dev, PAGE_SIZE, &event_dma);
	if (!check(event_trbs != NULL, "allocate coherent event ring for fallback test"))
		goto out;
	memzero(event_trbs, PAGE_SIZE);
	xhci->dev = dev;
	xhci->op = (uint8_t *)regs;
	xhci->runtime = runtime;
	xhci->running = true;
	xhci->dead = false;
	xhci->irq.registered = true;
	xhci->irq_enabled = true;
	xhci->irq_observed = false;
	xhci->irq_polling_fallback = false;
	xhci->event_ring.trbs = event_trbs;
	xhci->event_ring.dma = event_dma;
	xhci->event_ring.count = XHCI_TRBS_PER_RING - 1U;
	xhci->event_ring.dequeue = 0;
	xhci->event_ring.cycle = 1;
	xhci->hcd.event_wait = (wait_queue)wait_queue_initiator("xhci-fallback-wait");
	spinlock_init(&xhci->hcd.notifier_lock);
	xhci->hcd.event_admission = true;
	__atomic_store_n(&xhci->hcd.event_notifiers, 0, __ATOMIC_RELEASE);

	fixture->xhci = xhci;
	fixture->xdev = xdev;
	fixture->ring = ring;
	usb_init_urb(&fixture->urb);
	completion_init(&fixture->done, "xhci-fallback-done-1");

	log_state_get(&before_log);
	worker = task_create_kernel_ex("xhci-irq-fallback", event_wait_worker,
				       fixture, TASK_PRIORITY_DEFAULT, false);
	if (!check(worker != NULL, "create unproven-IRQ xHCI wait worker"))
		goto out;
	if (!check(!task_start(worker), "start unproven-IRQ xHCI wait worker")) {
		task_free(worker);
		worker = NULL;
		goto out;
	}
	check(wait_worker_parked(worker, info),
	      "unproven-IRQ USB_NO_TIMEOUT waiter enters bounded sleep");
	/* Post the completion to the hardware event ring without firing any IRQ. */
	event_trbs[0] = (xhci_trb){
		.parameter_lo = (uint32_t)ring->dma,
		.parameter_hi = (uint32_t)(ring->dma >> 32),
		.status = (uint32_t)XHCI_COMP_SUCCESS << 24,
		.control = XHCI_TRB_TYPE(XHCI_TRB_TRANSFER_EVENT) |
			   ((uint32_t)xdev->slot_id << 24) |
			   (3U << 16) | XHCI_TRB_CYCLE,
	};
	check(!selftest_wait_completion(&fixture->done),
	      "unproven-IRQ waiter completes via bounded polling fallback instead of hanging");
	check(!task_join(worker, NULL), "join unproven-IRQ fallback worker");
	worker = NULL;
	check(fixture->result == 0 && !xhci->irq_observed && xhci->irq_polling_fallback,
	      "dropped IRQ latches polling fallback while keeping irq_observed false");
	check(count_warnings_since(&before_log,
				   "xHCI interrupt delivery not observed; falling back to polling") == 1U,
	      "polling fallback logs a single WARN on first missed IRQ");

	/* Second transfer in fallback mode must complete without repeating WARN. */
	memzero(&fixture->event, sizeof(fixture->event));
	usb_init_urb(&fixture->urb);
	completion_init(&fixture->done, "xhci-fallback-done-2");
	log_state_get(&before_log);
	worker = task_create_kernel_ex("xhci-irq-fallback-2", event_wait_worker,
				       fixture, TASK_PRIORITY_DEFAULT, false);
	if (!check(worker != NULL, "create second fallback xHCI wait worker"))
		goto out;
	if (!check(!task_start(worker), "start second fallback xHCI wait worker")) {
		task_free(worker);
		worker = NULL;
		goto out;
	}
	check(wait_worker_parked(worker, info),
	      "second fallback waiter parks before hardware event arrives");
	event_trbs[1] = (xhci_trb){
		.parameter_lo = (uint32_t)ring->dma,
		.parameter_hi = (uint32_t)(ring->dma >> 32),
		.status = (uint32_t)XHCI_COMP_SUCCESS << 24,
		.control = XHCI_TRB_TYPE(XHCI_TRB_TRANSFER_EVENT) |
			   ((uint32_t)xdev->slot_id << 24) |
			   (3U << 16) | XHCI_TRB_CYCLE,
	};
	check(!selftest_wait_completion(&fixture->done),
	      "second transfer completes cleanly in polling fallback mode");
	check(!task_join(worker, NULL), "join second fallback xHCI worker");
	worker = NULL;
	check(fixture->result == 0 &&
	      count_warnings_since(&before_log, "falling back to polling") == 0U,
	      "polling fallback warning is logged only once");
out:
	if (worker) {
		__atomic_store_n(&fixture->urb.cancel_requested, true, __ATOMIC_RELEASE);
		usb_hcd_notify_event(&xhci->hcd, false);
		(void)task_join(worker, NULL);
	}
	memzero(&xhci->event_ring, sizeof(xhci->event_ring));
	xhci->dev = NULL;
	xhci->op = NULL;
	xhci->runtime = NULL;
	xhci->irq.registered = false;
	xhci->irq_enabled = false;
	xhci->irq_observed = false;
	xhci->irq_polling_fallback = false;
	free(runtime);
	if (event_trbs)
		dma_free_coherent(dev, PAGE_SIZE, event_trbs, event_dma);
	free(dev);
	free(info);
	free(fixture);
}

static void pending_event_backlog_test(xhci_controller *xhci, xhci_device *xdev)
{
	xhci_ring *ring = &xdev->endpoints[1].ring;
	xhci_trb *event_trbs = NULL;
	dma_addr_t event_dma = 0;
	uint8_t *runtime = zalloc(0x40);
	xhci_trb fixed_pending[2] = { 0 };
	xhci_trb matched = { 0 };
	int r;

	event_trbs = dma_alloc_coherent(xhci->dev, PAGE_SIZE, &event_dma);
	if (!check(event_trbs && runtime, "allocate pending-event backlog selftest state"))
		goto out;
	memzero(event_trbs, PAGE_SIZE);
	xhci->runtime = runtime;
	xhci->running = true;
	xhci->dead = false;
	xhci->hcd.event_wait = (wait_queue)wait_queue_initiator("xhci-backlog-wait");
	spinlock_init(&xhci->hcd.notifier_lock);
	xhci->hcd.event_admission = true;
	__atomic_store_n(&xhci->hcd.event_notifiers, 0, __ATOMIC_RELEASE);

	/* Dynamic growth when pending_events is controller-owned. */
	xhci->pending_events = zalloc(sizeof(xhci_trb) * 2U);
	if (!check(xhci->pending_events != NULL, "allocate initial owned pending_events"))
		goto out;
	xhci->pending_event_capacity = 2U;
	xhci->pending_event_count = 0;
	xhci->pending_events_owned = true;
	xhci->event_ring.trbs = event_trbs;
	xhci->event_ring.dma = event_dma;
	xhci->event_ring.count = XHCI_TRBS_PER_RING - 1U;
	xhci->event_ring.dequeue = 0;
	xhci->event_ring.cycle = 1;
	for (unsigned int i = 0; i < 4U; i++) {
		event_trbs[i] = (xhci_trb){
			.parameter_lo = (uint32_t)(ring->dma + i * 0x10U),
			.parameter_hi = (uint32_t)(ring->dma >> 32),
			.status = (uint32_t)XHCI_COMP_SUCCESS << 24,
			.control = XHCI_TRB_TYPE(XHCI_TRB_TRANSFER_EVENT) |
				   (5U << 24) | (7U << 16) | XHCI_TRB_CYCLE,
		};
	}
	r = xhci_collect_events(xhci);
	check(r == 0 && xhci->running && xhci->pending_event_count == 4U &&
	      xhci->pending_event_capacity >= 4U,
	      "owned pending_events grows for unrelated backlog without stopping controller");
	free(xhci->pending_events);
	xhci->pending_events = NULL;
	xhci->pending_event_count = 0;
	xhci->pending_event_capacity = 0;
	xhci->pending_events_owned = false;

	/* Fixed-capacity backpressure keeps controller running and leaves unread TRBs on ring. */
	memzero(event_trbs, PAGE_SIZE);
	xhci->event_ring.dequeue = 0;
	xhci->event_ring.cycle = 1;
	xhci->pending_events = fixed_pending;
	xhci->pending_event_capacity = ARRAY_SIZE(fixed_pending);
	xhci->pending_event_count = 0;
	xhci->pending_events_owned = false;
	for (unsigned int i = 0; i < 2U; i++) {
		event_trbs[i] = (xhci_trb){
			.parameter_lo = (uint32_t)(ring->dma + i * 0x10U),
			.parameter_hi = (uint32_t)(ring->dma >> 32),
			.status = (uint32_t)XHCI_COMP_SUCCESS << 24,
			.control = XHCI_TRB_TYPE(XHCI_TRB_TRANSFER_EVENT) |
				   (5U << 24) | (7U << 16) | XHCI_TRB_CYCLE,
		};
	}
	event_trbs[2] = (xhci_trb){
		.parameter_lo = (uint32_t)ring->dma,
		.parameter_hi = (uint32_t)(ring->dma >> 32),
		.status = (uint32_t)XHCI_COMP_SUCCESS << 24,
		.control = XHCI_TRB_TYPE(XHCI_TRB_TRANSFER_EVENT) |
			   ((uint32_t)xdev->slot_id << 24) | (3U << 16) | XHCI_TRB_CYCLE,
	};
	r = xhci_collect_events(xhci);
	check(r == 0 && xhci->running && xhci->pending_event_count == 2U &&
	      xhci->event_ring.dequeue == 2U,
	      "full pending_events applies backpressure without stopping a healthy xHCI");
	r = xhci_wait_transfer(xhci, xdev->slot_id, 3, ring->dma,
			       ring, ring->dma, ring->dma, &matched, NULL, 100);
	check(r == 0 && xhci->running && xhci->event_ring.dequeue == 3U &&
	      XHCI_TRB_CC(matched.status) == XHCI_COMP_SUCCESS,
	      "waiter still consumes its matching hardware event while pending_events is full");
out:
	if (xhci->pending_events_owned)
		free(xhci->pending_events);
	xhci->pending_events = NULL;
	xhci->pending_event_count = 0;
	xhci->pending_event_capacity = 0;
	xhci->pending_events_owned = false;
	memzero(&xhci->event_ring, sizeof(xhci->event_ring));
	xhci->runtime = NULL;
	free(runtime);
	if (event_trbs)
		dma_free_coherent(xhci->dev, PAGE_SIZE, event_trbs, event_dma);
}

struct transfer_case {
	const char *name;
	unsigned int first, pointer;
	uint32_t status, control;
	size_t requested;
	int error;
	size_t actual;
	bool completed, running;
};

static const struct transfer_case cases[] = {
	{ "status stall with undefined residual", 0x40, 0x50,
	  0x0601fff0, 0x02018001, 18, EPIPE, 0, true, true },
	{ "no-data status stall", 0x50, 0x50,
	  0x0601fff0, 0x02018001, 0, EPIPE, 0, true, true },
	{ "status stall with zero residual", 0x40, 0x50,
	  0x06000000, 0x02018001, 18, EPIPE, 0, true, true },
	{ "event data cannot identify a status TRB", 0x40, 0x50,
	  0x0601fff0, 0x02018005, 18, EPROTO, 0, false, false },
	{ "unaligned status pointer", 0x40, 0x53,
	  0x0601fff0, 0x02018001, 18, EPROTO, 0, false, false },
	{ "stall outside the submitted TD", 0x40, 0x30,
	  0x0601fff0, 0x02018001, 18, EPROTO, 0, false, false },
	{ "data stage retains residual validation", 0x40, 0x40,
	  0x0601fff0, 0x02018001, 18, EPROTO, 0, false, false },
	{ "data stall with a valid residual", 0x40, 0x40,
	  0x06000012, 0x02018001, 18, EPIPE, 0, true, true },
	{ "success retains status residual validation", 0x40, 0x50,
	  0x0101fff0, 0x02018001, 18, EPROTO, 0, false, false },
	{ "successful control transfer", 0x40, 0x50,
	  0x01000000, 0x02018001, 18, 0, 18, true, true },
	{ "short control data event in its TD", 0x40, 0x40,
	  0x0d00000e, 0x02018001, 18, 0, 4, true, true },
};

static void transfer_case(xhci_controller *xhci, xhci_device *xdev,
			  const struct transfer_case *test)
{
	xhci_ring *ring = &xdev->endpoints[1].ring;
	xhci_trb event = {
		.parameter_lo = (uint32_t)(ring->dma + test->pointer),
		.parameter_hi = (uint32_t)(ring->dma >> 32),
		.status = test->status,
		.control = test->control,
	};
	size_t actual = 0;
	bool completed = false;
	int error;

	memzero(ring->trbs, PAGE_SIZE);
	ring->trbs[4] = (xhci_trb){ 0xa77bc000, 0, 0x12, 0x10c15 };
	ring->trbs[5] = (xhci_trb){ 0, 0, 0, 0x1021 };
	xhci->running = true;
	xhci->pending_events = &event;
	xhci->pending_event_count = 1;
	error = xhci_wait_td(xhci, xdev, ring, 1, ring->dma + test->first,
			     ring->dma + 0x50, ring->dma + 0x50, test->requested,
			     &actual, &completed, NULL, USB_DEFAULT_TIMEOUT_MS);
	check(error == test->error, test->name);
	check(actual == test->actual && completed == test->completed,
	      "TD length and completion ownership match the completion code");
	check(xhci->running == test->running,
	      "a device stall preserves the controller and malformed TDs stop it");
	check(!xhci->pending_event_count,
	      "the real matching pending event completed without register access");
	xhci->pending_events = NULL;
}

static int selftest(void)
{
	xhci_controller *xhci = zalloc(sizeof(*xhci));
	xhci_device *xdev = zalloc(sizeof(*xdev));
	xhci_ring *ring = xdev ? &xdev->endpoints[1].ring : NULL;

	passed = 0;
	failed = 0;
	if (!check(xhci && xdev, "allocate isolated controller and device state"))
		goto done;
	ring->trbs = zalloc(PAGE_SIZE);
	if (!check(ring->trbs, "allocate a software-only transfer ring"))
		goto done;
	ring->dma = 0xa77ba000;
	ring->count = XHCI_TRBS_PER_RING - 1U;
	ring->enqueue = 6;
	ring->cycle = 1;
	xdev->slot_id = 2;
	mutex_init(&xhci->event_lock, "xhci-transfer-events");
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++)
		transfer_case(xhci, xdev, &cases[i]);
	warn_policy_tests(xhci, xdev);
	event_driven_wait_test(xhci, xdev);
	irq_unproven_fallback_test(xhci, xdev);
	pending_event_backlog_test(xhci, xdev);
done:
	if (ring)
		free(ring->trbs);
	free(xdev);
	free(xhci);
	log_info("xHCI transfer self test done: %u passed, %u failed", passed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(xhci_transfer, "xhci-transfer",
			 "Transfer completion validation and stall isolation",
			 selftest, SELFTEST_DEFAULT);
