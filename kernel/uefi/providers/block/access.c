/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"block-private.h"
#include"../boot-media.h"
#include<kernel/fs/devtmpfs.h>
#include<kernel/ns/capable.h>

static const gendisk*whole_disk(const gendisk*disk){
	while(disk->parent)disk=disk->parent;
	return disk;
}

static bool hidden(efi_domain*domain,uint64_t id,const blk_partition_info*table){
	bool copy=false;
	if(!efi_media_changes(domain)||table->scheme!=BLK_PARTITION_GPT)return false;
	spinlock_lock(&domain->media_lock);
	for(list*l=list_first(domain->media_images);l;l=list_next(l)){
		container_val(image,l,efi_media_image,node);
		if(image->root==id){
			copy=false;
			break;
		}
		if(!memcmp(table->disk_guid,image->guid,sizeof(image->guid)))copy=true;
	}
	spinlock_unlock(&domain->media_lock);
	return copy;
}

bool efi_media_hidden(efi_domain*domain,const gendisk*disk){
	disk=whole_disk(disk);
	return hidden(domain,disk->registry_id,&disk->partition);
}

static void log_hidden(efi_domain*domain,const blk_disk_record*own){
	size_t written=0,total=0;
	if(blk_registry_snapshot(NULL,0,&written,&total)||!total)return;
	blk_disk_record*records=calloc(total,sizeof(*records));
	if(!records||blk_registry_snapshot(records,total,&written,&total))written=0;
	for(size_t i=0;i<written;i++)
		if(!records[i].parent_id&&!memcmp(records[i].partition.disk_guid,own->partition.disk_guid,sizeof(own->partition.disk_guid))&&
			hidden(domain,records[i].id,&records[i].partition))
			log_info("EFI: %s has the disk GUID of %s, which is started from, and is not shown",records[i].name,own->name);
	free(records);
}

void efi_media_image_add(efi_domain*domain,efi_media_image*image,gendisk*disk){
	static const uint8_t none[16]={0};
	blk_disk_record own;
	/* A VM sees one disk anyway. */
	if(!disk||domain->vm_boot_disk||domain->handoff==EFI_HANDOFF_VM)return;
	if(blk_disk_record_get((gendisk*)whole_disk(disk),&own)||own.partition.scheme!=BLK_PARTITION_GPT||
		!memcmp(own.partition.disk_guid,none,sizeof(none)))return;
	image->root=own.id;
	memcpy(image->guid,own.partition.disk_guid,sizeof(image->guid));
	spinlock_lock(&domain->media_lock);
	list_obj_add(&domain->media_images,&image->node);
	image->listed=true;
	__atomic_add_fetch(&domain->media_changes,1U,__ATOMIC_RELEASE);
	spinlock_unlock(&domain->media_lock);
	log_hidden(domain,&own);
}

void efi_media_image_remove(efi_domain*domain,efi_media_image*image){
	if(!image->listed)return;
	spinlock_lock(&domain->media_lock);
	list_obj_strip(&domain->media_images,&image->node);
	image->listed=false;
	__atomic_add_fetch(&domain->media_changes,1U,__ATOMIC_RELEASE);
	spinlock_unlock(&domain->media_lock);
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
