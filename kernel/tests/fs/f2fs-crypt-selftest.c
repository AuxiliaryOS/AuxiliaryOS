/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Self-contained F2FS encrypted file selftest:
 *  - tail-zeroing on sparse writes and shrink/extend truncates (software and
 *    hardware-wrapped inline crypto)
 *  - f2fs_prepare_contents() error cleanup (no fscrypt_lock deadlock)
 *  - negative EIO injection at every write, flush, and tail-read point
 *  - concurrent f2fs_fscrypt_key_remove() vs active encrypted transactions
 *  - names of a casefolded directory, on the same disk
 */

#include "../../fs/f2fs/writer-private.h"
#include <kernel/core/log.h>
#include <kernel/core/spinlock.h>
#include <kernel/crypt/crypto.h>
#include <kernel/fs/dentry.h>
#include <kernel/fs/f2fs-namespace.h>
#include <kernel/storage/block.h>
#include <kernel/task/task-api.h>
#include <kernel/tests/selftest.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define F2FS_CT_CP_BLK 512U
#define F2FS_CT_SIT_BLK 1536U
#define F2FS_CT_NAT_BLK 2560U
#define F2FS_CT_SSA_BLK 3584U
#define F2FS_CT_MAIN_BLK 4096U
#define F2FS_CT_MAIN_SEGS 6U
#define F2FS_CT_BLOCKS 7168U
#define F2FS_CT_NODE_SEG 3U
#define F2FS_CT_NODE_BASE (F2FS_CT_MAIN_BLK+F2FS_CT_NODE_SEG*F2FS_BLOCKS_PER_SEG)
#define F2FS_CT_MAX_PAGES 512U
#define F2FS_CT_SLOTS 4U

typedef struct f2fs_ct_page{
	uint32_t block;
	uint8_t data[F2FS_BLOCK_SIZE];
}f2fs_ct_page;

typedef struct f2fs_ct_slot{
	bool used;
	uint8_t raw_key[64];
}f2fs_ct_slot;

typedef enum ct_io_kind{
	CT_IO_NONE=0,
	CT_IO_DATA_WRITE,
	CT_IO_DATA_FLUSH,
	CT_IO_NODE_WRITE,
	CT_IO_SIT_WRITE,
	CT_IO_NAT_WRITE,
	CT_IO_SSA_WRITE,
	CT_IO_CP_HEADER_WRITE,
	CT_IO_CP_SUMMARY_WRITE,
	CT_IO_PRE_FOOTER_FLUSH,
	CT_IO_CP_FOOTER_WRITE,
	CT_IO_POST_FOOTER_FLUSH,
	CT_IO_OTHER_WRITE,
	CT_IO_KIND_COUNT,
}ct_io_kind;

typedef struct f2fs_ct_disk{
	gendisk disk;
	request_queue queue;
	blk_crypto_profile profile;
	spinlock lock;
	f2fs_ct_slot slots[F2FS_CT_SLOTS];
	uint8_t super[2][F2FS_BLOCK_SIZE];
	uint8_t cp[2][F2FS_BLOCK_SIZE];
	uint8_t summaries[F2FS_LOG_COUNT][F2FS_BLOCK_SIZE];
	uint8_t sit[F2FS_BLOCK_SIZE];
	uint8_t nat[F2FS_BLOCK_SIZE];
	uint8_t zero[F2FS_BLOCK_SIZE];
	uint8_t root[F2FS_BLOCK_SIZE];
	uint8_t enc_inode[F2FS_BLOCK_SIZE];
	uint8_t bad_inode[F2FS_BLOCK_SIZE];
	f2fs_ct_page*pages;
	unsigned page_count,page_cap;
	unsigned reads,writes,flushes;
	unsigned hw_reads,hw_writes;
	unsigned kind_seen[CT_IO_KIND_COUNT];
	ct_io_kind fail_kind;
	unsigned fail_kind_occ;
	bool fail_triggered;
	bool cp_header_written;
	bool cp_footer_written;
	uint32_t cp_pack_total;
	uint32_t fail_read_block;
}f2fs_ct_disk;

typedef struct f2fs_ct_snapshot{
	unsigned page_count;
	f2fs_ct_page*pages;
}f2fs_ct_snapshot;

static const uint8_t ct_uuid[16]={
	0x41,0x52,0x63,0x74,0x85,0x96,0xa7,0xb8,
	0xc9,0xda,0xeb,0xfc,0x10,0x21,0x32,0x43,
};

static const uint8_t ct_nonce[FSCRYPT_FILE_NONCE_SIZE]={
	0x19,0x28,0x37,0x46,0x55,0x64,0x73,0x82,
	0x91,0xa0,0xb9,0xc8,0xd7,0xe6,0xf5,0x04,
};

static void ct_le16(void*p,uint16_t v){
	uint8_t*b=p;
	b[0]=(uint8_t)v;
	b[1]=(uint8_t)(v>>8);
}

static void ct_le32(void*p,uint32_t v){
	uint8_t*b=p;
	for(unsigned i=0;i<4U;i++)b[i]=(uint8_t)(v>>(i*8U));
}

static void ct_le64(void*p,uint64_t v){
	ct_le32(p,(uint32_t)v);
	ct_le32((uint8_t*)p+4U,(uint32_t)(v>>32));
}

static int ct_keyslot_program(blk_crypto_profile*profile,const blk_crypto_key*key,unsigned slot){
	f2fs_ct_disk*g=profile?profile->private:NULL;
	if(!g||!key||slot>=F2FS_CT_SLOTS)return EINVAL;
	if(key->crypto_cfg.key_type!=BLK_CRYPTO_KEY_TYPE_HW_WRAPPED||
		key->crypto_cfg.crypto_mode!=BLK_ENCRYPTION_MODE_AES_256_XTS||
		key->crypto_cfg.data_unit_size!=F2FS_BLOCK_SIZE||
		key->crypto_cfg.dun_bytes!=8U)return ENOTSUP;
	/* Derive a deterministic 64-byte AES-XTS key with distinct halves to emulate ICE. */
	for(unsigned i=0;i<32U;i++){
		uint8_t src=key->bytes[i%key->size];
		g->slots[slot].raw_key[i]=(uint8_t)(src^(0x5aU+i));
		g->slots[slot].raw_key[32U+i]=(uint8_t)(src^(0xa5U+i*3U));
	}
	g->slots[slot].used=true;
	return 0;
}

static int ct_keyslot_evict(blk_crypto_profile*profile,const blk_crypto_key*key,unsigned slot){
	f2fs_ct_disk*g=profile?profile->private:NULL;
	(void)key;
	if(!g||slot>=F2FS_CT_SLOTS)return EINVAL;
	crypto_memzero(g->slots[slot].raw_key,sizeof(g->slots[slot].raw_key));
	g->slots[slot].used=false;
	return 0;
}

static int ct_hw_crypt_unit(const f2fs_ct_slot*slot,const bio_crypt_ctx*ctx,
	uint8_t*buf,bool encrypt){
	uint8_t iv[16];
	if(!slot||!slot->used||!ctx)return EINVAL;
	for(unsigned i=0;i<sizeof(iv);i++)iv[i]=(uint8_t)(ctx->bc_dun[i/8U]>>(8U*(i%8U)));
	crypto_request req={
		.algorithm=CRYPTO_ALGORITHM_AES_XTS,
		.encrypt=encrypt,
		.key=slot->raw_key,
		.key_length=sizeof(slot->raw_key),
		.iv=iv,
		.iv_length=sizeof(iv),
		.src=buf,
		.dst=buf,
		.length=F2FS_BLOCK_SIZE,
	};
	return crypto_submit_provider("software-aes",&req);
}

static const uint8_t*ct_base_block(const f2fs_ct_disk*g,uint64_t block){
	if(block<2U)return g->super[block];
	if(block==F2FS_CT_CP_BLK||block==F2FS_CT_CP_BLK+7U)return g->cp[0];
	if(block==F2FS_CT_CP_BLK+512U||block==F2FS_CT_CP_BLK+512U+7U)return g->cp[1];
	if(block>=F2FS_CT_CP_BLK+1U&&block<=F2FS_CT_CP_BLK+6U)
		return g->summaries[block-F2FS_CT_CP_BLK-1U];
	if(block>=F2FS_CT_CP_BLK+512U+1U&&block<=F2FS_CT_CP_BLK+512U+6U)
		return g->summaries[block-F2FS_CT_CP_BLK-512U-1U];
	if(block==F2FS_CT_SIT_BLK)return g->sit;
	if(block==F2FS_CT_NAT_BLK)return g->nat;
	if(block==F2FS_CT_NODE_BASE)return g->root;
	if(block==F2FS_CT_NODE_BASE+1U)return g->enc_inode;
	if(block==F2FS_CT_NODE_BASE+2U)return g->bad_inode;
	return g->zero;
}

static f2fs_ct_page*ct_page_find_locked(f2fs_ct_disk*g,uint64_t block){
	for(unsigned i=0;i<g->page_count;i++)
		if(g->pages[i].block==block)return &g->pages[i];
	return NULL;
}

