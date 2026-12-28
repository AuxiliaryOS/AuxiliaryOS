/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_UEFI_BOOT_MEDIA_H
#define KERNEL_UEFI_BOOT_MEDIA_H

/* Whether the Runtime may do want, PERM_READ or PERM_WRITE, to a disk now. */
extern bool efi_media_permitted(efi_domain*domain,const gendisk*disk,uint32_t want);
extern bool efi_media_id_permitted(efi_domain*domain,uint64_t id,uint32_t want);

/*
 * A boot manager finds the partition of its OS by the GUIDs in the GPT, and a copy of a disk has the same ones: it may go on
 * with the wrong one. While an image runs, the Runtime does not get to see other disks with the GUID of the image's own. Each
 * image needs its own disk: when two came from copies of one, both are shown.
 */
extern bool efi_media_hidden(efi_domain*domain,const gendisk*disk);
/* image came from disk, or from none; before the providers are refreshed for it, and until it is gone. */
extern void efi_media_image_add(efi_domain*domain,efi_media_image*image,gendisk*disk);
extern void efi_media_image_remove(efi_domain*domain,efi_media_image*image);

/* What a refresh compares: another value says that other disks may be hidden now. */
static inline uint64_t efi_media_changes(efi_domain*domain){
	return __atomic_load_n(&domain->media_changes,__ATOMIC_ACQUIRE);
}

static inline int efi_media_snapshot(efi_domain*domain,blk_disk_record*records,size_t capacity,size_t*written,size_t*total){
	if(!domain->vm_boot_disk&&domain->handoff!=EFI_HANDOFF_VM)return blk_registry_snapshot(records,capacity,written,total);
	return blk_disk_tree_snapshot(domain->vm_boot_disk,domain->vm_boot_generation,records,capacity,written,total);
}

static inline bool efi_vm_media_current(efi_domain*domain,gendisk*disk,const blk_disk_record*record){
	if(!domain->vm_boot_disk&&domain->handoff!=EFI_HANDOFF_VM)return true;
	gendisk*root=disk->parent?:disk;
	return root->registry_id==domain->vm_boot_disk&&blk_disk_media_generation(root)==domain->vm_boot_generation&&
		record->media_present&&record->read_only;
}

#endif
