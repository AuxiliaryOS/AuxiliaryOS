/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Reads the disks of utils/vdisk-vhdx-fixtures.py, and damages them in place. */
#define TAG "vdisk-vhdx-test"
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<stdio.h>
#include<kernel/core/log.h>
#include<kernel/crc32.h>
#include<kernel/crypt/hash.h>
#include<kernel/fs/filesystem.h>
#include<kernel/mm/memory.h>
#include<kernel/storage/block.h>
#include<kernel/storage/block-registry.h>
#include<kernel/storage/vdisk.h>
#include"../../drivers/storage/vdisk/vdisk-private.h"

#define VHDX_TEST_DIR "/vdisk-fixtures/vhdx/"
#define VHDX_TEST_FIELDS 16U
#define VHDX_TEST_SEED 0x5d15c0deU
#define VHDX_TEST_READ (1U<<20)

static uint32_t vhdx_test_state;

/* The same numbers in every run. */
static uint32_t vhdx_test_random(void){
	uint32_t x=vhdx_test_state;
	x^=x<<13;x^=x>>17;x^=x<<5;
	return vhdx_test_state=x;
}

static int vhdx_test_file(const char*name,int flags,file**out){
	char path[FILE_PATH_MAX];
	int n=snprintf(path,sizeof(path),VHDX_TEST_DIR "%s",name);
	*out=NULL;
	if(n<0||(size_t)n>=sizeof(path))return ENAMETOOLONG;
	return file_open(NULL,out,path,flags);
}

static int vhdx_test_open(const char*name,vdisk_image**out){
	file*fo;
	int r;
	*out=NULL;
	if((r=vhdx_test_file(name,FILE_READ,&fo)))return r;
	r=vdisk_open_file(fo,NULL,NULL,out);
	file_unref(fo);
	return r;
}

static int vhdx_test_make(file*folder,const char*name,const uint8_t**at,const uint8_t*end,uint8_t*page){
	file*fo=NULL;
	uint64_t size,offset;
	uint32_t pieces,length;
	uint16_t value;
	int r;
	if(end-*at<12)return EINVAL;
	memcpy(&size,*at,8);memcpy(&pieces,*at+8,4);
	*at+=12;
	if((r=file_create(folder,&fo,name,FILE_RW,0600)))return r;
	r=file_truncate(fo,size);
	while(!r&&pieces--){
		if(end-*at<14){r=EINVAL;break;}
		memcpy(&offset,*at,8);memcpy(&length,*at+8,4);memcpy(&value,*at+12,2);
		*at+=14;
		if(offset>size||length>size-offset||(value>0xff&&(size_t)(end-*at)<length)){r=EINVAL;break;}
		if(value>0xff){
			r=file_pwrite(fo,(off_t)offset,*at,length);
			*at+=length;
			continue;
		}
		memset(page,value,4096);
		for(uint64_t done=0;!r&&done<length;done+=4096U)
			r=file_pwrite(fo,(off_t)(offset+done),page,(size_t)MIN(length-done,(uint64_t)4096U));
	}
	file_unref(fo);
	return r;
}

/* Makes the files of vhdx.pack, or removes them. The generator says how they are packed. */
static int vhdx_test_files(bool make){
	char name[FILE_NAME_MAX];
	uint8_t*data=NULL,*page=malloc(4096);
	const uint8_t*at,*end;
	uint64_t size=0;
	uint16_t length;
	file*fo=NULL,*folder=NULL;
	int r=page?file_open(NULL,&folder,"/vdisk-fixtures/vhdx",FILE_READ|FILE_DIR):ENOMEM;
	if(!r)r=vhdx_test_file("vhdx.pack",FILE_READ,&fo);
	if(!r)r=file_get_size64(fo,&size);
	if(!r&&!(data=kvmalloc((size_t)size)))r=ENOMEM;
	if(!r)r=file_pread(fo,0,data,(size_t)size);
	at=data;
	end=data?data+size:NULL;
	while(!r&&at<end){
		if(end-at<2){r=EINVAL;break;}
		memcpy(&length,at,2);
		at+=2;
		if(length>=sizeof(name)||(size_t)(end-at)<length){r=EINVAL;break;}
		memcpy(name,at,length);
		name[length]=0;
		at+=length;
		if(make)r=vhdx_test_make(folder,name,&at,end,page);
		else{
			/* what is in it is passed over by its lengths */
			uint32_t pieces=0;
			if(end-at<12)r=EINVAL;
			else{
				memcpy(&pieces,at+8,4);
				at+=12;
			}
			for(;!r&&pieces;pieces--){
				uint32_t bytes;
				uint16_t value;
				if(end-at<14){r=EINVAL;break;}
				memcpy(&bytes,at+8,4);memcpy(&value,at+12,2);
				at+=14;
				if(value<=0xff)continue;
				if((size_t)(end-at)<bytes)r=EINVAL;
				else at+=bytes;
			}
			if(!r)r=file_remove_name_kernel(folder,name);
		}
	}
	if(fo)file_unref(fo);
	if(folder)file_unref(folder);
	kvfree(data);
	free(page);
	return r;
}

