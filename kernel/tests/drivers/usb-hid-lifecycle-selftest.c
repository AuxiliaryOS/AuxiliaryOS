/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "usb-hid-lifecycle-test"
#include <defines.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/core/log.h>
#include <kernel/interaction/input/input.h>
#include <kernel/task/sync.h>
#include <kernel/task/task.h>
#include <kernel/tests/selftest.h>
#include <kernel/usb/usb.h>
#include "../../drivers/usb/core/usb-internal.h"
#include "../../drivers/interaction/input/hid/hid.h"

#ifdef CONFIG_FULL_SELFTEST
extern void usb_hid_keyboard_set_start_fail_count(unsigned count);
#endif

#define HID_REQ_SET_PROTOCOL 0x0bU

static unsigned int passed, failed;

static bool check(bool ok, const char *what)
{
	if (ok)
		passed++;
	else
		failed++, log_error("FAIL: %s", what);
	return ok;
}

/* Boot keyboard device: interface class HID, subclass Boot, protocol Keyboard. */
static const uint8_t kbd_device_desc[] = {
	18, USB_DT_DEVICE, 0x00, 0x02, 0, 0, 0, 64,
	0xfe, 0xca, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 1,
};

static const uint8_t kbd_config_desc[] = {
	9, USB_DT_CONFIG, 34, 0, 1, 1, 0, USB_CONFIG_ATT_ONE, 50,
	9, USB_DT_INTERFACE, 0, 0, 1, USB_CLASS_HID,
	USB_INTERFACE_SUBCLASS_BOOT, USB_INTERFACE_PROTOCOL_KEYBOARD, 0,
	9, USB_DT_HID, 0x11, 0x01, 0, 1, USB_DT_REPORT, 23, 0,
	7, USB_DT_ENDPOINT, 0x81, USB_ENDPOINT_XFER_INT, 8, 0, 10,
};

/* Generic HID device: interface class HID, subclass 0, protocol 0. */
static const uint8_t generic_device_desc[] = {
	18, USB_DT_DEVICE, 0x00, 0x02, 0, 0, 0, 64,
	0xfe, 0xca, 0x02, 0x00, 0x00, 0x01, 0, 0, 0, 1,
};

static const uint8_t generic_config_desc[] = {
	9, USB_DT_CONFIG, 34, 0, 1, 1, 0, USB_CONFIG_ATT_ONE, 50,
	9, USB_DT_INTERFACE, 0, 0, 1, USB_CLASS_HID, 0, 0, 0,
	9, USB_DT_HID, 0x11, 0x01, 0, 1, USB_DT_REPORT, 23, 0,
	7, USB_DT_ENDPOINT, 0x81, USB_ENDPOINT_XFER_INT, 8, 0, 10,
};

/* Minimal 1-byte button input report descriptor (23 bytes). */
static const uint8_t generic_report_desc[] = {
	0x05, 0x01,       /* Usage Page (Generic Desktop) */
	0x09, 0x04,       /* Usage (Joystick) */
	0xa1, 0x01,       /* Collection (Application) */
	0x05, 0x09,       /*   Usage Page (Button) */
	0x19, 0x01,       /*   Usage Minimum (1) */
	0x29, 0x08,       /*   Usage Maximum (8) */
	0x15, 0x00,       /*   Logical Minimum (0) */
	0x25, 0x01,       /*   Logical Maximum (1) */
	0x75, 0x01,       /*   Report Size (1) */
	0x95, 0x08,       /*   Report Count (8) */
	0x81, 0x02,       /*   Input (Data,Var,Abs) */
	0xc0,             /* End Collection */
};
static_assert(sizeof(generic_report_desc) == 23, "generic_report_desc length mismatch");

struct hid_mock_hcd {
	usb_hcd hcd;
	device dev;
	bool generic_mode;
	int reset_error;
	int set_idle_error;
	unsigned int int_submits;
	unsigned int int_active;
	unsigned int int_canceled;
	unsigned int no_timeout_seen;
	unsigned int set_idle_calls;
	unsigned int set_protocol_calls;
	uint8_t next_report[8];
	size_t next_report_len;
	bool report_pending;
	spinlock lock;
};

