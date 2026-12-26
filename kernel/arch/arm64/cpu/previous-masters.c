/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "previous-masters"
#include<crc.h>
#include<defines.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/driver.h>
#include<kernel/core/fdt.h>
#include<kernel/core/kref.h>
#include<kernel/core/log.h>
#include<kernel/remoteproc/remoteproc.h>
#include<kernel/soc/cpu.h>
#include<kernel/task/handoff.h>
#include<kernel/task/sync.h>
#include<kernel/task/task.h>
#include"previous-masters.h"

#define DFR0_FIELD(_id,_shift) (((_id)>>(_shift))&0xfU)
#define DFR0_PMSVER_SHIFT 32U
#define DFR0_PMSVER_KNOWN 6U /* FEAT_SPEv1p5 */
#define DFR0_TRACE_BUFFER_SHIFT 44U
#define DFR0_TRACE_BUFFER_KNOWN 2U /* TRBEv1p1 */
/* TRBIDR_EL1.P and PMBIDR_EL1.P: a higher exception level has the buffer, and traps the rest. */
#define BUFFER_ID_P BIT(4)
#define BUFFER_LIMIT_E BIT(0)
#define CPU_ANSWER_MS 1000U

enum{TRACE_NOT_ASKED,TRACE_ASKED,TRACE_OFF,TRACE_ON};

typedef struct trace_check{
	struct kref ref;
	completion done;
	previous_sysreg_read read;
	unsigned left;	/* the CPUs that have not answered, and one for who asks */
	uint8_t answer[ARRAYLEN(cpus_virt_map)];
}trace_check;

bool previous_cpu_traces(previous_sysreg_read read){
	uint64_t features=read(PREVIOUS_DEBUG_FEATURES);
	unsigned trace=DFR0_FIELD(features,DFR0_TRACE_BUFFER_SHIFT),profile=DFR0_FIELD(features,DFR0_PMSVER_SHIFT);
	/* what a later version adds is not known here, so it counts as on */
	if(trace>DFR0_TRACE_BUFFER_KNOWN||profile>DFR0_PMSVER_KNOWN)return true;
	if(trace&&!(read(PREVIOUS_TRACE_ID)&BUFFER_ID_P)&&
		(read(PREVIOUS_TRACE_LIMIT)&BUFFER_LIMIT_E))return true;
	return profile&&!(read(PREVIOUS_PROFILE_ID)&BUFFER_ID_P)&&
		(read(PREVIOUS_PROFILE_LIMIT)&BUFFER_LIMIT_E);
}

static void trace_check_release(struct kref*ref){
	free(container_of(ref,trace_check,ref));
}

static void trace_check_answered(trace_check*check){
	if(!__atomic_sub_fetch(&check->left,1U,__ATOMIC_ACQ_REL))complete(&check->done);
}

static int trace_check_task(void*arg){
	trace_check*check=arg;
	uint8_t answer=previous_cpu_traces(check->read)?TRACE_ON:TRACE_OFF;
	__atomic_store_n(&check->answer[cpu_get_current()->index],answer,__ATOMIC_RELEASE);
	trace_check_answered(check);
	kref_put(&check->ref,trace_check_release);
	return 0;
}

/* Asked on the CPU itself. One that does not answer in time may answer later; the last one frees the question. */
static int cpu_ask(trace_check*check,size_t index){
	task*worker=task_create_kernel_ex("previous-masters",trace_check_task,check,TASK_PRIORITY_DEFAULT,true);
	int r;
	if(!worker)return ENOMEM;
	kref_get(&check->ref);
	__atomic_add_fetch(&check->left,1U,__ATOMIC_RELAXED);
	if((r=task_bind_cpu(worker,(int)index))||(r=task_start(worker))){
		task_free(worker);
		trace_check_answered(check);
		kref_put(&check->ref,trace_check_release);
	}
	return r;
}

