/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"block-private.h"
#include"../boot-media.h"
#include<kernel/fs/devtmpfs.h>
#include<kernel/ns/capable.h>

static const gendisk*whole_disk(const gendisk*disk){
	while(disk->parent)disk=disk->parent;
	return disk;
}

static bool same_table(efi_domain*domain,const blk_partition_info*table){
	return table->scheme==BLK_PARTITION_GPT&&!memcmp(table->disk_guid,domain->media_guid,sizeof(domain->media_guid));
}

bool efi_media_hidden(efi_domain*domain,const gendisk*disk){
	uint64_t own=efi_media_root(domain);
	if(!own)return false;
	disk=whole_disk(disk);
	return disk->registry_id!=own&&same_table(domain,&disk->partition);
}

static void log_hidden(efi_domain*domain,const blk_disk_record*own){
	size_t written=0,total=0;
	if(blk_registry_snapshot(NULL,0,&written,&total)||!total)return;
	blk_disk_record*records=calloc(total,sizeof(*records));
	if(!records||blk_registry_snapshot(records,total,&written,&total))written=0;
	for(size_t i=0;i<written;i++)
		if(!records[i].parent_id&&records[i].id!=own->id&&same_table(domain,&records[i].partition))
			log_info("EFI: %s has the disk GUID of %s, which is started from, and is not shown",records[i].name,own->name);
	free(records);
}

void efi_media_image_from(efi_domain*domain,gendisk*disk){
	static const uint8_t none[16]={0};
	blk_disk_record own;
	if(domain->vm_boot_disk||domain->handoff==EFI_HANDOFF_VM)return;
	bool known=disk&&!blk_disk_record_get((gendisk*)whole_disk(disk),&own)&&own.partition.scheme==BLK_PARTITION_GPT&&
		memcmp(own.partition.disk_guid,none,sizeof(none));
	mutex_lock_uninterruptible(&domain->lock);
	bool first=domain->prepared<=1;
	/* Of two images from disks with one GUID, neither can have the other's hidden. */
	if(first||(disk&&efi_media_hidden(domain,disk)))__atomic_store_n(&domain->media_root,0,__ATOMIC_RELEASE);
	if((known&=first)){
		memcpy(domain->media_guid,own.partition.disk_guid,sizeof(domain->media_guid));
		__atomic_store_n(&domain->media_root,own.id,__ATOMIC_RELEASE);
	}
	mutex_unlock(&domain->lock);
	if(known)log_hidden(domain,&own);
}

/*
 * The providers reach disks from inside the kernel, past the permissions of
 * their nodes. So ask what an open of the node would: by the rights of the
 * Runtime, not of the task that runs one of its workers, and by the node as it
 * is now, since a disk may be taken back while a Runtime has it.
 */
bool efi_media_permitted(efi_domain*domain,const gendisk*disk,uint32_t want){
	if(efi_media_hidden(domain,disk))return false;
	if(domain->cred.kernel)return true;
	int r=devfs_permission(FILE_BLOCK,disk->dev,&domain->cred,want);
	// a disk without a node is nobody's but the administrator's
	if(r==ENXIO||r==ENODEV)return efi_domain_capable(domain,NS_CAP_SYS_ADMIN);
	return !r;
}

efi_status efi_block_access(efi_domain*domain,const gendisk*disk,efi_block_action action){
	if(!efi_media_permitted(domain,disk,PERM_READ))return EFI_ACCESS_DENIED;
	if(action==EFI_MEDIA_READ||efi_media_permitted(domain,disk,PERM_WRITE))return EFI_SUCCESS;
	return action==EFI_MEDIA_RESET?EFI_ACCESS_DENIED:EFI_WRITE_PROTECTED;
}

bool efi_media_id_permitted(efi_domain*domain,uint64_t id,uint32_t want){
	gendisk*disk=blk_disk_get_by_id(id);
	bool permitted=disk&&efi_media_permitted(domain,disk,want);
	blk_disk_put(disk);
	return permitted;
}
