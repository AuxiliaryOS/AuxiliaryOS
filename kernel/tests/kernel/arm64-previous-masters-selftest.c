/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "previous-masters-test"
#include<crc.h>
#include<defines.h>
#include<errno.h>
#include<string.h>
#include<libfdt.h>
#include<kernel/core/log.h>
#include<kernel/soc/cpu.h>
#include<kernel/core/driver.h>
#include<kernel/task/sync.h>
#include<kernel/time/timer.h>
#include<kernel/tests/selftest.h>
#include"../../arch/arm64/cpu/previous-masters.h"

#define SPE (UINT64_C(1)<<32)
#define TRBE (UINT64_C(1)<<44)
#define OWNED_ABOVE BIT(4)

static unsigned passed,failed;

static void check(bool ok,const char*what){
	if(ok)passed++;
	else failed++,log_error("FAIL: %s",what);
}

static uint64_t fake_regs[PREVIOUS_PROFILE_LIMIT+1];
static unsigned fake_reads[PREVIOUS_PROFILE_LIMIT+1];

static uint64_t fake_read(previous_sysreg reg){
	fake_reads[reg]++;
	return fake_regs[reg];
}

static bool traces(uint64_t features,uint64_t trace_id,uint64_t trace_limit,uint64_t profile_id,uint64_t profile_limit){
	memset(fake_reads,0,sizeof(fake_reads));
	fake_regs[PREVIOUS_DEBUG_FEATURES]=features;
	fake_regs[PREVIOUS_TRACE_ID]=trace_id;
	fake_regs[PREVIOUS_TRACE_LIMIT]=trace_limit;
	fake_regs[PREVIOUS_PROFILE_ID]=profile_id;
	fake_regs[PREVIOUS_PROFILE_LIMIT]=profile_limit;
	return previous_cpu_traces(fake_read);
}

static void buffers(void){
	check(!traces(0,0,1,0,1)&&!fake_reads[PREVIOUS_TRACE_ID]&&!fake_reads[PREVIOUS_TRACE_LIMIT]&&
		!fake_reads[PREVIOUS_PROFILE_ID]&&!fake_reads[PREVIOUS_PROFILE_LIMIT],
		"a CPU without the buffers is asked for its features only");
	check(!traces(TRBE|SPE,0,0x1000,0,0x1000),"buffers that are off write nothing");
	check(traces(TRBE|SPE,0,0x1001,0,0),"a trace buffer that is on is found");
	check(traces(TRBE|SPE,0,0,0,0x1001),"a profiling buffer that is on is found");
	check(traces(SPE,0,0,0,1)&&!fake_reads[PREVIOUS_TRACE_ID],"each buffer is asked for by its own feature");
	check(!traces(TRBE|SPE,OWNED_ABOVE,1,OWNED_ABOVE,1)&&!fake_reads[PREVIOUS_TRACE_LIMIT]&&
		!fake_reads[PREVIOUS_PROFILE_LIMIT],"a buffer of a higher exception level is not touched");
	check(!traces(2*TRBE|6*SPE,0,0,0,0),"the latest versions known are asked");
	check(traces(3*TRBE,0,0,0,0)&&traces(7*SPE,0,0,0,0),"a later version counts as on");
}

static size_t tracing_cpu;
static unsigned asked[ARRAYLEN(cpus_virt_map)];

static uint64_t one_cpu_read(previous_sysreg reg){
	size_t index=cpu_get_current()->index;
	if(reg==PREVIOUS_DEBUG_FEATURES){
		asked[index]++;
		return TRBE;
	}
	return reg==PREVIOUS_TRACE_LIMIT&&index==tracing_cpu;
}

static void every_cpu(void){
	size_t last=0;
	bool all=true;
	tracing_cpu=SIZE_MAX;
	memset(asked,0,sizeof(asked));
	check(!previous_cpus_check(one_cpu_read),"no CPU traces");
	for(size_t i=0;i<ARRAYLEN(cpus_virt_map);i++){
		bool running=cpus_virt_map[i]&&cpus_virt_map[i]->status==CPU_RUNNING;
		if(running)last=i;
		all&=asked[i]==(running?1U:0U);
	}
	check(all,"every running CPU is asked once, on that CPU");
	tracing_cpu=last;
	check(previous_cpus_check(one_cpu_read)!=NULL,"one CPU that traces is enough");
}

static completion late_go,late_gone;