static ct_io_kind ct_classify_write_locked(f2fs_ct_disk*g,uint64_t block,const bio*b,
	uint32_t*cp_total_out){
	if(cp_total_out)*cp_total_out=0;
	if(block>=F2FS_CT_MAIN_BLK&&block<F2FS_CT_NODE_BASE)return CT_IO_DATA_WRITE;
	if(block>=F2FS_CT_NODE_BASE&&block<F2FS_CT_BLOCKS)return CT_IO_NODE_WRITE;
	if(block>=F2FS_CT_SIT_BLK&&block<F2FS_CT_NAT_BLK)return CT_IO_SIT_WRITE;
	if(block>=F2FS_CT_NAT_BLK&&block<F2FS_CT_SSA_BLK)return CT_IO_NAT_WRITE;
	if(block>=F2FS_CT_SSA_BLK&&block<F2FS_CT_MAIN_BLK)return CT_IO_SSA_WRITE;
	if(block>=F2FS_CT_CP_BLK&&block<F2FS_CT_SIT_BLK){
		uint32_t cp_off=(uint32_t)((block-F2FS_CT_CP_BLK)%F2FS_BLOCKS_PER_SEG);
		if(cp_off==0){
			if(cp_total_out&&b->vec_count>0&&b->vecs[0].data&&b->vecs[0].len>=140U)
				*cp_total_out=optical_le32((const uint8_t*)b->vecs[0].data+136U);
			return CT_IO_CP_HEADER_WRITE;
		}
		if(g->cp_pack_total>=2U&&cp_off==g->cp_pack_total-1U)
			return CT_IO_CP_FOOTER_WRITE;
		return CT_IO_CP_SUMMARY_WRITE;
	}
	return CT_IO_OTHER_WRITE;
}

static void ct_reset_fault_state(f2fs_ct_disk*g){
	spinlock_lock(&g->lock);
	memset(g->kind_seen,0,sizeof(g->kind_seen));
	g->fail_kind=CT_IO_NONE;
	g->fail_kind_occ=0;
	g->fail_triggered=false;
	g->cp_header_written=false;
	g->cp_footer_written=false;
	g->cp_pack_total=0;
	g->fail_read_block=0;
	spinlock_unlock(&g->lock);
}

static int ct_submit(gendisk*disk,bio*b){
	f2fs_ct_disk*g=disk?disk->private:NULL;
	uint8_t*scratch=NULL;
	int r=0;
	if(!g||!b)return EINVAL;
	if(b->op==BIO_WRITE){
		uint64_t offset=b->sector*512U;
		uint64_t first_block=offset/F2FS_BLOCK_SIZE;
		bio_crypt_ctx ctx={0};
		bool hw=b->crypt_ctx!=NULL;
		unsigned slot_idx=0;
		if(hw){
			if(b->crypt_ctx->software||!b->crypt_keyslot){
				bio_endio(b,EINVAL);
				return 0;
			}
			slot_idx=blk_crypto_keyslot_index(b->crypt_keyslot);
			if(slot_idx>=F2FS_CT_SLOTS||!g->slots[slot_idx].used){
				bio_endio(b,EINVAL);
				return 0;
			}
			ctx=*b->crypt_ctx;
			scratch=malloc(F2FS_BLOCK_SIZE);
			if(!scratch){
				bio_endio(b,ENOMEM);
				return 0;
			}
		}
		spinlock_lock(&g->lock);
		g->writes++;
		if(hw)g->hw_writes++;
		uint32_t cp_total=0;
		ct_io_kind kind=ct_classify_write_locked(g,first_block,b,&cp_total);
		unsigned occ=++g->kind_seen[kind];
		bool fail=g->fail_kind==kind&&(!g->fail_kind_occ||occ==g->fail_kind_occ);
		if(fail){
			g->fail_triggered=true;
			spinlock_unlock(&g->lock);
			if(scratch)f2fs_free(scratch,F2FS_BLOCK_SIZE);
			bio_endio(b,EIO);
			return 0;
		}
		if(kind==CT_IO_CP_HEADER_WRITE){
			g->cp_header_written=true;
			g->cp_footer_written=false;
			g->cp_pack_total=cp_total;
		}else if(kind==CT_IO_CP_FOOTER_WRITE){
			g->cp_footer_written=true;
		}
		spinlock_unlock(&g->lock);
		for(size_t i=0;i<b->vec_count&&!r;i++){
			const uint8_t*src=b->vecs[i].data;
			size_t done=0;
			while(done<b->vecs[i].len&&!r){
				uint64_t block=offset/F2FS_BLOCK_SIZE;
				size_t inside=(size_t)(offset%F2FS_BLOCK_SIZE);
				size_t chunk=MIN(b->vecs[i].len-done,(size_t)F2FS_BLOCK_SIZE-inside);
				const uint8_t*write_src=src+done;
				if(block>=F2FS_CT_BLOCKS){r=EIO;break;}
				if(hw){
					if(inside||chunk!=F2FS_BLOCK_SIZE){r=EINVAL;break;}
					memcpy(scratch,write_src,F2FS_BLOCK_SIZE);
					r=ct_hw_crypt_unit(&g->slots[slot_idx],&ctx,scratch,true);
					if(r)break;
					write_src=scratch;
					if(done+chunk<b->vecs[i].len||i+1U<b->vec_count)
						r=bio_crypt_ctx_advance(&ctx,F2FS_BLOCK_SIZE);
				}
				if(!r){
					spinlock_lock(&g->lock);
					f2fs_ct_page*page=ct_page_find_locked(g,block);
					if(!page){
						if(g->page_count>=g->page_cap)r=ENOSPC;
						else{
							page=&g->pages[g->page_count++];
							page->block=(uint32_t)block;
							memcpy(page->data,ct_base_block(g,block),sizeof(page->data));
						}
					}
					if(!r)memcpy(page->data+inside,write_src,chunk);
					spinlock_unlock(&g->lock);
				}
				offset+=chunk;
				done+=chunk;
			}
		}
		if(scratch)f2fs_free(scratch,F2FS_BLOCK_SIZE);
		bio_endio(b,r);
		return 0;
	}
	if(b->op!=BIO_READ)return EINVAL;
	{
		uint64_t offset=b->sector*512U;
		bio_crypt_ctx ctx={0};
		bool hw=b->crypt_ctx!=NULL;
		unsigned slot_idx=0;
		if(hw){
			if(b->crypt_ctx->software||!b->crypt_keyslot){
				bio_endio(b,EINVAL);
				return 0;
			}
			slot_idx=blk_crypto_keyslot_index(b->crypt_keyslot);
			if(slot_idx>=F2FS_CT_SLOTS||!g->slots[slot_idx].used){
				bio_endio(b,EINVAL);
				return 0;
			}
			ctx=*b->crypt_ctx;
		}
		spinlock_lock(&g->lock);
		g->reads++;
		if(hw)g->hw_reads++;
		uint32_t fail_blk=g->fail_read_block;
		spinlock_unlock(&g->lock);
		for(size_t i=0;i<b->vec_count&&!r;i++){
			uint8_t*dst=b->vecs[i].data;
			size_t done=0;
			while(done<b->vecs[i].len&&!r){
				uint64_t block=offset/F2FS_BLOCK_SIZE;
				size_t inside=(size_t)(offset%F2FS_BLOCK_SIZE);
				size_t chunk=MIN(b->vecs[i].len-done,(size_t)F2FS_BLOCK_SIZE-inside);
				if(block>=F2FS_CT_BLOCKS||(fail_blk&&block==fail_blk)){r=EIO;break;}
				spinlock_lock(&g->lock);
				f2fs_ct_page*page=ct_page_find_locked(g,block);
				const uint8_t*data=page?page->data:ct_base_block(g,block);
				memcpy(dst+done,data+inside,chunk);
				spinlock_unlock(&g->lock);
				if(hw){
					if(inside||chunk!=F2FS_BLOCK_SIZE){r=EINVAL;break;}
					r=ct_hw_crypt_unit(&g->slots[slot_idx],&ctx,dst+done,false);
					if(!r&&(done+chunk<b->vecs[i].len||i+1U<b->vec_count))
						r=bio_crypt_ctx_advance(&ctx,F2FS_BLOCK_SIZE);
				}
				offset+=chunk;
				done+=chunk;
			}
		}
		bio_endio(b,r);
		return 0;
	}
}

static int ct_flush(gendisk*disk){
	f2fs_ct_disk*g=disk?disk->private:NULL;
	if(!g)return EINVAL;
	spinlock_lock(&g->lock);
	g->flushes++;
	ct_io_kind kind=g->cp_footer_written?CT_IO_POST_FOOTER_FLUSH:
		g->cp_header_written?CT_IO_PRE_FOOTER_FLUSH:CT_IO_DATA_FLUSH;
	unsigned occ=++g->kind_seen[kind];
	bool fail=g->fail_kind==kind&&(!g->fail_kind_occ||occ==g->fail_kind_occ);
	if(fail)g->fail_triggered=true;
	spinlock_unlock(&g->lock);
	return fail?EIO:0;
}

