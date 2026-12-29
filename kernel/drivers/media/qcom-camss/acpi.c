/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Collect split and aggregate camera resources under one Windows device. */
#include<kernel/soc/qcom/acpi.h>
#include<stdio.h>
#ifndef ACPI_DT_HOST
#include<kernel/core/initdata.h>
#include<kernel/core/driver.h>
#endif

#define CAMSS_MAX_BANKS 24
#define CAMSS_HID "QCOMF190"
#define CAMSS_DEVICE "CMSS"

static const driver_acpi_ops camss_acpi;

typedef struct camss_range{
	uint32_t base,size;
	bool lite;
}camss_range;

typedef struct camss_resources{
	camss_range ranges[CAMSS_MAX_BANKS];
	uint32_t irqs[CAMSS_MAX_BANKS],flags[CAMSS_MAX_BANKS];
	size_t nr,ni;
	int regulator;
	bool mixed,only_clocks;
	int sensors[CAMSS_MAX_BANKS];
	size_t sensor_count;
}camss_resources;

static bool camera_add_range(camss_resources*r,uint64_t base,uint64_t size,bool lite){
	if(!size||size>UINT32_MAX||base>UINT32_MAX||base+size-1>UINT32_MAX){
		acpi_dt_error("invalid camera range 0x%llx size 0x%llx",(unsigned long long)base,(unsigned long long)size);
		return false;
	}
	camss_range*alias=NULL;
	for(size_t i=0;i<r->nr;i++){
		uint64_t start=r->ranges[i].base,end=start+r->ranges[i].size;
		if(base>=end||start>=base+size)continue;
		/* Only split lite CSID and IFE windows can alias at an identical base. */
		if(lite&&r->ranges[i].lite&&start==base){
			alias=&r->ranges[i];
			continue;
		}
		acpi_dt_error("overlapping camera range 0x%x with 0x%x",(unsigned)base,(unsigned)start);
		return false;
	}
	if(alias){
		if(alias->size<size)alias->size=(uint32_t)size;
		alias->lite=false;
		return true;
	}
	if(r->nr==CAMSS_MAX_BANKS){
		acpi_dt_error("too many camera memory ranges");
		return false;
	}
	r->ranges[r->nr++]=(camss_range){(uint32_t)base,(uint32_t)size,lite};
	return true;
}

static bool camera_collect(const void*fdt,int node,camss_resources*r){
	const char*name=fdt_get_name(fdt,node,NULL);
	bool aggregate=acpi_dt_is_compatible(fdt,node,"qcom,sm8750-camss");
	bool lite=acpi_dt_is_compatible(fdt,node,"qcom,csid-lite980")||
	          acpi_dt_is_compatible(fdt,node,"qcom,vfe-lite980");
	int parent=acpi_dt_parent(fdt,node),length;
	int cells=fdt_address_cells(fdt,parent)+fdt_size_cells(fdt,parent);
	size_t nr=aggregate?19:1,ni=aggregate?16:1;
	if(cells<=0||!fdt_getprop(fdt,node,"reg",&length)||length!=(int)(nr*cells*sizeof(uint32_t))){
		acpi_dt_error("expected %u camera ranges at %s",(unsigned)nr,name);
		return false;
	}
	if(acpi_dt_interrupt_count(fdt,node)!=ni||ni>CAMSS_MAX_BANKS-r->ni){
		acpi_dt_error("invalid camera interrupt count at %s",name);
		return false;
	}
	for(size_t i=0;i<nr;i++){
		uint64_t base,size;
		if(acpi_dt_get_reg(fdt,node,i,&base,&size)){
			acpi_dt_error("invalid camera range %u at %s",(unsigned)i,name);
			return false;
		}
		if(!camera_add_range(r,base,size,lite))return false;
	}
	for(size_t i=0;i<ni;i++){
		uint32_t gsi,flags;
		if(acpi_dt_get_interrupt(fdt,node,i,&gsi,&flags)){
			acpi_dt_error("invalid camera interrupt %u at %s",(unsigned)i,name);
			return false;
		}
		for(size_t j=0;j<r->ni;j++)if(r->irqs[j]==gsi){
			acpi_dt_error("duplicate camera GSI %u at %s",gsi,name);
			return false;
		}
		r->irqs[r->ni]=gsi;
		r->flags[r->ni++]=flags;
	}
	return true;
}

static bool camera_node_name(const void*fdt,int node,const char*name){
	if(node<0||!acpi_dt_is_enabled(fdt,node))return false;
	const char*actual=fdt_get_name(fdt,node,NULL);
	size_t len=strlen(name);
	return actual&&!strncmp(actual,name,len)&&(!actual[len]||actual[len]=='@');
}

/* A CCI bus can also host a display bridge with its own OF graph. */
static bool camera_link(const void*fdt,int sensor,int*port_node){
	int parent=fdt_subnode_offset(fdt,sensor,"ports"),port,ep;
	if(parent<0)parent=sensor;
	if(!acpi_dt_is_enabled(fdt,parent))return false;
	fdt_for_each_subnode(port,fdt,parent){
		if(!camera_node_name(fdt,port,"port"))continue;
		fdt_for_each_subnode(ep,fdt,port){
			uint64_t phandle;
			if(!camera_node_name(fdt,ep,"endpoint")||
			   acpi_dt_get_integer(fdt,ep,"remote-endpoint",&phandle)||
			   !phandle||phandle>UINT32_MAX)continue;
			int remote=acpi_dt_node_by_phandle(fdt,(uint32_t)phandle);
			if(!camera_node_name(fdt,remote,"endpoint"))continue;
			int input=acpi_dt_parent(fdt,remote);
			if(!camera_node_name(fdt,input,"port"))continue;
			int dev=acpi_dt_parent(fdt,input);
			if(camera_node_name(fdt,dev,"ports"))dev=acpi_dt_parent(fdt,dev);
			if(dev>=0&&acpi_dt_is_enabled(fdt,dev)&&
			   (acpi_dt_is_compatible(fdt,dev,"qcom,sm8750-camss")||
			    acpi_dt_is_compatible(fdt,dev,"qcom,csiphy"))){
				if(port_node)*port_node=input;
				return true;
			}
		}
	}
	return false;
}

static int camera_skip_regulator(const void*fdt,int node,const char*reason){
	acpi_dt_warn("%s: %s, omitting camera SPB connection",fdt_get_name(fdt,node,NULL),reason);
	return -1;
}

static int camera_regulator(const void*fdt,int sensor){
	uint64_t supply;
	if(!fdt_getprop(fdt,sensor,"cam_vio-supply",NULL))
		return camera_skip_regulator(fdt,sensor,"missing cam_vio-supply");
	if(acpi_dt_get_integer(fdt,sensor,"cam_vio-supply",&supply)||!supply||supply>UINT32_MAX)
		return camera_skip_regulator(fdt,sensor,"invalid cam_vio-supply");
	int ldo=acpi_dt_node_by_phandle(fdt,(uint32_t)supply);
	if(ldo<0)return camera_skip_regulator(fdt,sensor,"unresolved cam_vio-supply");
	int chip=acpi_dt_parent(fdt,ldo);
	if(chip<0)return camera_skip_regulator(fdt,ldo,"missing camera regulator parent");
	if(!acpi_dt_is_compatible(fdt,chip,"will,wl2868c"))
		return camera_skip_regulator(fdt,chip,"unsupported camera regulator");
	/* is_enabled includes ancestors. Diagnose the highest disabled node. */
	int bus=acpi_dt_parent(fdt,chip);
	if(bus<0)return camera_skip_regulator(fdt,chip,"missing camera bus");
	if(!acpi_dt_is_enabled(fdt,bus))return camera_skip_regulator(fdt,bus,"disabled camera bus");
	if(!acpi_dt_is_enabled(fdt,chip))return camera_skip_regulator(fdt,chip,"disabled camera regulator");
	if(!acpi_dt_is_enabled(fdt,ldo))return camera_skip_regulator(fdt,ldo,"disabled camera supply");
	return chip;
}

/* The downstream alias maps qcom,i2c-geni to qcom,geni-i2c. */
static bool camera_serial_bus(const void*fdt,int bus){
	return bus>=0&&(acpi_dt_is_compatible(fdt,bus,"qcom,geni-i2c")||
	                acpi_dt_is_compatible(fdt,bus,"qcom,geni-i2c-master-hub"));
}

static void camera_add_dependency(const char**dependencies,size_t*count,const char*path){
	for(size_t i=0;i<*count;i++)if(!strcmp(dependencies[i],path))return;
	dependencies[(*count)++]=path;
}

