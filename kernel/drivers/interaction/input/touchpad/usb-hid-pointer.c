/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * USB HID boot mouse and QEMU absolute tablet input.
 */

#define TAG "usb-hid-pointer"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<stdio.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/task/task.h>
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>
#include<kernel/task/handoff.h>
#include<kernel/usb/usb.h>
#include<kernel/interaction/input/input.h>

#define HID_REQ_SET_IDLE     0x0aU
#define HID_REQ_SET_PROTOCOL 0x0bU
#define HID_BOOT_PROTOCOL    0U
#define HID_POLL_TIMEOUT_MS  100U
#define HID_RESUME_RETRY_DELAY_MS 20U
#define HID_RESUME_MAX_RETRIES 5U
#define HID_POINTER_REPORT_SIZE 8U
#define QEMU_USB_VENDOR_ID   0x0627U
#define QEMU_USB_TABLET_PRODUCT_ID 0x0001U
#define QEMU_TABLET_MAX      0x7fff

typedef enum usb_hid_pointer_kind{
	USB_HID_BOOT_MOUSE,
	USB_HID_QEMU_TABLET,
}usb_hid_pointer_kind;

typedef struct usb_hid_pointer{
	usb_interface*interface;
	usb_endpoint*endpoint;
	input_dev input;
	mutex lifecycle_lock;
	delayed_work resume_work;
	task*worker;
	usb_urb urb;
	char name[64];
	char phys[64];
	uint8_t report[HID_POINTER_REPORT_SIZE];
	uint8_t buttons;
	usb_hid_pointer_kind kind;
	unsigned resume_retries;
	bool stopping;
	bool urb_poisoned;
	bool pre_disconnect_stopped;
	bool resume_blocked;
	bool detached;
	bool worker_started;
	bool input_registered;
}usb_hid_pointer;

static const uint16_t usb_hid_pointer_buttons[]={
	BTN_LEFT,BTN_RIGHT,BTN_MIDDLE,BTN_SIDE,BTN_EXTRA,BTN_FORWARD,BTN_BACK,BTN_TASK,
};

static void usb_hid_pointer_report_buttons(usb_hid_pointer*pointer,uint8_t buttons){
	for(unsigned i=0;i<ARRAY_SIZE(usb_hid_pointer_buttons);i++)if((buttons^pointer->buttons)&BIT(i))
		input_report_key(&pointer->input,usb_hid_pointer_buttons[i],!!(buttons&BIT(i)));
	pointer->buttons=buttons;
}

static void usb_hid_mouse_report(usb_hid_pointer*pointer,size_t length){
	if(length<3U)return;
	usb_hid_pointer_report_buttons(pointer,pointer->report[0]);
	input_report_rel(&pointer->input,REL_X,(int8_t)pointer->report[1]);
	input_report_rel(&pointer->input,REL_Y,(int8_t)pointer->report[2]);
	if(length>=4U)input_report_rel(&pointer->input,REL_WHEEL,(int8_t)pointer->report[3]);
	input_sync(&pointer->input);
}

static void usb_hid_tablet_report(usb_hid_pointer*pointer,size_t length){
	uint16_t x,y;
	if(length<6U)return;
	x=usb_get_le16(pointer->report+1U),y=usb_get_le16(pointer->report+3U);
	usb_hid_pointer_report_buttons(pointer,pointer->report[0]);
	input_report_abs(&pointer->input,ABS_X,MIN(x,QEMU_TABLET_MAX));
	input_report_abs(&pointer->input,ABS_Y,MIN(y,QEMU_TABLET_MAX));
	input_report_key(&pointer->input,BTN_TOUCH,!!(pointer->report[0]&BIT(0)));
	input_report_rel(&pointer->input,REL_WHEEL,(int8_t)pointer->report[5]);
	input_sync(&pointer->input);
}

static void usb_hid_pointer_release_buttons(usb_hid_pointer*pointer){
	if(!pointer->buttons)return;
	usb_hid_pointer_report_buttons(pointer,0);
	if(pointer->kind==USB_HID_QEMU_TABLET)input_report_key(&pointer->input,BTN_TOUCH,false);
	input_sync(&pointer->input);
}

