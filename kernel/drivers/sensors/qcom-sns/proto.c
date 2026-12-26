/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<endian.h>
#include<errno.h>
#include<string.h>
#include"proto.h"

static void put_raw(sns_writer*w,const void*data,size_t size){
	if(w->failed||size>w->size-w->used){w->failed=true;return;}
	if(size)memcpy(w->data+w->used,data,size);
	w->used+=size;
}

static void put_number(sns_writer*w,uint64_t value){
	uint8_t bytes[10];
	size_t n=0;
	do{
		bytes[n]=value&0x7fU;
		value>>=7;
		if(value)bytes[n]|=0x80U;
		n++;
	}while(value);
	put_raw(w,bytes,n);
}

static void put_tag(sns_writer*w,unsigned field,sns_wire wire){
	put_number(w,((uint64_t)field<<3)|(unsigned)wire);
}

void sns_put_varint(sns_writer*w,unsigned field,uint64_t value){
	put_tag(w,field,SNS_VARINT);
	put_number(w,value);
}

void sns_put_fixed32(sns_writer*w,unsigned field,uint32_t value){
	put_tag(w,field,SNS_FIXED32);
	value=htole32(value);
	put_raw(w,&value,sizeof(value));
}

void sns_put_fixed64(sns_writer*w,unsigned field,uint64_t value){
	put_tag(w,field,SNS_FIXED64);
	value=htole64(value);
	put_raw(w,&value,sizeof(value));
}

void sns_put_bytes(sns_writer*w,unsigned field,const void*data,size_t size){
	put_tag(w,field,SNS_BYTES);
	put_number(w,size);
	put_raw(w,data,size);
}

static int take_number(sns_reader*r,uint64_t*out){
	uint64_t value=0;
	for(unsigned shift=0;shift<64U;shift+=7){
		uint8_t byte;
		if(!r->left)return EBADMSG;
		byte=*r->at++,r->left--;
		/* The tenth byte has one bit of 64 left. */
		if(shift==63U&&byte>1U)return EBADMSG;
		value|=(uint64_t)(byte&0x7fU)<<shift;
		if(!(byte&0x80U)){*out=value;return 0;}
	}
	return EBADMSG;
}

int sns_next(sns_reader*r,sns_field*field){
	uint64_t tag,size;
	int error;
	if(!r->left)return ENOENT;
	if((error=take_number(r,&tag)))return error;
	*field=(sns_field){.number=(uint32_t)(tag>>3),.wire=(sns_wire)(tag&7U)};
	if(tag>UINT32_MAX||!field->number)return EBADMSG;
	switch(field->wire){
		case SNS_VARINT:return take_number(r,&field->value);
		case SNS_FIXED32:{
			uint32_t value;
			if(r->left<sizeof(value))return EBADMSG;
			memcpy(&value,r->at,sizeof(value));
			field->value=le32toh(value);
			r->at+=sizeof(value),r->left-=sizeof(value);
			return 0;
		}
		case SNS_FIXED64:{
			uint64_t value;
			if(r->left<sizeof(value))return EBADMSG;
			memcpy(&value,r->at,sizeof(value));
			field->value=le64toh(value);
			r->at+=sizeof(value),r->left-=sizeof(value);
			return 0;
		}
		case SNS_BYTES:
			if((error=take_number(r,&size)))return error;
			if(size>r->left)return EBADMSG;
			field->data=r->at,field->size=(size_t)size;
			r->at+=field->size,r->left-=field->size;
			return 0;
		default:return EBADMSG;
	}
}

static sns_reader inside(const sns_field*field){
	return (sns_reader){.at=field->data,.left=field->size};
}

int sns_request(void*buffer,size_t size,size_t*used,const sns_suid*suid,uint32_t id,
	const void*payload,size_t payload_size){
	uint8_t small[24],body[128];
	sns_writer w={.data=buffer,.size=size},part={.data=small,.size=sizeof(small)};
	sns_put_fixed64(&part,1,suid->low);
	sns_put_fixed64(&part,2,suid->high);
	sns_put_bytes(&w,1,small,part.used);
	w.failed|=part.failed;
	sns_put_fixed32(&w,2,id);
	/* For the application processors, which are not worth waking for it. */
	part=(sns_writer){.data=small,.size=sizeof(small)};
	sns_put_varint(&part,1,1);
	sns_put_varint(&part,2,1);
	sns_put_bytes(&w,3,small,part.used);
	part=(sns_writer){.data=body,.size=sizeof(body)};
	if(payload_size)sns_put_bytes(&part,2,payload,payload_size);
	sns_put_bytes(&w,4,body,part.used);
	if(w.failed||part.failed)return EMSGSIZE;
	*used=w.used;
	return 0;
}

int sns_lookup_request(void*buffer,size_t size,size_t*used,const char*data_type){
	static const sns_suid lookup={SNS_SUID_LOOKUP,SNS_SUID_LOOKUP};
	uint8_t body[64];
	sns_writer w={.data=body,.size=sizeof(body)};
	sns_put_bytes(&w,1,data_type,strlen(data_type));
	/* Told again when there are more, and of every one rather than the default one. */
	sns_put_varint(&w,2,1);
	sns_put_varint(&w,3,0);
	if(w.failed)return EMSGSIZE;
	return sns_request(buffer,size,used,&lookup,SNS_MSG_SUID_REQ,body,w.used);
}

static int read_suid(const sns_field*field,sns_suid*out){
	sns_reader r=inside(field);
	sns_field f;
	unsigned seen=0;
	int error;
	if(field->wire!=SNS_BYTES)return EBADMSG;
	while(!(error=sns_next(&r,&f))){
		if((f.number!=1U&&f.number!=2U)||f.wire!=SNS_FIXED64)continue;
		if(f.number==1U)out->low=f.value;
		else out->high=f.value;
		seen|=f.number;
	}
	return error!=ENOENT?error:seen==3U?0:EBADMSG;
}

