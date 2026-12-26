// SPDX-License-Identifier: GPL-2.0-only
/*
 * In-kernel TFTP-over-QRTR server (Service ID 4096) for Qualcomm remoteprocs.
 *
 * Implements RFC 1350/2347 RRQ/WRQ/OACK/DATA/ACK/ERROR over QRTR, serving
 * read-only firmware files from Qualcomm firmware partitions and read-write
 * scratch files from a bounded in-RAM store, and nothing else: whoever asks
 * runs code which is not ours.
 */

#define TAG "qcom-tqftp"
#include<defines.h>
#include<errno.h>
#include<stddef.h>
#include<stdint.h>
#include<stdbool.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<strings.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>
#include<kernel/core/sections.h>
#include<kernel/firmware/firmware.h>
#include<kernel/fs/filesystem.h>
#include<kernel/net/qrtr.h>
#include<kernel/soc/qcom/firmware.h>
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>
#include<kernel/time/timer.h>
#include"tqftp.h"

#define TQFTP_SERVICE_ID 4096U
#define TQFTP_VERSION 1U
#define TQFTP_INSTANCE 0U
#define TQFTP_DEFAULT_BLKSIZE 512U
#define TQFTP_MAX_BLKSIZE 32768U
#define TQFTP_MAX_RW_FILES 64U
#define TQFTP_MAX_RW_FILE_SIZE (256U*1024U)
#define TQFTP_MAX_RW_TOTAL (2U*1024U*1024U)
#define TQFTP_MAX_SESSIONS 16U
/* What all sessions together may hold of firmware. What is asked for this way takes a few MiB. */
#define TQFTP_MAX_FIRMWARE_TOTAL (32U*1024U*1024U)
/* And those of one processor, so that another can always get something. */
#define TQFTP_MAX_FIRMWARE_NODE (TQFTP_MAX_FIRMWARE_TOTAL/2U)
/* Packets of one session which wait to be looked at, and requests which do. */
#define TQFTP_MAX_RX 64U
/* A request has a name, a mode and a few options. */
#define TQFTP_MAX_REQUEST 1024U
/* How long a finished write is still answered, as its last acknowledgement may be lost. */
#define TQFTP_LINGER_MS 5000U

#define TFTP_OP_RRQ 1U
#define TFTP_OP_WRQ 2U
#define TFTP_OP_DATA 3U
#define TFTP_OP_ACK 4U
#define TFTP_OP_ERROR 5U
#define TFTP_OP_OACK 6U

#define TFTP_ERR_NOT_FOUND 1U
#define TFTP_ERR_ACCESS 2U
#define TFTP_ERR_DISK_FULL 3U
#define TFTP_ERR_ILLEGAL 4U
#define TFTP_ERR_UNKNOWN_TID 5U

/* One that asks for the same wrong name for ever does not fill the log. */
#define TQFTP_MAX_REFUSED_LINES 16U

extern bool qcom_pdm_platform_supported(void);

struct tqftp_rw_file{
	char path[TQFTP_PATH_MAX];
	uint8_t*data;
	size_t size;
};

struct tqftp_session{
	struct tqftp_session*next;
	bool write;
	/* Reading: the last block was sent. Writing: it came, and the file is kept. */
	bool last;
	/* Something did not go out: to be sent again. */
	bool unsent;
	qrtr_address peer;
	/* Of the processor as it asked: once it has another one, nobody is left to go on with this. */
	uint64_t generation;
	qrtr_client*client;
	uint32_t blksize;
	uint32_t wsize;
	/* The last block sent or received, and when reading the last one acknowledged with what it ends at. */
	uint16_t block,acked;
	size_t acked_offset;
	/* As tqftp_judge() has it. */
	char path[TQFTP_PATH_MAX];
	const firmware*fw;
	const uint8_t*ro_data;
	uint8_t*rw_buf;
	size_t rw_cap;
	size_t size;
	size_t offset;
	uint64_t timeout_ms;
	uint64_t deadline_ms;
	struct sk_buff_head rx;
	/* Taken before a packet is queued, by several at a time. */
	unsigned waiting;
};

/* With a request in the queue. */
struct tqftp_from{
	qrtr_address peer;
	uint64_t generation;
};

