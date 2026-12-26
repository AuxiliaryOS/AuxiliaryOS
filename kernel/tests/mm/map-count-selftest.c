/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The region limit of an address space: what adds a region past it is ENOMEM,
 * what does not still works, and moving the break adds one region only.
 */
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/tests/selftest.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/vma.h>

#define BASE ((uintn_t)0x2000000)
#define BREAK ((uintn_t)0x4000000)
#define OTHER ((uintn_t)0x6000000)
#define RW (VM_READ|VM_WRITE)
#define ANON (VM_PRIVATE|VM_ANON)
#define CHECK(_ok) do{if(!(_ok)){log_error("check failed: %s",#_ok);r=EINVAL;goto out;}}while(0)

static int map_count_selftest(void){
	mm_struct*mm=mm_new();
	size_t bias=0;
	int r=0;
	if(!mm)return ENOMEM;
	CHECK(!mm_map_area(mm,BASE,4*PAGE_SIZE,RW,ANON,NULL,0));
	CHECK(mm->map_count==1);

	mm->brk_start=mm->brk_end=BREAK;
	CHECK(mm_adjust_brk(mm,BREAK+PAGE_SIZE)==BREAK+PAGE_SIZE);
	CHECK(mm_adjust_brk(mm,BREAK+3*PAGE_SIZE)==BREAK+3*PAGE_SIZE);
	CHECK(mm->map_count==2);

	/* As though the address space held all it may. */
	bias=(size_t)mm_map_count_max()-mm->map_count;
	mm->map_count+=bias;
	CHECK(mm_map_area(mm,OTHER,PAGE_SIZE,RW,ANON,NULL,0)==ENOMEM);
	CHECK(mm_protect_area(mm,BASE+PAGE_SIZE,PAGE_SIZE,VM_READ)==ENOMEM);
	CHECK(mm_unmap_area(mm,BASE+PAGE_SIZE,PAGE_SIZE)==ENOMEM);
	/* Only the head of a region cannot grow where it is, so this would move it. */
	CHECK(!mm_remap_area(mm,BASE,PAGE_SIZE,8*PAGE_SIZE,true));
	CHECK(mm_map_area(mm,BASE,PAGE_SIZE,RW,ANON,NULL,0)==ENOMEM);
	CHECK(!mm_map_area(mm,BASE,4*PAGE_SIZE,RW,ANON,NULL,0));
	CHECK(mm_adjust_brk(mm,BREAK+4*PAGE_SIZE)==BREAK+4*PAGE_SIZE);
	CHECK(!mm_unmap_area(mm,BREAK+3*PAGE_SIZE,PAGE_SIZE));
	CHECK(mm->map_count==mm_map_count_max());

	mm->map_count-=bias;
	bias=0;
	CHECK(!mm_unmap_area(mm,BASE+PAGE_SIZE,PAGE_SIZE));
out:
	mm->map_count-=bias;
	mm_unref(mm);
	return r;
}

REGISTER_DRIVER_SELFTEST(map_count,"map-count",
	"region limit of an address space",map_count_selftest,SELFTEST_DEFAULT);
