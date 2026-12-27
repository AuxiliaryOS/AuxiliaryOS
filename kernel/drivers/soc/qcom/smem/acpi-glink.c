// SPDX-License-Identifier: LGPL-3.0-or-later
/* ACPI resources and native SMEM transports for the GLNK device. */

#include"acpi-glink.h"

#define GLINK_VERSION 1
#define GLINK_EDGE_CELLS 10
#define GLINK_SMP2P_CELLS 5
#define GLINK_MUTEX_LOCKS 8
#define GLINK_ALLOC_LOCK 3
#define GLINK_TOC_SIZE 4096
#define GLINK_NO_REGISTER UINT32_MAX

enum glink_host{
	GLINK_LPASS=2,
	GLINK_CDSP=5,
	GLINK_MPSS=1,
	GLINK_SOCCP=19,
	GLINK_DCP=22,
};

/* Normal GLINK and SSR have the same order. DCP only uses SMP2P. */
static const uint32_t hosts[]={
	GLINK_LPASS,GLINK_CDSP,GLINK_MPSS,GLINK_SOCCP,GLINK_DCP
};

struct glink_soc{
	const char*compatible;
	uint32_t hosts;
	uint32_t target;
	bool low_latency;
};

/*
 * XBL SmemTargetLib publishes the pointer at TCSR TZ_WONCE(0).
 * The low-latency CDSP link follows the SM8750 native transport description.
 * On newer SMEM layouts the target record follows the partition table.
 */
static const struct glink_soc glink_socs[]={
	{"qcom,sm8750",16,0x01fd4000,true},
	{"qcom,sun",16,0x01fd4000,true},
	{"qcom,sunp",16,0x01fd4000,true},
	{"qcom,sm8550",16,0x01fd4000,false},
	{"qcom,kalama",16,0x01fd4000,false},
	{"qcom,sm8650",16,0x01fd4000,false},
	{"qcom,pineapple",16,0x01fd4000,false},
	{"qcom,eliza",16,0x01fd4000,false},
	{"qcom,qcs7790",16,0x01fd4000,false},
	{"qcom,sm8850",23,0,false},
	{"qcom,kaanapali",23,0,false},
	{"qcom,sm8950",23,0,false},
	{"qcom,maili",23,0,false},
};

struct glink_route{
	uint32_t client;
	uint32_t signal;
};

struct glink_peer{
	struct glink_route edge;
	struct glink_route smp2p;
	uint32_t inbound;
	uint32_t outbound;
};

struct glink_config{
	struct glink_peer peer[ARRAY_SIZE(hosts)];
	uint32_t host_count;
	uint32_t offset;
	uint32_t stride;
	bool toc;
	struct glink_route low_latency;
	struct aml_memory_range mutex;
	struct aml_memory_range discovery;
	struct aml_memory_range shared;
	struct aml_memory_range ipc;
};

static const struct glink_soc*glink_soc_match(const void*fdt){
	for(size_t i=0;i<ARRAY_SIZE(glink_socs);i++)
		if(acpi_dt_is_compatible(fdt,0,glink_socs[i].compatible))
			return &glink_socs[i];
	return NULL;
}

static int glink_reg(const void*fdt,int node,struct aml_memory_range*range){
	return acpi_dt_get_reg(fdt,node,0,&range->base,&range->length);
}