/* Why a client cannot be addressed, and the node at fault, or NULL. */
static const char*camera_address(const void*fdt,int chip,uint64_t*address,uint64_t*speed,int*fault){
	int bus=acpi_dt_parent(fdt,chip);
	*fault=chip;
	if(acpi_dt_get_integer(fdt,chip,"reg",address)||*address<8||*address>0x77)
		return "invalid camera I2C address";
	*fault=bus;
	if(acpi_dt_get_integer(fdt,bus,"clock-frequency",speed)){
		if(fdt_getprop(fdt,bus,"clock-frequency",NULL)||fdt_getprop(fdt,bus,"qcom,clk-freq-out",NULL))
			*speed=0;
		else *speed=100000;
	}
	return *speed&&*speed<=UINT32_MAX?NULL:"invalid camera bus speed";
}

static bool camera_add_connection(acpi_dt_context*context,int chip,aml_bytes*resources,
                                  const char**dependencies,size_t*count){
	const void*fdt=context->fdt;
	uint64_t address,speed;
	int bus=acpi_dt_parent(fdt,chip),fault;
	if(!camera_serial_bus(fdt,bus)){
		camera_skip_regulator(fdt,bus,"unsupported camera bus");
		return false;
	}
	const char*path=acpi_namespace_lookup(&context->namespace,bus);
	if(!path){
		camera_skip_regulator(fdt,bus,"unpublished camera bus");
		return false;
	}
	const char*reason=camera_address(fdt,chip,&address,&speed,&fault);
	if(reason){
		camera_skip_regulator(fdt,fault,reason);
		return false;
	}
	aml_gen_rd_i2c(resources,(uint16_t)address,(uint32_t)speed,path);
	camera_add_dependency(dependencies,count,path);
	return true;
}

/* False without a reset. One that cannot be read leaves no cells. */
static bool camera_reset(const void*fdt,int node,const uint32_t**cells){
	uint64_t index;
	if(fdt_getprop(fdt,node,"reset-gpios",NULL))
		*cells=acpi_dt_gpio_at(fdt,node,"reset-gpios",0);
	else if(fdt_getprop(fdt,node,"gpio-reset",NULL))
		*cells=!acpi_dt_get_integer(fdt,node,"gpio-reset",&index)&&index<=UINT32_MAX?
			acpi_dt_gpio_at(fdt,node,"gpios",(uint32_t)index):NULL;
	else return false;
	return true;
}

static void camera_add_resets(
	acpi_dt_context*context,const camss_resources*r,aml_bytes*resources,
	const char**dependencies,size_t*count
){
	const void*fdt=context->fdt;
	const uint32_t*pins[CAMSS_MAX_BANKS];
	size_t used=0;
	for(size_t i=0;i<r->sensor_count;i++){
		int node=r->sensors[i];
		const uint32_t*cells;
		if(!camera_reset(fdt,node,&cells))continue;
		if(!cells||fdt32_to_cpu(cells[1])>UINT16_MAX){
			acpi_dt_warn("%s: invalid camera reset",fdt_get_name(fdt,node,NULL));
			continue;
		}
		int provider=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(cells[0]));
		const char*path=acpi_namespace_lookup(&context->namespace,provider);
		if(!path||!acpi_dt_compatible_contains(fdt,provider,"-tlmm")){
			acpi_dt_warn("%s: unavailable camera reset controller",fdt_get_name(fdt,node,NULL));
			continue;
		}
		size_t j;
		for(j=0;j<used;j++)if(pins[j][0]==cells[0]&&pins[j][1]==cells[1])break;
		if(j<used)continue;
		pins[used++]=cells;
		aml_gen_rd_gpio_io(resources,(uint16_t)fdt32_to_cpu(cells[1]),(fdt32_to_cpu(cells[2])&1)!=0,path);
		camera_add_dependency(dependencies,count,path);
	}
}

static void camera_check_supply(const void*fdt,int sensor,camss_resources*r){
	if(r->sensor_count<ARRAY_SIZE(r->sensors))r->sensors[r->sensor_count++]=sensor;
	else acpi_dt_warn("%s: too many camera sensors for reset discovery",fdt_get_name(fdt,sensor,NULL));
	if(r->only_clocks)return;
	int chip=camera_regulator(fdt,sensor);
	if(chip<0)r->mixed=true;
	else if(r->regulator>0&&chip!=r->regulator){
		camera_skip_regulator(fdt,sensor,"different camera regulator");
		r->mixed=true;
	}else r->regulator=chip;
}

static bool camera_find_sensors(const void*fdt,int node,camss_resources*r){
	int child,sensor;
	bool found=false;
	fdt_for_each_subnode(child,fdt,node){
		if(!acpi_dt_is_enabled(fdt,child))continue;
		if(acpi_dt_is_compatible(fdt,child,"qcom,cam-sensor")){
			camera_check_supply(fdt,child,r);
			found=true;
			continue;
		}
		if(!camera_node_name(fdt,child,"i2c-bus"))continue;
		fdt_for_each_subnode(sensor,fdt,child){
			if(!acpi_dt_is_enabled(fdt,sensor)||!fdt_getprop(fdt,sensor,"compatible",NULL))continue;
			if(camera_link(fdt,sensor,NULL)){
				camera_check_supply(fdt,sensor,r);
				found=true;
			}
		}
	}
	return found;
}

/* A single oscillator beside the sensor, which nobody has to vote for. */
static bool camera_external_clock(const void*fdt,int sensor){
	uint64_t cells,hz;
	int length;
	const uint32_t*clock=fdt_getprop(fdt,sensor,"clocks",&length);
	if(!clock||length!=(int)sizeof(*clock))return false;
	int provider=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(clock[0]));
	return provider>=0&&acpi_dt_is_enabled(fdt,provider)&&
	       acpi_dt_is_compatible(fdt,provider,"fixed-clock")&&
	       !acpi_dt_get_integer(fdt,provider,"#clock-cells",&cells)&&!cells&&
	       !acpi_dt_get_integer(fdt,provider,"clock-frequency",&hz)&&hz&&hz<=UINT32_MAX;
}

/* Why a sensor on an ordinary bus cannot be published, or NULL. PEP asks before
 * the buses are, so that it does not power one which gets no connection. */
static const char*camera_serial_fault(const void*fdt,int sensor){
	uint64_t address,speed;
	int fault;
	const char*reason=camera_address(fdt,sensor,&address,&speed,&fault);
	if(reason)return reason;
	/* Its supplies would hang on the component of its clock. */
	if(camera_external_clock(fdt,sensor))return "clock without a component";
	aml_bytes resources;
	aml_bytes_init(&resources);
	if(dsdt_add_dt_resources(&resources,fdt,acpi_dt_parent(fdt,sensor)))reason="unpublished camera bus";
	aml_bytes_free(&resources);
	return reason;
}

/* A sensor can also be a client of an ordinary bus. It has no part in the
 * choice of the regulator which the sensors on the CCI share. */
static void camera_find_serial(const void*fdt,camss_resources*r){
	for(int node=-1;(node=acpi_dt_next_compatible(fdt,node,"qcom,cam-i2c-sensor"))>=0;){
		if(!acpi_dt_is_enabled(fdt,node)||!camera_serial_bus(fdt,acpi_dt_parent(fdt,node)))continue;
		const char*reason=camera_serial_fault(fdt,node);
		if(reason){
			/* The descriptor finds the same after the power plan. */
			if(!r->only_clocks)acpi_dt_warn("%s: %s, omitting the sensor",fdt_get_name(fdt,node,NULL),reason);
			continue;
		}
		if(r->sensor_count<ARRAY_SIZE(r->sensors))r->sensors[r->sensor_count++]=node;
		else acpi_dt_warn("%s: too many camera sensors",fdt_get_name(fdt,node,NULL));
	}
}

#ifdef DSDT_CAMERA_POWER
static int camera_ife_stream(const void*fdt,int aggregate);

/* Full TFE0 and CSID0 are a pair. Only publish the pixel path for a
 * validated nonsecure IFE mapping and an unambiguous CPAS top window. */
static int camera_first_cell(const void*fdt,const char*compatible){
	int result=-1;
	for(int node=-1;(node=acpi_dt_next_compatible(fdt,node,compatible))>=0;){
		uint64_t index;
		if(!acpi_dt_is_enabled(fdt,node)||acpi_dt_get_integer(fdt,node,"cell-index",&index)||index)
			continue;
		if(result>=0)return -1;
		result=node;
	}
	return result;
}

