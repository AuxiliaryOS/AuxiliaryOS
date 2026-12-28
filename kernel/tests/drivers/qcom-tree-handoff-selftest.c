/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "qcom-tree-handoff-test"
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/kexec.h>
#include<kernel/core/log.h>
#include<kernel/firmware/acpi-dt.h>
#include<kernel/firmware/qcom-tree-handoff.h>
#include<kernel/mm/memory.h>
#include<kernel/tests/selftest.h>

/* What the TrustZone driver of Windows is told about the storage, and that it is told nothing on any other boot. */
extern const driver_acpi_ops qcom_scm_acpi;

#define TREE_TAKEN_OVER "qcom_ufs.winvdisks=1"

static unsigned passed,failed;

static void check(bool good,const char*what){
	if(good)passed++;
	else failed++,log_error("FAIL: %s",what);
}

/* Where text is the only time, else the size of the table. */
static size_t find(const aml_bytes*aml,const void*text,size_t n){
	size_t at=aml->size;
	for(size_t i=0;aml->data&&i+n<=aml->size;i++)if(!memcmp(aml->data+i,text,n)){
		if(at!=aml->size)return aml->size;
		at=i;
	}
	return at;
}

static bool has(const aml_bytes*aml,const char*text){
	return find(aml,text,strlen(text))<aml->size;
}

static bool generate(const char*options,aml_bytes*scope){
	static uint64_t tree[128];
	int node;
	acpi_dt_context*ctx=zalloc(sizeof(*ctx));
	aml_bytes_init(scope);
	if(!ctx)return false;
	if(fdt_create_empty_tree(tree,sizeof(tree))||(node=fdt_add_subnode(tree,0,"scm"))<0||
		fdt_setprop_string(tree,node,"compatible","qcom,scm")){free(ctx);return false;}
	cmdline_set(options,0);
	ctx->fdt=tree;
	acpi_namespace_init(&ctx->namespace);
	qcom_scm_acpi.dt_describe(scope,ctx,node,0);
	acpi_namespace_free(&ctx->namespace);
	free(ctx);
	return has(scope,"SCM0")&&has(scope,"TREE")&&has(scope,"QCOMF10D");
}

static bool same(const aml_bytes*a,const aml_bytes*b){
	return a->data&&b->data&&a->size==b->size&&!memcmp(a->data,b->data,a->size);
}

static bool reserved(uint64_t physical){
	static kexec_reserved_range ranges[KEXEC_RESERVED_MAX];
	size_t count=0;
	if(kexec_reserved_snapshot(ranges,ARRAY_SIZE(ranges),&count,NULL))return false;
	for(size_t i=0;i<count;i++)
		if(ranges[i].base<=physical&&physical+QCOM_TREE_HANDOFF_SIZE<=ranges[i].base+ranges[i].size)return true;
	return false;
}

/* The bytes as the driver reads them, not through the structure that wrote them. */
static void check_region(uint64_t physical){
	static const uint32_t words[]={
		0xcafed00d,1,0x6654504d,0xfb,0,0,0,0,0xd0d0caca
	};
	const uint32_t*region=(const uint32_t*)mm_phys_to_virt((uintn_t)physical);
	bool zero=true;
	check(!(physical&(PAGE_SIZE-1U))&&physical+QCOM_TREE_HANDOFF_SIZE-1U<=UINT32_MAX,"the region is pages below 4 GiB");
	check(reserved(physical),"the next system does not get it as memory");
	check(!memcmp(region,words,sizeof(words)),"the markers, the version and both kinds");
	for(size_t i=ARRAY_SIZE(words);i<QCOM_TREE_HANDOFF_SIZE/sizeof(*region);i++)if(region[i])zero=false;
	check(zero,"nothing else is in it");
}

static void check_taken_over(const aml_bytes*before){
	uint64_t physical=0,again=0;
	uint8_t memory[12]={0x86,9,0,1};
	aml_bytes scope;
	check(generate(TREE_TAKEN_OVER,&scope),"the tables of a boot for winvdisks");
	check(!qcom_tree_handoff_describe(&physical)&&physical,"there is a region");
	check(!qcom_tree_handoff_describe(&again)&&again==physical,"and only one, however often the tables are made");
	for(unsigned i=0;i<4;i++){
		memory[4+i]=(uint8_t)(physical>>(8*i));
		memory[8+i]=(uint8_t)(QCOM_TREE_HANDOFF_SIZE>>(8*i));
	}
	check(find(&scope,"_CRS",4)<scope.size,"one device has resources");
	check(find(&scope,memory,sizeof(memory))<scope.size,"a writable fixed memory of 8 KiB");
	/* Only that device grew, with its length in front of its name: all else is as on any other boot. */
	size_t old=find(before,"TREE",4),now=find(&scope,"TREE",4);
	size_t rest=before->size-find(before,"TLOG",4),rest_now=scope.size-find(&scope,"TLOG",4);
	check(old<before->size&&now<scope.size&&now>=old&&!memcmp(before->data,scope.data,old-1U),
		"what comes before is the same");
	check(rest&&rest==rest_now&&!memcmp(before->data+before->size-rest,scope.data+scope.size-rest,rest),
		"what comes behind is the same");
	if(physical)check_region(physical);
	aml_bytes_free(&scope);
}

static int qcom_tree_handoff_selftest(void){
	size_t length=cmdline_get_length();
	char*saved=malloc(length+1U);
	aml_bytes before,other;
	uint64_t physical=0;
	if(!saved)return ENOMEM;
	cmdline_copy(saved,length+1U);
	passed=failed=0;
	check(generate("",&before)&&!has(&before,"_CRS"),"no resources without the option");
	check(qcom_tree_handoff_describe(&physical)==ENOTSUP&&!physical,"and no region");
	check(generate("qcom_ufs.winvdisks=0",&other)&&same(&before,&other),"the same tables with the option off");
	aml_bytes_free(&other);
	check_taken_over(&before);
	check(generate("qcom_ufs.winvdisks=0",&other)&&same(&before,&other),"the same again afterwards");
	aml_bytes_free(&other);
	aml_bytes_free(&before);
	check(qcom_tree_handoff_describe(NULL)==EINVAL,"no place for the address");
	cmdline_set(saved,0);
	free(saved);
	log_info("TrEE handoff self test: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(qcom_tree_handoff,"qcom-tree-handoff","storage kind for the TrustZone driver of Windows",
	qcom_tree_handoff_selftest,SELFTEST_DEFAULT);
