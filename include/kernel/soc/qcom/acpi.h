/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_SOC_QCOM_ACPI_H
#define KERNEL_SOC_QCOM_ACPI_H

#include<kernel/firmware/acpi-dt.h>

typedef struct dsdt_rpmh_rail_id{
	char pmic;
	const char*kind;
	uint32_t index;
}dsdt_rpmh_rail_id;

extern const driver_acpi_ops qcom_bluetooth_acpi;
extern bool dsdt_rpmh_rail(const void*fdt,int regulator,dsdt_rpmh_rail_id*rail);
extern bool dsdt_rpmh_initial_mode(const void*fdt,int regulator,uint64_t*mode);
/* Whether this part's serial engines are numbered by GPI block and engine. */
extern bool gpi_numbers_engines(const void*fdt);
extern bool gpi_block_number(const void*fdt,int node,size_t*block);
#ifdef CONFIG_VIDEO_QCOM_CAMSS_PEP
#define DSDT_CAMERA_POWER 1
/* Return a PEP branch name only when its parent can produce the requested rate. */
extern const char*dsdt_qcom_camera_clock(const void*fdt,int provider,uint32_t id,uint32_t*rate,uint32_t*cbcr);
typedef struct dsdt_tlmm_pin{
	const char*function;
	uint16_t number;
	uint8_t mux,pull,drive;
}dsdt_tlmm_pin;
/* The pins of a state given to a peripheral, or those left to a GPIO consumer. No name is the first state. */
extern int dsdt_tlmm_state(const void*fdt,int node,const char*name,bool gpio,dsdt_tlmm_pin*pins,size_t capacity);
typedef struct dsdt_camera_pad{
	dsdt_tlmm_pin active,sleep;
}dsdt_camera_pad;
typedef struct dsdt_camera_clock{
	const char*name;
	uint32_t rate;
	int provider;
	uint32_t cbcr;
	unsigned index;
}dsdt_camera_clock;
typedef struct dsdt_camera_resource{
	enum{CAMERA_RAIL,CAMERA_CLOCK,CAMERA_DOMAIN,CAMERA_GCC,CAMERA_MCLK_AHB}type;
	const char*name;
	uint32_t value; /* Rail corner or GCC branch register. */
}dsdt_camera_resource;
typedef struct dsdt_camera_soc{
	const char*compatible;
	const char*gcc;
	uint32_t ahb,xo,mclk_ahb,hf_axi,titan,top_ahb;
	uint32_t phy_rate,pll_min_uv,pll_max_uv,analog_min_uv,analog_max_uv;
	const dsdt_camera_resource*resources;
	size_t count;
	bool(*keep_enabled)(const dsdt_camera_resource*resource);
}dsdt_camera_soc;
extern const dsdt_camera_soc dsdt_sm8750_camera;
typedef struct dsdt_camera_vote{
	char name[48];
	uint32_t uv;
	uint8_t type,mode;
}dsdt_camera_vote;
extern bool dsdt_camera_rail(const dsdt_rpmh_rail_id*rail,dsdt_camera_vote*vote);
/* A sensor's supply: an RPMh rail, or a switch on a pin, which has no rail name. */
typedef struct dsdt_camera_supply{
	dsdt_camera_vote rail;
	dsdt_tlmm_pin pin;
	bool high,keep;
}dsdt_camera_supply;
enum{CAMERA_VIO,CAMERA_VDIG,CAMERA_VANA,CAMERA_VAF,CAMERA_BOB,CAMERA_SUPPLIES};
#define CAMERA_CSUP_MASK ((1U<<CAMERA_VIO)|(1U<<CAMERA_VDIG)|(1U<<CAMERA_VANA)|(1U<<CAMERA_VAF))
/* Whether an enabled node beside consumer, and those compatible with except, names the supply. */
extern bool dsdt_supply_shared(const void*fdt,int supply,int consumer,const char*const*except,size_t count);
typedef struct dsdt_camera_phy{
	dsdt_camera_clock rx,timer;
	dsdt_camera_vote pll,analog;
}dsdt_camera_phy;
typedef struct dsdt_camera_gate{
	const char*name;
	uint32_t reg,rate,hwcg;
	int provider;
}dsdt_camera_gate;
typedef struct dsdt_camera_pipeline{
	uint64_t cpas_base,cpas_size;
	uint32_t min_ib,tfe_gdscr;
	const char*tfe_domain;
	dsdt_camera_gate fabric[11],tfe[6];
}dsdt_camera_pipeline;
typedef struct dsdt_camera_plan{
	const dsdt_camera_soc*soc;
	dsdt_camera_clock cci[3],mclk[8];
	unsigned buses,sensors;
	dsdt_camera_pad cci_pads[12],mclk_pads[8];
	size_t pad_count;
	/* By sensor clock. No bit in supplied is a sensor which the driver powers. */
	dsdt_camera_supply supplies[8][CAMERA_SUPPLIES];
	uint8_t supply_order[8][CAMERA_SUPPLIES];
	uint8_t supply_count[8];
	uint8_t supplied[8];
	int nodes[8]; /* The first sensor of each clock. */
	dsdt_camera_phy phy[6];
	unsigned receivers;
	dsdt_camera_pipeline pipeline;
}dsdt_camera_plan;
/* The PoFx components: the core, the sensor clocks, the receivers, the CCI, the fabric and the TFE if there
 * are any, and then one for the supplies of each sensor that the platform powers. */
header_func unsigned dsdt_camera_supply_component(const dsdt_camera_plan*plan,unsigned sensor){
	unsigned component=2U+plan->sensors+plan->receivers+(plan->pipeline.cpas_size?2U:0U);
	for(unsigned i=0;i<sensor;i++)component+=plan->supplied[i]!=0;
	return component;
}
extern bool dsdt_sm8750_camera_pipeline(const void*fdt,int cam,int cpas,int csid,int ife,
                                       dsdt_camera_pipeline*result);
extern bool dsdt_camera_power_plan(acpi_dt_context*context,dsdt_camera_plan*plan);
#endif
extern bool gpi_dma_engine(const void*fdt,const uint32_t*dmas,int length,size_t*block,uint32_t*engine);
extern bool dsdt_add_supply_ready(aml_bytes*device,const void*fdt,int node,const char*const*supplies,size_t count);

#define DSDT_NANOSIC_DEVICE "N803"
#define DSDT_NANOSIC_PATH "\\_SB.N803"
#define DSDT_NOVATEK_DEVICE "NTVT"
#define DSDT_NOVATEK_PATH "\\_SB.NTVT"
#define DSDT_BLUETOOTH_PATH "\\_SB.BTH0"
#define DSDT_FINGERPRINT_DEVICE "FPNT"
#define DSDT_FINGERPRINT_PATH "\\_SB.FPNT"
#define DSDT_FIRMWARE_PATH "\\_SB.SOCP"
#define DSDT_PMIC_GPIO_PATH DSDT_SYSTEM_BUS ".PM01"
#define SPMI_REGISTER_READ_METHOD "PREG"
#define SPMI_REGISTER_READ_PATH DSDT_SYSTEM_BUS ".PMAP.PREG"
#define SPMI_REGISTER_READ_DEVICE DSDT_SYSTEM_BUS ".PMAP"

extern int spmi_pmic_interrupt_pin(const void*fdt,uint32_t sid,uint32_t periph,uint32_t irq,uint16_t*pin);
extern void usb_add_port_capabilities(aml_bytes*port);
extern int pcie_qcppx_bridge(const void*fdt);
extern int pcie_qcppx_root_port(const void*fdt,int bridge);
extern int pcie_wcn_pmu(const void*fdt);

#endif
