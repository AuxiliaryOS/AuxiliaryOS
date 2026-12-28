/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Recovery on a disk with a key of its own, as Android has its data on: all
 * blocks go through that key but the contents of encrypted files, which have
 * theirs. The host leaves a plain volume, and in its first block where a file
 * has such contents. Here it gets the key, is recovered, and is made plain
 * again for the host to look at.
 */
#include"../../fs/f2fs/writer-private.h"
#include<kernel/core/log.h>
#include<kernel/fs/f2fs-namespace.h>
#include<kernel/storage/device-mapper.h>
#include<kernel/tests/selftest.h>

#define KEYED_INO 4U
#define KEYED_BLOCKS 2U
#define KEYED_SECTORS (F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE)

static const char keyed_magic[16]="AUX-KEYED-F2FS";

static gendisk*keyed_disk(uint8_t*data,uint32_t*own){
	static const char*const names[]={"vda","vdb"};
	for(unsigned i=0;i<ARRAY_SIZE(names);i++){
		gendisk*disk=blk_disk_get_by_name(names[i]);
		if(!disk)continue;
		if(!blk_read(disk,0,data,F2FS_BLOCK_SIZE)&&!memcmp(data,keyed_magic,sizeof(keyed_magic))){
			for(unsigned at=0;at<KEYED_BLOCKS;at++)own[at]=optical_le32(data+16+4*at);
			return disk;
		}
		blk_disk_put(disk);
	}
	return NULL;
}

/* Every block but those in own, from the plain disk through the key or back. */
static int keyed_convert(gendisk*mapped,uint8_t*data,const uint32_t*own,bool encrypt){
	int r=0;
	for(uint64_t block=0;!r&&block<mapped->capacity/KEYED_SECTORS;block++){
		if(block==own[0]||block==own[1])continue;
		uint64_t sector=block*KEYED_SECTORS;
		if(encrypt){
			if(!(r=blk_read_raw(mapped,sector,data,F2FS_BLOCK_SIZE)))
				r=blk_write(mapped,sector,data,F2FS_BLOCK_SIZE);
		}else if(!(r=blk_read(mapped,sector,data,F2FS_BLOCK_SIZE)))
			r=blk_write_raw(mapped,sector,data,F2FS_BLOCK_SIZE,NULL);
	}
	return r?r:blk_flush(mapped);
}

static int keyed_map(gendisk*disk,blk_crypto_key*key,gendisk**mapped){
	const dm_default_key_params params={.sector_size=F2FS_BLOCK_SIZE,.skip=true};
	uint8_t raw[64];
	dm_target target;
	for(unsigned i=0;i<sizeof(raw);i++)raw[i]=(uint8_t)(i*3U+1U);
	int r=blk_crypto_init_key(key,raw,sizeof(raw),BLK_CRYPTO_KEY_TYPE_RAW,
		BLK_ENCRYPTION_MODE_AES_256_XTS,8,F2FS_BLOCK_SIZE);
	gendisk*backing=r?NULL:blk_disk_get(disk);
	if(r||(r=dm_target_default_key(&target,0,disk->capacity,backing,0,&params,key))){
		log_error("F2FS keyed disk errno=%d",r);
		if(backing)blk_disk_put(backing);
		return r;
	}
	if((r=dm_create("f2fs-keyed-test",NULL,&target,1,false,mapped)))dm_target_destroy(&target);
	return r;
}

static int keyed_recover(gendisk*mapped,uint32_t*own){
	optical_node*node=NULL;
	filesystem*fs=filesystem_new();
	file*root=file_new();
	int r=ENOMEM;
	if(!fs||!root)goto out;
	r=ENODEV;
	if(!(fs->drv=fs_driver_lookup("f2fs")))goto out;
	fs->source=mapped;
	strlcpy(fs->mount_options,"rw",sizeof(fs->mount_options));
	root->fs=filesystem_ref(fs);
	root->flags=FILE_RW;
	root->type=FILE_FOLDER;
	if((r=fs->drv->fs_mount(fs,root)))goto out;
	r=f2fs_load(fs->userdata,KEYED_INO,&node);
	for(unsigned at=0;!r&&at<KEYED_BLOCKS;at++)r=f2fs_map_block(node->private,at,&own[at]);
	optical_node_put(node);
out:
	if(root)file_unref(root);
	if(fs)filesystem_unref(fs);
	return r;
}

static int keyed_recovery(void){
	static blk_crypto_key key;
	uint32_t own[KEYED_BLOCKS],before[KEYED_BLOCKS];
	gendisk*disk,*mapped=NULL;
	uint8_t*data=malloc(F2FS_BLOCK_SIZE);
	int r=ENODEV;
	if(!data)return ENOMEM;
	if(!(disk=keyed_disk(data,own)))goto out;
	memcpy(before,own,sizeof(before));
	if((r=keyed_map(disk,&key,&mapped))||(r=keyed_convert(mapped,data,own,true))||
		(r=keyed_recover(mapped,own))||(r=keyed_convert(mapped,data,own,false)))goto out;
	if(own[0]==before[0]||own[1]==before[1]){
		log_error("F2FS recovery left the contents where they were");
		r=EIO;
	}else log_info("F2FS keyed recovery moved blocks %u,%u to %u,%u",before[0],before[1],own[0],own[1]);
out:
	if(r)log_error("F2FS keyed recovery errno=%d",r);
	if(mapped){
		int error=dm_remove(mapped);
		if(!r)r=error;
		if(!error)mapped=NULL;
	}
	if(disk)blk_disk_put(disk);
	/* A disk that could not be removed still goes by the key. */
	if(!mapped)crypto_memzero(&key,sizeof(key));
	f2fs_free(data,F2FS_BLOCK_SIZE);
	return r;
}

REGISTER_DRIVER_SELFTEST(f2fs_keyed_recovery,"f2fs-keyed-recovery",
	"F2FS recovery of an encrypted file on a disk with a key",keyed_recovery,SELFTEST_EXPLICIT);