/* All of them are asked at once, and have CPU_ANSWER_MS together. */
const char*previous_cpus_check(previous_sysreg_read read){
	static const char*const unknown="a CPU's trace buffer cannot be checked";
	trace_check*check=zalloc(sizeof(*check));
	const char*why=NULL;
	if(!check)return unknown;
	kref_init(&check->ref);
	completion_init(&check->done,"previous-masters");
	check->read=read;
	check->left=1U;
	for(size_t i=0;!why&&i<ARRAYLEN(cpus_virt_map);i++){
		cpu*c=cpus_virt_map[i];
		cpu_status status=c?__atomic_load_n(&c->status,__ATOMIC_ACQUIRE):CPU_STOPPED;
		int r;
		/* A CPU that is off traces nothing, and comes up with both buffers off. */
		if(status==CPU_STOPPED)continue;
		if(status!=CPU_RUNNING){
			log_warn("CPU %"FMT_S" is neither off nor running",i);
			why=unknown;
			break;
		}
		check->answer[i]=TRACE_ASKED;
		if((r=cpu_ask(check,i))){
			log_warn("CPU %"FMT_S" trace buffers not checked: %s",i,strerror(r));
			why=unknown;
		}
	}
	trace_check_answered(check);
	if(!why)(void)wait_for_completion_uninterruptible_timeout(&check->done,CPU_ANSWER_MS);
	for(size_t i=0;!why&&i<ARRAYLEN(cpus_virt_map);i++)switch(__atomic_load_n(&check->answer[i],__ATOMIC_ACQUIRE)){
		case TRACE_ASKED:
			log_warn("CPU %"FMT_S" did not tell of its trace buffers in time",i);
			why=unknown;
		break;
		case TRACE_ON:
			log_warn("CPU %"FMT_S" still has a trace buffer on",i);
			why="a CPU still writes a trace buffer";
		break;
	}
	kref_put(&check->ref,trace_check_release);
	return why;
}

bool previous_list_whole(const void*list,size_t size){
	const uint8_t*bytes=list,zero[4]={0};
	uint32_t crc;
	if(size<PREVIOUS_LIST_HEADER)return false;
	crc=crc32_update(0,bytes,8);
	crc=crc32_update(crc,zero,sizeof(zero));
	crc=crc32_update(crc,bytes+PREVIOUS_LIST_HEADER,size-PREVIOUS_LIST_HEADER);
	return crc==fdt32_ld((const fdt32_t*)(bytes+8));
}

typedef struct remote_list{
	const fdt32_t*entries;
	uint32_t count;
}remote_list;

static const char*list_open(fdt tree,remote_list*list){
	static const char*const why="the list of remote processors cannot be used";
	const size_t header=PREVIOUS_REMOTES_HEADER_CELLS*sizeof(fdt32_t),entry=PREVIOUS_REMOTES_ENTRY_CELLS*sizeof(fdt32_t);
	int size=0,chosen=fdt_path_offset(tree,"/chosen");
	const fdt32_t*cells=chosen<0?NULL:fdt_getprop(tree,chosen,PREVIOUS_REMOTES_PROP,&size);
	uint32_t version,count;
	*list=(remote_list){0};
	if(!cells){
		log_warn("the system before did not list its remote processors");
		return "there is no list of remote processors";
	}
	if(size<0||(size_t)size<header||((size_t)size-header)%entry){
		log_warn("list of remote processors has a size of %d bytes",size);
		return why;
	}
	version=fdt32_ld(cells),count=fdt32_ld(cells+1);
	if(version!=PREVIOUS_REMOTES_VERSION){
		log_warn("list of remote processors has version %u, count %u",version,count);
		return why;
	}
	if(!previous_list_whole(cells,(size_t)size)){
		log_warn("list of remote processors does not match its checksum");
		return why;
	}
	if(count>PREVIOUS_REMOTES_MAX||(size_t)size<header+count*entry){
		log_warn("list of remote processors has %u entries in %d bytes",count,size);
		return why;
	}
	/* Room is made for it before it is known, and stays. */
	for(size_t i=(header+count*entry)/sizeof(*cells);i<(size_t)size/sizeof(*cells);i++)if(cells[i]){
		log_warn("list of remote processors has more than its %u entries",count);
		return why;
	}
	*list=(remote_list){.entries=cells+PREVIOUS_REMOTES_HEADER_CELLS,.count=count};
	return NULL;
}

static bool list_has(const remote_list*list,uint32_t count,uint32_t phandle){
	for(uint32_t i=0;i<count;i++)
		if(fdt32_ld(list->entries+i*PREVIOUS_REMOTES_ENTRY_CELLS)==phandle)return true;
	return false;
}

static const char*remote_runs(const char*name){
	log_warn("%s may still run what the old system started",name);
	return "a remote processor may still run for the old system";
}

