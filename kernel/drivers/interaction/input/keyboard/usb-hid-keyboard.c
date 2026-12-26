/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * USB HID boot-protocol keyboard, based on Linux usbkbd.
 */

#define TAG "usb-hid-keyboard"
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

#define HID_REQ_SET_REPORT   0x09U
#define HID_REQ_SET_IDLE     0x0aU
#define HID_REQ_SET_PROTOCOL 0x0bU
#define HID_OUTPUT_REPORT    0x02U
#define HID_BOOT_PROTOCOL    0U
#define HID_POLL_TIMEOUT_MS  100U
#define HID_RESUME_RETRY_DELAY_MS 20U
#define HID_RESUME_MAX_RETRIES 5U
#define HID_KEYBOARD_REPORT_SIZE 8U

typedef struct usb_hid_keyboard{
	usb_interface*interface;
	usb_endpoint*endpoint;
	input_dev input;
	mutex lifecycle_lock;
	delayed_work resume_work;
	task*worker;
	usb_urb urb;
	char name[64];
	char phys[64];
	uint8_t report[HID_KEYBOARD_REPORT_SIZE];
	uint8_t previous[HID_KEYBOARD_REPORT_SIZE];
	uint8_t leds;
	unsigned resume_retries;
	bool stopping;
	bool urb_poisoned;
	bool pre_disconnect_stopped;
	bool resume_blocked;
	bool detached;
	bool worker_started;
	bool input_registered;
}usb_hid_keyboard;

#ifdef CONFIG_FULL_SELFTEST
static unsigned usb_hid_keyboard_start_fail_count;

extern void usb_hid_keyboard_set_start_fail_count(unsigned count);
void usb_hid_keyboard_set_start_fail_count(unsigned count){
	__atomic_store_n(&usb_hid_keyboard_start_fail_count,count,__ATOMIC_RELEASE);
}

static bool usb_hid_keyboard_should_fail_start(void){
	unsigned count=__atomic_load_n(&usb_hid_keyboard_start_fail_count,__ATOMIC_ACQUIRE);
	while(count){
		if(__atomic_compare_exchange_n(
			&usb_hid_keyboard_start_fail_count,&count,count-1U,false,
			__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE
		))return true;
	}
	return false;
}
#endif

/* Linux HID keyboard-page translation, including the eight modifiers. */
static const uint8_t usb_hid_keyboard_map[256]={
	0,0,0,0,30,48,46,32,18,33,34,35,23,36,37,38,
	50,49,24,25,16,19,31,20,22,47,17,45,21,44,2,3,
	4,5,6,7,8,9,10,11,28,1,14,15,57,12,13,26,
	27,43,43,39,40,41,51,52,53,58,59,60,61,62,63,64,
	65,66,67,68,87,88,99,70,119,110,102,104,111,107,109,106,
	105,108,103,69,98,55,74,78,96,79,80,81,75,76,77,71,
	72,73,82,83,86,127,116,117,183,184,185,186,187,188,189,190,
	191,192,193,194,134,138,130,132,128,129,131,137,133,135,136,113,
	115,114,0,0,0,121,0,89,93,124,92,94,95,0,0,0,
	122,123,90,91,85,0,0,0,0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
	29,42,56,125,97,54,100,126,164,166,165,163,161,115,114,113,
	150,158,159,128,136,177,178,176,142,152,173,140,0,0,0,0,
};

static bool usb_hid_keyboard_contains(const uint8_t*keys,uint8_t usage){
	for(unsigned i=0;i<6U;i++)if(keys[i]==usage)return true;
	return false;
}

