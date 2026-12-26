// SPDX-License-Identifier: LGPL-3.0-or-later
#define TAG "dma-bounce"
#include "dma-private.h"
#include<avltree.h>
#include<errno.h>
#include<stdlib.h>
#include<kernel/mm/page.h>

/*
 * Drivers hand small buffers on their stack to a device. The pages of a stack
 * can be apart in memory, so one that crosses into the next page goes by way
 * of a page of its own.
 */
struct dma_bounce{
	avl_node node;
	device*dev,*min_dev,*max_dev;
	void*cpu,*copy;
	size_t size;
	dma_addr_t address,end,max_end;
	dma_strand strand;
};

static spinlock bounce_lock=spinlock_initiator;
static avl_root bounces;
static unsigned int bounce_count;

static dma_bounce*bounce_entry(avl_node*node){
	return node?container_of(node,dma_bounce,node):NULL;
}

static bool bounce_before(const dma_bounce*a,const dma_bounce*b){
	if(a->dev!=b->dev)return (uintptr_t)a->dev<(uintptr_t)b->dev;
	if(a->address!=b->address)return a->address<b->address;
	return (uintptr_t)a<(uintptr_t)b;
}

static void bounce_update(avl_node*node){
	dma_bounce*b=bounce_entry(node);
	b->min_dev=b->dev;
	b->max_dev=b->dev;
	b->max_end=b->end;
	if(node->left){
		dma_bounce*l=bounce_entry(node->left);
		b->min_dev=l->min_dev;
		if(l->max_end>b->max_end)b->max_end=l->max_end;
	}
	if(node->right){
		dma_bounce*r=bounce_entry(node->right);
		b->max_dev=r->max_dev;
		if(r->max_end>b->max_end)b->max_end=r->max_end;
	}
}

/* The last bounce mapping of dev that starts at or below address. */
static dma_bounce*bounce_last(device*dev,dma_addr_t address){
	dma_bounce*found=NULL;
	for(avl_node*node=bounces.node;node;){
		dma_bounce*b=bounce_entry(node);
		dma_count_step();
		if(b->dev==dev?b->address<=address:(uintptr_t)b->dev<(uintptr_t)dev)
			found=b,node=node->right;
		else node=node->left;
	}
	return found&&found->dev==dev?found:NULL;
}

static bool bounce_subtree_viable(avl_node*node,device*dev,dma_addr_t end){
	if(!node)return false;
	dma_bounce*b=bounce_entry(node);
	return (uintptr_t)dev>=(uintptr_t)b->min_dev&&
		(uintptr_t)dev<=(uintptr_t)b->max_dev&&
		b->max_end>=end;
}

/* Find a bounce mapping of dev that covers [address, end). */
static dma_bounce*bounce_find_containing(device*dev,dma_addr_t address,dma_addr_t end){
	avl_node*stack[96];
	size_t top=0;
	if(bounce_subtree_viable(bounces.node,dev,end))stack[top++]=bounces.node;
	while(top){
		dma_bounce*b=bounce_entry(stack[--top]);
		dma_count_step();
		if(b->dev==dev&&b->address<=address&&end<=b->end)return b;
		if(b->dev==dev){
			if(b->address<=address&&bounce_subtree_viable(b->node.right,dev,end)&&top<ARRAY_SIZE(stack))
				stack[top++]=b->node.right;
			if(bounce_subtree_viable(b->node.left,dev,end)&&top<ARRAY_SIZE(stack))
				stack[top++]=b->node.left;
		}else if((uintptr_t)b->dev<(uintptr_t)dev){
			if(bounce_subtree_viable(b->node.right,dev,end)&&top<ARRAY_SIZE(stack))
				stack[top++]=b->node.right;
		}else{
			if(bounce_subtree_viable(b->node.left,dev,end)&&top<ARRAY_SIZE(stack))
				stack[top++]=b->node.left;
		}
	}
	return NULL;
}

bool dma_bounce_needed(const void*cpu,size_t size){
	uintn_t at=(uintn_t)cpu,first,second;
	size_t head=PAGE_SIZE-at%PAGE_SIZE;
	if(at<VIRT_VMALLOC_START||at>=VIRT_VMALLOC_END||size>PAGE_SIZE||size<=head)return false;
	first=mm_virt_to_phys(at),second=mm_virt_to_phys(at+head);
	return first!=UINTN_MAX&&second!=UINTN_MAX&&second!=first+head;
}

