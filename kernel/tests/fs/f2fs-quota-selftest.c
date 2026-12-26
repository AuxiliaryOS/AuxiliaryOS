/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Self-contained F2FS read-only quota selftest (Task 240 Phase 1):
 *  - real mkfs.f2fs 1.17.0 (-O extra_attr,inode_checksum,flexible_inline_xattr,
 *    quota,project_quota,lost_found,sb_checksum -R 0:0) extracted qf_ino[0..2]
 *    fixture with byte-exact CRC32 verification
 *  - multi-ID shared leaf data block, ID 0 dummy-nonzero encoding, doubly-linked
 *    dqi_free_blk and dqi_free_entry lists, and non-zero i_projid accounting
 *  - untrusted-disk negative matrix (bad magic/version/flags/blocks, cycles,
 *    shared internal blocks, refcount/path/duplicate/freelist/inode faults)
 *  - Tier B accounting drift detection (inode/space/missing-ID/projid)
 *  - RO mount non-regression on corrupt quota files & RW gate preservation
 */

#include "../../fs/f2fs/f2fs.h"
#include <kernel/core/log.h>
#include <kernel/core/spinlock.h>
#include <kernel/storage/block.h>
#include <kernel/tests/selftest.h>
#include <stdc/crc.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define QT_CP_BLK 512U
#define QT_SIT_BLK 1536U
#define QT_NAT_BLK 2560U
#define QT_SSA_BLK 3584U
#define QT_MAIN_BLK 4096U
#define QT_MAIN_SEGS 6U
#define QT_BLOCKS 7168U
#define QT_DATA_BASE QT_MAIN_BLK
#define QT_NODE_SEG 3U
#define QT_NODE_BASE (QT_MAIN_BLK+QT_NODE_SEG*F2FS_BLOCKS_PER_SEG)
#define QT_MAX_PAGES 64U

#define QT_INO_ROOT 3U
#define QT_INO_USR 4U
#define QT_INO_GRP 5U
#define QT_INO_PRJ 6U
#define QT_INO_LF 7U
#define QT_INO_EXTRA 8U

#define QT_MAGIC_USR 0xd9c01f11U
#define QT_MAGIC_GRP 0xd9c01927U
#define QT_MAGIC_PRJ 0xd9c03f14U

typedef struct qt_page{
	uint32_t block;
	uint8_t data[F2FS_BLOCK_SIZE];
}qt_page;

typedef struct qt_disk{
	gendisk disk;
	request_queue queue;
	spinlock lock;
	uint8_t zero[F2FS_BLOCK_SIZE];
	qt_page*pages;
	unsigned page_count,page_cap;
}qt_disk;

typedef struct qt_u32_patch{
	uint32_t offset;
	uint32_t value;
}qt_u32_patch;

static const uint8_t qt_uuid[16]={
	0x61,0x72,0x83,0x94,0xa5,0xb6,0xc7,0xd8,
	0xe9,0xfa,0x0b,0x1c,0x2d,0x3e,0x4f,0x50,
};

/*
 * Real mkfs.f2fs 1.17.0 fixture generated with:
 *   truncate -s 64M quota-exact-fixture.img
 *   mkfs.f2fs -f -r -R 0:0 -l quota-ro \
 *     -O extra_attr,inode_checksum,flexible_inline_xattr,quota,project_quota,lost_found,sb_checksum \
 *     quota-exact-fixture.img
 * Verified clean by `fsck.f2fs --dry-run quota-exact-fixture.img` (rc=0).
 * Each quota inode is 6144 bytes (6 x 1024B quota blocks) accounting for root
 * (ino=3, i_blocks=2) + lost+found (ino=7, i_blocks=2) => curinodes=2, curspace=8192.
 */
static const qt_u32_patch qt_mkfs_common_patches[]={
	{4U,1U},       /* dqh_version = 1 (vfsv1 / v2r1) */
	{8U,604800U},  /* dqi_bgrace = 7d */
	{12U,604800U}, /* dqi_igrace = 7d */
	{20U,6U},      /* dqi_blocks = 6 */
	{28U,5U},      /* dqi_free_entry = 5 */
	{1024U,2U},    /* qblk 1 [0] -> qblk 2 */
	{2048U,3U},    /* qblk 2 [0] -> qblk 3 */
	{3072U,4U},    /* qblk 3 [0] -> qblk 4 */
	{4096U,5U},    /* qblk 4 [0] -> qblk 5 */
	{5128U,1U},    /* qblk 5 dqdh_entries = 1 */
	{5160U,2U},    /* qblk 5 entry[0].dqb_curinodes = 2 */
	{5184U,8192U}, /* qblk 5 entry[0].dqb_curspace = 8192 */
};

static const uint32_t qt_mkfs_magics[F2FS_MAX_QUOTAS]={
	QT_MAGIC_USR,QT_MAGIC_GRP,QT_MAGIC_PRJ,
};

static const uint32_t qt_mkfs_crc32[F2FS_MAX_QUOTAS]={
	0x0e32d139U,0x8cae92caU,0x58724201U,
};

static void qt_le16(void*p,uint16_t v){
	uint8_t*b=p;
	b[0]=(uint8_t)v;
	b[1]=(uint8_t)(v>>8);
}

static void qt_le32(void*p,uint32_t v){
	uint8_t*b=p;
	for(unsigned i=0;i<4U;i++)b[i]=(uint8_t)(v>>(i*8U));
}

static void qt_le64(void*p,uint64_t v){
	qt_le32(p,(uint32_t)v);
	qt_le32((uint8_t*)p+4U,(uint32_t)(v>>32));
}

static uint8_t*qt_page_get(qt_disk*g,uint32_t block,bool create){
	for(unsigned i=0;i<g->page_count;i++)
		if(g->pages[i].block==block)return g->pages[i].data;
	if(!create||g->page_count>=g->page_cap)return NULL;
	qt_page*p=&g->pages[g->page_count++];
	p->block=block;
	memzero(p->data,sizeof(p->data));
	return p->data;
}

static int qt_submit(gendisk*disk,bio*b){
	qt_disk*g=disk?disk->private:NULL;
	int r=0;
	if(!g||!b)return EINVAL;
	if(b->op!=BIO_READ){bio_endio(b,EROFS);return 0;}
	uint64_t offset=b->sector*512U;
	for(size_t i=0;i<b->vec_count&&!r;i++){
		uint8_t*dst=b->vecs[i].data;
		size_t done=0;
		while(done<b->vecs[i].len&&!r){
			uint64_t block=offset/F2FS_BLOCK_SIZE;
			size_t inside=(size_t)(offset%F2FS_BLOCK_SIZE);
			size_t chunk=MIN(b->vecs[i].len-done,(size_t)F2FS_BLOCK_SIZE-inside);
			if(block>=QT_BLOCKS){r=EIO;break;}
			const uint8_t*src=qt_page_get(g,(uint32_t)block,false);
			if(!src)src=g->zero;
			memcpy(dst+done,src+inside,chunk);
			offset+=chunk;
			done+=chunk;
		}
	}
	bio_endio(b,r);
	return 0;
}

static const block_device_operations qt_ops={
	.submit=qt_submit,
};

