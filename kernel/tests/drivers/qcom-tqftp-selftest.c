/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-tqftp-test"
#include<defines.h>
#include<errno.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/tests/selftest.h>
#include"../../drivers/soc/qcom/tqftp.h"

typedef struct tqftp_case{
	uint32_t node;
	const char*path;
	tqftp_access access;
	const char*name;
}tqftp_case;

static const tqftp_case cases[]={
	{0,"/readonly/firmware/image/wlanmdsp.mbn",TQFTP_FIRMWARE,"wlanmdsp.mbn"},
	{0,"/readonly/firmware/image/modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig",TQFTP_FIRMWARE,
		"modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig"},
	{10,"/readonly/vendor/firmware/cdsp.b00",TQFTP_FIRMWARE,"cdsp.b00"},
	{0,"/readwrite/server_check.txt",TQFTP_MEMORY,"0:/readwrite/server_check.txt"},
	{5,"/readwrite/server_check.txt",TQFTP_MEMORY,"5:/readwrite/server_check.txt"},
	{0,"/shared/server_info.txt",TQFTP_MEMORY,"/shared/server_info.txt"},
	{9,"/shared/server_info.txt",TQFTP_MEMORY,"/shared/server_info.txt"},
	/* The rest of the partitions, and what the vendor's server takes and we do not. */
	{0,"/readonly/persist/sensors/registry/registry/DIR",TQFTP_REFUSED,NULL},
	{0,"/readonly/vendor/etc/passwd",TQFTP_REFUSED,NULL},
	{0,"/readonly/vendor/firmware_mnt/image/a.mbn",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/verinfo/ver_info.txt",TQFTP_REFUSED,NULL},
	{0,"/readonly/dsp/adsp/a.so",TQFTP_REFUSED,NULL},
	{0,"/hlos/sensors/sns_reg_config",TQFTP_REFUSED,NULL},
	{0,"/ramdumps/a.bin",TQFTP_REFUSED,NULL},
	{0,"/etc/passwd",TQFTP_REFUSED,NULL},
	/* Names which are not plain. */
	{0,"",TQFTP_REFUSED,NULL},
	{0,"/",TQFTP_REFUSED,NULL},
	{0,"readwrite/a",TQFTP_REFUSED,NULL},
	{0,"wlanmdsp.mbn",TQFTP_REFUSED,NULL},
	{0,"/readwrite/",TQFTP_REFUSED,NULL},
	{0,"/readwrite",TQFTP_REFUSED,NULL},
	{0,"/readwritex/a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/../../persist/a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/./a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/.a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image//a",TQFTP_REFUSED,NULL},
	{0,"//readwrite/a",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a b",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a\\b",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a%2e",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a:b",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a\x1b[0m",TQFTP_REFUSED,NULL},
	{0,"/readwrite/\xc3\xa4",TQFTP_REFUSED,NULL},
	/* Dots inside of a name are nothing special. */
	{0,"/readwrite/a..b",TQFTP_MEMORY,"0:/readwrite/a..b"},
	/* Ourselves, a PCI device, and one nobody knows. */
	{1,"/readwrite/a",TQFTP_REFUSED,NULL},
	{7,"/readonly/firmware/image/wlanmdsp.mbn",TQFTP_REFUSED,NULL},
	{UINT32_MAX,"/shared/a",TQFTP_REFUSED,NULL},
};

static int qcom_tqftp_selftest(void){
	char path[TQFTP_PATH_MAX+8U],name[TQFTP_PATH_MAX];
	unsigned failed=0;
	for(size_t i=0;i<ARRAY_SIZE(cases);i++){
		const tqftp_case*c=&cases[i];
		tqftp_access access;
		memset(name,0,sizeof(name));
		access=tqftp_judge(c->node,c->path,name);
		if(access!=c->access||(c->name&&strcmp(name,c->name))){
			log_error("case %zu, node %u: %d '%s'",i,c->node,(int)access,name);
			failed++;
		}
	}
	/* The longest names there may be, and one more; a key has the number of the node before it. */
	memset(path,'a',sizeof(path));
	memcpy(path,"/shared/",8);
	path[TQFTP_PATH_MAX-1U]=0;
	if(tqftp_judge(0,path,name)!=TQFTP_MEMORY||strcmp(path,name))failed++,log_error("longest shared name");
	path[TQFTP_PATH_MAX-1U]='a',path[TQFTP_PATH_MAX]=0;
	if(tqftp_judge(0,path,name)!=TQFTP_REFUSED)failed++,log_error("overlong name");
	memcpy(path,"/readwrite/",11);
	path[TQFTP_PATH_MAX-1U]=0;
	if(tqftp_judge(0,path,name)!=TQFTP_REFUSED)failed++,log_error("a key which would be cut");
	path[TQFTP_PATH_MAX-3U]=0;
	if(tqftp_judge(0,path,name)!=TQFTP_MEMORY||strncmp(name,"0:",2)||strcmp(name+2,path))
		failed++,log_error("longest key");
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(qcom_tqftp,"qcom-tqftp","names a remote processor may ask for",qcom_tqftp_selftest,
	SELFTEST_DEFAULT);
