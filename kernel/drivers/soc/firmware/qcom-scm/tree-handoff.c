/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* What Windows' TrustZone driver learns about the storage; see include/kernel/firmware/qcom-tree-handoff.h. */

#define TAG "qcom-scm"
#include<string.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/kexec.h>
#include<kernel/core/log.h>
#include<kernel/firmware/qcom-tree-handoff.h>
#include<kernel/mm/cache.h>
#include<kernel/mm/page.h>
#include<kernel/task/sync.h>

#define TREE_HANDOFF_ORDER 1U
_Static_assert((PAGE_SIZE<<TREE_HANDOFF_ORDER)==QCOM_TREE_HANDOFF_SIZE,"TrEE handoff region order");

static mutex tree_lock=mutex_initiator("qcom-tree-handoff");
static uint64_t tree_physical;

/* Under tree_lock. The region is Windows' from now on: it is never written again and never freed. */
static int allocate_locked(void){
	qcom_tree_handoff*handoff;
	uint64_t physical;
	int r;
	/* The _CRS describes it with a 32-bit fixed memory descriptor. */
	page*p=alloc_pages_below(TREE_HANDOFF_ORDER,UINT32_MAX);
	if(!p)return ENOMEM;
	physical=page_to_phys(p);
	if((r=kexec_reserve_physical(physical,QCOM_TREE_HANDOFF_SIZE))){
		free_pages(p,TREE_HANDOFF_ORDER);
		return r;
	}
	handoff=page_to_virt(p);
	memset(handoff,0,QCOM_TREE_HANDOFF_SIZE);
	handoff->start_marker=QCOM_TREE_HANDOFF_START;
	handoff->version=QCOM_TREE_HANDOFF_VERSION;
	handoff->tpm_type=QCOM_TREE_TPM_FIRMWARE;
	handoff->storage_type=QCOM_TREE_STORAGE_NOT_UFS;
	handoff->end_marker=QCOM_TREE_HANDOFF_END;
	/* It is read through an uncached mapping. */
	cache_wb_data(handoff,QCOM_TREE_HANDOFF_SIZE);
	tree_physical=physical;
	return 0;
}

int qcom_tree_handoff_describe(uint64_t*physical){
	char value[3];
	int r=0;
	if(!physical)return EINVAL;
	if(!cmdline_get_value(value,sizeof(value),"qcom_ufs.winvdisks")||strcmp(value,"1"))return ENOTSUP;
	mutex_lock_uninterruptible(&tree_lock);
	if(!tree_physical)r=allocate_locked();
	if(!r)*physical=tree_physical;
	mutex_unlock(&tree_lock);
	if(r)log_warn("no region for the TrustZone driver of Windows r=%d: it will wait for an RPMB",r);
	else log_debug("TrEE handoff region %#llx reserved",(unsigned long long)*physical);
	return r;
}
