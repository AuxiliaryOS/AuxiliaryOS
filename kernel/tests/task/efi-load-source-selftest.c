/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "efi-load-source-test"
#include"../../uefi/execution/execution-private.h"
#include"../../uefi/domain/memory-region.h"
#include"../../uefi/providers/boot-media.h"
#include"../../drivers/storage/block/block-partition-private.h"
#undef TAG
#include"../fs/fat-selftest/fat-selftest-private.h"
#undef TAG
#define TAG "efi-load-source-test"
#include<libfdt.h>
#include<stdio.h>
#include<kernel/mm/page.h>
#include<kernel/mm/page-range.h>
#include<kernel/mm/pinned-range.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/vma.h>
#include<kernel/mm/filemap.h>
#include<kernel/task/sync.h>
#include<kernel/task/task-api.h>
#include<kernel/firmware/smbios-dt.h>
#include<kernel/storage/block-registry.h>
#include<kernel/task/file-url.h>
#include<kernel/tests/selftest.h>

static unsigned passed,failed;

static bool check(bool success,const char*description){
	if(success)passed++;
	else failed++,log_error("FAIL: %s",description);
	return success;
}

static void context_release(void*data){
	efi_domain_unref(data);
}

static int create_smbios_file(file*root){
	uint8_t*data=zalloc(4096);
	fdt32_t version[]={cpu_to_fdt32(3),cpu_to_fdt32(8),0};
	int smbios,unused,node,r;
	file*fo=NULL;
	size_t done=0;
	if(!data)return ENOMEM;
	if((r=fdt_create_empty_tree(data,4096))){r=EINVAL;goto out;}
	if((r=fdt_setprop_string(data,0,"compatible",
		"auxiliaryos,smbios-machine"))){r=EINVAL;goto out;}
	if((smbios=fdt_add_subnode(data,0,"smbios"))<0){r=EINVAL;goto out;}
	if((r=fdt_setprop(data,smbios,"version",version,sizeof(version)))){r=EINVAL;goto out;}
	if((unused=fdt_add_subnode(data,smbios,"table@ff"))<0){r=EINVAL;goto out;}
	if((r=fdt_setprop_u32(data,unused,"type",126))||
	   (r=fdt_setprop_u32(data,unused,"phandle",123))){r=EINVAL;goto out;}
	if((node=fdt_add_subnode(data,smbios,"table@1"))<0){r=EINVAL;goto out;}
	if((r=fdt_setprop_u32(data,node,"type",126))){r=EINVAL;goto out;}
	if((r=fdt_pack(data))){r=EINVAL;goto out;}
	if((r=fat_test_create(root,"smbios.dtb",&fo)))goto out;
	r=file_write(fo,data,fdt_totalsize(data),&done);
	file_unref(fo),fo=NULL;
	if(r)goto out;
	r=done==fdt_totalsize(data)?0:EIO;
out:
	if(fo)file_unref(fo);
	free(data);
	return r;
}

static int url_disk_create(fat_test_disk*disk,const char*name){
	fat_test_mount mount={0};
	file*source=NULL,*target=NULL;
	void*image=NULL;
	size_t size=0,done=0;
	int r;
	if((r=file_open(NULL,&source,"/efi/load-source-probe.efi",FILE_READ)))goto out;
	if((r=file_read_all(source,&image,&size)))goto out;
	if((r=fat_test_disk_init(disk,FAT_KIND_16)))goto out;
	if((r=fat_test_mount_open(disk,&mount)))goto out;
	if((r=fat_test_create(mount.root,"load-source-probe.efi",&target)))goto out;
	r=file_write(target,image,size,&done);
	file_unref(target),target=NULL;
	if(r||done!=size){r=r?:EIO;goto out;}
	if((r=create_smbios_file(mount.root)))goto out;
	if((r=fat_test_mount_close(&mount)))goto out;
	disk->disk.registered=false;
	strlcpy(disk->disk.name,name,sizeof(disk->disk.name));
	disk->disk.dev=blk_alloc_extended_dev();
	r=add_disk(&disk->disk);
out:
	if(target)file_unref(target);
	if(mount.fs){
		int close_r=fat_test_mount_close(&mount);
		if(!r)r=close_r;
	}
	if(source)file_unref(source);
	free(image);
	return r;
}

