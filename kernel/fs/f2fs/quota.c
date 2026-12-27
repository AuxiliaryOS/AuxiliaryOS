/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Read-only F2FS vfsv1 (v2r1) quota parser, structural verifier (Tier A),
 * lookup, and accounting cross-checker (Tier B).
 *
 * Phase 1 is strictly read-only: normal RO mounts never block on quota file
 * validation (only advisory warnings are logged), and writable quota features
 * remain gated off in F2FS_WRITABLE_FEATURES.
 */

#define TAG "f2fs"
#include "f2fs.h"
#include <kernel/core/log.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include<kernel/mm/memory.h>

#define F2FS_QUOTA_MAGIC_USR 0xd9c01f11U
#define F2FS_QUOTA_MAGIC_GRP 0xd9c01927U
#define F2FS_QUOTA_MAGIC_PRJ 0xd9c03f14U
#define F2FS_QUOTA_V2R0_VERSION 0U
#define F2FS_QUOTA_V2R1_VERSION 1U
#define F2FS_QUOTA_DQF_ALLOWED 0x0001U /* DQF_ROOT_SQUASH */
#define F2FS_QUOTA_TREEOFF 1U
#define F2FS_QUOTA_TREEDEPTH 4U
#define F2FS_QUOTA_PTRS_PER_BLK (F2FS_QUOTA_BLKSIZE/sizeof(uint32_t))
#define F2FS_QUOTA_DB_HEADER 16U
#define F2FS_QUOTA_ENTRY_SIZE 72U
#define F2FS_QUOTA_ENTRIES_PER_BLK ((F2FS_QUOTA_BLKSIZE-F2FS_QUOTA_DB_HEADER)/F2FS_QUOTA_ENTRY_SIZE)
#define F2FS_QUOTA_XATTR_NODE_OFFSET (UINT32_MAX>>3)

#define F2FS_QBLK_ROLE_MASK 0x0fU
#define F2FS_QBLK_UNSEEN 0U
#define F2FS_QBLK_HEADER 1U
#define F2FS_QBLK_INTERNAL 2U
#define F2FS_QBLK_DATA 3U
#define F2FS_QBLK_FREE 4U
#define F2FS_QBLK_FREE_ENTRY_SEEN 0x80U

typedef struct f2fs_quota_reader{
	optical_super*super;
	f2fs_inode inode;
	f2fs_map_cache map;
	uint8_t*page_buf;
	uint32_t cached_logical;
	bool page_valid;
	uint32_t max_qblks;
}f2fs_quota_reader;

typedef struct f2fs_quota_acct_rec{
	uint32_t id;
	uint64_t expected_inodes;
	uint64_t expected_space;
	uint64_t actual_inodes;
	uint64_t actual_space;
}f2fs_quota_acct_rec;

typedef struct f2fs_quota_acct_table{
	bool active;
	f2fs_quota_acct_rec*recs;
	size_t count;
	size_t cap;
}f2fs_quota_acct_table;

static uint32_t f2fs_quota_magic(f2fs_quota_type type){
	switch(type){
		case F2FS_QUOTA_USR:return F2FS_QUOTA_MAGIC_USR;
		case F2FS_QUOTA_GRP:return F2FS_QUOTA_MAGIC_GRP;
		case F2FS_QUOTA_PRJ:return F2FS_QUOTA_MAGIC_PRJ;
		default:return 0;
	}
}

static void f2fs_quota_reject(unsigned type,uint32_t ino,const char*reason){
	log_error("metadata f2fs reject field=quota type=%u ino=%u reason=%s",
		type,ino,reason);
}

static bool f2fs_quota_entry_unused(const uint8_t*rec){
	for(size_t i=0;i<F2FS_QUOTA_ENTRY_SIZE;i++)
		if(rec[i])return false;
	return true;
}

static bool f2fs_quota_zero_range(const uint8_t*p,size_t len){
	for(size_t i=0;i<len;i++)
		if(p[i])return false;
	return true;
}

static void f2fs_quota_decode_entry(const uint8_t*rec,f2fs_quota_entry*out){
	out->id=optical_le32(rec+0U);
	out->ihard=optical_le64(rec+8U);
	out->isoft=optical_le64(rec+16U);
	out->curinodes=optical_le64(rec+24U);
	out->bhard=optical_le64(rec+32U);
	out->bsoft=optical_le64(rec+40U);
	out->curspace=optical_le64(rec+48U);
	out->btime=optical_le64(rec+56U);
	out->itime=optical_le64(rec+64U);
}

/* Validate superblock feature bits, qf_ino[] bounds/uniqueness, and checkpoint flags.
 * Sets *enabled_out=true when F2FS_FEATURE_QUOTA_INO is active. */
