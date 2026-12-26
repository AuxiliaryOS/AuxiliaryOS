/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include<kernel/firmware/acpi-dt.h>
#include<stdio.h>

#define DSDT_UNSET_32 0xffffffffULL
#define DSDT_UNSET_64 0x0000000fffffffffULL

static uint64_t socinfo_address(acpi_dt_context*context,uint64_t unset){
	uint64_t address;
	if(!context->services.socinfo||context->services.socinfo(context->services.context,&address))return unset;
	return address;
}

static uint64_t chip_version(acpi_dt_context*context,uint64_t unset){
	uint32_t version;
	if(!context->services.chip_version||context->services.chip_version(context->services.context,&version))return unset;
	return version;
}

static uint64_t chip_version_major(acpi_dt_context*context,uint64_t unset){
	uint64_t version=chip_version(context,DSDT_UNSET_32);
	return version==DSDT_UNSET_32?unset:(version>>16)&0xffff;
}

static uint64_t chip_version_minor(acpi_dt_context*context,uint64_t unset){
	uint64_t version=chip_version(context,DSDT_UNSET_32);
	return version==DSDT_UNSET_32?unset:version&0xffff;
}

static uint64_t chip_family(acpi_dt_context*context,uint64_t unset){
	uint32_t family;
	if(!context->services.chip_family||context->services.chip_family(context->services.context,&family))return unset;
	return family;
}

#define FLASH_NOR 1
#define FLASH_SPI 6
#define FLASH_UFS 8
#define FLASH_QSPI_UFS 27
#define FLASH_QSPI_NVME 28
#define STOR_NVME 0
#define STOR_UFS 1
#define STOR_NORUFS 3

static const struct{
	uint32_t flash;
	uint64_t storage;
}boot_storage[]={
	{FLASH_QSPI_UFS,STOR_NORUFS},
	{FLASH_SPI,STOR_NVME},
	{FLASH_NOR,STOR_NVME},
	{FLASH_QSPI_NVME,STOR_NVME},
	{FLASH_UFS,STOR_UFS},
};

static uint64_t boot_device(acpi_dt_context*context,uint64_t unset){
	uint32_t flash;
	if(!context->services.boot_device||context->services.boot_device(context->services.context,&flash))return unset;
	for(size_t i=0;i<ARRAY_SIZE(boot_storage);i++)if(boot_storage[i].flash==flash)return boot_storage[i].storage;
	acpi_dt_warn("boot device %u not recognised; STOR left unset",flash);
	return unset;
}

/* SOSI must stay QWord-encoded: the chip info library scans the DSDT for it. */
static const struct{
	const char*name;
	uint64_t value;
	uint64_t(*resolve)(acpi_dt_context*context,uint64_t unset);
}globals[]={
	{"SOID",DSDT_UNSET_32,NULL},
	{"STOR",0xabcabcabULL,boot_device},
	{"SIDV",DSDT_UNSET_32,chip_version},
	{"SVMJ",0xffffULL,chip_version_major},
	{"SVMI",0xffffULL,chip_version_minor},
	{"SDFE",0xffffULL,chip_family},
	{"SIDM",DSDT_UNSET_64,NULL},
	{"SUFS",DSDT_UNSET_32,NULL},
	{"PUS3",DSDT_UNSET_32,NULL},
	{"SUS3",DSDT_UNSET_32,NULL},
	{"SIDT",DSDT_UNSET_32,NULL},
	{"SOSN",0xaaaaaaaabbbbbbbbULL,NULL},
	{"PLST",DSDT_UNSET_32,NULL},
	{"EMUL",DSDT_UNSET_32,NULL},
	{"SJTG",DSDT_UNSET_32,NULL},
	{"RMTB",0xaaaaaaaaULL,NULL},
	{"RMTX",0xbbbbbbbbULL,NULL},
	{"RFMB",0xccccccccULL,NULL},
	{"RFMS",0xddddddddULL,NULL},
	{"RFAB",0xeeeeeeeeULL,NULL},
	{"RFAS",0x77777777ULL,NULL},
	{"TCMA",0xdeadbeefULL,NULL},
	{"TCML",0xbeefdeadULL,NULL},
	{"SOSI",0xdeadbeefffffffffULL,socinfo_address},
	{"DPP0",0,NULL},
	{"CCST",0,NULL},
	{"HSFL",0,NULL},
	{"QUFN",0,NULL},
	{"PEPI",0,NULL},
};

/*
 * Every device's _SUB. Windows has nothing else to tell machines of one SoC
 * apart by, and their driver extensions carry tuning that must not reach
 * another machine: the code comes from what the tree says of the machine, its
 * sound card and its speaker amplifiers. Panels are left out, as one model
 * comes with several. Packages list these codes: a changed formula breaks them.
 */
#define SUBSYSTEM_UNKNOWN "QCOM0000"
#define SUBSYSTEM_AMPLIFIERS_MAX 16

/* CRC-32 as in zlib, bit by bit: this file also builds on a host. */
static uint32_t subsystem_crc(uint32_t crc,const uint8_t*data,int length){
	crc=~crc;
	for(int i=0;i<length;i++){
		crc^=data[i];
		for(int bit=0;bit<8;bit++)crc=(crc>>1)^((crc&1)?0xedb88320U:0);
	}
	return ~crc;
}

