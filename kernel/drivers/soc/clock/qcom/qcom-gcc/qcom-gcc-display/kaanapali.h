#ifndef KERNEL_DRIVERS_SOC_CLOCK_QCOM_QCOM_GCC_DISPLAY_KAANAPALI_H
#define KERNEL_DRIVERS_SOC_CLOCK_QCOM_QCOM_GCC_DISPLAY_KAANAPALI_H

#include "../qcom-gcc-types.h"

static const qcom_gcc_rate kaanapali_disp_rates[]={
	{19200000U,0U,1U,0U,0U},
	/* AHB */
	{19200000U,0U,1U,0U,0U},
	{100000000U,6U,5U,0U,0U},
	{120000000U,6U,5U,0U,0U},
	{165000000U,6U,5U,0U,0U},
	{200000000U,6U,5U,0U,0U},
	{233333333U,6U,5U,0U,0U},
	{261666667U,6U,5U,0U,0U},
	{283333333U,6U,5U,0U,0U},
	/* MDP */
	{19200000U,0U,1U,0U,0U},
	{85714286U,1U,5U,0U,0U},
	{100000000U,1U,5U,0U,0U},
	{156000000U,1U,5U,0U,0U},
	{207000000U,1U,5U,0U,0U},
	{337000000U,1U,5U,0U,0U},
	{417000000U,1U,5U,0U,0U},
	{532000000U,1U,5U,0U,0U},
	{600000000U,1U,5U,0U,0U},
	{650000000U,1U,5U,0U,0U},
	/* Oscillator */
	{38400000U,2U,1U,0U,0U},
};
static const qcom_gcc_divider kaanapali_disp_dividers[]={
	{0},
};
static const qcom_gcc_pll_config kaanapali_disp_pll_configs[]={
	{.type=QCOM_PLL_TYPE_TAYCAN_ELU,.offset=0x0U,.l=0xdU,.cal_l=0x48U,.alpha=0x6492U,
		.config_ctl=0x25c400e7U,.config_ctl_hi=0x0a8062e0U,.config_ctl_hi1=0xf51dea20U,
		.user_ctl=0x8U,.user_ctl_hi=0x2U},
	{.type=QCOM_PLL_TYPE_TAYCAN_ELU,.offset=0x1000U,.l=0xfU,.cal_l=0x48U,.alpha=0xa000U,
		.config_ctl=0x25c400e7U,.config_ctl_hi=0x0a8062e0U,.config_ctl_hi1=0xf51dea20U,
		.user_ctl=0x8U,.user_ctl_hi=0x2U},
	{.type=QCOM_PLL_TYPE_PONGO_ELU,.offset=0x2000U,.l=0x493U,.cal_l=0x493U,
		.config_ctl=0x60000f68U,.config_ctl_hi=0x0001c808U,.config_ctl_hi2=0x040082f4U,
		.user_ctl=0x400U,.user_ctl_hi=0x00e50302U,.test_ctl_hi=0x0080c496U,
		.test_ctl_hi1=0x40100080U,.test_ctl_hi2=0x001001bcU,.test_ctl_hi3=0x002003d8U},
};
static const qcom_gcc_reg_init kaanapali_disp_inits[]={
	{0U,0xf000U,0x10U,0x10U},
	{0U,0xe064U,0x1U,0x1U},
	{0U,0xe05cU,0x1U,0x1U},
	{0U,0xc00cU,0x1U,0x1U},
	{0U,0xc008U,0x1U,0x1U},
};
/* Parents are shared: each root selects one group, each gate or divider one clock. */
static const qcom_gcc_parent_desc kaanapali_disp_parents[]={
	/* 0: crystal */
	{NULL,-1,0,0U},
	/* 1: DSI PHYs */
	{NULL,-1,0,0U},
	{NULL,-1,13,1U},
	{NULL,-1,12,2U},
	{NULL,-1,15,3U},
	{NULL,-1,14,4U},
	/* 6: DP 1 to 3 pixel */
	{NULL,-1,0,0U},
	{NULL,-1,11,3U},
	{NULL,-1,7,4U},
	{NULL,-1,9,6U},
	/* 10: DP 1 to 3 link */
	{NULL,-1,0,0U},
	{NULL,-1,6,2U},
	{NULL,-1,8,3U},
	{NULL,-1,10,4U},
	/* 14: external sync */
	{NULL,-1,0,0U},
	{NULL,-1,13,1U},
	{NULL,86,-1,2U},
	{NULL,-1,15,3U},
	/* 18: DP 0 pixel */
	{NULL,-1,0,0U},
	{NULL,-1,4,1U},
	{NULL,-1,5,2U},
	{NULL,-1,11,3U},
	{NULL,-1,7,4U},
	{NULL,-1,9,6U},
	/* 24: DSI escape */
	{NULL,-1,0,0U},
	{NULL,-1,12,2U},
	{NULL,-1,14,4U},
	/* 27: AHB */
	{NULL,-1,0,0U},
	{NULL,85,-1,4U},
	{NULL,85,-1,6U},
	/* 30: DP 0 link */
	{NULL,-1,0,0U},
	{NULL,-1,4,1U},
	{NULL,-1,6,2U},
	{NULL,-1,8,3U},
	{NULL,-1,10,4U},
	/* 35: MDP */
	{NULL,-1,0,0U},
	{NULL,84,-1,1U},
	{NULL,85,-1,4U},
	{NULL,85,-1,6U},
	/* 39: oscillator */
	{NULL,-1,0,0U},
	{NULL,86,-1,2U},
	/* 41: PLL2 reference */
	{NULL,-1,3,0U},
	/* 42: one clock each */
	{NULL,1,-1,0U},
	{NULL,3,-1,0U},
	{NULL,7,-1,0U},
	{NULL,9,-1,0U},
	{NULL,11,-1,0U},
	{NULL,12,-1,0U},
	{NULL,15,-1,0U},
	{NULL,16,-1,0U},
	/* 50 */
	{NULL,19,-1,0U},
	{NULL,22,-1,0U},
	{NULL,23,-1,0U},
	{NULL,26,-1,0U},
	{NULL,28,-1,0U},
	{NULL,31,-1,0U},
	{NULL,34,-1,0U},
	{NULL,35,-1,0U},
	{NULL,38,-1,0U},
	{NULL,40,-1,0U},
	/* 60 */
	{NULL,43,-1,0U},
	{NULL,46,-1,0U},
	{NULL,47,-1,0U},
	{NULL,50,-1,0U},
	{NULL,52,-1,0U},
	{NULL,54,-1,0U},
	{NULL,57,-1,0U},
	{NULL,58,-1,0U},
	{NULL,61,-1,0U},
	{NULL,63,-1,0U},
	/* 70 */
	{NULL,65,-1,0U},
	{NULL,68,-1,0U},
	{NULL,74,-1,0U},
	{NULL,76,-1,0U},
	{NULL,78,-1,0U},
	{NULL,81,-1,0U},
	{NULL,83,-1,0U},
};