/* A CPU that has both buffers off, and says so only when it is let go. */
static uint64_t late_read(previous_sysreg reg){
	if(reg==PREVIOUS_DEBUG_FEATURES){
		wait_for_completion_uninterruptible(&late_go);
		complete(&late_gone);
	}
	return 0;
}

static void late_cpu(void){
	const char*why;
	uint64_t began;
	completion_init(&late_go,"previous-late-go");
	completion_init(&late_gone,"previous-late-gone");
	began=timer_read_milliseconds();
	why=previous_cpus_check(late_read);
	began=timer_read_milliseconds()-began;
	check(why&&!late_gone.done,"a CPU that does not answer in time is not waited for");
	check(began<2000U,"and all of them together no longer than one");
	complete_all(&late_go);
	check(!selftest_wait_completion(&late_gone),"its answer still comes, to nobody");
	check(!previous_cpus_check(late_read),"and it can be asked again");
}

static const struct remote_node{
	const char*name;
	bool enabled;
}remote_nodes[]={
	{"serial@1000",true},{"remoteproc@2000",true},{"remoteproc-dsp@3000",true},{"pronto@4000",true},{"remoteproc@5000",false},
};
static previous_remote remote_state[ARRAY_SIZE(remote_nodes)];
static unsigned remote_asked[ARRAY_SIZE(remote_nodes)];

static previous_remote fake_look(fdt tree,int node){
	const char*name=fdt_get_name(tree,node,NULL);
	for(size_t i=0;i<ARRAY_SIZE(remote_nodes);i++)if(!strcmp(name,remote_nodes[i].name)){
		remote_asked[i]++;
		return remote_state[i];
	}
	return PREVIOUS_REMOTE_NONE;
}

static bool remotes_wait(fdt tree,previous_remote first,previous_remote second,previous_remote third){
	memset(remote_asked,0,sizeof(remote_asked));
	remote_state[0]=PREVIOUS_REMOTE_NONE;
	remote_state[1]=first,remote_state[2]=second,remote_state[3]=third;
	remote_state[4]=PREVIOUS_REMOTE_RUNNING;
	return previous_remotes_check(tree,fake_look)!=NULL;
}

/* The nodes' phandles count from 1, in their order. */
#define SERIAL 1U
#define REMOTE 2U
#define REMOTE_DSP 3U
#define REMOTE_DISABLED 5U
#define ALL PREVIOUS_REMOTE_CONTAINED
#define OFFLINE PREVIOUS_REMOTE_LISTED_OFFLINE
#define ATTACHED PREVIOUS_REMOTE_LISTED_ATTACHED
#define RUNNING PREVIOUS_REMOTE_LISTED_RUNNING

#define V PREVIOUS_REMOTES_VERSION

/* Writes version, count and what follows, with the checksum after them; spoil changes one bit of that. */
static bool list_write(fdt tree,const uint32_t*cells,size_t count,uint32_t spoil){
	fdt32_t raw[20]={0};
	size_t size=(MIN(count,(size_t)2)+(count>1?1U+count-2U:0U))*sizeof(*raw);
	int chosen=fdt_path_offset(tree,"/chosen");
	for(size_t i=0;i<count;i++)raw[i<2?i:i+1]=cpu_to_fdt32(cells[i]);
	if(count>1)raw[2]=cpu_to_fdt32(crc32_update(0,(const uint8_t*)raw,size)^spoil);
	return chosen>=0&&!fdt_setprop(tree,chosen,PREVIOUS_REMOTES_PROP,raw,(int)size);
}

/* Whether REMOTE, which has no driver, is refused with this list; the others are stopped. */
static bool list_refused(fdt tree,const uint32_t*cells,size_t count){
	if(!list_write(tree,cells,count,0)){
		check(false,"write a list of remote processors");
		return false;
	}
	return remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_STOPPED,PREVIOUS_REMOTE_STOPPED);
}
#define REFUSED(...) list_refused(tree,(const uint32_t[]){__VA_ARGS__},ARRAY_SIZE(((const uint32_t[]){__VA_ARGS__})))