static int f2fs_quota_check_super(optical_super*super,bool*enabled_out,bool log_reject){
	f2fs_volume*v=f2fs_volume_of(super);
	if(!v||!enabled_out)return EINVAL;
	*enabled_out=false;
	bool has_quota=!!(v->feature&F2FS_FEATURE_QUOTA_INO);
	bool has_prj=!!(v->feature&F2FS_FEATURE_PRJQUOTA);
	bool any_ino=false;
	for(unsigned i=0;i<F2FS_MAX_QUOTAS;i++)
		if(v->qf_ino[i])any_ino=true;

	if(!has_quota){
		if(any_ino){
			if(log_reject)f2fs_quota_reject(0,0,"qf_ino_without_quota_ino");
			return EUCLEAN;
		}
		if(has_prj){
			if(log_reject)f2fs_quota_reject(F2FS_QUOTA_PRJ,0,"external_prjquota_unsupported");
			return ENOTSUP;
		}
		return 0;
	}
	if(has_prj&&!(v->feature&F2FS_FEATURE_EXTRA_ATTR)){
		if(log_reject)f2fs_quota_reject(F2FS_QUOTA_PRJ,v->qf_ino[F2FS_QUOTA_PRJ],
			"prjquota_without_extra_attr");
		return EUCLEAN;
	}
	if(v->qf_ino[F2FS_QUOTA_PRJ]&&!has_prj){
		if(log_reject)f2fs_quota_reject(F2FS_QUOTA_PRJ,v->qf_ino[F2FS_QUOTA_PRJ],
			"prj_ino_without_prjquota_feature");
		return EUCLEAN;
	}
	if(!any_ino){
		if(log_reject)f2fs_quota_reject(0,0,"quota_ino_feature_without_qf_ino");
		return EUCLEAN;
	}
	for(unsigned i=0;i<F2FS_MAX_QUOTAS;i++){
		uint32_t ino=v->qf_ino[i];
		if(!ino)continue;
		if(ino<=v->root_ino||ino>=v->max_nid){
			if(log_reject)f2fs_quota_reject(i,ino,"qf_ino_out_of_range");
			return EUCLEAN;
		}
		for(unsigned j=0;j<i;j++){
			if(v->qf_ino[j]==ino){
				if(log_reject)f2fs_quota_reject(i,ino,"duplicate_qf_ino");
				return EUCLEAN;
			}
		}
	}
	if(v->cp_flags&F2FS_CP_QUOTA_NEED_FSCK){
		if(log_reject)f2fs_quota_reject(0,0,"cp_quota_need_fsck");
		return EUCLEAN;
	}
	*enabled_out=true;
	return 0;
}

void f2fs_quota_warn_readonly(optical_super*super){
	f2fs_volume*v=f2fs_volume_of(super);
	if(!v)return;
	bool enabled=false;
	int r=f2fs_quota_check_super(super,&enabled,false);
	if(r){
		log_warn("f2fs: quota metadata inconsistent or QUOTA_NEED_FSCK set (errno=%d); "
			"continuing read-only mount",r);
	}
}

static void f2fs_quota_reader_fini(f2fs_quota_reader*rd){
	if(!rd)return;
	f2fs_map_cache_drop(&rd->map);
	f2fs_free(rd->inode.raw,F2FS_BLOCK_SIZE);
	f2fs_free(rd->page_buf,F2FS_BLOCK_SIZE);
	memzero(rd,sizeof(*rd));
}

/* Load and strictly validate a quota inode directly from disk without
 * rejecting on clean_checkpoint or allocating VFS/ACL structures. */
