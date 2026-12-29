/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"bootmgrd.h"
#include<errno.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

/*
 * Tells the next OS which disk image it is started from. The driver that opens
 * the image there knows its own path only from the registry inside it, and a
 * copied or renamed image still has the old one, so C: would be another file.
 *
 * It is a volatile variable of the runtime that the loader runs in, so nothing
 * is written to flash and no other start has it. If the variable cannot be
 * set for an image entry, that launch must abort rather than let the guest
 * driver fall back to a stale registry path.
 */

#define IMAGE_VARIABLES_PATH "/kernel/efi/variables"
#define IMAGE_BLOCK_PATH "/kernel/block"
#define IMAGE_VARIABLE_NAME "AuxBootImage"
/* Boot services and runtime access, not non-volatile. */
#define IMAGE_VARIABLE_ATTRIBUTES 6
#define IMAGE_VARIABLE_VERSION 1U
#define IMAGE_VARIABLE_HEADER 36U
/* The kernel's name for the encrypted userdata as the source of its mount. */
#define IMAGE_USERDATA "userdata"
#define IMAGE_LIST_ATTEMPTS 8U

/* {09ad5526-f0f4-4d99-b23d-9ecccdbb2303} */
static const uint8_t image_variable_guid[16]={
	0x26,0x55,0xad,0x09,0xf4,0xf0,0x99,0x4d,0xb2,0x3d,0x9e,0xcc,0xcd,0xbb,0x23,0x03,
};

static void image_put(uint8_t*out,uint32_t value,unsigned bytes){
	for(unsigned i=0;i<bytes;i++)out[i]=(uint8_t)(value>>(i*8U));
}

/* The bytes of a GUID in text as a GPT has them. */
static bool image_guid_parse(const char*text,uint8_t guid[16]){
	static const uint8_t place[16]={3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};
	size_t at=0;
	if(!text||strlen(text)!=36U)return false;
	for(unsigned i=0;i<16U;i++){
		unsigned value=0;
		if((i==4U||i==6U||i==8U||i==10U)&&text[at++]!='-')return false;
		for(unsigned digit=0;digit<2U;digit++){
			char c=text[at++];
			if(c>='0'&&c<='9')value=value<<4|(unsigned)(c-'0');
			else if(c>='a'&&c<='f')value=value<<4|(unsigned)(c-'a'+10);
			else if(c>='A'&&c<='F')value=value<<4|(unsigned)(c-'A'+10);
			else return false;
		}
		guid[place[i]]=(uint8_t)value;
	}
	return true;
}

/* An absolute path without empty, "." and ".." parts. */
static bool image_path_valid(const char*path){
	if(path[0]!='/')return false;
	while(*path){
		size_t length=strcspn(++path,"/");
		if(!length||(length==1U&&path[0]=='.')||(length==2U&&path[0]=='.'&&path[1]=='.'))return false;
		path+=length;
	}
	return true;
}

static bool image_guid_nonzero(const uint8_t guid[16]){
	for(unsigned i=0;i<16U;i++)if(guid[i])return true;
	return false;
}

size_t bootmgrd_image_encode(const uint8_t guid[16],const char*path,uint8_t*out,size_t size){
	size_t length=strlen(path),total=IMAGE_VARIABLE_HEADER+length;
	if(!image_guid_nonzero(guid)||!image_path_valid(path)||total>size)return 0;
	memcpy(out,"ABIM",4);
	image_put(out+4,IMAGE_VARIABLE_VERSION,2);
	image_put(out+6,IMAGE_VARIABLE_HEADER,2);
	image_put(out+8,(uint32_t)total,4);
	image_put(out+12,0,4);
	memcpy(out+16,guid,16);
	image_put(out+32,(uint32_t)length,4);
	memcpy(out+IMAGE_VARIABLE_HEADER,path,length);
	return total;
}

/* What is mounted at the folder of the images, for a device its name alone. */
static bool image_mount_source(char*name,size_t size,bool*device){
	char line[512],source[128],target[256];
	bool found=false;
	FILE*file=fopen("/proc/mounts","re");
	if(!file)return false;
	while(fgets(line,sizeof(line),file)){
		if(sscanf(line,"%127s %255s",source,target)!=2||strcmp(target,BOOTMENU_ANDROID_DATA))continue;
		/* The last one covers those before it. */
		*device=!strncmp(source,"/dev/",5);
		found=strlcpy(name,*device?source+5:source,size)<size;
	}
	fclose(file);
	return found;
}

/* Disks made from files may hold a partition of any name. */
static bool image_disk_physical(const char*name){
	return strncmp(name,"dm-",3)&&strncmp(name,"vdisk",5)&&strncmp(name,"loop",4);
}

size_t bootmgrd_image_partition(ipcbus_view entries,const char*source,bool device,uint8_t guid[16]){
	size_t found=0;
	for(size_t i=0;i<ipcbus_view_count(entries);i++){
		ipcbus_view item=ipcbus_view_at(entries,i);
		const char*name=ipcbus_view_string(ipcbus_view_get(item,"name"),NULL);
		const char*label=ipcbus_view_string(ipcbus_view_get(item,"label"),NULL);
		const char*partuuid=ipcbus_view_string(ipcbus_view_get(item,"partuuid"),NULL);
		if(!name||!image_disk_physical(name)||(device?strcmp(name,source):!label||strcmp(label,source)))continue;
		if(image_guid_parse(partuuid,guid))found++;
	}
	return found;
}

