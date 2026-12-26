/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * USB Wacom PenPartner tablet input.
 * Ported from Linux drivers/hid/wacom_wac.c and drivers/hid/wacom_sys.c.
 */

#define TAG "usb-wacom-penpartner"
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

#define HID_REQ_GET_REPORT 0x01U
#define HID_REQ_SET_REPORT 0x09U
#define HID_REQ_SET_IDLE   0x0aU
#define HID_FEATURE_REPORT 0x03U
#define WAC_MSG_RETRIES    5U
#define WACOM_VENDOR_ID    0x056aU
#define PENPARTNER_PRODUCT_ID 0x0000U
#define PENPARTNER_MODE_REPORT 0x02U
#define PENPARTNER_MODE_WACOM  0x02U
#define PENPARTNER_REPORT_SIZE 7U
#define PENPARTNER_MAX_X       5040
#define PENPARTNER_MAX_Y       3780
#define PENPARTNER_MAX_PRESSURE 255
#define PENPARTNER_RESOLUTION  40
#define PENPARTNER_STYLUS_ID   0x02
#define PENPARTNER_ERASER_ID   0x0a
#define PENPARTNER_POLL_TIMEOUT_MS 100U
#define PENPARTNER_RESUME_RETRY_DELAY_MS 20U
#define PENPARTNER_RESUME_MAX_RETRIES 5U

typedef struct usb_wacom_penpartner{
	usb_interface*interface;
	usb_endpoint*endpoint;
	input_dev input;
	mutex lifecycle_lock;
	delayed_work resume_work;
	task*worker;
	usb_urb urb;
	char name[64];
	char phys[64];
	uint8_t report[PENPARTNER_REPORT_SIZE];
	uint16_t active_tool;
	unsigned resume_retries;
	bool stopping;
	bool urb_poisoned;
	bool pre_disconnect_stopped;
	bool resume_blocked;
	bool detached;
	bool worker_started;
	bool input_registered;
}usb_wacom_penpartner;

static void penpartner_set_tool(usb_wacom_penpartner*tablet,uint16_t tool,bool active){
	if(tablet->active_tool&&(!active||tablet->active_tool!=tool))
		input_report_key(&tablet->input,tablet->active_tool,false);
	if(active)input_report_key(&tablet->input,tool,true);
	tablet->active_tool=active?tool:0;
}

static void penpartner_report_mode_one(usb_wacom_penpartner*tablet){
	uint8_t status=tablet->report[5];
	int pressure=(int8_t)tablet->report[6]+127;
	if(status&BIT(7)){
		uint16_t tool=status&BIT(5)?BTN_TOOL_RUBBER:BTN_TOOL_PEN;
		penpartner_set_tool(tablet,tool,true);
		input_report_abs(&tablet->input,ABS_MISC,status&BIT(5)?PENPARTNER_ERASER_ID:PENPARTNER_STYLUS_ID);
		input_report_abs(&tablet->input,ABS_X,MIN(usb_get_le16(tablet->report+1U),PENPARTNER_MAX_X));
		input_report_abs(&tablet->input,ABS_Y,MIN(usb_get_le16(tablet->report+3U),PENPARTNER_MAX_Y));
		input_report_abs(&tablet->input,ABS_PRESSURE,pressure);
		input_report_key(&tablet->input,BTN_TOUCH,(int8_t)tablet->report[6]>-127);
		input_report_key(&tablet->input,BTN_STYLUS,!!(status&BIT(6)));
	}else{
		penpartner_set_tool(tablet,tablet->active_tool,false);
		input_report_abs(&tablet->input,ABS_MISC,0);
		input_report_abs(&tablet->input,ABS_PRESSURE,-1);
		input_report_key(&tablet->input,BTN_TOUCH,false);
		input_report_key(&tablet->input,BTN_STYLUS,false);
	}
	input_sync(&tablet->input);
}