struct key_observer {
	const char *target_name;
	unsigned int key_a_presses;
	unsigned int disconnects;
};

static bool observer_match(input_dev *dev, void *data)
{
	struct key_observer *obs = data;

	return dev && dev->name && strstr(dev->name, obs->target_name) != NULL;
}

static void observer_disconnect(input_dev *dev, void *data)
{
	struct key_observer *obs = data;

	(void)dev;
	__atomic_add_fetch(&obs->disconnects, 1U, __ATOMIC_RELEASE);
}

static void observer_event(input_dev *dev, unsigned int type, unsigned int code,
			   int value, void *data)
{
	struct key_observer *obs = data;

	(void)dev;
	if (type == EV_KEY && code == KEY_A && value == 1)
		__atomic_add_fetch(&obs->key_a_presses, 1U, __ATOMIC_RELEASE);
}

static int mock_copy(usb_urb *urb, const void *data, size_t len)
{
	size_t count = MIN(len, urb->transfer_buffer_length);

	if (count)
		memcpy(urb->transfer_buffer, data, count);
	urb->actual_length = count;
	return 0;
}

static int mock_start(usb_hcd *hcd)
{
	(void)hcd;
	return 0;
}

static void mock_stop(usb_hcd *hcd)
{
	(void)hcd;
}

static int mock_reset_device(usb_hcd *hcd, usb_device *udev)
{
	struct hid_mock_hcd *mock = hcd->data;

	if (!udev->registered)
		return 0;
	return __atomic_load_n(&mock->reset_error, __ATOMIC_ACQUIRE);
}

static int mock_control(struct hid_mock_hcd *mock, usb_urb *urb)
{
	usb_ctrlrequest *setup = &urb->setup_packet;
	uint16_t value = usb_get_le16(&setup->wValue);

	if (setup->bRequest == USB_REQ_GET_DESCRIPTOR) {
		switch (value >> 8) {
		case USB_DT_DEVICE:
			return mock->generic_mode
				? mock_copy(urb, generic_device_desc, sizeof(generic_device_desc))
				: mock_copy(urb, kbd_device_desc, sizeof(kbd_device_desc));
		case USB_DT_CONFIG:
			return mock->generic_mode
				? mock_copy(urb, generic_config_desc, sizeof(generic_config_desc))
				: mock_copy(urb, kbd_config_desc, sizeof(kbd_config_desc));
		case USB_DT_REPORT:
			return mock_copy(urb, generic_report_desc, sizeof(generic_report_desc));
		default:
			return EPIPE;
		}
	}
	if (setup->bRequest == USB_REQ_SET_ADDRESS ||
	    setup->bRequest == USB_REQ_SET_CONFIGURATION)
		return 0;
	if ((setup->bRequestType & USB_TYPE_MASK) == USB_TYPE_CLASS) {
		if (setup->bRequest == HID_REQ_SET_PROTOCOL) {
			__atomic_add_fetch(&mock->set_protocol_calls, 1U, __ATOMIC_RELEASE);
			return 0;
		}
		if (setup->bRequest == HID_REQ_SET_IDLE) {
			__atomic_add_fetch(&mock->set_idle_calls, 1U, __ATOMIC_RELEASE);
			return __atomic_load_n(&mock->set_idle_error, __ATOMIC_ACQUIRE);
		}
	}
	return EPIPE;
}

