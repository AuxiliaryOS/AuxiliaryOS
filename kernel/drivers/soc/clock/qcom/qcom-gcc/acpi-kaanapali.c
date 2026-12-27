/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Kaanapali clock branches the published devices ask for. */

#include<kernel/firmware/acpi-dt.h>
#include"acpi.h"

/*
 * Upstream and the vendor tree number the same branches differently, so each
 * row carries both: name, upstream index, vendor index, register, bit.
 */
#define KAANAPALI_GCC(X) \
	X(GCC_AGGRE_NOC_PCIE_AXI_CLK,0,0,0x52000,12) \
	X(GCC_AGGRE_UFS_PHY_AXI_CLK,1,1,0x770f0,0) \
	X(GCC_AGGRE_USB3_PRIM_AXI_CLK,2,3,0x39094,0) \
	X(GCC_CFG_NOC_USB3_PRIM_AXI_CLK,10,11,0x39090,0) \
	X(GCC_CNOC_PCIE_SF_AXI_CLK,11,12,0x52008,6) \
	X(GCC_DDRSS_PCIE_SF_QTB_CLK,12,13,0x52000,19) \
	X(GCC_DISP_HF_AXI_CLK,14,15,0x2701c,0) \
	X(GCC_PCIE_0_AUX_CLK,38,37,0x52008,3) \
	X(GCC_PCIE_0_CFG_AHB_CLK,40,39,0x52008,2) \
	X(GCC_PCIE_0_MSTR_AXI_CLK,41,40,0x52008,1) \
	X(GCC_PCIE_0_SLV_AXI_CLK,48,47,0x52008,0) \
	X(GCC_PCIE_0_SLV_Q2A_AXI_CLK,49,48,0x52008,5) \
	X(GCC_QUPV3_I2C_CORE_CLK,56,65,0x52008,8) \
	X(GCC_QUPV3_I2C_S0_CLK,57,66,0x52008,10) \
	X(GCC_QUPV3_I2C_S1_CLK,59,68,0x52008,11) \
	X(GCC_QUPV3_I2C_S2_CLK,61,70,0x52008,12) \
	X(GCC_QUPV3_I2C_S3_CLK,63,72,0x52008,13) \
	X(GCC_QUPV3_I2C_S4_CLK,65,74,0x52008,14) \
	X(GCC_QUPV3_I2C_S_AHB_CLK,67,76,0x52008,7) \
	X(GCC_QUPV3_WRAP1_S0_CLK,72,81,0x52008,22) \
	X(GCC_QUPV3_WRAP1_S1_CLK,74,83,0x52008,23) \
	X(GCC_QUPV3_WRAP1_S2_CLK,76,85,0x52008,24) \
	X(GCC_QUPV3_WRAP1_S3_CLK,78,87,0x52008,25) \
	X(GCC_QUPV3_WRAP1_S4_CLK,80,89,0x52008,26) \
	X(GCC_QUPV3_WRAP1_S5_CLK,82,91,0x52008,27) \
	X(GCC_QUPV3_WRAP1_S6_CLK,84,93,0x52008,28) \
	X(GCC_QUPV3_WRAP1_S7_CLK,86,95,0x52010,16) \
	X(GCC_QUPV3_WRAP2_S0_CLK,90,99,0x52010,4) \
	X(GCC_QUPV3_WRAP2_S1_CLK,92,101,0x52010,5) \
	X(GCC_QUPV3_WRAP2_S2_CLK,94,103,0x52010,6) \
	X(GCC_QUPV3_WRAP2_S3_CLK,96,105,0x52010,7) \
	X(GCC_QUPV3_WRAP2_S4_CLK,98,107,0x52010,8) \
	X(GCC_QUPV3_WRAP3_S0_CLK,105,114,0x52018,12) \
	X(GCC_QUPV3_WRAP3_S1_CLK,107,116,0x52018,13) \
	X(GCC_QUPV3_WRAP3_S2_CLK,109,118,0x52018,14) \
	X(GCC_QUPV3_WRAP3_S3_CLK,111,120,0x52018,15) \
	X(GCC_QUPV3_WRAP3_S4_CLK,113,122,0x52018,16) \
	X(GCC_QUPV3_WRAP3_S5_CLK,115,124,0x52018,17) \
	X(GCC_QUPV3_WRAP4_S0_CLK,119,128,0x52018,26) \
	X(GCC_QUPV3_WRAP4_S1_CLK,121,130,0x52018,27) \
	X(GCC_QUPV3_WRAP4_S2_CLK,123,132,0x52018,28) \
	X(GCC_QUPV3_WRAP4_S3_CLK,125,134,0x52018,29) \
	X(GCC_QUPV3_WRAP4_S4_CLK,127,136,0x52018,30) \
	X(GCC_QUPV3_WRAP_1_M_AXI_CLK,129,138,0x52008,20) \
	X(GCC_QUPV3_WRAP_1_S_AHB_CLK,130,139,0x52008,21) \
	X(GCC_QUPV3_WRAP_2_M_AHB_CLK,131,140,0x52010,2) \
	X(GCC_QUPV3_WRAP_2_S_AHB_CLK,132,141,0x52010,1) \
	X(GCC_QUPV3_WRAP_3_M_AHB_CLK,135,144,0x52018,8) \
	X(GCC_QUPV3_WRAP_3_S_AHB_CLK,136,145,0x52018,9) \
	X(GCC_QUPV3_WRAP_4_M_AHB_CLK,137,146,0x52018,22) \
	X(GCC_QUPV3_WRAP_4_S_AHB_CLK,138,147,0x52018,23) \
	X(GCC_SDCC2_AHB_CLK,139,148,0x14014,0) \
	X(GCC_SDCC2_APPS_CLK,140,149,0x14004,0) \
	X(GCC_UFS_PHY_AHB_CLK,145,154,0x77028,0) \
	X(GCC_UFS_PHY_AXI_CLK,146,155,0x77018,0) \
	X(GCC_UFS_PHY_ICE_CORE_CLK,148,158,0x7707c,0) \
	X(GCC_UFS_PHY_PHY_AUX_CLK,150,161,0x770bc,0) \
	X(GCC_UFS_PHY_RX_SYMBOL_0_CLK,152,164,0x77030,0) \
	X(GCC_UFS_PHY_RX_SYMBOL_1_CLK,154,166,0x770d8,0) \
	X(GCC_UFS_PHY_TX_SYMBOL_0_CLK,156,168,0x7702c,0) \
	X(GCC_UFS_PHY_UNIPRO_CORE_CLK,158,170,0x7706c,0) \
	X(GCC_USB30_PRIM_MASTER_CLK,160,173,0x39018,0) \
	X(GCC_USB30_PRIM_MOCK_UTMI_CLK,162,175,0x3902c,0) \
	X(GCC_USB30_PRIM_SLEEP_CLK,165,178,0x39028,0) \
	X(GCC_VIDEO_AXI0_CLK,172,185,0x32018,0) \
	X(GCC_VIDEO_AXI1_CLK,173,186,0x3202c,0)