static void usb_hid_keyboard_report(usb_hid_keyboard*keyboard){
	uint8_t*current=keyboard->report;
	uint8_t*previous=keyboard->previous;
	bool rollover=false;
	for(unsigned i=2U;i<HID_KEYBOARD_REPORT_SIZE;i++)
		if(current[i]>=1U&&current[i]<=3U)rollover=true;
	for(unsigned i=0;i<8U;i++)if((current[0]^previous[0])&BIT(i)){
		uint8_t code=usb_hid_keyboard_map[0xe0U+i];
		if(code)input_report_key(&keyboard->input,code,!!(current[0]&BIT(i)));
	}
	if(!rollover){
		for(unsigned i=2U;i<HID_KEYBOARD_REPORT_SIZE;i++){
			uint8_t usage=previous[i];
			uint8_t code=usb_hid_keyboard_map[usage];
			if(usage>3U&&!usb_hid_keyboard_contains(current+2U,usage)){
				input_report_msc(&keyboard->input,MSC_SCAN,usage);
				input_report_key(&keyboard->input,code?:KEY_UNKNOWN,false);
			}
		}
		for(unsigned i=2U;i<HID_KEYBOARD_REPORT_SIZE;i++){
			uint8_t usage=current[i];
			uint8_t code=usb_hid_keyboard_map[usage];
			if(usage>3U&&!usb_hid_keyboard_contains(previous+2U,usage)){
				input_report_msc(&keyboard->input,MSC_SCAN,usage);
				input_report_key(&keyboard->input,code?:KEY_UNKNOWN,true);
			}
		}
		memcpy(previous+2U,current+2U,6U);
	}
	previous[0]=current[0];
	input_sync(&keyboard->input);
}

static void usb_hid_keyboard_release_keys(usb_hid_keyboard*keyboard){
	for(unsigned i=0;i<8U;i++)if(keyboard->previous[0]&BIT(i))
		input_report_key(&keyboard->input,usb_hid_keyboard_map[0xe0U+i],false);
	for(unsigned i=2U;i<HID_KEYBOARD_REPORT_SIZE;i++)if(keyboard->previous[i])
		input_report_key(&keyboard->input,usb_hid_keyboard_map[keyboard->previous[i]]?:KEY_UNKNOWN,false);
	memzero(keyboard->previous,sizeof(keyboard->previous));
	input_sync(&keyboard->input);
}

static int usb_hid_keyboard_output(input_dev*input,unsigned type,unsigned code,int value){
	usb_hid_keyboard*keyboard=input_get_drvdata(input);
	unsigned bit;
	if(unlikely(!keyboard||type!=EV_LED))return ENOTSUP;
	switch(code){
		case LED_NUML:bit=0U;break;
		case LED_CAPSL:bit=1U;break;
		case LED_SCROLLL:bit=2U;break;
		default:return ENOTSUP;
	}
	if(value)keyboard->leds|=BIT(bit);
	else keyboard->leds&=~BIT(bit);
	return usb_control_msg(
		keyboard->interface->udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,
		HID_REQ_SET_REPORT,(uint16_t)HID_OUTPUT_REPORT<<8,keyboard->interface->number,
		&keyboard->leds,sizeof(keyboard->leds),NULL
	);
}

static unsigned usb_hid_keyboard_timeout_ms(const usb_device*udev){
	if(udev&&udev->bus&&udev->bus->hcd&&udev->bus->hcd->ops&&
	   udev->bus->hcd->ops->parallel_urbs)
		return USB_NO_TIMEOUT;
	return HID_POLL_TIMEOUT_MS;
}

static int usb_hid_keyboard_worker(void*arg){
	usb_hid_keyboard*keyboard=arg;
	while(!__atomic_load_n(&keyboard->stopping,__ATOMIC_ACQUIRE)){
		/* No URB, input lock or HCD operation is retained at this boundary. */
		sched_handoff_checkpoint();
		int r;
		memzero(keyboard->report,sizeof(keyboard->report));
		usb_fill_int_urb(
			&keyboard->urb,keyboard->interface->udev,
			keyboard->endpoint->desc.bEndpointAddress,
			keyboard->report,sizeof(keyboard->report),
			keyboard->endpoint->desc.bInterval,NULL,NULL
		);
		keyboard->urb.timeout_ms=usb_hid_keyboard_timeout_ms(keyboard->interface->udev);
		r=usb_submit_urb(&keyboard->urb);
		if(__atomic_load_n(&keyboard->stopping,__ATOMIC_ACQUIRE))break;
		if(!r&&keyboard->urb.actual_length==sizeof(keyboard->report))
			usb_hid_keyboard_report(keyboard);
		else if(r==ETIMEDOUT||r==EAGAIN)continue;
		else if(r==ENODEV||r==ECANCELED||r==ESHUTDOWN||r==EPERM)break;
		else if(r==EPIPE){
			(void)usb_clear_halt(keyboard->interface->udev,keyboard->endpoint->desc.bEndpointAddress);
			task_msleep(10U);
		}else if(r||keyboard->urb.actual_length)
			task_msleep(10U);
	}
	return 0;
}

