/* SPDX-License-Identifier: GPL-2.0-or-later */
/* HID generic driver adapted from Linux drivers/hid/hid-generic.c. */

#define TAG "hid-generic"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<stddef.h>
#include<stdint.h>
#include<stdbool.h>
#include<stdlib.h>
#include<stdio.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/core/initdata.h>
#include<kernel/usb/usb.h>
#include"hid.h"

static void hid_generic_detach_endpoints_locked(hid_device*hid){
	hid_ipcbus_disconnect(hid);
	hidinput_disconnect(hid);
	hidraw_disconnect(hid);
}

static void hid_generic_resume_work(work_struct*work){
	delayed_work*dw=to_delayed_work(work);
	hid_device*hid=container_of(dw,hid_device,resume_work);
	usb_interface*interface;
	int r;
	if(__atomic_load_n(&hid->resume_blocked,__ATOMIC_ACQUIRE))return;
	if(mutex_lock_uninterruptible(&hid->lifecycle_lock)!=0)return;
	if(__atomic_load_n(&hid->resume_blocked,__ATOMIC_ACQUIRE)||
	   hid->detached||!hid->pre_disconnect_stopped||
	   hid->worker||!hid->input_urb_poisoned){
		mutex_unlock(&hid->lifecycle_lock);
		return;
	}
	interface=hid->interface;
	if(!interface||!interface->udev||!usb_device_is_registered(interface->udev)){
		hid->pre_disconnect_stopped=false;
		mutex_unlock(&hid->lifecycle_lock);
		return;
	}
	r=usbhid_resume(hid);
	if(!r){
		hid->pre_disconnect_stopped=false;
		hid->resume_retries=0;
		mutex_unlock(&hid->lifecycle_lock);
		return;
	}
	if(__atomic_load_n(&hid->resume_blocked,__ATOMIC_ACQUIRE)){
		mutex_unlock(&hid->lifecycle_lock);
		return;
	}
	if(++hid->resume_retries<HID_RESUME_MAX_RETRIES){
		if(schedule_delayed_work(&hid->resume_work,HID_RESUME_RETRY_DELAY_MS)||
		   __atomic_load_n(&hid->resume_blocked,__ATOMIC_ACQUIRE)){
			mutex_unlock(&hid->lifecycle_lock);
			return;
		}
	}
	hid->pre_disconnect_stopped=false;
	hid->detached=true;
	log_error(
		"%s: resume generic HID worker failed after %u retries (%s); detaching HID endpoints",
		interface->udev->name,hid->resume_retries,strerror(r)
	);
	hid_generic_detach_endpoints_locked(hid);
	mutex_unlock(&hid->lifecycle_lock);
}

static int hid_generic_probe(usb_interface*interface,const usb_device_id*id){
	hid_device*hid;
	int r;
	(void)id;
	if(unlikely(!interface||!interface->udev))return EINVAL;
	if(unlikely(!(hid=zalloc(sizeof(*hid)))))return ENOMEM;
	mutex_init(&hid->lifecycle_lock,"hid-generic");
	INIT_DELAYED_WORK(&hid->resume_work,hid_generic_resume_work);
	hid->interface=interface;
	snprintf(
		hid->name,sizeof(hid->name),"USB HID %04x:%04x",
		usb_get_le16(&interface->udev->descriptor.idVendor),usb_get_le16(&interface->udev->descriptor.idProduct)
	);
	snprintf(hid->phys,sizeof(hid->phys),"usb%d-%u/input%u",interface->udev->bus->busnum,interface->udev->port,interface->number);
	if((r=usbhid_get_report_descriptor(hid))!=0)goto fail;
	if((r=hidraw_connect(hid))!=0)goto fail;
	r=hidinput_connect(hid);
	if(r&&r!=ENODEV)goto fail;
	if((r=usbhid_start(hid))!=0)goto fail;
	if((r=hid_ipcbus_connect(hid))!=0)goto fail;
	usb_set_intfdata(interface,hid);
	log_info("%s: generic HID input ready",interface->udev->name);
	return 0;
fail:
	__atomic_store_n(&hid->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&hid->resume_work);
	if(hid->worker)(void)usbhid_stop(hid);
	hid_generic_detach_endpoints_locked(hid),usbhid_release(hid),free(hid);
	return r;
}

static void hid_generic_pre_disconnect(usb_interface*interface){
	hid_device*hid=usb_get_intfdata(interface);
	if(!hid)return;
	__atomic_store_n(&hid->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&hid->resume_work);
	if(mutex_lock_uninterruptible(&hid->lifecycle_lock)!=0)return;
	if(!hid->detached&&hid->worker&&usbhid_stop(hid)==0)
		hid->pre_disconnect_stopped=true;
	mutex_unlock(&hid->lifecycle_lock);
}

