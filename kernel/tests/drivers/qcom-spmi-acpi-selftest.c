/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "qcom-spmi-acpi-test"
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/log.h>
#include<kernel/soc/qcom/acpi.h>
#include<kernel/tests/selftest.h>

/* What Windows is told of an SPMI arbiter which is its own bus, and of one with several below it. */
extern const driver_acpi_ops qcom_spmi_acpi;

#define CORE 0xc400000U
#define GPIO_PERIPH 0x88U

typedef struct arbiter{
	uint32_t version;
	uint32_t features;
	unsigned buses;
	bool named;
}arbiter;

static unsigned passed,failed;

static void check(bool good,const char*what){
	if(good)passed++;
	else failed++,log_error("FAIL: %s",what);
}

static int identity(void*context,uint64_t core,uint32_t*version,uint32_t*features){
	const arbiter*shape=context;
	if(core!=CORE)return ENOENT;
	*version=shape->version;
	*features=shape->features;
	return 0;
}

static bool contains(const aml_bytes*aml,const void*data,size_t size){
	return aml->data&&memmem(aml->data,aml->size,data,size)!=NULL;
}

static int add_pmic(void*tree,int bus,const char*name,uint32_t sid){
	static const char gpio_compatible[]="qcom,pmk8550-gpio\0qcom,spmi-gpio";
	const fdt32_t reg[]={cpu_to_fdt32(sid),cpu_to_fdt32(0)};
	int node=fdt_add_subnode(tree,bus,name);
	if(node<0||fdt_setprop_string(tree,node,"compatible","qcom,spmi-pmic")||fdt_setprop(tree,node,"reg",reg,sizeof(reg))||
		fdt_setprop_u32(tree,node,"#address-cells",1)||fdt_setprop_u32(tree,node,"#size-cells",0))return -1;
	node=fdt_add_subnode(tree,node,"gpio@8800");
	return node<0||fdt_setprop(tree,node,"compatible",gpio_compatible,sizeof(gpio_compatible))||
		fdt_setprop_u32(tree,node,"reg",GPIO_PERIPH<<8)?-1:0;
}

static int add_bus(void*tree,const char*name,uint32_t address,bool named){
	const fdt32_t reg[]={cpu_to_fdt32(address),cpu_to_fdt32(0x4000)};
	int node=fdt_add_subnode(tree,fdt_path_offset(tree,"/arbiter"),name);
	return node<0||fdt_setprop(tree,node,"reg",reg,sizeof(reg))||
		(named&&fdt_setprop_string(tree,node,"reg-names","cnfg"))||
		fdt_setprop_u32(tree,node,"#address-cells",2)||fdt_setprop_u32(tree,node,"#size-cells",0)?-1:0;
}

static int build(void*tree,size_t size,const arbiter*shape){
	static const char names[]="core\0cnfg";
	const fdt32_t reg[]={cpu_to_fdt32(CORE),cpu_to_fdt32(0x3000),cpu_to_fdt32(0xc42d000),cpu_to_fdt32(0x4000)};
	int node;
	if(fdt_create_empty_tree(tree,size)||fdt_setprop_u32(tree,0,"#address-cells",1)||fdt_setprop_u32(tree,0,"#size-cells",1)||
		(node=fdt_add_subnode(tree,0,"arbiter"))<0||fdt_setprop_u32(tree,node,"qcom,ee",0))return -1;
	if(!shape->buses)
		return fdt_setprop_string(tree,node,"compatible","qcom,spmi-pmic-arb")||
			fdt_setprop(tree,node,"reg",reg,sizeof(reg))||fdt_setprop(tree,node,"reg-names",names,sizeof(names))||
			fdt_setprop_u32(tree,node,"#address-cells",2)||fdt_setprop_u32(tree,node,"#size-cells",0)||
			add_pmic(tree,node,"pmic@1",1)?-1:0;
	if(fdt_setprop_string(tree,node,"compatible","qcom,glymur-spmi-pmic-arb")||
		fdt_setprop(tree,node,"reg",reg,2*sizeof(*reg))||fdt_setprop_string(tree,node,"reg-names","core")||
		fdt_setprop_u32(tree,node,"#address-cells",1)||fdt_setprop_u32(tree,node,"#size-cells",1))return -1;
	/* Added in reverse: a new subnode goes in front of those already there. */
	if(add_bus(tree,"spmi@c437000",0xc437000,shape->named)||add_bus(tree,"spmi@c426000",0xc426000,shape->named))return -1;
	return add_pmic(tree,fdt_path_offset(tree,"/arbiter/spmi@c437000"),"pmic@4",4)||
		add_pmic(tree,fdt_path_offset(tree,"/arbiter/spmi@c426000"),"pmic@1",1)?-1:0;
}