static int f2fs_quota_reader_init(optical_super*super,f2fs_quota_type type,
	uint32_t ino,f2fs_quota_reader*rd){
	f2fs_volume*v=f2fs_volume_of(super);
	uint8_t*raw=NULL,*xattr_node=NULL,*xattrs=NULL;
	size_t xattr_size=0;
	int r;
	memzero(rd,sizeof(*rd));
	rd->super=super;
	if(!(raw=malloc(F2FS_BLOCK_SIZE))||!(rd->page_buf=malloc(F2FS_BLOCK_SIZE))){
		f2fs_free(raw,F2FS_BLOCK_SIZE);
		f2fs_quota_reader_fini(rd);
		return ENOMEM;
	}
	rd->inode.super=super;
	rd->inode.ino=ino;
	rd->inode.raw=raw;

	f2fs_nat_entry nat;
	if((r=f2fs_nat_lookup(super,ino,&nat))){
		f2fs_quota_reject(type,ino,"nat_lookup_failed");
		goto fail;
	}
	if(nat.ino!=ino||!nat.block||nat.block==F2FS_NEW_ADDR||
		nat.block==F2FS_COMPRESS_ADDR){
		f2fs_quota_reject(type,ino,"invalid_nat_entry");
		r=EUCLEAN;
		goto fail;
	}
	if((r=f2fs_node_read(super,ino,raw))){
		if(r!=ENOMEM)r=EUCLEAN;
		f2fs_quota_reject(type,ino,"inode_read_failed");
		goto fail;
	}
	const uint8_t*footer=raw+F2FS_NODE_FOOTER_OFFSET;
	if(optical_le32(footer)!=ino||optical_le32(footer+4U)!=ino||
		(optical_le32(footer+8U)>>3)!=0){
		f2fs_quota_reject(type,ino,"bad_inode_footer");
		r=EUCLEAN;
		goto fail;
	}

	uint16_t mode=optical_le16(raw);
	uint8_t advise=raw[2];
	uint8_t inline_flags=raw[3];
	uint32_t flags=optical_le32(raw+80U);
	uint64_t size=optical_le64(raw+16U);
	uint64_t blocks=optical_le64(raw+24U);
	uint16_t extra_bytes=0;
	uint32_t extra_words=0,xattr_words=0;

	if(!S_ISREG(mode)){
		f2fs_quota_reject(type,ino,"quota_inode_not_regular");
		r=EUCLEAN;
		goto fail;
	}
	if((advise&0x04U)||(flags&F2FS_COMPR_FL)||
		(inline_flags&(F2FS_INLINE_DATA|F2FS_INLINE_DENTRY))){
		f2fs_quota_reject(type,ino,"quota_inode_forbidden_flags");
		r=EUCLEAN;
		goto fail;
	}
	if(inline_flags&F2FS_EXTRA_ATTR){
		if(!(v->feature&F2FS_FEATURE_EXTRA_ATTR)){
			f2fs_quota_reject(type,ino,"extra_attr_without_feature");
			r=EUCLEAN;
			goto fail;
		}
		extra_bytes=optical_le16(raw+F2FS_INODE_ADDR_OFFSET);
		if(extra_bytes<4U||extra_bytes>36U||(extra_bytes&3U)){
			f2fs_quota_reject(type,ino,"bad_extra_isize");
			r=EUCLEAN;
			goto fail;
		}
		extra_words=extra_bytes/4U;
	}
	if((r=f2fs_inode_verify_checksum(super,raw))){
		f2fs_quota_reject(type,ino,"bad_inode_checksum");
		goto fail;
	}
	if(v->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR){
		if(extra_words)xattr_words=optical_le16(raw+362U);
	}else if(inline_flags&F2FS_INLINE_XATTR){
		xattr_words=F2FS_DEFAULT_INLINE_XATTR_ADDRS;
	}
	if(extra_words+xattr_words>=F2FS_DEF_ADDRS_PER_INODE){
		f2fs_quota_reject(type,ino,"bad_inline_xattr_size");
		r=EUCLEAN;
		goto fail;
	}

	/* Quota inodes must never carry an encryption xattr context. */
	uint32_t xattr_nid=optical_le32(raw+76U);
	if(xattr_nid){
		if(!(xattr_node=malloc(F2FS_BLOCK_SIZE))){r=ENOMEM;goto fail;}
		if((r=f2fs_node_read(super,xattr_nid,xattr_node))||
			optical_le32(xattr_node+F2FS_NODE_FOOTER_OFFSET)!=xattr_nid||
			optical_le32(xattr_node+F2FS_NODE_FOOTER_OFFSET+4U)!=ino||
			(optical_le32(xattr_node+F2FS_NODE_FOOTER_OFFSET+8U)>>3)!=F2FS_QUOTA_XATTR_NODE_OFFSET){
			f2fs_quota_reject(type,ino,"bad_xattr_node");
			r=(r==ENOMEM)?ENOMEM:EUCLEAN;
			goto fail;
		}
	}
	if(xattr_words||xattr_node){
		if((r=f2fs_xattr_join(raw,xattr_words,xattr_node,&xattrs,&xattr_size)))goto fail;
		int ctx=f2fs_xattr_context(xattrs,xattr_size);
		if(ctx!=ENODATA){
			f2fs_quota_reject(type,ino,"encrypted_quota_inode");
			r=(ctx==ENOMEM)?ENOMEM:EUCLEAN;
			goto fail;
		}
	}

	if(!blocks||blocks-1U>UINT64_MAX/F2FS_BLOCK_SIZE||blocks>v->block_count){
		f2fs_quota_reject(type,ino,"bad_i_blocks");
		r=EUCLEAN;
		goto fail;
	}
	if(size<2ULL*F2FS_QUOTA_BLKSIZE||size>F2FS_QUOTA_MAX_BYTES){
		f2fs_quota_reject(type,ino,"quota_file_size_out_of_range");
		r=EUCLEAN;
		goto fail;
	}

	rd->inode.mode=mode;
	rd->inode.flags=flags;
	rd->inode.size=size;
	rd->inode.allocated=(blocks-1U)*F2FS_BLOCK_SIZE;
	rd->inode.inline_flags=inline_flags;
	rd->inode.extra_bytes=extra_bytes;
	rd->inode.inline_xattr=xattr_words;
	rd->inode.direct_addrs=F2FS_DEF_ADDRS_PER_INODE-extra_words-xattr_words;
	rd->max_qblks=(uint32_t)(size/F2FS_QUOTA_BLKSIZE);
	f2fs_free(xattr_node,F2FS_BLOCK_SIZE);
	kvfree(xattrs);
	return 0;
fail:
	f2fs_free(xattr_node,F2FS_BLOCK_SIZE);
	kvfree(xattrs);
	f2fs_quota_reader_fini(rd);
	return r;
}

static int f2fs_quota_read_qblk(f2fs_quota_reader*rd,uint32_t qblk,uint8_t*dst){
	if(!rd||!dst||qblk>=rd->max_qblks)return EUCLEAN;
	uint32_t logical=qblk>>2;
	uint32_t sub=(qblk&3U)*F2FS_QUOTA_BLKSIZE;
	if(!rd->page_valid||rd->cached_logical!=logical){
		uint32_t phys=0;
		int r=f2fs_map_block_cached(&rd->inode,&rd->map,logical,&phys);
		if(r)return (r==ENOMEM)?ENOMEM:EUCLEAN;
		if(!phys||phys==F2FS_NEW_ADDR||phys==F2FS_COMPRESS_ADDR)return EUCLEAN;
		if((r=f2fs_valid_block_cached(rd->super,&rd->map,phys)))
			return (r==ENOMEM)?ENOMEM:EUCLEAN;
		if((r=optical_read(rd->super,(uint64_t)phys*F2FS_BLOCK_SIZE,
			rd->page_buf,F2FS_BLOCK_SIZE)))return r;
		rd->cached_logical=logical;
		rd->page_valid=true;
	}
	memcpy(dst,rd->page_buf+sub,F2FS_QUOTA_BLKSIZE);
	return 0;
}

