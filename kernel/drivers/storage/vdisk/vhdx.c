/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Microsoft VHDX, read-only, with the disks that differ from another one.
 * No table of the file is trusted: all are checked when it is opened, and an
 * entry once more when it is used. What the log of a file that was not closed
 * has for the tables is read from there, see vhdx-log.c.
 */
#define TAG "vdisk-vhdx"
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
#include<kernel/storage/vdisk.h>
#include"vdisk-private.h"
#include"vhdx-log.h"

#define VHDX_MIB (1ULL<<20)
#define VHDX_MAX_FILE (8ULL<<40)
#define VHDX_MAX_DISK (64ULL<<40)
#define VHDX_MAX_ENTRIES (1U<<20)
#define VHDX_HEADER_BYTES 4096U
#define VHDX_TABLE_BYTES 65536U
#define VHDX_TABLE_ITEMS 2047U
#define VHDX_LOCATOR_ENTRY 12U
#define VHDX_PAGE 4096U
#define VHDX_PAGE_SECTORS (VHDX_PAGE*8U)
#define VHDX_CHUNK_SECTORS (1U<<23) /* that a block of the sector bitmap is for */

#define VHDX_ENTRY_STATE 7ULL
#define VHDX_ENTRY_RESERVED 0xffff8ULL

typedef enum vhdx_entry_state{
	VHDX_NOT_PRESENT=0,
	VHDX_UNDEFINED=1,
	VHDX_ZERO=2,
	VHDX_UNMAPPED=3,
	VHDX_PRESENT=6,
	VHDX_PARTLY_PRESENT=7,
}vhdx_entry_state;

typedef struct vhdx_state{
	uint64_t file_size;
	uint64_t bat_offset;
	uint64_t blocks;
	uint32_t block_size;
	uint32_t sector_size;
	uint32_t chunk_blocks; /* data blocks before each entry for a bitmap */
	uint8_t data_guid[16];
	uint8_t parent_guid[16];
	vhdx_log*log; /* NULL without one; the metadata, the BAT and the bitmaps are read through it */
	/* What the pages hold, by offset in the file; UINT64_MAX for nothing. */
	uint64_t bat_at,bitmap_at;
	uint8_t bat_page[VHDX_PAGE];
	uint8_t bitmap_page[VHDX_PAGE];
}vhdx_state;

/* One bit for each MiB of the file: everything in it starts and ends at one. */
typedef struct vhdx_claims{
	uint64_t file_size;
	uint8_t*bits;
	uint8_t*data; /* those of the disk's data and of the log alone, only with a log */
}vhdx_claims;

typedef struct vhdx_region{
	uint64_t offset;
	uint32_t length;
}vhdx_region;

static const uint8_t guid_bat[16]={
	0x66,0x77,0xc2,0x2d,0x23,0xf6,0x00,0x42,0x9d,0x64,0x11,0x5e,0x9b,0xfd,0x4a,0x08,
};
static const uint8_t guid_metadata[16]={
	0x06,0xa2,0x7c,0x8b,0x90,0x47,0x9a,0x4b,0xb8,0xfe,0x57,0x5f,0x05,0x0f,0x88,0x6e,
};
static const uint8_t guid_file_parameters[16]={
	0x37,0x67,0xa1,0xca,0x36,0xfa,0x43,0x4d,0xb3,0xb6,0x33,0xf0,0xaa,0x44,0xe7,0x6b,
};
static const uint8_t guid_disk_size[16]={
	0x24,0x42,0xa5,0x2f,0x1b,0xcd,0x76,0x48,0xb2,0x11,0x5d,0xbe,0xd8,0x3b,0xf4,0xb8,
};
static const uint8_t guid_disk_id[16]={
	0xab,0x12,0xca,0xbe,0xe6,0xb2,0x23,0x45,0x93,0xef,0xc3,0x09,0xe0,0x00,0xc7,0x46,
};
static const uint8_t guid_logical_sector[16]={
	0x1d,0xbf,0x41,0x81,0x6f,0xa9,0x09,0x47,0xba,0x47,0xf2,0x33,0xa8,0xfa,0xab,0x5f,
};
static const uint8_t guid_physical_sector[16]={
	0xc7,0x48,0xa3,0xcd,0x5d,0x44,0x71,0x44,0x9c,0xc9,0xe9,0x88,0x52,0x51,0xc5,0x56,
};
static const uint8_t guid_parent_locator[16]={
	0x2d,0x5f,0xd3,0xa8,0x0b,0xb3,0x4d,0x45,0xab,0xf7,0xd3,0xd8,0x48,0x34,0xab,0x0c,
};
static const uint8_t guid_locator_vhdx[16]={
	0xb7,0xef,0x4a,0xb0,0x9e,0xd1,0x81,0x4a,0xb7,0x89,0x25,0xb8,0xe9,0x44,0x59,0x13,
};

