/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* The MCA charger's cell table, cell identity and connector sensors, as PMGK _DSD properties. */

#include<libfdt.h>
#include<stdlib.h>
#include<string.h>
#include"pmic-glink-mca-acpi.h"

/* Drivers which read the names without -v2 may charge on past a hard temperature limit. */
#define MCA_BANDS_PROPERTY "qcom,mca-charge-bands-v2"
#define MCA_MODEL_PROPERTY "qcom,mca-cell-model-v2"
#define MCA_MAKER_PROPERTY "qcom,mca-cell-maker-v2"
#define MCA_CONN_PROPERTY "qcom,mca-conn-sensors"
#define MCA_PD_LAYOUT_PROPERTY "qcom,mca-pd-layout"
#define MCA_PD_MV_PROPERTY "qcom,mca-fixed-pd-mv"
#define MCA_PD_MA_PROPERTY "qcom,mca-fixed-pd-ma"
#define MCA_JEITA_COMPATIBLE "mca,buckchg_jeita"
#define MCA_QUICK_COMPATIBLE "mca,quick_charger"
#define MCA_ANTIBURN_COMPATIBLE "xiaomi,connector_antiburn"
#define MCA_NO_TABLE "null"
#define BATTERY_COMPATIBLE "auxiliaryos,battery-description"

/* What Windows' PMIC GLINK driver accepts; it drops a table with anything else in it. */
#define MCA_BANDS_MIN 3
#define MCA_BANDS_MAX 16
#define MCA_BAND_FIELDS 10
#define MCA_TEMP_MIN (-100)
#define MCA_TEMP_MAX 200
#define MCA_HYST_MAX 3
#define MCA_FLOAT_MIN 3000
#define MCA_FLOAT_MAX 4530
#define MCA_CURRENT_MAX 20000
#define MCA_CELL_NAMES 2
#define MCA_CELL_NAME_MAX 63
#define MCA_CONN_SENSORS 2
#define MCA_CONN_NAME_MAX 31
/* The only fixed supply it knows: 5 V, on firmware which numbers its PD properties this way. */
#define MCA_PD_LAYOUT "pd-21014"
#define MCA_PD_MV 5000
#define MCA_PD_MA_MIN 500
#define MCA_PD_MA_MAX 1600

/* The vendor tables write an open end as +-65535. */
#define MCA_OPEN_END 65535
/* jeita_para: low, high, cold and hot hysteresis, mA, mV, end mA, voltage steps. */
#define JEITA_COLUMNS 8
/* batt_para_*: low, high, hystereses, mA, mV, fast mV, steps, fast steps, stages, fast stages. */
#define QUICK_COLUMNS 11
/* batt_para: type, cell code, table. */
#define CELL_COLUMNS 3
#define MCA_STEPS_MAX 3

/* The current allowed up to each voltage. Charging ends at the last one, the float voltage. */
typedef struct mca_steps{
	int count;
	int32_t mv[MCA_STEPS_MAX];
	int32_t ma[MCA_STEPS_MAX];
}mca_steps;

typedef struct mca_band{
	int32_t low;
	int32_t high;
	int32_t cold_hyst;
	int32_t hot_hyst;
	mca_steps steps;
}mca_band;

typedef struct mca_bands{
	mca_band band[MCA_BANDS_MAX];
	size_t count;
}mca_bands;

typedef struct mca_tables{
	int jeita;
	int quick;
	const char*cell;
}mca_tables;

extern const uint8_t battery_embedded_data[];
extern const uint64_t battery_embedded_size;
static const battery_description_pack*pack_override;

void battery_description_set_pack(const battery_description_pack*pack){
	__atomic_store_n(&pack_override,pack,__ATOMIC_RELEASE);
}

static bool table_number(const void*fdt,int node,const char*name,int index,int32_t*value){
	int length;
	char*end;
	const char*text=fdt_stringlist_get(fdt,node,name,index,&length);
	if(!text||length<=0)return false;
	long number=strtol(text,&end,10);
	if(end==text||*end||number<-MCA_OPEN_END||number>MCA_OPEN_END)return false;
	*value=(int32_t)number;
	return true;
}