static int f2fs_quota_parse_header(f2fs_quota_reader*rd,f2fs_quota_type type,
	uint8_t*blk0,f2fs_quota_file_info*info){
	int r=f2fs_quota_read_qblk(rd,0,blk0);
	if(r)return r;
	uint32_t magic=optical_le32(blk0+0U);
	uint32_t version=optical_le32(blk0+4U);
	if(magic!=f2fs_quota_magic(type)){
		f2fs_quota_reject(type,rd->inode.ino,"bad_magic");
		return EUCLEAN;
	}
	if(version==F2FS_QUOTA_V2R0_VERSION){
		f2fs_quota_reject(type,rd->inode.ino,"unsupported_v2r0");
		return ENOTSUP;
	}
	if(version!=F2FS_QUOTA_V2R1_VERSION){
		f2fs_quota_reject(type,rd->inode.ino,"bad_version");
		return EUCLEAN;
	}
	uint32_t bgrace=optical_le32(blk0+8U);
	uint32_t igrace=optical_le32(blk0+12U);
	uint32_t dqi_flags=optical_le32(blk0+16U);
	uint32_t dqi_blocks=optical_le32(blk0+20U);
	uint32_t free_blk=optical_le32(blk0+24U);
	uint32_t free_entry=optical_le32(blk0+28U);
	if(dqi_flags&~F2FS_QUOTA_DQF_ALLOWED){
		f2fs_quota_reject(type,rd->inode.ino,"unknown_dqi_flags");
		return EUCLEAN;
	}
	if(dqi_blocks<2U||dqi_blocks>F2FS_QUOTA_MAX_BLOCKS||dqi_blocks>rd->max_qblks){
		f2fs_quota_reject(type,rd->inode.ino,"dqi_blocks_out_of_range");
		return EUCLEAN;
	}
	uint64_t need_f2fs_blks=((uint64_t)dqi_blocks+3ULL)/4ULL;
	if(rd->inode.allocated/F2FS_BLOCK_SIZE<need_f2fs_blks){
		f2fs_quota_reject(type,rd->inode.ino,"i_blocks_lt_dqi_blocks");
		return EUCLEAN;
	}
	if((free_blk&&(free_blk<2U||free_blk>=dqi_blocks))||
		(free_entry&&(free_entry<2U||free_entry>=dqi_blocks))){
		f2fs_quota_reject(type,rd->inode.ino,"freelist_head_out_of_range");
		return EUCLEAN;
	}
	info->present=true;
	info->verified=false;
	info->ino=rd->inode.ino;
	info->dqi_bgrace=bgrace;
	info->dqi_igrace=igrace;
	info->dqi_flags=dqi_flags;
	info->dqi_blocks=dqi_blocks;
	info->dqi_free_blk=free_blk;
	info->dqi_free_entry=free_entry;
	info->entry_count=0;
	return 0;
}

static int f2fs_quota_acct_push(f2fs_quota_acct_table*tbl,const f2fs_quota_entry*e){
	if(tbl->count>=F2FS_QUOTA_MAX_ENTRIES)return EFBIG;
	if(tbl->count&&tbl->recs[tbl->count-1U].id>=e->id)return EUCLEAN;
	if(tbl->count==tbl->cap){
		size_t next_cap=tbl->cap?tbl->cap*2U:16U;
		if(next_cap>F2FS_QUOTA_MAX_ENTRIES)next_cap=F2FS_QUOTA_MAX_ENTRIES;
		if(next_cap>SIZE_MAX/sizeof(*tbl->recs))return ENOMEM;
		f2fs_quota_acct_rec*grown=realloc(tbl->recs,next_cap*sizeof(*tbl->recs));
		if(!grown)return ENOMEM;
		tbl->recs=grown;
		tbl->cap=next_cap;
	}
	tbl->recs[tbl->count++]=(f2fs_quota_acct_rec){
		.id=e->id,
		.expected_inodes=e->curinodes,
		.expected_space=e->curspace,
	};
	return 0;
}

static int f2fs_quota_validate_data_blk(const uint8_t*buf,uint32_t dqi_blocks,
	uint8_t*entries_out){
	uint32_t next_free=optical_le32(buf+0U);
	uint32_t prev_free=optical_le32(buf+4U);
	uint16_t declared=optical_le16(buf+8U);
	if((next_free&&(next_free<2U||next_free>=dqi_blocks))||
		(prev_free&&(prev_free<2U||prev_free>=dqi_blocks)))return EUCLEAN;
	if(!declared||declared>F2FS_QUOTA_ENTRIES_PER_BLK)return EUCLEAN;
	if(!f2fs_quota_zero_range(buf+10U,6U))return EUCLEAN;

	uint32_t seen_ids[F2FS_QUOTA_ENTRIES_PER_BLK];
	unsigned active=0;
	for(unsigned s=0;s<F2FS_QUOTA_ENTRIES_PER_BLK;s++){
		const uint8_t*rec=buf+F2FS_QUOTA_DB_HEADER+(size_t)s*F2FS_QUOTA_ENTRY_SIZE;
		if(f2fs_quota_entry_unused(rec))continue;
		if(optical_le32(rec+4U)!=0)return EUCLEAN; /* dqb_pad must be zero */
		uint32_t id=optical_le32(rec+0U);
		for(unsigned k=0;k<active;k++)
			if(seen_ids[k]==id)return EUCLEAN;
		seen_ids[active++]=id;
	}
	if(active!=declared)return EUCLEAN;
	*entries_out=(uint8_t)declared;
	return 0;
}

static bool f2fs_quota_find_in_data_blk(const uint8_t*buf,uint32_t target_id,
	f2fs_quota_entry*out){
	for(unsigned s=0;s<F2FS_QUOTA_ENTRIES_PER_BLK;s++){
		const uint8_t*rec=buf+F2FS_QUOTA_DB_HEADER+(size_t)s*F2FS_QUOTA_ENTRY_SIZE;
		if(f2fs_quota_entry_unused(rec))continue;
		if(optical_le32(rec+0U)==target_id){
			if(out)f2fs_quota_decode_entry(rec,out);
			return true;
		}
	}
	return false;
}