static const uint8_t vhdx_none[16];

static const vdisk_format vhdx_format;

static uint16_t vhdx_le16(const uint8_t*p){
	uint16_t v;
	memcpy(&v,p,sizeof(v));
	return le16toh(v);
}

static uint32_t vhdx_le32(const uint8_t*p){
	uint32_t v;
	memcpy(&v,p,sizeof(v));
	return le32toh(v);
}

static uint64_t vhdx_le64(const uint8_t*p){
	uint64_t v;
	memcpy(&v,p,sizeof(v));
	return le64toh(v);
}

/* n is not zero. */
static uint64_t vhdx_div_up(uint64_t n,uint64_t d){
	return (n-1)/d+1;
}

static bool vhdx_is(const uint8_t*p,const uint8_t guid[16]){
	return !memcmp(p,guid,16);
}

/* The checksum at 4 is made as if it were zero. The buffer is as before after. */
static bool vhdx_sealed(uint8_t*data,size_t size){
	uint32_t stored=vhdx_le32(data+4),sum;
	memset(data+4,0,4);
	sum=~crc32c(~0U,data,size);
	stored=htole32(stored);
	memcpy(data+4,&stored,4);
	return sum==le32toh(stored);
}

/* Takes a part of the file that nothing else has. */
static int vhdx_claim(vhdx_claims*c,uint64_t offset,uint64_t length){
	if(offset<VHDX_MIB||!length||offset%VHDX_MIB||length%VHDX_MIB||
	   offset>c->file_size||length>c->file_size-offset)return EUCLEAN;
	for(uint64_t at=offset/VHDX_MIB,end=at+length/VHDX_MIB;at<end;at++){
		uint8_t bit=(uint8_t)(1U<<(at%8U));
		if(c->bits[at/8U]&bit)return EUCLEAN;
		c->bits[at/8U]|=bit;
	}
	return 0;
}

static void vhdx_mark(uint8_t*bits,uint64_t offset,uint64_t length){
	for(uint64_t at=offset/VHDX_MIB,end=at+length/VHDX_MIB;at<end;at++)
		bits[at/8U]|=(uint8_t)(1U<<(at%8U));
}

/* The newer one of both headers that is whole. */
static int vhdx_read_header(vdisk_source*source,vhdx_state*s,vhdx_claims*c){
	uint8_t*raw=malloc(VHDX_HEADER_BYTES);
	uint8_t log[16]={0};
	uint64_t newest=0,log_offset=0;
	uint32_t log_length=0;
	unsigned log_version=0;
	bool found=false;
	int r=0;
	if(!raw)return ENOMEM;
	for(unsigned i=1;i<=2;i++){
		uint64_t sequence;
		if((r=vdisk_source_read(source,i*65536ULL,raw,VHDX_HEADER_BYTES)))goto out;
		if(memcmp(raw,"head",4)||!vhdx_sealed(raw,VHDX_HEADER_BYTES)||
		   vhdx_le16(raw+66)!=1)continue;
		sequence=vhdx_le64(raw+8);
		if(found&&sequence<=newest)continue;
		found=true;
		newest=sequence;
		memcpy(s->data_guid,raw+32,16);
		memcpy(log,raw+48,16);
		log_version=vhdx_le16(raw+64);
		log_length=vhdx_le32(raw+68);
		log_offset=vhdx_le64(raw+72);
	}
	if(!found)r=EUCLEAN;
	else if(log_length)r=vhdx_claim(c,log_offset,log_length);
	if(!r&&!vhdx_is(log,vhdx_none))
		r=log_version?ENOTSUP:vhdx_log_open(source,log,log_offset,log_length,&s->log);
	/* The changes may not be of the disk's data, which is read from the file alone. */
	if(!r&&s->log){
		if((c->data=kvzalloc((size_t)(c->file_size/VHDX_MIB/8U+1U))))vhdx_mark(c->data,log_offset,log_length);
		else r=ENOMEM;
	}
out:
	free(raw);
	return r;
}