static const block_device_operations ct_ops={
	.submit=ct_submit,
	.flush=ct_flush,
};

static void ct_checkpoint_init(uint8_t*block,uint64_t version){
	memzero(block,F2FS_BLOCK_SIZE);
	ct_le64(block+0,version);
	ct_le64(block+8,512);
	ct_le64(block+16,3);
	ct_le32(block+28,5);
	ct_le32(block+132,F2FS_CP_UMOUNT);
	ct_le32(block+136,8);
	ct_le32(block+140,1);
	ct_le32(block+144,3);
	ct_le32(block+148,3);
	ct_le32(block+152,6);
	ct_le32(block+156,64);
	ct_le32(block+160,64);
	ct_le32(block+164,F2FS_CP_CHECKSUM);
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		bool node=i>=F2FS_HOT_NODE;
		ct_le32(block+(node?36:84)+4*(i%3),i);
		ct_le16(block+(node?68:116)+2*(i%3),i==F2FS_HOT_NODE?3U:0U);
	}
	ct_le32(block+F2FS_CP_CHECKSUM,f2fs_crc32(F2FS_MAGIC,block,F2FS_CP_CHECKSUM));
}

/* Give an inode with room for inline attributes an encryption context. */
static int ct_encrypt_inode(uint8_t*raw,const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE]){
	fscrypt_context_info context={
		.policy={
			.version=2,
			.contents_mode=FSCRYPT_MODE_AES_256_XTS,
			.filenames_mode=FSCRYPT_MODE_AES_256_CTS,
			.flags=FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64,
			.key_reference_size=FSCRYPT_KEY_IDENTIFIER_SIZE,
		},
	};
	uint8_t wire[FSCRYPT_CONTEXT_V2_SIZE];
	size_t used=0;
	memcpy(context.policy.key_reference,key_id,FSCRYPT_KEY_IDENTIFIER_SIZE);
	memcpy(context.nonce,ct_nonce,sizeof(context.nonce));
	int r=fscrypt_context_encode(&context,wire,sizeof(wire));
	if(r)return r;
	raw[2]|=4U; /* FADVISE_ENCRYPTED */
	raw[3]|=F2FS_INLINE_XATTR;
	size_t xattr_off=F2FS_INODE_ADDR_OFFSET+
		(F2FS_DEF_ADDRS_PER_INODE-F2FS_DEFAULT_INLINE_XATTR_ADDRS)*4U;
	size_t xattr_bytes=F2FS_DEFAULT_INLINE_XATTR_ADDRS*4U;
	return f2fs_ns_xattr_set(raw+xattr_off,xattr_bytes,
		F2FS_NS_XATTR_INDEX_ENCRYPTION,(const uint8_t*)"c",1U,
		wire,sizeof(wire),F2FS_NS_XATTR_CREATE,&used);
}

static int ct_init_enc_inode(uint8_t*raw,uint32_t ino,uint8_t inline_flags,
	const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE]){
	memzero(raw,F2FS_BLOCK_SIZE);
	ct_le16(raw+0,S_IFREG|0600U);
	raw[3]=inline_flags;
	ct_le32(raw+12,1U);
	ct_le64(raw+16,0);
	ct_le64(raw+24,1U);
	ct_le32(raw+F2FS_NODE_FOOTER_OFFSET,ino);
	ct_le32(raw+F2FS_NODE_FOOTER_OFFSET+4U,ino);
	ct_le32(raw+F2FS_NODE_FOOTER_OFFSET+8U,0);
	return ct_encrypt_inode(raw,key_id);
}

/* The inline entries of the root: ".", "..", and with files the plain names "enc" and "bad". */
static int ct_root_entries(uint8_t*root,bool files){
	static const struct{const char*name;uint32_t ino;uint8_t type;}entries[]={
		{".",3U,2U},{"..",3U,2U},{"enc",4U,1U},{"bad",5U,1U},
	};
	f2fs_ns_dir_view view;
	f2fs_ns_name name;
	uint8_t*base=root+F2FS_INODE_ADDR_OFFSET+4U;
	size_t bytes=(F2FS_DEF_ADDRS_PER_INODE-F2FS_DEFAULT_INLINE_XATTR_ADDRS-1U)*4U;
	memzero(base,bytes);
	int r=f2fs_ns_dir_view_init(&view,base,bytes,true);
	for(size_t i=0;!r&&i<(files?ARRAY_SIZE(entries):2U);i++){
		r=f2fs_ns_prepare_name((const uint8_t*)entries[i].name,strlen(entries[i].name),&name);
		if(!r)r=f2fs_ns_dir_insert(&view,entries[i].ino,entries[i].type,&name,NULL);
	}
	return r;
}

static int ct_disk_init(f2fs_ct_disk*g,const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE]){
	memzero(g,sizeof(*g));
	spinlock_init(&g->lock);
	g->page_cap=F2FS_CT_MAX_PAGES;
	g->pages=zalloc(g->page_cap*sizeof(*g->pages));
	if(!g->pages)return ENOMEM;

	uint8_t*s=g->super[0]+F2FS_SUPER_OFFSET;
	ct_le32(s+0,F2FS_MAGIC);
	ct_le32(s+8,9);ct_le32(s+12,3);ct_le32(s+16,12);ct_le32(s+20,9);
	ct_le32(s+24,1);ct_le32(s+28,1);ct_le64(s+36,F2FS_CT_BLOCKS);
	ct_le32(s+44,F2FS_CT_MAIN_SEGS);ct_le32(s+48,13);ct_le32(s+52,2);
	ct_le32(s+56,2);ct_le32(s+60,2);ct_le32(s+64,1);ct_le32(s+68,F2FS_CT_MAIN_SEGS);
	ct_le32(s+72,F2FS_CT_CP_BLK);ct_le32(s+76,F2FS_CT_CP_BLK);
	ct_le32(s+80,F2FS_CT_SIT_BLK);ct_le32(s+84,F2FS_CT_NAT_BLK);
	ct_le32(s+88,F2FS_CT_SSA_BLK);ct_le32(s+92,F2FS_CT_MAIN_BLK);
	ct_le32(s+96,3);ct_le32(s+100,1);ct_le32(s+104,2);
	memcpy(s+108,ct_uuid,sizeof(ct_uuid));
	ct_le32(s+2180,F2FS_FEATURE_SB_CHKSUM|F2FS_FEATURE_ENCRYPT);
	s[2184]=0;
	ct_le32(s+32,F2FS_SUPER_CRC_OFFSET);
	ct_le32(s+F2FS_SUPER_CRC_OFFSET,f2fs_crc32(F2FS_MAGIC,s,F2FS_SUPER_CRC_OFFSET));
	memcpy(g->super[1],g->super[0],F2FS_BLOCK_SIZE);

	ct_checkpoint_init(g->cp[0],1);
	ct_checkpoint_init(g->cp[1],2);
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		memzero(g->summaries[i],F2FS_BLOCK_SIZE);
		g->summaries[i][F2FS_SUM_TYPE]=i>=F2FS_HOT_NODE?1U:0U;
	}
	for(unsigned i=0;i<3U;i++){
		uint8_t*sum=g->summaries[F2FS_HOT_NODE]+i*F2FS_SUMMARY_SIZE;
		ct_le32(sum,3U+i);
		sum[4]=0;
		ct_le16(sum+5,0);
	}
	/* SIT entry for F2FS_CT_NODE_SEG: 3 valid HOT_NODE blocks at offsets 0, 1, 2. */
	uint8_t*sit_node=g->sit+F2FS_CT_NODE_SEG*F2FS_SIT_ENTRY_SIZE;
	ct_le16(sit_node,(uint16_t)((F2FS_HOT_NODE<<10)|3U));
	sit_node[2]=0xe0U;

	/* NAT entries for ino 3 (root), 4 (enc), 5 (bad inline encrypted). */
	for(unsigned i=0;i<3U;i++){
		unsigned off=(3U+i)*F2FS_NAT_ENTRY_SIZE;
		g->nat[off]=0;
		ct_le32(g->nat+off+1U,3U+i);
		ct_le32(g->nat+off+5U,F2FS_CT_NODE_BASE+i);
	}

	/* Root directory inode (ino 3) with inline entries ".", "..", "enc", "bad". */
	ct_le16(g->root+0,S_IFDIR|0700U);
	g->root[3]=F2FS_INLINE_DENTRY;
	ct_le32(g->root+12,2U);
	ct_le64(g->root+16,F2FS_BLOCK_SIZE);
	ct_le64(g->root+24,1U);
	ct_le32(g->root+F2FS_NODE_FOOTER_OFFSET,3U);
	ct_le32(g->root+F2FS_NODE_FOOTER_OFFSET+4U,3U);
	int r=ct_root_entries(g->root,true);
	if(r)return r;
	r=ct_init_enc_inode(g->enc_inode,4U,F2FS_INLINE_XATTR,key_id);
	if(r)return r;
	r=ct_init_enc_inode(g->bad_inode,5U,F2FS_INLINE_XATTR|F2FS_INLINE_DATA,key_id);
	if(r)return r;

	if((r=blk_crypto_profile_init(&g->profile,F2FS_CT_SLOTS)))return r;
	g->profile.private=g;
	g->profile.ll_ops=(blk_crypto_ll_ops){
		.keyslot_program=ct_keyslot_program,
		.keyslot_evict=ct_keyslot_evict,
	};
	g->profile.max_dun_bytes_supported=8U;
	g->profile.key_types_supported=BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;
	g->profile.modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS]=F2FS_BLOCK_SIZE;

	blk_queue_init(&g->queue);
	g->queue.crypto_profile=&g->profile;
	g->disk=(gendisk){
		.capacity=(uint64_t)F2FS_CT_BLOCKS*(F2FS_BLOCK_SIZE/512U),
		.logical_block_size=F2FS_BLOCK_SIZE,
		.write_caching=true,
		.registered=true,
		.queue=&g->queue,
		.ops=&ct_ops,
		.private=g,
	};
	spinlock_init(&g->disk.claim_lock);
	spinlock_init(&g->disk.lifetime_lock);
	return 0;
}