static void camera_pipeline(const void*fdt,camss_resources*r,dsdt_camera_plan*plan){
	dsdt_camera_pipeline pipeline={0};
	int cpas=camera_first_cell(fdt,"qcom,cam-cpas");
	int csid=camera_first_cell(fdt,"qcom,csid980");
	int ife=camera_first_cell(fdt,"qcom,mc_tfe980");
	if(cpas<0||csid<0||ife<0||camera_ife_stream(fdt,-1)<0)return;
	int region=fdt_stringlist_search(fdt,cpas,"reg-names","cam_cpas_top");
	if(region<0||acpi_dt_get_reg(fdt,cpas,region,&pipeline.cpas_base,&pipeline.cpas_size)||
	   (pipeline.cpas_base&3)||pipeline.cpas_size<0x100||
	   fdt_stringlist_search(fdt,cpas,"interconnect-names","cam_hf_0")<0||
	   fdt_stringlist_search(fdt,cpas,"interconnect-names","cam_sf_0")<0||
	   !dsdt_sm8750_camera_pipeline(fdt,plan->cci[0].provider,cpas,csid,ife,&pipeline)){
		acpi_dt_warn("incomplete camera interconnect description, omitting pixel path");
		return;
	}
	if(camera_add_range(r,pipeline.cpas_base,pipeline.cpas_size,false))plan->pipeline=pipeline;
}

static bool camera_data_pin(const char*function,const char*prefix){
	size_t n=strlen(prefix);
	if(strncmp(function,prefix,n))return false;
	for(const char*s=function+n;*s;s++)if(*s<'0'||*s>'9')return false;
	return true;
}

/* Match by pin, not by the order of phandles within a state. */
static int camera_pads(const void*fdt,int node,const char*on,const char*off,
                       dsdt_camera_pad*pads,size_t capacity,bool optional_sleep){
	dsdt_tlmm_pin active[4],sleep[4];
	if(capacity>ARRAY_SIZE(active))return 0;
	int n=dsdt_tlmm_state(fdt,node,on,false,active,capacity);
	int m=dsdt_tlmm_state(fdt,node,off,false,sleep,capacity);
	if(n<=0)return 0;
	if(optional_sleep&&m==-ENOENT){
		for(int i=0;i<n;i++)pads[i]=(dsdt_camera_pad){.active=active[i]};
		return n;
	}
	if(m!=n)return 0;
	for(int i=0;i<n;i++){
		int j;
		for(j=0;j<n;j++)if(active[i].number==sleep[j].number)break;
		if(j==n||active[i].mux!=sleep[j].mux)return 0;
		pads[i]=(dsdt_camera_pad){active[i],sleep[j]};
	}
	return n;
}

static bool camera_cci_pads(const void*fdt,int node,const int*sensors,size_t count,dsdt_camera_plan*plan){
	unsigned seen=0;
	for(size_t i=0;i<count;i++){
		int sensor=sensors[i],bus=acpi_dt_parent(fdt,sensor);
		uint64_t master;
		if(bus==node){
			if(acpi_dt_get_integer(fdt,sensor,"cci-master",&master))return false;
		}else if(bus<0||acpi_dt_get_integer(fdt,bus,"reg",&master))return false;
		if(master>1)return false;
		seen|=1U<<master;
	}
	/* Mainline supplies one state for the controller, including both masters. */
	bool shared=fdt_stringlist_search(fdt,node,"pinctrl-names","default")>=0;
	for(unsigned master=0;master<2;master++){
		if(!(seen&(1U<<master)))continue;
		dsdt_camera_pad pads[4];
		int n=shared?camera_pads(fdt,node,"default","sleep",pads,4,false):
			camera_pads(fdt,node,master?"m1_active":"m0_active",
			            master?"m1_suspend":"m0_suspend",pads,2,false);
		if(n!=2&&n!=4)return false;
		if(shared&&seen==3&&n!=4)return false;
		if(shared&&seen!=3)acpi_dt_warn("%s: shared CCI state selects %d pins for master %u",
			fdt_get_name(fdt,node,NULL),n,master);
		if(plan->pad_count+n>ARRAY_SIZE(plan->cci_pads))return false;
		int data=0,clock=0;
		for(int j=0;j<n;j++){
			const dsdt_tlmm_pin*pin=&pads[j].active;
			data+=camera_data_pin(pin->function,"cci_i2c_sda");
			clock+=camera_data_pin(pin->function,"cci_i2c_scl");
			for(size_t k=0;k<plan->pad_count;k++)
				if(plan->cci_pads[k].active.number==pin->number)return false;
			plan->cci_pads[plan->pad_count++]=pads[j];
		}
		if(data!=n/2||clock!=n/2)return false;
		if(shared)break;
	}
	return seen!=0;
}

static bool camera_mclk_pad(const void*fdt,int sensor,dsdt_camera_pad*pad){
	bool mainline=fdt_stringlist_search(fdt,sensor,"pinctrl-names","default")>=0;
	if(!camera_pads(fdt,sensor,mainline?"default":"cam_default",
	               mainline?"sleep":"cam_suspend",pad,1,mainline))return false;
	const char*function=pad->active.function;
	return camera_data_pin(function,"cam_mclk")||camera_data_pin(function,"cam_aon_mclk")||
	       camera_data_pin(function,"cam_asc_mclk");
}

static bool camera_clock_input(const void*fdt,int node,bool sensor,dsdt_camera_clock*clock){
	const char*prefix=sensor?"cam_bist_mclk_cc_mclk":"cam_cc_cci_";
	uint64_t hz;
	int length;
	const uint32_t*cells=fdt_getprop(fdt,node,"clocks",&length);
	if(!cells||length<=0||length%sizeof(*cells))return false;
	size_t left=(size_t)length/sizeof(*cells);
	if(sensor){
		/* A single external oscillator needs no CAM_BIST vote or output pin. */
		if(left==1)return camera_external_clock(fdt,node);
		if(acpi_dt_get_integer(fdt,node,"clock-rates",&hz)&&
		   acpi_dt_get_integer(fdt,node,"clock-frequency",&hz)&&
		   acpi_dt_get_integer(fdt,node,"assigned-clock-rates",&hz))return false;
		if(!hz||hz>UINT32_MAX)return false;
	}else hz=0;
	while(left){
		uint64_t args;
		int provider=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(cells[0]));
		if(provider<0||acpi_dt_get_integer(fdt,provider,"#clock-cells",&args)||args>=left)return false;
		if(args==1){
			uint32_t rate=(uint32_t)hz,cbcr;
			const char*name=dsdt_qcom_camera_clock(fdt,provider,fdt32_to_cpu(cells[1]),&rate,&cbcr);
			if(name&&!strncmp(name,prefix,strlen(prefix))){
				const char*suffix=name+strlen(prefix);
				if(clock->name||suffix[0]<'0'||suffix[0]>(sensor?'7':'2')||strcmp(suffix+1,"_clk"))return false;
				*clock=(dsdt_camera_clock){name,rate,provider,cbcr,(unsigned)(suffix[0]-'0')};
			}
		}
		cells+=args+1;
		left-=args+1;
	}
	return clock->name!=NULL;
}

/* Narrow a range to the consumer's limits, which the downstream binding
 * indexes by the supply's name. */
static bool camera_supply_limits(const void*fdt,int node,const char*name,uint32_t*low,uint32_t*high){
	static const char*const bounds[]={"rgltr-min-voltage","rgltr-max-voltage"};
	int i=fdt_stringlist_search(fdt,node,"regulator-names",name),len;
	if(i<0)return false;
	for(unsigned n=0;n<ARRAY_SIZE(bounds);n++){
		const uint32_t*cells=fdt_getprop(fdt,node,bounds[n],&len);
		if(!cells||len%4||i>=len/4)return false;
		uint32_t uv=fdt32_to_cpu(cells[i]);
		if(n){
			if(uv<*high)*high=uv;
		}else if(uv>*low)*low=uv;
	}
	return true;
}

/* The lowest voltage which both the range and the regulator allow, or a
 * buck-boost regulator's DT initial voltage when it falls within that range. */
static bool camera_rail(const void*fdt,int regulator,uint32_t low,uint32_t high,
                        bool allow_bob,dsdt_camera_vote*vote){
	uint64_t minimum,maximum;
	dsdt_rpmh_rail_id id;
	if(!dsdt_rpmh_rail(fdt,regulator,&id)||(!allow_bob&&strcmp(id.kind,"ldo"))||
	   !dsdt_camera_rail(&id,vote)||
	   acpi_dt_get_integer(fdt,regulator,"regulator-min-microvolt",&minimum)||
	   acpi_dt_get_integer(fdt,regulator,"regulator-max-microvolt",&maximum))return false;
	if(minimum<low)minimum=low;
	if(maximum>high)maximum=high;
	if(minimum>maximum)return false;
	if(!strcmp(id.kind,"bob")){
		uint64_t initial;
		if(!acpi_dt_get_integer(fdt,regulator,"qcom,init-voltage",&initial)&&
		   initial>=minimum&&initial<=maximum)minimum=initial;
	}
	vote->uv=(uint32_t)minimum;
	return true;
}