static int url_disk_remove(fat_test_disk*disk){
	int r=0;
	if(disk->disk.registered){
		for(unsigned i=0;i<1000U;i++){
			if((r=del_disk(&disk->disk))!=EBUSY)break;
			task_yield();
		}
	}
	fat_test_disk_destroy(disk);
	return r;
}

static void execute(bool fault){
	efi_domain*domain=efi_domain_create(10,EFI_EXECUTION_EL0);
	if(!check(domain!=NULL,"create independent protocol image-loading Runtime"))return;
	if(!check(!efi_execution_tables_create(domain),"create real service tables and provider protocols"))goto done;
	efi_domain_info before={0},after={0};
	(void)efi_domain_query(domain,&before);
	list*original_regions=domain->regions;
	size_t original_count=0,original_bytes=0;
	for(list*l=list_first(domain->regions);l;l=list_next(l)){
		container_val(region,l,efi_memory_region,node);
		original_count++;
		original_bytes+=mm_pinned_size(region->memory);
	}
	char*argv[]={fault?"/efi/load-source-fault.efi":"/efi/load-source-probe.efi",NULL};
	task*child=user_task_create_format_args("efi-load-source-probe",argv[0],argv,NULL,"efi-arm64",efi_domain_ref(domain),context_release);
	if(!check(child!=NULL,"load actual native SFS/LoadFile/LoadFile2 fixture"))goto done;
	task*pin=task_get(child);
	int code=-1;
	if(task_start(child)){
		check(false,"start protocol image-loading fixture");
		user_task_discard(child);
	}else{
		int r=task_join(child,&code);
		if(fault)check(!r&&code!=0,"guest LoadFile fault kills its EFI execution without killing the host");
		else check(!r&&!code&&pin->image_status_valid&&pin->image_status==EFI_SUCCESS,
			"native protocol sources, boot policy, fifth argument, partial reads and cleanup pass");
	}
	task_put(pin);
	if(fault){
		{
			selftest_wait _do_wait=selftest_wait_begin("loop exit when after.state==EFI_DOMAIN_DEAD",__FILE__,__LINE__);
			do{
				(void)efi_domain_query(domain,&after);
				if(after.state==EFI_DOMAIN_DEAD)break;
				task_msleep(1);
			}while(((true) && (selftest_wait_check(&_do_wait,true,"exit_predicate=0"),true)));
		}
		check(after.state==EFI_DOMAIN_DEAD&&after.free_pages==after.pages&&!domain->regions,
			"fault unwind reclaims all source buffers, path, stack, images and interface parameters");
	}else{
		(void)efi_domain_query(domain,&after);
		size_t count=0,bytes=0;
		for(list*l=list_first(domain->regions);l;l=list_next(l)){
			container_val(region,l,efi_memory_region,node);
			count++;
			bytes+=mm_pinned_size(region->memory);
		}
		check(
			after.state==EFI_DOMAIN_LIVE&&efi_domain_info_used_pages(&after)==efi_domain_info_used_pages(&before)&&domain->regions==original_regions&&
			count==original_count&&bytes==original_bytes,
			"successful and rejected protocol loads return exactly their private temporary allocations");
	}
done:
	(void)efi_domain_terminate(domain);
	efi_domain_unref(domain);
}