static void qt_sit_mark(qt_disk*g,uint32_t phys_block,unsigned log_type){
	if(phys_block<QT_MAIN_BLK||phys_block>=QT_BLOCKS)return;
	uint32_t rel=phys_block-QT_MAIN_BLK;
	uint32_t seg=rel/F2FS_BLOCKS_PER_SEG;
	uint32_t off=rel%F2FS_BLOCKS_PER_SEG;
	uint8_t*sit=qt_page_get(g,QT_SIT_BLK,true);
	if(!sit)return;
	uint8_t*e=sit+seg*F2FS_SIT_ENTRY_SIZE;
	uint8_t mask=(uint8_t)(0x80U>>(off&7U));
	if(!(e[2U+off/8U]&mask)){
		e[2U+off/8U]|=mask;
		uint16_t cur=optical_le16(e);
		uint16_t vblocks=(uint16_t)((cur&F2FS_SIT_VBLOCKS_MASK)+1U);
		qt_le16(e,(uint16_t)((log_type<<10)|vblocks));
	}
}

static void qt_nat_set(qt_disk*g,uint32_t nid,uint32_t ino,uint32_t phys_block){
	uint8_t*nat=qt_page_get(g,QT_NAT_BLK,true);
	if(!nat||nid>=F2FS_NAT_ENTRY_PER_BLOCK)return;
	size_t off=(size_t)nid*F2FS_NAT_ENTRY_SIZE;
	nat[off]=0;
	qt_le32(nat+off+1U,ino);
	qt_le32(nat+off+5U,phys_block);
}

static void qt_inode_stamp_checksum(uint8_t*raw){
	uint32_t seed=f2fs_crc32(0xffffffffU,qt_uuid,sizeof(qt_uuid));
	uint32_t dummy=0;
	uint32_t c=f2fs_crc32(seed,raw+F2FS_NODE_FOOTER_OFFSET+4U,sizeof(uint32_t));
	c=f2fs_crc32(c,raw+68U,sizeof(uint32_t));
	c=f2fs_crc32(c,raw,368U);
	c=f2fs_crc32(c,&dummy,sizeof(dummy));
	c=f2fs_crc32(c,raw+372U,F2FS_BLOCK_SIZE-372U);
	qt_le32(raw+368U,c);
}

static uint8_t*qt_setup_inode(qt_disk*g,uint32_t ino,uint32_t node_blk,
	uint16_t mode,uint32_t uid,uint32_t gid,uint32_t projid,
	uint64_t size,uint64_t i_blocks,uint32_t flags,uint8_t inline_flags,
	const uint32_t*data_blks,unsigned data_blk_count){
	uint8_t*raw=qt_page_get(g,node_blk,true);
	if(!raw)return NULL;
	memzero(raw,F2FS_BLOCK_SIZE);
	qt_le16(raw+0U,mode);
	raw[2]=0;
	raw[3]=inline_flags;
	qt_le32(raw+4U,uid);
	qt_le32(raw+8U,gid);
	qt_le32(raw+12U,S_ISDIR(mode)?2U:1U);
	qt_le64(raw+16U,size);
	qt_le64(raw+24U,i_blocks);
	qt_le32(raw+80U,flags);
	uint32_t extra_bytes=0;
	if(inline_flags&F2FS_EXTRA_ATTR){
		extra_bytes=12U;
		qt_le16(raw+F2FS_INODE_ADDR_OFFSET,(uint16_t)extra_bytes);
		qt_le16(raw+362U,0);
		qt_le32(raw+364U,projid);
	}
	for(unsigned i=0;i<data_blk_count;i++){
		qt_le32(raw+F2FS_INODE_ADDR_OFFSET+extra_bytes+i*4U,data_blks[i]);
		if(data_blks[i]>=QT_MAIN_BLK&&data_blks[i]<QT_BLOCKS)
			qt_sit_mark(g,data_blks[i],0U);
	}
	qt_le32(raw+F2FS_NODE_FOOTER_OFFSET,ino);
	qt_le32(raw+F2FS_NODE_FOOTER_OFFSET+4U,ino);
	qt_le32(raw+F2FS_NODE_FOOTER_OFFSET+8U,0);
	if(inline_flags&F2FS_EXTRA_ATTR)qt_inode_stamp_checksum(raw);
	qt_nat_set(g,ino,ino,node_blk);
	qt_sit_mark(g,node_blk,3U);
	return raw;
}

static void qt_write_super(qt_disk*g,uint32_t feature,const uint32_t qf_ino[F2FS_MAX_QUOTAS]){
	uint8_t*p0=qt_page_get(g,0,true);
	uint8_t*p1=qt_page_get(g,1,true);
	if(!p0||!p1)return;
	memzero(p0,F2FS_BLOCK_SIZE);
	uint8_t*s=p0+F2FS_SUPER_OFFSET;
	qt_le32(s+0U,F2FS_MAGIC);
	qt_le32(s+8U,9U);qt_le32(s+12U,3U);qt_le32(s+16U,12U);qt_le32(s+20U,9U);
	qt_le32(s+24U,1U);qt_le32(s+28U,1U);qt_le64(s+36U,QT_BLOCKS);
	qt_le32(s+44U,QT_MAIN_SEGS);qt_le32(s+48U,13U);qt_le32(s+52U,2U);
	qt_le32(s+56U,2U);qt_le32(s+60U,2U);qt_le32(s+64U,1U);qt_le32(s+68U,QT_MAIN_SEGS);
	qt_le32(s+72U,QT_CP_BLK);qt_le32(s+76U,QT_CP_BLK);
	qt_le32(s+80U,QT_SIT_BLK);qt_le32(s+84U,QT_NAT_BLK);
	qt_le32(s+88U,QT_SSA_BLK);qt_le32(s+92U,QT_MAIN_BLK);
	qt_le32(s+96U,QT_INO_ROOT);qt_le32(s+100U,1U);qt_le32(s+104U,2U);
	memcpy(s+108U,qt_uuid,sizeof(qt_uuid));
	qt_le32(s+2180U,feature);
	for(unsigned i=0;i<F2FS_MAX_QUOTAS;i++)
		qt_le32(s+F2FS_SUPER_QUOTA_OFFSET+i*4U,qf_ino[i]);
	qt_le32(s+32U,F2FS_SUPER_CRC_OFFSET);
	qt_le32(s+F2FS_SUPER_CRC_OFFSET,f2fs_crc32(F2FS_MAGIC,s,F2FS_SUPER_CRC_OFFSET));
	memcpy(p1,p0,F2FS_BLOCK_SIZE);
}

static void qt_write_cp(qt_disk*g,uint32_t cp_flags){
	uint8_t*cp=qt_page_get(g,QT_CP_BLK,true);
	uint8_t*cp_end=qt_page_get(g,QT_CP_BLK+7U,true);
	if(!cp||!cp_end)return;
	memzero(cp,F2FS_BLOCK_SIZE);
	qt_le64(cp+0U,1U);
	qt_le64(cp+8U,512U);
	qt_le64(cp+16U,13U);
	qt_le32(cp+28U,5U);
	qt_le32(cp+132U,cp_flags);
	qt_le32(cp+136U,8U);
	qt_le32(cp+140U,1U);
	qt_le32(cp+144U,5U);
	qt_le32(cp+148U,5U);
	qt_le32(cp+152U,6U);
	qt_le32(cp+156U,64U);
	qt_le32(cp+160U,64U);
	qt_le32(cp+164U,F2FS_CP_CHECKSUM);
	qt_le32(cp+F2FS_CP_CHECKSUM,f2fs_crc32(F2FS_MAGIC,cp,F2FS_CP_CHECKSUM));
	memcpy(cp_end,cp,F2FS_BLOCK_SIZE);
	/* Mirror into CP2 with lower version so CP1 wins. */
	uint8_t*cp2=qt_page_get(g,QT_CP_BLK+512U,true);
	uint8_t*cp2_end=qt_page_get(g,QT_CP_BLK+512U+7U,true);
	if(cp2&&cp2_end){
		memcpy(cp2,cp,F2FS_BLOCK_SIZE);
		memcpy(cp2_end,cp,F2FS_BLOCK_SIZE);
	}
}