static int usb_hid_keyboard_start_worker(usb_hid_keyboard*keyboard){
	int r;
	if(!keyboard||keyboard->worker)return 0;
#ifdef CONFIG_FULL_SELFTEST
	if(usb_hid_keyboard_should_fail_start())return ENOMEM;
#endif
	__atomic_store_n(&keyboard->stopping,false,__ATOMIC_RELEASE);
	keyboard->worker=task_create_kernel_ex(
		"usb-hid-keyboard",usb_hid_keyboard_worker,keyboard,TASK_PRIORITY_DEFAULT,false
	);
	if(!keyboard->worker)return errno?:ENOMEM;
	if((r=task_start(keyboard->worker))!=0){
		task_free(keyboard->worker);
		keyboard->worker=NULL;
		return r;
	}
	keyboard->worker_started=true;
	return 0;
}

static int usb_hid_keyboard_stop(usb_hid_keyboard*keyboard){
	int r;
	if(!keyboard||!keyboard->worker)return 0;
	__atomic_store_n(&keyboard->stopping,true,__ATOMIC_RELEASE);
	if(!keyboard->urb_poisoned){
		usb_poison_urb(&keyboard->urb);
		keyboard->urb_poisoned=true;
	}
	(void)task_wake(keyboard->worker);
	do{
		r=task_join(keyboard->worker,NULL);
	}while(r==EINTR);
	if(r)return r;
	keyboard->worker=NULL;
	keyboard->worker_started=false;
	return 0;
}

static int usb_hid_keyboard_resume(usb_hid_keyboard*keyboard){
	int r;
	if(!keyboard||keyboard->worker)return 0;
	if(keyboard->urb_poisoned){
		usb_unpoison_urb(&keyboard->urb);
		keyboard->urb_poisoned=false;
	}
	r=usb_hid_keyboard_start_worker(keyboard);
	if(r){
		usb_poison_urb(&keyboard->urb);
		keyboard->urb_poisoned=true;
	}
	return r;
}

static usb_endpoint*usb_hid_keyboard_endpoint(usb_interface*interface){
	usb_host_interface*alt=interface?interface->cur_altsetting:NULL;
	if(!alt)return NULL;
	for(unsigned i=0;i<alt->num_endpoints;i++){
		usb_endpoint*endpoint=&alt->endpoints[i];
		if(usb_endpoint_type(endpoint)==USB_ENDPOINT_XFER_INT&&usb_endpoint_dir_in(endpoint))return endpoint;
	}
	return NULL;
}

static int usb_hid_keyboard_configure(usb_hid_keyboard*keyboard){
	usb_device*udev=keyboard->interface->udev;
	input_id id={
		.bustype=BUS_USB,
		.vendor=usb_get_le16(&udev->descriptor.idVendor),
		.product=usb_get_le16(&udev->descriptor.idProduct),
		.version=usb_get_le16(&udev->descriptor.bcdDevice),
	};
	int r;
	memzero(&keyboard->input,sizeof(keyboard->input));
	keyboard->input.name=keyboard->name;
	keyboard->input.phys=keyboard->phys;
	keyboard->input.dev=udev->bus->hcd->dev;
	keyboard->input.driver_data=keyboard;
	keyboard->input.id=id;
	keyboard->input.kind=INPUT_DEVICE_KEYBOARD;
	keyboard->input.output_event=usb_hid_keyboard_output;
	for(unsigned i=0;i<ARRAY_SIZE(usb_hid_keyboard_map);i++)
		if(usb_hid_keyboard_map[i]&&(r=input_set_capability(&keyboard->input,EV_KEY,usb_hid_keyboard_map[i]))!=0)return r;
	if((r=input_set_capability(&keyboard->input,EV_KEY,KEY_UNKNOWN))!=0)return r;
	if((r=input_set_capability(&keyboard->input,EV_MSC,MSC_SCAN))!=0)return r;
	if((r=input_set_capability(&keyboard->input,EV_LED,LED_NUML))!=0)return r;
	if((r=input_set_capability(&keyboard->input,EV_LED,LED_CAPSL))!=0)return r;
	return input_set_capability(&keyboard->input,EV_LED,LED_SCROLLL);
}