static int mock_interrupt(struct hid_mock_hcd *mock, usb_urb *urb)
{
	int r = 0;

	__atomic_add_fetch(&mock->int_submits, 1U, __ATOMIC_RELEASE);
	if (urb->timeout_ms == USB_NO_TIMEOUT)
		__atomic_add_fetch(&mock->no_timeout_seen, 1U, __ATOMIC_RELEASE);
	__atomic_add_fetch(&mock->int_active, 1U, __ATOMIC_RELEASE);
	while (true) {
		uint64_t generation = __atomic_load_n(&mock->hcd.event_wait.generation,
						      __ATOMIC_ACQUIRE);
		bool have_report = false;
		uint8_t local[8] = { 0 };
		size_t local_len = 0;

		spinlock_lock(&mock->lock);
		if (mock->report_pending) {
			local_len = MIN(mock->next_report_len, sizeof(local));
			memcpy(local, mock->next_report, local_len);
			mock->report_pending = false;
			have_report = true;
		}
		spinlock_unlock(&mock->lock);
		if (have_report) {
			r = mock_copy(urb, local, local_len);
			break;
		}
		if (usb_urb_cancelled(urb)) {
			__atomic_add_fetch(&mock->int_canceled, 1U, __ATOMIC_RELEASE);
			r = ECANCELED;
			break;
		}
		wait_queue_entry entry;
		if (wait_queue_prepare_uninterruptible(&entry, &mock->hcd.event_wait,
						       0, false) == 0) {
			bool cancel = usb_urb_cancelled(urb);
			bool ready;

			spinlock_lock(&mock->lock);
			ready = mock->report_pending;
			spinlock_unlock(&mock->lock);
			if (cancel || ready ||
			    __atomic_load_n(&mock->hcd.event_wait.generation,
					    __ATOMIC_ACQUIRE) != generation) {
				wait_queue_cancel_prepared();
				continue;
			}
			(void)wait_queue_sleep_prepared();
			continue;
		}
		task_msleep(1);
	}
	__atomic_sub_fetch(&mock->int_active, 1U, __ATOMIC_RELEASE);
	return r;
}

static int mock_submit_urb(usb_hcd *hcd, usb_urb *urb)
{
	struct hid_mock_hcd *mock = hcd->data;

	if (urb->type == USB_TRANSFER_CONTROL)
		return mock_control(mock, urb);
	if (urb->type == USB_TRANSFER_INTERRUPT)
		return mock_interrupt(mock, urb);
	return ENOTSUP;
}

static const usb_hcd_ops mock_hcd_ops = {
	.start = mock_start,
	.stop = mock_stop,
	.submit_urb = mock_submit_urb,
	.reset_device = mock_reset_device,
	.parallel_urbs = true,
};

static bool wait_int_active(struct hid_mock_hcd *mock, unsigned int min_submits)
{
	selftest_wait_while(__atomic_load_n(&mock->int_active, __ATOMIC_ACQUIRE) == 0 ||
			    __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE) < min_submits)
		task_msleep(1);
	return __atomic_load_n(&mock->int_active, __ATOMIC_ACQUIRE) != 0 &&
	       __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE) >= min_submits;
}

static void inject_report(struct hid_mock_hcd *mock, const uint8_t *data, size_t len)
{
	spinlock_lock(&mock->lock);
	memcpy(mock->next_report, data, MIN(len, sizeof(mock->next_report)));
	mock->next_report_len = MIN(len, sizeof(mock->next_report));
	mock->report_pending = true;
	spinlock_unlock(&mock->lock);
	usb_hcd_notify_event(&mock->hcd, false);
}