static int qt_disk_init_base(qt_disk*g){
	memzero(g,sizeof(*g));
	spinlock_init(&g->lock);
	g->page_cap=QT_MAX_PAGES;
	g->pages=zalloc(g->page_cap*sizeof(*g->pages));
	if(!g->pages)return ENOMEM;

	blk_queue_init(&g->queue);
	g->disk=(gendisk){
		.capacity=(uint64_t)QT_BLOCKS*(F2FS_BLOCK_SIZE/512U),
		.logical_block_size=F2FS_BLOCK_SIZE,
		.registered=true,
		.queue=&g->queue,
		.ops=&qt_ops,
		.private=g,
	};
	spinlock_init(&g->disk.claim_lock);
	spinlock_init(&g->disk.lifetime_lock);
	return 0;
}

static void qt_disk_fini(qt_disk*g){
	if(!g)return;
	if(g->pages){
		f2fs_free(g->pages,g->page_cap*sizeof(*g->pages));
		g->pages=NULL;
	}
}

static int qt_build_mkfs_image(qt_disk*g){
	static const uint32_t qf_ino[F2FS_MAX_QUOTAS]={QT_INO_USR,QT_INO_GRP,QT_INO_PRJ};
	uint32_t feature=F2FS_FEATURE_EXTRA_ATTR|F2FS_FEATURE_PRJQUOTA|
		F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_FLEXIBLE_INLINE_XATTR|
		F2FS_FEATURE_QUOTA_INO|F2FS_FEATURE_LOST_FOUND|F2FS_FEATURE_SB_CHKSUM;
	int r=qt_disk_init_base(g);
	if(r)return r;
	qt_write_super(g,feature,qf_ino);
	qt_write_cp(g,F2FS_CP_UMOUNT);

	/* Root (ino 3) and lost+found (ino 7): both uid=0, gid=0, projid=0, i_blocks=2. */
	uint32_t root_data=QT_DATA_BASE+0U;
	uint32_t lf_data=QT_DATA_BASE+1U;
	(void)qt_page_get(g,root_data,true);
	(void)qt_page_get(g,lf_data,true);
	if(!qt_setup_inode(g,QT_INO_ROOT,QT_NODE_BASE+0U,S_IFDIR|0755U,0,0,0,
		F2FS_BLOCK_SIZE,2U,0,F2FS_EXTRA_ATTR,&root_data,1U))return ENOMEM;
	if(!qt_setup_inode(g,QT_INO_LF,QT_NODE_BASE+4U,S_IFDIR|0700U,0,0,0,
		F2FS_BLOCK_SIZE,2U,0,F2FS_EXTRA_ATTR,&lf_data,1U))return ENOMEM;

	/* Reconstruct exact 6144-byte mkfs.f2fs 1.17.0 quota files in 2 blocks each. */
	for(unsigned t=0;t<F2FS_MAX_QUOTAS;t++){
		uint32_t blks[2]={QT_DATA_BASE+2U+t*2U,QT_DATA_BASE+3U+t*2U};
		uint8_t*p0=qt_page_get(g,blks[0],true);
		uint8_t*p1=qt_page_get(g,blks[1],true);
		if(!p0||!p1)return ENOMEM;
		qt_le32(p0+0U,qt_mkfs_magics[t]);
		for(size_t i=0;i<sizeof(qt_mkfs_common_patches)/sizeof(qt_mkfs_common_patches[0]);i++){
			uint32_t off=qt_mkfs_common_patches[i].offset;
			uint32_t val=qt_mkfs_common_patches[i].value;
			if(off<F2FS_BLOCK_SIZE)qt_le32(p0+off,val);
			else qt_le32(p1+(off-F2FS_BLOCK_SIZE),val);
		}
		/* Verify byte-exact IEEE CRC32 against real mkfs.f2fs 1.17.0 output. */
		uint32_t crc=crc32_update(0U,p0,F2FS_BLOCK_SIZE);
		crc=crc32_update(crc,p1,6144U-F2FS_BLOCK_SIZE);
		if(crc!=qt_mkfs_crc32[t])return EBADMSG;
		if(!qt_setup_inode(g,qf_ino[t],QT_NODE_BASE+1U+t,S_IFREG|0600U,0,0,0,
			6144U,3U,0x90U,F2FS_EXTRA_ATTR,blks,2U))return ENOMEM;
	}
	return 0;
}

static int qt_mount(qt_disk*g,bool readonly,filesystem**fs_out,file**root_out){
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
	strlcpy(fs->mount_options,readonly?"ro":"rw",sizeof(fs->mount_options));
	root->fs=filesystem_ref(fs);
	root->flags=readonly?FILE_READ:FILE_RW;
	root->type=FILE_FOLDER;
	int r=fs->drv->fs_mount(fs,root);
	if(r){
		file_unref(root);
		filesystem_unref(fs);
		return r;
	}
	*fs_out=fs;
	*root_out=root;
	return 0;
}

static void qt_unmount(filesystem**fs,file**root){
	if(root&&*root){file_unref(*root);*root=NULL;}
	if(fs&&*fs){filesystem_unref(*fs);*fs=NULL;}
}

static uint8_t*qt_qblk_ptr(qt_disk*g,uint32_t base_f2fs_blk,uint32_t qblk){
	uint8_t*p=qt_page_get(g,base_f2fs_blk+(qblk>>2),true);
	return p?p+(qblk&3U)*F2FS_QUOTA_BLKSIZE:NULL;
}

static void qt_put_entry(uint8_t*qblk_buf,unsigned slot,uint32_t id,
	uint64_t curinodes,uint64_t curspace,uint64_t bhard,uint64_t itime){
	uint8_t*rec=qblk_buf+16U+(size_t)slot*72U;
	memzero(rec,72U);
	qt_le32(rec+0U,id);
	qt_le32(rec+4U,0);
	qt_le64(rec+24U,curinodes);
	qt_le64(rec+32U,bhard);
	qt_le64(rec+48U,curspace);
	qt_le64(rec+64U,itime);
}