static int report_events(const void*data,size_t size,const sns_suid*from,sns_event_fn fn,void*priv){
	sns_reader r={.at=data,.left=size};
	sns_field f;
	int error;
	while(!(error=sns_next(&r,&f))){
		sns_reader event=inside(&f);
		const uint8_t*payload=NULL;
		size_t payload_size=0;
		uint32_t id=0;
		bool has_id=false;
		if(f.number!=2U)continue;
		if(f.wire!=SNS_BYTES)return EBADMSG;
		while(!(error=sns_next(&event,&f))){
			if(f.number==1U&&f.wire==SNS_FIXED32)id=(uint32_t)f.value,has_id=true;
			else if(f.number==3U&&f.wire==SNS_BYTES)payload=f.data,payload_size=f.size;
		}
		if(error!=ENOENT||!has_id)return EBADMSG;
		if(fn)fn(priv,from,id,payload,payload_size);
	}
	return error==ENOENT?0:error;
}

int sns_report(const void*data,size_t size,sns_event_fn fn,void*priv){
	sns_reader r={.at=data,.left=size};
	sns_field f;
	sns_suid from;
	bool has_suid=false;
	int error;
	while(!(error=sns_next(&r,&f))){
		if(f.number!=1U)continue;
		if((error=read_suid(&f,&from)))return error;
		has_suid=true;
	}
	if(error!=ENOENT)return error;
	if(!has_suid)return EBADMSG;
	if((error=report_events(data,size,&from,NULL,NULL)))return error;
	return report_events(data,size,&from,fn,priv);
}

/* Text of theirs for our log: what does not print or fit goes. */
static void read_text(const sns_field*field,char out[SNS_NAME_MAX]){
	size_t n=0;
	for(size_t i=0;i<field->size&&n<SNS_NAME_MAX-1U;i++)
		if(field->data[i]>' '&&field->data[i]<0x7fU)out[n++]=(char)field->data[i];
	out[n]=0;
}

int sns_lookup_event(const void*data,size_t size,sns_lookup*out){
	sns_reader r={.at=data,.left=size};
	sns_field f;
	int error;
	memset(out,0,sizeof(*out));
	while(!(error=sns_next(&r,&f))){
		if(f.number==1U&&f.wire==SNS_BYTES)read_text(&f,out->data_type);
		else if(f.number==2U){
			sns_suid suid;
			if((error=read_suid(&f,&suid)))return error;
			if(out->count<SNS_SUIDS_MAX)out->suid[out->count]=suid;
			out->count++;
		}
	}
	if(error!=ENOENT)return error;
	return out->data_type[0]?0:EBADMSG;
}

int sns_float_milli(uint32_t bits,uint64_t*out){
	unsigned exponent=(bits>>23)&0xffU;
	uint64_t mantissa=bits&0x7fffffU;
	if(!(bits&0x7fffffffU)){*out=0;return 0;}
	/* Below zero, not a number, or 2^31 and more: no rate. */
	if((bits>>31)||exponent>=127U+31U)return ERANGE;
	if(exponent)mantissa|=0x800000U;
	else exponent=1;
	mantissa*=1000U;
	/* The value is mantissa * 2^(exponent-150). */
	if(exponent>=150U)*out=mantissa<<(exponent-150U);
	else *out=150U-exponent>=64U?0:mantissa>>(150U-exponent);
	return 0;
}

/* One attribute: its id, and a list of texts and numbers. */
static int read_attribute(const sns_field*field,sns_attributes*out){
	enum{ATTR_NAME=0,ATTR_VENDOR=1,ATTR_RATES=6};
	sns_reader r=inside(field),values={0};
	sns_field f;
	uint64_t id=0;
	bool has_id=false;
	int error;
	if(field->wire!=SNS_BYTES)return EBADMSG;
	while(!(error=sns_next(&r,&f))){
		if(f.number==1U&&f.wire==SNS_VARINT)id=f.value,has_id=true;
		else if(f.number==2U&&f.wire==SNS_BYTES)values=inside(&f);
	}
	if(error!=ENOENT||!has_id)return EBADMSG;
	while(!(error=sns_next(&values,&f))){
		sns_reader item=inside(&f);
		if(f.number!=1U)continue;
		if(f.wire!=SNS_BYTES)return EBADMSG;
		while(!(error=sns_next(&item,&f))){
			uint64_t rate;
			if(f.number==2U&&f.wire==SNS_BYTES&&(id==ATTR_NAME||id==ATTR_VENDOR))
				read_text(&f,id==ATTR_NAME?out->name:out->vendor);
			else if(f.number==3U&&f.wire==SNS_FIXED32&&id==ATTR_RATES&&
				!sns_float_milli((uint32_t)f.value,&rate)){
				if(!out->rates||rate<out->rate_min)out->rate_min=rate;
				if(!out->rates||rate>out->rate_max)out->rate_max=rate;
				out->rates++;
			}
		}
		if(error!=ENOENT)return error;
	}
	return error==ENOENT?0:error;
}

int sns_attributes_event(const void*data,size_t size,sns_attributes*out){
	sns_reader r={.at=data,.left=size};
	sns_field f;
	int error;
	memset(out,0,sizeof(*out));
	while(!(error=sns_next(&r,&f))){
		int bad;
		if(f.number!=1U)continue;
		if((bad=read_attribute(&f,out)))return bad;
	}
	return error==ENOENT?0:error;
}
