/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"confd.h"
#include<aux-log.h>
#include<fcntl.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/stat.h>
#include<unistd.h>

/* Only the name of a setting is told, never what it is set to. */
static void refused(const char*what,int error){
	if(aux_log(AUX_LOG_WARN,"confd","handover: %s: %s",what,strerror(error))<0)
		fprintf(stderr,"confd: handover: %s: %s\n",what,strerror(error));
}

/* A value that does not fit is left out alone. */
static void take(confd_store*s,const ipcbus_value*map,char*path,size_t length){
	for(size_t i=0;i<ipcbus_value_count(map);i++){
		const char*key=ipcbus_value_key_at(map,i);
		const ipcbus_value*value=ipcbus_value_get(map,key);
		int n=snprintf(path+length,CONF_PATH_MAX-length,"/%s",key);
		if(n<0||(size_t)n>=CONF_PATH_MAX-length||strchr(key,'/')||!confd_path_valid(path)){
			path[length]=0;
			refused(length?path:"/",EINVAL);
			continue;
		}
		if(ipcbus_value_type(value)==IPCBUS_TYPE_MAP)take(s,value,path,length+(size_t)n);
		else if(confd_handover(s,path,value)<0)refused(path,errno);
		path[length]=0;
	}
}

/*
 * The settings of the system that started this one by kexec, which left them in the initramfs.
 * They come after the shipped defaults and before what is saved here, and hold for this boot.
 */
void confd_handover_load(confd_store*s,const char*file){
	char*text=NULL,path[CONF_PATH_MAX]="";
	ipcbus_value*root=NULL;
	struct stat st;
	size_t size=0;
	int fd=open(file,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK),error=0;
	if(fd<0){
		if(errno!=ENOENT)refused(file,errno);
		return;
	}
	if(fstat(fd,&st)<0)error=errno;
	else if(!S_ISREG(st.st_mode))error=EINVAL;
	else if(st.st_uid||(st.st_mode&022))error=EPERM;
	else if(!(text=malloc(CONFD_HANDOVER_MAX+1)))error=ENOMEM;
	while(!error&&size<=CONFD_HANDOVER_MAX){
		ssize_t n=read(fd,text+size,CONFD_HANDOVER_MAX+1-size);
		if(!n)break;
		if(n>0)size+=(size_t)n;
		else if(errno!=EINTR)error=errno;
	}
	close(fd);
	if(!error&&size>CONFD_HANDOVER_MAX)error=E2BIG;
	if(!error){
		text[size]=0;
		if(memchr(text,0,size))error=EINVAL;
		else if(!(root=confd_parse(text,size,"json")))error=errno;
		else if(ipcbus_value_type(root)!=IPCBUS_TYPE_MAP)error=EINVAL;
	}
	if(error)refused(file,error);
	else take(s,root,path,0);
	ipcbus_value_free(root);
	free(text);
}