static void listed(fdt tree){
	check(!REFUSED(V,1,REMOTE,RUNNING,ALL),"one without a driver passes when listed as contained");
	check(!REFUSED(V,1,REMOTE,ATTACHED,ALL),"so does one the previous system only attached to");
	check(!REFUSED(V,1,REMOTE,OFFLINE,ALL),"and one it did not start");
	for(unsigned bit=0;bit<4;bit++){
		check(REFUSED(V,1,REMOTE,RUNNING,ALL&~BIT(bit)),"each fact must be confirmed");
		check(REFUSED(V,1,REMOTE,OFFLINE,ALL&~BIT(bit)),"offline does not make up for a fact");
	}
	check(REFUSED(V,1,REMOTE,ATTACHED,0),"attached without flags is refused");
	check(REFUSED(V,1,REMOTE,RUNNING,ALL|BIT(4)),"an unknown flag is refused");
	check(REFUSED(V,1,REMOTE,3,ALL),"an unknown state is refused");
	check(REFUSED(V,0),"one that is not listed is refused");
	check(REFUSED(V,1,REMOTE_DSP,RUNNING,ALL),"a list of others does not help");
	check(REFUSED(0,1,REMOTE,RUNNING,ALL),"a list that could not be made is refused");
	check(REFUSED(V+1,1,REMOTE,RUNNING,ALL),"a version not known here is refused");
	check(REFUSED(V),"a list without a count is refused");
	check(REFUSED(V,2,REMOTE,RUNNING,ALL),"a list shorter than its count is refused");
	check(!REFUSED(V,1,REMOTE,RUNNING,ALL,0,0,0,0,0,0),"room left for more remotes is passed");
	check(REFUSED(V,1,REMOTE,RUNNING,ALL,0,0,0,0,0,1),"room that is not empty is refused");
	check(REFUSED(V,1,REMOTE,RUNNING,ALL,REMOTE_DSP,OFFLINE,0),"an entry beyond the count is refused");
	check(REFUSED(V,1,REMOTE,RUNNING,ALL,0),"room for a part of an entry is refused");
	check(REFUSED(0,0,0,0,0,0,0,0),"room that was never filled is refused");
	check(REFUSED(V,2,REMOTE,OFFLINE,ALL,REMOTE,RUNNING,ALL),"a remote listed twice is refused");
	check(REFUSED(V,2,REMOTE,RUNNING,ALL,99,OFFLINE,ALL),"a remote the tree does not have is refused");
	check(REFUSED(V,2,REMOTE,RUNNING,ALL,SERIAL,RUNNING,0),"a listed one counts whatever its node is called");
	check(REFUSED(V,2,REMOTE,RUNNING,ALL,REMOTE_DISABLED,OFFLINE,ALL),"a listed one is asked even if the tree disables it");
	check(!REFUSED(V,2,REMOTE,RUNNING,ALL,REMOTE_DSP,RUNNING,0),"a remote started again here needs no flags");
	check(!REFUSED(V,1,REMOTE,RUNNING,ALL)&&
		remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_RUNNING,PREVIOUS_REMOTE_STOPPED),
		"a list does not speak for a driver that says running");
	const uint32_t off[]={V,2,REMOTE,RUNNING,ALL,REMOTE_DSP,OFFLINE,0},ran[]={V,2,REMOTE,RUNNING,ALL,REMOTE_DSP,RUNNING,ALL},
		held[]={V,2,REMOTE,RUNNING,ALL,REMOTE_DSP,ATTACHED,ALL},missing[]={V,1,REMOTE,RUNNING,ALL};
	check(list_write(tree,off,ARRAY_SIZE(off),0)&&
		!remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_OFF,PREVIOUS_REMOTE_STOPPED),
		"one its driver reads as off passes if the list says so too");
	check(list_write(tree,ran,ARRAY_SIZE(ran),0)&&
		remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_OFF,PREVIOUS_REMOTE_STOPPED),
		"but not if it ran at the jump, whatever its flags");
	check(list_write(tree,held,ARRAY_SIZE(held),0)&&
		remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_OFF,PREVIOUS_REMOTE_STOPPED),
		"nor if the firmware had started it");
	check(list_write(tree,missing,ARRAY_SIZE(missing),0)&&
		remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_OFF,PREVIOUS_REMOTE_STOPPED),
		"nor if the list does not have it");
	check(list_write(tree,ran,ARRAY_SIZE(ran),0)&&
		!remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_STOPPED,PREVIOUS_REMOTE_STOPPED),
		"one its driver here stopped passes though it ran at the jump");
	const uint32_t good[]={V,1,REMOTE,RUNNING,ALL};
	check(list_write(tree,good,ARRAY_SIZE(good),1)&&
		remotes_wait(tree,PREVIOUS_REMOTE_NONE,PREVIOUS_REMOTE_STOPPED,PREVIOUS_REMOTE_STOPPED),
		"a list that does not match its checksum is refused");
}