static int glink_mutex(const void*fdt,int node,struct glink_config*cfg){
	int len,controller,source;
	const fdt32_t*p=fdt_getprop(fdt,node,"hwlocks",&len);
	uint64_t count;

	if(!p||len!=2*sizeof(*p)||fdt32_to_cpu(p[1])!=GLINK_ALLOC_LOCK)
		return EINVAL;
	controller=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(p[0]));
	if(controller<0||!acpi_dt_is_enabled(fdt,controller)||
		!acpi_dt_is_compatible(fdt,controller,"qcom,tcsr-mutex"))
		return ENODEV;
	if(acpi_dt_get_integer(fdt,controller,"#hwlock-cells",&count)||count!=1)
		return EINVAL;
	if(fdt_getprop(fdt,controller,"qcom,num-locks",NULL)&&
		(acpi_dt_get_integer(fdt,controller,"qcom,num-locks",&count)||
		count<GLINK_MUTEX_LOCKS))
		return EINVAL;

	p=fdt_getprop(fdt,controller,"syscon",&len);
	if(p){
		if(len!=3*sizeof(*p))
			return EINVAL;
		source=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(p[0]));
		if(source<0||!acpi_dt_is_enabled(fdt,source))
			return ENODEV;
		cfg->offset=fdt32_to_cpu(p[1]);
		cfg->stride=fdt32_to_cpu(p[2]);
	}else{
		/* Direct TCSR layout, see qcom-hwspinlock.c. */
		source=controller;
		cfg->stride=0x1000;
	}
	if(glink_reg(fdt,source,&cfg->mutex)||!cfg->stride||
		((cfg->mutex.base|cfg->offset|cfg->stride)&3)||
		(uint64_t)cfg->offset+(GLINK_MUTEX_LOCKS-1ULL)*cfg->stride+4>
		cfg->mutex.length)
		return ERANGE;
	return 0;
}

static int glink_smem(const void*fdt,int node,const struct glink_soc*soc,
			struct glink_config*cfg){
	int len;
	const fdt32_t*mem=fdt_getprop(fdt,node,"memory-region",&len);
	struct aml_memory_range*region=&cfg->shared;
	int error;

	if(mem){
		if(len<(int)sizeof(*mem)||len%sizeof(*mem))
			return EINVAL;
		int area=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(*mem));

		if(area<0||!acpi_dt_is_enabled(fdt,area)||glink_reg(fdt,area,region))
			return ENOENT;
	}else if(acpi_dt_get_reg_by_name(fdt,node,"smem",&region->base,&region->length)){
		if(fdt_getprop(fdt,node,"reg-names",NULL)||glink_reg(fdt,node,region))
			return ENOENT;
	}
	if(region->length<GLINK_TOC_SIZE||
		(region->base|region->length)&(GLINK_TOC_SIZE-1))
		return ERANGE;

	int index=fdt_stringlist_search(fdt,node,"reg-names","smem_targ_info_reg");

	if(index<0&&index!=-FDT_ERR_NOTFOUND)
		return EINVAL;
	if(index<0&&soc->target){
		cfg->discovery.base=soc->target;
		cfg->discovery.length=8;
	}else if(index<0){
		cfg->discovery=cfg->shared;
		cfg->toc=true;
	}else{
		error=acpi_dt_get_reg(fdt,node,index,&cfg->discovery.base,
					&cfg->discovery.length);
		if(error||cfg->discovery.length<8||(cfg->discovery.base&7))
			return EINVAL;
		cfg->discovery.length=8;
	}

	/* IPCC already owns its registers. Only expose a distinct legacy doorbell. */
	error=acpi_dt_get_reg_by_name(fdt,node,"ipc_register",
					&cfg->ipc.base,&cfg->ipc.length);
	if(error||cfg->ipc.length!=4||(cfg->ipc.base&3))
		cfg->ipc.length=0;
	return 0;
}

static bool glink_ipcc(const void*fdt,int node){
	return node>=0&&acpi_dt_is_enabled(fdt,node)&&
		acpi_dt_is_compatible(fdt,node,"qcom,ipcc");
}

static int glink_route(const void*fdt,int node,struct glink_route*route){
	const uint32_t*cells;
	int controller,count,len,mailbox=-1;
	const fdt32_t*mbox=fdt_getprop(fdt,node,"mboxes",&len);
	uint64_t width;

	if(route->client)
		return EEXIST;
	if(mbox){
		if(len!=3*sizeof(*mbox))
			return EINVAL;
		mailbox=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(mbox[0]));
		if(!glink_ipcc(fdt,mailbox)||
			acpi_dt_get_integer(fdt,mailbox,"#mbox-cells",&width)||width!=2)
			return ENODEV;
		route->client=fdt32_to_cpu(mbox[1]);
		route->signal=fdt32_to_cpu(mbox[2]);
	}
	if(fdt_getprop(fdt,node,"interrupts",NULL)||
		fdt_getprop(fdt,node,"interrupts-extended",NULL)){
		if(acpi_dt_interrupt_entry(fdt,node,0,&controller,&cells,&count)||
			count!=3||!glink_ipcc(fdt,controller))
			return EINVAL;
		if(mbox&&(controller!=mailbox||route->client!=fdt32_to_cpu(cells[0])||
				route->signal!=fdt32_to_cpu(cells[1])))
			return EINVAL;
		route->client=fdt32_to_cpu(cells[0]);
		route->signal=fdt32_to_cpu(cells[1]);
	}
	return route->client&&route->client<=UINT16_MAX&&route->signal<=UINT16_MAX?
		0:EINVAL;
}