static bool table_numbers(const void*fdt,int node,const char*name,int index,int32_t*values,int count){
	for(int i=0;i<count;i++)if(!table_number(fdt,node,name,index+i,&values[i]))return false;
	return true;
}

/* How many rows of @columns strings the table has, 0 when it is not one. */
static int table_rows(const void*fdt,int node,const char*name,int columns){
	int count=fdt_stringlist_count(fdt,node,name);
	return count>0&&count%columns==0?count/columns:0;
}

/*
 * Keeps the lower of both currents at every voltage, up to the lower of both
 * float voltages. False when that takes more steps than the driver knows.
 */
static bool steps_limit(mca_steps*steps,const mca_steps*limit){
	mca_steps merged={0};
	for(int a=0,b=0;a<steps->count&&b<limit->count;){
		int32_t mv=MIN(steps->mv[a],limit->mv[b]),ma=MIN(steps->ma[a],limit->ma[b]);
		if(!merged.count||merged.ma[merged.count-1]!=ma){
			if(merged.count==MCA_STEPS_MAX)return false;
			merged.ma[merged.count++]=ma;
		}
		merged.mv[merged.count-1]=mv;
		if(steps->mv[a]==mv)a++;
		if(limit->mv[b]==mv)b++;
	}
	*steps=merged;
	return true;
}

static bool band_limit(mca_band*band,int32_t mv,int32_t ma){
	return steps_limit(&band->steps,&(mca_steps){.count=1,.mv={mv},.ma={ma}});
}

static int32_t band_float(const mca_band*band){
	return band->steps.mv[band->steps.count-1];
}

/* Steps are "up to mV, mA" in jeita tables and "up to mV, from mA, to mA" in quick charging ones. */
static bool band_add_steps(const void*fdt,int node,const char*name,int columns,mca_band*band){
	mca_steps steps={.count=table_rows(fdt,node,name,columns)};
	int32_t row[2];
	if(steps.count<1||steps.count>MCA_STEPS_MAX)return false;
	for(int i=0;i<steps.count;i++){
		if(!table_numbers(fdt,node,name,i*columns,row,2)||row[0]<=0||row[1]<=0)return false;
		steps.mv[i]=row[0];
		steps.ma[i]=row[1];
		if(i&&(row[0]<=steps.mv[i-1]||row[1]>steps.ma[i-1]))return false;
	}
	return steps_limit(&band->steps,&steps);
}

static const char*table_steps(const void*fdt,int node,const char*name,int index){
	const char*steps=fdt_stringlist_get(fdt,node,name,index,NULL);
	return steps&&*steps?steps:NULL;
}

static bool bands_read_jeita(const void*fdt,int node,mca_bands*bands){
	static const char name[]="jeita_para";
	int rows=table_rows(fdt,node,name,JEITA_COLUMNS);
	int32_t v[JEITA_COLUMNS-1];
	if(rows<MCA_BANDS_MIN||rows>MCA_BANDS_MAX)return false;
	for(int i=0;i<rows;i++){
		mca_band*band=&bands->band[i];
		if(!table_numbers(fdt,node,name,i*JEITA_COLUMNS,v,ARRAY_SIZE(v)))return false;
		*band=(mca_band){
			.low=v[0]==-MCA_OPEN_END?MCA_TEMP_MIN:v[0],.high=v[1]==MCA_OPEN_END?MCA_TEMP_MAX:v[1],
			.cold_hyst=v[2],.hot_hyst=v[3],.steps={.count=1,.mv={v[5]},.ma={v[4]}},
		};
		const char*steps=table_steps(fdt,node,name,i*JEITA_COLUMNS+JEITA_COLUMNS-1);
		if(!steps||(strcmp(steps,MCA_NO_TABLE)&&!band_add_steps(fdt,node,steps,2,band)))return false;
	}
	bands->count=(size_t)rows;
	return true;
}

/*
 * Quick charging's own limits narrow the band of the same range; its fast
 * tables are left out. A row without a current sets no current limit itself,
 * but the step table it names still does.
 */