static mutex tqftp_lock=mutex_initiator("qcom-tqftp");
static qrtr_client*tqftp_server_client;
static workqueue*tqftp_wq;
static struct sk_buff_head tqftp_rx;
static work_struct tqftp_rx_work;
static delayed_work tqftp_timeout_work;
static struct tqftp_session*tqftp_sessions;
static unsigned tqftp_waiting;
static struct tqftp_rw_file tqftp_rw_files[TQFTP_MAX_RW_FILES];
static size_t tqftp_rw_total;
/* As the sessions, only touched on the ordered queue. */
static size_t tqftp_firmware_total;
static void tqftp_session_destroy(struct tqftp_session*s);
static void tqftp_send_again(struct tqftp_session*s);

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
/* Only for the nodes of the test, as the service may have real ones besides. */
static tqftp_test_open_fn tqftp_test_open;
static bool tqftp_test_owner;
static bool tqftp_test_node(uint32_t node){
	return node>=TQFTP_TEST_NODE&&node<TQFTP_TEST_NODE+TQFTP_TEST_NODES;
}
#endif

/* Whether one of up to TQFTP_MAX_RX places in a queue is taken now. */
static bool tqftp_take_place(unsigned*waiting){
	if(__atomic_add_fetch(waiting,1U,__ATOMIC_ACQ_REL)<=TQFTP_MAX_RX)return true;
	__atomic_sub_fetch(waiting,1U,__ATOMIC_ACQ_REL);
	return false;
}

static struct sk_buff*tqftp_next(struct sk_buff_head*queue,unsigned*waiting){
	struct sk_buff*skb=skb_dequeue(queue);
	if(skb)__atomic_sub_fetch(waiting,1U,__ATOMIC_ACQ_REL);
	return skb;
}

/* While there are sessions: for what did not go out, which is mostly as too much was on its way, or for a timeout. */
static void tqftp_arm(void){
	bool unsent=false;
	for(struct tqftp_session*s=tqftp_sessions;s;s=s->next)unsent|=s->unsent;
	if(tqftp_sessions)mod_delayed_work(tqftp_wq,&tqftp_timeout_work,unsent?20:1000);
}

static void tqftp_timeout_dispatch(work_struct*work){
	uint64_t now=timer_read_milliseconds();
	(void)work;
	for(struct tqftp_session**at=&tqftp_sessions;*at;){
		struct tqftp_session*s=*at;
		if(s->deadline_ms&&now>=s->deadline_ms){
			*at=s->next;
			tqftp_session_destroy(s);
			continue;
		}
		if(s->unsent)tqftp_send_again(s);
		at=&s->next;
	}
	tqftp_arm();
}

static uint16_t get_be16(const uint8_t*p){
	return ((uint16_t)p[0]<<8)|p[1];
}

static void put_be16(uint8_t*p,uint16_t v){
	p[0]=v>>8;
	p[1]=v&0xffU;
}

static void tqftp_send_error(qrtr_client*client,const qrtr_address*peer,uint16_t code,const char*msg){
	uint8_t buf[128];
	size_t mlen=strlen(msg);
	if(mlen>sizeof(buf)-5)mlen=sizeof(buf)-5;
	put_be16(buf,TFTP_OP_ERROR);
	put_be16(buf+2,code);
	memcpy(buf+4,msg,mlen);
	buf[4+mlen]=0;
	(void)qrtr_send(client,peer,buf,5+mlen);
}

static int tqftp_send_ack(qrtr_client*client,const qrtr_address*peer,uint16_t block){
	uint8_t buf[4];
	put_be16(buf,TFTP_OP_ACK);
	put_be16(buf+2,block);
	return qrtr_send(client,peer,buf,sizeof(buf));
}

static struct tqftp_rw_file*tqftp_find_rw_locked(const char*path){
	for(size_t i=0;i<TQFTP_MAX_RW_FILES;i++)
		if(tqftp_rw_files[i].path[0]&&!strcmp(tqftp_rw_files[i].path,path))
			return &tqftp_rw_files[i];
	return NULL;
}