static uint32_t subsystem_add(uint32_t crc,const void*fdt,int node,const char*property){
	int length;
	const uint8_t*value=fdt_getprop(fdt,node,property,&length);
	if(!value||length<=0)return crc;
	crc=subsystem_crc(crc,value,length);
	acpi_dt_info("%s of %s, %d bytes: %08x",property,node?fdt_get_name(fdt,node,NULL):"/",length,crc);
	return crc;
}

static uint32_t subsystem_add_cards(uint32_t crc,const void*fdt,size_t*count){
	for(int node=fdt_next_node(fdt,-1,NULL);node>=0;node=fdt_next_node(fdt,node,NULL)){
		if(!acpi_dt_compatible_contains(fdt,node,"asoc-snd")&&!acpi_dt_compatible_contains(fdt,node,"sndcard"))continue;
		if(!acpi_dt_is_enabled(fdt,node))continue;
		crc=subsystem_add(crc,fdt,node,fdt_getprop(fdt,node,"qcom,model",NULL)?"qcom,model":"model");
		(*count)++;
	}
	return crc;
}

static uint32_t subsystem_address(const void*fdt,int node){
	int length;
	const uint32_t*reg=fdt_getprop(fdt,node,"reg",&length);
	return reg&&length>=(int)sizeof(*reg)?fdt32_to_cpu(*reg):0;
}

/* By address, and as in the tree where two buses use the same one. */
static uint32_t subsystem_add_amplifiers(uint32_t crc,acpi_dt_context*context,size_t*found){
	int nodes[SUBSYSTEM_AMPLIFIERS_MAX];
	size_t count=0;
	for(size_t i=0;i<context->owner_count;i++){
		const driver_acpi_ops*ops=context->owners[i].ops;
		if(!ops||!ops->speaker_amplifier)continue;
		for(int node=acpi_dt_next_matching(context,ops,-1);node>=0;node=acpi_dt_next_matching(context,ops,node)){
			uint32_t address=subsystem_address(context->fdt,node);
			size_t at=0;
			while(at<count&&nodes[at]!=node)at++;
			if(at<count)continue;
			if(count==ARRAY_SIZE(nodes)){
				acpi_dt_warn("%s is past the %u amplifiers the subsystem id counts",
					fdt_get_name(context->fdt,node,NULL),(unsigned)ARRAY_SIZE(nodes));
				continue;
			}
			for(at=count++;at;at--){
				uint32_t before=subsystem_address(context->fdt,nodes[at-1]);
				if(before<address||(before==address&&nodes[at-1]<node))break;
				nodes[at]=nodes[at-1];
			}
			nodes[at]=node;
		}
	}
	for(size_t i=0;i<count;i++){
		crc=subsystem_add(crc,context->fdt,nodes[i],"compatible");
		crc=subsystem_add(crc,context->fdt,nodes[i],"reg");
	}
	*found=count;
	return crc;
}

static void subsystem_id(acpi_dt_context*context,char*text,size_t size){
	static const char*const machine[]={"qcom,msm-id","qcom,board-id","compatible","model"};
	const void*fdt=context->fdt;
	size_t cards=0,amplifiers=0;
	uint32_t crc=0;
	snprintf(text,size,SUBSYSTEM_UNKNOWN);
	if(!fdt_getprop(fdt,0,"compatible",NULL)||!fdt_getprop(fdt,0,"model",NULL)){
		acpi_dt_warn("the tree does not name the machine; its subsystem id stays %s",text);
		return;
	}
	for(size_t i=0;i<ARRAY_SIZE(machine);i++)crc=subsystem_add(crc,fdt,0,machine[i]);
	crc=subsystem_add_cards(crc,fdt,&cards);
	crc=subsystem_add_amplifiers(crc,context,&amplifiers);
	/* A kernel without the amplifiers' driver must not come up with a code of its own. */
	if(cards&&!amplifiers){
		acpi_dt_warn("no driver knows an amplifier of the sound card; the subsystem id stays %s",text);
		return;
	}
	snprintf(text,size,"QCOM%04X",(unsigned)((crc&0xffff)?:0xffff));
	acpi_dt_info("subsystem id %s",text);
}

static const struct{
	const char*name;
	const char*value;
}global_strings[]={
	{"SIDS","000000000000000"},
	{"SFES","000000000000000"},
};

void qcom_acpi_globals(aml_bytes*scope,acpi_dt_context*context){
	char subsystem[sizeof(SUBSYSTEM_UNKNOWN)];
	subsystem_id(context,subsystem,sizeof(subsystem));
	aml_gen_name_string8(scope,"PSUB",subsystem);
	for(size_t i=0;i<ARRAY_SIZE(global_strings);i++)aml_gen_name_string8(scope,global_strings[i].name,global_strings[i].value);
	for(size_t i=0;i<ARRAY_SIZE(globals);i++){
		if(globals[i].resolve)aml_gen_name_qword(scope,globals[i].name,globals[i].resolve(context,globals[i].value));
		else aml_gen_name_integer(scope,globals[i].name,globals[i].value);
	}
}