static unsigned usb_hid_pointer_timeout_ms(const usb_device*udev){
	if(udev&&udev->bus&&udev->bus->hcd&&udev->bus->hcd->ops&&
	   udev->bus->hcd->ops->parallel_urbs)
		return USB_NO_TIMEOUT;
	return HID_POLL_TIMEOUT_MS;
}

static int usb_hid_pointer_worker(void*arg){
	usb_hid_pointer*pointer=arg;
	while(!__atomic_load_n(&pointer->stopping,__ATOMIC_ACQUIRE)){
		sched_handoff_checkpoint();
		int r;
		memzero(pointer->report,sizeof(pointer->report));
		usb_fill_int_urb(
			&pointer->urb,pointer->interface->udev,
			pointer->endpoint->desc.bEndpointAddress,
			pointer->report,MIN(sizeof(pointer->report),(size_t)pointer->endpoint->max_packet_size),
			pointer->endpoint->desc.bInterval,NULL,NULL
		);
		pointer->urb.timeout_ms=usb_hid_pointer_timeout_ms(pointer->interface->udev);
		r=usb_submit_urb(&pointer->urb);
		if(__atomic_load_n(&pointer->stopping,__ATOMIC_ACQUIRE))break;
		if(!r&&pointer->urb.actual_length){
			if(pointer->kind==USB_HID_QEMU_TABLET)usb_hid_tablet_report(pointer,pointer->urb.actual_length);
			else usb_hid_mouse_report(pointer,pointer->urb.actual_length);
		}else if(r==ETIMEDOUT||r==EAGAIN)continue;
		else if(r==ENODEV||r==ECANCELED||r==ESHUTDOWN||r==EPERM)break;
		else if(r==EPIPE){
			(void)usb_clear_halt(pointer->interface->udev,pointer->endpoint->desc.bEndpointAddress);
			task_msleep(10U);
		}else if(r)
			task_msleep(10U);
	}
	return 0;
}

static int usb_hid_pointer_start_worker(usb_hid_pointer*pointer){
	int r;
	if(!pointer||pointer->worker)return 0;
	__atomic_store_n(&pointer->stopping,false,__ATOMIC_RELEASE);
	pointer->worker=task_create_kernel_ex("usb-hid-pointer",usb_hid_pointer_worker,pointer,TASK_PRIORITY_DEFAULT,false);
	if(!pointer->worker)return errno?:ENOMEM;
	if((r=task_start(pointer->worker))!=0){
		task_free(pointer->worker);
		pointer->worker=NULL;
		return r;
	}
	pointer->worker_started=true;
	return 0;
}

static int usb_hid_pointer_stop(usb_hid_pointer*pointer){
	int r;
	if(!pointer||!pointer->worker)return 0;
	__atomic_store_n(&pointer->stopping,true,__ATOMIC_RELEASE);
	if(!pointer->urb_poisoned){
		usb_poison_urb(&pointer->urb);
		pointer->urb_poisoned=true;
	}
	(void)task_wake(pointer->worker);
	do{
		r=task_join(pointer->worker,NULL);
	}while(r==EINTR);
	if(r)return r;
	pointer->worker=NULL;
	pointer->worker_started=false;
	return 0;
}

static int usb_hid_pointer_resume(usb_hid_pointer*pointer){
	int r;
	if(!pointer||pointer->worker)return 0;
	if(pointer->urb_poisoned){
		usb_unpoison_urb(&pointer->urb);
		pointer->urb_poisoned=false;
	}
	r=usb_hid_pointer_start_worker(pointer);
	if(r){
		usb_poison_urb(&pointer->urb);
		pointer->urb_poisoned=true;
	}
	return r;
}

static usb_endpoint*usb_hid_pointer_endpoint(usb_interface*interface){
	usb_host_interface*alt=interface?interface->cur_altsetting:NULL;
	if(!alt)return NULL;
	for(unsigned i=0;i<alt->num_endpoints;i++){
		usb_endpoint*endpoint=&alt->endpoints[i];
		if(usb_endpoint_type(endpoint)==USB_ENDPOINT_XFER_INT&&usb_endpoint_dir_in(endpoint))return endpoint;
	}
	return NULL;
}