/* Map consumer load current and regulator mode thresholds to a PMIC BOB hardware mode. */
static uint8_t camera_bob_mode(const void*fdt,int node,const char*name,int regulator){
	static const uint8_t pmic5[5]={2,0,4,6,7};
	static const uint8_t pmic4[5]={0,0,1,2,3};
	int parent=acpi_dt_parent(fdt,regulator),index=fdt_stringlist_search(fdt,node,"regulator-names",name);
	int load_len,mode_len,thresh_len;
	if(parent<0||index<0)return 7;
	const char*type=fdt_getprop(fdt,parent,"qcom,regulator-type",NULL);
	const uint8_t*table=NULL;
	if(type&&(!strcmp(type,"pmic5-bob")||!strcmp(type,"pmic7-bob")))table=pmic5;
	else if(type&&!strcmp(type,"pmic4-bob"))table=pmic4;
	if(!table)return 7;
	const uint32_t*loads=fdt_getprop(fdt,node,"rgltr-load-current",&load_len);
	const uint32_t*modes=fdt_getprop(fdt,parent,"qcom,supported-modes",&mode_len);
	const uint32_t*thresholds=fdt_getprop(fdt,parent,"qcom,mode-threshold-currents",&thresh_len);
	if(!loads||load_len%4||index>=load_len/4||!modes||!thresholds||
	   mode_len<=0||mode_len%4||mode_len!=thresh_len)return 7;
	uint32_t load=fdt32_to_cpu(loads[index]);
	uint8_t chosen=7;
	for(int i=0;i<mode_len/4;i++){
		uint32_t generic=fdt32_to_cpu(modes[i]);
		if(fdt32_to_cpu(thresholds[i])>load||generic>=5)continue;
		if(table==pmic5&&!table[generic])continue;
		chosen=table[generic];
	}
	return chosen;
}

static int camera_phandle(const void*fdt,int node,const char*property){
	uint64_t phandle;
	if(acpi_dt_get_integer(fdt,node,property,&phandle)||!phandle||phandle>UINT32_MAX)return -1;
	return acpi_dt_node_by_phandle(fdt,(uint32_t)phandle);
}

/* Select the intersection of regulator limits, analogue requirements and
 * the consumer's voltages. */
static int camera_phy_supply(const void*fdt,int node,int index,bool pll,
                             const dsdt_camera_soc*soc,dsdt_camera_vote*vote){
	char name[36];
	const char*rail=pll?"1p2":"0p9";
	uint32_t low=pll?soc->pll_min_uv:soc->analog_min_uv;
	uint32_t high=pll?soc->pll_max_uv:soc->analog_max_uv;
	if(index<0){
		snprintf(name,sizeof(name),"csi-vdd-%s",rail);
		if(!camera_supply_limits(fdt,node,name,&low,&high))return -1;
		snprintf(name,sizeof(name),"csi-vdd-%s-supply",rail);
	}else snprintf(name,sizeof(name),"vdd-csiphy%d-%s-supply",index,rail);
	int regulator=camera_phandle(fdt,node,name);
	if(regulator<0||!acpi_dt_is_enabled(fdt,regulator)||!camera_rail(fdt,regulator,low,high,false,vote))return -1;
	return regulator;
}

/* What else hangs on a module's rails is of no use without its sensor. */
static const char*const camera_modules[]={
	"qcom,cam-sensor","qcom,cam-i2c-sensor","qcom,eeprom","qcom,cam-i2c-eeprom",
	"qcom,actuator","qcom,ois","qcom,camera-flash",
};

static const char*const camera_supply_names[CAMERA_SUPPLIES][2]={
	[CAMERA_VIO]={"cam_vio","vddio"},
	[CAMERA_VDIG]={"cam_vdig","vddd"},
	[CAMERA_VANA]={"cam_vana","vdda"},
	[CAMERA_VAF]={"cam_vaf","afvdd"},
	[CAMERA_BOB]={"cam_bob",NULL},
};

/* A fixed regulator which one pin turns on. The delay after a sensor's
 * supplies covers a millisecond, and nobody votes for what feeds the switch. */
static bool camera_switch(const void*fdt,int regulator,uint32_t low,uint32_t high,dsdt_camera_supply*s){
	const char*property=fdt_getprop(fdt,regulator,"gpio",NULL)?"gpio":"gpios";
	const uint32_t*cells=acpi_dt_gpio_at(fdt,regulator,property,0);
	uint64_t uv,delay;
	if(!cells||fdt_getprop(fdt,regulator,"vin-supply",NULL)||
	   acpi_dt_get_integer(fdt,regulator,"regulator-min-microvolt",&uv)||uv<low||uv>high)return false;
	int provider=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(cells[0]));
	if(provider<0||!acpi_dt_compatible_contains(fdt,provider,"-tlmm"))return false;
	if(fdt_getprop(fdt,regulator,"startup-delay-us",NULL)&&
	   (acpi_dt_get_integer(fdt,regulator,"startup-delay-us",&delay)||delay>1000))return false;
	if(dsdt_tlmm_state(fdt,regulator,NULL,true,&s->pin,1)!=1||s->pin.number!=fdt32_to_cpu(cells[1]))return false;
	s->high=fdt_getprop(fdt,regulator,"enable-active-high",NULL)!=NULL;
	return true;
}

/* Zero when the module has no such supply, negative when it has one that cannot be driven. */
static int camera_supply(const void*fdt,int sensor,unsigned role,bool vendor,bool serial,dsdt_camera_supply*s){
	const char*name=camera_supply_names[role][vendor?0:1];
	uint32_t low=0,high=UINT32_MAX;
	char property[24];
	int node=sensor;
	if(!name||(role==CAMERA_BOB&&!serial))return 0;
	snprintf(property,sizeof(property),"%s-supply",name);
	/* Downstream the lens is a node of its own. */
	if(vendor&&role==CAMERA_VAF&&!fdt_getprop(fdt,sensor,property,NULL)){
		if(!fdt_getprop(fdt,sensor,"actuator-src",NULL))return 0;
		node=camera_phandle(fdt,sensor,"actuator-src");
		if(node<0)return -1;
		if(!acpi_dt_is_enabled(fdt,node))return 0;
	}
	if(!fdt_getprop(fdt,node,property,NULL))return 0;
	int regulator=camera_phandle(fdt,node,property);
	if(regulator<0||!acpi_dt_is_enabled(fdt,regulator)||
	   (vendor&&!camera_supply_limits(fdt,node,name,&low,&high)))return -1;
	*s=(dsdt_camera_supply){0};
	if(acpi_dt_is_compatible(fdt,regulator,"regulator-fixed")){
		if(role==CAMERA_BOB||!camera_switch(fdt,regulator,low,high,s))return -1;
	}else if(!camera_rail(fdt,regulator,low,high,role==CAMERA_BOB,&s->rail))return -1;
	if(role==CAMERA_BOB)s->rail.mode=camera_bob_mode(fdt,node,name,regulator);
	static const char*const serial_bob_siblings[]={"qcom,cam-i2c-eeprom"};
	const char*const*except=role==CAMERA_BOB?serial_bob_siblings:camera_modules;
	size_t except_count=role==CAMERA_BOB?ARRAY_SIZE(serial_bob_siblings):ARRAY_SIZE(camera_modules);
	s->keep=fdt_getprop(fdt,regulator,"regulator-always-on",NULL)||
	        fdt_getprop(fdt,regulator,"regulator-boot-on",NULL)||
	        dsdt_supply_shared(fdt,regulator,sensor,except,except_count);
	return 1;
}

/* PEP writes a pin as it is told and counts no users, so nothing else may own it. */
static bool camera_pin_used(const void*fdt,const camss_resources*r,const dsdt_camera_plan*plan,uint32_t pin){
	const uint32_t*cells;
	for(size_t i=0;i<plan->pad_count;i++)if(plan->cci_pads[i].active.number==pin)return true;
	for(unsigned i=0;i<plan->sensors;i++){
		if(plan->mclk_pads[i].active.number==pin)return true;
		for(unsigned role=0;role<CAMERA_SUPPLIES;role++){
			const dsdt_camera_supply*s=&plan->supplies[i][role];
			if((plan->supplied[i]&(1U<<role))&&!s->rail.name[0]&&s->pin.number==pin)return true;
		}
	}
	for(size_t i=0;i<r->sensor_count;i++)
		if(camera_reset(fdt,r->sensors[i],&cells)&&(!cells||fdt32_to_cpu(cells[1])==pin))return true;
	return false;
}

/* Record the power-up order of a sensor's supplies. A buck-boost pre-regulator
 * goes first; serial-bus sensors then follow DT regulator-names, while CCI keeps the default. */