static int tqftp_store_rw(const char*path,const uint8_t*data,size_t size){
	struct tqftp_rw_file*slot=NULL;
	uint8_t*copy;
	if(size>TQFTP_MAX_RW_FILE_SIZE)return ENOSPC;
	copy=size?malloc(size):NULL;
	if(size&&!copy)return ENOMEM;
	if(size)memcpy(copy,data,size);
	mutex_lock_uninterruptible(&tqftp_lock);
	slot=tqftp_find_rw_locked(path);
	if(!slot){
		for(size_t i=0;i<TQFTP_MAX_RW_FILES;i++)
			if(!tqftp_rw_files[i].path[0]){slot=&tqftp_rw_files[i];break;}
	}
	if(!slot){
		mutex_unlock(&tqftp_lock);
		free(copy);
		return ENOSPC;
	}
	if(tqftp_rw_total-slot->size+size>TQFTP_MAX_RW_TOTAL){
		mutex_unlock(&tqftp_lock);
		free(copy);
		return ENOSPC;
	}
	tqftp_rw_total=tqftp_rw_total-slot->size+size;
	free(slot->data);
	strlcpy(slot->path,path,sizeof(slot->path));
	slot->data=copy;
	slot->size=size;
	mutex_unlock(&tqftp_lock);
	return 0;
}

/* /, and components of letters, digits, '_', '-', '+' and '.' which do not begin with a dot. */
static bool tqftp_path_plain(const char*path){
	size_t length=strnlen(path,TQFTP_PATH_MAX);
	if(path[0]!='/'||length>=TQFTP_PATH_MAX||path[length-1U]=='/')return false;
	for(size_t i=1;i<length;i++){
		char c=path[i];
		bool first=path[i-1U]=='/';
		if(c=='/'?first:c=='.'?first:!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
			c=='_'||c=='-'||c=='+'))return false;
	}
	return true;
}

/*
 * As the vendor's own server confines them: each processor of the SoC has the
 * two directories of firmware, a place of its own to write, and one shared by
 * all. That server would also give out a part of the persist partition and
 * take dumps; neither is needed to run a processor. A PCI device or a program
 * of ours is no processor of the SoC.
 */
tqftp_access tqftp_judge(bool soc,uint32_t node,const char*path,char name[TQFTP_PATH_MAX]){
	static const char*const firmware[]={"/readonly/firmware/image/","/readonly/vendor/firmware/"};
	int length;
	if(!soc||!tqftp_path_plain(path))return TQFTP_REFUSED;
	for(size_t i=0;i<ARRAY_SIZE(firmware);i++){
		size_t prefix=strlen(firmware[i]);
		if(strncmp(path,firmware[i],prefix))continue;
		strlcpy(name,path+prefix,TQFTP_PATH_MAX);
		return TQFTP_FIRMWARE;
	}
	if(!strncmp(path,"/shared/",8))length=snprintf(name,TQFTP_PATH_MAX,"%s",path);
	else if(!strncmp(path,"/readwrite/",11))length=snprintf(name,TQFTP_PATH_MAX,"%u:%s",node,path);
	else return TQFTP_REFUSED;
	/* Two long names must not become one. */
	return length>0&&(size_t)length<TQFTP_PATH_MAX?TQFTP_MEMORY:TQFTP_REFUSED;
}

static void tqftp_refuse(const qrtr_address*peer,const char*path,bool write){
	static unsigned lines;
	tqftp_send_error(tqftp_server_client,peer,TFTP_ERR_ACCESS,"not allowed");
	if(lines>=TQFTP_MAX_REFUSED_LINES)return;
	lines++;
	log_warn("node %u may not %s %s%s",peer->node,write?"write":"read",tqftp_path_plain(path)?path:"a malformed name",
		lines==TQFTP_MAX_REFUSED_LINES?"; no more of this is told":"");
}

/*
 * Whether a file that was opened is where firmware is, wherever a link led:
 * in /image of the firmware partition, /firmware of the vendor's, or our own
 * lib/firmware.
 */
bool tqftp_is_firmware(const file*fo){
	for(const file*dir=fo?fo->parent:NULL;dir&&dir->parent;dir=dir->parent){
		bool firmware=!strcmp(dir->name,"firmware");
		if(!dir->parent->parent&&(firmware||!strcmp(dir->name,"image")))return true;
		if(firmware&&!strcmp(dir->parent->name,"lib"))return true;
	}
	return false;
}

