/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_TESTS_TASK_EFI_REGION_SELFTEST_H
#define KERNEL_TESTS_TASK_EFI_REGION_SELFTEST_H

#include<kernel/firmware/efi-domain.h>
#include"../../uefi/domain/domain-private.h"
#include"../../uefi/domain/memory-region.h"
#ifdef __aarch64__
#include"../../uefi/execution/arm64/cpu-state-private.h"
#include"../../uefi/execution/retained-binding.h"
#endif

/*
 * Count domain->regions excluding persistent runtime-owned backing that may
 * grow lazily during guest execution: arm64 firmware identity page-table
 * chunks and deferred retained Runtime service/variable regions.
 */
static inline bool efi_test_temporary_regions(efi_domain*domain,size_t*count){
#ifdef __aarch64__
	efi_arm64_cpu_state*state;
	if(efi_arm64_cpu_begin(domain,&state))return false;
	bool valid=true;
	*count=0;
	for(list*l=list_first(domain->regions);l;l=list_next(l)){
		container_val(region,l,efi_memory_region,node);
		bool persistent=false;
		for(list*n=list_first(state->chunks);n;n=list_next(n)){
			container_val(chunk,n,efi_arm64_table_chunk,node);
			if(chunk->region!=region)continue;
			persistent=true;
			valid&=region->type==efi_bs_data&&region->prot==VM_READ&&
				mm_pinned_size(region->memory)==EFI_ARM64_TABLE_CHUNK_PAGES*PAGE_SIZE;
			break;
		}
		if(!persistent&&efi_execution_retained_owns_region_locked(domain,region,&valid))
			persistent=true;
		if(!persistent)(*count)++;
	}
	efi_arm64_cpu_end(state);
	return valid;
#else
	mutex_lock_uninterruptible(&domain->lock);
	*count=0;
	for(list*l=list_first(domain->regions);l;l=list_next(l))(*count)++;
	mutex_unlock(&domain->lock);
	return true;
#endif
}

#endif