static void execute_url(void){
	efi_domain*domain=efi_domain_create(10,EFI_EXECUTION_EL0);
	fat_test_disk*disk=NULL;
	bool disk_ready=false;
	if(!check(domain!=NULL,"create URL-backed EFI image-loading Runtime"))return;
	if(!check(!efi_execution_tables_create(domain),
		"create URL-backed EFI provider tables"))goto done;
	disk=zalloc(sizeof(*disk));
	if(!check(disk!=NULL,"allocate URL-backed EFI fixtures"))goto done;
	disk_ready=true;
	if(!check(!url_disk_create(disk,"efi-url-test"),"publish a FAT image and SMBIOS table by URL"))goto done;
	const char*smbios_path=
		"vfat://[block:kernel:efi-url-test]/smbios.dtb";
	int r=smbios_description_load(smbios_path);
	check(!r,"load the SMBIOS description through a filesystem URL");
	check(!smbios_description_clear(),"restore the original SMBIOS description");
	char path[]="fat://[block:kernel:efi-url-test]/load-source-probe.efi";
	char*argv[]={path,NULL};
	check(!syscall_file_url_authorize(path),
		"the initial root namespace authorizes the EFI fixture URL");
	task*denied=user_task_create_format_args(
		"efi-load-source-unflagged",path,argv,NULL,"efi-arm64",
		efi_domain_ref(domain),context_release
	);
	if(!check(denied!=NULL,"prepare an unflagged EFI URL load"))goto done;
	task*denied_pin=task_get(denied);
	int denied_code=-1;
	if(task_start(denied)){
		check(false,"start an unflagged EFI URL load");
		user_task_discard(denied);
	}else{
		r=task_join(denied,&denied_code);
		check(!r&&denied_pin->exec_error==ENOENT,
			"unflagged in-kernel EFI URL loads remain disabled");
	}
	task_put(denied_pin);
	task*child=user_task_create_format_args_with_flags(
		"efi-load-source-url",path,argv,NULL,"efi-arm64",
		efi_domain_ref(domain),context_release,FILE_URL,0
	);
	if(!check(child!=NULL,"prepare an EFI image from a FAT URL"))goto done;
	task*pin=task_get(child);
	int code=-1;
	if(task_start(child)){
		check(false,"start an EFI image from a FAT URL");
		user_task_discard(child);
	}else{
		r=task_join(child,&code);
		check(!r&&!code&&pin->image_status_valid&&
			pin->image_status==EFI_SUCCESS,
			"load-source EFI fixture completes from a filesystem URL");
	}
	task_put(pin);
done:
	if(disk_ready)(void)url_disk_remove(disk);
	free(disk);
	(void)efi_domain_terminate(domain);
	efi_domain_unref(domain);
}

/* Of two disks with one GUID, the one that the image is on, and the other */
static uint64_t twin_own,twin_other;
static bool twin_seen,twin_right;

/* The providers have been refreshed for the image. */
static void twin_prepared(efi_domain*domain){
	twin_seen=true;
	twin_right=efi_media_id_permitted(domain,twin_own,PERM_READ)&&!efi_media_id_permitted(domain,twin_other,PERM_READ);
}

static void execute_twin(fat_test_disk*disks,unsigned own){
	efi_domain*domain=efi_domain_create(10,EFI_EXECUTION_EL0);
	if(!check(domain!=NULL,"create a Runtime to start from one of two disks with one GUID"))return;
	if(!check(!efi_execution_tables_create(domain),"create its provider tables"))goto done;
	char path[96];
	snprintf(path,sizeof(path),"fat://[block:kernel:%s]/load-source-probe.efi",disks[own].disk.name);
	char*argv[]={path,NULL};
	twin_own=disks[own].disk.registry_id,twin_other=disks[!own].disk.registry_id;
	twin_seen=twin_right=false;
	domain->test_prepare_hook=twin_prepared;
	check(efi_media_id_permitted(domain,twin_other,PERM_READ),"before an image is there, both are for the Runtime");
	if(!check(!syscall_file_url_authorize(path),"the URL on the chosen disk may be opened"))goto done;
	task*child=user_task_create_format_args_with_flags(
		"efi-twin",path,argv,NULL,"efi-arm64",efi_domain_ref(domain),context_release,FILE_URL,0
	);
	if(!check(child!=NULL,"prepare an image from the chosen disk"))goto done;
	task*pin=task_get(child);
	int code=-1;
	if(task_start(child)){
		check(false,"start an image from the chosen disk");
		user_task_discard(child);
	}else{
		int r=task_join(child,&code);
		check(!r&&!code&&pin->image_status_valid&&pin->image_status==EFI_SUCCESS,"the image from the chosen disk completes");
	}
	task_put(pin);
	check(twin_seen&&twin_right,"it had its own disk, and not the other one with that GUID");
	check(efi_media_id_permitted(domain,twin_own,PERM_READ)&&efi_media_id_permitted(domain,twin_other,PERM_READ),
		"with the image gone, both are for the Runtime again");
done:
	(void)efi_domain_terminate(domain);
	efi_domain_unref(domain);
}