/* The whole disk in pieces of any size, so that they begin and end within sectors. */
static int vhdx_test_hash(vdisk_image*image,char out[65]){
	crypto_hash*hash=crypto_hash_create(CRYPTO_ALGORITHM_SHA256);
	uint8_t digest[CRYPTO_SHA256_DIGEST_SIZE],*data=kvmalloc((size_t)image->virtual_size);
	uint64_t at=0;
	int r=hash&&data?0:ENOMEM;
	while(!r&&at<image->virtual_size){
		uint64_t most=vhdx_test_random()%4U?70000U:3U<<20,length=1U+vhdx_test_random()%most;
		length=MIN(length,image->virtual_size-at);
		r=vdisk_read(image,at,data+at,(size_t)length);
		at+=length;
	}
	if(!r)r=crypto_hash_update(hash,data,(size_t)image->virtual_size);
	if(!r)r=crypto_hash_final(hash,digest,sizeof(digest));
	for(unsigned i=0;!r&&i<sizeof(digest);i++)snprintf(out+i*2U,3,"%02x",digest[i]);
	if(hash)crypto_hash_free(hash);
	kvfree(data);
	return r;
}

/* good FILE SIZE SECTOR DEPTH SHA256 */
static bool vhdx_test_good(char**f,unsigned count){
	vdisk_image*image;
	char hash[65]="";
	bool ok;
	int r;
	if(count!=6)return false;
	if((r=vhdx_test_open(f[1],&image))){
		log_error("FAIL: VHDX %s: open: %d",f[1],r);
		return false;
	}
	r=vhdx_test_hash(image,hash);
	ok=!r&&!strcmp(image->format->name,"vhdx")&&image->read_only&&
		image->virtual_size==strtoull(f[2],NULL,10)&&
		image->logical_block_size==strtoul(f[3],NULL,10)&&
		vdisk_chain_depth(image)==strtoul(f[4],NULL,10)&&!strcmp(hash,f[5])&&
		vdisk_write(image,0,hash,1)==EROFS;
	if(!ok)log_error("FAIL: VHDX %s: read %d, %llu bytes, sector %u, depth %u, %s",f[1],r,
		(unsigned long long)image->virtual_size,image->logical_block_size,
		vdisk_chain_depth(image),hash);
	vdisk_close(image);
	return ok;
}

static int vhdx_test_errno(const char*name){
	static const struct{const char*name;int value;}names[]={
		{"EINVAL",EINVAL},{"EUCLEAN",EUCLEAN},{"ENOENT",ENOENT},{"EFBIG",EFBIG},
		{"ENOTSUP",ENOTSUP},{"ESTALE",ESTALE},
	};
	for(size_t i=0;i<ARRAY_SIZE(names);i++)
		if(!strcmp(names[i].name,name))return names[i].value;
	return -1;
}

static int vhdx_test_digit(char c){
	return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;
}