static int vhdx_read_regions(vdisk_source*source,uint8_t*table,vhdx_claims*c,
	vhdx_region*bat,vhdx_region*metadata){
	uint32_t count;
	int r;
	bool good=false;
	for(unsigned i=3;i<=4&&!good;i++){
		if((r=vdisk_source_read(source,i*65536ULL,table,VHDX_TABLE_BYTES)))return r;
		good=!memcmp(table,"regi",4)&&vhdx_sealed(table,VHDX_TABLE_BYTES);
	}
	if(!good)return EUCLEAN;
	count=vhdx_le32(table+8);
	if(!count||count>VHDX_TABLE_ITEMS)return EUCLEAN;
	for(uint32_t i=0;i<count;i++){
		const uint8_t*e=table+16+i*32U;
		vhdx_region region={vhdx_le64(e+16),vhdx_le32(e+24)},*known=NULL;
		if(vhdx_is(e,guid_bat))known=bat;
		else if(vhdx_is(e,guid_metadata))known=metadata;
		else if(vhdx_le32(e+28)&1U)return ENOTSUP;
		if(known&&known->length)return EUCLEAN;
		if((r=vhdx_claim(c,region.offset,region.length)))return r;
		if(known)*known=region;
	}
	return bat->length&&metadata->length?0:EUCLEAN;
}

/* "{01234567-89ab-cdef-0123-456789abcdef}" as it is stored elsewhere. */
static bool vhdx_parse_guid(const char*text,uint8_t guid[16]){
	static const uint8_t order[16]={3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};
	unsigned digits=0;
	if(strlen(text)!=38||text[0]!='{'||text[37]!='}')return false;
	for(unsigned i=1;i<37;i++){
		char c=text[i];
		uint8_t value;
		if(i==9||i==14||i==19||i==24){
			if(c!='-')return false;
			continue;
		}
		if(c>='0'&&c<='9')value=(uint8_t)(c-'0');
		else if(c>='a'&&c<='f')value=(uint8_t)(c-'a'+10);
		else if(c>='A'&&c<='F')value=(uint8_t)(c-'A'+10);
		else return false;
		if(digits%2)guid[order[digits/2]]|=value;
		else guid[order[digits/2]]=(uint8_t)(value<<4);
		digits++;
	}
	return true;
}

/* UTF-16 to a string. No NUL is in it, and no half of a pair. */
static bool vhdx_text(const uint8_t*from,size_t bytes,char*to,size_t size){
	size_t used=0;
	if(bytes%2)return false;
	for(size_t i=0;i<bytes;i+=2){
		uint32_t c=vhdx_le16(from+i);
		unsigned length;
		if(c>=0xd800&&c<0xe000){
			uint32_t low;
			if(c>=0xdc00||bytes-i<4)return false;
			low=vhdx_le16(from+i+2);
			if(low<0xdc00||low>=0xe000)return false;
			c=0x10000+((c-0xd800)<<10)+(low-0xdc00);
			i+=2;
		}
		if(!c)return false;
		length=c<0x80?1:c<0x800?2:c<0x10000?3:4;
		if(size-used<=length)return false;
		if(length==1)to[used]=(char)c;
		else{
			for(unsigned k=length-1;k;k--,c>>=6)
				to[used+k]=(char)(0x80|(c&0x3f));
			to[used]=(char)((0xf00U>>length&0xff)|c);
		}
		used+=length;
	}
	to[used]=0;
	return true;
}