static void test_keyboard_lifecycle(void)
{
	struct hid_mock_hcd *mock = zalloc(sizeof(*mock));
	struct key_observer obs = { .target_name = "cafe:0001" };
	input_handler handler = {
		.match = observer_match,
		.disconnect = observer_disconnect,
		.event = observer_event,
		.data = &obs,
	};
	usb_device *udev = NULL;
	usb_interface *intf = NULL;
	bool hcd_registered = false;
	bool handler_registered = false;
	unsigned int submits_before;
	static const uint8_t key_a_down[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };
	static const uint8_t key_up[8] = { 0 };
	int claim_owner = 0;
	int r;

	if (!check(mock != NULL, "allocate mock parallel HCD for USB HID keyboard"))
		return;
	spinlock_init(&mock->lock);
	strlcpy(mock->dev.id, "usb-hid-kbd-mock", sizeof(mock->dev.id));
	mock->hcd.ops = &mock_hcd_ops;
	mock->hcd.dev = &mock->dev;
	mock->hcd.data = mock;
	strlcpy(mock->hcd.bus.name, "usb-hid-kbd-mock", sizeof(mock->hcd.bus.name));

	if (!check(!input_register_handler(&handler), "register input observer for keyboard"))
		goto out;
	handler_registered = true;
	if (!check(!usb_register_hcd(&mock->hcd), "register parallel_urbs mock HCD"))
		goto out;
	hcd_registered = true;
	if (!check(!usb_enumerate_device(&mock->hcd, NULL, 1, USB_SPEED_FULL, &udev) && udev,
		   "enumerate boot keyboard on parallel_urbs mock HCD"))
		goto out;
	intf = usb_find_interface(udev, 0);
	if (!check(intf && intf->driver && !strcmp(intf->driver->name, "usb-hid-keyboard"),
		   "bind real usb-hid-keyboard driver"))
		goto out;
	check(wait_int_active(mock, 1U) &&
	      __atomic_load_n(&mock->no_timeout_seen, __ATOMIC_ACQUIRE) >= 1U,
	      "usb-hid-keyboard submits persistent USB_NO_TIMEOUT interrupt IN URB");

	/* MUST 3: aborted usb_disconnect_interface must invoke pre_disconnect_abort. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	spinlock_lock(&usb_lock);
	udev->configuration_readers++;
	udev->configuration_reader_owner = NULL;
	spinlock_unlock(&usb_lock);
	r = usb_disconnect_interface(intf);
	spinlock_lock(&usb_lock);
	udev->configuration_readers--;
	spinlock_unlock(&usb_lock);
	check(r == EBUSY && intf->driver != NULL,
	      "usb_disconnect_interface aborts with EBUSY while configuration reader is active");
	check(wait_int_active(mock, submits_before + 1U),
	      "pre_disconnect_abort unpoisons URB and restarts keyboard worker after aborted disconnect");

	inject_report(mock, key_a_down, sizeof(key_a_down));
	selftest_wait_while(__atomic_load_n(&obs.key_a_presses, __ATOMIC_ACQUIRE) < 1U)
		task_msleep(1);
	check(__atomic_load_n(&obs.key_a_presses, __ATOMIC_ACQUIRE) == 1U,
	      "keyboard still delivers key events after aborted usb_disconnect_interface");
	inject_report(mock, key_up, sizeof(key_up));
	check(wait_int_active(mock, submits_before + 3U),
	      "keyboard worker returns to idle wait after key release");

	/* MUST 3: aborted usb_disconnect_claim_interface also invokes pre_disconnect_abort. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	spinlock_lock(&usb_lock);
	udev->configuration_readers++;
	udev->configuration_reader_owner = NULL;
	spinlock_unlock(&usb_lock);
	r = usb_disconnect_claim_interface(intf, &claim_owner, false, false, "", 0);
	spinlock_lock(&usb_lock);
	udev->configuration_readers--;
	spinlock_unlock(&usb_lock);
	check(r == EBUSY && intf->driver != NULL && intf->claim_owner == NULL,
	      "aborted usb_disconnect_claim_interface clears claim and leaves driver bound");
	check(wait_int_active(mock, submits_before + 1U),
	      "aborted usb_disconnect_claim_interface restarts keyboard worker via pre_disconnect_abort");

	/* SHOULD 1: failed usb_reset_device on a live device still recovers input. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	__atomic_store_n(&mock->reset_error, EIO, __ATOMIC_RELEASE);
	r = usb_reset_device(udev);
	__atomic_store_n(&mock->reset_error, 0, __ATOMIC_RELEASE);
	check(r == EIO, "failed usb_reset_device propagates HCD reset error");
	check(wait_int_active(mock, submits_before + 1U),
	      "keyboard recovers worker after failed reset on a still-registered device");
	inject_report(mock, key_a_down, sizeof(key_a_down));
	selftest_wait_while(__atomic_load_n(&obs.key_a_presses, __ATOMIC_ACQUIRE) < 2U)
		task_msleep(1);
	check(__atomic_load_n(&obs.key_a_presses, __ATOMIC_ACQUIRE) == 2U,
	      "keyboard continues delivering keys after failed reset recovery");
	inject_report(mock, key_up, sizeof(key_up));
	check(wait_int_active(mock, submits_before + 3U),
	      "keyboard returns to idle wait before reset reinit failure test");

	/* SHOULD 3: failing SET_IDLE in reset_complete propagates error and keeps worker stopped. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	__atomic_store_n(&mock->set_idle_error, EIO, __ATOMIC_RELEASE);
	r = usb_reset_device(udev);
	__atomic_store_n(&mock->set_idle_error, 0, __ATOMIC_RELEASE);
	check(r == EIO, "usb_reset_device propagates SET_IDLE error from keyboard reset_complete");
	task_msleep(20);
	check(__atomic_load_n(&mock->int_active, __ATOMIC_ACQUIRE) == 0 &&
	      __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE) == submits_before,
	      "keyboard leaves worker stopped and URB poisoned when reset reinit fails");

	/* A later aborted disconnect must NOT resurrect a worker stopped by failed reset_complete. */
	spinlock_lock(&usb_lock);
	udev->configuration_readers++;
	udev->configuration_reader_owner = NULL;
	spinlock_unlock(&usb_lock);
	r = usb_disconnect_interface(intf);
	spinlock_lock(&usb_lock);
	udev->configuration_readers--;
	spinlock_unlock(&usb_lock);
	task_msleep(20);
	check(r == EBUSY && __atomic_load_n(&mock->int_active, __ATOMIC_ACQUIRE) == 0 &&
	      __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE) == submits_before,
	      "aborted disconnect does not resurrect a worker intentionally stopped by failed reset");

	/* Recover via clean reset before testing pre_disconnect_abort resume failures. */
	r = usb_reset_device(udev);
	check(r == 0 && wait_int_active(mock, submits_before + 1U),
	      "clean reset restores keyboard worker before rollback-failure tests");

