/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"confd.h"
#include"../atomic-write.h"
#include<aux-log.h>
#include<fcntl.h>
#include<stdio.h>
#include<string.h>
#include<sys/stat.h>
#include<tzdata.h>
#include<unistd.h>

/* libc reads no longer line. */
#define ZONE_MAX 127U

static bool zone_valid(const char*text,size_t length){
	static const char allowed[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789<>+-,.:/";
	return length<=ZONE_MAX&&strspn(text,allowed)==length&&tz_posix_valid(text);
}

static bool zone_is(const char*file,const char*line,size_t size){
	char now[ZONE_MAX+2];
	int fd=open(file,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
	ssize_t n;
	if(fd<0)return false;
	n=read(fd,now,sizeof(now));
	close(fd);
	return n==(ssize_t)size&&!memcmp(now,line,size);
}

static int zone_write(int fd,void*context){
	const char*line=context;
	size_t size=strlen(line);
	/* Every program reads it, whatever this one's umask. */
	return fchmod(fd,0644)<0||write(fd,line,size)!=(ssize_t)size?-1:0;
}

/* Running programs see the new time zone by themselves; without one the file is left alone. */
int confd_zone_apply(confd_store*s,const char*file){
	char line[ZONE_MAX+2];
	confd_node*n=confd_lookup(s,CONFD_ZONE,0);
	size_t length=0;
	const char*zone=n&&n->value?ipcbus_value_as_string(n->value,&length):NULL;
	if(!zone||!length)return 0;
	if(!zone_valid(zone,length)){errno=EINVAL;goto fail;}
	snprintf(line,sizeof(line),"%s\n",zone);
	if(zone_is(file,line,length+1))return 0;
	if(user_atomic_write_stream(file,zone_write,line)==0)return 0;
fail:
	if(aux_log(AUX_LOG_WARN,"confd","%s: %s",CONFD_ZONE,strerror(errno))<0)
		fprintf(stderr,"confd: %s is not in use\n",CONFD_ZONE);
	return -1;
}