/* Tier A structural verification of one quota file.
 * Optionally populates acct_out with entries in ascending ID order for Tier B. */
static int f2fs_quota_verify_file_internal(optical_super*super,f2fs_quota_type type,
	f2fs_quota_file_info*info_out,f2fs_quota_acct_table*acct_out){
	f2fs_volume*v=f2fs_volume_of(super);
	f2fs_quota_reader rd={0};
	f2fs_quota_file_info info={0};
	uint8_t*level_bufs=NULL,*data_buf=NULL;
	uint8_t*role=NULL,*ref_count=NULL,*declared_entries=NULL;
	bool enabled=false;
	int r;

	if(!super||!v||(unsigned)type>=F2FS_MAX_QUOTAS)return EINVAL;
	if((r=f2fs_quota_check_super(super,&enabled,true)))return r;
	if(!enabled||!v->qf_ino[type]){
		if(info_out)memzero(info_out,sizeof(*info_out));
		return 0;
	}
	uint32_t ino=v->qf_ino[type];
	if((r=f2fs_quota_reader_init(super,type,ino,&rd)))return r;

	level_bufs=malloc((size_t)F2FS_QUOTA_TREEDEPTH*F2FS_QUOTA_BLKSIZE);
	data_buf=malloc(F2FS_QUOTA_BLKSIZE);
	if(!level_bufs||!data_buf){r=ENOMEM;goto out;}

	if((r=f2fs_quota_parse_header(&rd,type,data_buf,&info)))goto out;
	uint32_t dqi_blocks=info.dqi_blocks;

	role=zalloc(dqi_blocks);
	ref_count=zalloc(dqi_blocks);
	declared_entries=zalloc(dqi_blocks);
	if(!role||!ref_count||!declared_entries){r=ENOMEM;goto out;}

	role[0]=F2FS_QBLK_HEADER;
	role[F2FS_QUOTA_TREEOFF]=F2FS_QBLK_INTERNAL;

	/* Iterative DFS over the 4-level radix tree (depths 0..3). */
	uint32_t cur_idx[F2FS_QUOTA_TREEDEPTH]={0};
	uint32_t path_byte[F2FS_QUOTA_TREEDEPTH]={0};
	if((r=f2fs_quota_read_qblk(&rd,F2FS_QUOTA_TREEOFF,level_bufs)))goto out;

	unsigned depth=0;
	uint64_t total_entries=0;
	for(;;){
		if(cur_idx[depth]>=F2FS_QUOTA_PTRS_PER_BLK){
			if(depth==0)break;
			depth--;
			continue;
		}
		uint32_t slot=cur_idx[depth]++;
		const uint8_t*lvl=level_bufs+(size_t)depth*F2FS_QUOTA_BLKSIZE;
		uint32_t child=optical_le32(lvl+(size_t)slot*sizeof(uint32_t));
		if(!child)continue;
		if(child<2U||child>=dqi_blocks){
			f2fs_quota_reject(type,ino,"tree_child_out_of_range");
			r=EUCLEAN;
			goto out;
		}
		path_byte[depth]=slot;
		if(depth<F2FS_QUOTA_TREEDEPTH-1U){
			/* Internal tree nodes must form a strict tree: no cycles, no sharing. */
			if(role[child]!=F2FS_QBLK_UNSEEN){
				f2fs_quota_reject(type,ino,"tree_cycle_or_shared_internal");
				r=EUCLEAN;
				goto out;
			}
			role[child]=F2FS_QBLK_INTERNAL;
			depth++;
			cur_idx[depth]=0;
			if((r=f2fs_quota_read_qblk(&rd,child,
				level_bufs+(size_t)depth*F2FS_QUOTA_BLKSIZE)))goto out;
		}else{
			/* Leaf data block: up to 14 distinct paths may share one data block. */
			uint8_t cur_role=role[child]&F2FS_QBLK_ROLE_MASK;
			if(cur_role!=F2FS_QBLK_UNSEEN&&cur_role!=F2FS_QBLK_DATA){
				f2fs_quota_reject(type,ino,"data_block_role_conflict");
				r=EUCLEAN;
				goto out;
			}
			if((r=f2fs_quota_read_qblk(&rd,child,data_buf)))goto out;
			if(cur_role==F2FS_QBLK_UNSEEN){
				uint8_t decl=0;
				if((r=f2fs_quota_validate_data_blk(data_buf,dqi_blocks,&decl))){
					f2fs_quota_reject(type,ino,"corrupt_data_block");
					goto out;
				}
				role[child]=F2FS_QBLK_DATA;
				declared_entries[child]=decl;
			}
			if(ref_count[child]>=F2FS_QUOTA_ENTRIES_PER_BLK){
				f2fs_quota_reject(type,ino,"data_block_ref_overflow");
				r=EUCLEAN;
				goto out;
			}
			ref_count[child]++;

			uint32_t path_id=(path_byte[0]<<24)|(path_byte[1]<<16)|
				(path_byte[2]<<8)|path_byte[3];
			f2fs_quota_entry entry;
			if(!f2fs_quota_find_in_data_blk(data_buf,path_id,&entry)){
				f2fs_quota_reject(type,ino,"path_id_missing_in_data_block");
				r=EUCLEAN;
				goto out;
			}
			if(total_entries>=UINT32_MAX){
				f2fs_quota_reject(type,ino,"entry_count_overflow");
				r=EUCLEAN;
				goto out;
			}
			total_entries++;
			if(acct_out&&(r=f2fs_quota_acct_push(acct_out,&entry))){
				f2fs_quota_reject(type,ino,"acct_table_overflow");
				goto out;
			}
		}
	}

	/* Verify every DATA block's reference count matches its dqdh_entries. */
	for(uint32_t b=2U;b<dqi_blocks;b++){
		if((role[b]&F2FS_QBLK_ROLE_MASK)==F2FS_QBLK_DATA&&
			ref_count[b]!=declared_entries[b]){
			f2fs_quota_reject(type,ino,"data_block_refcount_mismatch");
			r=EUCLEAN;
			goto out;
		}
	}

	/* Verify doubly-linked dqi_free_blk list: must be disjoint UNSEEN empty blocks. */
	uint32_t cur=info.dqi_free_blk,prev=0,steps=0;
	while(cur){
		if(cur<2U||cur>=dqi_blocks||steps>=dqi_blocks){
			f2fs_quota_reject(type,ino,"free_blk_out_of_range_or_cycle");
			r=EUCLEAN;
			goto out;
		}
		if(role[cur]!=F2FS_QBLK_UNSEEN){
			f2fs_quota_reject(type,ino,"free_blk_overlap_or_cycle");
			r=EUCLEAN;
			goto out;
		}
		role[cur]=F2FS_QBLK_FREE;
		if((r=f2fs_quota_read_qblk(&rd,cur,data_buf)))goto out;
		uint32_t next_free=optical_le32(data_buf+0U);
		uint32_t prev_free=optical_le32(data_buf+4U);
		uint16_t entries=optical_le16(data_buf+8U);
		/* Linux put_free_dqblk() only rewrites the header; stale entry bytes
		 * past offset 16 are legal and must not be rejected. */
		if(prev_free!=prev||entries!=0||!f2fs_quota_zero_range(data_buf+10U,6U)){
			f2fs_quota_reject(type,ino,"free_blk_corrupt");
			r=EUCLEAN;
			goto out;
		}
		if(next_free&&(next_free<2U||next_free>=dqi_blocks)){
			f2fs_quota_reject(type,ino,"free_blk_next_out_of_range");
			r=EUCLEAN;
			goto out;
		}
		prev=cur;
		cur=next_free;
		steps++;
	}

	/* Verify doubly-linked dqi_free_entry list: partially-filled DATA blocks only. */
	cur=info.dqi_free_entry;
	prev=0;
	steps=0;
	while(cur){
		if(cur<2U||cur>=dqi_blocks||steps>=dqi_blocks){
			f2fs_quota_reject(type,ino,"free_entry_out_of_range_or_cycle");
			r=EUCLEAN;
			goto out;
		}
		if((role[cur]&F2FS_QBLK_ROLE_MASK)!=F2FS_QBLK_DATA||
			(role[cur]&F2FS_QBLK_FREE_ENTRY_SEEN)){
			f2fs_quota_reject(type,ino,"free_entry_invalid_or_cycle");
			r=EUCLEAN;
			goto out;
		}
		if(!declared_entries[cur]||declared_entries[cur]>=F2FS_QUOTA_ENTRIES_PER_BLK){
			f2fs_quota_reject(type,ino,"free_entry_full_or_empty_block");
			r=EUCLEAN;
			goto out;
		}
		role[cur]|=F2FS_QBLK_FREE_ENTRY_SEEN;
		if((r=f2fs_quota_read_qblk(&rd,cur,data_buf)))goto out;
		uint32_t next_free=optical_le32(data_buf+0U);
		uint32_t prev_free=optical_le32(data_buf+4U);
		if(prev_free!=prev){
			f2fs_quota_reject(type,ino,"free_entry_bad_backlink");
			r=EUCLEAN;
			goto out;
		}
		if(next_free&&(next_free<2U||next_free>=dqi_blocks)){
			f2fs_quota_reject(type,ino,"free_entry_next_out_of_range");
			r=EUCLEAN;
			goto out;
		}
		prev=cur;
		cur=next_free;
		steps++;
	}

	/* Verify no unreachable blocks and no dangling free-list links on unlinked DATA blocks. */
	for(uint32_t b=2U;b<dqi_blocks;b++){
		uint8_t rkind=role[b]&F2FS_QBLK_ROLE_MASK;
		if(rkind==F2FS_QBLK_UNSEEN){
			f2fs_quota_reject(type,ino,"unreachable_quota_block");
			r=EUCLEAN;
			goto out;
		}
		if(rkind==F2FS_QBLK_DATA&&!(role[b]&F2FS_QBLK_FREE_ENTRY_SEEN)){
			if((r=f2fs_quota_read_qblk(&rd,b,data_buf)))goto out;
			if(optical_le32(data_buf+0U)||optical_le32(data_buf+4U)){
				f2fs_quota_reject(type,ino,"dangling_data_freelist_link");
				r=EUCLEAN;
				goto out;
			}
		}
	}

	info.entry_count=(uint32_t)total_entries;
	info.verified=true;
	if(acct_out)acct_out->active=true;
	if(info_out)*info_out=info;
	r=0;
out:
	free(declared_entries);
	free(ref_count);
	free(role);
	f2fs_free(data_buf,F2FS_QUOTA_BLKSIZE);
	f2fs_free(level_bufs,(size_t)F2FS_QUOTA_TREEDEPTH*F2FS_QUOTA_BLKSIZE);
	f2fs_quota_reader_fini(&rd);
	return r;
}