#define UPSTREAM_BRANCH(_name,_upstream,_vendor,_offset,_bit) {_upstream,_offset,1U<<_bit},
#define VENDOR_BRANCH(_name,_upstream,_vendor,_offset,_bit) {_vendor,_offset,1U<<_bit},

static const acpi_clock_branch gcc_upstream[]={KAANAPALI_GCC(UPSTREAM_BRANCH)};
static const acpi_clock_branch gcc_vendor[]={KAANAPALI_GCC(VENDOR_BRANCH)};

/* Both bindings number these alike; only the vsync branch differs. */
#define KAANAPALI_DISPCC \
	{6,0x80c4,1U<<0},  /* DISP_CC_MDSS_AHB_CLK */ \
	{8,0x80c0,1U<<0},  /* DISP_CC_MDSS_AHB_SWI_CLK */ \
	{10,0x8044,1U<<0}, /* DISP_CC_MDSS_BYTE0_CLK */ \
	{13,0x8048,1U<<0}, /* DISP_CC_MDSS_BYTE0_INTF_CLK */ \
	{14,0x804c,1U<<0}, /* DISP_CC_MDSS_BYTE1_CLK */ \
	{17,0x8050,1U<<0}, /* DISP_CC_MDSS_BYTE1_INTF_CLK */ \
	{18,0x8074,1U<<0}, /* DISP_CC_MDSS_DPTX0_AUX_CLK */ \
	{21,0x805c,1U<<0}, /* DISP_CC_MDSS_DPTX0_LINK_CLK */ \
	{24,0x8064,1U<<0}, /* DISP_CC_MDSS_DPTX0_LINK_INTF_CLK */ \
	{25,0x806c,1U<<0}, /* DISP_CC_MDSS_DPTX0_PIXEL0_CLK */ \
	{62,0x8054,1U<<0}, /* DISP_CC_MDSS_ESC0_CLK */ \
	{64,0x8058,1U<<0}, /* DISP_CC_MDSS_ESC1_CLK */ \
	{67,0x8010,1U<<0}, /* DISP_CC_MDSS_MDP_CLK */ \
	{70,0x8020,1U<<0}  /* DISP_CC_MDSS_MDP_LUT_CLK */

static const acpi_clock_branch dispcc_upstream[]={KAANAPALI_DISPCC,{80,0x8040,1U<<0}};
static const acpi_clock_branch dispcc_vendor[]={KAANAPALI_DISPCC,{82,0x8040,1U<<0}};

/* The vote that keeps the GPU SMMU clocked, numbered alike too. */
static const acpi_clock_branch gpucc[]={
	{11,0x7000,1U<<0}, /* GPU_CC_GPU_SMMU_VOTE_CLK */
};

#define CONTROLLER(_compatible,_branches) {.compatible=_compatible,.branches=_branches,.count=ARRAY_SIZE(_branches)}

/* The vendor nodes get no upstream alias: their numbers would be read from the wrong table. */
static const acpi_clock_controller controllers[]={
	CONTROLLER("qcom,canoe-gcc",gcc_vendor),
	CONTROLLER("qcom,kaanapali-gcc",gcc_upstream),
	CONTROLLER("qcom,canoe-dispcc",dispcc_vendor),
	CONTROLLER("qcom,kaanapali-dispcc",dispcc_upstream),
	CONTROLLER("qcom,canoe-gpucc",gpucc),
	CONTROLLER("qcom,kaanapali-gpucc",gpucc),
};

const acpi_clock_soc acpi_clock_kaanapali={controllers,ARRAY_SIZE(controllers)};