static int tqftp_open_firmware(uint32_t node,const char*name,const firmware**fw_out){
	size_t held=0,max;
	int r;
	for(struct tqftp_session*at=tqftp_sessions;at;at=at->next)
		if(at->fw&&at->peer.node==node)held+=at->fw->size;
	max=MIN(TQFTP_MAX_FIRMWARE_TOTAL-tqftp_firmware_total,TQFTP_MAX_FIRMWARE_NODE-held);
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	if(tqftp_test_open&&tqftp_test_node(node)){
		if(!(r=tqftp_test_open(name,fw_out,max)))tqftp_firmware_total+=(*fw_out)->size;
		return r;
	}
#endif
	r=qcom_request_firmware_partitions_max(fw_out,name,NULL,max);
	if(r&&r!=EFBIG)r=request_firmware_max(fw_out,name,NULL,max);
	if(r==EFBIG)log_warn("no room for %s: %zu bytes are left",name,max);
	if(r)return r;
	if(tqftp_is_firmware((*fw_out)->source)){
		tqftp_firmware_total+=(*fw_out)->size;
		return 0;
	}
	log_warn("%s leads out of the firmware directories",name);
	release_firmware(*fw_out);
	*fw_out=NULL;
	return EACCES;
}

static void tqftp_session_destroy(struct tqftp_session*s){
	if(!s)return;
	if(s->client)qrtr_client_close(s->client);
	skb_queue_purge(&s->rx);
	if(s->fw){
		tqftp_firmware_total-=s->fw->size;
		release_firmware(s->fw);
	}
	free(s->rw_buf);
	free(s);
}

/* Who it was with left, and may be back: with the same number and port, but it did not ask for this. */
static bool tqftp_session_gone(const struct tqftp_session*s){
	return s->generation!=qrtr_processor_generation(s->peer.node);
}

/* What is left of the window after the last block acknowledged, as far as it goes out. */
static void tqftp_send_window(struct tqftp_session*s){
	uint8_t*pkt=malloc(4+s->blksize);
	s->unsent=!pkt;
	if(!pkt)return;
	while((uint16_t)(s->block-s->acked)<s->wsize&&!s->last){
		size_t chunk=MIN(s->size-s->offset,s->blksize);
		put_be16(pkt,TFTP_OP_DATA);
		put_be16(pkt+2,(uint16_t)(s->block+1U));
		if(chunk)memcpy(pkt+4,s->ro_data+s->offset,chunk);
		if(tqftp_session_gone(s)||qrtr_send(s->client,&s->peer,pkt,4+chunk)){
			s->unsent=true;
			break;
		}
		s->block++;
		s->offset+=chunk;
		s->last=chunk<s->blksize;
	}
	free(pkt);
}

static void tqftp_send_again(struct tqftp_session*s){
	if(s->write)s->unsent=tqftp_session_gone(s)||tqftp_send_ack(s->client,&s->peer,s->block)!=0;
	else tqftp_send_window(s);
}

/* The transfer went on: only that keeps a session, however often something is sent again. */
static void tqftp_session_heard(struct tqftp_session*s){
	s->deadline_ms=timer_read_milliseconds()+(s->write&&s->last?TQFTP_LINGER_MS:s->timeout_ms);
}

/* Of a read: whether that was all. An old acknowledgement again asks for what follows it. */
static bool tqftp_session_acked(struct tqftp_session*s,uint16_t blk){
	uint16_t blocks=(uint16_t)(blk-s->acked);
	if(blocks>(uint16_t)(s->block-s->acked))return false;
	s->acked=blk;
	s->acked_offset=MIN(s->size,s->acked_offset+(size_t)blocks*s->blksize);
	if(blocks)tqftp_session_heard(s);
	if(blk==s->block){
		if(s->last)return true;
	}else s->block=blk,s->offset=s->acked_offset,s->last=false;
	tqftp_send_window(s);
	return false;
}