static uint8_t camera_supply_order(const void*fdt,int sensor,unsigned mask,
                                   bool vendor,bool serial,uint8_t*order){
	static const uint8_t defaults[]={CAMERA_VIO,CAMERA_VDIG,CAMERA_VANA,CAMERA_VAF};
	unsigned added=0;
	uint8_t count=0;
	if(mask&(1U<<CAMERA_BOB)){
		order[count++]=CAMERA_BOB;
		added|=1U<<CAMERA_BOB;
	}
	if(serial&&vendor){
		int names=fdt_stringlist_count(fdt,sensor,"regulator-names");
		for(int i=0;i<names;i++){
			const char*name=fdt_stringlist_get(fdt,sensor,"regulator-names",i,NULL);
			if(!name)continue;
			for(unsigned role=0;role<CAMERA_SUPPLIES;role++){
				const char*want=camera_supply_names[role][0];
				if(!want||strcmp(name,want)||!(mask&(1U<<role))||(added&(1U<<role)))continue;
				order[count++]=(uint8_t)role;
				added|=1U<<role;
			}
		}
	}
	for(size_t i=0;i<ARRAY_SIZE(defaults);i++){
		unsigned role=defaults[i];
		if(!(mask&(1U<<role))||(added&(1U<<role)))continue;
		order[count++]=(uint8_t)role;
		added|=1U<<role;
	}
	return count;
}

/* Let PEP power a sensor from the platform's regulators. A module behind a
 * camera regulator of its own stays with the driver. Publish all or nothing. */
static void camera_supplies(const void*fdt,const camss_resources*r,int sensor,unsigned slot,dsdt_camera_plan*plan){
	const unsigned required=1U<<CAMERA_VIO|1U<<CAMERA_VDIG|1U<<CAMERA_VANA;
	dsdt_camera_supply found[CAMERA_SUPPLIES];
	bool vendor=fdt_getprop(fdt,sensor,"cam_vio-supply",NULL)!=NULL;
	bool serial=camera_serial_bus(fdt,acpi_dt_parent(fdt,sensor));
	int io=camera_phandle(fdt,sensor,vendor?"cam_vio-supply":"vddio-supply");
	unsigned mask=0;
	if(io<0||acpi_dt_is_compatible(fdt,acpi_dt_parent(fdt,io),"will,wl2868c"))return;
	for(unsigned role=0;role<CAMERA_SUPPLIES;role++){
		dsdt_camera_supply*s=&found[role];
		int result=camera_supply(fdt,sensor,role,vendor,serial,s);
		if(!result)continue;
		bool pin=result>0&&!s->rail.name[0];
		bool taken=pin&&camera_pin_used(fdt,r,plan,s->pin.number);
		for(unsigned i=0;result>0&&i<role;i++){
			if(!(mask&(1U<<i))||pin!=!found[i].rail.name[0])continue;
			taken|=pin?found[i].pin.number==s->pin.number:!strcmp(found[i].rail.name,s->rail.name);
		}
		if(result<0||taken){
			acpi_dt_warn("%s: %s %s, the sensor stays unpowered",fdt_get_name(fdt,sensor,NULL),
				taken?"shared":"unusable",camera_supply_names[role][vendor?0:1]);
			return;
		}
		mask|=1U<<role;
	}
	if((mask&required)!=required){
		acpi_dt_warn("%s: incomplete supplies, the sensor stays unpowered",fdt_get_name(fdt,sensor,NULL));
		return;
	}
	for(unsigned role=0;role<CAMERA_SUPPLIES;role++)if(mask&(1U<<role))plan->supplies[slot][role]=found[role];
	plan->supply_count[slot]=camera_supply_order(fdt,sensor,mask,vendor,serial,plan->supply_order[slot]);
	plan->supplied[slot]=(uint8_t)mask;
}

static bool camera_phy_clocks(const void*fdt,int node,int index,uint32_t hz,dsdt_camera_phy*p){
	char rx[32],timer[32];
	int len;
	const uint32_t*cells=fdt_getprop(fdt,node,"clocks",&len);
	if(!cells||len<=0||len%4)return false;
	snprintf(rx,sizeof(rx),"cam_cc_csiphy%d_clk",index);
	snprintf(timer,sizeof(timer),"cam_cc_csi%dphytimer_clk",index);
	for(int left=len/4;left>0;){
		int provider=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(*cells));
		uint64_t args;
		if(provider<0||acpi_dt_get_integer(fdt,provider,"#clock-cells",&args)||args>=(unsigned)left)
			return false;
		if(args==1){
			uint32_t rate=hz,reg;
			const char*branch=dsdt_qcom_camera_clock(fdt,provider,fdt32_to_cpu(cells[1]),&rate,&reg);
			if(branch){
				dsdt_camera_clock*clk=!strcmp(branch,rx)?&p->rx:!strcmp(branch,timer)?&p->timer:NULL;
				if(clk){
					if(clk->name)return false;
					*clk=(dsdt_camera_clock){branch,rate,provider,reg,(unsigned)index};
				}
			}
		}
		cells+=1+args;
		left-=1+(int)args;
	}
	return p->rx.name&&p->timer.name&&p->rx.provider==p->timer.provider;
}

static void camera_add_phy(const void*fdt,int sensor,int aggregate,dsdt_camera_plan*plan){
	uint64_t index;
	int node=aggregate;
	if(aggregate>=0){
		int port;
		if(!camera_link(fdt,sensor,&port)||acpi_dt_get_integer(fdt,port,"reg",&index))return;
	}else{
		if(acpi_dt_get_integer(fdt,sensor,"csiphy-sd-index",&index))return;
		for(int phy=-1;(phy=acpi_dt_next_compatible(fdt,phy,"qcom,csiphy"))>=0;){
			uint64_t id;
			if(!acpi_dt_is_enabled(fdt,phy)||acpi_dt_get_integer(fdt,phy,"cell-index",&id)||id!=index)
				continue;
			if(node>=0)return;
			node=phy;
		}
	}
	if(node<0||index>=ARRAY_SIZE(plan->phy))return;
	for(unsigned i=0;i<plan->receivers;i++)if(plan->phy[i].rx.index==index)return;
	int supply_index=aggregate<0?-1:(int)index;
	dsdt_camera_phy phy={0};
	int pll=camera_phy_supply(fdt,node,supply_index,true,plan->soc,&phy.pll);
	int analog=camera_phy_supply(fdt,node,supply_index,false,plan->soc,&phy.analog);
	if(pll<0||analog<0||pll==analog||!strcmp(phy.pll.name,phy.analog.name)||
	   !camera_phy_clocks(fdt,node,(int)index,plan->soc->phy_rate,&phy)||
	   phy.rx.provider!=plan->cci[0].provider){
		acpi_dt_warn("%s: incomplete camera PHY power resources",fdt_get_name(fdt,node,NULL));
		return;
	}
	plan->phy[plan->receivers++]=phy;
}

/* PEP is emitted before node ownership is recorded. Use the same enabled
 * receiver/sensor matching rules as CMSS and resolve every clock before
 * publishing any power resources. A shared CCI needs one vote. */