/* Where the parent is and which one: strings by name. Absolute paths are of another system. */
static int vhdx_parse_locator(const uint8_t*raw,uint32_t size,vdisk_image*image,
	vhdx_state*s){
	char key[32],text[48];
	uint8_t second[16];
	bool linked=false,placed=false;
	unsigned count;
	if(size<20)return EUCLEAN;
	if(!vhdx_is(raw,guid_locator_vhdx))return ENOTSUP;
	count=vhdx_le16(raw+18);
	if(count>(size-20U)/VHDX_LOCATOR_ENTRY)return EUCLEAN;
	for(unsigned i=0;i<count;i++){
		const uint8_t*e=raw+20+i*VHDX_LOCATOR_ENTRY;
		uint32_t key_at=vhdx_le32(e),value_at=vhdx_le32(e+4);
		uint32_t key_size=vhdx_le16(e+8),value_size=vhdx_le16(e+10);
		if(!key_size||key_at>size||key_size>size-key_at||
		   !value_size||value_at>size||value_size>size-value_at)return EUCLEAN;
		if(!vhdx_text(raw+key_at,key_size,key,sizeof(key)))continue;
		if(!strcmp(key,"parent_linkage")){
			if(linked||!vhdx_text(raw+value_at,value_size,text,sizeof(text))||
			   !vhdx_parse_guid(text,s->parent_guid))return EUCLEAN;
			linked=true;
		}else if(!strcmp(key,"parent_linkage2")){
			/* Not zero only while a merge changes the parent. */
			if(!vhdx_text(raw+value_at,value_size,text,sizeof(text))||
			   !vhdx_parse_guid(text,second))return EUCLEAN;
			if(!vhdx_is(second,vhdx_none))return ENOTSUP;
		}else if(!strcmp(key,"relative_path")){
			const char*name=image->backing_file;
			if(placed||!vhdx_text(raw+value_at,value_size,image->backing_file,
			   sizeof(image->backing_file)))return EUCLEAN;
			placed=true;
			while(name[0]=='.'&&name[1]=='\\')name+=2;
			memmove(image->backing_file,name,strlen(name)+1);
		}
	}
	return linked&&placed&&image->backing_file[0]?0:EUCLEAN;
}

static int vhdx_read_metadata(vdisk_source*source,const vhdx_region*region,
	uint8_t*table,vdisk_image*image,vhdx_state*s){
	static const struct{
		const uint8_t*guid;
		uint32_t size;
	}known[]={
		{guid_file_parameters,8},{guid_disk_size,8},{guid_logical_sector,4},
		{guid_physical_sector,4},{guid_disk_id,16},{guid_parent_locator,20},
	};
	enum{PARAMETERS,DISK_SIZE,LOGICAL,PHYSICAL,DISK_ID,LOCATOR};
	const uint8_t*items[ARRAY_SIZE(known)]={0};
	uint8_t value[8];
	uint8_t*locator;
	uint32_t count,parameters;
	int r;
	if(region->length<VHDX_TABLE_BYTES)return EUCLEAN;
	if((r=vhdx_log_read(s->log,source,region->offset,table,VHDX_TABLE_BYTES)))return r;
	if(memcmp(table,"metadata",8))return EUCLEAN;
	count=vhdx_le16(table+10);
	if(!count||count>VHDX_TABLE_ITEMS)return EUCLEAN;
	for(uint32_t i=0;i<count;i++){
		const uint8_t*e=table+32+i*32U;
		uint32_t offset=vhdx_le32(e+16),length=vhdx_le32(e+20),flags=vhdx_le32(e+24);
		size_t k=0;
		if(length){
			if(offset<VHDX_TABLE_BYTES||offset>region->length||
			   length>region->length-offset)return EUCLEAN;
			for(uint32_t j=0;j<i;j++){
				const uint8_t*o=table+32+j*32U;
				uint32_t at=vhdx_le32(o+16),n=vhdx_le32(o+20);
				if(n&&at<offset+length&&offset<at+n)return EUCLEAN;
			}
		}
		/* A program may have items of its own, by any GUID. */
		while(k<ARRAY_SIZE(known)&&((flags&1U)||!vhdx_is(e,known[k].guid)))k++;
		if(k==ARRAY_SIZE(known)){
			if(flags&4U)return ENOTSUP;
			continue;
		}
		if(items[k]||length<known[k].size)return EUCLEAN;
		items[k]=e;
	}
	#define item_at(k) (region->offset+vhdx_le32(items[k]+16))
	if(!items[PARAMETERS]||!items[DISK_SIZE]||!items[LOGICAL])return EUCLEAN;
	if((r=vhdx_log_read(s->log,source,item_at(PARAMETERS),value,8)))return r;
	s->block_size=vhdx_le32(value);
	parameters=vhdx_le32(value+4);
	if(s->block_size<VHDX_MIB||s->block_size>256*VHDX_MIB||
	   (s->block_size&(s->block_size-1)))return EUCLEAN;
	if((r=vhdx_log_read(s->log,source,item_at(DISK_SIZE),value,8)))return r;
	image->virtual_size=vhdx_le64(value);
	if((r=vhdx_log_read(s->log,source,item_at(LOGICAL),value,4)))return r;
	s->sector_size=vhdx_le32(value);
	if(s->sector_size!=512&&s->sector_size!=4096)return EUCLEAN;
	if(items[PHYSICAL]){
		uint32_t size;
		if((r=vhdx_log_read(s->log,source,item_at(PHYSICAL),value,4)))return r;
		size=vhdx_le32(value);
		if(size!=512&&size!=4096)return EUCLEAN;
	}
	if(!image->virtual_size||image->virtual_size%s->sector_size)return EUCLEAN;
	if(image->virtual_size>VHDX_MAX_DISK)return EFBIG;
	image->has_backing=parameters&2U;
	if(image->has_backing!=!!items[LOCATOR])return EUCLEAN;
	if(!image->has_backing)return 0;
	/* The table has been read, so its place can take the locator; items is not used after. */
	count=vhdx_le32(items[LOCATOR]+20);
	if(count>VHDX_TABLE_BYTES)return EFBIG;
	locator=table;
	if((r=vhdx_log_read(s->log,source,item_at(LOCATOR),locator,count)))return r;
	#undef item_at
	strlcpy(image->backing_format,"vhdx",sizeof(image->backing_format));
	image->backing_sibling=true;
	return vhdx_parse_locator(locator,count,image,s);
}