static const char*list_check(fdt tree,const remote_list*list,previous_remote_look look){
	for(uint32_t i=0;i<list->count;i++){
		const fdt32_t*entry=list->entries+i*PREVIOUS_REMOTES_ENTRY_CELLS;
		uint32_t phandle=fdt32_ld(entry),state=fdt32_ld(entry+1),flags=fdt32_ld(entry+2);
		int node=fdt_node_offset_by_phandle(tree,phandle);
		const char*name=node<0?NULL:fdt_get_name(tree,node,NULL);
		previous_remote remote;
		if(!name||list_has(list,i,phandle)||state>PREVIOUS_REMOTE_LISTED_RUNNING||(flags&~PREVIOUS_REMOTE_CONTAINED)){
			log_warn("remote processor %#x (%s) is listed wrongly: state %u, flags %#x",phandle,name?:"no node",state,flags);
			return "the list of remote processors cannot be used";
		}
		if((remote=look(tree,node))==PREVIOUS_REMOTE_RUNNING)return remote_runs(name);
		if(remote==PREVIOUS_REMOTE_STOPPED)continue;
		if(remote==PREVIOUS_REMOTE_OFF){
			if(state==PREVIOUS_REMOTE_LISTED_OFFLINE)continue;
			log_warn("%s reads as off, but the list has it in state %u, and nothing here stopped it",name,state);
			return "a remote processor reads as off, but ran for the old system";
		}
		/* Offline there only says that system did not start it: a boot loader may have. */
		if(flags!=PREVIOUS_REMOTE_CONTAINED){
			log_warn("%s has no driver and may write other memory: state %u, flags %#x",name,state,flags);
			return "a remote processor without a driver may write other memory";
		}
		log_info("%s has no driver, and only memory of its own: state %u",name,state);
	}
	return NULL;
}

static bool ends_in(const char*text,int length,const char*ending){
	int size=(int)strlen(ending);
	return length>size&&!strcmp(text+length-size,ending);
}

/* By the words the bindings use, for one that no driver is built for here. */
static bool remote_compatible(const char*compatible,int length){
	static const char*const endings[]={"-pas","-pil","-rproc","-remoteproc"};
	const char*comma=strchr(compatible,','),*model=comma?comma+1:compatible;
	/* "pil-tz-generic" loads one; "pil-reloc-info" is only where a loader leaves notes */
	if(!strncmp(model,"pil-",strlen("pil-")))return !ends_in(compatible,length,"-info");
	for(unsigned i=0;i<ARRAY_SIZE(endings);i++)if(ends_in(compatible,length,endings[i]))return true;
	return false;
}

/*
 * Whether the tree describes a remote processor: by the driver that matches
 * it, whether or not that got to work, by what the bindings call one, by the
 * channel to it, or by the generic name of the node. A node is named as its
 * author likes, so the name alone does not do.
 *
 * What the list says does not rest on this: the system before puts on it
 * every node whose device had a remote processor registered, whatever it is
 * called, with the state of that at the jump; without a list, or with one of
 * another version, nothing is taken. This finds what the list cannot have,
 * one that no such driver ran there.
 */
static bool remote_described(fdt tree,int node,const char*name){
	static const char*const channels[]={"glink-edge","smd-edge"};
	const driver*matched=driver_find_by_node(tree,node,NULL);
	const char*compatible;
	int length;
	if(matched&&matched->type==DRIVER_REMOTEPROC)return true;
	if(!strncmp(name,"remoteproc",strlen("remoteproc")))return true;
	for(unsigned i=0;i<ARRAY_SIZE(channels);i++)if(fdt_subnode_offset(tree,node,channels[i])>=0)return true;
	for(int at=0;(compatible=fdt_stringlist_get(tree,node,"compatible",at,&length));at++)
		if(remote_compatible(compatible,length))return true;
	return false;
}

/* An IOMMU before this node, or before the bus that holds it. */
static bool behind_iommu(fdt tree,int node){
	for(;node>=0;node=fdt_parent_offset(tree,node))
		if(fdt_getprop(tree,node,"iommus",NULL)||fdt_getprop(tree,node,"iommu-map",NULL))return true;
	return false;
}

/* Some bindings give each stream of a device a node below it. */
static bool streams_below(fdt tree,int node){
	int depth=0;
	for(int at=fdt_next_node(tree,node,&depth);at>=0&&depth>0;at=fdt_next_node(tree,at,&depth))
		if(fdt_getprop(tree,at,"iommus",NULL))return true;
	return false;
}

