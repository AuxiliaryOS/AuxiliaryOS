/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"vma-private.h"
#include<kernel/core/cmdline.h>

/* As Linux's vm.max_map_count. */
static uint64_t map_count_max=65530;
REGISTER_EARLY_CMDLINE(max_map_count){
	.key="max_map_count=",.type=cmd_cb_unsigned,
	.target.ptr=&map_count_max,.val_len=sizeof(map_count_max),
	.min.uint64=64,.max.uint64=UINT32_MAX,
};

uint64_t mm_map_count_max(void){
	return map_count_max;
}

bool map_count_full_locked(const mm_struct*mm,size_t count){
	return (uint64_t)mm->map_count+count>map_count_max;
}

bool map_replace_full_locked(const mm_struct*mm,uintn_t start,uintn_t end){
	// one new region, and at most the tail of one it cuts in two
	if(!map_count_full_locked(mm,2))return false;
	uint64_t count=(uint64_t)mm->map_count+1;
	for(list*l=list_first(mm->areas);l;l=list_next(l)){
		container_val(area,l,vm_area,node);
		if(area->start>=start&&area->end<=end)count--;
		else if(area->start<start&&area->end>end)count++;
	}
	return count>map_count_max;
}

vm_area*find_area_locked(mm_struct*mm,uintn_t addr){
	for(unsigned i=0;i<ARRAY_SIZE(mm->lookup_areas);i++){
		vm_area*area=mm->lookup_areas[i];
		if(!area||addr<area->start||addr>=area->end)continue;
		if(i){
			mm->lookup_areas[1]=mm->lookup_areas[0];
			mm->lookup_areas[0]=area;
		}
		return area;
	}
	/* Translation cache pages live in their own table, outside the index. */
	vm_area*cached=find_cache_area_locked(mm,addr);
	if(cached)return cached;
	for(avl_node*node=mm->area_index.node;node;){
		vm_area*area=container_of(node,vm_area,index);
		if(addr<area->start)node=node->left;
		else if(addr>=area->end)node=node->right;
		else{
			mm->lookup_areas[1]=mm->lookup_areas[0];
			mm->lookup_areas[0]=area;
			return area;
		}
	}
	return NULL;
}

vm_area*mm_find_area_locked(mm_struct*mm,uintn_t addr){
	if(!mm)return NULL;
	return find_area_locked(mm,addr);
}

vm_area*mm_find_area(mm_struct*mm,uintn_t addr){
	if(!mm)return NULL;
	spinlock_lock(&mm->lock);
	vm_area*area=find_area_locked(mm,addr);
	spinlock_unlock(&mm->lock);
	return area;
}

/* Range trimming and extension keep a region between its list neighbors,
 * so its live start/end can change without moving its index node. Splits,
 * merges, moves and removals publish through these common helpers. */
void insert_area_locked(mm_struct*mm,vm_area*area){
	avl_node**link=&mm->area_index.node,*parent=NULL;
	vm_area*next=NULL;
	while(*link){
		parent=*link;
		vm_area*current=container_of(parent,vm_area,index);
		if(area->start<current->start){
			next=current;
			link=&parent->left;
		}else link=&parent->right;
	}
	if(next){
		list_insert(&next->node,&area->node);
		if(mm->areas==&next->node)mm->areas=&area->node;
	}else if(parent){
		vm_area*previous=container_of(parent,vm_area,index);
		list_add(&previous->node,&area->node);
	}else list_obj_insert(&mm->areas,&area->node);
	avl_insert(&mm->area_index,&area->index,parent,link);
	mm->map_count++;
	vma_file_link(mm,area);
	mm_area_account_locked(mm,area);
}

void remove_area_locked(mm_struct*mm,vm_area*area){
	mm_area_unaccount_locked(mm,area);
	for(unsigned i=0;i<ARRAY_SIZE(mm->lookup_areas);i++)if(mm->lookup_areas[i]==area)mm->lookup_areas[i]=NULL;
	vma_file_unlink(area);
	avl_erase(&mm->area_index,&area->index);
	list_obj_strip(&mm->areas,&area->node);
	mm->map_count--;
}

void mm_vma_refresh_exec_stats(mm_struct*mm){
	if(!mm)return;
	spinlock_lock(&mm->lock);
	mm->exec_vm=0;
	mm->lib_vm=0;
	for(list*l=list_first(mm->areas);l;l=list_next(l)){
		container_val(area,l,vm_area,node);
		if((area->prot&VM_EXEC)&&!(area->prot&VM_WRITE)&&
			!(area->flags&VM_GROWSDOWN)){
			size_t pages=mm_area_pages(area);
			size_t text=mm_area_text_pages(mm,area);
			mm->exec_vm+=text;
			mm->lib_vm+=pages-text;
		}
	}
	spinlock_unlock(&mm->lock);
}