/* A tree of one node under /soc, and a list of no remote processors. */
static int one_node(fdt tree,size_t size,const char*name){
	const uint32_t none[]={V,0};
	int soc;
	if(fdt_create_empty_tree(tree,(int)size)||fdt_add_subnode(tree,0,"chosen")<0||
		!list_write(tree,none,ARRAY_SIZE(none),0)||(soc=fdt_add_subnode(tree,0,"soc"))<0)return -1;
	return fdt_add_subnode(tree,soc,name);
}

/* Binds only the node below, which no board has, and never starts one. */
static int no_probe(device*dev){
	(void)dev;
	return ENODEV;
}
static of_match remote_matches[]={{"auxiliaryos,previous-masters-test",NULL},{NULL,NULL}};
static driver remote_driver={
	.id="previous-masters-test",.name="previous masters test remote processor",.type=DRIVER_REMOTEPROC,
	.probe=no_probe,.of=remote_matches,
};
REGISTER_DRIVER(remote_driver);

/* Whatever a node is called: a remote processor by its driver, by what it is compatible with, or by its channel. */
static void described(void){
	static uint64_t storage[128];
	static const char pas[]="vendor,chip-adsp-pas",two[]="vendor,chip-dsp\0vendor,dsp-pil",info[]="vendor,pil-reloc-info",
		loader[]="qcom,pil-tz-generic",older[]="vendor,pil-dsp-v1",driven[]="auxiliaryos,previous-masters-test";
	fdt tree=storage;
	int node;
	node=one_node(tree,sizeof(storage),"dsp@1000");
	check(node>=0&&!previous_remotes_check(tree,fake_look),"a node that says nothing of a remote processor is passed");
	check(node>=0&&!fdt_setprop(tree,node,"compatible",info,sizeof(info))&&!previous_remotes_check(tree,fake_look),
		"nor does one that only speaks of them");
	check(node>=0&&!fdt_setprop(tree,node,"compatible",pas,sizeof(pas))&&previous_remotes_check(tree,fake_look),
		"one of another name is found by its compatible");
	check(node>=0&&!fdt_setprop(tree,node,"compatible",two,sizeof(two))&&previous_remotes_check(tree,fake_look),
		"by any of them");
	check(node>=0&&!fdt_setprop(tree,node,"compatible",loader,sizeof(loader))&&previous_remotes_check(tree,fake_look)&&
		!fdt_setprop(tree,node,"compatible",older,sizeof(older))&&previous_remotes_check(tree,fake_look),
		"also when the kind comes first");
	check(node>=0&&!fdt_setprop(tree,node,"compatible",driven,sizeof(driven))&&previous_remotes_check(tree,fake_look),
		"and by a driver for remote processors that has not started it, whatever the words");
	node=one_node(tree,sizeof(storage),"dsp@1000");
	check(node>=0&&fdt_add_subnode(tree,node,"glink-edge")>=0&&previous_remotes_check(tree,fake_look),
		"or by the channel to it");
}

/* A device that runs firmware, of which the tree tells nothing more, and each thing that it may tell. */
static void unclear(void){
	static uint64_t storage[128];
	const fdt32_t cell=cpu_to_fdt32(7),place[]={cpu_to_fdt32(0x1000),cpu_to_fdt32(0x100)};
	fdt tree=storage;
	int node=one_node(tree,sizeof(storage),"dsp@1000"),bank;
	bool made=node>=0&&!fdt_setprop(tree,node,"reg",place,sizeof(place));
	check(made&&!previous_firmware_unclear(tree,node),"a device without firmware is not shown");
	made=made&&!fdt_setprop(tree,node,"fw-pas-id",&cell,sizeof(cell));
	check(made&&previous_firmware_unclear(tree,node),"one that has some, and nothing else, is");
	check(made&&!fdt_setprop(tree,node,"memory-region",&cell,sizeof(cell))&&!previous_firmware_unclear(tree,node)&&
		!fdt_delprop(tree,node,"memory-region"),"not with memory of its own");
	check(made&&!fdt_setprop(tree,node,"iommus",&cell,sizeof(cell))&&!previous_firmware_unclear(tree,node)&&
		!fdt_delprop(tree,node,"iommus"),"nor behind an IOMMU");
	made=made&&(bank=fdt_add_subnode(tree,node,"bank"))>=0&&!fdt_setprop(tree,bank,"iommus",&cell,sizeof(cell));
	check(made&&!previous_firmware_unclear(tree,node),"whose streams may be told below it");
	node=one_node(tree,sizeof(storage),"remoteproc@1000");
	check(node>=0&&!fdt_setprop(tree,node,"reg",place,sizeof(place))&&
		!fdt_setprop(tree,node,"firmware-name",&cell,sizeof(cell))&&!previous_firmware_unclear(tree,node),
		"and a remote processor is asked for elsewhere");
}