int f2fs_quota_verify_file(optical_super*super,f2fs_quota_type type,
	f2fs_quota_file_info*out){
	f2fs_volume*v=f2fs_volume_of(super);
	int r;
	if(!super||!v||(unsigned)type>=F2FS_MAX_QUOTAS)return EINVAL;
	if((r=mutex_lock(&v->write_lock)))return r;
	r=v->write_poisoned?EUCLEAN:f2fs_quota_verify_file_internal(super,type,out,NULL);
	mutex_unlock(&v->write_lock);
	return r;
}

int f2fs_quota_verify_volume(optical_super*super,f2fs_quota_state*out){
	f2fs_volume*v=f2fs_volume_of(super);
	f2fs_quota_state state={0};
	bool enabled=false;
	int r;
	if(!super||!v)return EINVAL;
	if((r=mutex_lock(&v->write_lock)))return r;
	if(v->write_poisoned){r=EUCLEAN;goto out;}
	if((r=f2fs_quota_check_super(super,&enabled,true)))goto out;
	state.enabled=enabled;
	if(enabled){
		for(unsigned t=0;t<F2FS_MAX_QUOTAS;t++){
			if((r=f2fs_quota_verify_file_internal(super,(f2fs_quota_type)t,
				&state.files[t],NULL)))goto out;
		}
	}
	state.verified=true;
	if(out)*out=state;
	r=0;
out:
	mutex_unlock(&v->write_lock);
	return r;
}