static void qt_test_mkfs_fixture(unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (mkfs): %s",w);}}while(0)
	qt_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL;
	if(!g){check(false,"allocate mkfs fixture disk");goto out;}
	check(!qt_build_mkfs_image(g),"reconstruct byte-exact mkfs.f2fs 1.17.0 quota image with CRC32 match");
	int r=qt_mount(g,true,&fs,&root);
	check(!r,"mount real mkfs.f2fs quota image RO");
	if(r)goto out;

	f2fs_quota_state state={0};
	r=f2fs_quota_verify_volume(fs->userdata,&state);
	check(!r&&state.enabled&&state.verified,
		"Tier A verifies all 3 real mkfs.f2fs quota files (USR/GRP/PRJ)");
	for(unsigned t=0;t<F2FS_MAX_QUOTAS;t++){
		check(state.files[t].present&&state.files[t].verified&&
			state.files[t].dqi_blocks==6U&&state.files[t].dqi_free_entry==5U&&
			state.files[t].dqi_free_blk==0U&&state.files[t].entry_count==1U,
			"parsed real mkfs.f2fs dqinfo matches dqi_blocks=6 free_entry=5 entries=1");
		f2fs_quota_entry e={0};
		r=f2fs_quota_lookup(fs->userdata,(f2fs_quota_type)t,0U,&e);
		check(!r&&e.id==0U&&e.curinodes==2U&&e.curspace==8192U,
			"lookup id=0 returns curinodes=2 curspace=8192");
		r=f2fs_quota_lookup(fs->userdata,(f2fs_quota_type)t,1000U,&e);
		check(r==ENOENT,"lookup absent id=1000 returns ENOENT");
	}
	check(!f2fs_quota_verify_accounting(fs->userdata),
		"Tier B accounting cross-check matches real mkfs.f2fs root+lost+found");

	qt_unmount(&fs,&root);
	/* Phase 1 must keep writable quota features gated off. */
	r=qt_mount(g,false,&fs,&root);
	check(r==EROFS,"RW mount of F2FS_FEATURE_QUOTA_INO volume remains rejected with EROFS in Phase 1");
out:
	qt_unmount(&fs,&root);
	if(g){qt_disk_fini(g);free(g);}
	#undef check
}

/*
 * Build a multi-ID USR quota file with:
 *  - Shared leaf data block (qblk 11) holding 3 distinct IDs:
 *      id=0 (dummy nonzero itime=1, curinodes=0, curspace=0)
 *      id=1000 (0x000003e8, curinodes=1, curspace=4096)
 *      id=0x01020304 (curinodes=1, curspace=8192)
 *  - Second data block (qblk 12) holding id=0x01020305 (curinodes=1, curspace=4096)
 *  - Doubly-linked dqi_free_entry: 11 <-> 12
 *  - Doubly-linked dqi_free_blk:   13 <-> 14
 * Total dqi_blocks = 15 (4 F2FS blocks = 16384 bytes).
 */