static void ct_disk_fini(f2fs_ct_disk*g){
	if(!g)return;
	if(g->profile.initialized)(void)blk_crypto_profile_destroy(&g->profile);
	if(g->pages){
		f2fs_free(g->pages,g->page_cap*sizeof(*g->pages));
		g->pages=NULL;
	}
}

static int ct_snapshot_take(f2fs_ct_disk*g,f2fs_ct_snapshot*snap){
	snap->page_count=g->page_count;
	snap->pages=NULL;
	if(!snap->page_count)return 0;
	snap->pages=malloc(snap->page_count*sizeof(*snap->pages));
	if(!snap->pages)return ENOMEM;
	memcpy(snap->pages,g->pages,snap->page_count*sizeof(*snap->pages));
	return 0;
}

static void ct_snapshot_restore(f2fs_ct_disk*g,const f2fs_ct_snapshot*snap){
	spinlock_lock(&g->lock);
	g->page_count=snap->page_count;
	if(snap->page_count)memcpy(g->pages,snap->pages,snap->page_count*sizeof(*g->pages));
	memset(g->kind_seen,0,sizeof(g->kind_seen));
	g->fail_kind=CT_IO_NONE;
	g->fail_kind_occ=0;
	g->fail_triggered=false;
	g->cp_header_written=false;
	g->cp_footer_written=false;
	g->cp_pack_total=0;
	g->fail_read_block=0;
	g->reads=g->writes=g->flushes=g->hw_reads=g->hw_writes=0;
	spinlock_unlock(&g->lock);
}

static void ct_snapshot_free(f2fs_ct_snapshot*snap){
	if(snap&&snap->pages){
		f2fs_free(snap->pages,snap->page_count*sizeof(*snap->pages));
		snap->pages=NULL;
		snap->page_count=0;
	}
}

static int ct_mount(f2fs_ct_disk*g,bool readonly,filesystem**fs_out,file**root_out,file**enc_out){
	filesystem*fs=filesystem_new();
	file*root=file_new();
	if(!fs||!root){
		if(root)file_unref(root);
		if(fs)filesystem_unref(fs);
		return ENOMEM;
	}
	fs->drv=fs_driver_lookup("f2fs");
	if(!fs->drv){
		file_unref(root);
		filesystem_unref(fs);
		return ENODEV;
	}
	fs->source=&g->disk;
	fs->mount_flags=readonly?MS_RDONLY:0;
	strlcpy(fs->mount_options,readonly?"ro":"rw,inline_xattr",sizeof(fs->mount_options));
	root->fs=filesystem_ref(fs);
	root->flags=readonly?FILE_READ:FILE_RW;
	root->type=FILE_FOLDER;
	int r=fs->drv->fs_mount(fs,root);
	if(!r&&enc_out)r=f2fs_file_open(root,enc_out,"enc",readonly?FILE_READ:FILE_RW);
	if(r){
		file_unref(root);
		filesystem_unref(fs);
		return r;
	}
	*fs_out=fs;
	*root_out=root;
	return 0;
}

static void ct_unmount(filesystem**fs,file**root,file**enc){
	if(enc&&*enc){file_unref(*enc);*enc=NULL;}
	if(root&&*root){file_unref(*root);*root=NULL;}
	if(fs&&*fs){filesystem_unref(*fs);*fs=NULL;}
}

static int ct_install_key(optical_super*super,bool hw_wrapped,const uint8_t sw_key[64],
	const blk_crypto_key*hw_key,const uint8_t id[FSCRYPT_KEY_IDENTIFIER_SIZE]){
	return hw_wrapped?
		f2fs_fscrypt_key_add_hw_wrapped(super,sw_key,64U,hw_key,id,NULL):
		f2fs_fscrypt_key_add(super,sw_key,64U,id,NULL);
}

/* Plant non-zero encrypted tail bytes in block 0 past new_size without zeroing them. */
static int ct_plant_dirty_tail(optical_super*super,file*enc,uint64_t new_size,
	uint8_t head_byte,uint8_t tail_byte){
	uint8_t*buf=malloc(F2FS_BLOCK_SIZE);
	size_t done=0;
	off_t pos=0;
	if(!buf)return ENOMEM;
	memset(buf,head_byte,(size_t)new_size);
	memset(buf+new_size,tail_byte,F2FS_BLOCK_SIZE-(size_t)new_size);
	/* A block left past block 0 would end up beyond the size set below, which no file system does. */
	int r=f2fs_file_truncate(enc,0);
	if(!r)r=f2fs_file_write(enc,buf,F2FS_BLOCK_SIZE,&done,&pos);
	f2fs_free(buf,F2FS_BLOCK_SIZE);
	if(r||done!=F2FS_BLOCK_SIZE)return r?:EIO;
	/* Shrink only i_size in a raw tx so [new_size..4095] retains encrypted tail_byte. */
	f2fs_tx*tx=NULL;
	uint8_t*raw=NULL;
	optical_node*n=enc->userdata;
	if((r=f2fs_tx_begin(super,0,&tx)))return r;
	if((r=f2fs_tx_node(tx,(uint32_t)n->location,&raw))){
		f2fs_tx_abort(tx);
		return r;
	}
	f2fs_put64(raw+16U,new_size);
	return f2fs_tx_commit(tx);
}

static int ct_read_full(file*enc,uint8_t*buf,size_t len){
	off_t pos=0;
	size_t done=0;
	memset(buf,0xfe,len);
	int r=f2fs_file_read(enc,buf,len,&done,&pos);
	if(r)return r;
	return done==len?0:EIO;
}

static bool ct_bytes_eq(const uint8_t*buf,size_t len,uint8_t val){
	for(size_t i=0;i<len;i++)if(buf[i]!=val)return false;
	return true;
}