static bool tqftp_session_process(struct tqftp_session*s){
	struct sk_buff*skb;
	bool done=false;
	while((skb=tqftp_next(&s->rx,&s->waiting))){
		/* Nothing of the old one, nor an answer to it, after a new one came. */
		if(tqftp_session_gone(s))done=true;
		else if(skb->len>=4){
			uint16_t op=get_be16(skb->data);
			uint16_t blk=get_be16(skb->data+2);
			if(!s->write&&op==TFTP_OP_ACK){
				done=tqftp_session_acked(s,blk);
			}else if(s->write&&op==TFTP_OP_DATA){
				size_t dlen=skb->len-4;
				/* That one again: its acknowledgement did not get there. */
				if(blk==s->block&&blk)tqftp_send_again(s);
				else if(!s->last&&dlen<=s->blksize&&blk==(uint16_t)(s->block+1U)){
					if(s->offset+dlen>TQFTP_MAX_RW_FILE_SIZE){
						tqftp_send_error(s->client,&s->peer,TFTP_ERR_DISK_FULL,"file too large");
						done=true;
					}else{
						if(s->offset+dlen>s->rw_cap){
							size_t ncap=MAX(s->rw_cap*2U,s->offset+dlen);
							uint8_t*nb=realloc(s->rw_buf,ncap);
							if(!nb){
								tqftp_send_error(s->client,&s->peer,TFTP_ERR_DISK_FULL,"oom");
								done=true;
								goto next_pkt;
							}
							s->rw_buf=nb;
							s->rw_cap=ncap;
						}
						if(dlen)memcpy(s->rw_buf+s->offset,skb->data+4,dlen);
						s->offset+=dlen;
						s->block=blk;
						/* The last one is only acknowledged once the file is kept. */
						s->last=dlen<s->blksize;
						if(s->last&&tqftp_store_rw(s->path,s->rw_buf,s->offset)){
							tqftp_send_error(s->client,&s->peer,TFTP_ERR_DISK_FULL,"no room");
							done=true;
						}else{
							if(s->last)free(s->rw_buf),s->rw_buf=NULL,s->rw_cap=0;
							tqftp_session_heard(s);
							tqftp_send_again(s);
						}
					}
				}
			}else if(op==TFTP_OP_ERROR){
				done=true;
			}
		}
next_pkt:
		kfree_skb(skb);
		if(done)break;
	}
	return done;
}

static void tqftp_session_rx(void*priv,const qrtr_address*source,const void*data,size_t len){
	struct tqftp_session*s=priv;
	struct sk_buff*skb;
	if(!source||source->node!=s->peer.node||source->port!=s->peer.port)return;
	if(!len||len>4U+s->blksize||!tqftp_take_place(&s->waiting))return;
	skb=alloc_skb(len,GFP_KERNEL);
	if(!skb){
		__atomic_sub_fetch(&s->waiting,1U,__ATOMIC_ACQ_REL);
		return;
	}
	memcpy(skb_put(skb,len),data,len);
	skb_queue_tail(&s->rx,skb);
	queue_work(tqftp_wq,&tqftp_rx_work);
}

static size_t tqftp_append_opt(uint8_t*buf,size_t pos,size_t cap,const char*k,const char*v){
	size_t kl=strlen(k)+1,vl=strlen(v)+1;
	if(pos+kl+vl>cap)return pos;
	memcpy(buf+pos,k,kl);pos+=kl;
	memcpy(buf+pos,v,vl);pos+=vl;
	return pos;
}