static void usb_hid_keyboard_detach_input_locked(usb_hid_keyboard*keyboard){
	if(!keyboard->input_registered)return;
	usb_hid_keyboard_release_keys(keyboard);
	(void)input_unregister_device(&keyboard->input);
	keyboard->input_registered=false;
}

static void usb_hid_keyboard_resume_work(work_struct*work){
	delayed_work*dw=to_delayed_work(work);
	usb_hid_keyboard*keyboard=container_of(dw,usb_hid_keyboard,resume_work);
	usb_interface*interface;
	int r;
	if(__atomic_load_n(&keyboard->resume_blocked,__ATOMIC_ACQUIRE))return;
	if(mutex_lock_uninterruptible(&keyboard->lifecycle_lock)!=0)return;
	if(__atomic_load_n(&keyboard->resume_blocked,__ATOMIC_ACQUIRE)||
	   keyboard->detached||!keyboard->pre_disconnect_stopped||
	   keyboard->worker||!keyboard->urb_poisoned){
		mutex_unlock(&keyboard->lifecycle_lock);
		return;
	}
	interface=keyboard->interface;
	if(!interface||!interface->udev||!usb_device_is_registered(interface->udev)){
		keyboard->pre_disconnect_stopped=false;
		mutex_unlock(&keyboard->lifecycle_lock);
		return;
	}
	r=usb_hid_keyboard_resume(keyboard);
	if(!r){
		keyboard->pre_disconnect_stopped=false;
		keyboard->resume_retries=0;
		mutex_unlock(&keyboard->lifecycle_lock);
		return;
	}
	if(__atomic_load_n(&keyboard->resume_blocked,__ATOMIC_ACQUIRE)){
		mutex_unlock(&keyboard->lifecycle_lock);
		return;
	}
	if(++keyboard->resume_retries<HID_RESUME_MAX_RETRIES){
		if(schedule_delayed_work(&keyboard->resume_work,HID_RESUME_RETRY_DELAY_MS)||
		   __atomic_load_n(&keyboard->resume_blocked,__ATOMIC_ACQUIRE)){
			mutex_unlock(&keyboard->lifecycle_lock);
			return;
		}
	}
	keyboard->pre_disconnect_stopped=false;
	keyboard->detached=true;
	log_error(
		"%s: resume USB HID keyboard failed after %u retries (%s); detaching input",
		interface->udev->name,keyboard->resume_retries,strerror(r)
	);
	usb_hid_keyboard_detach_input_locked(keyboard);
	mutex_unlock(&keyboard->lifecycle_lock);
}

