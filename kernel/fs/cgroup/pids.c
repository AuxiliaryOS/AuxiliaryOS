/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The pids controller: a task is charged to its group and every one above it
 * from its fork, or the move which first counts it, until it is freed. Only
 * fork is held to pids.max; a move goes wherever it is allowed to, as on Linux.
 */
#include"cgroup-private.h"

int cgroup_pids_fork_check_locked(cgroup*cg){
	for(cgroup*c=cg;c;c=c->parent){
		if(c->pids_current<c->pids_max)continue;
		for(;c;c=c->parent)c->pids_events_max++;
		return EAGAIN;
	}
	return 0;
}

void cgroup_pids_charge_locked(task*t,cgroup*cg){
	for(;cg;cg=cg->parent)cg->pids_current++;
	t->pids_charged=true;
}

void cgroup_pids_uncharge_locked(task*t){
	if(!t->pids_charged)return;
	for(cgroup*c=t->cgroup?:&cgroup_root;c;c=c->parent)c->pids_current--;
	t->pids_charged=false;
}

int cgroup_pids_subtree_check_locked(cgroup*cg,bool enable){
	if(enable)return cg==&cgroup_root||(cg->parent&&cg->parent->pids_subtree)?0:ENODEV;
	for(list*l=cg->children.head;l;l=list_next(l)){
		cgroup*child=container_of(l,cgroup,sibling);
		if(child->pids_subtree||child->pids_max!=SIZE_MAX)return EBUSY;
	}
	return 0;
}

// "max" or a count, whitespace around it
static int parse_max(const char*buffer,size_t size,size_t*out){
	char text[32],*at=text,*end;
	if(size>=sizeof(text))return EINVAL;
	memcpy(text,buffer,size);
	text[size]=0;
	while(*at==' '||*at=='\t'||*at=='\n')at++;
	end=at+strlen(at);
	while(end>at&&(end[-1]==' '||end[-1]=='\t'||end[-1]=='\n'))*--end=0;
	if(!strcmp(at,"max")){
		*out=SIZE_MAX;
		return 0;
	}
	size_t value=0;
	if(!*at)return EINVAL;
	for(;*at;at++){
		if(*at<'0'||*at>'9')return EINVAL;
		// no more tasks than ids for them
		if((value=value*10+(size_t)(*at-'0'))>INT32_MAX)return EINVAL;
	}
	*out=value;
	return 0;
}

int cgroup_pids_set_max(cgroup*cg,const char*buffer,size_t size){
	size_t max;
	int r=parse_max(buffer,size,&max);
	if(r)return r;
	spinlock_lock(&cgroup_lock);
	if(cg->removed)r=ENOENT;
	else if(cg==&cgroup_root)r=EINVAL;
	else if(!cg->parent->pids_subtree)r=ENODEV;
	else cg->pids_max=max;
	spinlock_unlock(&cgroup_lock);
	return r;
}

int cgroup_pids_text(cgroup*cg,enum cgroup_pids_file kind,char*buffer,size_t size){
	spinlock_lock(&cgroup_lock);
	const size_t current=cg->pids_current,max=cg->pids_max;
	const uint64_t events=cg->pids_events_max;
	spinlock_unlock(&cgroup_lock);
	int n;
	switch(kind){
		case CGROUP_PIDS_CURRENT:n=snprintf(buffer,size,"%zu\n",current);break;
		case CGROUP_PIDS_MAX:
			n=max==SIZE_MAX?snprintf(buffer,size,"max\n"):snprintf(buffer,size,"%zu\n",max);
			break;
		case CGROUP_PIDS_EVENTS:n=snprintf(buffer,size,"max %llu\n",(unsigned long long)events);break;
		default:return EINVAL;
	}
	return n<0||(size_t)n>=size?ENAMETOOLONG:0;
}