static int usb_hid_pointer_configure(usb_hid_pointer*pointer){
	usb_device*udev=pointer->interface->udev;
	input_id id={
		.bustype=BUS_USB,
		.vendor=usb_get_le16(&udev->descriptor.idVendor),
		.product=usb_get_le16(&udev->descriptor.idProduct),
		.version=usb_get_le16(&udev->descriptor.bcdDevice),
	};
	int r;
	memzero(&pointer->input,sizeof(pointer->input));
	pointer->input.name=pointer->name;
	pointer->input.phys=pointer->phys;
	pointer->input.dev=udev->bus->hcd->dev;
	pointer->input.driver_data=pointer;
	pointer->input.id=id;
	pointer->input.kind=pointer->kind==USB_HID_QEMU_TABLET?
		INPUT_DEVICE_TOUCHSCREEN:INPUT_DEVICE_MOUSE;
	pointer->input.properties=pointer->kind==USB_HID_QEMU_TABLET?
		INPUT_PROP_DIRECT:INPUT_PROP_POINTER;
	for(unsigned i=0;i<ARRAY_SIZE(usb_hid_pointer_buttons);i++)
		if((r=input_set_capability(&pointer->input,EV_KEY,usb_hid_pointer_buttons[i]))!=0)return r;
	if((r=input_set_capability(&pointer->input,EV_REL,REL_WHEEL))!=0)return r;
	if(pointer->kind==USB_HID_QEMU_TABLET){
		if((r=input_set_capability(&pointer->input,EV_KEY,BTN_TOUCH))!=0)return r;
		if((r=input_set_abs_params(&pointer->input,ABS_X,0,QEMU_TABLET_MAX,0,0,0))!=0)return r;
		return input_set_abs_params(&pointer->input,ABS_Y,0,QEMU_TABLET_MAX,0,0,0);
	}
	if((r=input_set_capability(&pointer->input,EV_REL,REL_X))!=0)return r;
	return input_set_capability(&pointer->input,EV_REL,REL_Y);
}

bool usb_hid_items_use_report_id(const uint8_t *item, size_t length)
{
	for (size_t at = 0; at < length;) {
		uint8_t prefix = item[at];
		size_t size = prefix & 3U;

		if (prefix == 0xfeU) {
			/* Long item: prefix, data size, tag, then data. */
			if (length - at < 3U)
				break;
			at += 3U + item[at + 1];
			continue;
		}
		if ((prefix & 0xfcU) == 0x84U)
			return true;
		at += 1U + (size == 3U ? 4U : size);
	}
	return false;
}

/*
 * Composite devices may multiplex several pointers through Report IDs, which
 * the fixed boot layout cannot describe; leave those to hid-generic.
 */
static bool usb_hid_pointer_numbered(usb_interface *interface)
{
	const uint8_t *hid;
	size_t length = 0, actual = 0;
	uint8_t *buffer;
	bool numbered = false;

	if (!interface->cur_altsetting)
		return false;
	hid = usb_find_extra_descriptor(interface->cur_altsetting, USB_DT_HID, 0, &length);
	/* wDescriptorLength of the first class descriptor, which must be a report. */
	if (!hid || length < 9U || hid[6] != USB_DT_REPORT)
		return false;
	length = usb_get_le16(&hid[7]);
	if (!length || length > 4096U)
		return false;
	buffer = malloc(length);
	if (!buffer)
		return false;
	if (!usb_control_msg(interface->udev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_INTERFACE,
			     USB_REQ_GET_DESCRIPTOR, (uint16_t)USB_DT_REPORT << 8,
			     interface->number, buffer, length, &actual))
		numbered = usb_hid_items_use_report_id(buffer, MIN(actual, length));
	free(buffer);
	return numbered;
}

static void usb_hid_pointer_detach_input_locked(usb_hid_pointer*pointer){
	if(!pointer->input_registered)return;
	usb_hid_pointer_release_buttons(pointer);
	(void)input_unregister_device(&pointer->input);
	pointer->input_registered=false;
}