static void ct_test_tail_zeroing(bool hw_wrapped,const uint8_t sw_key[64],
	const blk_crypto_key*hw_key,const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE],
	unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (%s): %s",hw_wrapped?"hw":"sw",w);}}while(0)
	f2fs_ct_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL,*enc=NULL,*bad=NULL;
	uint8_t*buf=malloc(8192U);
	uint8_t patch[16];
	size_t done=0,fsize=0;
	off_t pos=0;
	int r;
	memset(patch,0x33,sizeof(patch));
	if(!g||!buf){check(false,"allocate tail-zeroing fixture");goto out;}
	if((r=ct_disk_init(g,key_id))){check(false,"initialize encrypted F2FS RAM disk");goto out;}
	if((r=ct_mount(g,false,&fs,&root,&enc))){check(false,"mount encrypted F2FS RAM disk RW");goto out;}
	if((r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
		check(false,"install fscrypt key for tail-zeroing test");
		goto out;
	}

	/* 1. Write full block, verify ciphertext differs from plaintext and hw/sw path matches. */
	memset(buf,0xa5,F2FS_BLOCK_SIZE);
	pos=0;done=0;
	r=f2fs_file_write(enc,buf,F2FS_BLOCK_SIZE,&done,&pos);
	check(!r&&done==F2FS_BLOCK_SIZE,"write initial encrypted block");
	if(r)goto out;
	if(hw_wrapped)check(g->hw_writes>0,"hardware-wrapped write exercised ICE keyslot path");
	else check(g->hw_writes==0,"software encrypted write bypassed ICE keyslot path");
	{
		uint32_t pblk=0;
		optical_node*node=NULL;
		r=f2fs_load(fs->userdata,4U,&node);
		if(!r)r=f2fs_map_block(node->private,0,&pblk);
		if(node)optical_node_put(node);
		if(!r&&pblk){
			uint8_t*raw=malloc(F2FS_BLOCK_SIZE);
			if(raw){
				r=blk_read_raw(&g->disk,(uint64_t)pblk*(F2FS_BLOCK_SIZE/512U),raw,F2FS_BLOCK_SIZE);
				check(!r&&memcmp(raw,buf,F2FS_BLOCK_SIZE)!=0,
					"encrypted block on disk is ciphertext rather than plaintext");
				free(raw);
			}
		}
	}

	/* 2. Truncate shrink into mid-block zeroes the tail; subsequent extend reads zeros. */
	r=f2fs_file_truncate(enc,100U);
	check(!r,"truncate encrypted file down to partial block");
	if(!r)r=f2fs_file_truncate(enc,F2FS_BLOCK_SIZE);
	check(!r,"extend truncated encrypted file back to block size");
	if(!r)r=ct_read_full(enc,buf,F2FS_BLOCK_SIZE);
	check(!r&&ct_bytes_eq(buf,100U,0xa5)&&ct_bytes_eq(buf+100U,F2FS_BLOCK_SIZE-100U,0),
		"truncate shrink+extend zeroes encrypted tail bytes");

	/* 3. Plant dirty encrypted tail, then sparse write inside SAME block. */
	r=ct_plant_dirty_tail(fs->userdata,enc,100U,0x5a,0xdd);
	check(!r,"plant dirty encrypted tail bytes past EOF");
	pos=200;done=0;
	if(!r)r=f2fs_file_write(enc,patch,sizeof(patch),&done,&pos);
	check(!r&&done==sizeof(patch),"sparse extending write within the same partial block");
	if(!r)r=ct_read_full(enc,buf,216U);
	check(!r&&ct_bytes_eq(buf,100U,0x5a)&&ct_bytes_eq(buf+100U,100U,0)&&
		ct_bytes_eq(buf+200U,16U,0x33),
		"same-block sparse write zeroes skipped encrypted tail bytes");

	/* 4. Plant dirty encrypted tail, then sparse write into NEXT block. */
	r=ct_plant_dirty_tail(fs->userdata,enc,216U,0x5a,0xee);
	pos=5000;done=0;
	if(!r)r=f2fs_file_write(enc,patch,sizeof(patch),&done,&pos);
	check(!r&&done==sizeof(patch),"sparse extending write into next logical block");
	if(!r)r=ct_read_full(enc,buf,5016U);
	check(!r&&ct_bytes_eq(buf,216U,0x5a)&&ct_bytes_eq(buf+216U,5000U-216U,0)&&
		ct_bytes_eq(buf+5000U,16U,0x33),
		"cross-block sparse write zeroes previous block encrypted tail and hole");

	/* 5. Plant dirty encrypted tail, then extend via truncate. */
	r=ct_plant_dirty_tail(fs->userdata,enc,100U,0x5a,0xcc);
	if(!r)r=f2fs_file_truncate(enc,6000U);
	if(!r)r=ct_read_full(enc,buf,6000U);
	check(!r&&ct_bytes_eq(buf,100U,0x5a)&&ct_bytes_eq(buf+100U,5900U,0),
		"extending truncate zeroes pre-existing encrypted tail bytes");

	/* 6. f2fs_prepare_contents() error cleanup: encrypted inline-data file must not deadlock fscrypt_lock. */
	r=f2fs_file_open(root,&bad,"bad",FILE_RW);
	if(!r&&bad){
		pos=0;done=0;
		r=f2fs_file_write(bad,patch,sizeof(patch),&done,&pos);
		check(r==EOPNOTSUPP&&done==0,
			"writing encrypted inline-data inode returns EOPNOTSUPP");
		file_unref(bad);
		bad=NULL;
		r=f2fs_fscrypt_key_remove(fs->userdata,key_id);
		if(!r)r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id);
		check(!r,"failed f2fs_prepare_contents releases fscrypt_lock without deadlocking key remove");
	}else check(false,"open encrypted inline-data negative fixture inode");

	/* 7. Remount RO and verify persisted zeroed tail. */
	ct_unmount(&fs,&root,&enc);
	if((r=ct_mount(g,true,&fs,&root,&enc))){check(false,"remount RO after tail-zeroing");goto out;}
	if((r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
		check(false,"reinstall key on RO remount");
		goto out;
	}
	r=f2fs_file_size(enc,&fsize);
	if(!r)r=ct_read_full(enc,buf,6000U);
	check(!r&&fsize==6000U&&ct_bytes_eq(buf,100U,0x5a)&&ct_bytes_eq(buf+100U,5900U,0),
		"RO remount preserves encrypted tail-zeroing across checkpoint");
	if(hw_wrapped)check(g->hw_reads>0,"hardware-wrapped RO read exercised ICE keyslot path");
out:
	if(bad)file_unref(bad);
	ct_unmount(&fs,&root,&enc);
	if(buf)f2fs_free(buf,8192U);
	if(g){ct_disk_fini(g);free(g);}
	#undef check
}