static bool generate(void*tree,size_t size,arbiter*shape,aml_bytes*scope){
	acpi_dt_context*ctx=zalloc(sizeof(*ctx));
	aml_bytes_init(scope);
	if(!ctx||build(tree,size,shape)){
		free(ctx);
		return false;
	}
	ctx->fdt=tree;
	ctx->services.spmi_arbiter=identity;
	ctx->services.context=shape;
	acpi_namespace_init(&ctx->namespace);
	qcom_spmi_acpi.dt_begin(scope,ctx);
	qcom_spmi_acpi.dt_describe(scope,ctx,fdt_path_offset(tree,"/arbiter"),0);
	acpi_namespace_free(&ctx->namespace);
	free(ctx);
	return !scope->error;
}

static int qcom_spmi_acpi_selftest(void){
	/* A byte constant for the length, then the buffer the driver parses: 26 bytes a bus. */
	static const uint8_t single[]={
		0x0a,26,
		0,1,1,0x03,0xff,0,0x04,0x00,0,5,0,0,0,0,32,0,0,1,0x0c,0x40,0x00,0x00,0x00,0x03,0x10,0x00,
	};
	static const uint8_t several[]={
		0x0a,52,
		0,1,0,0,0,0,0x01,0x80,0,0,0,0,0,0,0,0,0,2,0x0c,0x40,0x00,0x00,0x00,0x00,0x30,0x00,
		0,1,0,0,0,0,0x01,0x80,0,0,0,0,0,0,0,0,0,2,0x0c,0x40,0x00,0x00,0x00,0x00,0x30,0x00,
	};
	static const uint8_t unnamed[]={
		0x0a,26,
		0,1,0,0,0,0,0x01,0x80,0,0,0,0,0,0,0,0,0,1,0x0c,0x40,0x00,0x00,0x00,0x00,0x30,0x00,
	};
	static uint64_t tree[512];
	arbiter v7={.version=0x70000000,.features=1024|5U<<16|32U<<21};
	arbiter v8={.version=0x80000000,.features=0x180,.buses=2,.named=true};
	arbiter anonymous={.version=0x80000000,.features=0x180,.buses=2};
	aml_bytes scope;
	uint16_t pin=UINT16_MAX;
	passed=failed=0;
	check(generate(tree,sizeof(tree),&v7,&scope),"an arbiter which is its own bus is described");
	check(contains(&scope,single,sizeof(single)),"it has one bus, and its last channel is reserved");
	check(contains(&scope,"PMCF",4),"its PMICs are published");
	check(!spmi_pmic_interrupt_pin(tree,1,GPIO_PERIPH,0,&pin)&&!pin,"its PMIC interrupts have pins");
	aml_bytes_free(&scope);
	check(generate(tree,sizeof(tree),&v8,&scope),"an arbiter with two buses is described");
	check(contains(&scope,several,sizeof(several)),"it has two buses, without a reserved channel");
	check(contains(&scope,"PMCF",4),"the PMICs below its first bus are published");
	check(!spmi_pmic_interrupt_pin(tree,1,GPIO_PERIPH,0,&pin)&&!pin,"interrupts of the first bus have pins");
	check(spmi_pmic_interrupt_pin(tree,4,GPIO_PERIPH,0,&pin)!=0,"those of the second have none");
	aml_bytes_free(&scope);
	check(generate(tree,sizeof(tree),&anonymous,&scope),"an arbiter whose children name no registers is described");
	check(contains(&scope,unnamed,sizeof(unnamed)),"they are not taken for buses");
	check(!contains(&scope,"PMCF",4)&&spmi_pmic_interrupt_pin(tree,1,GPIO_PERIPH,0,&pin),"nor their PMICs published");
	aml_bytes_free(&scope);
	log_info("SPMI ACPI self test: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(qcom_spmi_acpi,"qcom-spmi-acpi","SPMI buses and PMICs for Windows",
	qcom_spmi_acpi_selftest,SELFTEST_DEFAULT);