static void usb_hid_pointer_resume_work(work_struct*work){
	delayed_work*dw=to_delayed_work(work);
	usb_hid_pointer*pointer=container_of(dw,usb_hid_pointer,resume_work);
	usb_interface*interface;
	int r;
	if(__atomic_load_n(&pointer->resume_blocked,__ATOMIC_ACQUIRE))return;
	if(mutex_lock_uninterruptible(&pointer->lifecycle_lock)!=0)return;
	if(__atomic_load_n(&pointer->resume_blocked,__ATOMIC_ACQUIRE)||
	   pointer->detached||!pointer->pre_disconnect_stopped||
	   pointer->worker||!pointer->urb_poisoned){
		mutex_unlock(&pointer->lifecycle_lock);
		return;
	}
	interface=pointer->interface;
	if(!interface||!interface->udev||!usb_device_is_registered(interface->udev)){
		pointer->pre_disconnect_stopped=false;
		mutex_unlock(&pointer->lifecycle_lock);
		return;
	}
	r=usb_hid_pointer_resume(pointer);
	if(!r){
		pointer->pre_disconnect_stopped=false;
		pointer->resume_retries=0;
		mutex_unlock(&pointer->lifecycle_lock);
		return;
	}
	if(__atomic_load_n(&pointer->resume_blocked,__ATOMIC_ACQUIRE)){
		mutex_unlock(&pointer->lifecycle_lock);
		return;
	}
	if(++pointer->resume_retries<HID_RESUME_MAX_RETRIES){
		if(schedule_delayed_work(&pointer->resume_work,HID_RESUME_RETRY_DELAY_MS)||
		   __atomic_load_n(&pointer->resume_blocked,__ATOMIC_ACQUIRE)){
			mutex_unlock(&pointer->lifecycle_lock);
			return;
		}
	}
	pointer->pre_disconnect_stopped=false;
	pointer->detached=true;
	log_error(
		"%s: resume USB HID pointer failed after %u retries (%s); detaching input",
		interface->udev->name,pointer->resume_retries,strerror(r)
	);
	usb_hid_pointer_detach_input_locked(pointer);
	mutex_unlock(&pointer->lifecycle_lock);
}

static int usb_hid_pointer_probe(usb_interface*interface,usb_hid_pointer_kind kind){
	usb_hid_pointer*pointer;
	usb_device*udev;
	int r;
	if(unlikely(!interface||!(udev=interface->udev)))return EINVAL;
	if (kind == USB_HID_BOOT_MOUSE && usb_hid_pointer_numbered(interface)) {
		log_info("%s: input%u uses report IDs, leaving it to hid-generic", udev->name,
			 interface->number);
		return ENODEV;
	}
	if(unlikely(!(pointer=zalloc(sizeof(*pointer)))))return ENOMEM;
	mutex_init(&pointer->lifecycle_lock,"usb-hid-pointer");
	INIT_DELAYED_WORK(&pointer->resume_work,usb_hid_pointer_resume_work);
	usb_init_urb(&pointer->urb);
	pointer->interface=interface,pointer->kind=kind;
	if(!(pointer->endpoint=usb_hid_pointer_endpoint(interface))||pointer->endpoint->max_packet_size<(kind==USB_HID_QEMU_TABLET?6U:3U)){
		r=ENODEV;
		goto fail;
	}
	snprintf(
		pointer->name,sizeof(pointer->name),kind==USB_HID_QEMU_TABLET?"QEMU USB Tablet %04x:%04x":"USB HID Boot Mouse %04x:%04x",
		usb_get_le16(&udev->descriptor.idVendor),usb_get_le16(&udev->descriptor.idProduct)
	);
	snprintf(pointer->phys,sizeof(pointer->phys),"usb%d-%u/input%u",udev->bus->busnum,udev->port,interface->number);
	if((r=usb_hid_pointer_configure(pointer))!=0)goto fail;
	if(kind==USB_HID_BOOT_MOUSE){
		r=usb_control_msg(
			udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_PROTOCOL,
			HID_BOOT_PROTOCOL,interface->number,NULL,0,NULL
		);
		if(r&&r!=EPIPE&&r!=ENOTSUP)goto fail;
	}
	r=usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_IDLE,
		0,interface->number,NULL,0,NULL
	);
	if(r&&r!=EPIPE&&r!=ENOTSUP)goto fail;
	if((r=input_register_device(&pointer->input))!=0)goto fail;
	pointer->input_registered=true;
	if((r=usb_hid_pointer_start_worker(pointer))!=0)goto fail;
	usb_set_intfdata(interface,pointer);
	log_info("%s: %s ready",udev->name,kind==USB_HID_QEMU_TABLET?"QEMU USB tablet":"USB HID boot mouse");
	return 0;