/* The place in the file of an entry that has one. */
static int vhdx_entry_place(const vhdx_state*s,uint64_t entry,uint64_t length,
	uint64_t*offset){
	*offset=entry&~(VHDX_MIB-1);
	if(*offset<VHDX_MIB||*offset>s->file_size||length>s->file_size-*offset)return EUCLEAN;
	return 0;
}

static int vhdx_check_bat(vdisk_source*source,const vhdx_region*region,uint8_t*buffer,
	const vdisk_image*image,vhdx_state*s,vhdx_claims*c){
	const uint64_t group=s->chunk_blocks+1ULL;
	uint64_t entries;
	bool partly=false;
	int r;
	/* An image without a parent has no bitmaps, and need not end with an entry for one. */
	if(image->has_backing)entries=vhdx_div_up(s->blocks,s->chunk_blocks)*group;
	else entries=s->blocks+(s->blocks-1)/s->chunk_blocks;
	if(entries>VHDX_MAX_ENTRIES)return EFBIG;
	if(entries>region->length/8U)return EUCLEAN;
	s->bat_offset=region->offset;
	for(uint64_t i=0;i<entries;i++){
		const uint64_t in=i%(VHDX_TABLE_BYTES/8U);
		const bool bitmap=i%group==s->chunk_blocks;
		uint64_t entry;
		unsigned state;
		if(!in&&(r=vhdx_log_read(s->log,source,region->offset+i*8U,buffer,
		   (size_t)MIN(entries-i,(uint64_t)VHDX_TABLE_BYTES/8U)*8U)))return r;
		/* The last group may be for more blocks than the disk has. */
		if(bitmap?!image->has_backing:i-i/group>=s->blocks)continue;
		entry=vhdx_le64(buffer+in*8U);
		state=(unsigned)(entry&VHDX_ENTRY_STATE);
		if(entry&VHDX_ENTRY_RESERVED)return EUCLEAN;
		if(bitmap){
			if(state!=VHDX_PRESENT&&(state!=VHDX_NOT_PRESENT||partly))return EUCLEAN;
			partly=false;
		}else if(state==VHDX_PARTLY_PRESENT){
			if(!image->has_backing)return EUCLEAN;
			partly=true;
		}else if(state>VHDX_UNMAPPED&&state!=VHDX_PRESENT)return EUCLEAN;
		if(state<VHDX_PRESENT)continue;
		if((r=vhdx_claim(c,entry&~(VHDX_MIB-1),bitmap?VHDX_MIB:s->block_size)))return r;
		if(c->data&&!bitmap)vhdx_mark(c->data,entry,s->block_size);
	}
	return 0;
}

static bool vhdx_within(const vhdx_region*region,uint64_t offset,uint64_t length){
	return offset>=region->offset&&length<=region->length&&offset-region->offset<=region->length-length;
}

/*
 * The log may only change the metadata, the BAT and bitmaps. Those are one MiB each, and what one was before it was moved
 * is of no use to anybody. The disk's data is not read through the log, so a change of that would go unseen.
 */