/* qcom,smem is inbound first; the legacy scheme is per source below PID 8. */
static int glink_smp2p(const void*fdt,int node,uint32_t host,struct glink_peer*peer){
	int len;
	const fdt32_t*v=fdt_getprop(fdt,node,"qcom,smem",&len);
	uint64_t local;

	if(fdt_getprop(fdt,node,"qcom,local-pid",NULL)&&
		(acpi_dt_get_integer(fdt,node,"qcom,local-pid",&local)||local))
		return EINVAL;
	if(v){
		if(len!=2*sizeof(*v))
			return EINVAL;
		peer->inbound=fdt32_to_cpu(v[0]);
		peer->outbound=fdt32_to_cpu(v[1]);
	}else if(host>=8){
		/* Partition-local SMP2P_1 and SMP2P_0. */
		peer->inbound=617;
		peer->outbound=616;
	}else{
		/* See the old binding in qcom/smp2p/interfaces.c. */
		peer->outbound=427+host;
		switch(host){
		case GLINK_LPASS:
			peer->inbound=443;
			break;
		case GLINK_CDSP:
			peer->inbound=94;
			break;
		case GLINK_MPSS:
			peer->inbound=435;
			break;
		default:
			return EINVAL;
		}
	}
	if(!peer->inbound||!peer->outbound||peer->inbound==peer->outbound||
		peer->inbound>UINT16_MAX||peer->outbound>UINT16_MAX)
		return EINVAL;
	return glink_route(fdt,node,&peer->smp2p);
}

static bool glink_is_edge(const void*fdt,int node){
	const char*name=fdt_get_name(fdt,node,NULL);
	int len;
	const char*transport=fdt_getprop(fdt,node,"transport",&len);

	if(transport&&(len!=sizeof("smem")||memcmp(transport,"smem",sizeof("smem"))))
		return false;
	return (name&&(!strcmp(name,"glink-edge")||!strncmp(name,"glink-edge@",11)))||
		acpi_dt_is_compatible(fdt,node,"qcom,glink-smem-native-xprt");
}

static bool route_equal(struct glink_route a,struct glink_route b){
	return a.client&&a.client==b.client&&a.signal==b.signal;
}