static void penpartner_report_mode_two(usb_wacom_penpartner*tablet){
	uint8_t status=tablet->report[5];
	penpartner_set_tool(tablet,BTN_TOOL_PEN,true);
	input_report_abs(&tablet->input,ABS_MISC,PENPARTNER_STYLUS_ID);
	input_report_abs(&tablet->input,ABS_X,MIN(usb_get_le16(tablet->report+1U),PENPARTNER_MAX_X));
	input_report_abs(&tablet->input,ABS_Y,MIN(usb_get_le16(tablet->report+3U),PENPARTNER_MAX_Y));
	input_report_abs(&tablet->input,ABS_PRESSURE,(int8_t)tablet->report[6]+127);
	input_report_key(&tablet->input,BTN_TOUCH,(int8_t)tablet->report[6]>-80&&!(status&BIT(5)));
	input_report_key(&tablet->input,BTN_STYLUS,!!(status&BIT(6)));
	input_sync(&tablet->input);
}

static void penpartner_report(usb_wacom_penpartner*tablet,size_t length){
	if(length!=PENPARTNER_REPORT_SIZE)return;
	switch(tablet->report[0]){
		case 1:penpartner_report_mode_one(tablet);break;
		case 2:penpartner_report_mode_two(tablet);break;
	}
}

static void penpartner_release(usb_wacom_penpartner*tablet){
	penpartner_set_tool(tablet,tablet->active_tool,false);
	input_report_abs(&tablet->input,ABS_MISC,0);
	input_report_abs(&tablet->input,ABS_PRESSURE,-1);
	input_report_key(&tablet->input,BTN_TOUCH,false);
	input_report_key(&tablet->input,BTN_STYLUS,false);
	input_sync(&tablet->input);
}

static unsigned penpartner_timeout_ms(const usb_device*udev){
	if(udev&&udev->bus&&udev->bus->hcd&&udev->bus->hcd->ops&&
	   udev->bus->hcd->ops->parallel_urbs)
		return USB_NO_TIMEOUT;
	return PENPARTNER_POLL_TIMEOUT_MS;
}

static int penpartner_worker(void*arg){
	usb_wacom_penpartner*tablet=arg;
	while(!__atomic_load_n(&tablet->stopping,__ATOMIC_ACQUIRE)){
		sched_handoff_checkpoint();
		int r;
		memzero(tablet->report,sizeof(tablet->report));
		usb_fill_int_urb(
			&tablet->urb,tablet->interface->udev,
			tablet->endpoint->desc.bEndpointAddress,
			tablet->report,sizeof(tablet->report),
			tablet->endpoint->desc.bInterval,NULL,NULL
		);
		tablet->urb.timeout_ms=penpartner_timeout_ms(tablet->interface->udev);
		r=usb_submit_urb(&tablet->urb);
		if(__atomic_load_n(&tablet->stopping,__ATOMIC_ACQUIRE))break;
		if(!r&&tablet->urb.actual_length)penpartner_report(tablet,tablet->urb.actual_length);
		else if(r==ETIMEDOUT||r==EAGAIN)continue;
		else if(r==ENODEV||r==ECANCELED||r==ESHUTDOWN||r==EPERM)break;
		else if(r==EPIPE){
			(void)usb_clear_halt(tablet->interface->udev,tablet->endpoint->desc.bEndpointAddress);
			task_msleep(10U);
		}else if(r||tablet->urb.actual_length)
			task_msleep(10U);
	}
	return 0;
}

static int penpartner_start_worker(usb_wacom_penpartner*tablet){
	int r;
	if(!tablet||tablet->worker)return 0;
	__atomic_store_n(&tablet->stopping,false,__ATOMIC_RELEASE);
	tablet->worker=task_create_kernel_ex("usb-wacom-penpartner",penpartner_worker,tablet,TASK_PRIORITY_DEFAULT,false);
	if(!tablet->worker)return errno?:ENOMEM;
	if((r=task_start(tablet->worker))!=0){
		task_free(tablet->worker);
		tablet->worker=NULL;
		return r;
	}
	tablet->worker_started=true;
	return 0;
}

