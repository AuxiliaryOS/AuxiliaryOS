/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"vma-private.h"
#include"../filemap-private.h"
#include<kernel/mm/page-range.h>

/* The files' pages of a range from which nobody else allocates: they can be read again. */
static int evict_file_pages(uintn_t start,size_t pages){
	for(size_t i=0;i<pages;i++){
		page*p=pfn_to_page(start+i);
		if((p->flags&(PAGE_FLAG_HEAD|PAGE_FLAG_SLAB))!=PAGE_FLAG_HEAD||p->order||page_owner_read(p,NULL,NULL))continue;
		/* One in use again by now is not waited for. */
		if(folio_looks_unused(p)&&!folio_evict(p))return EAGAIN;
		if(!(i&255U))task_yield_if_safe();
	}
	return 0;
}

static bool range_uses_mm(uintn_t start,size_t pages,mm_struct*mm){
	for(size_t i=0;i<pages;i++){
		mm_struct*owner=NULL;
		if(page_owner_read(pfn_to_page(start+i),&owner,NULL)&&owner==mm)return true;
	}
	return false;
}

static bool owners_are_pinned(uintn_t start,size_t pages,mm_struct**pins,size_t count){
	for(size_t i=0;i<pages;i++){
		mm_struct*owner=NULL;
		if(!page_owner_read(pfn_to_page(start+i),&owner,NULL))continue;
		size_t j=0;
		while(j<count&&pins[j]!=owner)j++;
		if(j==count)return false;
	}
	return true;
}

int mm_compact_migrate_range(uintn_t start,size_t pages,bool files){
	if(!pages||pages>UINTN_MAX-start)return EINVAL;
	if(files)CHKRET(evict_file_pages(start,pages));
	task*tasks[32];
	mm_struct*pins[128]={0};
	size_t pin_count=0,n;
	uint64_t last=0;
	int error=0;
	/*
	 * All tasks, however many: an owner that is not found keeps its pages where they are.
	 * The first look that finds fewer than it could is the last, whatever starts meanwhile.
	 */
	do{
		n=task_snapshot_next(tasks,ARRAY_SIZE(tasks),&last);
		for(size_t j=0;j<n;j++){
			mm_struct*mm=error?NULL:tasks[j]->mm;
			if(mm&&range_uses_mm(start,pages,mm)){
				size_t k=0;
				while(k<pin_count&&pins[k]!=mm)k++;
				if(k==ARRAY_SIZE(pins))error=ENOSPC;
				else if(k==pin_count){
					if((pins[k]=task_mm_reclaim_begin(tasks[j])))pin_count++;
					else error=EBUSY;
				}
			}
			task_put(tasks[j]);
		}
	}while(!error&&n==ARRAY_SIZE(tasks));
	if(!error&&!owners_are_pinned(start,pages,pins,pin_count))error=EBUSY;
	for(size_t i=0;i<pages&&!error;i++){
		mm_struct*owner=NULL;
		uintn_t address=0;
		if(!page_owner_read(pfn_to_page(start+i),&owner,&address))continue;
		size_t k=0;
		while(k<pin_count&&pins[k]!=owner)k++;
		if(k==pin_count)error=EBUSY;
		else error=mm_migrate_user_page(owner,address);
	}
	for(size_t j=0;j<pin_count;j++)task_mm_reclaim_end(pins[j]);
	return error;
}
