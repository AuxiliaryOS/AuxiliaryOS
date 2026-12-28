/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * [MS-VHDX] 2.3, for reading only. The log is a ring of entries. Those that count are the run of consecutive numbers with
 * the highest ones, from the entry that the last one names as its tail. An entry has descriptors, each for 4 KiB of the
 * file or for a run of zeros, and then the data for them.
 *
 * Nothing in the log is trusted. How much of it is read, and how many changes there are, has a limit of its own.
 */
#define TAG "vdisk-vhdx-log"
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<endian.h>
#include<kernel/core/log.h>
#include<kernel/crc32.h>
#include<kernel/mm/memory.h>
#include"vhdx-log.h"

#define LOG_PAGE 4096U
#define LOG_MAX_LENGTH (128U<<20)
#define LOG_MAX_CHANGES 65536U
/* Entries do not overlap, except for what is left of the last time round. */
#define LOG_MAX_ROUNDS 4U
#define LOG_ENTRY_HEADER 64U
#define LOG_DESCRIPTOR 32U
#define LOG_LEADING 8U
#define LOG_TRAILING 4U

typedef struct log_entry{
	uint64_t sequence;
	uint64_t flushed; /* the file was at least this long */
	uint32_t length;  /* 0: no entry begins here */
	uint32_t tail;
	uint32_t descriptors;
}log_entry;

typedef struct log_change{
	uint64_t offset;
	uint64_t length;
	uint64_t data; /* where it is in the file, 0 for zeros */
	/* These bytes of the data have something else in their places. */
	uint8_t leading[LOG_LEADING];
	uint8_t trailing[LOG_TRAILING];
}log_change;

struct vhdx_log{
	uint64_t offset;
	uint32_t length;
	uint32_t count;
	log_change*changes; /* a later one goes over an earlier one */
};

static uint32_t log_le32(const uint8_t*p){
	uint32_t v;
	memcpy(&v,p,sizeof(v));
	return le32toh(v);
}

static uint64_t log_le64(const uint8_t*p){
	uint64_t v;
	memcpy(&v,p,sizeof(v));
	return le64toh(v);
}

/* at may be up to one round ahead. */
static uint64_t log_place(const vhdx_log*log,uint32_t at){
	return log->offset+at%log->length;
}

static uint32_t log_descriptor_bytes(uint32_t descriptors){
	uint64_t bytes=LOG_ENTRY_HEADER+(uint64_t)descriptors*LOG_DESCRIPTOR;
	bytes=(bytes+LOG_PAGE-1U)/LOG_PAGE*LOG_PAGE;
	return bytes>UINT32_MAX?UINT32_MAX:(uint32_t)bytes;
}

/* The entry at start. Its length is 0 if none is there that is whole. *seen counts those with this guid, whole or not. */
static int log_read_entry(const vhdx_log*log,vdisk_source*source,const uint8_t guid[16],uint32_t start,
	uint8_t*page,uint64_t*budget,uint32_t*seen,log_entry*entry){
	uint32_t length,stored,sum;
	int r;
	memset(entry,0,sizeof(*entry));
	if((r=vdisk_source_read(source,log_place(log,start),page,LOG_PAGE)))return r;
	if(memcmp(page,"loge",4)||memcmp(page+32,guid,16))return 0;
	(*seen)++;
	stored=log_le32(page+4);
	length=log_le32(page+8);
	entry->tail=log_le32(page+12);
	entry->sequence=log_le64(page+16);
	entry->descriptors=log_le32(page+24);
	entry->flushed=log_le64(page+48);
	/* Even of an entry that was cut off, the header was written whole. */
	if(!entry->sequence||!length||length%LOG_PAGE||length>log->length||
	   entry->tail%LOG_PAGE||entry->tail>=log->length||
	   log_descriptor_bytes(entry->descriptors)>length||length>*budget)return EUCLEAN;
	*budget-=length;
	memset(page+4,0,4);
	sum=crc32c(~0U,page,LOG_PAGE);
	for(uint32_t at=LOG_PAGE;at<length;at+=LOG_PAGE){
		if((r=vdisk_source_read(source,log_place(log,start+at),page,LOG_PAGE)))return r;
		sum=crc32c(sum,page,LOG_PAGE);
	}
	if(~sum==stored)entry->length=length;
	return 0;
}

