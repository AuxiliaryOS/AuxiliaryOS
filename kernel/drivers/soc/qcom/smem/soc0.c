/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * /sys/devices/soc0: the chip and the board as the boot firmware tells them,
 * with the names and formats of Linux's soc_device and of the vendors' kernels.
 * What the firmware does not tell, or tells with a number that has no name, has
 * no file. Neither has the serial number: it would tell one tablet from another.
 */

#define TAG "qcom-soc0"
#include"qcom-smem.h"
#include<stdarg.h>
#include<stdio.h>
#include<kernel/fs/sysfs.h>

#define SOC0_DIRECTORY "/devices/soc0/"
#define SOC0_FILES     7U

/* The last layout that is known: what a vendor puts in a later one may differ. */
#define SOCINFO_VERSION_KNOWN   23U
#define SOCINFO_ID_OFFSET       4U
#define SOCINFO_REVISION_OFFSET 8U
#define SOCINFO_PLATFORM_OFFSET 52U
#define SOCINFO_PLATFORM_VERSION_OFFSET 56U
#define SOCINFO_PLATFORM_SUBTYPE_OFFSET 64U

typedef struct soc0_file{
	char path[48];
	char text[40];
	size_t length;
	sysfs_attribute attribute;
}soc0_file;

struct qcom_soc0{
	bool published;
	size_t count;
	const sysfs_attribute*attributes[SOC0_FILES];
	soc0_file files[SOC0_FILES];
};

extern const char qcom_platform_names[];

static int soc0_size(void*context,size_t*size){
	*size=((const soc0_file*)context)->length;
	return 0;
}

static int soc0_read(void*context,uint64_t offset,void*out,size_t size,size_t*done){
	const soc0_file*file=context;
	*done=offset<file->length?MIN(size,file->length-(size_t)offset):0;
	if(*done)memcpy(out,file->text+(size_t)offset,*done);
	return 0;
}

static void soc0_add(qcom_soc0*soc0,const char*name,const char*format,...){
	soc0_file*file=&soc0->files[soc0->count];
	va_list args;
	int length;
	if(soc0->count>=SOC0_FILES)return;
	va_start(args,format);
	length=vsnprintf(file->text,sizeof(file->text),format,args);
	va_end(args);
	if(length<=0||(size_t)length>=sizeof(file->text))return;
	file->length=(size_t)length;
	snprintf(file->path,sizeof(file->path),SOC0_DIRECTORY "%s",name);
	file->attribute=(sysfs_attribute){
		.path=file->path,.mode=0444,.context=file,
		.read=soc0_read,.get_size=soc0_size,
	};
	soc0->attributes[soc0->count++]=&file->attribute;
}

/*
 * A field is there from one version of the layout on, if the item is long
 * enough. In a version not known yet, only those of the first one are.
 */
static bool soc0_field(const uint8_t*info,size_t size,uint32_t since,size_t offset,uint32_t*value){
	uint32_t version;
	if(size<offset+4U)return false;
	version=smem_read_le32(info);
	if(version>>16||version<since)return false;
	if(version>SOCINFO_VERSION_KNOWN&&since>1U)return false;
	*value=smem_read_le32(info+offset);
	return true;
}

static bool soc0_name(const char*table,uint32_t number,char*name,size_t size){
	size_t prefix=strlen(table);
	const char*end;
	for(const char*line=qcom_platform_names;(end=strchr(line,'\n'));line=end+1){
		char*text;
		size_t length;
		if(strncmp(line,table,prefix)||line[prefix]!=' ')continue;
		if(strtoul(line+prefix+1,&text,10)!=number||*text!=' ')continue;
		length=(size_t)(end-++text);
		if(!length||length>=size)return false;
		memcpy(name,text,length);
		name[length]=0;
		return true;
	}
	return false;
}

qcom_soc0*qcom_soc0_describe(const void*info,size_t size){
	uint32_t id,revision,platform,value;
	char name[32]={0};
	bool qrd=false;
	qcom_soc0*soc0;
	if(!info||!soc0_field(info,size,1,SOCINFO_ID_OFFSET,&id)){
		SETERR(info?ENODATA:EINVAL);
		return NULL;
	}
	if(!(soc0=zalloc(sizeof(*soc0)))){
		SETERR(ENOMEM);
		return NULL;
	}
	soc0_add(soc0,"family","Snapdragon\n");
	soc0_add(soc0,"soc_id","%u\n",id);
	if(soc0_field(info,size,1,SOCINFO_REVISION_OFFSET,&revision))
		soc0_add(soc0,"revision","%u.%u\n",revision>>16,revision&0xffffU);
	if(soc0_field(info,size,3,SOCINFO_PLATFORM_OFFSET,&platform)&&
		soc0_name("hw_platform",platform,name,sizeof(name))){
		soc0_add(soc0,"hw_platform","%s\n",name);
		qrd=!strcmp(name,"QRD");
	}
	if(soc0_field(info,size,4,SOCINFO_PLATFORM_VERSION_OFFSET,&value))
		soc0_add(soc0,"platform_version","%u\n",value);
	if(soc0_field(info,size,6,SOCINFO_PLATFORM_SUBTYPE_OFFSET,&value)){
		soc0_add(soc0,"platform_subtype_id","%u\n",value);
		if(soc0_name(qrd?"qrd_platform_subtype":"platform_subtype",value,name,sizeof(name)))
			soc0_add(soc0,"platform_subtype","%s\n",name);
	}
	return soc0;
}

const char*qcom_soc0_text(const qcom_soc0*soc0,const char*name){
	if(!soc0||!name)return NULL;
	for(size_t i=0;i<soc0->count;i++)
		if(!strcmp(soc0->files[i].path+strlen(SOC0_DIRECTORY),name))return soc0->files[i].text;
	return NULL;
}

int qcom_soc0_publish(qcom_soc0*soc0){
	int r;
	if(!soc0)return EINVAL;
	if(soc0->published)return EALREADY;
	if(!(r=sysfs_register_attributes(soc0->attributes,soc0->count)))soc0->published=true;
	return r;
}

void qcom_soc0_free(qcom_soc0*soc0){
	int r;
	if(!soc0)return;
	if(soc0->published&&(r=sysfs_unregister_attributes(soc0->attributes,soc0->count))){
		log_warn("cannot retire %s: %d, its text stays",SOC0_DIRECTORY,r);
		return;
	}
	free(soc0);
}

void smem_soc0_add(qcom_smem*smem){
	size_t size=0;
	const void*info=qcom_smem_get(QCOM_SMEM_HOST_ANY,SMEM_SOCINFO_ITEM,&size);
	qcom_soc0*soc0=info?qcom_soc0_describe(info,size):NULL;
	int r;
	if(!soc0){
		dev_debug(smem->dev,"no socinfo for %s: %d",SOC0_DIRECTORY,errno);
		return;
	}
	if((r=qcom_soc0_publish(soc0))){
		dev_warn(smem->dev,"cannot publish %s: %d",SOC0_DIRECTORY,r);
		qcom_soc0_free(soc0);
		return;
	}
	smem->soc0=soc0;
}

void smem_soc0_remove(qcom_smem*smem){
	qcom_soc0_free(smem->soc0);
	smem->soc0=NULL;
}