/* Swaps OFFSET:HEX with what the file has there, so a second time puts it back. */
static int vhdx_test_patch(file*fo,char*patch){
	static const char digits[]="0123456789abcdef";
	char*hex=strchr(patch,':');
	uint64_t at=strtoull(patch,NULL,10);
	size_t length;
	uint8_t*data;
	int r=0;
	if(!hex)return EINVAL;
	length=strlen(++hex)/2U;
	if(!(data=malloc(length*2U)))return ENOMEM;
	for(size_t i=0;!r&&i<length;i++){
		int high=vhdx_test_digit(hex[i*2U]),low=vhdx_test_digit(hex[i*2U+1U]);
		if(high<0||low<0)r=EINVAL;
		else data[i]=(uint8_t)(high<<4|low);
	}
	if(!r)r=file_pread(fo,(off_t)at,data+length,length);
	if(!r)r=file_pwrite(fo,(off_t)at,data,length);
	for(size_t i=0;!r&&i<length;i++){
		hex[i*2U]=digits[data[length+i]>>4];
		hex[i*2U+1U]=digits[data[length+i]&0xf];
	}
	free(data);
	return r;
}

/* bad ERRNO OPEN PATCHED OFFSET:HEX... */
static bool vhdx_test_bad(char**f,unsigned count,unsigned line){
	vdisk_image*image=NULL;
	file*fo;
	int r,status=0,wanted;
	if(count<5||(wanted=vhdx_test_errno(f[1]))<0)return false;
	r=vhdx_test_file(f[3],FILE_RW,&fo);
	if(!r){
		for(unsigned i=4;!r&&i<count;i++)r=vhdx_test_patch(fo,f[i]);
		if(!r&&!(status=vhdx_test_open(f[2],&image)))vdisk_close(image);
		for(unsigned i=count;!r&&i-->4;)r=vhdx_test_patch(fo,f[i]);
		file_unref(fo);
	}
	if(!r&&status==wanted)return true;
	log_error("FAIL: VHDX line %u, %s: %s wanted, open %d, patch %d",line,f[2],f[1],status,r);
	return false;
}

/* Changes some bytes, keeps the checksum right most times, and uses what still opens. */
static int vhdx_test_damage(const char*name,file*fo,uint8_t*data,unsigned*opened){
	static uint8_t before[65536],now[65536];
	const uint32_t where=vhdx_test_random()%8U;
	vdisk_image*image;
	uint64_t at;
	size_t length;
	int r;
	switch(where){
		case 0:at=0x10000U<<(vhdx_test_random()%2U);length=4096;break;
		case 1:at=0x30000U+0x10000U*(vhdx_test_random()%2U);length=65536;break;
		case 2:case 3:at=2U<<20;length=1024;break;
		case 4:at=(2U<<20)+65536U;length=1024;break;
		case 5:case 6:at=(3U<<20)+(vhdx_test_random()%3U?0:vhdx_test_random()%256U*4096U);length=4096;break;
		default:at=vhdx_test_random()%768U*4096U;length=4096;break;
	}
	if((r=file_pread(fo,(off_t)at,before,length)))return r;
	memcpy(now,before,length);
	for(uint32_t left=1U+vhdx_test_random()%4U;left;left--){
		size_t byte=vhdx_test_random()%(vhdx_test_random()%3U?256U:length);
		uint32_t value=vhdx_test_random();
		now[byte]=value%3U?(uint8_t)(value>>8):now[byte]^(uint8_t)(1U<<(value>>8)%8U);
	}
	if(where<2&&vhdx_test_random()%8U){
		uint32_t sum;
		memset(now+4,0,4);
		sum=~crc32c(~0U,now,length);
		memcpy(now+4,&sum,4);
	}
	if((r=file_pwrite(fo,(off_t)at,now,length)))return r;
	if(!vhdx_test_open(name,&image)){
		(*opened)++;
		for(unsigned i=0;i<8;i++){
			uint64_t from=((uint64_t)vhdx_test_random()<<32|vhdx_test_random())%image->virtual_size;
			/* It may fail. It may not touch anything else. */
			(void)vdisk_read(image,from,data,(size_t)MIN(image->virtual_size-from,(uint64_t)VHDX_TEST_READ));
		}
		vdisk_close(image);
	}
	return file_pwrite(fo,(off_t)at,before,length);
}