static void ct_test_eio_points(bool hw_wrapped,const uint8_t sw_key[64],
	const blk_crypto_key*hw_key,const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE],
	unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (%s EIO): %s",hw_wrapped?"hw":"sw",w);}}while(0)
	static const struct{
		const char*name;
		ct_io_kind kind;
		unsigned match_occ;
		bool commit_window;
		bool allow_new_on_remount;
	}cases[]={
		{"tail-zeroed data block write",CT_IO_DATA_WRITE,1U,false,false},
		{"extending data block write",CT_IO_DATA_WRITE,2U,false,false},
		{"post-data flush",CT_IO_DATA_FLUSH,1U,false,false},
		{"inode node block write",CT_IO_NODE_WRITE,1U,false,false},
		{"SIT table block write",CT_IO_SIT_WRITE,1U,false,false},
		{"NAT table block write",CT_IO_NAT_WRITE,1U,false,false},
		{"checkpoint header write",CT_IO_CP_HEADER_WRITE,1U,false,false},
		{"checkpoint summary write",CT_IO_CP_SUMMARY_WRITE,1U,false,false},
		{"pre-footer flush",CT_IO_PRE_FOOTER_FLUSH,1U,false,false},
		{"checkpoint footer write",CT_IO_CP_FOOTER_WRITE,1U,true,false},
		{"post-footer commit flush",CT_IO_POST_FOOTER_FLUSH,1U,true,true},
	};
	const size_t case_count=sizeof(cases)/sizeof(cases[0]);
	f2fs_ct_disk*g=zalloc(sizeof(*g));
	f2fs_ct_snapshot snap={0};
	filesystem*fs=NULL;
	file*root=NULL,*enc=NULL;
	uint8_t*buf=malloc(8192U);
	uint8_t payload[32];
	uint64_t base_cp_ver=0;
	unsigned baseline_seen[CT_IO_KIND_COUNT]={0};
	size_t done=0,fsize=0;
	off_t pos=5000;
	int r;
	memset(payload,0x77,sizeof(payload));
	if(!g||!buf){check(false,"allocate EIO sweep fixture");goto out;}
	if((r=ct_disk_init(g,key_id))){check(false,"init disk for EIO sweep");goto out;}

	/* Establish clean baseline: size=100 with dirty tail 0xdd so extending write at 5000
	 * writes tail-zeroed block 0, new block 1, node, SIT/NAT tables, CP header, summaries,
	 * CP footer, and all three flush stages. */
	if((r=ct_mount(g,false,&fs,&root,&enc))||
	   (r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))||
	   (r=ct_plant_dirty_tail(fs->userdata,enc,100U,0x5a,0xdd))){
		check(false,"prepare EIO baseline image");
		goto out;
	}
	base_cp_ver=f2fs_volume_of(fs->userdata)->cp_version;
	ct_unmount(&fs,&root,&enc);
	if((r=ct_snapshot_take(g,&snap))){check(false,"snapshot EIO baseline");goto out;}

	/* Dry run: verify every semantic I/O phase in cases[] is genuinely exercised. */
	if((r=ct_mount(g,false,&fs,&root,&enc))||
	   (r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
		check(false,"mount for EIO dry run");
		goto out;
	}
	ct_reset_fault_state(g);
	pos=5000;done=0;
	r=f2fs_file_write(enc,payload,sizeof(payload),&done,&pos);
	memcpy(baseline_seen,g->kind_seen,sizeof(baseline_seen));
	bool phases_seen=!r&&done==sizeof(payload);
	for(size_t i=0;i<case_count&&phases_seen;i++){
		unsigned need=cases[i].match_occ?:1U;
		if(baseline_seen[cases[i].kind]<need){
			log_error("EIO dry run missing semantic phase %s (seen=%u need=%u)",
				cases[i].name,baseline_seen[cases[i].kind],need);
			phases_seen=false;
		}
	}
	check(phases_seen,
		"baseline extending encrypted write exercises all semantic write and flush phases");
	ct_unmount(&fs,&root,&enc);
	if(!phases_seen)goto out;

	/* Inject EIO by semantic I/O phase (block class + checkpoint stage), not global ordinal. */
	bool sweep_ok=true;
	for(size_t i=0;i<case_count;i++){
		ct_snapshot_restore(g,&snap);
		if((r=ct_mount(g,false,&fs,&root,&enc))||
		   (r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
			log_error("EIO phase %s: mount/key setup failed errno=%d",cases[i].name,r);
			sweep_ok=false;
			break;
		}
		f2fs_volume*v=f2fs_volume_of(fs->userdata);
		ct_reset_fault_state(g);
		g->fail_kind=cases[i].kind;
		g->fail_kind_occ=cases[i].match_occ;
		pos=5000;done=0;
		r=f2fs_file_write(enc,payload,sizeof(payload),&done,&pos);
		bool hit=g->fail_triggered;
		g->fail_kind=CT_IO_NONE;
		g->fail_kind_occ=0;
		if(!hit){
			log_error("EIO phase %s: fault point was never triggered",cases[i].name);
			sweep_ok=false;
		}
		if(done!=0||(cases[i].commit_window?r!=EUCLEAN:r!=EIO)){
			log_error("EIO phase %s: unexpected result r=%d done=%zu",cases[i].name,r,done);
			sweep_ok=false;
		}
		if(cases[i].commit_window){
			if(!v->write_poisoned){
				log_error("EIO phase %s: commit-window EIO did not poison volume",cases[i].name);
				sweep_ok=false;
			}
			unsigned before_writes=g->writes;
			pos=5000;done=0;
			int again=f2fs_file_write(enc,payload,sizeof(payload),&done,&pos);
			if(again!=EUCLEAN||g->writes!=before_writes){
				log_error("EIO phase %s: poisoned volume did not fail closed (%d)",cases[i].name,again);
				sweep_ok=false;
			}
		}else{
			if(v->write_poisoned||v->cp_version!=base_cp_ver){
				log_error("EIO phase %s: pre-commit EIO poisoned or bumped cp_version",cases[i].name);
				sweep_ok=false;
			}
			if(f2fs_file_size(enc,&fsize)||fsize!=100U||ct_read_full(enc,buf,100U)||
				!ct_bytes_eq(buf,100U,0x5a)){
				log_error("EIO phase %s: pre-commit EIO altered live file contents",cases[i].name);
				sweep_ok=false;
			}
		}
		/* Key remove must never deadlock after an aborted/failed transaction. */
		if(f2fs_fscrypt_key_remove(fs->userdata,key_id)!=0){
			log_error("EIO phase %s: key remove failed after EIO",cases[i].name);
			sweep_ok=false;
		}
		ct_unmount(&fs,&root,&enc);

		/* Remount RO and verify on-disk checkpoint integrity. */
		if((r=ct_mount(g,true,&fs,&root,&enc))||
		   (r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
			log_error("EIO phase %s: RO remount failed errno=%d",cases[i].name,r);
			sweep_ok=false;
		}else if(!cases[i].allow_new_on_remount){
			if(f2fs_file_size(enc,&fsize)||fsize!=100U||ct_read_full(enc,buf,100U)||
				!ct_bytes_eq(buf,100U,0x5a)){
				log_error("EIO phase %s: RO remount saw corrupted data (size=%zu)",cases[i].name,fsize);
				sweep_ok=false;
			}
		}else{
			/* Post-footer flush failed: checkpoint is either cleanly old (100) or cleanly new (5032). */
			if(f2fs_file_size(enc,&fsize)||(fsize!=100U&&fsize!=5032U)||
				ct_read_full(enc,buf,fsize)||!ct_bytes_eq(buf,100U,0x5a)||
				(fsize==5032U&&(!ct_bytes_eq(buf+100U,4900U,0)||!ct_bytes_eq(buf+5000U,32U,0x77)))){
				log_error("EIO phase %s: post-footer flush left torn state (size=%zu)",cases[i].name,fsize);
				sweep_ok=false;
			}
		}
		ct_unmount(&fs,&root,&enc);
		if(!sweep_ok)break;
	}
	check(sweep_ok,"semantic EIO injection across all write and flush phases aborts or poisons cleanly");

	/* Inject EIO on the exact encrypted tail data block read during write and truncate. */
	ct_snapshot_restore(g,&snap);
	if(!(r=ct_mount(g,false,&fs,&root,&enc))&&
	   !(r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
		f2fs_volume*v=f2fs_volume_of(fs->userdata);
		uint32_t tail_block=0;
		optical_node*node=NULL;
		if(!f2fs_load(fs->userdata,4U,&node)){
			(void)f2fs_map_block(node->private,0,&tail_block);
			optical_node_put(node);
		}
		check(tail_block>=F2FS_CT_MAIN_BLK,"resolve physical block for encrypted tail-read EIO");
		g->fail_read_block=tail_block;
		pos=5000;done=0;
		r=f2fs_file_write(enc,payload,sizeof(payload),&done,&pos);
		g->fail_read_block=0;
		check(r==EIO&&done==0&&!v->write_poisoned&&v->cp_version==base_cp_ver,
			"EIO reading old tail block during encrypted write aborts cleanly");

		g->fail_read_block=tail_block;
		r=f2fs_file_truncate(enc,50U);
		g->fail_read_block=0;
		check(r==EIO&&!v->write_poisoned&&v->cp_version==base_cp_ver,
			"EIO reading old tail block during encrypted truncate aborts cleanly");

		ct_reset_fault_state(g);
		g->fail_kind=CT_IO_DATA_WRITE;
		g->fail_kind_occ=1U;
		r=f2fs_file_truncate(enc,50U);
		bool trunc_hit=g->fail_triggered;
		g->fail_kind=CT_IO_NONE;
		g->fail_kind_occ=0;
		check(trunc_hit&&r==EIO&&!v->write_poisoned&&v->cp_version==base_cp_ver&&
			!f2fs_file_size(enc,&fsize)&&fsize==100U&&!ct_read_full(enc,buf,100U)&&
			ct_bytes_eq(buf,100U,0x5a),
			"EIO writing tail-zeroed block during encrypted truncate preserves old data");
		check(!f2fs_fscrypt_key_remove(fs->userdata,key_id),
			"fscrypt_lock remains unlocked after tail-read and truncate EIO failures");
		ct_unmount(&fs,&root,&enc);
	}else check(false,"mount for tail-read and truncate EIO negative tests");
out:
	ct_unmount(&fs,&root,&enc);
	ct_snapshot_free(&snap);
	if(buf)f2fs_free(buf,8192U);
	if(g){ct_disk_fini(g);free(g);}
	#undef check
}

typedef struct ct_stress_ctx{
	optical_super*super;
	file*enc;
	bool hw_wrapped;
	const uint8_t*sw_key;
	const blk_crypto_key*hw_key;
	const uint8_t*key_id;
	volatile bool stop;
	unsigned done_workers;
	unsigned key_cycles;
	unsigned writes_ok,writes_enokey;
	unsigned trunc_ok,trunc_enokey;
	unsigned reads_ok,reads_enokey;
	unsigned bad_errors;
}ct_stress_ctx;

static int ct_key_cycler_worker(void*arg){
	ct_stress_ctx*c=arg;
	for(unsigned i=0;i<40U&&!__atomic_load_n(&c->stop,__ATOMIC_ACQUIRE);i++){
		int r=f2fs_fscrypt_key_remove(c->super,c->key_id);
		if(r&&r!=ENOKEY)__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
		task_yield();
		r=ct_install_key(c->super,c->hw_wrapped,c->sw_key,c->hw_key,c->key_id);
		if(r&&r!=EEXIST)__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
		__atomic_add_fetch(&c->key_cycles,1U,__ATOMIC_RELAXED);
		task_yield();
	}
	__atomic_store_n(&c->stop,true,__ATOMIC_RELEASE);
	__atomic_add_fetch(&c->done_workers,1U,__ATOMIC_RELEASE);
	return 0;
}

static int ct_writer_worker(void*arg){
	ct_stress_ctx*c=arg;
	uint8_t*page=malloc(F2FS_BLOCK_SIZE);
	if(!page){
		__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
		__atomic_add_fetch(&c->done_workers,1U,__ATOMIC_RELEASE);
		return ENOMEM;
	}
	unsigned iter=0;
	while(!__atomic_load_n(&c->stop,__ATOMIC_ACQUIRE)&&iter<80U){
		uint8_t tag=(uint8_t)(0x20U+(iter%64U));
		size_t done=0;
		off_t pos=0;
		memset(page,tag,F2FS_BLOCK_SIZE);
		int r=f2fs_file_write(c->enc,page,2048U,&done,&pos);
		if(!r&&done==2048U)__atomic_add_fetch(&c->writes_ok,1U,__ATOMIC_RELAXED);
		else if(r==ENOKEY&&done==0)__atomic_add_fetch(&c->writes_enokey,1U,__ATOMIC_RELAXED);
		else{
			log_error("F2FS stress write unexpected r=%d done=%zu",r,done);
			__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
		}
		if((iter&3U)==1U){
			r=f2fs_file_truncate(c->enc,1024U);
			if(!r)__atomic_add_fetch(&c->trunc_ok,1U,__ATOMIC_RELAXED);
			else if(r==ENOKEY)__atomic_add_fetch(&c->trunc_enokey,1U,__ATOMIC_RELAXED);
			else{
				log_error("F2FS stress truncate unexpected r=%d",r);
				__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
			}
		}else if((iter&3U)==2U){
			pos=2500;done=0;
			r=f2fs_file_write(c->enc,page,16U,&done,&pos);
			if(!r&&done==16U)__atomic_add_fetch(&c->writes_ok,1U,__ATOMIC_RELAXED);
			else if(r==ENOKEY&&done==0)__atomic_add_fetch(&c->writes_enokey,1U,__ATOMIC_RELAXED);
			else{
				log_error("F2FS stress sparse write unexpected r=%d done=%zu",r,done);
				__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
			}
		}
		iter++;
		task_yield();
	}
	f2fs_free(page,F2FS_BLOCK_SIZE);
	__atomic_add_fetch(&c->done_workers,1U,__ATOMIC_RELEASE);
	return 0;
}

static int ct_reader_worker(void*arg){
	ct_stress_ctx*c=arg;
	uint8_t*buf=malloc(F2FS_BLOCK_SIZE);
	if(!buf){
		__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
		__atomic_add_fetch(&c->done_workers,1U,__ATOMIC_RELEASE);
		return ENOMEM;
	}
	while(!__atomic_load_n(&c->stop,__ATOMIC_ACQUIRE)){
		size_t done=0;
		off_t pos=0;
		int r=f2fs_file_read(c->enc,buf,F2FS_BLOCK_SIZE,&done,&pos);
		if(!r){
			__atomic_add_fetch(&c->reads_ok,1U,__ATOMIC_RELAXED);
			if(done>=1024U){
				uint8_t tag=buf[0];
				if(tag<0x20U||tag>=0x60U||!ct_bytes_eq(buf,1024U,tag)){
					log_error("F2FS stress read corrupted prefix tag=%#x done=%zu",tag,done);
					__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
				}
				if(done==2516U&&!ct_bytes_eq(buf+2048U,452U,0)){
					log_error("F2FS stress read saw non-zero skipped tail");
					__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
				}
			}
		}else if(r==ENOKEY){
			__atomic_add_fetch(&c->reads_enokey,1U,__ATOMIC_RELAXED);
		}else{
			log_error("F2FS stress read unexpected r=%d",r);
			__atomic_add_fetch(&c->bad_errors,1U,__ATOMIC_RELAXED);
		}
		task_yield();
	}
	f2fs_free(buf,F2FS_BLOCK_SIZE);
	__atomic_add_fetch(&c->done_workers,1U,__ATOMIC_RELEASE);
	return 0;
}

static void ct_test_key_remove_stress(bool hw_wrapped,const uint8_t sw_key[64],
	const blk_crypto_key*hw_key,const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE],
	unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (%s stress): %s",hw_wrapped?"hw":"sw",w);}}while(0)
	f2fs_ct_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL,*enc=NULL;
	uint8_t*init_buf=malloc(F2FS_BLOCK_SIZE);
	task*t_key=NULL,*t_writer=NULL,*t_reader=NULL;
	bool s_key=false,s_writer=false,s_reader=false;
	bool watchdog_armed=false;
	ct_stress_ctx ctx={0};
	size_t done=0;
	off_t pos=0;
	int r;
	if(!g||!init_buf){check(false,"allocate key-remove stress fixture");goto out;}
	if((r=ct_disk_init(g,key_id))||
	   (r=ct_mount(g,false,&fs,&root,&enc))||
	   (r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
		check(false,"mount and key setup for key-remove stress");
		goto out;
	}
	memset(init_buf,0x20,F2FS_BLOCK_SIZE);
	if((r=f2fs_file_write(enc,init_buf,2048U,&done,&pos))||done!=2048U){
		check(false,"seed initial encrypted data before stress");
		goto out;
	}
	ctx=(ct_stress_ctx){
		.super=fs->userdata,
		.enc=enc,
		.hw_wrapped=hw_wrapped,
		.sw_key=sw_key,
		.hw_key=hw_key,
		.key_id=key_id,
	};
	selftest_watchdog_arm(selftest_wait_budget());
	watchdog_armed=true;
	t_key=task_create_kernel_ex("f2fs-key-cyc",ct_key_cycler_worker,&ctx,TASK_PRIORITY_DEFAULT,false);
	t_writer=task_create_kernel_ex("f2fs-tx-wr",ct_writer_worker,&ctx,TASK_PRIORITY_DEFAULT,false);
	t_reader=task_create_kernel_ex("f2fs-tx-rd",ct_reader_worker,&ctx,TASK_PRIORITY_DEFAULT,false);
	if(t_key)s_key=!task_start(t_key);
	if(t_writer)s_writer=!task_start(t_writer);
	if(t_reader)s_reader=!task_start(t_reader);
	check(s_key&&s_writer&&s_reader,"start concurrent key-remove, tx-writer, and reader workers");
	if(!s_key||!s_writer||!s_reader)__atomic_store_n(&ctx.stop,true,__ATOMIC_RELEASE);
	unsigned started=(unsigned)s_key+(unsigned)s_writer+(unsigned)s_reader;
	selftest_wait_while_state(
		__atomic_load_n(&ctx.done_workers,__ATOMIC_ACQUIRE)<started,
		"done=%u/%u key_cycles=%u writes=%u/%u reads=%u/%u",
		__atomic_load_n(&ctx.done_workers,__ATOMIC_ACQUIRE),started,
		__atomic_load_n(&ctx.key_cycles,__ATOMIC_RELAXED),
		__atomic_load_n(&ctx.writes_ok,__ATOMIC_RELAXED),
		__atomic_load_n(&ctx.writes_enokey,__ATOMIC_RELAXED),
		__atomic_load_n(&ctx.reads_ok,__ATOMIC_RELAXED),
		__atomic_load_n(&ctx.reads_enokey,__ATOMIC_RELAXED))
		task_msleep(1);
	if(s_key)(void)selftest_task_join(t_key,NULL);
	else if(t_key)task_free(t_key);
	if(s_writer)(void)selftest_task_join(t_writer,NULL);
	else if(t_writer)task_free(t_writer);
	if(s_reader)(void)selftest_task_join(t_reader,NULL);
	else if(t_reader)task_free(t_reader);
	t_key=t_writer=t_reader=NULL;

	check(ctx.bad_errors==0&&ctx.key_cycles==40U&&
		(ctx.writes_ok+ctx.writes_enokey)>0&&
		(ctx.reads_ok+ctx.reads_enokey)>0,
		"concurrent key removal vs active encrypted transactions completes without errors or deadlocks");

	/* Ensure key is present, verify live read and clean RO remount. */
	r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id);
	check(!r||r==EEXIST,"re-install key after concurrent stress");
	pos=0;done=0;
	r=f2fs_file_read(enc,init_buf,F2FS_BLOCK_SIZE,&done,&pos);
	check(!r&&done>=1024U&&ct_bytes_eq(init_buf,1024U,init_buf[0]),
		"encrypted file remains readable and self-consistent after stress");
	ct_unmount(&fs,&root,&enc);
	if(!(r=ct_mount(g,true,&fs,&root,&enc))&&
	   !(r=ct_install_key(fs->userdata,hw_wrapped,sw_key,hw_key,key_id))){
		pos=0;done=0;
		r=f2fs_file_read(enc,init_buf,F2FS_BLOCK_SIZE,&done,&pos);
		check(!r&&done>=1024U&&ct_bytes_eq(init_buf,1024U,init_buf[0]),
			"RO remount after concurrent key-remove stress reads clean encrypted data");
	}else check(false,"RO remount after concurrent key-remove stress");
out:
	if(watchdog_armed)selftest_watchdog_disarm();
	ct_unmount(&fs,&root,&enc);
	if(init_buf)f2fs_free(init_buf,F2FS_BLOCK_SIZE);
	if(g){ct_disk_fini(g);free(g);}
	#undef check
}

/* The lower case names already in the root hash the same with casefolding as without. */
static void ct_disk_casefold(f2fs_ct_disk*g){
	uint8_t*s=g->super[0]+F2FS_SUPER_OFFSET;
	ct_le32(s+2180,F2FS_FEATURE_SB_CHKSUM|F2FS_FEATURE_ENCRYPT|F2FS_FEATURE_CASEFOLD);
	ct_le16(s+F2FS_SUPER_ENCODING_OFFSET,F2FS_ENCODING_UTF8_12_1);
	ct_le32(s+F2FS_SUPER_CRC_OFFSET,f2fs_crc32(F2FS_MAGIC,s,F2FS_SUPER_CRC_OFFSET));
	memcpy(g->super[1],g->super[0],F2FS_BLOCK_SIZE);
	ct_le32(g->root+80,F2FS_CASEFOLD_FL);
}

/* A lookup of name gives a handle of the dentry of made, which has the name as stored. */
static bool ct_finds(file*root,const char*name,file*made,const char*stored){
	file*found=NULL;
	const bool same=!file_lookup(root,&found,name,FILE_READ)&&found->dentry==made->dentry&&
		!strcmp(found->name,stored)&&!strcmp(found->dentry->name,stored);
	file_unref(found);
	return same;
}

static void ct_test_casefold_names(const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE],
	unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (casefold): %s",w);}}while(0)
	f2fs_ct_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL,*made=NULL,*accent=NULL,*gone=NULL,*late=NULL,*odd=NULL;
	int r;
	if(!g){check(false,"allocate a disk");goto out;}
	if((r=ct_disk_init(g,key_id))){check(false,"initialize a disk");goto out;}
	ct_disk_casefold(g);
	if((r=ct_mount(g,false,&fs,&root,NULL))){check(false,"mount a casefolded disk RW");goto out;}
	fs->anonymous=true;
	if((r=file_create(root,&made,"Foo",FILE_RW,0600))||
		(r=file_create(root,&accent,"\xc3\x84rger",FILE_RW,0600))){
		check(false,"make files in a casefolded directory");
		goto out;
	}
	check(ct_finds(root,"Foo",made,"Foo")&&ct_finds(root,"fOO",made,"Foo"),
		"one name has one dentry in any case");
	check(ct_finds(root,"\xc3\xa4RGER",accent,"\xc3\x84rger")&&
		ct_finds(root,"a\xcc\x88rger",accent,"\xc3\x84rger"),
		"and for what is not ASCII, composed or not");
	check(file_remove_at(accent,root,"foo")==ENOENT,"a name is not that of another file");
	check(!file_rename_at(made,root,"foo",root,"FOO",0)&&ct_finds(root,"foo",made,"Foo"),
		"a rename which changes the case alone does nothing, as with Linux");
	check(!file_rename_at(made,root,"FOO",root,"Bar",0)&&ct_finds(root,"bAR",made,"Bar")&&
		file_lookup(root,&gone,"Foo",FILE_READ)==ENOENT,"a file is renamed by any case of its name");
	check(!file_rename_at(accent,root,"\xc3\xa4rger",root,"bar",0)&&ct_finds(root,"BAR",accent,"bar")&&
		!made->dentry->hashed&&made->dentry->deleted,
		"and over a name which has another case");
	check(file_remove_at(made,root,"bar")==ENOENT&&!file_remove_at(accent,root,"BAR")&&
		file_lookup(root,&gone,"bar",FILE_READ)==ENOENT,"and removed by any");
	check(file_lookup(root,&gone,"late",FILE_READ)==ENOENT&&
		!file_create(root,&late,"LATE",FILE_RW,0600)&&ct_finds(root,"Late",late,"LATE"),
		"a name which was looked for in vain is found once it is there");
	check(!file_create(root,&odd,"\xff""A",FILE_RW,0600)&&
		file_lookup(root,&gone,"\xff""a",FILE_READ)==ENOENT&&
		file_remove_at(odd,root,"\xff""a")==ENOENT&&
		file_rename_at(odd,root,"\xff""a",root,"even",0)==ENOENT&&
		!file_remove_at(odd,root,"\xff""A"),
		"a name which is not UTF-8 is told byte by byte");
out:
	file_unref(odd);
	file_unref(late);
	file_unref(gone);
	file_unref(accent);
	file_unref(made);
	ct_unmount(&fs,&root,NULL);
	if(g){ct_disk_fini(g);free(g);}
	#undef check
}

/* The name readdir shows for an inode, if every name before it can be shown. */
static bool ct_shown_name(file*root,uint64_t ino,char name[FILE_NAME_MAX]){
	file_dirent_info info;
	for(size_t index=0;!file_readdir_info(root,index,name,FILE_NAME_MAX,&info);index++)
		if(info.ino==ino)return true;
	return false;
}

static void ct_test_casefold_encrypted(const uint8_t sw_key[64],
	const uint8_t key_id[FSCRYPT_KEY_IDENTIFIER_SIZE],unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (encrypted casefold): %s",w);}}while(0)
	f2fs_ct_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL,*made=NULL,*coded=NULL,*gone=NULL;
	char name[FILE_NAME_MAX],other[FILE_NAME_MAX];
	size_t at=0;
	int r;
	if(!g){check(false,"allocate a disk");goto out;}
	if((r=ct_disk_init(g,key_id))||(r=ct_root_entries(g->root,false))||
		(r=ct_encrypt_inode(g->root,key_id))){
		check(false,"initialize a disk");
		goto out;
	}
	ct_disk_casefold(g);
	if((r=ct_mount(g,false,&fs,&root,NULL))||
		(r=ct_install_key(fs->userdata,false,sw_key,NULL,key_id))){
		check(false,"mount an encrypted casefolded disk RW");
		goto out;
	}
	fs->anonymous=true;
	if((r=file_create(root,&made,"Foo",FILE_RW,0600))){
		check(false,"make a file in an encrypted casefolded directory");
		goto out;
	}
	check(ct_finds(root,"fOO",made,"Foo")&&ct_shown_name(root,made->ino,name)&&!strcmp(name,"Foo"),
		"with the key a name is found in any case, and has the one it was made in");
	check(!file_rename_at(made,root,"FOO",root,"Bar",0)&&ct_finds(root,"bar",made,"Bar"),
		"and is renamed by any");
	if((r=f2fs_fscrypt_key_remove(fs->userdata,key_id))||!ct_shown_name(root,made->ino,name)){
		check(false,"show a name without its key");
		goto out;
	}
	strlcpy(other,name,sizeof(other));
	while(other[at]&&!isalpha((unsigned char)other[at]))at++;
	other[at]^=0x20;
	if(!name[at]||(r=file_lookup(root,&coded,name,FILE_PATH))){
		check(false,"open a file by its name without the key");
		goto out;
	}
	check(!strcmp(coded->dentry->name,name)&&file_lookup(root,&gone,other,FILE_PATH)==ENOENT,
		"without the key the case of a name counts");
	check(file_remove_at(coded,root,other)==ENOENT&&file_rename_at(coded,root,other,root,"baz",0)==ENOENT&&
		dentry_named(coded->dentry,root->dentry,name),
		"so another case of it is not the name of the file");
	check(!file_remove_at(coded,root,name)&&file_lookup(root,&gone,name,FILE_PATH)==ENOENT,
		"and the file is removed by the name it is shown by");
out:
	file_unref(gone);
	file_unref(coded);
	file_unref(made);
	ct_unmount(&fs,&root,NULL);
	if(g){ct_disk_fini(g);free(g);}
	#undef check
}

static int f2fs_crypt_selftest(void){
	unsigned passed=0,failed=0;
	uint8_t sw_key[64],wrapped_raw[68],key_id[FSCRYPT_KEY_IDENTIFIER_SIZE];
	blk_crypto_key hw_key={0};
	for(unsigned i=0;i<sizeof(sw_key);i++)sw_key[i]=(uint8_t)(i*5U+11U);
	for(unsigned i=0;i<sizeof(wrapped_raw);i++)wrapped_raw[i]=(uint8_t)(i*7U+3U);
	if(fscrypt_key_identifier(sw_key,sizeof(sw_key),key_id)||
	   blk_crypto_init_key(&hw_key,wrapped_raw,sizeof(wrapped_raw),
		BLK_CRYPTO_KEY_TYPE_HW_WRAPPED,BLK_ENCRYPTION_MODE_AES_256_XTS,
		8U,F2FS_BLOCK_SIZE)){
		log_error("FAIL: initialize f2fs-crypt selftest keys");
		return EIO;
	}
	ct_test_tail_zeroing(false,sw_key,&hw_key,key_id,&passed,&failed);
	ct_test_tail_zeroing(true,sw_key,&hw_key,key_id,&passed,&failed);
	ct_test_eio_points(false,sw_key,&hw_key,key_id,&passed,&failed);
	ct_test_eio_points(true,sw_key,&hw_key,key_id,&passed,&failed);
	ct_test_key_remove_stress(false,sw_key,&hw_key,key_id,&passed,&failed);
	ct_test_key_remove_stress(true,sw_key,&hw_key,key_id,&passed,&failed);
	ct_test_casefold_names(key_id,&passed,&failed);
	ct_test_casefold_encrypted(sw_key,key_id,&passed,&failed);
	crypto_memzero(&hw_key,sizeof(hw_key));
	crypto_memzero(sw_key,sizeof(sw_key));
	crypto_memzero(wrapped_raw,sizeof(wrapped_raw));
	log_info("=== F2FS encrypted tail/EIO/key-remove self test: %u passed, %u failed ===",
		passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(f2fs_crypt,"f2fs-crypt",
	"F2FS encrypted tail-zeroing, write EIO injection, and key-remove concurrency",
	f2fs_crypt_selftest,SELFTEST_DEFAULT);