static void qt_test_complex_valid(unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (complex): %s",w);}}while(0)
	qt_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL;
	if(!g||qt_disk_init_base(g)){check(false,"init complex quota disk");goto out;}

	static const uint32_t qf_ino[F2FS_MAX_QUOTAS]={QT_INO_USR,0,QT_INO_PRJ};
	uint32_t feature=F2FS_FEATURE_EXTRA_ATTR|F2FS_FEATURE_PRJQUOTA|
		F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_QUOTA_INO|F2FS_FEATURE_SB_CHKSUM;
	qt_write_super(g,feature,qf_ino);
	qt_write_cp(g,F2FS_CP_UMOUNT);

	/* Three accounted inodes:
	 *  root (ino 3):  uid=1000,       projid=0,  i_blocks=2 (4096B)
	 *  lf   (ino 7):  uid=0x01020304, projid=42, i_blocks=3 (8192B)
	 *  extra(ino 8):  uid=0x01020305, projid=42, i_blocks=2 (4096B) */
	uint32_t d_root=QT_DATA_BASE+0U;
	uint32_t d_lf[2]={QT_DATA_BASE+1U,QT_DATA_BASE+2U};
	uint32_t d_ex=QT_DATA_BASE+3U;
	(void)qt_page_get(g,d_root,true);
	(void)qt_page_get(g,d_lf[0],true);
	(void)qt_page_get(g,d_lf[1],true);
	(void)qt_page_get(g,d_ex,true);
	(void)qt_setup_inode(g,QT_INO_ROOT,QT_NODE_BASE+0U,S_IFDIR|0755U,
		1000U,0,0U,F2FS_BLOCK_SIZE,2U,0,F2FS_EXTRA_ATTR,&d_root,1U);
	(void)qt_setup_inode(g,QT_INO_LF,QT_NODE_BASE+4U,S_IFREG|0644U,
		0x01020304U,0,42U,8192U,3U,0,F2FS_EXTRA_ATTR,d_lf,2U);
	(void)qt_setup_inode(g,QT_INO_EXTRA,QT_NODE_BASE+5U,S_IFREG|0644U,
		0x01020305U,0,42U,4096U,2U,0,F2FS_EXTRA_ATTR,&d_ex,1U);

	/* USR quota file at QT_DATA_BASE + 8..11 (15 qblks, 16384B):
	 *  qblk 0: header (dqi_blocks=15, free_blk=13, free_entry=11)
	 *  qblk 1 (d0): [0]->2, [1]->6
	 *  qblk 2 (d1): [0]->3
	 *  qblk 3 (d2): [0]->4, [3]->5
	 *  qblk 4 (d3): [0]->11 (id 0)
	 *  qblk 5 (d3): [232]->11 (id 1000 = 0x000003e8)
	 *  qblk 6 (d1): [2]->7
	 *  qblk 7 (d2): [3]->8
	 *  qblk 8 (d3): [4]->11 (id 0x01020304), [5]->12 (id 0x01020305)
	 *  qblk 9, 10: unused? No, keep contiguous 0..12! Let's pack tightly:
	 *    d0=1, d1={2,5}, d2={3,6}, d3={4,7,8}, data={9,10}, free={11,12} -> 13 qblks! */
	uint32_t u_base=QT_DATA_BASE+8U;
	uint32_t u_blks[4]={u_base,u_base+1U,u_base+2U,u_base+3U};
	uint8_t*q0=qt_qblk_ptr(g,u_base,0);
	qt_le32(q0+0U,QT_MAGIC_USR);
	qt_le32(q0+4U,1U);
	qt_le32(q0+8U,604800U);
	qt_le32(q0+12U,604800U);
	qt_le32(q0+16U,0x0001U); /* DQF_ROOT_SQUASH allowed */
	qt_le32(q0+20U,13U);     /* dqi_blocks */
	qt_le32(q0+24U,11U);     /* dqi_free_blk: 11 <-> 12 */
	qt_le32(q0+28U,9U);      /* dqi_free_entry: 9 <-> 10 */

	qt_le32(qt_qblk_ptr(g,u_base,1U)+0U*4U,2U);
	qt_le32(qt_qblk_ptr(g,u_base,1U)+1U*4U,5U);
	qt_le32(qt_qblk_ptr(g,u_base,2U)+0U*4U,3U);
	qt_le32(qt_qblk_ptr(g,u_base,3U)+0U*4U,4U);
	qt_le32(qt_qblk_ptr(g,u_base,3U)+3U*4U,7U);
	qt_le32(qt_qblk_ptr(g,u_base,4U)+0U*4U,9U);    /* id=0 -> data blk 9 */
	qt_le32(qt_qblk_ptr(g,u_base,7U)+232U*4U,9U);  /* id=1000 -> shared data blk 9 */
	qt_le32(qt_qblk_ptr(g,u_base,5U)+2U*4U,6U);
	qt_le32(qt_qblk_ptr(g,u_base,6U)+3U*4U,8U);
	qt_le32(qt_qblk_ptr(g,u_base,8U)+4U*4U,9U);    /* id=0x01020304 -> shared data blk 9 */
	qt_le32(qt_qblk_ptr(g,u_base,8U)+5U*4U,10U);   /* id=0x01020305 -> data blk 10 */

	/* Data blk 9 (3 entries, shared by 3 distinct depth-3 paths): next_free=10, prev_free=0 */
	uint8_t*q9=qt_qblk_ptr(g,u_base,9U);
	qt_le32(q9+0U,10U);
	qt_le32(q9+4U,0U);
	qt_le16(q9+8U,3U);
	qt_put_entry(q9,0U,0U,0U,0U,0U,1U); /* ID 0 dummy nonzero encoding */
	qt_put_entry(q9,4U,1000U,1U,4096U,0U,0U);
	qt_put_entry(q9,13U,0x01020304U,1U,8192U,0U,0U);

	/* Data blk 10 (1 entry): next_free=0, prev_free=9 */
	uint8_t*q10=qt_qblk_ptr(g,u_base,10U);
	qt_le32(q10+0U,0U);
	qt_le32(q10+4U,9U);
	qt_le16(q10+8U,1U);
	qt_put_entry(q10,2U,0x01020305U,1U,4096U,0U,0U);

	/* Free blks 11 <-> 12 (entries=0, with legal non-zero stale record payload
	 * left behind by Linux put_free_dqblk()). */
	uint8_t*q11=qt_qblk_ptr(g,u_base,11U);
	qt_le32(q11+0U,12U);
	qt_le32(q11+4U,0U);
	qt_put_entry(q11,0U,7777U,3U,12288U,0U,0U);
	uint8_t*q12=qt_qblk_ptr(g,u_base,12U);
	qt_le32(q12+0U,0U);
	qt_le32(q12+4U,11U);
	memset(q12+16U,0xa5,72U);

	(void)qt_setup_inode(g,QT_INO_USR,QT_NODE_BASE+1U,S_IFREG|0600U,0,0,0,
		13U*F2FS_QUOTA_BLKSIZE,5U,0x90U,F2FS_EXTRA_ATTR,u_blks,4U);

	/* PRJ quota file at QT_DATA_BASE + 16..17 (6 qblks):
	 *  shared data blk 5 holds projid=0 (1 inode, 4096B) and projid=42 (2 inodes, 12288B). */
	uint32_t p_base=QT_DATA_BASE+16U;
	uint32_t p_blks[2]={p_base,p_base+1U};
	uint8_t*pq0=qt_qblk_ptr(g,p_base,0);
	qt_le32(pq0+0U,QT_MAGIC_PRJ);
	qt_le32(pq0+4U,1U);
	qt_le32(pq0+20U,6U);
	qt_le32(pq0+28U,5U);
	qt_le32(qt_qblk_ptr(g,p_base,1U)+0U*4U,2U);
	qt_le32(qt_qblk_ptr(g,p_base,2U)+0U*4U,3U);
	qt_le32(qt_qblk_ptr(g,p_base,3U)+0U*4U,4U);
	qt_le32(qt_qblk_ptr(g,p_base,4U)+0U*4U,5U);
	qt_le32(qt_qblk_ptr(g,p_base,4U)+42U*4U,5U);
	uint8_t*pq5=qt_qblk_ptr(g,p_base,5U);
	qt_le16(pq5+8U,2U);
	qt_put_entry(pq5,0U,0U,1U,4096U,0U,0U);
	qt_put_entry(pq5,1U,42U,2U,12288U,0U,0U);
	(void)qt_setup_inode(g,QT_INO_PRJ,QT_NODE_BASE+3U,S_IFREG|0600U,0,0,0,
		6U*F2FS_QUOTA_BLKSIZE,3U,0x90U,F2FS_EXTRA_ATTR,p_blks,2U);

	int r=qt_mount(g,true,&fs,&root);
	check(!r,"mount complex multi-ID quota image RO");
	if(r)goto out;

	f2fs_quota_state state={0};
	r=f2fs_quota_verify_volume(fs->userdata,&state);
	check(!r&&state.enabled&&state.verified&&
		state.files[F2FS_QUOTA_USR].entry_count==4U&&
		!state.files[F2FS_QUOTA_GRP].present&&
		state.files[F2FS_QUOTA_PRJ].entry_count==2U,
		"Tier A accepts shared leaf data block, ID 0 dummy nonzero, and doubly-linked free lists");

	f2fs_quota_entry e={0};
	check(!f2fs_quota_lookup(fs->userdata,F2FS_QUOTA_USR,0U,&e)&&
		e.curinodes==0U&&e.curspace==0U&&e.itime==1U,
		"lookup ID 0 dummy nonzero entry succeeds");
	check(!f2fs_quota_lookup(fs->userdata,F2FS_QUOTA_USR,1000U,&e)&&
		e.curinodes==1U&&e.curspace==4096U,
		"lookup ID 1000 in shared data block succeeds");
	check(!f2fs_quota_lookup(fs->userdata,F2FS_QUOTA_USR,0x01020304U,&e)&&
		e.curinodes==1U&&e.curspace==8192U,
		"lookup multi-byte ID 0x01020304 in shared data block succeeds");
	check(!f2fs_quota_lookup(fs->userdata,F2FS_QUOTA_USR,0x01020305U,&e)&&
		e.curinodes==1U&&e.curspace==4096U,
		"lookup ID 0x01020305 in second data block succeeds");
	check(!f2fs_quota_lookup(fs->userdata,F2FS_QUOTA_PRJ,42U,&e)&&
		e.curinodes==2U&&e.curspace==12288U,
		"lookup non-zero PRJ id=42 succeeds");
	check(f2fs_quota_lookup(fs->userdata,F2FS_QUOTA_USR,9999U,&e)==ENOENT,
		"lookup missing ID returns ENOENT");
	check(!f2fs_quota_verify_accounting(fs->userdata),
		"Tier B accounting cross-check passes with multi-ID USR and non-zero i_projid PRJ");
out:
	qt_unmount(&fs,&root);
	if(g){qt_disk_fini(g);free(g);}
	#undef check
}

static int qt_run_mutated_verify(void(*mutate)(qt_disk*g,void*ctx),void*ctx,
	bool accounting){
	qt_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL;
	int r=ENOMEM;
	if(!g||qt_build_mkfs_image(g))goto out;
	if(mutate)mutate(g,ctx);
	r=qt_mount(g,true,&fs,&root);
	if(r)goto out;
	r=accounting?f2fs_quota_verify_accounting(fs->userdata):
		f2fs_quota_verify_volume(fs->userdata,NULL);
out:
	qt_unmount(&fs,&root);
	if(g){qt_disk_fini(g);free(g);}
	return r;
}