static int vhdx_check_log(const vhdx_state*s,const vhdx_region*bat,const vhdx_region*metadata,const vhdx_claims*c){
	uint64_t offset,length;
	for(uint32_t i=0;vhdx_log_change(s->log,i,&offset,&length);i++){
		const uint64_t mib=offset/VHDX_MIB;
		if(vhdx_within(bat,offset,length)||vhdx_within(metadata,offset,length))continue;
		if(!mib||length>VHDX_MIB-offset%VHDX_MIB||c->data[mib/8U]>>(mib%8U)&1U)return EUCLEAN;
	}
	return 0;
}

static int vhdx_entry(vdisk_image*image,uint64_t index,uint64_t*entry){
	vhdx_state*s=image->private;
	const uint64_t at=s->bat_offset+index*8U,start=at&~(uint64_t)(VHDX_PAGE-1);
	int r;
	if(s->bat_at!=start){
		s->bat_at=UINT64_MAX;
		if((r=vhdx_log_read(s->log,image->source,start,s->bat_page,VHDX_PAGE)))return r;
		s->bat_at=start;
	}
	*entry=vhdx_le64(s->bat_page+(at-start));
	return *entry&VHDX_ENTRY_RESERVED?EUCLEAN:0;
}

/* From a sector on, those that are all here or all in the parent, as far as a page of the bitmap tells. */
static int vhdx_sectors(vdisk_image*image,uint64_t block,uint64_t sector,uint64_t most,
	bool*here,uint64_t*count){
	vhdx_state*s=image->private;
	const uint64_t chunk=block/s->chunk_blocks,bit=sector%VHDX_CHUNK_SECTORS;
	const uint32_t first=(uint32_t)(bit%VHDX_PAGE_SECTORS);
	uint64_t entry,start;
	uint32_t at=first,end;
	int r;
	if((r=vhdx_entry(image,chunk*(s->chunk_blocks+1ULL)+s->chunk_blocks,&entry)))return r;
	if((entry&VHDX_ENTRY_STATE)!=VHDX_PRESENT)return EUCLEAN;
	if((r=vhdx_entry_place(s,entry,VHDX_MIB,&start)))return r;
	start+=bit/VHDX_PAGE_SECTORS*VHDX_PAGE;
	if(s->bitmap_at!=start){
		s->bitmap_at=UINT64_MAX;
		if((r=vhdx_log_read(s->log,image->source,start,s->bitmap_page,VHDX_PAGE)))return r;
		s->bitmap_at=start;
	}
	#define is_here(n) (s->bitmap_page[(n)/8U]>>((n)%8U)&1U)
	*here=is_here(at);
	end=(uint32_t)MIN(most,(uint64_t)(VHDX_PAGE_SECTORS-first))+first;
	do{
		/* eight at once where they are alike */
		if(!(at%8U)&&end-at>=8U&&s->bitmap_page[at/8U]==(*here?0xff:0))at+=8;
		else at++;
	}while(at<end&&is_here(at)==*here);
	#undef is_here
	*count=at-first;
	return 0;
}

static int vhdx_map(vdisk_image*image,uint64_t offset,vdisk_map*map){
	const vhdx_state*s;
	uint64_t block,inside,entry,place;
	int r;
	if(!image||!map||offset>=image->virtual_size)return EINVAL;
	s=image->private;
	block=offset/s->block_size;
	inside=offset%s->block_size;
	map->offset=0;
	map->length=MIN(s->block_size-inside,image->virtual_size-offset);
	if((r=vhdx_entry(image,block+block/s->chunk_blocks,&entry)))return r;
	switch((unsigned)(entry&VHDX_ENTRY_STATE)){
		case VHDX_NOT_PRESENT:
			map->type=image->has_backing?VDISK_MAP_UNALLOCATED:VDISK_MAP_ZERO;
			return 0;
		case VHDX_UNDEFINED:case VHDX_ZERO:case VHDX_UNMAPPED:
			map->type=VDISK_MAP_ZERO;
			return 0;
		case VHDX_PARTLY_PRESENT:{
			const uint64_t within=offset%s->sector_size;
			uint64_t count;
			bool here;
			if(!image->has_backing)return EUCLEAN;
			if((r=vhdx_sectors(image,block,offset/s->sector_size,
			   vhdx_div_up(within+map->length,s->sector_size),&here,&count)))return r;
			map->length=MIN(map->length,count*s->sector_size-within);
			if(!here){
				map->type=VDISK_MAP_UNALLOCATED;
				return 0;
			}
			break;
		}
		case VHDX_PRESENT:break;
		default:return EUCLEAN;
	}
	if((r=vhdx_entry_place(s,entry,s->block_size,&place)))return r;
	map->type=VDISK_MAP_DATA;
	map->offset=place+inside;
	return 0;
}