bool dsdt_camera_power_plan(acpi_dt_context*context,dsdt_camera_plan*plan){
	const void*fdt=context->fdt;
	camss_resources r={.only_clocks=true};
	bool phy=false,csid=false,ife=false;
	int aggregate=-1;
	unsigned users[ARRAY_SIZE(plan->mclk)]={0};
	memset(plan,0,sizeof(*plan));
	plan->soc=&dsdt_sm8750_camera;
	if(!acpi_dt_is_compatible(fdt,0,plan->soc->compatible))return false;
	for(int node=fdt_next_node(fdt,-1,NULL);node>=0;node=fdt_next_node(fdt,node,NULL)){
		size_t first=r.sensor_count;
		if(!acpi_dt_is_compatible(fdt,node,"qcom,cci")&&
		   !acpi_dt_is_compatible(fdt,node,"qcom,sm8750-cci")&&
		   !acpi_dt_is_compatible(fdt,node,"qcom,msm8996-cci"))continue;
		if(!acpi_dt_is_enabled(fdt,node)||!camera_find_sensors(fdt,node,&r))continue;
		if(!camera_collect(fdt,node,&r))return false;
		if(plan->buses>=ARRAY_SIZE(plan->cci)||
		   !camera_clock_input(fdt,node,false,&plan->cci[plan->buses])){
			acpi_dt_warn("%s: unavailable CCI clock",fdt_get_name(fdt,node,NULL));
			return false;
		}
		if(!camera_cci_pads(fdt,node,&r.sensors[first],r.sensor_count-first,plan)){
			acpi_dt_warn("%s: invalid CCI pin state",fdt_get_name(fdt,node,NULL));
			return false;
		}
		for(unsigned i=0;i<plan->buses;i++)
			if(plan->cci[i].index==plan->cci[plan->buses].index||
			   plan->cci[i].provider!=plan->cci[plan->buses].provider)return false;
		plan->buses++;
	}
	if(!plan->buses||!r.sensor_count)return false;
	camera_find_serial(fdt,&r);
	for(int node=-1;(node=acpi_dt_next_matching(context,&camss_acpi,node))>=0;){
		if(acpi_dt_is_compatible(fdt,node,"qcom,sm8750-camss")){
			aggregate=node;
			phy=csid=ife=true;
		}
		phy|=acpi_dt_is_compatible(fdt,node,"qcom,csiphy");
		csid|=acpi_dt_is_compatible(fdt,node,"qcom,csid980");
		ife|=acpi_dt_is_compatible(fdt,node,"qcom,mc_tfe980");
		if(!camera_collect(fdt,node,&r))return false;
	}
	if(!phy||!csid||!ife)return false;
	for(size_t i=0;i<r.sensor_count;i++){
		int sensor=r.sensors[i];
		dsdt_camera_clock clock={0};
		if(!camera_clock_input(fdt,sensor,true,&clock)){
			acpi_dt_warn("%s: unavailable sensor clock or unsupported rate, CCI only",fdt_get_name(fdt,sensor,NULL));
			continue;
		}
		if(!clock.name){
			camera_add_phy(fdt,sensor,aggregate,plan);
			continue;
		}
		dsdt_camera_pad pad;
		if(!camera_mclk_pad(fdt,sensor,&pad)){
			acpi_dt_warn("%s: invalid sensor pin state, CCI only",fdt_get_name(fdt,sensor,NULL));
			continue;
		}
		unsigned j;
		for(j=0;j<plan->sensors;j++){
			if(!strcmp(clock.name,plan->mclk[j].name))break;
			if(plan->mclk_pads[j].active.number==pad.active.number){
				acpi_dt_warn("%s: shared pin for distinct sensor clocks",clock.name);
				return false;
			}
		}
		if(j<plan->sensors){
			if(clock.rate!=plan->mclk[j].rate||plan->mclk_pads[j].active.number!=pad.active.number){
				acpi_dt_warn("%s: conflicting sensor clock rates",clock.name);
				return false;
			}
			users[j]++;
			camera_add_phy(fdt,sensor,aggregate,plan);
			continue;
		}
		if(j==ARRAY_SIZE(plan->mclk))return false;
		plan->mclk_pads[j]=pad;
		plan->mclk[plan->sensors++]=clock;
		plan->nodes[j]=sensor;
		users[j]=1;
		camera_add_phy(fdt,sensor,aggregate,plan);
	}
	/* Every pin is known now. The component of a shared clock cannot tell its sensors apart. */
	for(unsigned i=0;i<plan->sensors;i++)if(users[i]==1)camera_supplies(fdt,&r,plan->nodes[i],i,plan);
	if(plan->receivers&&aggregate<0)camera_pipeline(fdt,&r,plan);
	return true;
}

/* Expose a single read-only observation field per clock. No access
 * to CAMCC or MCLKCC is made by discovery or before a core vote. */
static bool camera_field(aml_bytes*fields,const void*fdt,int node,uint32_t offset,
                         const char*region,const char*field){
	uint64_t base,size;
	aml_field_entry entry={field,0};
	if(node<0||!acpi_dt_is_enabled(fdt,node)||acpi_dt_get_reg(fdt,node,0,&base,&size)||
	   (base&3)||(offset&3)||size<4||offset>size-4||base>UINT64_MAX-offset-3)return false;
	aml_gen_operation_region(fields,region,0,base+offset,4);
	aml_gen_field(fields,region,&entry,1);
	return true;
}

/* A zero result bit denotes a prerequisite. Leave the method immediately
 * if that gate is closed. An individual branch contributes its own bit. */
static void camera_test(aml_bytes*body,const char*field,uint32_t mask,uint32_t expected,uint32_t bit){
	aml_bytes ref,bits,masked,value,predicate,statement,local,null;
	aml_bytes_init(&ref);
	aml_gen_name_ref(&ref,field);
	aml_bytes_init(&bits);
	aml_gen_integer(&bits,mask);
	aml_bytes_init(&null);
	aml_bytes_append_byte(&null,0);
	aml_bytes_init(&masked);
	aml_gen_and(&masked,&ref,&bits,&null);
	aml_bytes_init(&value);
	aml_gen_integer(&value,expected);
	aml_bytes_init(&local);
	aml_gen_local(&local,0);
	aml_bytes_init(&predicate);
	aml_bytes_init(&statement);
	if(bit){
		aml_bytes flag;
		aml_bytes_init(&flag);
		aml_gen_integer(&flag,bit);
		aml_gen_equal(&predicate,&masked,&value);
		aml_gen_or(&statement,&local,&flag,&local);
		aml_bytes_free(&flag);
	}else{
		aml_gen_not_equal(&predicate,&masked,&value);
		aml_gen_return(&statement,&local);
	}
	aml_gen_if_else(body,&predicate,&statement,NULL);
	aml_bytes_free(&statement);
	aml_bytes_free(&predicate);
	aml_bytes_free(&local);
	aml_bytes_free(&value);
	aml_bytes_free(&masked);
	aml_bytes_free(&null);
	aml_bytes_free(&bits);
	aml_bytes_free(&ref);
}

/* GCC gates with HW_CTL may report CLK_OFF while waiting for a request.
 * Still require the enable vote and check halt on software-controlled gates. */
static void camera_hwcg(aml_bytes*body,const char*field,uint32_t hwcg){
	aml_bytes ref,bits,null,masked,zero,predicate,statement;
	if(!hwcg){
		camera_test(body,field,0x80000001U,1,0);
		return;
	}
	camera_test(body,field,1,1,0);
	aml_bytes_init(&ref);
	aml_gen_name_ref(&ref,field);
	aml_bytes_init(&bits);
	aml_gen_integer(&bits,hwcg);
	aml_bytes_init(&null);
	aml_bytes_append_byte(&null,0);
	aml_bytes_init(&masked);
	aml_gen_and(&masked,&ref,&bits,&null);
	aml_bytes_init(&zero);
	aml_gen_integer(&zero,0);
	aml_bytes_init(&predicate);
	aml_gen_equal(&predicate,&masked,&zero);
	aml_bytes_init(&statement);
	camera_test(&statement,field,0x80000001U,1,0);
	aml_gen_if_else(body,&predicate,&statement,NULL);
	aml_bytes_free(&statement);
	aml_bytes_free(&predicate);
	aml_bytes_free(&zero);
	aml_bytes_free(&masked);
	aml_bytes_free(&null);
	aml_bytes_free(&bits);
	aml_bytes_free(&ref);
}


static void camera_pipeline_status(aml_bytes*body,const dsdt_camera_pipeline*p){
	const uint32_t power=0x80000001U;
	/* TFE may be off while the fabric stays active. Report the actual
	 * GDSCR so the driver can confirm collapse before unmapping pages. */
	camera_test(body,"FGDS",power,1,1U<<29);
	camera_test(body,"FGDS",power,0x80000000U,1U<<27);
	for(unsigned n=0;n<2;n++){
		const dsdt_camera_gate*list=n?p->tfe:p->fabric;
		size_t count=n?ARRAY_SIZE(p->tfe):ARRAY_SIZE(p->fabric);
		if(n)camera_test(body,"FGDS",power,0x80000000U,0);
		for(size_t i=0;i<count;i++){
			char field[]="BFA0";
			if(n)field[1]='T';
			field[3]="0123456789ABCDEF"[i];
			camera_hwcg(body,field,list[i].hwcg);
		}
		camera_test(body,n?"FGDS":"TGDS",power,0x80000000U,1U<<(26+n*2));
	}
}