#define KAANAPALI_DISP_GATE(_name,_reg,_check,_parent) \
	{.name=_name,.type=QCOM_CLK_BRANCH,.flags=QCOM_CLK_RATE_PARENT,.reg=_reg,.mask=BIT(0),.halt_reg=_reg, \
	 .halt_check=_check,.branch_mode=QCOM_BRANCH_MODE_STATUS2,.parent_start=_parent,.parent_count=1U}
#define KAANAPALI_DISP_ROOT(_name,_type,_flags,_reg,_mnd,_rate,_rates,_parent,_parents) \
	{.name=_name,.type=_type,.flags=QCOM_CLK_RATE_PARENT|(_flags),.reg=_reg,.shift=_mnd,.width=5U, \
	 .rate_start=_rate,.rate_count=_rates,.parent_start=_parent,.parent_count=_parents}
#define KAANAPALI_DISP_DIV(_name,_type,_flags,_reg,_parent) \
	{.name=_name,.type=_type,.flags=_flags,.reg=_reg,.width=4U,.parent_start=_parent,.parent_count=1U}
#define KAANAPALI_DISP_PLL(_name,_type,_flags,_reg,_parent) \
	{.name=_name,.type=QCOM_CLK_PLL,.flags=_flags,.reg=_reg,.shift=_type,.width=QCOM_PLL_ALPHA_WIDTH, \
	 .parent_start=_parent,.parent_count=1U}