/* 0 with the GUID of the one partition that source is, or -errno. */
static int image_find_partition(int bus,const char*source,bool device,uint8_t guid[16]){
	for(unsigned attempt=0;attempt<IMAGE_LIST_ATTEMPTS;attempt++){
		ipcbus_writer query;
		size_t found=0;
		bool more=true;
		int error=0;
		ipcbus_writer_init(&query,NULL,0);
		while(more&&!error){
			ipcbus_result result={0};
			int r=query.len?
				ipcbus_call_method_writer(bus,IMAGE_BLOCK_PATH,"BlockListPage",&query,&result):
				ipcbus_call_method(bus,IMAGE_BLOCK_PATH,"BlockListPage",NULL,&result);
			if(r<0)error=errno?:EIO;
			else if(result.status<0)error=-result.status;
			else{
				ipcbus_view next=ipcbus_view_get(result.value,"next");
				found+=bootmgrd_image_partition(ipcbus_view_get(result.value,"entries"),source,device,guid);
				more=next.at&&!ipcbus_view_is_null(next);
				ipcbus_writer_reset(&query);
				if(more){
					ipcbus_write_map_begin(&query);
					ipcbus_write_key(&query,"cursor");
					ipcbus_write_view(&query,next);
					ipcbus_write_map_end(&query);
					error=query.error;
				}
			}
			ipcbus_result_release(bus,&result);
		}
		ipcbus_writer_fini(&query);
		/* The disks changed between two pages. */
		if(error==EAGAIN)continue;
		if(error)return -error;
		return found==1U?0:found?-ENOTUNIQ:-ENODEV;
	}
	return -EAGAIN;
}

int bootmgrd_image_set(int bus,uint64_t id,uint64_t generation,const void*data,size_t size){
	ipcbus_result result={0};
	ipcbus_writer writer;
	int r;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"Id");ipcbus_write_int(&writer,(int64_t)id);
	ipcbus_write_key(&writer,"Generation");ipcbus_write_int(&writer,(int64_t)generation);
	ipcbus_write_key(&writer,"Name");ipcbus_write_string(&writer,IMAGE_VARIABLE_NAME);
	ipcbus_write_key(&writer,"Guid");ipcbus_write_blob(&writer,image_variable_guid,sizeof(image_variable_guid));
	ipcbus_write_key(&writer,"Attributes");ipcbus_write_int(&writer,IMAGE_VARIABLE_ATTRIBUTES);
	ipcbus_write_key(&writer,"Data");ipcbus_write_blob(&writer,data,size);
	ipcbus_write_map_end(&writer);
	if(writer.error)r=-writer.error;
	else if(ipcbus_call_method_writer(bus,IMAGE_VARIABLES_PATH,"Set",&writer,&result)<0)r=-(errno?:EIO);
	else r=result.status<0?result.status:0;
	ipcbus_result_release(bus,&result);
	if(!r){
		int64_t attributes=0;
		size_t got=0;
		ipcbus_writer_reset(&writer);
		ipcbus_write_map_begin(&writer);
		ipcbus_write_key(&writer,"Id");ipcbus_write_int(&writer,(int64_t)id);
		ipcbus_write_key(&writer,"Generation");ipcbus_write_int(&writer,(int64_t)generation);
		ipcbus_write_key(&writer,"Name");ipcbus_write_string(&writer,IMAGE_VARIABLE_NAME);
		ipcbus_write_key(&writer,"Guid");ipcbus_write_blob(&writer,image_variable_guid,sizeof(image_variable_guid));
		ipcbus_write_map_end(&writer);
		if(writer.error)r=-writer.error;
		else if(ipcbus_call_method_writer(bus,IMAGE_VARIABLES_PATH,"Get",&writer,&result)<0)r=-(errno?:EIO);
		else if(result.status<0)r=result.status;
		else{
			const void*value=ipcbus_view_blob(ipcbus_view_get(result.value,"Data"),&got);
			if(!value||got!=size||memcmp(value,data,size)||
				!ipcbus_view_int(ipcbus_view_get(result.value,"Attributes"),&attributes)||
				attributes!=IMAGE_VARIABLE_ATTRIBUTES)
				r=-EIO;
		}
		ipcbus_result_release(bus,&result);
	}
	ipcbus_writer_fini(&writer);
	return r;
}

int bootmgrd_tell_image(int bus,const char*image,uint64_t id,uint64_t generation){
	uint8_t data[IMAGE_VARIABLE_HEADER+BOOTMENU_IMAGE_MAX],guid[16];
	char source[BOOTMENU_DEVICE_MAX];
	bool device=false;
	size_t size=0;
	int r=-ENODEV;
	if(!image||!image[0])return 0;
	if(!image_path_valid(image))r=-EINVAL;
	else if(image_mount_source(source,sizeof(source),&device)&&(device||!strcmp(source,IMAGE_USERDATA)))
		r=image_find_partition(bus,source,device,guid);
	if(!r&&!(size=bootmgrd_image_encode(guid,image,data,sizeof(data))))r=-EINVAL;
	if(!r)r=bootmgrd_image_set(bus,id,generation,data,size);
	if(r)fprintf(stderr,"bootmgrd: the next OS is not told that it starts from %s: %s\n",image,strerror(-r));
	else fprintf(stderr,"bootmgrd: told the next OS that it starts from %s\n",image);
	return r;
}