static int glink_routes(const void*fdt,const struct glink_soc*soc,struct glink_config*cfg){
	size_t edges=0,interrupts=0;
	struct glink_route low={0};

	cfg->host_count=soc->hosts;
	for(int node=fdt_next_node(fdt,-1,NULL);node>=0;
		node=fdt_next_node(fdt,node,NULL)){
		uint64_t host;
		bool smp2p;
		int error;
		size_t i;

		if(!fdt_getprop(fdt,node,"qcom,remote-pid",NULL))
			continue;
		smp2p=acpi_dt_is_compatible(fdt,node,"qcom,smp2p");
		if((!smp2p&&!glink_is_edge(fdt,node))||!acpi_dt_is_enabled(fdt,node))
			continue;
		if(acpi_dt_get_integer(fdt,node,"qcom,remote-pid",&host))
			return EINVAL;
		for(i=0;i<ARRAY_SIZE(hosts);i++)
			if(hosts[i]==host)
				break;
		if(i==ARRAY_SIZE(hosts)||(!smp2p&&host==GLINK_DCP))
			continue;
		struct glink_peer*peer=&cfg->peer[i];

		if(smp2p){
			error=glink_smp2p(fdt,node,hosts[i],peer);
			interrupts++;
		}else{
			error=glink_route(fdt,node,&peer->edge);
			edges++;
		}
		if(error){
			acpi_dt_warn("GLNK invalid route at %s (%d)",
					fdt_get_name(fdt,node,NULL),error);
			return error;
		}
		if(host>=cfg->host_count)
			cfg->host_count=23;
	}
	if(!edges||!interrupts)
		return ENOENT;

	for(size_t i=0;i<ARRAY_SIZE(hosts);i++){
		const struct glink_peer*p=&cfg->peer[i];

		if(p->edge.client&&p->smp2p.client&&p->edge.client!=p->smp2p.client)
			return EINVAL;
		if(hosts[i]==GLINK_CDSP&&p->edge.client&&soc->low_latency)
			low=(struct glink_route){p->edge.client,1};
		for(size_t j=0;j<ARRAY_SIZE(hosts);j++){
			const struct glink_peer*q=&cfg->peer[j];

			if(route_equal(p->edge,q->smp2p)||
				(i!=j&&(route_equal(p->edge,q->edge)||
					route_equal(p->smp2p,q->smp2p))))
				return EEXIST;
		}
	}
	for(size_t i=0;i<ARRAY_SIZE(hosts);i++)
		if(route_equal(low,cfg->peer[i].edge)||route_equal(low,cfg->peer[i].smp2p))
			return EEXIST;
	cfg->low_latency=low;
	return 0;
}

static int glink_window(acpi_dt_context*ctx,aml_bytes*resources,
			const struct aml_memory_range*window,
			const struct aml_memory_range*shared,bool reserved){
	uint64_t base=window->base,size=window->length;
	int error;

	if(!base||!size||size>UINT32_MAX||base>UINT64_MAX-size)
		return ERANGE;
	if(!reserved&&base<shared->base+shared->length&&shared->base<base+size)
		return EADDRINUSE;
	if(!aml_memory_available(&ctx->devices,base,size)||
		!aml_memory_available(resources,base,size)){
		acpi_dt_warn("GLNK address %#llx length %#llx conflicts with a DSDT resource",
				(unsigned long long)base,(unsigned long long)size);
		return EADDRINUSE;
	}
	for(size_t i=0;i<ctx->pcie.count;i++){
		const acpi_dt_pcie_bridge*bridge=&ctx->pcie.entries[i];
		uint64_t first=bridge->ecam+(uint64_t)bridge->first_bus*PCIE_BYTES_PER_BUS;
		uint64_t end=bridge->ecam+(bridge->last_bus+1ULL)*PCIE_BYTES_PER_BUS;

		if(first<bridge->ecam||end<=first||(base<end&&first<base+size))
			return EADDRINUSE;
	}
	if(!ctx->services.check_memory)
		return ENOTSUP;
	error=ctx->services.check_memory(ctx->services.context,base,size,reserved);
	if(error)
		return error;
	if(base+size-1<=UINT32_MAX)
		aml_gen_rd_memory32_fixed(resources,true,base,size);
	else
		aml_gen_rd_qword_space(resources,AML_RD_SPACE_MEMORY,
					AML_RD_SPACE_CONSUMER|AML_RD_SPACE_MIN_FIXED|
					AML_RD_SPACE_MAX_FIXED,AML_RD_MEMORY_READ_WRITE,
					base,base+size-1,0,size);
	return resources->error;
}

static void glink_property(aml_bytes*list,const char*key,const uint32_t*cells,size_t count){
	aml_bytes values,pair;

	aml_bytes_init(&values);
	aml_bytes_init(&pair);
	aml_gen_string(&pair,key);
	for(size_t i=0;i<count;i++)
		aml_gen_integer(&values,cells[i]);
	if(count==1)
		aml_bytes_append_bytes(&pair,&values);
	else
		aml_gen_package(&pair,count,&values);
	aml_gen_package(list,2,&pair);
	aml_bytes_free(&values);
	aml_bytes_free(&pair);
}

/* The native SMEM descriptor and two consecutive FIFO items form one edge. */
static void glink_edge(uint32_t*row,uint32_t host,struct glink_route route,bool low){
	const uint32_t cells[GLINK_EDGE_CELLS]={
		host,route.client,route.signal,low,
		low?4096:16384,4096,low?500:478,low?501:479,
		low?3:0,low
	};

	memcpy(row,cells,sizeof(cells));
}