static void execute_twins(void){
	fat_test_disk*disks=calloc(2,sizeof(*disks));
	blk_partition_info*table=zalloc(sizeof(*table));
	bool made=check(disks&&table,"allocate two disks with one GUID");
	unsigned count=0;
	for(;made&&count<2;count++){
		char name[]="efi-twin-0";
		name[sizeof(name)-2U]+=(char)count;
		if(!(made=check(!url_disk_create(&disks[count],name),"publish a disk with an image")))break;
		table->scheme=BLK_PARTITION_GPT;
		memset(table->disk_guid,0x5a,sizeof(table->disk_guid));
		blk_partition_note(&disks[count].disk,table);
	}
	for(unsigned own=0;made&&own<2;own++)execute_twin(disks,own);
	for(unsigned i=0;disks&&i<2;i++)if(i<=count)(void)url_disk_remove(&disks[i]);
	free(disks);
	free(table);
}

/* Free memory in pieces, between the pages of a task that sleeps and those of a file. */
typedef struct memory_fragments{
	mm_struct*mm;
	struct address_space file;
	size_t cached;
	task*owner;
	completion release;
}memory_fragments;

static int fragments_owner(void*context){
	memory_fragments*fragments=context;
	(void)wait_for_completion_uninterruptible(&fragments->release);
	return 0;
}

static int fragments_fill(struct address_space*m,folio*f){
	(void)m;
	memset(page_to_virt(f),0x5a,PAGE_SIZE);
	return 0;
}

static bool fragments_read(memory_fragments*fragments,uint64_t index){
	folio*f=NULL;
	size_t bytes;
	if(filemap_read_folio(&fragments->file,NULL,index<<PAGE_SIZE_BITS,PAGE_SIZE,&f,&bytes)||!f)return false;
	folio_put(f);
	return true;
}

static void fragments_free(memory_fragments*fragments){
	if(fragments->owner){
		complete(&fragments->release);
		(void)task_join(fragments->owner,NULL);
	}
	if(fragments->mm)mm_unref(fragments->mm);
	filemap_destroy(&fragments->file);
	fragments->owner=NULL;
	fragments->mm=NULL;
}

/*
 * Nearly all free memory goes to user pages, and of eight one is kept and one
 * goes to a file: plenty is free, no large run of it is, and whatever is in the
 * way can be moved or read again.
 */