static void camera_clock_status(aml_bytes*device,const void*fdt,const dsdt_camera_plan*plan){
	/* Check the always-visible GCC gates before any CAMCC register.
	 * CBCR must have CLK_ENABLE set and CLK_OFF clear. */
	const uint32_t cbcr=0x80000001U;
	const dsdt_camera_soc*soc=plan->soc;
	const int gcc=acpi_dt_find_compatible(fdt,soc->gcc);
	const int cam=plan->cci[0].provider;
	const dsdt_camera_pipeline*pipeline=&plan->pipeline;
	aml_bytes fields,body,local,arg,zero,one,predicate,statement,version;
	aml_bytes_init(&fields);
	if(!camera_field(&fields,fdt,gcc,soc->ahb,"RGCA","GCAH")||
	   !camera_field(&fields,fdt,gcc,soc->xo,"RGCX","GCXO")||
	   (plan->sensors&&!camera_field(&fields,fdt,gcc,soc->mclk_ahb,"RGMA","GMAH"))||
	   !camera_field(&fields,fdt,gcc,soc->hf_axi,"RGHF","GHFA")||
	   !camera_field(&fields,fdt,cam,0x113c4,"RDAH","DRAH")||
	   !camera_field(&fields,fdt,cam,0x113c0,"RDXO","DRXO")||
	   !camera_field(&fields,fdt,cam,0x1137c,"RGDC","GDCK")||
	   !camera_field(&fields,fdt,cam,soc->titan,"RGDS","TGDS")||
	   !camera_field(&fields,fdt,cam,soc->top_ahb,"RCAH","CTAH"))goto invalid;
	for(unsigned i=0;i<plan->buses+plan->sensors;i++){
		bool sensor=i>=plan->buses;
		const dsdt_camera_clock*c=sensor?&plan->mclk[i-plan->buses]:&plan->cci[i];
		char region[]="RCC0",field[]="BCC0";
		if(sensor)region[1]=field[1]='M';
		region[3]=field[3]=(char)('0'+c->index);
		if(!camera_field(&fields,fdt,c->provider,c->cbcr,region,field))goto invalid;
	}
	for(unsigned i=0;i<plan->receivers;i++){
		const dsdt_camera_phy*p=plan->phy+i;
		char region[]="RPH0",field[]="BPH0";
		region[3]=field[3]=(char)('0'+p->rx.index);
		if(!camera_field(&fields,fdt,cam,p->rx.cbcr,region,field))goto invalid;
		region[1]=field[1]='T';
		if(!camera_field(&fields,fdt,cam,p->timer.cbcr,region,field))goto invalid;
	}
	if(pipeline->cpas_size){
		if(!camera_field(&fields,fdt,cam,pipeline->tfe_gdscr,"RFGD","FGDS"))goto invalid;
		for(unsigned n=0;n<2;n++){
			const dsdt_camera_gate*list=n?pipeline->tfe:pipeline->fabric;
			size_t count=n?ARRAY_SIZE(pipeline->tfe):ARRAY_SIZE(pipeline->fabric);
			for(size_t i=0;i<count;i++){
				char region[]="RFA0",field[]="BFA0";
				if(n)region[1]=field[1]='T';
				region[3]=field[3]="0123456789ABCDEF"[i];
				if(!camera_field(&fields,fdt,list[i].provider,list[i].reg,region,field))goto invalid;
			}
		}
	}
	aml_bytes_append_bytes(device,&fields);
	aml_bytes_init(&body);
	aml_bytes_init(&local);
	aml_gen_local(&local,0);
	aml_bytes_init(&arg);
	aml_gen_arg(&arg,0);
	aml_bytes_init(&zero);
	aml_gen_integer(&zero,0);
	aml_bytes_init(&one);
	aml_gen_integer(&one,1);
	aml_bytes_init(&predicate);
	aml_gen_equal(&predicate,&arg,&zero);
	aml_bytes_init(&version);
	aml_gen_integer(&version,0x43535409U);
	aml_bytes_init(&statement);
	aml_gen_return(&statement,&version);
	aml_gen_if_else(&body,&predicate,&statement,NULL);
	aml_gen_store(&body,&zero,&local);
	/* The critical GCC CBCRs are present in the mandatory initializers
	 * rather than the clock index. HW_CTL is bit 1 in that layout. */
	camera_hwcg(&body,"GCAH",2);
	camera_hwcg(&body,"GCXO",2);
	if(plan->sensors)camera_hwcg(&body,"GMAH",2);
	camera_test(&body,"DRAH",cbcr,1,0);
	camera_test(&body,"DRXO",cbcr,1,0);
	camera_test(&body,"GDCK",cbcr,1,1U<<24);
	camera_test(&body,"TGDS",cbcr,1,1U<<30);
	camera_test(&body,"TGDS",cbcr,0x80000000U,1U<<25);
	camera_test(&body,"TGDS",cbcr,0x80000000U,0);
	camera_hwcg(&body,"GHFA",2);
	camera_test(&body,"CTAH",cbcr,1,1);
	camera_test(&body,"CTAH",cbcr,1,0);
	for(unsigned i=0;i<plan->buses+plan->sensors;i++){
		bool sensor=i>=plan->buses;
		const dsdt_camera_clock*c=sensor?&plan->mclk[i-plan->buses]:&plan->cci[i];
		char field[]="BCC0";
		if(sensor)field[1]='M';
		field[3]=(char)('0'+c->index);
		camera_test(&body,field,cbcr,1,1U<<((sensor?4:1)+c->index));
	}
	for(unsigned i=0;i<plan->receivers;i++){
		unsigned index=plan->phy[i].rx.index;
		char field[]="BPH0";
		field[3]=(char)('0'+index);
		camera_test(&body,field,cbcr,1,1U<<(12+index));
		field[1]='T';
		camera_test(&body,field,cbcr,1,1U<<(18+index));
	}
	if(pipeline->cpas_size)camera_pipeline_status(&body,pipeline);
	aml_gen_return(&body,&local);
	aml_gen_method(device,"CSTS",1,true,&body);
	aml_bytes_free(&body);
	aml_bytes_free(&local);
	aml_bytes_free(&arg);
	aml_bytes_free(&zero);
	aml_bytes_free(&one);
	aml_bytes_free(&predicate);
	aml_bytes_free(&statement);
	aml_bytes_free(&version);
	aml_bytes_free(&fields);
	return;
invalid:
	aml_bytes_free(&fields);
	acpi_dt_warn("camera branch registers unavailable, omitting clock status");
}

#define CAMERA_UNREACHABLE UINT8_MAX

/* Connect the powered sensors which are not behind a CCI. The connections
 * count from one in the order of the resources. */
static void camera_add_serial(acpi_dt_context*context,const camss_resources*r,aml_bytes*resources,
                              const char**dependencies,size_t*count,unsigned used,uint8_t*connections){
	const dsdt_camera_plan*plan=context->camera_plan;
	const void*fdt=context->fdt;
	for(size_t n=0;n<r->sensor_count;n++){
		int node=r->sensors[n];
		unsigned i=0;
		if(!camera_serial_bus(fdt,acpi_dt_parent(fdt,node)))continue;
		while(plan&&i<plan->sensors&&(plan->nodes[i]!=node||!plan->supplied[i]))i++;
		if(!plan||i==plan->sensors){
			acpi_dt_warn("%s: not powered by the platform, omitting its connection",fdt_get_name(fdt,node,NULL));
			continue;
		}
		connections[i]=camera_add_connection(context,node,resources,dependencies,count)?
			(uint8_t)++used:CAMERA_UNREACHABLE;
	}
}

/* Name the clocks of the sensors that the platform powers, and which of its
 * supplies, so that the driver does not look for a regulator. Then come the
 * serial connection of the sensor, or zero behind a CCI, and the component
 * whose P-state 1 has the supplies on. */
static void camera_supply_method(aml_bytes*device,const dsdt_camera_plan*plan,const uint8_t*connections,unsigned count){
	aml_bytes fields,package,body;
	if(!count)return;
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,2);
	aml_gen_integer(&fields,count);
	for(unsigned i=0;i<plan->sensors;i++){
		if(!plan->supplied[i])continue;
		aml_gen_integer(&fields,plan->mclk[i].index);
		aml_gen_integer(&fields,plan->supplied[i]&CAMERA_CSUP_MASK);
		aml_gen_integer(&fields,plan->mclk[i].rate);
		aml_gen_integer(&fields,connections[i]);
		aml_gen_integer(&fields,dsdt_camera_supply_component(plan,i));
	}
	aml_bytes_init(&package);
	aml_gen_package(&package,2+5*count,&fields);
	aml_bytes_init(&body);
	aml_gen_return(&body,&package);
	aml_gen_method(device,"CSUP",0,false,&body);
	aml_bytes_free(&body);
	aml_bytes_free(&package);
	aml_bytes_free(&fields);
	acpi_dt_info("camera supplies: %u sensors powered by the platform",count);
}

/* Return the exact order used by the PEP components. A controller can
 * have several sensors, or several sensors can share one master clock.
 * The driver must not infer the PoFx component number from the GPIO. */