static bool bands_limit_quick(const void*fdt,int node,const char*name,mca_bands*bands){
	int rows=table_rows(fdt,node,name,QUICK_COLUMNS);
	int32_t v[6];
	if(!rows)return false;
	for(int i=0;i<rows;i++){
		mca_band*band=NULL;
		if(!table_numbers(fdt,node,name,i*QUICK_COLUMNS,v,ARRAY_SIZE(v)))return false;
		const char*steps=table_steps(fdt,node,name,i*QUICK_COLUMNS+7);
		if(v[4]<0||!steps)return false;
		bool stepped=strcmp(steps,MCA_NO_TABLE)!=0;
		if(!v[4]&&!stepped)continue;
		for(size_t at=0;at<bands->count&&!band;at++)
			if(bands->band[at].low==v[0]&&bands->band[at].high==v[1])band=&bands->band[at];
		if(!band||!band_limit(band,v[5],v[4]?v[4]:INT32_MAX))return false;
		if(stepped&&!band_add_steps(fdt,node,steps,3,band))return false;
	}
	return true;
}

/*
 * The vendor floats a cold cell higher than a warm one. No band here goes
 * above the one that charges the hardest, which is the one at room temperature.
 */
static bool bands_cap_float(mca_bands*bands){
	const mca_band*peak=&bands->band[0];
	for(size_t i=1;i<bands->count;i++){
		const mca_band*b=&bands->band[i];
		if(b->steps.ma[0]>peak->steps.ma[0]||(b->steps.ma[0]==peak->steps.ma[0]&&band_float(b)<band_float(peak)))peak=b;
	}
	int32_t limit=band_float(peak);
	for(size_t i=0;i<bands->count;i++)if(!band_limit(&bands->band[i],limit,INT32_MAX))return false;
	return true;
}

/* Whether there is a voltage at which steps allow more current than limit does. */
static bool steps_exceed(const mca_steps*steps,const mca_steps*limit){
	for(int a=0,b=0;a<steps->count;){
		if(steps->ma[a]>(b<limit->count?limit->ma[b]:0))return true;
		if(b==limit->count)break;
		int32_t mv=MIN(steps->mv[a],limit->mv[b]);
		if(steps->mv[a]==mv)a++;
		if(limit->mv[b]==mv)b++;
	}
	return false;
}

/*
 * From the first band that allows less than the cooler one next to it, at any
 * voltage, no band allows more than the cooler one next to it, at any voltage.
 */
static bool bands_derate(const mca_bands*bands){
	bool falling=false;
	for(size_t i=1;i<bands->count;i++){
		const mca_steps*hotter=&bands->band[i].steps,*cooler=&bands->band[i-1].steps;
		if(steps_exceed(cooler,hotter))falling=true;
		if(falling&&steps_exceed(hotter,cooler))return false;
	}
	return true;
}

static bool bands_valid(const mca_bands*bands){
	const mca_band*first=&bands->band[0],*last=&bands->band[bands->count-1];
	bool charges=false;
	if(!bands_derate(bands))return false;
	for(size_t i=0;i<bands->count;i++){
		const mca_band*b=&bands->band[i];
		if(b->low<MCA_TEMP_MIN||b->high>MCA_TEMP_MAX||b->low>=b->high||(i&&b->low!=bands->band[i-1].high))return false;
		if(b->cold_hyst<0||b->cold_hyst>MCA_HYST_MAX||b->hot_hyst<0||b->hot_hyst>MCA_HYST_MAX)return false;
		if(b->cold_hyst>b->high-b->low||b->hot_hyst>b->high-b->low)return false;
		if(band_float(b)<MCA_FLOAT_MIN||band_float(b)>MCA_FLOAT_MAX||b->steps.ma[0]<0||b->steps.ma[0]>MCA_CURRENT_MAX)return false;
		if(b->steps.ma[0])charges=true;
	}
	/* The ends cover every temperature there is, and do not charge. */
	return charges&&first->low==MCA_TEMP_MIN&&last->high==MCA_TEMP_MAX&&!first->steps.ma[0]&&!last->steps.ma[0];
}

/* The table that quick charging keeps for the cell code. */
static const char*quick_table(const void*fdt,int node,const char*cell){
	static const char name[]="batt_para";
	int rows=table_rows(fdt,node,name,CELL_COLUMNS);
	for(int i=0;i<rows;i++){
		const char*code=fdt_stringlist_get(fdt,node,name,i*CELL_COLUMNS+1,NULL);
		if(code&&!strcmp(code,cell))return table_steps(fdt,node,name,i*CELL_COLUMNS+2);
	}
	return NULL;
}