static int penpartner_stop(usb_wacom_penpartner*tablet){
	int r;
	if(!tablet||!tablet->worker)return 0;
	__atomic_store_n(&tablet->stopping,true,__ATOMIC_RELEASE);
	if(!tablet->urb_poisoned){
		usb_poison_urb(&tablet->urb);
		tablet->urb_poisoned=true;
	}
	(void)task_wake(tablet->worker);
	do{
		r=task_join(tablet->worker,NULL);
	}while(r==EINTR);
	if(r)return r;
	tablet->worker=NULL;
	tablet->worker_started=false;
	return 0;
}

static int penpartner_resume(usb_wacom_penpartner*tablet){
	int r;
	if(!tablet||tablet->worker)return 0;
	if(tablet->urb_poisoned){
		usb_unpoison_urb(&tablet->urb);
		tablet->urb_poisoned=false;
	}
	r=penpartner_start_worker(tablet);
	if(r){
		usb_poison_urb(&tablet->urb);
		tablet->urb_poisoned=true;
	}
	return r;
}

static usb_endpoint*penpartner_endpoint(usb_interface*interface){
	usb_host_interface*alt=interface?interface->cur_altsetting:NULL;
	if(!alt)return NULL;
	for(unsigned i=0;i<alt->num_endpoints;i++){
		usb_endpoint*endpoint=&alt->endpoints[i];
		if(usb_endpoint_type(endpoint)==USB_ENDPOINT_XFER_INT&&usb_endpoint_dir_in(endpoint))return endpoint;
	}
	return NULL;
}

static int penpartner_configure_input(usb_wacom_penpartner*tablet){
	usb_device*udev=tablet->interface->udev;
	input_id id={
		.bustype=BUS_USB,
		.vendor=usb_get_le16(&udev->descriptor.idVendor),
		.product=usb_get_le16(&udev->descriptor.idProduct),
		.version=usb_get_le16(&udev->descriptor.bcdDevice),
	};
	int r;
	memzero(&tablet->input,sizeof(tablet->input));
	tablet->input.name=tablet->name;
	tablet->input.phys=tablet->phys;
	tablet->input.dev=udev->bus->hcd->dev;
	tablet->input.driver_data=tablet;
	tablet->input.id=id;
	tablet->input.kind=INPUT_DEVICE_TABLET;
	tablet->input.properties=INPUT_PROP_POINTER;
	if((r=input_set_capability(&tablet->input,EV_KEY,BTN_TOOL_PEN))!=0)return r;
	if((r=input_set_capability(&tablet->input,EV_KEY,BTN_TOOL_RUBBER))!=0)return r;
	if((r=input_set_capability(&tablet->input,EV_KEY,BTN_TOUCH))!=0)return r;
	if((r=input_set_capability(&tablet->input,EV_KEY,BTN_STYLUS))!=0)return r;
	if((r=input_set_capability(&tablet->input,EV_ABS,ABS_MISC))!=0)return r;
	if((r=input_set_abs_params(&tablet->input,ABS_X,0,PENPARTNER_MAX_X,0,0,PENPARTNER_RESOLUTION))!=0)return r;
	if((r=input_set_abs_params(&tablet->input,ABS_Y,0,PENPARTNER_MAX_Y,0,0,PENPARTNER_RESOLUTION))!=0)return r;
	return input_set_abs_params(&tablet->input,ABS_PRESSURE,0,PENPARTNER_MAX_PRESSURE,0,0,0);
}