typedef enum qt_fault_id{
	QF_BAD_MAGIC,
	QF_VER_V2R0,
	QF_VER_BAD,
	QF_BAD_DQI_FLAGS,
	QF_BLOCKS_ZERO,
	QF_BLOCKS_ONE,
	QF_BLOCKS_GT_SIZE,
	QF_BLOCKS_OVERFLOW,
	QF_CP_NEED_FSCK,
	QF_PRJ_NO_EXTRA_ATTR,
	QF_DUP_QF_INO,
	QF_QF_INO_IS_ROOT,
	QF_TREE_CYCLE,
	QF_SHARED_INTERNAL,
	QF_CHILD_OOB,
	QF_DATA_OVERLAPS_INTERNAL,
	QF_ENTRIES_GT_14,
	QF_ENTRIES_ZERO,
	QF_REFCOUNT_MISMATCH,
	QF_DB_PAD_NONZERO,
	QF_DQB_PAD_NONZERO,
	QF_PATH_ID_MISMATCH,
	QF_DUP_ID_IN_DATA,
	QF_FREE_BLK_OVERLAP_DATA,
	QF_FREE_BLK_CYCLE,
	QF_FREE_BLK_BAD_PREV,
	QF_FREE_BLK_NONZERO_ENTRIES,
	QF_FREE_ENTRY_FULL_14,
	QF_FREE_ENTRY_CYCLE,
	QF_FREE_ENTRY_BAD_PREV,
	QF_UNREACHABLE_BLOCK,
	QF_INODE_INLINE_DATA,
	QF_INODE_ENCRYPTED,
	QF_INODE_COMPRESSED,
	QF_INODE_NOT_REG,
	QF_INODE_BAD_CHKSUM,
	QF_INODE_SPARSE_HOLE,
	QF_INODE_COMPRESS_ADDR,
	QF_INODE_IBLOCKS_TOO_SMALL,
	QF_INODE_IBLOCKS_GT_VOLUME,
	QF_INODE_BAD_XATTR_NOFFSET,
	QF_EXT_PRJQUOTA_NO_QUOTA_INO,
	QF_ACCT_INODE_DRIFT,
	QF_ACCT_SPACE_DRIFT,
	QF_ACCT_MISSING_ID,
	QF_ACCT_PROJID_DRIFT,
	QF_ACCT_IBLOCKS_GT_VOLUME,
}qt_fault_id;