dma_bounce*dma_bounce_new(device*dev,void*cpu,size_t size,uint64_t mask){
	dma_bounce*b=malloc(sizeof(*b));
	if(!b)return NULL;
	*b=(dma_bounce){.dev=dev,.cpu=cpu,.size=size};
	b->copy=mm_mem_alloc_align_below(PAGE_SIZE,PAGE_SIZE,mask<UINTN_MAX?(uintn_t)mask:UINTN_MAX);
	if(!b->copy){
		free(b);
		return NULL;
	}
	/* Whatever the device leaves alone comes back as it was. */
	memcpy(b->copy,cpu,size);
	return b;
}

void*dma_bounce_copy(dma_bounce*b){return b->copy;}

#ifdef CONFIG_SELFTEST
device*dma_test_watched;
unsigned int dma_bounce_test_freed;
#endif

void dma_bounce_free(dma_bounce*b){
#ifdef CONFIG_SELFTEST
	if(b->dev==dma_test_watched)
		__atomic_add_fetch(&dma_bounce_test_freed,1,__ATOMIC_RELAXED);
#endif
	mm_mem_free(b->copy);
	free(b);
}

void dma_bounce_add(dma_bounce*b,dma_addr_t address){
	avl_node**link=&bounces.node,*parent=NULL;
	b->address=address;
	b->end=address<=UINT64_MAX-b->size?address+b->size:UINT64_MAX;
	b->min_dev=b->dev;
	b->max_dev=b->dev;
	b->max_end=b->end;
	uintn_t flags=spinlock_lock_irqsave(&bounce_lock);
	while(*link){
		dma_count_step();
		parent=*link;
		link=bounce_before(b,bounce_entry(parent))?&parent->left:&parent->right;
	}
	avl_insert_augmented(&bounces,&b->node,parent,link,bounce_update);
	__atomic_store_n(&bounce_count,bounce_count+1U,__ATOMIC_RELEASE);
	spinlock_unlock_irqrestore(&bounce_lock,flags);
}

dma_bounce*dma_bounce_take(device*dev,dma_addr_t address){
	dma_bounce*b;
	if(likely(!__atomic_load_n(&bounce_count,__ATOMIC_ACQUIRE)))return NULL;
	uintn_t flags=spinlock_lock_irqsave(&bounce_lock);
	b=bounce_last(dev,address);
	if(b&&b->address==address){
		avl_erase_augmented(&bounces,&b->node,bounce_update);
		__atomic_store_n(&bounce_count,bounce_count-1U,__ATOMIC_RELEASE);
	}else b=NULL;
	spinlock_unlock_irqrestore(&bounce_lock,flags);
	return b;
}

void dma_bounce_copy_back(dma_bounce*b,dma_direction direction){
	if(direction!=DMA_TO_DEVICE)memcpy(b->cpu,b->copy,b->size);
}

void dma_bounce_finish(dma_bounce*b,dma_direction direction){
	dma_bounce_copy_back(b,direction);
	dma_bounce_free(b);
}

void dma_bounce_strand(dma_bounce*b,dma_direction direction){
	dma_strand_note note={0};
	dma_bounce_copy_back(b,direction);
	dma_strand_add(&b->strand,b->dev,iommu_device_domain(b->dev),
		DMA_STRAND_BOUNCE,PAGE_SIZE,&note);
	dma_strand_report(&note);
}

void dma_bounce_forget(dma_strand*s){
	dma_bounce_free(container_of(s,dma_bounce,strand));
}

void dma_bounce_sync(device*dev,dma_addr_t address,size_t size,dma_direction direction,bool for_cpu){
	dma_bounce*b;
	if(likely(!__atomic_load_n(&bounce_count,__ATOMIC_ACQUIRE))||!size||
		address>UINT64_MAX-size||direction==(for_cpu?DMA_TO_DEVICE:DMA_FROM_DEVICE))return;
	uintn_t flags=spinlock_lock_irqsave(&bounce_lock);
	b=bounce_find_containing(dev,address,address+size);
	if(b){
		uint64_t offset=address-b->address;
		if(for_cpu)memcpy((uint8_t*)b->cpu+offset,(uint8_t*)b->copy+offset,size);
		else memcpy((uint8_t*)b->copy+offset,(uint8_t*)b->cpu+offset,size);
	}
	spinlock_unlock_irqrestore(&bounce_lock,flags);
}