fail:
	__atomic_store_n(&pointer->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&pointer->resume_work);
	if(pointer->worker)(void)usb_hid_pointer_stop(pointer);
	usb_hid_pointer_detach_input_locked(pointer);
	free(pointer);
	return r;
}

static void usb_hid_pointer_pre_disconnect(usb_interface*interface){
	usb_hid_pointer*pointer=usb_get_intfdata(interface);
	if(!pointer)return;
	__atomic_store_n(&pointer->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&pointer->resume_work);
	if(mutex_lock_uninterruptible(&pointer->lifecycle_lock)!=0)return;
	if(!pointer->detached&&pointer->worker&&usb_hid_pointer_stop(pointer)==0)
		pointer->pre_disconnect_stopped=true;
	mutex_unlock(&pointer->lifecycle_lock);
}

static void usb_hid_pointer_pre_disconnect_abort(usb_interface*interface){
	usb_hid_pointer*pointer=usb_get_intfdata(interface);
	int r;
	if(!pointer)return;
	if(mutex_lock_uninterruptible(&pointer->lifecycle_lock)!=0)return;
	if(!pointer->pre_disconnect_stopped||pointer->detached){
		pointer->pre_disconnect_stopped=false;
		mutex_unlock(&pointer->lifecycle_lock);
		return;
	}
	if(pointer->worker||!pointer->urb_poisoned||
	   !interface->udev||!usb_device_is_registered(interface->udev)){
		pointer->pre_disconnect_stopped=false;
		mutex_unlock(&pointer->lifecycle_lock);
		return;
	}
	__atomic_store_n(&pointer->resume_blocked,false,__ATOMIC_RELEASE);
	r=usb_hid_pointer_resume(pointer);
	if(!r){
		pointer->pre_disconnect_stopped=false;
		pointer->resume_retries=0;
	}else{
		pointer->resume_retries=0;
		if(schedule_delayed_work(&pointer->resume_work,HID_RESUME_RETRY_DELAY_MS)){
			log_warn("%s: resume USB HID pointer failed: %s; scheduling retry",
				 interface->udev->name,strerror(r));
		}else{
			pointer->pre_disconnect_stopped=false;
			pointer->detached=true;
			log_error("%s: resume USB HID pointer failed (%s) and retry scheduling failed; detaching input",
				  interface->udev->name,strerror(r));
			usb_hid_pointer_detach_input_locked(pointer);
		}
	}
	mutex_unlock(&pointer->lifecycle_lock);
}

static int usb_hid_pointer_reset_prepare(usb_interface*interface){
	usb_hid_pointer*pointer=usb_get_intfdata(interface);
	int r;
	if(!pointer)return 0;
	__atomic_store_n(&pointer->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&pointer->resume_work);
	if((r=mutex_lock_uninterruptible(&pointer->lifecycle_lock))!=0)return r;
	r=usb_hid_pointer_stop(pointer);
	mutex_unlock(&pointer->lifecycle_lock);
	return r;
}

static int usb_hid_pointer_reset_complete(usb_interface*interface,int status){
	usb_hid_pointer*pointer=usb_get_intfdata(interface);
	usb_device*udev;
	int r;
	if(!pointer)return 0;
	if((r=mutex_lock_uninterruptible(&pointer->lifecycle_lock))!=0)return r;
	pointer->pre_disconnect_stopped=false;
	pointer->resume_retries=0;
	__atomic_store_n(&pointer->resume_blocked,false,__ATOMIC_RELEASE);
	if(pointer->detached||pointer->worker){
		mutex_unlock(&pointer->lifecycle_lock);
		return 0;
	}
	udev=interface->udev;
	if(status==ENODEV||!udev||!usb_device_is_registered(udev)){
		mutex_unlock(&pointer->lifecycle_lock);
		return 0;
	}
	if(pointer->kind==USB_HID_BOOT_MOUSE){
		r=usb_control_msg(
			udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_PROTOCOL,
			HID_BOOT_PROTOCOL,interface->number,NULL,0,NULL
		);
		if(r&&r!=EPIPE&&r!=ENOTSUP){
			mutex_unlock(&pointer->lifecycle_lock);
			return r;
		}
	}
	r=usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_IDLE,
		0,interface->number,NULL,0,NULL
	);
	if(r&&r!=EPIPE&&r!=ENOTSUP){
		mutex_unlock(&pointer->lifecycle_lock);
		return r;
	}
	r=usb_hid_pointer_resume(pointer);
	mutex_unlock(&pointer->lifecycle_lock);
	return r;
}