int f2fs_quota_lookup(optical_super*super,f2fs_quota_type type,
	uint32_t id,f2fs_quota_entry*out){
	f2fs_volume*v=f2fs_volume_of(super);
	f2fs_quota_reader rd={0};
	f2fs_quota_file_info info={0};
	uint8_t*buf=NULL;
	bool enabled=false;
	int r;
	if(!super||!v||!out||(unsigned)type>=F2FS_MAX_QUOTAS)return EINVAL;
	memzero(out,sizeof(*out));
	if((r=mutex_lock(&v->write_lock)))return r;
	if(v->write_poisoned){r=EUCLEAN;goto unlock;}
	if((r=f2fs_quota_check_super(super,&enabled,true)))goto unlock;
	if(!enabled||!v->qf_ino[type]){r=ENOENT;goto unlock;}

	if((r=f2fs_quota_reader_init(super,type,v->qf_ino[type],&rd)))goto unlock;
	if(!(buf=malloc(F2FS_QUOTA_BLKSIZE))){r=ENOMEM;goto out;}
	if((r=f2fs_quota_parse_header(&rd,type,buf,&info)))goto out;

	uint32_t blk=F2FS_QUOTA_TREEOFF;
	for(unsigned depth=0;depth<F2FS_QUOTA_TREEDEPTH;depth++){
		if((r=f2fs_quota_read_qblk(&rd,blk,buf)))goto out;
		uint32_t slot=(id>>((F2FS_QUOTA_TREEDEPTH-1U-depth)*8U))&0xffU;
		uint32_t next=optical_le32(buf+(size_t)slot*sizeof(uint32_t));
		if(!next){r=ENOENT;goto out;}
		if(next<2U||next>=info.dqi_blocks||next==blk){r=EUCLEAN;goto out;}
		blk=next;
	}
	if((r=f2fs_quota_read_qblk(&rd,blk,buf)))goto out;
	uint8_t decl=0;
	if((r=f2fs_quota_validate_data_blk(buf,info.dqi_blocks,&decl)))goto out;
	if(!f2fs_quota_find_in_data_blk(buf,id,out)){r=EUCLEAN;goto out;}
	r=0;
out:
	f2fs_free(buf,F2FS_QUOTA_BLKSIZE);
	f2fs_quota_reader_fini(&rd);
unlock:
	mutex_unlock(&v->write_lock);
	return r;
}

static f2fs_quota_acct_rec*f2fs_quota_acct_find(f2fs_quota_acct_table*tbl,uint32_t id){
	size_t lo=0,hi=tbl->count;
	while(lo<hi){
		size_t mid=lo+(hi-lo)/2U;
		uint32_t cur=tbl->recs[mid].id;
		if(cur==id)return &tbl->recs[mid];
		if(cur<id)lo=mid+1U;
		else hi=mid;
	}
	return NULL;
}

static int f2fs_quota_acct_add(f2fs_quota_acct_table*tbl,uint32_t id,uint64_t space){
	if(!tbl->active)return 0;
	f2fs_quota_acct_rec*rec=f2fs_quota_acct_find(tbl,id);
	if(!rec)return EUCLEAN;
	if(rec->actual_inodes==UINT64_MAX||space>UINT64_MAX-rec->actual_space)
		return EOVERFLOW;
	rec->actual_inodes++;
	rec->actual_space+=space;
	return 0;
}

static bool f2fs_is_quota_ino(const f2fs_volume*v,uint32_t nid){
	for(unsigned i=0;i<F2FS_MAX_QUOTAS;i++)
		if(v->qf_ino[i]&&v->qf_ino[i]==nid)return true;
	return false;
}

/* Tier B accounting cross-check: verify all active quota files structurally
 * (Tier A) and cross-check curinodes/curspace against every live NAT inode.
 *
 * NOTE: Holds volume->write_lock for the entire full-volume NAT/inode scan.
 * Intended only for offline, exclusive pre-RW, or selftest verification; must
 * never be called on normal mount paths. */