static bool camera_clock_method(aml_bytes*device,acpi_dt_context*context,const uint8_t*connections){
	const dsdt_camera_plan*plan=context->camera_plan;
	aml_bytes fields,package,body;
	unsigned supplied=0;
	if(!plan)return false;
	for(unsigned i=0;i<plan->sensors;i++){
		if(!plan->supplied[i])continue;
		/* The PEP has its component already, and the two have to agree. */
		if(connections[i]==CAMERA_UNREACHABLE){
			acpi_dt_warn("a powered sensor has no connection, omitting the camera clocks");
			return false;
		}
		supplied++;
	}
	camera_clock_status(device,context->fdt,plan);
	aml_bytes_init(&fields);
	aml_gen_integer(&fields,9);
	aml_gen_integer(&fields,plan->buses);
	aml_gen_integer(&fields,plan->sensors);
	aml_gen_integer(&fields,plan->receivers);
	aml_gen_integer(&fields,plan->pipeline.cpas_size?2:0);
	aml_gen_integer(&fields,supplied);
	for(unsigned i=0;i<plan->buses+plan->sensors;i++){
		const dsdt_camera_clock*clk=i<plan->buses?&plan->cci[i]:&plan->mclk[i-plan->buses];
		aml_gen_string(&fields,clk->name);
		aml_gen_integer(&fields,clk->rate);
	}
	for(unsigned i=0;i<plan->receivers;i++){
		aml_gen_string(&fields,plan->phy[i].rx.name);
		aml_gen_integer(&fields,plan->phy[i].rx.rate);
		aml_gen_string(&fields,plan->phy[i].timer.name);
		aml_gen_integer(&fields,plan->phy[i].timer.rate);
	}
	aml_bytes_init(&package);
	aml_gen_package(&package,6+2*(plan->buses+plan->sensors)+4*plan->receivers,&fields);
	aml_bytes_init(&body);
	aml_gen_return(&body,&package);
	aml_gen_method(device,"CPLN",0,false,&body);
	aml_bytes_free(&body);
	aml_bytes_free(&package);
	aml_bytes_free(&fields);
	camera_supply_method(device,plan,connections,supplied);
	return true;
}
#endif

/* The aggregate binding owns its stream. Split IFE instances share the
 * non-secure context bank. Never merge JPEG, ICP, CDM or secure streams. */
static int camera_ife_stream(const void*fdt,int aggregate){
	int source=aggregate;
	if(source<0){
		for(int node=-1;(node=acpi_dt_next_compatible(fdt,node,"qcom,msm-cam-smmu-cb"))>=0;){
			int parent=acpi_dt_parent(fdt,node);
			if(!acpi_dt_is_enabled(fdt,node)||parent<0||
			   !acpi_dt_is_compatible(fdt,parent,"qcom,msm-cam-smmu")||
			   fdt_stringlist_count(fdt,node,"cam-smmu-label")!=1||
			   fdt_stringlist_search(fdt,node,"cam-smmu-label","ife")!=0)continue;
			if(source>=0)return -1;
			source=node;
		}
	}
	if(source<0)return -1;
	int length;
	const uint32_t*spec=fdt_getprop(fdt,source,"iommus",&length);
	if(!spec||length!=3*(int)sizeof(*spec)||fdt32_to_cpu(spec[2]))return -1;
	int provider=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(spec[0]));
	uint64_t cells;
	if(provider<0||!acpi_dt_is_enabled(fdt,provider)||
	   !acpi_dt_is_compatible(fdt,provider,"arm,mmu-500")||
	   acpi_dt_get_integer(fdt,provider,"#iommu-cells",&cells)||cells!=2)return -1;
	return source;
}

static void camss_end(aml_bytes*scope,acpi_dt_context*context,size_t claimed){
	const void*fdt=context->fdt;
	camss_resources r={0};
	int aggregate=-1;
	bool csid=false,ife=false,phy=false;
	aml_bytes device,resources;
	if(!acpi_dt_is_compatible(fdt,0,"qcom,sm8750"))return;
	/* CCI may be owned by simple-bus and the sensors by their own drivers.
	 * Collect enabled controllers first, once each, in DT order. */
	for(int node=fdt_next_node(fdt,-1,NULL);node>=0;node=fdt_next_node(fdt,node,NULL)){
		if(!acpi_dt_is_compatible(fdt,node,"qcom,cci")&&
		   !acpi_dt_is_compatible(fdt,node,"qcom,sm8750-cci")&&
		   !acpi_dt_is_compatible(fdt,node,"qcom,msm8996-cci"))continue;
		if(acpi_dt_is_enabled(fdt,node)&&camera_find_sensors(fdt,node,&r)&&!camera_collect(fdt,node,&r))return;
	}
	if(!r.nr){
		for(int node=-1;(node=acpi_dt_next_compatible(fdt,node,"qcom,cam-sensor"))>=0;){
			if(!acpi_dt_is_enabled(fdt,node))continue;
			acpi_dt_error("missing camera CCI for %s",fdt_get_name(fdt,node,NULL));
			return;
		}
		if(claimed)acpi_dt_info("no enabled camera sensor");
		return;
	}
	camera_find_serial(fdt,&r);
	for(int node=acpi_dt_next_owned(context,&camss_acpi,-1);node>=0;node=acpi_dt_next_owned(context,&camss_acpi,node)){
		if(acpi_dt_is_compatible(fdt,node,"qcom,sm8750-camss")){
			aggregate=node;
			csid=ife=phy=true;
		}
		csid|=acpi_dt_is_compatible(fdt,node,"qcom,csid980");
		ife|=acpi_dt_is_compatible(fdt,node,"qcom,mc_tfe980");
		phy|=acpi_dt_is_compatible(fdt,node,"qcom,csiphy");
		if(!camera_collect(fdt,node,&r))return;
	}
	if(!phy||!csid||!ife){
		acpi_dt_error("missing camera %s",!phy?"CSIPHY":!csid?"CSID":"IFE");
		return;
	}
#ifdef DSDT_CAMERA_POWER
	if(context->camera_plan){
		const dsdt_camera_pipeline*p=&context->camera_plan->pipeline;
		if(p->cpas_size&&!camera_add_range(&r,p->cpas_base,p->cpas_size,false))return;
	}
#endif
	aml_bytes_init(&resources);
	for(size_t i=0;i<r.nr;i++)aml_gen_rd_memory32_fixed(&resources,true,r.ranges[i].base,r.ranges[i].size);
	for(size_t i=0;i<r.ni;i++){
		uint8_t mode=AML_RD_INT_CONSUMER;
		if(r.flags[i]&(ACPI_DT_IRQ_EDGE_RISING|ACPI_DT_IRQ_EDGE_FALLING))mode|=AML_RD_INT_EDGE;
		if(r.flags[i]&(ACPI_DT_IRQ_LEVEL_LOW|ACPI_DT_IRQ_EDGE_FALLING))mode|=AML_RD_INT_ACTIVE_LOW;
		aml_gen_rd_interrupt(&resources,mode,&r.irqs[i],1);
	}
	aml_bytes_init(&device);
	aml_gen_name_string8(&device,"_HID",dsdt_soc_hid(context->fdt,CAMSS_HID).text);
	aml_gen_name_integer(&device,"_UID",0);
	aml_gen_alias(&device,"\\_SB.PSUB","_SUB");
	aml_gen_name_integer(&device,"_STA",0x0f);
	const char*dependencies[CAMSS_MAX_BANKS+10]={0};
	size_t count=0;
	/* A regulator connection is meaningful only if all sensors on the CCI share it. */
	bool regulator=!r.mixed&&r.regulator>0&&
		camera_add_connection(context,r.regulator,&resources,dependencies,&count);
#ifdef DSDT_CAMERA_POWER
	uint8_t connections[8]={0};
	camera_add_serial(context,&r,&resources,dependencies,&count,regulator,connections);
#else
	(void)regulator;
#endif
	camera_add_resets(context,&r,&resources,dependencies,&count);
#ifdef DSDT_CAMERA_POWER
	if(camera_clock_method(&device,context,connections))dependencies[count++]="\\_SB.PEP0";
#endif
	if(count)dsdt_add_dependencies(&device,dependencies,count);
	aml_gen_current_resources(&device,&resources);
	aml_gen_device(scope,CAMSS_DEVICE,&device);
	int source=camera_ife_stream(fdt,aggregate);
	if(source<0||acpi_namespace_record(&context->namespace,source,DSDT_SYSTEM_BUS,CAMSS_DEVICE))
		acpi_dt_warn("no unique camera IFE stream for IORT");
	aml_bytes_free(&device);
	aml_bytes_free(&resources);
	acpi_dt_info("camera subsystem: %u memory ranges, %u interrupts",(unsigned)r.nr,(unsigned)r.ni);
}

static const driver_acpi_ops camss_acpi={
	.dt_order=ACPI_DT_CAMSS,
	.dt_end=camss_end,
};

static of_match camss_matches[]={
	{"qcom,sm8750-camss",NULL},
	{"qcom,csiphy",NULL},
	{"qcom,csid980",NULL},
	{"qcom,mc_tfe980",NULL},
	{"qcom,csid-lite980",NULL},
	{"qcom,vfe-lite980",NULL},
	{NULL,NULL},
};

ACPI_DRIVER_HOST(camss_acpi,camss_matches,true);
#ifndef ACPI_DT_HOST
static driver camss_driver={
	.id="qcom-camss-acpi",
	.name="Qualcomm camera subsystem",
	.of=camss_matches,
	.acpi=&camss_acpi,
	.features={.describe_only=true},
};
REGISTER_DRIVER(camss_driver);
#endif