static int vhdx_probe(vdisk_source*source,vdisk_probe_result*result){
	uint8_t id[8];
	if(!source||!result)return EINVAL;
	if(vdisk_source_size(source)<VHDX_MIB)return ENOENT;
	if(vdisk_source_read(source,0,id,sizeof(id)))return ENOENT;
	if(memcmp(id,"vhdxfile",8))return ENOENT;
	result->format=&vhdx_format;
	result->score=100;
	return 0;
}

static void vhdx_close(vdisk_image*image){
	vhdx_state*s;
	if(!image)return;
	if((s=image->private))vhdx_log_close(s->log);
	kvfree(s);
	image->private=NULL;
}

static int vhdx_open(vdisk_source*source,const vdisk_open_options*options,
	vdisk_image**out){
	vhdx_region bat={0},metadata={0};
	vhdx_claims claims={0};
	vdisk_image*image=NULL;
	vhdx_state*s=NULL;
	uint8_t*buffer=NULL;
	uint8_t id[8];
	int r;
	(void)options;
	if(!source||!out)return EINVAL;
	*out=NULL;
	claims.file_size=vdisk_source_size(source);
	if(claims.file_size<VHDX_MIB)return EINVAL;
	if(claims.file_size>VHDX_MAX_FILE)return EFBIG;
	if((r=vdisk_source_read(source,0,id,sizeof(id))))return r;
	if(memcmp(id,"vhdxfile",8))return EINVAL;
	r=ENOMEM;
	if(!(image=zalloc(sizeof(*image)))||!(s=kvzalloc(sizeof(*s)))||
	   !(buffer=kvmalloc(VHDX_TABLE_BYTES))||
	   !(claims.bits=kvzalloc((size_t)(claims.file_size/VHDX_MIB/8U+1U))))goto out;
	image->private=s;
	image->read_only=true;
	s->file_size=claims.file_size;
	s->bat_at=s->bitmap_at=UINT64_MAX;
	if((r=vhdx_read_header(source,s,&claims))||
	   (r=vhdx_read_regions(source,buffer,&claims,&bat,&metadata))||
	   (r=vhdx_read_metadata(source,&metadata,buffer,image,s)))goto out;
	s->blocks=vhdx_div_up(image->virtual_size,s->block_size);
	s->chunk_blocks=(uint32_t)((uint64_t)VHDX_CHUNK_SECTORS*s->sector_size/s->block_size);
	if((r=vhdx_check_bat(source,&bat,buffer,image,s,&claims))||
	   (r=vhdx_check_log(s,&bat,&metadata,&claims)))goto out;
	image->logical_block_size=s->sector_size;
	image->cluster_size=s->block_size;
out:
	kvfree(claims.bits);
	kvfree(claims.data);
	kvfree(buffer);
	if(r){
		if(s)vhdx_log_close(s->log);
		kvfree(s);
		free(image);
	}else *out=image;
	return r;
}

/* A parent that was written to after the child was made is another disk. */
static int vhdx_check_parent(const vdisk_image*image,const vdisk_image*parent){
	const vhdx_state*s=image->private,*p=parent->private;
	if(parent->format!=&vhdx_format)return EINVAL;
	if(memcmp(s->parent_guid,p->data_guid,16))return ESTALE;
	if(s->sector_size!=p->sector_size||image->virtual_size!=parent->virtual_size)return EUCLEAN;
	return 0;
}

static const char*const vhdx_extensions[]={"vhdx","avhdx",NULL};

static const vdisk_format vhdx_format={
	.name="vhdx",
	.aliases=NULL,
	.extensions=vhdx_extensions,
	.capabilities=VDISK_CAP_READ|VDISK_CAP_FLUSH,
	.probe=vhdx_probe,
	.open=vhdx_open,
	.close=vhdx_close,
	.check_parent=vhdx_check_parent,
	.map=vhdx_map,
	.read=NULL,
	.write=NULL,
	.flush=NULL,
	.discard=NULL,
	.inspect=NULL,
};
REGISTER_VDISK_FORMAT(vhdx_format);