static void tqftp_handle_request(const struct tqftp_from*from,const uint8_t*data,size_t len){
	const qrtr_address*peer=&from->peer;
	struct tqftp_session*s=NULL;
	uint16_t op;
	const char*path,*mode;
	size_t pos=2;
	bool has_blksize=false,has_tsize=false,has_wsize=false,has_timeout=false;
	const char*timeout_opt="timeout";
	char name[TQFTP_PATH_MAX];
	tqftp_access access;
	uint32_t blksize=TQFTP_DEFAULT_BLKSIZE,wsize=1,timeout=0;
	if(len<4)return;
	op=get_be16(data);
	if(op!=TFTP_OP_RRQ&&op!=TFTP_OP_WRQ)return;
	path=(const char*)(data+pos);
	const uint8_t*nul=memchr(data+pos,0,len-pos);
	if(!nul)return;
	pos=(size_t)(nul-data)+1;
	if(pos>=len)return;
	mode=(const char*)(data+pos);
	nul=memchr(data+pos,0,len-pos);
	if(!nul)return;
	pos=(size_t)(nul-data)+1;
	(void)mode;
	while(pos<len){
		const char*opt=(const char*)(data+pos);
		const char*val;
		nul=memchr(data+pos,0,len-pos);
		if(!nul)break;
		pos=(size_t)(nul-data)+1;
		if(pos>=len)break;
		val=(const char*)(data+pos);
		nul=memchr(data+pos,0,len-pos);
		if(!nul)break;
		pos=(size_t)(nul-data)+1;
		if(!strcasecmp(opt,"blksize")){
			unsigned long v=strtoul(val,NULL,10);
			if(v>=8&&v<=TQFTP_MAX_BLKSIZE){blksize=(uint32_t)v;has_blksize=true;}
		}else if(!strcasecmp(opt,"tsize")){
			has_tsize=true;
		}else if(!strcasecmp(opt,"wsize")){
			unsigned long v=strtoul(val,NULL,10);
			if(v>=1&&v<=16){wsize=(uint32_t)v;has_wsize=true;}
		}else if(!strcasecmp(opt,"timeout")||!strcasecmp(opt,"timeoutms")){
			timeout=(uint32_t)strtoul(val,NULL,10);
			timeout_opt=!strcasecmp(opt,"timeoutms")?"timeoutms":"timeout";
			has_timeout=true;
		}
	}
	/* It left since. */
	if(from->generation!=qrtr_processor_generation(peer->node))return;
	access=tqftp_judge(from->generation!=0,peer->node,path,name);
	if(access==TQFTP_REFUSED||(access==TQFTP_FIRMWARE&&op==TFTP_OP_WRQ)){
		tqftp_refuse(peer,path,op==TFTP_OP_WRQ);
		return;
	}
	log_debug("%s '%s' blksize=%u wsize=%u from %u:%u",
		op==TFTP_OP_RRQ?"RRQ":"WRQ",path,blksize,wsize,peer->node,peer->port);
	{
		unsigned sessions=0;
		for(struct tqftp_session**at=&tqftp_sessions;*at;){
			struct tqftp_session*old=*at;
			/* Asked again, as our answer did not get there. */
			if(old->peer.node==peer->node&&old->peer.port==peer->port){
				*at=old->next;
				tqftp_session_destroy(old);
				continue;
			}
			sessions++,at=&old->next;
		}
		if(sessions>=TQFTP_MAX_SESSIONS){
			tqftp_send_error(tqftp_server_client,peer,TFTP_ERR_DISK_FULL,"too many sessions");
			return;
		}
	}
	s=zalloc(sizeof(*s));
	if(!s)return;
	s->write=(op==TFTP_OP_WRQ);
	s->peer=*peer,s->generation=from->generation;
	s->blksize=blksize;
	s->wsize=wsize;
	s->timeout_ms=(uint64_t)(timeout?MIN(timeout,60U):60U)*1000U;
	tqftp_session_heard(s);
	strlcpy(s->path,name,sizeof(s->path));
	skb_queue_head_init(&s->rx);
	if(qrtr_client_open(&s->client,tqftp_session_rx,s)){
		free(s);
		return;
	}
	if(!s->write){
		bool found_rw=false;
		mutex_lock_uninterruptible(&tqftp_lock);
		struct tqftp_rw_file*rw=access==TQFTP_MEMORY?tqftp_find_rw_locked(name):NULL;
		if(rw&&rw->size){
			s->rw_buf=malloc(rw->size);
			if(s->rw_buf){
				memcpy(s->rw_buf,rw->data,rw->size);
				s->ro_data=s->rw_buf;
				s->size=rw->size;
				found_rw=true;
			}
		}
		mutex_unlock(&tqftp_lock);
		if(!found_rw){
			int r=access==TQFTP_FIRMWARE?tqftp_open_firmware(peer->node,name,&s->fw):ENOENT;
			if(r){
				if(r==EFBIG)tqftp_send_error(s->client,peer,TFTP_ERR_DISK_FULL,"too large");
				else tqftp_send_error(s->client,peer,TFTP_ERR_NOT_FOUND,"file not found");
				tqftp_session_destroy(s);
				return;
			}
			s->ro_data=s->fw->data;
			s->size=s->fw->size;
		}
	}
	if(has_blksize||has_tsize||has_wsize||has_timeout){
		uint8_t oack[256];
		char num[32];
		size_t opos=2;
		put_be16(oack,TFTP_OP_OACK);
		if(has_blksize){
			snprintf(num,sizeof(num),"%u",s->blksize);
			opos=tqftp_append_opt(oack,opos,sizeof(oack),"blksize",num);
		}
		if(has_tsize){
			snprintf(num,sizeof(num),"%zu",s->write?0:s->size);
			opos=tqftp_append_opt(oack,opos,sizeof(oack),"tsize",num);
		}
		if(has_wsize){
			snprintf(num,sizeof(num),"%u",s->wsize);
			opos=tqftp_append_opt(oack,opos,sizeof(oack),"wsize",num);
		}
		if(has_timeout){
			snprintf(num,sizeof(num),"%u",timeout?timeout:1);
			opos=tqftp_append_opt(oack,opos,sizeof(oack),timeout_opt,num);
		}
		/* It asks again when it hears nothing. */
		if(qrtr_send(s->client,peer,oack,opos)){
			tqftp_session_destroy(s);
			return;
		}
	}else tqftp_send_again(s);
	s->next=tqftp_sessions;
	tqftp_sessions=s;
}