static void glink_properties(aml_bytes*device,const struct glink_config*cfg,uint32_t ipc){
	uint32_t version=GLINK_VERSION;
	uint32_t smem[]={cfg->host_count,0,cfg->offset,cfg->stride,cfg->toc,1,ipc};
	uint32_t edges[GLINK_EDGE_CELLS*ARRAY_SIZE(hosts)];
	uint32_t routes[GLINK_SMP2P_CELLS*ARRAY_SIZE(hosts)];
	size_t n=0,m=0;
	aml_bytes properties;

	for(size_t i=0;i<ARRAY_SIZE(hosts);i++){
		const struct glink_peer*p=&cfg->peer[i];

		if(p->edge.client){
			glink_edge(&edges[n],hosts[i],p->edge,false);
			n+=GLINK_EDGE_CELLS;
		}
		if(p->smp2p.client){
			routes[m++]=hosts[i];
			routes[m++]=p->smp2p.client;
			routes[m++]=p->smp2p.signal;
			routes[m++]=p->inbound;
			routes[m++]=p->outbound;
		}
	}
	if(cfg->low_latency.client){
		glink_edge(&edges[n],GLINK_CDSP,cfg->low_latency,true);
		n+=GLINK_EDGE_CELLS;
	}

	aml_bytes_init(&properties);
	glink_property(&properties,"qcom,glink-version",&version,1);
	glink_property(&properties,"qcom,glink-smem",smem,ARRAY_SIZE(smem));
	glink_property(&properties,"qcom,glink-edges",edges,n);
	glink_property(&properties,"qcom,glink-smp2p",routes,m);
	dsdt_add_properties(device,&properties,4);
	aml_bytes_free(&properties);
}

void qcom_glink_acpi_finalize(aml_bytes*scope,acpi_dt_context*ctx,size_t count){
	const void*fdt=ctx->fdt;
	const struct glink_soc*soc=glink_soc_match(fdt);
	int node=acpi_dt_next_owned(ctx,&qcom_smem_acpi,-1);
	struct glink_config cfg={0};
	uint32_t ipc=GLINK_NO_REGISTER;
	aml_bytes resources,extra;
	const char*stage="SMEM";
	int error;

	if(!soc||!count||node<0||scope->error)
		return;

	aml_bytes_init(&resources);
	aml_bytes_init(&extra);
	error=glink_smem(fdt,node,soc,&cfg);
	if(error)
		goto done;
	stage="SMEM reservation";
	if(!ctx->services.check_memory||!cfg.shared.base||
		cfg.shared.length>UINT64_MAX-cfg.shared.base){
		error=ENOTSUP;
		goto done;
	}
	error=ctx->services.check_memory(ctx->services.context,cfg.shared.base,
						cfg.shared.length,true);
	if(error)
		goto done;
	stage="hardware mutex";
	error=glink_mutex(fdt,node,&cfg);
	if(!error)
		error=glink_window(ctx,&resources,&cfg.mutex,&cfg.shared,false);
	if(error)
		goto done;
	stage="target information";
	error=glink_window(ctx,&resources,&cfg.discovery,&cfg.shared,cfg.toc);
	if(error)
		goto done;
	if(cfg.ipc.length){
		error=glink_window(ctx,&resources,&cfg.ipc,&cfg.shared,false);
		if(error)
			acpi_dt_warn("GLNK omitting legacy IPC register (%d)",error);
		else
			ipc=2;
	}

	stage="transport or SMP2P";
	error=glink_routes(fdt,soc,&cfg);
	if(error)
		goto done;
	aml_gen_current_resources(&extra,&resources);
	glink_properties(&extra,&cfg,ipc);
	stage="AML";
	error=extra.error;
	if(!error)
		aml_gen_scope(scope,"GLNK",&extra);
done:
	if(error)
		acpi_dt_warn("GLNK keeping original device: %s unavailable (%d)",stage,error);
	aml_bytes_free(&extra);
	aml_bytes_free(&resources);
}
