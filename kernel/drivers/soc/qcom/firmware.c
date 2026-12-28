/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "qcom-firmware"
#include<kernel/soc/qcom/firmware.h>
#include<kernel/soc/qcom/mdt-loader.h>
#include<kernel/core/board-serial.h>
#include<kernel/fs/filesystem.h>
#include<stdio.h>
#include<kernel/core/log.h>

/* As Android's ueventd looks: what the board's maker put in odm goes before the vendor's. */
static const char*const firmware_partitions[]={"odm","vendor"};

typedef struct firmware_search{
	const firmware**out;
	const char*name;
	device*dev;
	size_t max;
	bool unavailable;	/* a partition is not there, or not yet */
	bool absent;	/* one was there without the file */
	bool unsupported;	/* one has a filesystem that cannot be read here */
	int result;	/* once the search is over */
}firmware_search;

/*
 * Whether the search is over: the file is found, or a place that may have it
 * cannot be read now. Another file of that name must not take its place.
 */
static bool search_over(firmware_search*search,int error){
	if(error==ENXIO||error==ENODEV)search->unavailable=true;
	else if(error==ENOENT||error==ENOTDIR)search->absent=true;
	else if(error==ENOTSUP)search->unsupported=true;
	else{
		search->result=error;
		return true;
	}
	return false;
}

static bool search_partition(firmware_search*search,const char*partition){
	return search_over(search,request_firmware_partition_max(search->out,partition,"firmware",search->name,search->dev,search->max));
}

int qcom_request_firmware_partitions(const firmware**out,const char*name,device*dev){
	return qcom_request_firmware_partitions_max(out,name,dev,SIZE_MAX);
}

int qcom_request_firmware_partitions_max(const firmware**out,const char*name,device*dev,size_t max){
	firmware_search search={.out=out,.name=name,.dev=dev,.max=max};
	char partition[FILE_NAME_MAX];
	const char*suffix=board_slot_suffix();
	int error=request_firmware_in_max(out,QCOM_FIRMWARE_PARTITION_DIR,name,dev,max);
	if(!firmware_missing(error))return error;
	(void)search_over(&search,error);
	for(unsigned i=0;i<ARRAY_SIZE(firmware_partitions);i++){
		int length=snprintf(partition,sizeof(partition),"%s%s",firmware_partitions[i],suffix);
		if(length<0||(size_t)length>=sizeof(partition))return ENAMETOOLONG;
		if(search_partition(&search,partition)||(suffix[0]&&search_partition(&search,firmware_partitions[i])))return search.result;
	}
	/* A RAM boot can run from a slot that has no system installed. */
	for(char slot='a';slot<='b';slot++){
		if(suffix[0]=='_'&&suffix[1]==slot&&!suffix[2])continue;
		for(unsigned i=0;i<ARRAY_SIZE(firmware_partitions);i++){
			snprintf(partition,sizeof(partition),"%s_%c",firmware_partitions[i],slot);
			if(!search_partition(&search,partition))continue;
			if(!search.result)
				log_warning("firmware %s comes from %s, not the boot slot's %s partition",name,partition,firmware_partitions[i]);
			return search.result;
		}
	}
	/* What cannot be read may have had it. */
	if(search.unsupported)return ENOTSUP;
	if(search.unavailable)return firmware_storage_available()?ENOENT:EPROBE_DEFER;
	/* An absent optional partition cannot turn a missing file into a retry. */
	return search.absent?ENOENT:error;
}