/* Nobody is left to go on with these, and the processor asks anew when it is back. */
static void tqftp_drop_gone(void){
	for(struct tqftp_session**at=&tqftp_sessions;*at;){
		struct tqftp_session*s=*at;
		if(tqftp_session_gone(s)){
			*at=s->next;
			tqftp_session_destroy(s);
		}else at=&s->next;
	}
}

static void tqftp_rx_dispatch(work_struct*work){
	struct sk_buff*skb;
	(void)work;
	tqftp_drop_gone();
	while((skb=tqftp_next(&tqftp_rx,&tqftp_waiting))){
		struct tqftp_from from;
		memcpy(&from,skb->cb,sizeof(from));
		tqftp_handle_request(&from,skb->data,skb->len);
		kfree_skb(skb);
	}
	for(struct tqftp_session**at=&tqftp_sessions;*at;){
		struct tqftp_session*s=*at;
		if(tqftp_session_process(s)){
			*at=s->next;
			tqftp_session_destroy(s);
		}else at=&s->next;
	}
	tqftp_arm();
}

static void tqftp_server_rx(void*priv,const qrtr_address*source,const void*data,size_t len){
	struct tqftp_from from={.peer=*source,.generation=qrtr_processor_generation(source->node)};
	struct sk_buff*skb;
	(void)priv;
	if(!len||len>TQFTP_MAX_REQUEST||!tqftp_take_place(&tqftp_waiting))return;
	skb=alloc_skb(len,GFP_KERNEL);
	if(!skb){
		__atomic_sub_fetch(&tqftp_waiting,1U,__ATOMIC_ACQ_REL);
		return;
	}
	memcpy(skb_put(skb,len),data,len);
	memcpy(skb->cb,&from,sizeof(from));
	skb_queue_tail(&tqftp_rx,skb);
	queue_work(tqftp_wq,&tqftp_rx_work);
}

/* Whose sessions these are, the generations tell: one that is back by now has another. */
static void tqftp_node_down(void*priv,uint32_t node){
	(void)priv,(void)node;
	queue_work(tqftp_wq,&tqftp_rx_work);
}