int f2fs_quota_verify_accounting(optical_super*super){
	f2fs_volume*v=f2fs_volume_of(super);
	f2fs_quota_acct_table tables[F2FS_MAX_QUOTAS]={{0}};
	f2fs_map_cache sit_cache={0};
	uint8_t*nat_buf=NULL,*node_buf=NULL;
	bool enabled=false;
	int r;

	if(!super||!v)return EINVAL;
	if((r=mutex_lock(&v->write_lock)))return r;
	if(v->write_poisoned){r=EUCLEAN;goto out;}
	if((r=f2fs_quota_check_super(super,&enabled,true)))goto out;
	if(!enabled){r=0;goto out;}

	for(unsigned t=0;t<F2FS_MAX_QUOTAS;t++){
		if((r=f2fs_quota_verify_file_internal(super,(f2fs_quota_type)t,
			NULL,&tables[t])))goto out;
	}

	nat_buf=malloc(F2FS_BLOCK_SIZE);
	node_buf=malloc(F2FS_BLOCK_SIZE);
	if(!nat_buf||!node_buf){r=ENOMEM;goto out;}

	uint64_t nat_end=(uint64_t)v->nat_blkaddr+
		(uint64_t)v->segment_count_nat*F2FS_BLOCKS_PER_SEG;
	for(uint32_t idx=0;idx<v->nat_blocks;idx++){
		uint64_t address=(uint64_t)v->nat_blkaddr+((uint64_t)idx<<1)-
			(idx&(F2FS_BLOCKS_PER_SEG-1U));
		if(v->nat_bitmap&&idx/8U<v->nat_bitmap_size&&
			f2fs_test_bit(idx,v->nat_bitmap))address+=F2FS_BLOCKS_PER_SEG;
		if(address<v->nat_blkaddr||address>=nat_end){r=EUCLEAN;goto out;}
		if((r=optical_read(super,address*F2FS_BLOCK_SIZE,nat_buf,F2FS_BLOCK_SIZE)))
			goto out;
		for(uint32_t j=0;j<F2FS_NAT_ENTRY_PER_BLOCK;j++){
			uint64_t nid64=(uint64_t)idx*F2FS_NAT_ENTRY_PER_BLOCK+j;
			if(nid64>=v->max_nid)break;
			uint32_t nid=(uint32_t)nid64;
			const uint8_t*p=nat_buf+(size_t)j*F2FS_NAT_ENTRY_SIZE;
			f2fs_nat_entry e={
				.version=p[0],
				.ino=optical_le32(p+1U),
				.block=optical_le32(p+5U),
			};
			bool from_journal=false;
			for(size_t k=0;k<v->nat_journal_count;k++){
				if(v->nat_journal[k].nid==nid){
					if(from_journal){r=EUCLEAN;goto out;}
					e=v->nat_journal[k].entry;
					from_journal=true;
				}
			}
			if(nid<v->root_ino||!e.block||e.ino!=nid||f2fs_is_quota_ino(v,nid))
				continue;
			if(e.block==F2FS_NEW_ADDR||e.block==F2FS_COMPRESS_ADDR){
				r=EUCLEAN;
				goto out;
			}
			if((r=f2fs_valid_block_cached(super,&sit_cache,e.block))){
				r=(r==ENOMEM)?ENOMEM:EUCLEAN;
				goto out;
			}
			if((r=optical_read(super,(uint64_t)e.block*F2FS_BLOCK_SIZE,
				node_buf,F2FS_BLOCK_SIZE)))goto out;
			const uint8_t*footer=node_buf+F2FS_NODE_FOOTER_OFFSET;
			if(optical_le32(footer)!=nid||optical_le32(footer+4U)!=nid||
				(optical_le32(footer+8U)>>3)!=0){
				r=EUCLEAN;
				goto out;
			}
			if((r=f2fs_inode_verify_checksum(super,node_buf)))goto out;
			uint64_t i_blocks=optical_le64(node_buf+24U);
			if(!i_blocks||i_blocks-1U>UINT64_MAX/F2FS_BLOCK_SIZE||
				i_blocks>v->block_count){
				r=EUCLEAN;
				goto out;
			}
			uint64_t space=(i_blocks-1U)*F2FS_BLOCK_SIZE;
			uint32_t uid=optical_le32(node_buf+4U);
			uint32_t gid=optical_le32(node_buf+8U);
			uint32_t projid=0;
			if((v->feature&F2FS_FEATURE_PRJQUOTA)&&(node_buf[3]&F2FS_EXTRA_ATTR)){
				uint16_t extra_bytes=optical_le16(node_buf+F2FS_INODE_ADDR_OFFSET);
				if(extra_bytes<4U||extra_bytes>36U||(extra_bytes&3U)){
					r=EUCLEAN;
					goto out;
				}
				if(extra_bytes>=8U)projid=optical_le32(node_buf+364U);
			}
			if((r=f2fs_quota_acct_add(&tables[F2FS_QUOTA_USR],uid,space))||
			   (r=f2fs_quota_acct_add(&tables[F2FS_QUOTA_GRP],gid,space))||
			   (r=f2fs_quota_acct_add(&tables[F2FS_QUOTA_PRJ],projid,space))){
				f2fs_quota_reject(0,nid,"accounting_missing_id_or_overflow");
				goto out;
			}
		}
	}

	for(unsigned t=0;t<F2FS_MAX_QUOTAS;t++){
		if(!tables[t].active)continue;
		for(size_t i=0;i<tables[t].count;i++){
			const f2fs_quota_acct_rec*rec=&tables[t].recs[i];
			if(rec->actual_inodes!=rec->expected_inodes||
				rec->actual_space!=rec->expected_space){
				f2fs_quota_reject(t,v->qf_ino[t],"accounting_drift");
				r=EUCLEAN;
				goto out;
			}
		}
	}
	r=0;
out:
	f2fs_map_cache_drop(&sit_cache);
	f2fs_free(node_buf,F2FS_BLOCK_SIZE);
	f2fs_free(nat_buf,F2FS_BLOCK_SIZE);
	for(unsigned t=0;t<F2FS_MAX_QUOTAS;t++)free(tables[t].recs);
	mutex_unlock(&v->write_lock);
	return r;
}
