// SPDX-License-Identifier: LGPL-3.0-or-later
#define TAG "glink-acpi-test"
#include<stdlib.h>
#include<kernel/core/log.h>
#include<kernel/tests/selftest.h>
#include"../../drivers/soc/qcom/smem/acpi-glink.h"

/* Synthetic DT only. Nothing here maps a register. */
#define LOCK_BASE 0x100000
#define RAM_BASE 0x80000000

enum placement{ADJACENT,OVERLAP,TRANSLATED,PLATFORM_BUSY,RAM_FREE,DISABLED};

static int check_range(void*opaque,uint64_t base,uint64_t length,bool reserved){
	enum placement mode=*(enum placement*)opaque;

	if(reserved)
		return base==RAM_BASE&&length==0x200000&&mode!=RAM_FREE?0:ENOENT;
	return mode==PLATFORM_BUSY&&base==LOCK_BASE?EADDRINUSE:0;
}

static int make_tree(void*tree,int size){
	const fdt32_t mutex[]={cpu_to_fdt32(LOCK_BASE),cpu_to_fdt32(0x20000)};
	const fdt32_t ram[]={cpu_to_fdt32(RAM_BASE),cpu_to_fdt32(0x200000)};
	const fdt32_t locks[]={cpu_to_fdt32(1),cpu_to_fdt32(3)};
	const fdt32_t edge[]={cpu_to_fdt32(2),cpu_to_fdt32(3),0};
	const fdt32_t irq[]={cpu_to_fdt32(2),cpu_to_fdt32(3),cpu_to_fdt32(2)};
	int n;

	if(fdt_create_empty_tree(tree,size)||
		fdt_setprop_string(tree,0,"compatible","qcom,sm8750")||
		fdt_setprop_u32(tree,0,"#address-cells",1)||
		fdt_setprop_u32(tree,0,"#size-cells",1))
		return EINVAL;
	n=fdt_add_subnode(tree,0,"mutex");
	if(n<0||fdt_setprop_string(tree,n,"compatible","qcom,tcsr-mutex")||
		fdt_setprop_u32(tree,n,"#hwlock-cells",1)||
		fdt_setprop_u32(tree,n,"phandle",1)||
		fdt_setprop(tree,n,"reg",mutex,sizeof(mutex)))
		return EINVAL;
	n=fdt_add_subnode(tree,0,"ipcc");
	if(n<0||fdt_setprop_string(tree,n,"compatible","qcom,ipcc")||
		fdt_setprop_u32(tree,n,"#mbox-cells",2)||fdt_setprop_u32(tree,n,"phandle",2))
		return EINVAL;
	n=fdt_add_subnode(tree,0,"smem");
	if(n<0||fdt_setprop_string(tree,n,"compatible","qcom,smem")||
		fdt_setprop(tree,n,"hwlocks",locks,sizeof(locks))||
		fdt_setprop(tree,n,"reg",ram,sizeof(ram)))
		return EINVAL;
	n=fdt_add_subnode(tree,0,"smp2p");
	if(n<0||fdt_setprop_string(tree,n,"compatible","qcom,smp2p")||
		fdt_setprop_u32(tree,n,"qcom,remote-pid",2)||
		fdt_setprop(tree,n,"mboxes",irq,sizeof(irq)))
		return EINVAL;
	n=fdt_add_subnode(tree,0,"glink-edge");
	return n<0||fdt_setprop_u32(tree,n,"qcom,remote-pid",2)||
		fdt_setprop(tree,n,"mboxes",edge,sizeof(edge))?EINVAL:0;
}

static int glink_acpi_selftest(void){
	static uint64_t storage[512];
	static const char key[]="qcom,glink-edges";
	acpi_dt_claim claim={.ops=&qcom_smem_acpi};
	acpi_dt_context*ctx=zalloc(sizeof(*ctx));
	int error=EINVAL;

	if(!ctx)
		return ENOMEM;
	if(make_tree(storage,sizeof(storage)))
		goto out;
	ctx->fdt=storage;
	ctx->claims=&claim;
	ctx->claim_count=1;
	ctx->services.check_memory=check_range;
	for(enum placement mode=ADJACENT;mode<=DISABLED;mode++){
		aml_bytes res={0},dev={0};

		if(mode==DISABLED&&
			fdt_setprop_string(storage,fdt_path_offset(storage,"/glink-edge"),
					"status","disabled"))
			goto out;
		claim.node=fdt_path_offset(storage,"/smem");
		ctx->services.context=&mode;
		if(mode==TRANSLATED)
			aml_gen_rd_qword_space(&res,AML_RD_SPACE_MEMORY,0,1,0,
						4095,LOCK_BASE,4096);
		else
			aml_gen_rd_memory32_fixed(&res,true,LOCK_BASE-4096,
							mode==OVERLAP?4097:4096);
		aml_gen_current_resources(&dev,&res);
		aml_gen_device(&ctx->devices,"TEST",&dev);
		aml_bytes_free(&res);
		aml_bytes_free(&dev);
		size_t before=ctx->devices.size;

		qcom_smem_acpi.dt_finalize(&ctx->devices,ctx,1);
		bool present=memmem(ctx->devices.data,ctx->devices.size,key,sizeof(key));
		bool valid=!ctx->devices.error&&present==(mode==ADJACENT)&&
				(present||ctx->devices.size==before);

		aml_bytes_free(&ctx->devices);
		if(!valid){
			log_error("GLNK placement %u failed",(unsigned int)mode);
			goto out;
		}
	}
	error=0;
out:
	free(ctx);
	return error;
}

REGISTER_DRIVER_SELFTEST(glink_acpi,"glink-acpi","Optional GLNK memory resources",
				glink_acpi_selftest,SELFTEST_DEFAULT);