/*
 * Which of the tree's tables apply. The chargers' own nodes, and not their
 * _gbl, _tmp and _second siblings, are what the vendor's driver was seen to
 * load for a cell whose code the node lists.
 */
static bool tables_find(const void*fdt,mca_tables*tables){
	tables->jeita=acpi_dt_find_compatible(fdt,MCA_JEITA_COMPATIBLE);
	tables->quick=acpi_dt_find_compatible(fdt,MCA_QUICK_COMPATIBLE);
	return tables->jeita>=0&&tables->quick>=0&&
		acpi_dt_is_enabled(fdt,tables->jeita)&&acpi_dt_is_enabled(fdt,tables->quick);
}

static bool properties_match(const void*description,const char*name,const void*fdt,int node){
	int property,count=0,wanted=fdt_subnode_offset(description,0,name);
	if(wanted<0)return false;
	fdt_for_each_property_offset(property,description,wanted){
		const char*key;
		int length,found;
		const void*value=fdt_getprop_by_offset(description,property,&key,&length);
		const void*actual=value?fdt_getprop(fdt,node,key,&found):NULL;
		if(!actual||length<=0||found!=length||memcmp(actual,value,(size_t)length))return false;
		count++;
	}
	return count>0;
}

/*
 * A cell is known by its whole charging table, never by the machine. A table
 * that two descriptions claim does not tell which of the cells is there.
 */
static const void*battery_description_find(const void*fdt,mca_tables*tables){
	const battery_description_pack*pack=__atomic_load_n(&pack_override,__ATOMIC_ACQUIRE);
	const uint8_t*p=pack?pack->data:battery_embedded_data,*found=NULL;
	size_t left=pack?pack->size:(size_t)battery_embedded_size;
	while(left>=sizeof(struct fdt_header)&&!fdt_check_header(p)){
		size_t size=fdt_totalsize(p),padded=(size+7)&~(size_t)7;
		if(size<sizeof(struct fdt_header)||size>left)break;
		if(!fdt_node_check_compatible(p,0,BATTERY_COMPATIBLE)&&
			properties_match(p,"match-buckchg-jeita",fdt,tables->jeita)&&
			properties_match(p,"match-quick-charger",fdt,tables->quick)){
			if(found){
				acpi_dt_warn("the charging table is of more than one known cell; the charge pump stays off");
				return NULL;
			}
			found=p;
		}
		if(padded>=left)break;
		p+=padded;
		left-=padded;
	}
	if(found)tables->cell=fdt_stringlist_get(found,0,"auxiliaryos,cell-code",0,NULL);
	if(tables->cell)return found;
	acpi_dt_warn("the charging table is of no known cell; the charge pump stays off");
	return NULL;
}

static bool name_valid(const char*name,size_t max){
	size_t length=name?strlen(name):0;
	if(!length||length>max)return false;
	for(size_t i=0;i<length;i++)if((unsigned char)name[i]<0x20||(unsigned char)name[i]>0x7e)return false;
	return true;
}

static size_t cell_names(const void*description,const char*property,const char**names){
	int count=fdt_stringlist_count(description,0,property);
	if(count<1||count>MCA_CELL_NAMES)return 0;
	for(int i=0;i<count;i++){
		names[i]=fdt_stringlist_get(description,0,property,i,NULL);
		if(!name_valid(names[i],MCA_CELL_NAME_MAX))return 0;
	}
	return (size_t)count;
}

static void add_package(aml_bytes*properties,const char*name,size_t count,const aml_bytes*members){
	aml_bytes pair;
	aml_bytes_init(&pair);
	aml_gen_string(&pair,name);
	aml_gen_package(&pair,count,members);
	aml_gen_package(properties,2,&pair);
	aml_bytes_free(&pair);
}

static void add_names(aml_bytes*properties,const char*name,const char*const*names,size_t count){
	aml_bytes members;
	aml_bytes_init(&members);
	for(size_t i=0;i<count;i++)aml_gen_string(&members,names[i]);
	add_package(properties,name,count,&members);
	aml_bytes_free(&members);
}