/* fuzz FILE COUNT */
static bool vhdx_test_fuzz(char**f,unsigned count){
	unsigned long times=count==3?strtoul(f[2],NULL,10):0;
	uint8_t*data=kvmalloc(VHDX_TEST_READ);
	vdisk_image*image=NULL;
	file*fo=NULL;
	unsigned opened=0;
	int r=data?vhdx_test_file(f[1],FILE_RW,&fo):ENOMEM;
	vhdx_test_state=VHDX_TEST_SEED;
	for(unsigned long i=0;!r&&i<times;i++)r=vhdx_test_damage(f[1],fo,data,&opened);
	if(fo)file_unref(fo);
	kvfree(data);
	/* All of it was put back. */
	if(!r&&!(r=vhdx_test_open(f[1],&image)))vdisk_close(image);
	log_info("VHDX %s: %lu damaged from seed %#x, %u opened",f[1],times,VHDX_TEST_SEED,opened);
	if(!r&&times)return true;
	log_error("FAIL: VHDX fuzz %s: %d",f[1],r);
	return false;
}

/* As vhdmap asks for it: a disk like others, with the sectors of the image. */
static bool vhdx_test_device(void){
	struct vdisk_device_result made;
	vdisk_image*image=NULL;
	gendisk*disk=NULL;
	file*fo=NULL;
	uint8_t*data=malloc(16384);
	bool ok=false;
	int r;
	memzero(&made,sizeof(made));
	r=data?vhdx_test_file("top4k.vhdx",FILE_READ,&fo):ENOMEM;
	if(!r&&!(r=vdisk_device_create(fo,"auto",true,true,0,&made))){
		disk=blk_disk_get_by_name(made.name);
		ok=disk&&disk->logical_block_size==4096&&made.chain_depth==1&&made.read_only&&
			!strcmp(made.format,"vhdx")&&!vhdx_test_open("top4k.vhdx",&image)&&
			!blk_read(disk,0,data,8192)&&!vdisk_read(image,0,data+8192,8192)&&
			!memcmp(data,data+8192,8192)&&blk_write(disk,0,data,4096)==EROFS;
		vdisk_close(image);
		if(disk)blk_disk_put(disk);
		if((r=vdisk_device_detach_slot(made.slot,made.instance,made.generation,true,true)))ok=false;
	}
	if(!ok)log_error("FAIL: VHDX as a device: %d",r);
	if(fo)file_unref(fo);
	free(data);
	return ok;
}

void vdisk_vhdx_selftest(unsigned*passed,unsigned*failed){
	uint64_t size=0;
	char*text=NULL;
	file*fo;
	unsigned number=0;
	int r;
	if(!(r=vhdx_test_files(true))&&!(r=vhdx_test_file("vhdx.txt",FILE_READ,&fo))){
		if(!(r=file_get_size64(fo,&size))&&!(text=kvzalloc((size_t)size+1U)))r=ENOMEM;
		if(!r)r=file_pread(fo,0,text,(size_t)size);
		file_unref(fo);
	}
	if(r){
		log_error("FAIL: VHDX fixtures: %d",r);
		(*failed)++;
		kvfree(text);
		return;
	}
	vhdx_test_state=VHDX_TEST_SEED;
	for(char*line=text,*next;line&&*line;line=next){
		char*f[VHDX_TEST_FIELDS],*at=line;
		unsigned count=0;
		bool ok=false;
		if((next=strchr(line,'\n')))*next++=0;
		number++;
		while(at&&*at&&count<VHDX_TEST_FIELDS){
			f[count++]=at;
			if((at=strchr(at,' ')))*at++=0;
		}
		if(!count)continue;
		if(!strcmp(f[0],"good"))ok=vhdx_test_good(f,count);
		else if(!strcmp(f[0],"bad"))ok=vhdx_test_bad(f,count,number);
		else if(!strcmp(f[0],"fuzz"))ok=vhdx_test_fuzz(f,count);
		else log_error("FAIL: VHDX fixtures: line %u",number);
		(*(ok?passed:failed))++;
	}
	kvfree(text);
	(*(vhdx_test_device()?passed:failed))++;
	if((r=vhdx_test_files(false))){
		log_error("FAIL: VHDX fixtures: remove: %d",r);
		(*failed)++;
	}
}