bool previous_firmware_unclear(fdt tree,int node){
	static const char*const words[]={"pas-id","firmware-name","fw-name","fw_name"};
	const char*name=fdt_get_name(tree,node,NULL);
	bool firmware=false;
	if(!name||!fdt_is_enabled(tree,node)||!fdt_getprop(tree,node,"reg",NULL)||
		fdt_getprop(tree,node,"memory-region",NULL))return false;
	for(int at=fdt_first_property_offset(tree,node);at>=0&&!firmware;at=fdt_next_property_offset(tree,at)){
		const char*property=NULL;
		if(!fdt_getprop_by_offset(tree,at,&property,NULL)||!property)continue;
		for(unsigned i=0;i<ARRAY_SIZE(words);i++)firmware|=strstr(property,words[i])!=NULL;
	}
	return firmware&&!behind_iommu(tree,node)&&!streams_below(tree,node)&&!remote_described(tree,node,name);
}

static const char*region_add(previous_region*regions,size_t*count,uint64_t base,uint64_t size){
	for(size_t i=0;i<*count;i++)if(regions[i].base==base&&regions[i].size==size)return NULL;
	if(!size||size>UINT64_MAX-base)return "a device's memory region cannot be read";
	if(*count==PREVIOUS_REGIONS_MAX)return "more memory regions of devices than can be kept";
	regions[(*count)++]=(previous_region){.base=base,.size=size};
	return NULL;
}

/* Whether these many parts are all that the node's reg has, to its last cell. */
static bool reg_ends(fdt tree,int node,int parts){
	int size=0,parent=fdt_parent_offset(tree,node);
	if(parent<0||!fdt_getprop(tree,node,"reg",&size))return false;
	return size==parts*(fdt_get_address_cells(tree,parent)+fdt_get_size_cells(tree,parent))*(int)sizeof(fdt32_t);
}

/* A region that names no place was put somewhere by the system before, and nothing here tells where. */
static const char*regions_of(fdt tree,int node,previous_region*regions,size_t*count){
	int size=0;
	const fdt32_t*named=fdt_getprop(tree,node,"memory-region",&size);
	const char*why=NULL;
	if(size%(int)sizeof(*named))return "a device's memory region cannot be read";
	for(int i=0;!why&&i<size/(int)sizeof(*named);i++){
		uint32_t phandle=fdt32_ld(named+i);
		int region=phandle?fdt_node_offset_by_phandle(tree,phandle):-1,part=0;
		uint64_t base,length;
		if(!phandle)continue;
		for(;!why&&region>=0&&fdt_get_reg(tree,region,part,&base,&length);part++)why=region_add(regions,count,base,length);
		if(!why&&!part)why="a device's memory region has no known place";
		if(!why&&!reg_ends(tree,region,part))why="a device's memory region cannot be read";
	}
	return why;
}

const char*previous_regions_find(fdt tree,previous_region*regions,size_t*count){
	int depth=0;
	*count=0;
	for(int node=fdt_next_node(tree,-1,&depth);node>=0;node=fdt_next_node(tree,node,&depth)){
		const char*why;
		if(!fdt_getprop(tree,node,"memory-region",NULL)||!fdt_is_enabled(tree,node)||behind_iommu(tree,node))continue;
		if((why=regions_of(tree,node,regions,count))){
			log_warn("%s: %s",fdt_get_name(tree,node,NULL),why);
			return why;
		}
	}
	return NULL;
}

/*
 * A DMA engine writes where its last user told it to. One with no IOMMU before
 * it is passed only if no enabled device names it: then nobody ever told it.
 * The same goes for a PCI host, whose devices write for themselves, unless its
 * driver here has started it anew.
 */