static int usb_hid_keyboard_probe(usb_interface*interface,const usb_device_id*id){
	usb_hid_keyboard*keyboard;
	usb_device*udev;
	int r;
	(void)id;
	if(unlikely(!interface||!(udev=interface->udev)))return EINVAL;
	if(unlikely(!(keyboard=zalloc(sizeof(*keyboard)))))return ENOMEM;
	mutex_init(&keyboard->lifecycle_lock,"usb-hid-keyboard");
	INIT_DELAYED_WORK(&keyboard->resume_work,usb_hid_keyboard_resume_work);
	usb_init_urb(&keyboard->urb);
	keyboard->interface=interface;
	if(!(keyboard->endpoint=usb_hid_keyboard_endpoint(interface))||keyboard->endpoint->max_packet_size<HID_KEYBOARD_REPORT_SIZE){
		r=ENODEV;
		goto fail;
	}
	snprintf(
		keyboard->name,sizeof(keyboard->name),"USB HID Boot Keyboard %04x:%04x",
		usb_get_le16(&udev->descriptor.idVendor),usb_get_le16(&udev->descriptor.idProduct)
	);
	snprintf(keyboard->phys,sizeof(keyboard->phys),"usb%d-%u/input%u",udev->bus->busnum,udev->port,interface->number);
	if((r=usb_hid_keyboard_configure(keyboard))!=0)goto fail;
	r=usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_PROTOCOL,
		HID_BOOT_PROTOCOL,interface->number,NULL,0,NULL
	);
	if(r&&r!=EPIPE&&r!=ENOTSUP)goto fail;
	r=usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_IDLE,
		0,interface->number,NULL,0,NULL
	);
	if(r&&r!=EPIPE&&r!=ENOTSUP)goto fail;
	if((r=input_register_device(&keyboard->input))!=0)goto fail;
	keyboard->input_registered=true;
	if((r=usb_hid_keyboard_start_worker(keyboard))!=0)goto fail;
	usb_set_intfdata(interface,keyboard);
	log_info("%s: USB HID boot keyboard ready",udev->name);
	return 0;
fail:
	__atomic_store_n(&keyboard->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&keyboard->resume_work);
	if(keyboard->worker)(void)usb_hid_keyboard_stop(keyboard);
	usb_hid_keyboard_detach_input_locked(keyboard);
	free(keyboard);
	return r;
}

static void usb_hid_keyboard_pre_disconnect(usb_interface*interface){
	usb_hid_keyboard*keyboard=usb_get_intfdata(interface);
	if(!keyboard)return;
	__atomic_store_n(&keyboard->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&keyboard->resume_work);
	if(mutex_lock_uninterruptible(&keyboard->lifecycle_lock)!=0)return;
	if(!keyboard->detached&&keyboard->worker&&usb_hid_keyboard_stop(keyboard)==0)
		keyboard->pre_disconnect_stopped=true;
	mutex_unlock(&keyboard->lifecycle_lock);
}

static void usb_hid_keyboard_pre_disconnect_abort(usb_interface*interface){
	usb_hid_keyboard*keyboard=usb_get_intfdata(interface);
	int r;
	if(!keyboard)return;
	if(mutex_lock_uninterruptible(&keyboard->lifecycle_lock)!=0)return;
	if(!keyboard->pre_disconnect_stopped||keyboard->detached){
		keyboard->pre_disconnect_stopped=false;
		mutex_unlock(&keyboard->lifecycle_lock);
		return;
	}
	if(keyboard->worker||!keyboard->urb_poisoned||
	   !interface->udev||!usb_device_is_registered(interface->udev)){
		keyboard->pre_disconnect_stopped=false;
		mutex_unlock(&keyboard->lifecycle_lock);
		return;
	}
	__atomic_store_n(&keyboard->resume_blocked,false,__ATOMIC_RELEASE);
	r=usb_hid_keyboard_resume(keyboard);
	if(!r){
		keyboard->pre_disconnect_stopped=false;
		keyboard->resume_retries=0;
	}else{
		keyboard->resume_retries=0;
		if(schedule_delayed_work(&keyboard->resume_work,HID_RESUME_RETRY_DELAY_MS)){
			log_warn("%s: resume USB HID keyboard failed: %s; scheduling retry",
				 interface->udev->name,strerror(r));
		}else{
			keyboard->pre_disconnect_stopped=false;
			keyboard->detached=true;
			log_error("%s: resume USB HID keyboard failed (%s) and retry scheduling failed; detaching input",
				  interface->udev->name,strerror(r));
			usb_hid_keyboard_detach_input_locked(keyboard);
		}
	}
	mutex_unlock(&keyboard->lifecycle_lock);
}