static void qt_apply_fault(qt_disk*g,void*ctx){
	qt_fault_id fault=*(const qt_fault_id*)ctx;
	uint32_t u_base=QT_DATA_BASE+2U; /* qf_ino[0] data blocks: u_base, u_base+1 */
	uint8_t*q0=qt_qblk_ptr(g,u_base,0U);
	uint8_t*q1=qt_qblk_ptr(g,u_base,1U);
	uint8_t*q3=qt_qblk_ptr(g,u_base,3U);
	uint8_t*q4=qt_qblk_ptr(g,u_base,4U);
	uint8_t*q5=qt_qblk_ptr(g,u_base,5U);
	uint8_t*ino_usr=qt_page_get(g,QT_NODE_BASE+1U,false);
	uint8_t*ino_lf=qt_page_get(g,QT_NODE_BASE+4U,false);

	switch(fault){
	case QF_BAD_MAGIC:
		qt_le32(q0+0U,0xdeadbeefU);
		break;
	case QF_VER_V2R0:
		qt_le32(q0+4U,0U);
		break;
	case QF_VER_BAD:
		qt_le32(q0+4U,2U);
		break;
	case QF_BAD_DQI_FLAGS:
		qt_le32(q0+16U,0x0002U);
		break;
	case QF_BLOCKS_ZERO:
		qt_le32(q0+20U,0U);
		break;
	case QF_BLOCKS_ONE:
		qt_le32(q0+20U,1U);
		break;
	case QF_BLOCKS_GT_SIZE:
		qt_le32(q0+20U,7U);
		break;
	case QF_BLOCKS_OVERFLOW:
		qt_le32(q0+20U,0xffffffffU);
		break;
	case QF_CP_NEED_FSCK:
		qt_write_cp(g,F2FS_CP_UMOUNT|F2FS_CP_QUOTA_NEED_FSCK);
		break;
	case QF_PRJ_NO_EXTRA_ATTR:{
		uint32_t qf[F2FS_MAX_QUOTAS]={QT_INO_USR,QT_INO_GRP,QT_INO_PRJ};
		qt_write_super(g,F2FS_FEATURE_PRJQUOTA|F2FS_FEATURE_QUOTA_INO|
			F2FS_FEATURE_SB_CHKSUM,qf);
		/* Clear F2FS_EXTRA_ATTR on root so RO mount succeeds cleanly. */
		uint8_t*rnode=qt_page_get(g,QT_NODE_BASE+0U,false);
		rnode[3]=0;
		qt_le32(rnode+F2FS_INODE_ADDR_OFFSET,QT_DATA_BASE+0U);
		break;
	}
	case QF_DUP_QF_INO:{
		uint32_t qf[F2FS_MAX_QUOTAS]={QT_INO_USR,QT_INO_USR,QT_INO_PRJ};
		qt_write_super(g,F2FS_FEATURE_EXTRA_ATTR|F2FS_FEATURE_PRJQUOTA|
			F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_QUOTA_INO|F2FS_FEATURE_SB_CHKSUM,qf);
		break;
	}
	case QF_QF_INO_IS_ROOT:{
		uint32_t qf[F2FS_MAX_QUOTAS]={QT_INO_ROOT,QT_INO_GRP,QT_INO_PRJ};
		qt_write_super(g,F2FS_FEATURE_EXTRA_ATTR|F2FS_FEATURE_PRJQUOTA|
			F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_QUOTA_INO|F2FS_FEATURE_SB_CHKSUM,qf);
		break;
	}
	case QF_TREE_CYCLE:
		qt_le32(q3+4U,2U); /* depth-2 points back to depth-1 block 2 */
		break;
	case QF_SHARED_INTERNAL:
		qt_le32(q1+4U,2U); /* two root slots share internal block 2 */
		break;
	case QF_CHILD_OOB:
		qt_le32(q4+4U,6U); /* == dqi_blocks */
		break;
	case QF_DATA_OVERLAPS_INTERNAL:
		qt_le32(q4+0U,3U); /* depth-3 points to internal block 3 */
		break;
	case QF_ENTRIES_GT_14:
		qt_le16(q5+8U,15U);
		break;
	case QF_ENTRIES_ZERO:
		qt_le16(q5+8U,0U);
		break;
	case QF_REFCOUNT_MISMATCH:
		qt_le16(q5+8U,2U);
		qt_put_entry(q5,1U,99U,1U,4096U,0U,0U); /* unlinked from tree */
		break;
	case QF_DB_PAD_NONZERO:
		q5[12]=1U;
		break;
	case QF_DQB_PAD_NONZERO:
		qt_le32(q5+16U+4U,1U);
		break;
	case QF_PATH_ID_MISMATCH:
		/* Exact mkfs.f2fs non-root pattern: path (0,0,0,0) holds dqb_id=1000. */
		qt_le32(q5+16U+0U,1000U);
		break;
	case QF_DUP_ID_IN_DATA:
		qt_le16(q5+8U,2U);
		qt_put_entry(q5,1U,0U,2U,8192U,0U,0U); /* duplicate id=0 */
		break;
	case QF_FREE_BLK_OVERLAP_DATA:
		qt_le32(q0+24U,5U);
		break;
	case QF_FREE_BLK_CYCLE:{
		qt_le64(ino_usr+16U,8U*F2FS_QUOTA_BLKSIZE);
		qt_inode_stamp_checksum(ino_usr);
		qt_le32(q0+20U,8U);
		qt_le32(q0+24U,6U);
		uint8_t*q6=qt_qblk_ptr(g,u_base,6U);
		uint8_t*q7=qt_qblk_ptr(g,u_base,7U);
		qt_le32(q6+0U,7U);qt_le32(q6+4U,0U);
		qt_le32(q7+0U,6U);qt_le32(q7+4U,6U); /* cycle back to 6 */
		break;
	}
	case QF_FREE_BLK_BAD_PREV:{
		qt_le64(ino_usr+16U,8U*F2FS_QUOTA_BLKSIZE);
		qt_inode_stamp_checksum(ino_usr);
		qt_le32(q0+20U,8U);
		qt_le32(q0+24U,6U);
		uint8_t*q6=qt_qblk_ptr(g,u_base,6U);
		uint8_t*q7=qt_qblk_ptr(g,u_base,7U);
		qt_le32(q6+0U,7U);qt_le32(q6+4U,0U);
		qt_le32(q7+0U,0U);qt_le32(q7+4U,0U); /* missing prev=6 */
		break;
	}
	case QF_FREE_BLK_NONZERO_ENTRIES:{
		qt_le64(ino_usr+16U,7U*F2FS_QUOTA_BLKSIZE);
		qt_inode_stamp_checksum(ino_usr);
		qt_le32(q0+20U,7U);
		qt_le32(q0+24U,6U);
		uint8_t*q6=qt_qblk_ptr(g,u_base,6U);
		qt_le16(q6+8U,1U);
		break;
	}
	case QF_FREE_ENTRY_FULL_14:
		qt_le16(q5+8U,14U);
		for(unsigned s=1U;s<14U;s++){
			qt_le32(q4+s*4U,5U);
			qt_put_entry(q5,s,s,1U,4096U,0U,0U);
		}
		/* qblk 5 now has 14 entries (full) yet remains on dqi_free_entry=5. */
		break;
	case QF_FREE_ENTRY_CYCLE:
		qt_le32(q5+0U,5U); /* self-cycle on dqi_free_entry */
		break;
	case QF_FREE_ENTRY_BAD_PREV:
		qt_le32(q5+4U,4U); /* head of dqi_free_entry must have prev=0 */
		break;
	case QF_UNREACHABLE_BLOCK:
		qt_le64(ino_usr+16U,7U*F2FS_QUOTA_BLKSIZE);
		qt_inode_stamp_checksum(ino_usr);
		qt_le32(q0+20U,7U); /* qblk 6 is neither in tree nor on dqi_free_blk */
		break;
	case QF_INODE_INLINE_DATA:
		ino_usr[3]|=F2FS_INLINE_DATA;
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_ENCRYPTED:
		ino_usr[2]|=0x04U;
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_COMPRESSED:
		qt_le32(ino_usr+80U,0x90U|F2FS_COMPR_FL);
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_NOT_REG:
		qt_le16(ino_usr+0U,S_IFDIR|0600U);
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_BAD_CHKSUM:
		ino_usr[368]^=0xffU;
		break;
	case QF_INODE_SPARSE_HOLE:
		qt_le32(ino_usr+F2FS_INODE_ADDR_OFFSET+12U+4U,F2FS_NULL_ADDR);
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_COMPRESS_ADDR:
		qt_le32(ino_usr+F2FS_INODE_ADDR_OFFSET+12U+4U,F2FS_COMPRESS_ADDR);
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_IBLOCKS_TOO_SMALL:
		/* i_blocks=1 => 0 data blocks < ceil(dqi_blocks=6 / 4) = 2. */
		qt_le64(ino_usr+24U,1U);
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_IBLOCKS_GT_VOLUME:
		/* Exact off-by-one boundary: i_blocks == block_count + 1 (includes inode block). */
		qt_le64(ino_usr+24U,(uint64_t)QT_BLOCKS+1U);
		qt_inode_stamp_checksum(ino_usr);
		break;
	case QF_INODE_BAD_XATTR_NOFFSET:{
		/* Point i_xattr_nid to a valid node owned by QT_INO_USR with direct-node
		 * noffset=1 instead of F2FS_XATTR_NODE_OFFSET (UINT32_MAX >> 3). */
		uint32_t fake_nid=9U;
		uint32_t fake_blk=QT_NODE_BASE+6U;
		uint8_t*xn=qt_page_get(g,fake_blk,true);
		qt_le32(xn+F2FS_NODE_FOOTER_OFFSET,fake_nid);
		qt_le32(xn+F2FS_NODE_FOOTER_OFFSET+4U,QT_INO_USR);
		qt_le32(xn+F2FS_NODE_FOOTER_OFFSET+8U,1U<<3);
		qt_nat_set(g,fake_nid,QT_INO_USR,fake_blk);
		qt_sit_mark(g,fake_blk,3U);
		qt_le32(ino_usr+76U,fake_nid);
		qt_inode_stamp_checksum(ino_usr);
		break;
	}
	case QF_EXT_PRJQUOTA_NO_QUOTA_INO:{
		uint32_t qf[F2FS_MAX_QUOTAS]={0,0,0};
		qt_write_super(g,F2FS_FEATURE_EXTRA_ATTR|F2FS_FEATURE_PRJQUOTA|
			F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_SB_CHKSUM,qf);
		break;
	}
	case QF_ACCT_INODE_DRIFT:
		qt_le64(q5+16U+24U,3U); /* expected 2, stored 3 */
		break;
	case QF_ACCT_SPACE_DRIFT:
		qt_le64(q5+16U+48U,8192U+4096U); /* 1-block drift */
		break;
	case QF_ACCT_MISSING_ID:
		qt_le32(ino_lf+4U,500U); /* uid=500 absent from USR quota */
		qt_inode_stamp_checksum(ino_lf);
		break;
	case QF_ACCT_PROJID_DRIFT:
		qt_le32(ino_lf+364U,77U); /* projid=77 absent from PRJ quota */
		qt_inode_stamp_checksum(ino_lf);
		break;
	case QF_ACCT_IBLOCKS_GT_VOLUME:{
		/* Exact off-by-one boundary: bad_blks == block_count + 1. Set quota
		 * curspace to root (4096) + lf ((bad_blks - 1) * 4096) so removing the
		 * i_blocks > block_count check would falsely pass Tier B. */
		uint64_t bad_blks=(uint64_t)QT_BLOCKS+1U;
		uint64_t total_space=F2FS_BLOCK_SIZE+(bad_blks-1U)*F2FS_BLOCK_SIZE;
		qt_le64(ino_lf+24U,bad_blks);
		qt_inode_stamp_checksum(ino_lf);
		for(unsigned t=0;t<F2FS_MAX_QUOTAS;t++){
			uint8_t*dq=qt_qblk_ptr(g,QT_DATA_BASE+2U+t*2U,5U);
			qt_le64(dq+16U+48U,total_space);
		}
		break;
	}
	}
}