static void add_bands(aml_bytes*properties,const mca_bands*bands){
	aml_bytes members;
	aml_bytes_init(&members);
	for(size_t i=0;i<bands->count;i++){
		const mca_band*b=&bands->band[i];
		const mca_steps*s=&b->steps;
		const int32_t values[MCA_BAND_FIELDS]={
			b->low,b->high,b->cold_hyst,b->hot_hyst,band_float(b),
			s->ma[0],s->count>1?s->mv[0]:0,s->ma[1],s->count>2?s->mv[1]:0,s->ma[2],
		};
		/* Negative temperatures go out as their 32-bit two's complement. */
		for(size_t at=0;at<ARRAY_SIZE(values);at++)aml_gen_integer(&members,(uint32_t)values[at]);
	}
	add_package(properties,MCA_BANDS_PROPERTY,bands->count*MCA_BAND_FIELDS,&members);
	aml_bytes_free(&members);
}

static size_t add_cell(aml_bytes*properties,const void*fdt){
	const char*models[MCA_CELL_NAMES],*makers[MCA_CELL_NAMES],*quick;
	mca_tables tables={0};
	mca_bands bands={0};
	if(!tables_find(fdt,&tables)){
		acpi_dt_warn("no charging table; the charge pump stays off");
		return 0;
	}
	const void*description=battery_description_find(fdt,&tables);
	if(!description)return 0;
	size_t model_count=cell_names(description,"auxiliaryos,cell-model",models);
	size_t maker_count=cell_names(description,"auxiliaryos,cell-maker",makers);
	if(!model_count||!maker_count||!(quick=quick_table(fdt,tables.quick,tables.cell))||
		!bands_read_jeita(fdt,tables.jeita,&bands)||!bands_limit_quick(fdt,tables.quick,quick,&bands))goto unusable;
	if(!bands_cap_float(&bands)||!bands_valid(&bands))goto unusable;
	add_bands(properties,&bands);
	add_names(properties,MCA_MODEL_PROPERTY,models,model_count);
	add_names(properties,MCA_MAKER_PROPERTY,makers,maker_count);
	acpi_dt_info("cell %s, %u bands from %s",tables.cell,(unsigned)bands.count,quick);
	return 3;
unusable:
	acpi_dt_warn("the charging table of cell %s cannot be used; the charge pump stays off",tables.cell);
	return 0;
}

/* The name under which the ADC channel behind a thermal zone is published. */
static const char*zone_channel(const void*fdt,const char*zone){
	int child,length,zones=fdt_path_offset(fdt,"/thermal-zones");
	if(zones<0)zones=fdt_path_offset(fdt,"/soc/thermal-zones");
	int node=zones<0?-1:fdt_subnode_offset(fdt,zones,zone);
	const fdt32_t*sensor=node<0?NULL:fdt_getprop(fdt,node,"thermal-sensors",&length);
	if(!sensor||length!=2*(int)sizeof(*sensor))return NULL;
	int adc=acpi_dt_node_by_phandle(fdt,fdt32_to_cpu(sensor[0]));
	if(adc<0)return NULL;
	fdt_for_each_subnode(child,fdt,adc){
		uint64_t reg;
		if(acpi_dt_get_integer(fdt,child,"reg",&reg)||reg!=fdt32_to_cpu(sensor[1])||!acpi_dt_is_enabled(fdt,child))continue;
		const char*label=fdt_getprop(fdt,child,"label",NULL);
		return label?label:fdt_get_name(fdt,child,NULL);
	}
	return NULL;
}

/*
 * Every sensor the tree names, or none: half a connector is not watched.
 * Returns how many, 0 when the tree has no connector protection, negative
 * when it has one whose sensors cannot be used.
 */