static int penpartner_set_mode(usb_wacom_penpartner*tablet){
	uint8_t mode[2]={PENPARTNER_MODE_REPORT,PENPARTNER_MODE_WACOM};
	usb_device*udev=tablet->interface->udev;
	unsigned limit=0;
	int r;
	do{
		mode[0]=PENPARTNER_MODE_REPORT;
		mode[1]=PENPARTNER_MODE_WACOM;
		r=usb_control_msg(
			udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_REPORT,
			((uint16_t)HID_FEATURE_REPORT<<8)|PENPARTNER_MODE_REPORT,tablet->interface->number,
			mode,sizeof(mode),NULL
		);
		if(r)return r;
		r=usb_control_msg(
			udev,USB_DIR_IN|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_GET_REPORT,
			((uint16_t)HID_FEATURE_REPORT<<8)|PENPARTNER_MODE_REPORT,tablet->interface->number,
			mode,sizeof(mode),NULL
		);
		if(r)return r;
	}while(mode[1]!=PENPARTNER_MODE_REPORT&&limit++<WAC_MSG_RETRIES);
	return 0;
}

static void penpartner_detach_input_locked(usb_wacom_penpartner*tablet){
	if(!tablet->input_registered)return;
	penpartner_release(tablet);
	(void)input_unregister_device(&tablet->input);
	tablet->input_registered=false;
}

static void penpartner_resume_work(work_struct*work){
	delayed_work*dw=to_delayed_work(work);
	usb_wacom_penpartner*tablet=container_of(dw,usb_wacom_penpartner,resume_work);
	usb_interface*interface;
	int r;
	if(__atomic_load_n(&tablet->resume_blocked,__ATOMIC_ACQUIRE))return;
	if(mutex_lock_uninterruptible(&tablet->lifecycle_lock)!=0)return;
	if(__atomic_load_n(&tablet->resume_blocked,__ATOMIC_ACQUIRE)||
	   tablet->detached||!tablet->pre_disconnect_stopped||
	   tablet->worker||!tablet->urb_poisoned){
		mutex_unlock(&tablet->lifecycle_lock);
		return;
	}
	interface=tablet->interface;
	if(!interface||!interface->udev||!usb_device_is_registered(interface->udev)){
		tablet->pre_disconnect_stopped=false;
		mutex_unlock(&tablet->lifecycle_lock);
		return;
	}
	r=penpartner_resume(tablet);
	if(!r){
		tablet->pre_disconnect_stopped=false;
		tablet->resume_retries=0;
		mutex_unlock(&tablet->lifecycle_lock);
		return;
	}
	if(__atomic_load_n(&tablet->resume_blocked,__ATOMIC_ACQUIRE)){
		mutex_unlock(&tablet->lifecycle_lock);
		return;
	}
	if(++tablet->resume_retries<PENPARTNER_RESUME_MAX_RETRIES){
		if(schedule_delayed_work(&tablet->resume_work,PENPARTNER_RESUME_RETRY_DELAY_MS)||
		   __atomic_load_n(&tablet->resume_blocked,__ATOMIC_ACQUIRE)){
			mutex_unlock(&tablet->lifecycle_lock);
			return;
		}
	}
	tablet->pre_disconnect_stopped=false;
	tablet->detached=true;
	log_error(
		"%s: resume Wacom PenPartner failed after %u retries (%s); detaching input",
		interface->udev->name,tablet->resume_retries,strerror(r)
	);
	penpartner_detach_input_locked(tablet);
	mutex_unlock(&tablet->lifecycle_lock);
}