const char*previous_dma_check(fdt tree,previous_dma_driven driven){
	int depth=0;
	for(int node=fdt_next_node(tree,-1,&depth);node>=0;node=fdt_next_node(tree,node,&depth)){
		const char*name=fdt_get_name(tree,node,NULL),*type=fdt_getprop(tree,node,"device_type",NULL);
		int size=0;
		const fdt32_t*dmas=fdt_getprop(tree,node,"dmas",&size);
		if(!name||!fdt_is_enabled(tree,node))continue;
		if(type&&!strcmp(type,"pci")&&!behind_iommu(tree,node)&&!driven(tree,node)){
			log_warn("%s has no IOMMU and no driver: its devices may still write",name);
			return "a PCI host without an IOMMU was not started again";
		}
		for(int at=0,count=size/(int)sizeof(*dmas);dmas&&at<count;){
			int engine=fdt_node_offset_by_phandle(tree,fdt32_ld(dmas+at)),length=0;
			const fdt32_t*cells=engine<0?NULL:fdt_getprop(tree,engine,"#dma-cells",&length);
			if(!cells||length!=(int)sizeof(*cells)||fdt32_ld(cells)>=(uint32_t)(count-at)){
				log_warn("%s names a DMA engine that cannot be read",name);
				return "a DMA engine cannot be told";
			}
			if(!behind_iommu(tree,engine)){
				log_warn("%s may write for %s with no IOMMU before it",fdt_get_name(tree,engine,NULL),name);
				return "a DMA engine without an IOMMU may still write";
			}
			at+=1+(int)fdt32_ld(cells);
		}
	}
	return NULL;
}

const char*previous_remotes_check(fdt tree,previous_remote_look look){
	int depth=0;
	remote_list list;
	const char*why;
	if((why=list_open(tree,&list))||(why=list_check(tree,&list,look)))return why;
	for(int node=fdt_next_node(tree,-1,&depth);node>=0;node=fdt_next_node(tree,node,&depth)){
		const char*name=fdt_get_name(tree,node,NULL);
		previous_remote remote;
		if(!name||!fdt_is_enabled(tree,node))continue;
		remote=look(tree,node);
		if(remote==PREVIOUS_REMOTE_STOPPED)continue;
		if(remote==PREVIOUS_REMOTE_RUNNING)return remote_runs(name);
		if((remote!=PREVIOUS_REMOTE_OFF&&!remote_described(tree,node,name))||
			list_has(&list,list.count,fdt_get_phandle(tree,node)))continue;
		if(remote==PREVIOUS_REMOTE_OFF){
			log_warn("%s reads as off, but is not listed, and nothing here stopped it",name);
			return "a remote processor reads as off, but is not listed";
		}
		/* One nothing here can ask. */
		log_warn("%s has no driver and is not listed",name);
		return "a remote processor has no driver and is not listed";
	}
	return NULL;
}

static uint64_t hardware_read(previous_sysreg reg){
	uint64_t value=0;
	switch(reg){
		case PREVIOUS_DEBUG_FEATURES:__asm__ volatile("mrs %0,id_aa64dfr0_el1":"=r"(value));break;
		case PREVIOUS_TRACE_ID:__asm__ volatile("mrs %0,S3_0_C9_C11_7":"=r"(value));break;
		case PREVIOUS_TRACE_LIMIT:__asm__ volatile("mrs %0,S3_0_C9_C11_0":"=r"(value));break;
		case PREVIOUS_PROFILE_ID:__asm__ volatile("mrs %0,S3_0_C9_C10_7":"=r"(value));break;
		case PREVIOUS_PROFILE_LIMIT:__asm__ volatile("mrs %0,S3_0_C9_C10_0":"=r"(value));break;
	}
	return value;
}

static previous_remote hardware_look(fdt tree,int node){
	device*dev=device_find_by_node(tree,node);
	remoteproc*rproc=dev?remoteproc_get_by_device(dev):NULL;
	previous_remote remote=PREVIOUS_REMOTE_NONE;
	bool ended;
	if(!rproc)return remote;
	if(remoteproc_previous_running(rproc,&ended))remote=PREVIOUS_REMOTE_RUNNING;
	else remote=ended?PREVIOUS_REMOTE_STOPPED:PREVIOUS_REMOTE_OFF;
	remoteproc_put(rproc);
	return remote;
}

static bool hardware_driven(fdt tree,int node){
	device*dev=device_find_by_node(tree,node);
	return dev&&dev->status==DEVICE_STARTED;
}

const char*previous_masters_running(void){
	const char*why;
	if(!fdt_address||fdt_check_header(fdt_address))return "no device tree lists the remote processors";
	if((why=previous_cpus_check(hardware_read))||(why=previous_dma_check(fdt_address,hardware_driven)))return why;
	return previous_remotes_check(fdt_address,hardware_look);
}