static int connector_sensors(const void*fdt,const char**names){
	static const char*const keys[MCA_CONN_SENSORS]={"thermal-zone-name","thermal-zone-name2"};
	int count=0,node=-1;
	for(int at=-1;(at=acpi_dt_next_compatible(fdt,at,MCA_ANTIBURN_COMPATIBLE))>=0;){
		if(!acpi_dt_is_enabled(fdt,at))continue;
		if(node>=0){
			acpi_dt_warn("the connector's protection is there twice; fast charging stays off");
			return -FDT_ERR_NOTFOUND;
		}
		node=at;
	}
	if(node<0)return 0;
	for(size_t i=0;i<MCA_CONN_SENSORS;i++){
		if(!fdt_getprop(fdt,node,keys[i],NULL))continue;
		if(fdt_stringlist_count(fdt,node,keys[i])!=1){
			acpi_dt_warn("%s is not one thermal zone; fast charging stays off",keys[i]);
			return -FDT_ERR_NOTFOUND;
		}
		const char*zone=fdt_stringlist_get(fdt,node,keys[i],0,NULL);
		names[count]=zone_channel(fdt,zone);
		if(!name_valid(names[count],MCA_CONN_NAME_MAX)){
			acpi_dt_warn("no ADC channel for the connector's thermal zone %s; fast charging stays off",zone);
			return -FDT_ERR_NOTFOUND;
		}
		count++;
	}
	if(count)return count;
	acpi_dt_warn("the connector's protection names no thermal zone; fast charging stays off");
	return -FDT_ERR_NOTFOUND;
}

size_t pmic_glink_mca_charge_properties(aml_bytes*properties,const void*fdt){
	const char*sensors[MCA_CONN_SENSORS]={0};
	size_t count=add_cell(properties,fdt);
	int watched=connector_sensors(fdt,sensors);
	if(!watched)acpi_dt_warn("no connector sensor; the charge pump stays off");
	if(watched<=0)return count;
	add_names(properties,MCA_CONN_PROPERTY,sensors,(size_t)watched);
	return count+1;
}

static void add_number(aml_bytes*properties,const char*name,uint32_t value){
	aml_bytes pair;
	aml_bytes_init(&pair);
	aml_gen_string(&pair,name);
	aml_gen_integer(&pair,value);
	aml_gen_package(properties,2,&pair);
	aml_bytes_free(&pair);
}

static void add_string(aml_bytes*properties,const char*name,const char*value){
	aml_bytes pair;
	aml_bytes_init(&pair);
	aml_gen_string(&pair,name);
	aml_gen_string(&pair,value);
	aml_gen_package(properties,2,&pair);
	aml_bytes_free(&pair);
}

size_t pmic_glink_mca_fixed_pd_properties(aml_bytes*properties,const void*fdt,int node){
	const void*blob;
	const char*sensors[MCA_CONN_SENSORS]={0};
	uint32_t mv,ma;
	int section=acpi_dt_described_section(fdt,node,"/pmic-glink",&blob);
	if(section<0)return 0;
	const char*layout=fdt_stringlist_get(blob,section,MCA_PD_LAYOUT_PROPERTY,0,NULL);
	/* The driver does not start with a supply it cannot use, so none goes out rather than a wrong one. */
	if(fdt_stringlist_count(blob,section,MCA_PD_LAYOUT_PROPERTY)!=1||!layout||strcmp(layout,MCA_PD_LAYOUT)||
		acpi_dt_described_number(blob,section,MCA_PD_MV_PROPERTY,&mv)||mv!=MCA_PD_MV||
		acpi_dt_described_number(blob,section,MCA_PD_MA_PROPERTY,&ma)||ma<MCA_PD_MA_MIN||ma>MCA_PD_MA_MAX){
		acpi_dt_warn("the described fixed PD supply cannot be used; charging stays at 5 V and 500 mA");
		return 0;
	}
	/* The driver would draw this current without knowing how hot the connector is. */
	int watched=connector_sensors(fdt,sensors);
	if(watched<0)return 0;
	size_t count=add_cell(properties,fdt);
	if(!count){
		acpi_dt_warn("no fixed PD supply without a charging table; charging stays at 5 V and 500 mA");
		return 0;
	}
	add_string(properties,MCA_PD_LAYOUT_PROPERTY,layout);
	add_number(properties,MCA_PD_MV_PROPERTY,mv);
	add_number(properties,MCA_PD_MA_PROPERTY,ma);
	acpi_dt_info("fixed PD supply of %u mV, up to %u mA%s",mv,ma,watched?"":", without a connector temperature");
	if(!watched)return count+3;
	add_names(properties,MCA_CONN_PROPERTY,sensors,(size_t)watched);
	return count+4;
}