static bool fake_driver;

static bool fake_driven(fdt tree,int node){
	(void)tree,(void)node;
	return fake_driver;
}

/* An engine at phandle 9 with one cell, and a node that names it. */
static void engines(void){
	static uint64_t storage[128];
	const fdt32_t dmas[]={cpu_to_fdt32(9),cpu_to_fdt32(3),cpu_to_fdt32(9),cpu_to_fdt32(4)},behind=cpu_to_fdt32(7);
	fdt tree=storage;
	int node=one_node(tree,sizeof(storage),"dma@1000"),user;
	bool made=node>=0&&!fdt_setprop_u32(tree,node,"phandle",9)&&!fdt_setprop_u32(tree,node,"#dma-cells",1);
	check(made&&!previous_dma_check(tree,fake_driven),"an engine nobody names was never told to write");
	made=made&&(user=fdt_add_subnode(tree,fdt_path_offset(tree,"/soc"),"spi@2000"))>=0&&
		!fdt_setprop(tree,user,"dmas",dmas,sizeof(dmas));
	check(made&&previous_dma_check(tree,fake_driven),"one with a user and no IOMMU may still write");
	check(made&&!fdt_setprop_string(tree,fdt_path_offset(tree,"/soc/spi@2000"),"status","disabled")&&
		!previous_dma_check(tree,fake_driven),"a disabled user is none");
	made=made&&!fdt_setprop_string(tree,fdt_path_offset(tree,"/soc/spi@2000"),"status","okay");
	check(made&&!fdt_setprop(tree,fdt_path_offset(tree,"/soc/spi@2000"),"dmas",dmas,sizeof(dmas[0]))&&
		previous_dma_check(tree,fake_driven),"a list of engines that ends early is refused");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/soc/spi@2000"),"dmas",dmas,sizeof(dmas));
	check(made&&!fdt_setprop(tree,fdt_path_offset(tree,"/soc/dma@1000"),"iommus",&behind,sizeof(behind))&&
		!previous_dma_check(tree,fake_driven),"an engine behind an IOMMU is that one's matter");
	node=one_node(tree,sizeof(storage),"pcie@3000");
	made=node>=0&&!fdt_setprop_string(tree,node,"device_type","pci");
	fake_driver=false;
	check(made&&previous_dma_check(tree,fake_driven),"a PCI host with neither IOMMU nor driver may still pass writes");
	fake_driver=true;
	check(made&&!previous_dma_check(tree,fake_driven),"its driver here started it again");
	fake_driver=false;
	check(made&&!fdt_setprop(tree,node,"iommu-map",&behind,sizeof(behind))&&!previous_dma_check(tree,fake_driven),
		"and one behind an IOMMU is that one's matter");
}