static int usb_hid_mouse_probe(usb_interface*interface,const usb_device_id*id){
	(void)id;
	return usb_hid_pointer_probe(interface,USB_HID_BOOT_MOUSE);
}

static int usb_hid_tablet_probe(usb_interface*interface,const usb_device_id*id){
	(void)id;
	return usb_hid_pointer_probe(interface,USB_HID_QEMU_TABLET);
}

static void usb_hid_pointer_disconnect(usb_interface*interface){
	usb_hid_pointer*pointer=usb_get_intfdata(interface);
	int r;
	if(!pointer)return;
	__atomic_store_n(&pointer->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&pointer->resume_work);
	if((r=mutex_lock_uninterruptible(&pointer->lifecycle_lock))!=0){
		log_error("%s: lock USB HID pointer failed: %s",interface->udev->name,strerror(r));
		return;
	}
	pointer->pre_disconnect_stopped=false;
	pointer->detached=true;
	if((r=usb_hid_pointer_stop(pointer))!=0){
		log_error("%s: stop USB HID pointer failed: %s",interface->udev->name,strerror(r));
		mutex_unlock(&pointer->lifecycle_lock);
		return;
	}
	usb_set_intfdata(interface,NULL);
	usb_hid_pointer_detach_input_locked(pointer);
	mutex_unlock(&pointer->lifecycle_lock);
	free(pointer);
}

static const usb_device_id usb_hid_mouse_ids[]={
	{USB_INTERFACE_INFO(USB_CLASS_HID,USB_INTERFACE_SUBCLASS_BOOT,USB_INTERFACE_PROTOCOL_MOUSE)},
	{},
};

static const usb_device_id usb_hid_tablet_ids[]={
	{USB_DEVICE_AND_INTERFACE_INFO(QEMU_USB_VENDOR_ID,QEMU_USB_TABLET_PRODUCT_ID,USB_CLASS_HID,0,0)},
	{},
};

static usb_driver usb_hid_mouse_driver={
	.name="usb-hid-mouse",
	.id_table=usb_hid_mouse_ids,
	.probe=usb_hid_mouse_probe,
	.disconnect=usb_hid_pointer_disconnect,
	.pre_disconnect=usb_hid_pointer_pre_disconnect,
	.pre_disconnect_abort=usb_hid_pointer_pre_disconnect_abort,
	.reset_prepare=usb_hid_pointer_reset_prepare,
	.reset_complete=usb_hid_pointer_reset_complete,
};

static usb_driver usb_hid_tablet_driver={
	.name="qemu-usb-tablet",
	.id_table=usb_hid_tablet_ids,
	.probe=usb_hid_tablet_probe,
	.disconnect=usb_hid_pointer_disconnect,
	.pre_disconnect=usb_hid_pointer_pre_disconnect,
	.pre_disconnect_abort=usb_hid_pointer_pre_disconnect_abort,
	.reset_prepare=usb_hid_pointer_reset_prepare,
	.reset_complete=usb_hid_pointer_reset_complete,
};

static void usb_hid_pointer_init(void){
	int r=usb_register_driver(&usb_hid_mouse_driver);
	if(r&&r!=EEXIST)log_warn("register USB HID mouse driver failed: %s",strerror(r));
	r=usb_register_driver(&usb_hid_tablet_driver);
	if(r&&r!=EEXIST)log_warn("register QEMU USB tablet driver failed: %s",strerror(r));
}

KERNEL_CONSTRUCTOR(usb_hid_pointer_init);
