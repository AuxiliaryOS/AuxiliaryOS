/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "ufs-qcom-acpi-test"
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/log.h>
#include<kernel/firmware/acpi-dt.h>
#include<kernel/tests/selftest.h>

/* Which driver Windows finds for two UFS controllers, by default and when another one takes them over. */
extern const driver_acpi_ops qcom_ufs_acpi;

static unsigned passed,failed;

static void check(bool good,const char*what){
	if(good)passed++;
	else failed++,log_error("FAIL: %s",what);
}

static unsigned count(const aml_bytes*aml,const char*text){
	size_t n=strlen(text);
	unsigned found=0;
	for(size_t i=0;aml->data&&i+n<=aml->size;i++)if(!memcmp(aml->data+i,text,n))found++;
	return found;
}

static int add_controller(void*tree,const char*name,uint32_t address,uint32_t spi){
	const fdt32_t reg[]={cpu_to_fdt32(address),cpu_to_fdt32(0x3000)};
	const fdt32_t interrupts[]={cpu_to_fdt32(0),cpu_to_fdt32(spi),cpu_to_fdt32(4)};
	int node=fdt_add_subnode(tree,0,name);
	return node<0||fdt_setprop_string(tree,node,"compatible","qcom,ufshc")||
		fdt_setprop(tree,node,"reg",reg,sizeof(reg))||
		fdt_setprop(tree,node,"interrupts",interrupts,sizeof(interrupts))?-1:0;
}

static int build(void*tree,size_t size){
	int node;
	if(fdt_create_empty_tree(tree,size)||fdt_setprop_u32(tree,0,"#address-cells",1)||
		fdt_setprop_u32(tree,0,"#size-cells",1)||fdt_setprop_u32(tree,0,"interrupt-parent",1))return -1;
	if((node=fdt_add_subnode(tree,0,"interrupt-controller"))<0||
		fdt_setprop_string(tree,node,"compatible","arm,gic-v3")||fdt_setprop_u32(tree,node,"#interrupt-cells",3)||
		fdt_setprop(tree,node,"interrupt-controller",NULL,0)||fdt_setprop_u32(tree,node,"phandle",1))return -1;
	return add_controller(tree,"ufshc@1d84000",0x1d84000,265)||add_controller(tree,"ufshc@1da4000",0x1da4000,267)?-1:0;
}

static bool generate(const char*options,aml_bytes*scope){
	static uint64_t storage[512];
	acpi_dt_context*ctx=zalloc(sizeof(*ctx));
	aml_bytes_init(scope);
	if(!ctx||build(storage,sizeof(storage))){free(ctx);return false;}
	cmdline_set(options,0);
	ctx->fdt=storage;
	acpi_namespace_init(&ctx->namespace);
	qcom_ufs_acpi.dt_describe(scope,ctx,fdt_path_offset(storage,"/ufshc@1d84000"),0);
	qcom_ufs_acpi.dt_describe(scope,ctx,fdt_path_offset(storage,"/ufshc@1da4000"),1);
	acpi_namespace_free(&ctx->namespace);
	free(ctx);
	return count(scope,"UFS0")&&count(scope,"UFS1");
}

static int ufs_qcom_acpi_selftest(void){
	size_t length=cmdline_get_length();
	char*saved=malloc(length+1U);
	aml_bytes scope;
	if(!saved)return ENOMEM;
	cmdline_copy(saved,length+1U);
	passed=failed=0;
	/* No key region in any of these: a controller is taken over without one as well. */
	check(generate("qcom_ufs.key_handoff=0 qcom_ufs.winvdisks=0",&scope)&&count(&scope,"QCOM24A5")==2&&
		!count(&scope,"CLFN"),"the inbox driver finds both controllers by default");
	aml_bytes_free(&scope);
	check(generate("qcom_ufs.key_handoff=0 qcom_ufs.winvdisks=1",&scope)&&count(&scope,"CLFN0011")==2&&
		!count(&scope,"24A5"),"winvdisks finds both and the inbox driver none");
	aml_bytes_free(&scope);
	cmdline_set(saved,0);
	free(saved);
	log_info("UFS ACPI self test: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(ufs_qcom_acpi,"ufs-qcom-acpi","UFS controller ids for Windows",
	ufs_qcom_acpi_selftest,SELFTEST_DEFAULT);