/* From which page to which one the entries are that count: last is up to one round ahead. False if there are none. */
static bool log_find_run(const log_entry*entries,uint32_t pages,uint32_t*first,uint32_t*last){
	uint64_t highest=0;
	for(uint32_t start=0;start<pages;){
		uint32_t at=start,used=0,head=start;
		if(!entries[start].length){
			start++;
			continue;
		}
		do{
			head=at;
			used+=entries[at%pages].length/LOG_PAGE;
			at+=entries[at%pages].length/LOG_PAGE;
		}while(used<pages&&entries[at%pages].length&&
			entries[at%pages].sequence==entries[head%pages].sequence+1U&&
			entries[at%pages].length/LOG_PAGE<=pages-used);
		if(entries[head%pages].sequence>highest)
			for(uint32_t i=start;i<=head;i+=entries[i%pages].length/LOG_PAGE)
				if(i%pages==entries[head%pages].tail/LOG_PAGE){
					highest=entries[head%pages].sequence;
					*first=i;
					*last=head;
					break;
				}
		/* What begins within this run ends where it does. */
		start=at;
	}
	return highest;
}

/* The changes of one entry, of which the caller made room for all. */
static int log_load_entry(vhdx_log*log,vdisk_source*source,uint32_t start,const log_entry*entry,uint8_t*page){
	uint32_t data=log_descriptor_bytes(entry->descriptors);
	int r;
	for(uint32_t i=0;i<entry->descriptors;i++){
		const uint32_t at=LOG_ENTRY_HEADER+i*LOG_DESCRIPTOR;
		const uint8_t*d=page+at%LOG_PAGE;
		log_change*change=&log->changes[log->count];
		uint8_t ends[LOG_LEADING+LOG_TRAILING];
		if((!i||!(at%LOG_PAGE))&&
		   (r=vdisk_source_read(source,log_place(log,start+at/LOG_PAGE*LOG_PAGE),page,LOG_PAGE)))return r;
		change->offset=log_le64(d+16);
		if(log_le64(d+24)!=entry->sequence||change->offset%LOG_PAGE)return EUCLEAN;
		if(!memcmp(d,"zero",4)){
			change->length=log_le64(d+8);
			change->data=0;
		}else if(!memcmp(d,"desc",4)){
			if(data>=entry->length)return EUCLEAN;
			change->length=LOG_PAGE;
			change->data=log_place(log,start+data);
			memcpy(change->trailing,d+4,LOG_TRAILING);
			memcpy(change->leading,d+8,LOG_LEADING);
			data+=LOG_PAGE;
			/* A page of data has the number of its entry in both ends. */
			if((r=vdisk_source_read(source,change->data,ends,LOG_LEADING))||
			   (r=vdisk_source_read(source,change->data+LOG_PAGE-LOG_TRAILING,ends+LOG_LEADING,LOG_TRAILING)))return r;
			if(memcmp(ends,"data",4)||log_le32(ends+4)!=(uint32_t)(entry->sequence>>32)||
			   log_le32(ends+LOG_LEADING)!=(uint32_t)entry->sequence)return EUCLEAN;
		}else return EUCLEAN;
		if(!change->length||change->length%LOG_PAGE||change->offset>vdisk_source_size(source)||
		   change->length>vdisk_source_size(source)-change->offset)return EUCLEAN;
		log->count++;
	}
	return 0;
}