static int tqftp_start(void){
	int r;
	skb_queue_head_init(&tqftp_rx);
	INIT_WORK(&tqftp_rx_work,tqftp_rx_dispatch);
	INIT_DELAYED_WORK(&tqftp_timeout_work,tqftp_timeout_dispatch);
	tqftp_wq=alloc_ordered_workqueue("qcom-tqftp",0);
	if(!tqftp_wq)return errno?:ENOMEM;
	if((r=qrtr_client_open(&tqftp_server_client,tqftp_server_rx,NULL))){
		log_warn("qrtr_client_open failed: %s",strerror(r));
		destroy_workqueue(tqftp_wq);
		tqftp_wq=NULL;
		return r;
	}
	(void)qrtr_client_set_node_down(tqftp_server_client,tqftp_node_down,NULL);
	if((r=qrtr_server_publish(tqftp_server_client,TQFTP_SERVICE_ID,
		TQFTP_VERSION,TQFTP_INSTANCE))){
		log_warn("publish TFTP service failed: %s",strerror(r));
		qrtr_client_close(tqftp_server_client);
		tqftp_server_client=NULL;
		destroy_workqueue(tqftp_wq);
		tqftp_wq=NULL;
		return r;
	}
	return 0;
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int tqftp_test_start(tqftp_test_open_fn open){
	int r=0;
	tqftp_test_owner=!tqftp_wq;
	if(tqftp_test_owner&&(r=tqftp_start()))return r;
	flush_workqueue(tqftp_wq);
	tqftp_test_open=open;
	return 0;
}

static void tqftp_test_forget(void){
	mutex_lock_uninterruptible(&tqftp_lock);
	for(size_t i=0;i<TQFTP_MAX_RW_FILES;i++){
		struct tqftp_rw_file*file=&tqftp_rw_files[i];
		if(!file->path[0]||!tqftp_test_node((uint32_t)strtoul(file->path,NULL,10)))continue;
		tqftp_rw_total-=file->size;
		free(file->data);
		*file=(struct tqftp_rw_file){0};
	}
	mutex_unlock(&tqftp_lock);
}

/* With its nodes gone by now. */
void tqftp_test_stop(void){
	flush_workqueue(tqftp_wq);
	tqftp_test_open=NULL;
	tqftp_test_forget();
	if(!tqftp_test_owner)return;
	qrtr_client_close(tqftp_server_client);
	tqftp_server_client=NULL;
	flush_workqueue(tqftp_wq);
	(void)cancel_delayed_work_sync(&tqftp_timeout_work);
	while(tqftp_sessions){
		struct tqftp_session*s=tqftp_sessions;
		tqftp_sessions=s->next;
		tqftp_session_destroy(s);
	}
	skb_queue_purge(&tqftp_rx);
	tqftp_waiting=0;
	destroy_workqueue(tqftp_wq);
	tqftp_wq=NULL;
}

/* On the queue of the service, where the sessions may be looked at. */
static struct{
	work_struct work;
	uint64_t age;
	unsigned sessions;
	size_t held;
}tqftp_test_look;

static void tqftp_test_look_work(work_struct*work){
	size_t all=0;
	(void)work;
	tqftp_test_look.sessions=0,tqftp_test_look.held=0;
	if(tqftp_test_look.age!=UINT64_MAX){
		for(struct tqftp_session*s=tqftp_sessions;s;s=s->next)if(tqftp_test_node(s->peer.node))
			s->deadline_ms-=MIN(s->deadline_ms-1U,tqftp_test_look.age);
		tqftp_timeout_dispatch(NULL);
	}
	for(struct tqftp_session*s=tqftp_sessions;s;s=s->next){
		size_t size=s->fw?s->fw->size:0;
		all+=size;
		if(tqftp_test_node(s->peer.node))tqftp_test_look.sessions++,tqftp_test_look.held+=size;
	}
	if(all!=tqftp_firmware_total)tqftp_test_look.held=SIZE_MAX;
}

static void tqftp_test_do(uint64_t age){
	flush_workqueue(tqftp_wq);
	tqftp_test_look.age=age;
	INIT_WORK(&tqftp_test_look.work,tqftp_test_look_work);
	queue_work(tqftp_wq,&tqftp_test_look.work);
	flush_work(&tqftp_test_look.work);
}

void tqftp_test_state(unsigned*sessions,size_t*held){
	tqftp_test_do(UINT64_MAX);
	*sessions=tqftp_test_look.sessions,*held=tqftp_test_look.held;
}

void tqftp_test_age(uint64_t ms){
	tqftp_test_do(ms);
}
#endif

static void qcom_tqftp_init(void){
	if(!qcom_pdm_platform_supported()||tqftp_start())return;
	log_info("Qualcomm TFTP-over-QRTR service registered");
}

REGISTER_TASK_INIT(qcom_tqftp_init);
