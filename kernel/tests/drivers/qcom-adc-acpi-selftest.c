// SPDX-License-Identifier: LGPL-3.0-or-later
#define TAG "qcom-adc-acpi-test"
#include<errno.h>
#include<stdint.h>
#include<libfdt.h>
#include<kernel/core/log.h>
#include<kernel/tests/selftest.h>
#include"../../drivers/sensors/adc/qcom-spmi-adc/adc-acpi.h"

static unsigned int passed,failed;

static void check(bool good,const char*message){
	if(good)passed++;
	else{
		failed++;
		log_error("FAIL: %s",message);
	}
}

static int add_channel(void*tree,int parent,const char*name,uint32_t reg){
	int node=parent<0?parent:fdt_add_subnode(tree,parent,name);
	if(node<0)return node;
	if(fdt_setprop_u32(tree,node,"reg",reg))return -1;
	if(fdt_setprop_string(tree,node,"label",name))return -1;
	return 0;
}

static int add_thermistor(void*tree,int parent,const char*name,uint32_t reg,bool gen4){
	int node;
	if(add_channel(tree,parent,name,reg))return -1;
	node=fdt_subnode_offset(tree,parent,name);
	if(node<0||fdt_setprop(tree,node,"qcom,ratiometric",NULL,0))return -1;
	if(gen4&&fdt_setprop(tree,node,"qcom,adc5-gen4",NULL,0))return -1;
	return 0;
}

static bool package_shape(const aml_bytes*bytes,unsigned int*elements,bool*ends_full_scale){
	size_t offset=1;
	unsigned int length_bytes;
	if(bytes->size<4||bytes->data[0]!=0x12)return false;
	length_bytes=bytes->data[1]>>6;
	offset+=1+length_bytes;
	if(offset>=bytes->size)return false;
	*elements=bytes->data[offset];
	*ends_full_scale=bytes->size>=3&&
		bytes->data[bytes->size-3]==0x0B&&
		bytes->data[bytes->size-2]==0xFF&&
		bytes->data[bytes->size-1]==0xFF;
	return true;
}

static void test_channel(void*tree,const char*name,unsigned int want_elements,bool want_full_scale,const char*message){
	aml_bytes bytes;
	unsigned int elements=0;
	bool full_scale=false;
	int node=fdt_path_offset(tree,name);
	aml_bytes_init(&bytes);
	check(node>=0&&qcom_adc_acpi_gen_channel(&bytes,tree,node),message);
	check(package_shape(&bytes,&elements,&full_scale),message);
	check(elements==want_elements,message);
	check(full_scale==want_full_scale,message);
	aml_bytes_free(&bytes);
}

static int qcom_adc_acpi_selftest(void){
	uint8_t tree[1024] __attribute__((aligned(8)));
	aml_bytes bytes;
	int adc;
	passed=failed=0;
	if(fdt_create_empty_tree(tree,sizeof(tree))||
	   add_thermistor(tree,0,"gen4_therm",0x74b,true)||
	   add_thermistor(tree,0,"gen3_therm",0x46,false)||
	   (adc=fdt_add_subnode(tree,0,"adc"))<0||
	   fdt_setprop_string(tree,adc,"compatible","qcom,spmi-adc5-gen4")||
	   add_thermistor(tree,fdt_path_offset(tree,"/adc"),"therm",0x2744,false)||
	   add_channel(tree,fdt_path_offset(tree,"/adc"),"usb_in",0x2711)||
	   add_channel(tree,fdt_path_offset(tree,"/adc"),"iin",0x2717)){
		log_error("cannot build the device tree");
		return EIO;
	}
	test_channel(tree,"/gen4_therm",13,true,"a gen4 thermistor carries its 16-bit ratiometric full scale");
	test_channel(tree,"/gen3_therm",12,false,"a gen3 thermistor keeps the shared full scale");
	test_channel(tree,"/adc/therm",12,false,"a gen4 ADC's own thermistor shares its full scale");
	aml_bytes_init(&bytes);
	check(qcom_adc_acpi_gen_channel(&bytes,tree,fdt_path_offset(tree,"/adc/usb_in"))&&
		memmem(bytes.data,bytes.size,(const uint8_t[]){0x01,0x0a,20},3),
		"a gen4 input voltage is one twentieth of what is measured");
	aml_bytes_free(&bytes);
	aml_bytes_init(&bytes);
	check(!qcom_adc_acpi_gen_channel(&bytes,tree,fdt_path_offset(tree,"/adc/iin"))&&!bytes.size,
		"a gen4 current is not published as a voltage");
	aml_bytes_free(&bytes);
	aml_bytes_init(&bytes);
	check(qcom_adc_acpi_gen_channel(&bytes,tree,fdt_path_offset(tree,"/adc/therm"))&&bytes.size>6&&
		memmem(bytes.data,bytes.size,(const uint8_t[]){0x0a,0x27},2),
		"a gen4 SID keeps the SPMI bus");
	aml_bytes_free(&bytes);
	log_info("Qualcomm ADC ACPI self test done: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(qcom_adc_acpi,"qcom-adc-acpi",
	"Qualcomm ADC channel packages for Windows",qcom_adc_acpi_selftest,
	SELFTEST_DEFAULT);