static int penpartner_probe(usb_interface*interface,const usb_device_id*id){
	usb_wacom_penpartner*tablet;
	usb_device*udev;
	int r;
	(void)id;
	if(unlikely(!interface||!(udev=interface->udev)))return EINVAL;
	if(unlikely(!(tablet=zalloc(sizeof(*tablet)))))return ENOMEM;
	mutex_init(&tablet->lifecycle_lock,"usb-wacom-penpartner");
	INIT_DELAYED_WORK(&tablet->resume_work,penpartner_resume_work);
	usb_init_urb(&tablet->urb);
	tablet->interface=interface;
	if(!(tablet->endpoint=penpartner_endpoint(interface))||tablet->endpoint->max_packet_size<PENPARTNER_REPORT_SIZE){
		r=ENODEV;
		goto fail;
	}
	snprintf(
		tablet->name,sizeof(tablet->name),"Wacom PenPartner %04x:%04x",
		usb_get_le16(&udev->descriptor.idVendor),usb_get_le16(&udev->descriptor.idProduct)
	);
	snprintf(tablet->phys,sizeof(tablet->phys),"usb%d-%u/input%u",udev->bus->busnum,udev->port,interface->number);
	if((r=penpartner_configure_input(tablet))!=0)goto fail;
	if((r=input_register_device(&tablet->input))!=0)goto fail;
	tablet->input_registered=true;
	(void)usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_IDLE,
		0,tablet->interface->number,NULL,0,NULL
	);
	if((r=penpartner_set_mode(tablet))!=0)
		log_warn("%s: Wacom mode query failed: %s",udev->name,strerror(r));
	if((r=penpartner_start_worker(tablet))!=0)goto fail;
	usb_set_intfdata(interface,tablet);
	log_info("%s: Wacom PenPartner tablet ready",udev->name);
	return 0;
fail:
	__atomic_store_n(&tablet->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&tablet->resume_work);
	if(tablet->worker)(void)penpartner_stop(tablet);
	penpartner_detach_input_locked(tablet);
	free(tablet);
	return r;
}

static void penpartner_pre_disconnect(usb_interface*interface){
	usb_wacom_penpartner*tablet=usb_get_intfdata(interface);
	if(!tablet)return;
	__atomic_store_n(&tablet->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&tablet->resume_work);
	if(mutex_lock_uninterruptible(&tablet->lifecycle_lock)!=0)return;
	if(!tablet->detached&&tablet->worker&&penpartner_stop(tablet)==0)
		tablet->pre_disconnect_stopped=true;
	mutex_unlock(&tablet->lifecycle_lock);
}

static void penpartner_pre_disconnect_abort(usb_interface*interface){
	usb_wacom_penpartner*tablet=usb_get_intfdata(interface);
	int r;
	if(!tablet)return;
	if(mutex_lock_uninterruptible(&tablet->lifecycle_lock)!=0)return;
	if(!tablet->pre_disconnect_stopped||tablet->detached){
		tablet->pre_disconnect_stopped=false;
		mutex_unlock(&tablet->lifecycle_lock);
		return;
	}
	if(tablet->worker||!tablet->urb_poisoned||
	   !interface->udev||!usb_device_is_registered(interface->udev)){
		tablet->pre_disconnect_stopped=false;
		mutex_unlock(&tablet->lifecycle_lock);
		return;
	}
	__atomic_store_n(&tablet->resume_blocked,false,__ATOMIC_RELEASE);
	r=penpartner_resume(tablet);
	if(!r){
		tablet->pre_disconnect_stopped=false;
		tablet->resume_retries=0;
	}else{
		tablet->resume_retries=0;
		if(schedule_delayed_work(&tablet->resume_work,PENPARTNER_RESUME_RETRY_DELAY_MS)){
			log_warn("%s: resume Wacom PenPartner failed: %s; scheduling retry",
				 interface->udev->name,strerror(r));
		}else{
			tablet->pre_disconnect_stopped=false;
			tablet->detached=true;
			log_error("%s: resume Wacom PenPartner failed (%s) and retry scheduling failed; detaching input",
				  interface->udev->name,strerror(r));
			penpartner_detach_input_locked(tablet);
		}
	}
	mutex_unlock(&tablet->lifecycle_lock);
}