static const qcom_gcc_clock_desc kaanapali_disp_clocks[87]={
	[0]=KAANAPALI_DISP_GATE("disp_cc_esync0_clk",0x80ccU,QCOM_BRANCH_HALT,42U),
	[1]=KAANAPALI_DISP_ROOT("disp_cc_esync0_clk_src",QCOM_CLK_RCG2_PIXEL,0,0x80d4U,16U,0U,1U,14U,4U),
	[2]=KAANAPALI_DISP_GATE("disp_cc_esync1_clk",0x80d0U,QCOM_BRANCH_HALT,43U),
	[3]=KAANAPALI_DISP_ROOT("disp_cc_esync1_clk_src",QCOM_CLK_RCG2_PIXEL,0,0x80ecU,16U,0U,1U,14U,4U),
	[4]={.name="disp_cc_mdss_accu_shift_clk",.type=QCOM_CLK_BRANCH,.reg=0xe060U,.mask=BIT(0),.halt_reg=0xe060U,
		.halt_check=QCOM_BRANCH_VOTED,.branch_mode=QCOM_BRANCH_MODE_STATUS2},
	[5]=KAANAPALI_DISP_GATE("disp_cc_mdss_ahb1_clk",0xa028U,QCOM_BRANCH_HALT,44U),
	[6]=KAANAPALI_DISP_GATE("disp_cc_mdss_ahb_clk",0x80c4U,QCOM_BRANCH_HALT,44U),
	[7]=KAANAPALI_DISP_ROOT("disp_cc_mdss_ahb_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x8378U,0U,1U,8U,27U,3U),
	[8]=KAANAPALI_DISP_GATE("disp_cc_mdss_ahb_swi_clk",0x80c0U,QCOM_BRANCH_HALT,45U),
	[9]=KAANAPALI_DISP_DIV("disp_cc_mdss_ahb_swi_div_clk_src",QCOM_CLK_DIV_RO,QCOM_CLK_RATE_PARENT,0x8374U,44U),
	[10]=KAANAPALI_DISP_GATE("disp_cc_mdss_byte0_clk",0x8044U,QCOM_BRANCH_HALT,46U),
	[11]=KAANAPALI_DISP_ROOT("disp_cc_mdss_byte0_clk_src",QCOM_CLK_RCG2_BYTE,0,0x8194U,0U,0U,1U,1U,5U),
	[12]=KAANAPALI_DISP_DIV("disp_cc_mdss_byte0_div_clk_src",QCOM_CLK_DIV,0,0x81acU,46U),
	[13]=KAANAPALI_DISP_GATE("disp_cc_mdss_byte0_intf_clk",0x8048U,QCOM_BRANCH_HALT,47U),
	[14]=KAANAPALI_DISP_GATE("disp_cc_mdss_byte1_clk",0x804cU,QCOM_BRANCH_HALT,48U),
	[15]=KAANAPALI_DISP_ROOT("disp_cc_mdss_byte1_clk_src",QCOM_CLK_RCG2_BYTE,0,0x81b0U,0U,0U,1U,1U,5U),
	[16]=KAANAPALI_DISP_DIV("disp_cc_mdss_byte1_div_clk_src",QCOM_CLK_DIV,0,0x81c8U,48U),
	[17]=KAANAPALI_DISP_GATE("disp_cc_mdss_byte1_intf_clk",0x8050U,QCOM_BRANCH_HALT,49U),
	[18]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx0_aux_clk",0x8074U,QCOM_BRANCH_HALT,50U),
	[19]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx0_aux_clk_src",QCOM_CLK_RCG2,0,0x8248U,0U,0U,1U,0U,1U),
	[20]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx0_crypto_clk",0x8068U,QCOM_BRANCH_VOTED,51U),
	[21]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx0_link_clk",0x805cU,QCOM_BRANCH_HALT,51U),
	[22]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx0_link_clk_src",QCOM_CLK_RCG2_BYTE,0,0x81fcU,0U,0U,1U,30U,5U),
	[23]=KAANAPALI_DISP_DIV("disp_cc_mdss_dptx0_link_div_clk_src",QCOM_CLK_DIV_RO,QCOM_CLK_RATE_PARENT,0x8214U,51U),
	[24]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx0_link_intf_clk",0x8064U,QCOM_BRANCH_HALT,52U),
	[25]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx0_pixel0_clk",0x806cU,QCOM_BRANCH_HALT,53U),
	[26]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx0_pixel0_clk_src",QCOM_CLK_RCG2_DP,0,0x8218U,16U,0U,1U,18U,6U),
	[27]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx0_pixel1_clk",0x8070U,QCOM_BRANCH_HALT,54U),
	[28]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx0_pixel1_clk_src",QCOM_CLK_RCG2_DP,0,0x8230U,16U,0U,1U,18U,6U),
	[29]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx0_usb_router_link_intf_clk",0x8060U,QCOM_BRANCH_HALT,52U),
	[30]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx1_aux_clk",0x8090U,QCOM_BRANCH_HALT,55U),
	[31]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx1_aux_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x82acU,0U,0U,1U,0U,1U),
	[32]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx1_crypto_clk",0x808cU,QCOM_BRANCH_VOTED,56U),
	[33]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx1_link_clk",0x8080U,QCOM_BRANCH_HALT,56U),
	[34]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx1_link_clk_src",QCOM_CLK_RCG2_BYTE,0,0x8290U,0U,0U,1U,10U,4U),
	[35]=KAANAPALI_DISP_DIV("disp_cc_mdss_dptx1_link_div_clk_src",QCOM_CLK_DIV_RO,QCOM_CLK_RATE_PARENT,0x82a8U,56U),
	[36]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx1_link_intf_clk",0x8088U,QCOM_BRANCH_HALT,57U),
	[37]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx1_pixel0_clk",0x8078U,QCOM_BRANCH_HALT,58U),
	[38]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx1_pixel0_clk_src",QCOM_CLK_RCG2_DP,0,0x8260U,16U,0U,1U,6U,4U),
	[39]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx1_pixel1_clk",0x807cU,QCOM_BRANCH_HALT,59U),
	[40]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx1_pixel1_clk_src",QCOM_CLK_RCG2_DP,0,0x8278U,16U,0U,1U,6U,4U),
	[41]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx1_usb_router_link_intf_clk",0x8084U,QCOM_BRANCH_HALT,57U),
	[42]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx2_aux_clk",0x80a8U,QCOM_BRANCH_HALT,60U),
	[43]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx2_aux_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x8310U,0U,0U,1U,0U,1U),
	[44]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx2_crypto_clk",0x80a4U,QCOM_BRANCH_VOTED,61U),
	[45]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx2_link_clk",0x809cU,QCOM_BRANCH_HALT,61U),
	[46]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx2_link_clk_src",QCOM_CLK_RCG2_BYTE,0,0x82c4U,0U,0U,1U,10U,4U),
	[47]=KAANAPALI_DISP_DIV("disp_cc_mdss_dptx2_link_div_clk_src",QCOM_CLK_DIV_RO,QCOM_CLK_RATE_PARENT,0x82dcU,61U),
	[48]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx2_link_intf_clk",0x80a0U,QCOM_BRANCH_HALT,62U),
	[49]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx2_pixel0_clk",0x8094U,QCOM_BRANCH_HALT,63U),
	[50]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx2_pixel0_clk_src",QCOM_CLK_RCG2_DP,0,0x82e0U,16U,0U,1U,6U,4U),
	[51]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx2_pixel1_clk",0x8098U,QCOM_BRANCH_HALT,64U),
	[52]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx2_pixel1_clk_src",QCOM_CLK_RCG2_DP,0,0x82f8U,16U,0U,1U,6U,4U),
	[53]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx3_aux_clk",0x80b8U,QCOM_BRANCH_HALT,65U),
	[54]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx3_aux_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x835cU,0U,0U,1U,0U,1U),
	[55]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx3_crypto_clk",0x80bcU,QCOM_BRANCH_VOTED,66U),
	[56]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx3_link_clk",0x80b0U,QCOM_BRANCH_HALT,66U),
	[57]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx3_link_clk_src",QCOM_CLK_RCG2_BYTE,0,0x8340U,0U,0U,1U,10U,4U),
	[58]=KAANAPALI_DISP_DIV("disp_cc_mdss_dptx3_link_div_clk_src",QCOM_CLK_DIV_RO,QCOM_CLK_RATE_PARENT,0x8358U,66U),
	[59]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx3_link_intf_clk",0x80b4U,QCOM_BRANCH_HALT,67U),
	[60]=KAANAPALI_DISP_GATE("disp_cc_mdss_dptx3_pixel0_clk",0x80acU,QCOM_BRANCH_HALT,68U),
	[61]=KAANAPALI_DISP_ROOT("disp_cc_mdss_dptx3_pixel0_clk_src",QCOM_CLK_RCG2_DP,0,0x8328U,16U,0U,1U,6U,4U),
	[62]=KAANAPALI_DISP_GATE("disp_cc_mdss_esc0_clk",0x8054U,QCOM_BRANCH_HALT,69U),
	[63]=KAANAPALI_DISP_ROOT("disp_cc_mdss_esc0_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x81ccU,0U,0U,1U,24U,3U),
	[64]=KAANAPALI_DISP_GATE("disp_cc_mdss_esc1_clk",0x8058U,QCOM_BRANCH_HALT,70U),
	[65]=KAANAPALI_DISP_ROOT("disp_cc_mdss_esc1_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x81e4U,0U,0U,1U,24U,3U),
	[66]=KAANAPALI_DISP_GATE("disp_cc_mdss_mdp1_clk",0xa004U,QCOM_BRANCH_HALT,71U),
	[67]={.name="disp_cc_mdss_mdp_clk",.type=QCOM_CLK_BRANCH,.flags=QCOM_CLK_NO_DISABLE|QCOM_CLK_RATE_PARENT,.reg=0x8010U,
		.mask=BIT(0),.halt_reg=0x8010U,.halt_check=QCOM_BRANCH_VOTED,.branch_mode=QCOM_BRANCH_MODE_STATUS2,
		.parent_start=71U,.parent_count=1U},
	/* Linux parks this root at registration; keep the rate the boot picture is scanned out with. */
	[68]=KAANAPALI_DISP_ROOT("disp_cc_mdss_mdp_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED|QCOM_CLK_RCG_NO_INIT_PARK,
		0x8164U,0U,9U,10U,35U,4U),
	[69]=KAANAPALI_DISP_GATE("disp_cc_mdss_mdp_lut1_clk",0xa014U,QCOM_BRANCH_VOTED,71U),
	[70]=KAANAPALI_DISP_GATE("disp_cc_mdss_mdp_lut_clk",0x8020U,QCOM_BRANCH_VOTED,71U),
	[71]=KAANAPALI_DISP_GATE("disp_cc_mdss_mdp_ss_ip_clk",0x8030U,QCOM_BRANCH_VOTED,71U),
	[72]=KAANAPALI_DISP_GATE("disp_cc_mdss_non_gdsc_ahb_clk",0xc004U,QCOM_BRANCH_VOTED,44U),
	[73]=KAANAPALI_DISP_GATE("disp_cc_mdss_pclk0_clk",0x8004U,QCOM_BRANCH_HALT,72U),
	[74]=KAANAPALI_DISP_ROOT("disp_cc_mdss_pclk0_clk_src",QCOM_CLK_RCG2_PIXEL,0,0x811cU,8U,0U,1U,1U,5U),
	[75]=KAANAPALI_DISP_GATE("disp_cc_mdss_pclk1_clk",0x8008U,QCOM_BRANCH_HALT,73U),
	[76]=KAANAPALI_DISP_ROOT("disp_cc_mdss_pclk1_clk_src",QCOM_CLK_RCG2_PIXEL,0,0x8134U,8U,0U,1U,1U,5U),
	[77]=KAANAPALI_DISP_GATE("disp_cc_mdss_pclk2_clk",0x800cU,QCOM_BRANCH_HALT,74U),
	[78]=KAANAPALI_DISP_ROOT("disp_cc_mdss_pclk2_clk_src",QCOM_CLK_RCG2_PIXEL,0,0x814cU,8U,0U,1U,1U,5U),
	[79]=KAANAPALI_DISP_GATE("disp_cc_mdss_vsync1_clk",0xa024U,QCOM_BRANCH_HALT,75U),
	[80]=KAANAPALI_DISP_GATE("disp_cc_mdss_vsync_clk",0x8040U,QCOM_BRANCH_HALT,75U),
	[81]=KAANAPALI_DISP_ROOT("disp_cc_mdss_vsync_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x817cU,0U,0U,1U,0U,1U),
	[82]=KAANAPALI_DISP_GATE("disp_cc_osc_clk",0x80c8U,QCOM_BRANCH_HALT,76U),
	[83]=KAANAPALI_DISP_ROOT("disp_cc_osc_clk_src",QCOM_CLK_RCG2,QCOM_CLK_RCG_SHARED,0x8104U,0U,19U,1U,39U,2U),
	[84]=KAANAPALI_DISP_PLL("disp_cc_pll0",QCOM_PLL_TYPE_TAYCAN_ELU,0,0x0U,0U),
	[85]=KAANAPALI_DISP_PLL("disp_cc_pll1",QCOM_PLL_TYPE_TAYCAN_ELU,0,0x1000U,0U),
	[86]=KAANAPALI_DISP_PLL("disp_cc_pll2",QCOM_PLL_TYPE_PONGO_ELU,QCOM_CLK_PLL_FIXED,0x2000U,41U),
};

#undef KAANAPALI_DISP_GATE
#undef KAANAPALI_DISP_ROOT
#undef KAANAPALI_DISP_DIV
#undef KAANAPALI_DISP_PLL

static const qcom_gcc_reset_desc kaanapali_disp_resets[3]={
	[0]={0x8000U,0U,0x0U,1U,0U,true},
	[1]={0xa000U,0U,0x0U,1U,0U,true},
	[2]={0xc000U,0U,0x0U,1U,0U,true},
};
static const qcom_gcc_gdsc_desc kaanapali_disp_gdscs[2]={
	[0]={.name="disp_cc_mdss_core_gdsc",.gdscr=0x9000U,
		.flags=QCOM_GDSC_RETAIN_FF|QCOM_GDSC_POLL_CFG|QCOM_GDSC_HW_TRIGGER,
		.pwrsts=QCOM_GDSC_PWRSTS_OFF|QCOM_GDSC_PWRSTS_ON,
		.en_rest_wait=2U,.en_few_wait=2U,.clk_dis_wait=15U,.parent=-1},
	[1]={.name="disp_cc_mdss_core_int2_gdsc",.gdscr=0xb000U,
		.flags=QCOM_GDSC_RETAIN_FF|QCOM_GDSC_POLL_CFG|QCOM_GDSC_HW_TRIGGER,
		.pwrsts=QCOM_GDSC_PWRSTS_OFF|QCOM_GDSC_PWRSTS_ON,
		.en_rest_wait=2U,.en_few_wait=2U,.clk_dis_wait=15U,.parent=-1},
};
static const uint32_t kaanapali_disp_gdsc_cxcs[]={
	0U,
};
static const uint16_t kaanapali_disp_gdsc_resets[]={
	0U,
};
static const qcom_gcc_profile kaanapali_disp_profile={
	.compatible="qcom,kaanapali-dispcc",
	.clocks=kaanapali_disp_clocks,.num_clocks=ARRAY_SIZE(kaanapali_disp_clocks),
	.parents=kaanapali_disp_parents,.num_parents=ARRAY_SIZE(kaanapali_disp_parents),
	.rates=kaanapali_disp_rates,.num_rates=ARRAY_SIZE(kaanapali_disp_rates),
	.dividers=kaanapali_disp_dividers,.num_dividers=ARRAY_SIZE(kaanapali_disp_dividers),
	.resets=kaanapali_disp_resets,.num_resets=ARRAY_SIZE(kaanapali_disp_resets),
	.gdscs=kaanapali_disp_gdscs,.num_gdscs=ARRAY_SIZE(kaanapali_disp_gdscs),
	.gdsc_cxcs=kaanapali_disp_gdsc_cxcs,
	.gdsc_resets=kaanapali_disp_gdsc_resets,
	.pll_configs=kaanapali_disp_pll_configs,.num_pll_configs=ARRAY_SIZE(kaanapali_disp_pll_configs),
	.inits=kaanapali_disp_inits,.num_inits=ARRAY_SIZE(kaanapali_disp_inits),
	.num_banks=1U,
};

/* The DP PHY inputs stay unnamed: the downstream node does not list them. */
static const char*const kaanapali_disp_downstream_inputs[16]={
	[0]="bi_tcxo",[1]="bi_tcxo_ao",[2]="iface",[3]="sleep_clk",
	[12]="dsi0_phy_pll_out_byteclk",[13]="dsi0_phy_pll_out_dsiclk",
	[14]="dsi1_phy_pll_out_byteclk",[15]="dsi1_phy_pll_out_dsiclk",
};

/* Downstream numbers two RSC gates after the pixel clocks, which moves the vsync clocks up. */
static const uint16_t kaanapali_disp_downstream_clocks[]={
	0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,
	20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,
	40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,
	60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,
	UINT16_MAX,UINT16_MAX,79,80,81,
};

static const qcom_gcc_binding kaanapali_disp_bindings[]={
	{
		.compatible="qcom,canoe-dispcc",
		.profile=&kaanapali_disp_profile,
		.input_names=kaanapali_disp_downstream_inputs,
		.num_input_names=ARRAY_SIZE(kaanapali_disp_downstream_inputs),
		.clock_ids=kaanapali_disp_downstream_clocks,
		.num_clock_ids=ARRAY_SIZE(kaanapali_disp_downstream_clocks),
		.subnode_compatible="qcom,canoe-dispcc_mx",
		.subnode_clock_name="disp_cc_mx_osc_clk",
		.subnode_clock=82U,
	},
};

#endif