static bool fragment_memory(memory_fragments*fragments){
	const size_t margin=((size_t)24<<20)/PAGE_SIZE,table=PAGE_SIZE/sizeof(uint64_t),node=64;
	const uintn_t base=VIRT_USER_MMAP_BASE;
	static const struct address_space_operations ops={.read_folio=fragments_fill};
	const uint8_t marker=1;
	size_t pages=mm_page_free_count();
	mm_struct*mm=mm_new();
	*fragments=(memory_fragments){.mm=mm};
	filemap_init(&fragments->file,&ops,pages*PAGE_SIZE);
	completion_init(&fragments->release,"efi-fragments");
	if(!mm||pages<=margin)goto fail;
	pages-=margin;
	if(mm_map_area(mm,base,pages*PAGE_SIZE,VM_READ|VM_WRITE,0,NULL,0))goto fail;
	fragments->cached=pages/8U;
	/* The page tables and the file's index cannot be moved: first, for them to stay together. */
	for(size_t i=0;i<pages;i+=table)if(mm_copy_to_user(mm,base+i*PAGE_SIZE,&marker,sizeof(marker)))goto fail;
	for(size_t i=0;i<fragments->cached;i+=node)if(!fragments_read(fragments,i))goto fail;
	for(size_t i=0;i<pages;i++)if(mm_copy_to_user(mm,base+i*PAGE_SIZE,&marker,sizeof(marker)))goto fail;
	/* Dropped, not unmapped: an area for each page left would lie all over memory, never to be moved. */
	for(size_t i=0;i+8U<=pages;i+=8U)if(mm_discard_area(mm,base+(i+1U)*PAGE_SIZE,7U*PAGE_SIZE))goto fail;
	/* The single pages left free of each eight go first. */
	for(size_t i=0;i<fragments->cached;i++)if(!fragments_read(fragments,i))goto fail;
	/* Only the pages of a task that is not running are moved. */
	task*owner=task_create_kernel_ex("efi-fragments",fragments_owner,fragments,TASK_PRIORITY_DEFAULT,false);
	if(!owner)goto fail;
	owner->mm=mm_ref(mm);
	if(task_start(owner)){
		task_free(owner);
		goto fail;
	}
	fragments->owner=owner;
	return true;
fail:
	fragments_free(fragments);
	return false;
}

/* A large allocation and a large image load, with memory in pieces. */
static void execute_fragmented(void){
	const size_t pages=((size_t)36<<20)/PAGE_SIZE;
	const size_t before=mm_page_free_count();
	static memory_fragments held;
	if(!check(fragment_memory(&held),"leave free memory in small pieces"))return;
	mm_page_range_request request={.pages=pages,.minimum=VIRT_USER_START,.maximum=VIRT_USER_END-1,
		.alignment_pages=1,.policy=MM_PAGE_RANGE_FIRST};
	mm_pinned_region*run=mm_pinned_alloc_range(&request);
	check(!run,"no run of the size is left free");
	if(run)mm_pinned_unref(run);
	efi_domain*domain=efi_domain_create(10,EFI_EXECUTION_EL0);
	if(check(domain!=NULL,"create a Runtime with memory in pieces")){
		uintn_t address=0;
		const efi_status status=efi_domain_allocate_pages(domain,allocate_any_pages,efi_loader_data,pages,&address);
		check(status==EFI_SUCCESS&&held.file.nrpages<held.cached,
			"AllocatePages finds a large run in fragmented memory, where a file's pages were too");
		if(status==EFI_SUCCESS)(void)efi_domain_free_pages(domain,address,pages);
		(void)efi_domain_terminate(domain);
		efi_domain_unref(domain);
	}
	execute(false);
	fragments_free(&held);
	/* What the fixture took comes back, less what caches and the Runtimes still being retired hold. */
	const size_t slack=((size_t)32<<20)/PAGE_SIZE;
	const uint64_t deadline=timer_read_milliseconds()+2000;
	while(mm_page_free_count()+slack<before&&timer_read_milliseconds()<deadline)task_msleep(1);
	check(mm_page_free_count()+slack>=before,"the fragmented memory is given back");
}

static int load_source_selftest(void){
	file*f=NULL;
	if(file_open(NULL,&f,"/efi/load-source-probe.efi",FILE_ROX))return ENODEV;
	file_unref(f);
	passed=failed=0;
	execute(false);
	execute(true);
	execute_url();
	execute_twins();
	execute_fragmented();
	log_info("EFI load source self test done: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(efi_load_source,"efi-load-source","Native protocol-backed image loading",load_source_selftest,SELFTEST_ALLOW_ENODEV);