static void qt_test_negative_matrix(unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (neg): %s",w);}}while(0)
	static const struct{
		const char*name;
		qt_fault_id fault;
		int expected;
		bool accounting;
	}cases[]={
		{"bad dqh_magic",QF_BAD_MAGIC,EUCLEAN,false},
		{"legacy v2r0 version rejected with ENOTSUP",QF_VER_V2R0,ENOTSUP,false},
		{"unknown dqh_version",QF_VER_BAD,EUCLEAN,false},
		{"unknown dqi_flags bit",QF_BAD_DQI_FLAGS,EUCLEAN,false},
		{"dqi_blocks == 0",QF_BLOCKS_ZERO,EUCLEAN,false},
		{"dqi_blocks == 1",QF_BLOCKS_ONE,EUCLEAN,false},
		{"dqi_blocks > i_size/1024",QF_BLOCKS_GT_SIZE,EUCLEAN,false},
		{"dqi_blocks overflow probe 0xffffffff",QF_BLOCKS_OVERFLOW,EUCLEAN,false},
		{"checkpoint F2FS_CP_QUOTA_NEED_FSCK",QF_CP_NEED_FSCK,EUCLEAN,false},
		{"PRJQUOTA without EXTRA_ATTR",QF_PRJ_NO_EXTRA_ATTR,EUCLEAN,false},
		{"duplicate qf_ino",QF_DUP_QF_INO,EUCLEAN,false},
		{"qf_ino equals root_ino",QF_QF_INO_IS_ROOT,EUCLEAN,false},
		{"radix tree cycle",QF_TREE_CYCLE,EUCLEAN,false},
		{"shared internal tree block",QF_SHARED_INTERNAL,EUCLEAN,false},
		{"out-of-range tree child pointer",QF_CHILD_OOB,EUCLEAN,false},
		{"data block overlaps internal block",QF_DATA_OVERLAPS_INTERNAL,EUCLEAN,false},
		{"dqdh_entries > 14",QF_ENTRIES_GT_14,EUCLEAN,false},
		{"dqdh_entries == 0 on reachable data block",QF_ENTRIES_ZERO,EUCLEAN,false},
		{"dqdh_entries != tree ref_count",QF_REFCOUNT_MISMATCH,EUCLEAN,false},
		{"non-zero dqdbheader padding",QF_DB_PAD_NONZERO,EUCLEAN,false},
		{"non-zero dqb_pad",QF_DQB_PAD_NONZERO,EUCLEAN,false},
		{"path vs dqb_id mismatch",QF_PATH_ID_MISMATCH,EUCLEAN,false},
		{"duplicate dqb_id in data block",QF_DUP_ID_IN_DATA,EUCLEAN,false},
		{"dqi_free_blk overlaps data block",QF_FREE_BLK_OVERLAP_DATA,EUCLEAN,false},
		{"dqi_free_blk cycle",QF_FREE_BLK_CYCLE,EUCLEAN,false},
		{"dqi_free_blk broken prev_free",QF_FREE_BLK_BAD_PREV,EUCLEAN,false},
		{"dqi_free_blk non-zero entries",QF_FREE_BLK_NONZERO_ENTRIES,EUCLEAN,false},
		{"dqi_free_entry full 14-entry block",QF_FREE_ENTRY_FULL_14,EUCLEAN,false},
		{"dqi_free_entry cycle",QF_FREE_ENTRY_CYCLE,EUCLEAN,false},
		{"dqi_free_entry broken prev_free",QF_FREE_ENTRY_BAD_PREV,EUCLEAN,false},
		{"unreachable block inside dqi_blocks",QF_UNREACHABLE_BLOCK,EUCLEAN,false},
		{"quota inode F2FS_INLINE_DATA",QF_INODE_INLINE_DATA,EUCLEAN,false},
		{"quota inode encrypted flag",QF_INODE_ENCRYPTED,EUCLEAN,false},
		{"quota inode compressed flag",QF_INODE_COMPRESSED,EUCLEAN,false},
		{"quota inode non-regular mode",QF_INODE_NOT_REG,EUCLEAN,false},
		{"quota inode bad checksum",QF_INODE_BAD_CHKSUM,EUCLEAN,false},
		{"quota inode sparse hole",QF_INODE_SPARSE_HOLE,EUCLEAN,false},
		{"quota inode compress placeholder addr",QF_INODE_COMPRESS_ADDR,EUCLEAN,false},
		{"quota inode i_blocks smaller than dqi_blocks",QF_INODE_IBLOCKS_TOO_SMALL,EUCLEAN,false},
		{"quota inode i_blocks exceeds volume block_count",QF_INODE_IBLOCKS_GT_VOLUME,EUCLEAN,false},
		{"quota inode xattr node bad footer noffset",QF_INODE_BAD_XATTR_NOFFSET,EUCLEAN,false},
		{"external PRJQUOTA without QUOTA_INO returns ENOTSUP",QF_EXT_PRJQUOTA_NO_QUOTA_INO,ENOTSUP,false},
		{"Tier B 1-inode accounting drift",QF_ACCT_INODE_DRIFT,EUCLEAN,true},
		{"Tier B 1-block accounting drift",QF_ACCT_SPACE_DRIFT,EUCLEAN,true},
		{"Tier B missing UID quota record",QF_ACCT_MISSING_ID,EUCLEAN,true},
		{"Tier B i_projid accounting mismatch",QF_ACCT_PROJID_DRIFT,EUCLEAN,true},
		{"Tier B live inode i_blocks exceeds volume block_count",QF_ACCT_IBLOCKS_GT_VOLUME,EUCLEAN,true},
	};
	for(size_t i=0;i<sizeof(cases)/sizeof(cases[0]);i++){
		qt_fault_id f=cases[i].fault;
		int r=qt_run_mutated_verify(qt_apply_fault,&f,cases[i].accounting);
		if(r!=cases[i].expected)
			log_error("neg case '%s' got errno=%d expected=%d",cases[i].name,r,cases[i].expected);
		check(r==cases[i].expected,cases[i].name);
	}
	#undef check
}

static void qt_test_ro_non_regression(unsigned*passed,unsigned*failed){
	#define check(c,w) do{if(c)(*passed)++;else{(*failed)++;log_error("FAIL (ro-noreg): %s",w);}}while(0)
	qt_disk*g=zalloc(sizeof(*g));
	filesystem*fs=NULL;
	file*root=NULL;
	if(!g||qt_build_mkfs_image(g)){check(false,"build RO non-regression fixture");goto out;}

	/* Deliberately combine multiple severe quota corruptions + QUOTA_NEED_FSCK. */
	qt_write_cp(g,F2FS_CP_UMOUNT|F2FS_CP_QUOTA_NEED_FSCK);
	uint32_t u_base=QT_DATA_BASE+2U;
	qt_le32(qt_qblk_ptr(g,u_base,0U)+0U,0xbad0bad0U);
	qt_le32(qt_qblk_ptr(g,u_base,3U)+4U,2U);

	int r=qt_mount(g,true,&fs,&root);
	check(!r,"RO mount succeeds even with corrupt quota file and QUOTA_NEED_FSCK");
	if(!r){
		f2fs_quota_state state={0};
		int vr=f2fs_quota_verify_volume(fs->userdata,&state);
		check(vr==EUCLEAN&&!state.verified,
			"explicit Tier A verifier still rejects corrupt quota volume with EUCLEAN");
	}
out:
	qt_unmount(&fs,&root);
	if(g){qt_disk_fini(g);free(g);}
	#undef check
}

static int f2fs_quota_selftest(void){
	unsigned passed=0,failed=0;
	qt_test_mkfs_fixture(&passed,&failed);
	qt_test_complex_valid(&passed,&failed);
	qt_test_negative_matrix(&passed,&failed);
	qt_test_ro_non_regression(&passed,&failed);
	log_info("=== F2FS read-only quota self test: %u passed, %u failed ===",
		passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(f2fs_quota,"f2fs-quota",
	"F2FS read-only vfsv1 quota parsing, structural verifier, and accounting cross-check",
	f2fs_quota_selftest,SELFTEST_DEFAULT);