#ifdef CONFIG_FULL_SELFTEST
	/* SHOULD 2 (transient failure): first resume in pre_disconnect_abort fails; delayed retry recovers. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	usb_hid_keyboard_set_start_fail_count(1U);
	spinlock_lock(&usb_lock);
	udev->configuration_readers++;
	udev->configuration_reader_owner = NULL;
	spinlock_unlock(&usb_lock);
	r = usb_disconnect_interface(intf);
	spinlock_lock(&usb_lock);
	udev->configuration_readers--;
	spinlock_unlock(&usb_lock);
	check(r == EBUSY,
	      "aborted disconnect with transient worker-start failure returns EBUSY");
	check(wait_int_active(mock, submits_before + 1U),
	      "delayed retry recovers keyboard worker after transient pre_disconnect_abort resume failure");
	inject_report(mock, key_a_down, sizeof(key_a_down));
	selftest_wait_while(__atomic_load_n(&obs.key_a_presses, __ATOMIC_ACQUIRE) < 3U)
		task_msleep(1);
	check(__atomic_load_n(&obs.key_a_presses, __ATOMIC_ACQUIRE) == 3U,
	      "keyboard delivers key events after delayed pre_disconnect_abort retry recovery");
	inject_report(mock, key_up, sizeof(key_up));
	check(wait_int_active(mock, submits_before + 3U),
	      "keyboard settles back to idle wait before persistent rollback-failure test");

	/* SHOULD 2 (persistent failure): retries exhaust and driver explicitly detaches input device. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	usb_hid_keyboard_set_start_fail_count(16U);
	spinlock_lock(&usb_lock);
	udev->configuration_readers++;
	udev->configuration_reader_owner = NULL;
	spinlock_unlock(&usb_lock);
	r = usb_disconnect_interface(intf);
	spinlock_lock(&usb_lock);
	udev->configuration_readers--;
	spinlock_unlock(&usb_lock);
	selftest_wait_while(__atomic_load_n(&obs.disconnects, __ATOMIC_ACQUIRE) < 1U)
		task_msleep(1);
	usb_hid_keyboard_set_start_fail_count(0U);
	check(r == EBUSY && __atomic_load_n(&obs.disconnects, __ATOMIC_ACQUIRE) == 1U &&
	      __atomic_load_n(&mock->int_active, __ATOMIC_ACQUIRE) == 0 &&
	      __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE) == submits_before,
	      "persistent pre_disconnect_abort resume failure explicitly detaches keyboard input");
#endif
out:
#ifdef CONFIG_FULL_SELFTEST
	usb_hid_keyboard_set_start_fail_count(0U);
#endif
	if (udev)
		usb_unregister_device(udev);
	if (hcd_registered)
		check(!usb_unregister_hcd(&mock->hcd), "unregister keyboard mock HCD cleanly");
	if (handler_registered)
		input_unregister_handler(&handler);
	free(mock);
}

static void test_generic_hid_reset_error(void)
{
	struct hid_mock_hcd *mock = zalloc(sizeof(*mock));
	usb_device *udev = NULL;
	usb_interface *intf = NULL;
	bool hcd_registered = false;
	unsigned int submits_before;
	int r;

	if (!check(mock != NULL, "allocate mock parallel HCD for generic HID"))
		return;
	spinlock_init(&mock->lock);
	mock->generic_mode = true;
	strlcpy(mock->dev.id, "usb-hid-gen-mock", sizeof(mock->dev.id));
	mock->hcd.ops = &mock_hcd_ops;
	mock->hcd.dev = &mock->dev;
	mock->hcd.data = mock;
	strlcpy(mock->hcd.bus.name, "usb-hid-gen-mock", sizeof(mock->hcd.bus.name));

	if (!check(!usb_register_hcd(&mock->hcd), "register generic HID mock HCD"))
		goto out;
	hcd_registered = true;
	if (!check(!usb_enumerate_device(&mock->hcd, NULL, 1, USB_SPEED_FULL, &udev) && udev,
		   "enumerate generic HID device on parallel_urbs mock HCD"))
		goto out;
	intf = usb_find_interface(udev, 0);
	if (!check(intf && intf->driver && strcmp(intf->driver->name, "hid-generic") == 0,
		   "bind real hid-generic driver"))
		goto out;
	check(wait_int_active(mock, 1U),
	      "hid-generic starts persistent interrupt IN worker");

#ifdef CONFIG_FULL_SELFTEST
	/* SHOULD 2 (hid-generic transient failure): delayed retry recovers usbhid worker. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	usbhid_set_start_fail_count(1U);
	spinlock_lock(&usb_lock);
	udev->configuration_readers++;
	udev->configuration_reader_owner = NULL;
	spinlock_unlock(&usb_lock);
	r = usb_disconnect_interface(intf);
	spinlock_lock(&usb_lock);
	udev->configuration_readers--;
	spinlock_unlock(&usb_lock);
	check(r == EBUSY && wait_int_active(mock, submits_before + 1U),
	      "hid-generic delayed retry recovers worker after transient pre_disconnect_abort failure");
#endif

	/* SHOULD 3: usbhid_restart must propagate SET_IDLE error and keep worker stopped. */
	submits_before = __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE);
	__atomic_store_n(&mock->set_idle_error, EIO, __ATOMIC_RELEASE);
	r = usb_reset_device(udev);
	__atomic_store_n(&mock->set_idle_error, 0, __ATOMIC_RELEASE);
	check(r == EIO, "usbhid_restart propagates SET_IDLE error from hid-generic reset_complete");
	task_msleep(20);
	check(__atomic_load_n(&mock->int_active, __ATOMIC_ACQUIRE) == 0 &&
	      __atomic_load_n(&mock->int_submits, __ATOMIC_ACQUIRE) == submits_before,
	      "hid-generic keeps worker stopped when SET_IDLE fails during reset_complete");
out:
#ifdef CONFIG_FULL_SELFTEST
	usbhid_set_start_fail_count(0U);
#endif
	if (udev)
		usb_unregister_device(udev);
	if (hcd_registered)
		check(!usb_unregister_hcd(&mock->hcd), "unregister generic HID mock HCD cleanly");
	free(mock);
}

static int selftest(void)
{
	passed = 0;
	failed = 0;
	test_keyboard_lifecycle();
	test_generic_hid_reset_error();
	log_info("USB HID lifecycle self test done: %u passed, %u failed", passed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(usb_hid_lifecycle, "usb-hid-lifecycle",
			 "USB HID disconnect abort and reset recovery lifecycle",
			 selftest, SELFTEST_DEFAULT);