static int log_load(vhdx_log*log,vdisk_source*source,const uint8_t guid[16],uint8_t*page){
	const uint32_t pages=log->length/LOG_PAGE;
	uint64_t budget=(uint64_t)log->length*LOG_MAX_ROUNDS,descriptors=0;
	uint32_t seen=0,whole=0,first=0,last=0;
	log_entry*entries=kvzalloc(pages*sizeof(*entries));
	int r=entries?0:ENOMEM;
	for(uint32_t i=0;!r&&i<pages;i++){
		r=log_read_entry(log,source,guid,i*LOG_PAGE,page,&budget,&seen,&entries[i]);
		if(entries[i].length)whole++;
	}
	if(r)goto out;
	if(!log_find_run(entries,pages,&first,&last)){
		/*
		 * The header names a log before the first entry is written, and tables change only after their entry is. So
		 * with none, or just one that was cut off, they are as they were. With more, some were whole once.
		 */
		r=whole||seen>1U?EUCLEAN:0;
		goto out;
	}
	/* The tables may name places that the file does not have any more. */
	if(entries[last%pages].flushed>vdisk_source_size(source)){
		r=EUCLEAN;
		goto out;
	}
	for(uint32_t i=first;i<=last;i+=entries[i%pages].length/LOG_PAGE)descriptors+=entries[i%pages].descriptors;
	if(!descriptors)goto out;
	if(descriptors>LOG_MAX_CHANGES){
		r=EFBIG;
		goto out;
	}
	if(!(log->changes=kvzalloc((size_t)descriptors*sizeof(*log->changes)))){
		r=ENOMEM;
		goto out;
	}
	for(uint32_t i=first;!r&&i<=last;i+=entries[i%pages].length/LOG_PAGE)
		r=log_load_entry(log,source,i%pages*LOG_PAGE,&entries[i%pages],page);
	if(!r)log_debug("log up to entry %llu: %u changes",(unsigned long long)entries[last%pages].sequence,log->count);
out:
	kvfree(entries);
	return r;
}

int vhdx_log_open(vdisk_source*source,const uint8_t guid[16],uint64_t offset,uint32_t length,vhdx_log**out){
	vhdx_log*log;
	uint8_t*page;
	int r;
	*out=NULL;
	if(!length||length%LOG_PAGE||offset>vdisk_source_size(source)||
	   length>vdisk_source_size(source)-offset)return EUCLEAN;
	if(length>LOG_MAX_LENGTH)return EFBIG;
	log=zalloc(sizeof(*log));
	page=malloc(LOG_PAGE);
	r=log&&page?0:ENOMEM;
	if(!r){
		log->offset=offset;
		log->length=length;
		r=log_load(log,source,guid,page);
	}
	free(page);
	if(!r&&log->count)*out=log;
	else vhdx_log_close(log);
	return r;
}

void vhdx_log_close(vhdx_log*log){
	if(!log)return;
	kvfree(log->changes);
	free(log);
}

/* The bytes that belong at place, as far as they are among those of the buffer. */
static void log_put(uint8_t*buffer,uint64_t offset,size_t length,uint64_t place,const uint8_t*bytes,size_t count){
	for(size_t i=0;i<count;i++)
		if(place+i>=offset&&place+i-offset<length)buffer[place+i-offset]=bytes[i];
}

int vhdx_log_read(const vhdx_log*log,vdisk_source*source,uint64_t offset,void*buffer,size_t length){
	uint8_t*to=buffer;
	int r=vdisk_source_read(source,offset,buffer,length);
	for(uint32_t i=0;!r&&log&&i<log->count;i++){
		const log_change*c=&log->changes[i];
		const uint64_t start=MAX(offset,c->offset),end=MIN(offset+length,c->offset+c->length);
		if(start>=end)continue;
		if(!c->data){
			memset(to+(start-offset),0,(size_t)(end-start));
			continue;
		}
		r=vdisk_source_read(source,c->data+(start-c->offset),to+(start-offset),(size_t)(end-start));
		log_put(to,offset,length,c->offset,c->leading,LOG_LEADING);
		log_put(to,offset,length,c->offset+LOG_PAGE-LOG_TRAILING,c->trailing,LOG_TRAILING);
	}
	return r;
}

bool vhdx_log_change(const vhdx_log*log,uint32_t n,uint64_t*offset,uint64_t*length){
	if(!log||n>=log->count)return false;
	*offset=log->changes[n].offset;
	*length=log->changes[n].length;
	return true;
}