static int penpartner_reset_prepare(usb_interface*interface){
	usb_wacom_penpartner*tablet=usb_get_intfdata(interface);
	int r;
	if(!tablet)return 0;
	__atomic_store_n(&tablet->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&tablet->resume_work);
	if((r=mutex_lock_uninterruptible(&tablet->lifecycle_lock))!=0)return r;
	r=penpartner_stop(tablet);
	mutex_unlock(&tablet->lifecycle_lock);
	return r;
}

static int penpartner_reset_complete(usb_interface*interface,int status){
	usb_wacom_penpartner*tablet=usb_get_intfdata(interface);
	usb_device*udev;
	int r;
	if(!tablet)return 0;
	if((r=mutex_lock_uninterruptible(&tablet->lifecycle_lock))!=0)return r;
	tablet->pre_disconnect_stopped=false;
	tablet->resume_retries=0;
	__atomic_store_n(&tablet->resume_blocked,false,__ATOMIC_RELEASE);
	if(tablet->detached||tablet->worker){
		mutex_unlock(&tablet->lifecycle_lock);
		return 0;
	}
	udev=interface->udev;
	if(status==ENODEV||!udev||!usb_device_is_registered(udev)){
		mutex_unlock(&tablet->lifecycle_lock);
		return 0;
	}
	r=usb_control_msg(
		udev,USB_DIR_OUT|USB_TYPE_CLASS|USB_RECIP_INTERFACE,HID_REQ_SET_IDLE,
		0,tablet->interface->number,NULL,0,NULL
	);
	if(r&&r!=EPIPE&&r!=ENOTSUP){
		mutex_unlock(&tablet->lifecycle_lock);
		return r;
	}
	if((r=penpartner_set_mode(tablet))!=0){
		mutex_unlock(&tablet->lifecycle_lock);
		return r;
	}
	r=penpartner_resume(tablet);
	mutex_unlock(&tablet->lifecycle_lock);
	return r;
}

static void penpartner_disconnect(usb_interface*interface){
	usb_wacom_penpartner*tablet=usb_get_intfdata(interface);
	int r;
	if(!tablet)return;
	__atomic_store_n(&tablet->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&tablet->resume_work);
	if((r=mutex_lock_uninterruptible(&tablet->lifecycle_lock))!=0){
		log_error("%s: lock Wacom PenPartner failed: %s",interface->udev->name,strerror(r));
		return;
	}
	tablet->pre_disconnect_stopped=false;
	tablet->detached=true;
	if((r=penpartner_stop(tablet))!=0){
		log_error("%s: stop Wacom PenPartner failed: %s",interface->udev->name,strerror(r));
		mutex_unlock(&tablet->lifecycle_lock);
		return;
	}
	usb_set_intfdata(interface,NULL);
	penpartner_detach_input_locked(tablet);
	mutex_unlock(&tablet->lifecycle_lock);
	free(tablet);
}

static const usb_device_id penpartner_ids[]={
	{
		.match_flags=USB_DEVICE_ID_MATCH_VENDOR|USB_DEVICE_ID_MATCH_PRODUCT|USB_DEVICE_ID_MATCH_INT_CLASS,
		.idVendor=WACOM_VENDOR_ID,
		.idProduct=PENPARTNER_PRODUCT_ID,
		.bInterfaceClass=USB_CLASS_HID,
	},
	{},
};

static usb_driver penpartner_driver={
	.name="usb-wacom-penpartner",
	.id_table=penpartner_ids,
	.probe=penpartner_probe,
	.disconnect=penpartner_disconnect,
	.pre_disconnect=penpartner_pre_disconnect,
	.pre_disconnect_abort=penpartner_pre_disconnect_abort,
	.reset_prepare=penpartner_reset_prepare,
	.reset_complete=penpartner_reset_complete,
};

static void penpartner_init(void){
	int r=usb_register_driver(&penpartner_driver);
	if(r&&r!=EEXIST)log_warn("register Wacom PenPartner driver failed: %s",strerror(r));
}

KERNEL_CONSTRUCTOR(penpartner_init);