static void hid_generic_pre_disconnect_abort(usb_interface*interface){
	hid_device*hid=usb_get_intfdata(interface);
	int r;
	if(!hid)return;
	if(mutex_lock_uninterruptible(&hid->lifecycle_lock)!=0)return;
	if(!hid->pre_disconnect_stopped||hid->detached){
		hid->pre_disconnect_stopped=false;
		mutex_unlock(&hid->lifecycle_lock);
		return;
	}
	if(hid->worker||!hid->input_urb_poisoned||
	   !interface->udev||!usb_device_is_registered(interface->udev)){
		hid->pre_disconnect_stopped=false;
		mutex_unlock(&hid->lifecycle_lock);
		return;
	}
	__atomic_store_n(&hid->resume_blocked,false,__ATOMIC_RELEASE);
	r=usbhid_resume(hid);
	if(!r){
		hid->pre_disconnect_stopped=false;
		hid->resume_retries=0;
	}else{
		hid->resume_retries=0;
		if(schedule_delayed_work(&hid->resume_work,HID_RESUME_RETRY_DELAY_MS)){
			log_warn("%s: resume generic HID worker failed: %s; scheduling retry",
				 interface->udev->name,strerror(r));
		}else{
			hid->pre_disconnect_stopped=false;
			hid->detached=true;
			log_error("%s: resume generic HID worker failed (%s) and retry scheduling failed; detaching HID endpoints",
				  interface->udev->name,strerror(r));
			hid_generic_detach_endpoints_locked(hid);
		}
	}
	mutex_unlock(&hid->lifecycle_lock);
}

static int hid_generic_reset_prepare(usb_interface*interface){
	hid_device*hid=usb_get_intfdata(interface);
	int r;
	if(!hid)return 0;
	__atomic_store_n(&hid->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&hid->resume_work);
	if((r=mutex_lock_uninterruptible(&hid->lifecycle_lock))!=0)return r;
	r=usbhid_stop(hid);
	mutex_unlock(&hid->lifecycle_lock);
	return r;
}

static int hid_generic_reset_complete(usb_interface*interface,int status){
	hid_device*hid=usb_get_intfdata(interface);
	int r;
	if(!hid)return 0;
	if((r=mutex_lock_uninterruptible(&hid->lifecycle_lock))!=0)return r;
	hid->pre_disconnect_stopped=false;
	hid->resume_retries=0;
	__atomic_store_n(&hid->resume_blocked,false,__ATOMIC_RELEASE);
	if(hid->detached||hid->worker||status==ENODEV||
	   !interface->udev||!usb_device_is_registered(interface->udev)){
		mutex_unlock(&hid->lifecycle_lock);
		return 0;
	}
	r=usbhid_restart(hid);
	mutex_unlock(&hid->lifecycle_lock);
	return r;
}

static void hid_generic_disconnect(usb_interface*interface){
	hid_device*hid=usb_get_intfdata(interface);
	int r;
	if(!hid)return;
	__atomic_store_n(&hid->resume_blocked,true,__ATOMIC_RELEASE);
	(void)cancel_delayed_work_sync(&hid->resume_work);
	if((r=mutex_lock_uninterruptible(&hid->lifecycle_lock))!=0){
		log_error("%s: lock generic HID failed: %s",interface->udev->name,strerror(r));
		return;
	}
	hid->pre_disconnect_stopped=false;
	hid->detached=true;
	if((r=usbhid_stop(hid))!=0){
		log_error("%s: stop generic HID worker failed: %s",interface->udev->name,strerror(r));
		mutex_unlock(&hid->lifecycle_lock);
		return;
	}
	usb_set_intfdata(interface,NULL);
	hid_generic_detach_endpoints_locked(hid);
	mutex_unlock(&hid->lifecycle_lock);
	usbhid_release(hid),free(hid);
}

static const usb_device_id hid_generic_ids[]={
	{
		.match_flags=USB_DEVICE_ID_MATCH_INT_CLASS,
		.bInterfaceClass=USB_CLASS_HID,
	},
	{},
};

static usb_driver hid_generic_driver={
	.name="hid-generic",
	.id_table=hid_generic_ids,
	.probe=hid_generic_probe,
	.disconnect=hid_generic_disconnect,
	.pre_disconnect=hid_generic_pre_disconnect,
	.pre_disconnect_abort=hid_generic_pre_disconnect_abort,
	.reset_prepare=hid_generic_reset_prepare,
	.reset_complete=hid_generic_reset_complete,
	.fallback=true,
};

static void hid_generic_init(void){
	int r=usb_register_driver(&hid_generic_driver);
	if(r&&r!=EEXIST)log_warn("register generic HID driver failed: %s",strerror(r));
}

KERNEL_CONSTRUCTOR(hid_generic_init);