/* A device that names two regions, one of two parts, and an empty place between them. */
static void regions(void){
	static uint64_t storage[128];
	const fdt32_t named[]={cpu_to_fdt32(5),0,cpu_to_fdt32(6)},one=cpu_to_fdt32(7);
	const fdt32_t first[]={cpu_to_fdt32(0x1000),cpu_to_fdt32(0x2000),cpu_to_fdt32(0x8000),cpu_to_fdt32(0x1000)},
		second[]={cpu_to_fdt32(0x20000),cpu_to_fdt32(0x4000)},nothing[]={cpu_to_fdt32(0x1000),0};
	previous_region found[PREVIOUS_REGIONS_MAX];
	size_t count=1;
	fdt tree=storage;
	int node=one_node(tree,sizeof(storage),"trace@1000"),region;
	bool made=node>=0&&!fdt_setprop(tree,node,"memory-region",named,sizeof(named));
	node=made?fdt_add_subnode(tree,0,"reserved-memory"):-1;
	made=node>=0&&!fdt_setprop_u32(tree,node,"#address-cells",1)&&!fdt_setprop_u32(tree,node,"#size-cells",1)&&
		(region=fdt_add_subnode(tree,node,"a@1000"))>=0&&!fdt_setprop_u32(tree,region,"phandle",5)&&
		!fdt_setprop(tree,region,"reg",first,sizeof(first))&&
		(region=fdt_add_subnode(tree,fdt_path_offset(tree,"/reserved-memory"),"b"))>=0&&
		!fdt_setprop_u32(tree,region,"phandle",6);
	check(made&&previous_regions_find(tree,found,&count),"a region that names no place is refused");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/reserved-memory/b"),"reg",second,sizeof(second));
	check(made&&!previous_regions_find(tree,found,&count)&&count==3&&found[0].base==0x1000&&found[0].size==0x2000&&
		found[1].base==0x8000&&found[2].base==0x20000&&found[2].size==0x4000,"every part of every region is found");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/reserved-memory/a@1000"),"reg",first,sizeof(first)-sizeof(*first));
	check(made&&previous_regions_find(tree,found,&count),"a region whose last part is cut short is refused");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/reserved-memory/a@1000"),"reg",first,0);
	check(made&&previous_regions_find(tree,found,&count),"and one of no parts");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/reserved-memory/a@1000"),"reg",nothing,sizeof(nothing));
	check(made&&previous_regions_find(tree,found,&count),"or whose part has no length");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/reserved-memory/a@1000"),"reg",first,sizeof(first));
	made=made&&(node=fdt_add_subnode(tree,fdt_path_offset(tree,"/soc"),"other@2000"))>=0&&
		!fdt_setprop(tree,node,"memory-region",named,sizeof(named));
	check(made&&!previous_regions_find(tree,found,&count)&&count==3,"and once, however many name it");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/soc/other@2000"),"memory-region",&one,sizeof(one));
	check(made&&previous_regions_find(tree,found,&count),"a region the tree does not have is refused");
	made=made&&!fdt_setprop_string(tree,fdt_path_offset(tree,"/soc/other@2000"),"status","disabled");
	check(made&&!previous_regions_find(tree,found,&count)&&count==3,"but not for a disabled device");
	made=made&&!fdt_setprop(tree,fdt_path_offset(tree,"/soc/trace@1000"),"iommus",&one,sizeof(one));
	check(made&&!previous_regions_find(tree,found,&count)&&!count,"nor are those of a device behind an IOMMU listed");
}

static void remotes(void){
	static uint64_t storage[256];
	const uint32_t empty[]={V,0};
	fdt tree=storage;
	const previous_remote none=PREVIOUS_REMOTE_NONE,stopped=PREVIOUS_REMOTE_STOPPED,running=PREVIOUS_REMOTE_RUNNING;
	int soc,node;
	bool made=!fdt_create_empty_tree(tree,sizeof(storage))&&(soc=fdt_add_subnode(tree,0,"soc"))>=0;
	for(size_t i=0;made&&i<ARRAY_SIZE(remote_nodes);i++){
		made=(soc=fdt_path_offset(tree,"/soc"))>=0&&(node=fdt_add_subnode(tree,soc,remote_nodes[i].name))>=0&&
			!fdt_setprop_string(tree,node,"status",remote_nodes[i].enabled?"okay":"disabled")&&
			!fdt_setprop_u32(tree,node,"phandle",(uint32_t)i+1);
	}
	check(made,"make a tree of remote processors");
	if(!made)return;
	check(remotes_wait(tree,stopped,stopped,stopped),"a system before that has no chosen node is refused");
	made=(node=fdt_add_subnode(tree,0,"chosen"))>=0;
	check(made&&remotes_wait(tree,stopped,stopped,stopped),"and so is one that made no list");
	made=made&&list_write(tree,empty,ARRAY_SIZE(empty),0);
	check(made,"write a list without remotes");
	if(!made)return;
	check(!remotes_wait(tree,stopped,stopped,stopped)&&remote_asked[1]&&remote_asked[2]&&remote_asked[3],
		"all of them stopped or started again");
	check(!remote_asked[4],"a disabled one is not asked");
	check(remotes_wait(tree,stopped,running,stopped),"one that may still run is found");
	check(remotes_wait(tree,none,stopped,stopped),"an enabled one without a driver counts as running");
	check(remotes_wait(tree,stopped,stopped,running),"a driver's answer counts whatever the node is called");
	check(!remotes_wait(tree,stopped,stopped,none),"a node that is none is passed");
	listed(tree);
}

static int previous_masters_selftest(void){
	const char*why;
	passed=failed=0;
	buffers();
	every_cpu();
	late_cpu();
	remotes();
	described();
	unclear();
	engines();
	regions();
	why=previous_masters_running();
	log_info("on this machine: %s",why?:"none");
	log_info("previous masters probe: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(previous_masters,"previous-masters","bus masters a previous system left running",
	previous_masters_selftest,SELFTEST_DEFAULT);