static int usb_hid_keyboard_reset_prepare(usb_interface*interface){
	usb_hid_keyboard*keyboard=usb_get_intfdata(interface);
	int r;
	if(!keyboard)return 0;
	__atomic_store_n(&keyboard->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&keyboard->resume_work);
	if((r=mutex_lock_uninterruptible(&keyboard->lifecycle_lock))!=0)return r;
	r=usb_hid_keyboard_stop(keyboard);
	mutex_unlock(&keyboard->lifecycle_lock);
	return r;
}

static int usb_hid_keyboard_reset_complete(usb_interface*interface,int status){
	usb_hid_keyboard*keyboard=usb_get_intfdata(interface);
	usb_device*udev;
	int r;
	if(!keyboard)return 0;
	if((r=mutex_lock_uninterruptible(&keyboard->lifecycle_lock))!=0)return r;
	keyboard->pre_disconnect_stopped=false;
	keyboard->resume_retries=0;
	__atomic_store_n(&keyboard->resume_blocked,false,__ATOMIC_RELEASE);
	if(keyboard->detached||keyboard->worker){
		mutex_unlock(&keyboard->lifecycle_lock);
		return 0;
	}
	udev=interface->udev;
	if(status==ENODEV||!udev||!usb_device_is_registered(udev)){
		mutex_unlock(&keyboard->lifecycle_lock);
		return 0;
	}
	r=usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_PROTOCOL,
		HID_BOOT_PROTOCOL,interface->number,NULL,0,NULL
	);
	if(r&&r!=EPIPE&&r!=ENOTSUP){
		mutex_unlock(&keyboard->lifecycle_lock);
		return r;
	}
	r=usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_IDLE,
		0,interface->number,NULL,0,NULL
	);
	if(r&&r!=EPIPE&&r!=ENOTSUP){
		mutex_unlock(&keyboard->lifecycle_lock);
		return r;
	}
	r=usb_hid_keyboard_resume(keyboard);
	mutex_unlock(&keyboard->lifecycle_lock);
	return r;
}

static void usb_hid_keyboard_disconnect(usb_interface*interface){
	usb_hid_keyboard*keyboard=usb_get_intfdata(interface);
	int r;
	if(!keyboard)return;
	__atomic_store_n(&keyboard->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&keyboard->resume_work);
	if((r=mutex_lock_uninterruptible(&keyboard->lifecycle_lock))!=0){
		log_error("%s: lock USB HID keyboard failed: %s",interface->udev->name,strerror(r));
		return;
	}
	keyboard->pre_disconnect_stopped=false;
	keyboard->detached=true;
	if((r=usb_hid_keyboard_stop(keyboard))!=0){
		log_error("%s: stop USB HID keyboard failed: %s",interface->udev->name,strerror(r));
		mutex_unlock(&keyboard->lifecycle_lock);
		return;
	}
	usb_set_intfdata(interface,NULL);
	usb_hid_keyboard_detach_input_locked(keyboard);
	mutex_unlock(&keyboard->lifecycle_lock);
	free(keyboard);
}

static const usb_device_id usb_hid_keyboard_ids[]={
	{USB_INTERFACE_INFO(USB_CLASS_HID,USB_INTERFACE_SUBCLASS_BOOT,USB_INTERFACE_PROTOCOL_KEYBOARD)},
	{},
};

static usb_driver usb_hid_keyboard_driver={
	.name="usb-hid-keyboard",
	.id_table=usb_hid_keyboard_ids,
	.probe=usb_hid_keyboard_probe,
	.disconnect=usb_hid_keyboard_disconnect,
	.pre_disconnect=usb_hid_keyboard_pre_disconnect,
	.pre_disconnect_abort=usb_hid_keyboard_pre_disconnect_abort,
	.reset_prepare=usb_hid_keyboard_reset_prepare,
	.reset_complete=usb_hid_keyboard_reset_complete,
};

static void usb_hid_keyboard_init(void){
	int r=usb_register_driver(&usb_hid_keyboard_driver);
	if(r&&r!=EEXIST)log_warn("register USB HID keyboard driver failed: %s",strerror(r));
}

KERNEL_CONSTRUCTOR(usb_hid_keyboard_init);
