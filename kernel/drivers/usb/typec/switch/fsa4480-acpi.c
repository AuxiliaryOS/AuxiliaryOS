/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* FSA4480 switches between USB and analog audio of a vendor device tree (ASWn), one for each USB-C connector. */

#include<kernel/soc/qcom/acpi.h>
#ifndef ACPI_DT_HOST
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#endif

#define FSA4480_HID "CLFN0012"
#define FSA4480_DEFAULT_SPEED 400000

/* The vendor names the switch of the second connector its own way; _UID is the UCSI number of the connector. */
static const struct{
	const char*compatible;
	const char*device;
	unsigned connector;
}fsa4480_switches[]={
	{"qcom,fsa4480-i2c","ASW1",1},
	{"qcom,fsa4480-sub-i2c","ASW2",2},
};

static const driver_acpi_ops fsa4480_acpi;

static void fsa4480_add(aml_bytes*scope,acpi_dt_context*context,int node,const char*name,unsigned connector){
	aml_bytes device,resources;
	const char*dependencies[2];
	uint64_t address,speed;
	const void*fdt=context->fdt;
	int bus=acpi_dt_parent(fdt,node);
	const char*bus_path=bus>=0?acpi_namespace_lookup(&context->namespace,bus):NULL;
	if(!bus_path||acpi_dt_get_integer(fdt,node,"reg",&address)||address>0x7f){
		acpi_dt_warn("%s has no published I2C bus",fdt_get_name(fdt,node,NULL));
		return;
	}
	if(acpi_dt_get_integer(fdt,bus,"clock-frequency",&speed)||!speed||speed>UINT32_MAX)speed=FSA4480_DEFAULT_SPEED;
	aml_bytes_init(&resources);
	aml_gen_rd_i2c(&resources,(uint16_t)address,(uint32_t)speed,bus_path);
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",FSA4480_HID);
	aml_gen_name_integer(&device,"_UID",connector);
	aml_gen_name_integer(&device,"_STA",0x0f);
	dependencies[0]=bus_path;
	dependencies[1]=DSDT_FIRMWARE_PATH;
	dsdt_add_dependencies(&device,dependencies,ARRAY_SIZE(dependencies));
	aml_gen_current_resources(&device,&resources);
	aml_gen_device(scope,name,&device);
	acpi_dt_info("%s is %s at 0x%llx on %s",name,FSA4480_HID,(unsigned long long)address,bus_path);
	aml_bytes_free(&device);
	aml_bytes_free(&resources);
}

static void fsa4480_end(aml_bytes*scope,acpi_dt_context*context,size_t claimed){
	const void*fdt=context->fdt;
	if(!claimed)return;
	for(size_t i=0;i<ARRAY_SIZE(fsa4480_switches);i++){
		int node=acpi_dt_next_owned(context,&fsa4480_acpi,-1);
		while(node>=0&&(!acpi_dt_is_enabled(fdt,node)||
			fdt_node_check_compatible(fdt,node,fsa4480_switches[i].compatible)))
			node=acpi_dt_next_owned(context,&fsa4480_acpi,node);
		if(node>=0)fsa4480_add(scope,context,node,fsa4480_switches[i].device,fsa4480_switches[i].connector);
	}
}

static const driver_acpi_ops fsa4480_acpi={
	.dt_order=ACPI_DT_FSA4480,
	.dt_end=fsa4480_end,
};

static of_match fsa4480_matches[]={
	{"qcom,fsa4480-i2c",NULL},{"qcom,fsa4480-sub-i2c",NULL},{NULL,NULL},
};

ACPI_DRIVER_HOST(fsa4480_acpi,fsa4480_matches,true);
#ifndef ACPI_DT_HOST
static driver fsa4480_acpi_driver={
	.id="fsa4480-acpi",
	.name="FSA4480 USB-C Audio Switches",
	.of=fsa4480_matches,
	.acpi=&fsa4480_acpi,
	.features={.describe_only=true},
};
REGISTER_DRIVER(fsa4480_acpi_driver);
#endif
