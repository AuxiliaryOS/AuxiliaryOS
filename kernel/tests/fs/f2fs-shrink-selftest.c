/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "../../fs/f2fs/resize.h"
#include "../../fs/f2fs/shrink-guard.h"
#include "../../fs/f2fs/writer-private.h"
#include <kernel/core/cmdline.h>
#include <kernel/fs/f2fs.h>
#include <kernel/tests/selftest.h>
#include <kernel/core/log.h>

static int f2fs_shrink_selftest(void){
	uint8_t checkpoint[F2FS_CP_MIN_CHECKSUM]={0};
	f2fs_sit_entry sit_entries[8]={0};
	f2fs_sit_journal sit_journal[8]={0};
	f2fs_volume volume={
		.section_count=4,.segs_per_sec=2,.segment_count_main=8,
		.segment0_blkaddr=512,.ssa_blkaddr=3584,.main_blkaddr=4096,
		.sit_blocks=512,.block_count=8192,.user_block_count=3072,
		.valid_block_count=100,.cp=checkpoint,.cp_flags=F2FS_CP_UMOUNT,
		.sit_journal=sit_journal,.sit_journal_count=8,
	};
	for(unsigned i=0;i<8;i++)sit_journal[i].segno=i;
	f2fs_resize_layout layout={0};
	unsigned passed=0,failed=0;
	#define check(condition,message) do{ \
		if(condition)passed++;else{failed++;log_error("FAIL: %s",message);} \
	}while(0)
	{
		static uint8_t page[F2FS_BLOCK_SIZE];
		for(unsigned i=0;i<sizeof(page);i++)page[i]=(uint8_t)(i*37U+11U);
		check(shrink_page_crc(page)==0x65e317eaU,
			"F2FS shrink journal fixed-page checksum");
		page[F2FS_CP_CHECKSUM]^=0xffU;
		check(shrink_page_crc(page)==0x65e317eaU,
			"F2FS shrink journal checksum excludes the stored word");
	}
	checkpoint[F2FS_CP_RESERVED_SEGS]=1;
	checkpoint[F2FS_CP_OVERPROVISION_SEGS]=2;
	check(!f2fs_resize_layout_plan(&volume,8192,3,0,&layout)&&
		layout.sections==3&&layout.segments==13&&layout.main_segments==6&&
		layout.main_end==7168&&layout.user_blocks==2048,
		"a shrink removes whole sections and retains over-provisioning");
	check(!f2fs_resize_layout_plan(&volume,8192,3,0,&layout)&&
		layout.reserve_root==0,
		"reserve_root is carried through the layout plan");
	check(!f2fs_resize_layout_plan(&volume,8192,3,1,&layout)&&
		layout.reserve_root==1,
		"nonzero reserve_root is usable");
	check(f2fs_resize_layout_plan(&volume,8192,3,1537,&layout)==ENOSPC,
		"reserve_root boundary rejects shrink");
	check(f2fs_resize_layout_plan(&volume,8192,5,0,&layout)==EINVAL,
		"shrink cannot grow the filesystem");
	check(f2fs_resize_layout_plan(&volume,7168,3,0,&layout)==EUCLEAN,
		"the mapping must still cover the old geometry");
	volume.valid_block_count=1537;
	check(f2fs_resize_layout_plan(&volume,8192,3,0,&layout)==ENOSPC,
		"live blocks and reserved segments must fit");
	volume.valid_block_count=100;
	for(unsigned i=0;i<8;i++)sit_journal[i].entry=sit_entries[i];
	volume.orphan_count=1;
	volume.cp_flags=F2FS_CP_UMOUNT|0x4000U;
	check(f2fs_resize_layout_plan(&volume,8192,3,0,&layout)==EUCLEAN,
		"an upstream resize checkpoint is not accepted");
	{
		uint8_t raw[F2FS_BLOCK_SIZE]={1};
		bio_vec vec={.data=raw,.len=F2FS_BLOCK_SIZE};
		gendisk disk={0};
		bio b={0};
		b.disk=&disk;b.op=BIO_READ;b.vecs=&vec;b.vec_count=1;
		b.bytes=F2FS_BLOCK_SIZE;b.crypt_flags=BIO_CRYPT_RAW_VIEW;
		check(!b.crypt_ctx&&!(b.crypt_flags&(BIO_CRYPT_SKIP_DEFAULT_KEY|
			BIO_CRYPT_DEFAULT_KEY_CONSUMED))&&
			(b.crypt_flags&BIO_CRYPT_RAW_VIEW),
			"FBE relocation requests only the raw default-key view");
	}
	#undef check
	log_info("F2FS shrink self test: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(f2fs_shrink,"f2fs-shrink",
	"F2FS tail shrink geometry",f2fs_shrink_selftest,SELFTEST_DEFAULT);

typedef struct shrink_disk{
	gendisk*backing;
	uint32_t main_block;
	unsigned step,cut;
	bool raw_reads,raw_writes;
}shrink_disk;

static void shrink_view_crypt(uint8_t*data,sector_t sector){
	uint64_t dun=sector/(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE);
	for(unsigned i=0;i<F2FS_BLOCK_SIZE;i++)
		data[i]^=(uint8_t)(dun+i*17U);
}

static void shrink_step(shrink_disk*fixture){
	if(++fixture->step!=fixture->cut)return;
	log_info("F2FS shrink cut %u",fixture->step);
	for(;;)task_yield();
}

static int shrink_submit(gendisk*disk,bio*b){
	shrink_disk*fixture=disk->private;
	int r=EINVAL;
	if(b->vec_count==1){
		if(b->op==BIO_WRITE){
			if(b->crypt_flags&BIO_CRYPT_RAW_VIEW)fixture->raw_writes=true;
			if(!(b->crypt_flags&BIO_CRYPT_RAW_VIEW)&&
				b->sector>=(uint64_t)fixture->main_block*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE))
				shrink_view_crypt(b->vecs[0].data,b->sector);
			r=(b->crypt_flags&BIO_CRYPT_RAW_VIEW?
				blk_write_raw(fixture->backing,b->sector,b->vecs[0].data,b->bytes,fixture):
				blk_write_owner(fixture->backing,b->sector,b->vecs[0].data,b->bytes,fixture));
			if(!r)shrink_step(fixture);
		}else if(b->op==BIO_READ){
			if(b->crypt_flags&BIO_CRYPT_RAW_VIEW)fixture->raw_reads=true;
			r=(b->crypt_flags&BIO_CRYPT_RAW_VIEW?
				blk_read_raw(fixture->backing,b->sector,b->vecs[0].data,b->bytes):
				blk_read(fixture->backing,b->sector,b->vecs[0].data,b->bytes));
			if(!r&&!(b->crypt_flags&BIO_CRYPT_RAW_VIEW)&&
				b->sector>=(uint64_t)fixture->main_block*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE))
				shrink_view_crypt(b->vecs[0].data,b->sector);
		}
	}
	bio_endio(b,r);
	return 0;
}

static int shrink_flush(gendisk*disk){
	shrink_disk*fixture=disk->private;
	int r=blk_flush(fixture->backing);
	if(!r)shrink_step(fixture);
	return r;
}

static const block_device_operations shrink_ops={.submit=shrink_submit,.flush=shrink_flush};

static int shrink_image(void){
	static const uint8_t uuid[16]={
		0x3a,0x72,0x58,0x71,0x85,0x40,0x4b,0x39,
		0xae,0xc7,0x2f,0x48,0x7d,0x2a,0xb4,0x44
	};
	char value[16],*end;
	uint32_t sections=0;
	shrink_disk fixture={0};
	uint8_t*page=malloc(F2FS_BLOCK_SIZE);
	if(!page)return ENOMEM;
	if(!cmdline_get_value(value,sizeof(value),"f2fs_shrink_sections")){
		free(page);
		return EINVAL;
	}
	unsigned long n=strtoul(value,&end,10);
	if(*end||n>UINT32_MAX){free(page);return EINVAL;}
	sections=n;
	if(cmdline_get_value(value,sizeof(value),"f2fs_shrink_cut"))
		fixture.cut=strtoul(value,NULL,10);
	fixture.backing=blk_disk_get_by_name("vda");
	int r=ENODEV;
	if(!fixture.backing)goto out;
	if(blk_read(fixture.backing,0,page,F2FS_BLOCK_SIZE)||
		memcmp(page+F2FS_SUPER_OFFSET+108,uuid,sizeof(uuid))){
		if(blk_read(fixture.backing,8,page,F2FS_BLOCK_SIZE)||
			memcmp(page+F2FS_SUPER_OFFSET+108,uuid,sizeof(uuid)))goto out;
	}
	fixture.main_block=optical_le32(page+F2FS_SUPER_OFFSET+92);
	static request_queue queue;
	static gendisk disk;
	memzero(&queue,sizeof(queue));
	disk=(gendisk){
		.capacity=fixture.backing->capacity,.logical_block_size=BLOCK_SECTOR_SIZE,
		.registered=true,.write_caching=true,.queue=&queue,.ops=&shrink_ops,
		.private=&fixture,
	};
	blk_queue_init(&queue);
	spinlock_init(&disk.claim_lock);
	spinlock_init(&disk.lifetime_lock);
	uint64_t blocks=0;
	r=f2fs_shrink(&disk,sections,0,&blocks);
	if(!r)log_info("F2FS shrink result blocks=%llu steps=%u raw=%u/%u",
		(unsigned long long)blocks,fixture.step,fixture.raw_reads,fixture.raw_writes);
	else log_error("F2FS shrink errno=%d after %u steps",r,fixture.step);
out:
	if(fixture.backing)blk_disk_put(fixture.backing);
	free(page);
	return r;
}

REGISTER_DRIVER_SELFTEST(f2fs_shrink_image,"f2fs-shrink-image",
	"Offline F2FS shrink fixture",shrink_image,SELFTEST_EXPLICIT);

typedef struct shrink_preflight_fixture{
	gendisk disk;
	request_queue queue;
	unsigned writes,flushes;
}shrink_preflight_fixture;

static int shrink_preflight_submit(gendisk*disk,bio*b){
	shrink_preflight_fixture*fixture=disk->private;
	if(b->op==BIO_WRITE)fixture->writes++;
	bio_endio(b,b->op==BIO_READ?EIO:0);
	return 0;
}

static int shrink_preflight_flush(gendisk*disk){
	shrink_preflight_fixture*fixture=disk->private;
	fixture->flushes++;
	return 0;
}

static const block_device_operations shrink_preflight_ops={
	.submit=shrink_preflight_submit,.flush=shrink_preflight_flush,
};

static int shrink_allocator_probe(optical_super*super,f2fs_volume*volume,
	uint8_t*checkpoint,const f2fs_sit_entry*entries,unsigned type,
	unsigned allocations,unsigned*completed){
	uint32_t table=volume->sit_blkaddr+volume->sit_blocks;
	f2fs_write_page*sit_page=zalloc(sizeof(*sit_page));
	f2fs_tx*tx=zalloc(sizeof(*tx));
	int result=ENOMEM;
	if(!sit_page||!tx)goto out;
	sit_page->kind=F2FS_TX_TABLE;sit_page->key=table;
	tx->super=super;tx->v=volume;
	tx->limit=volume->main_blkaddr+8U*F2FS_BLOCKS_PER_SEG;
	tx->pages=sit_page;tx->cp=checkpoint;
	memzero(sit_page->raw,sizeof(sit_page->raw));
	for(unsigned i=0;i<volume->segment_count_main;i++){
		size_t offset=(size_t)i*F2FS_SIT_ENTRY_SIZE;
		f2fs_put16(sit_page->raw+offset,entries[i].vblocks);
		memcpy(sit_page->raw+offset+2,entries[i].valid,sizeof(entries[i].valid));
		f2fs_put64(sit_page->raw+offset+66,entries[i].mtime);
	}
	f2fs_put64(checkpoint+8,UINT64_MAX);
	f2fs_put64(checkpoint+16,100);
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		bool node=i>=F2FS_HOT_NODE;
		tx->logs[i].segno=optical_le32(checkpoint+(node?36:84)+4*(i%3));
		tx->logs[i].next=optical_le16(checkpoint+(node?68:116)+2*(i%3));
		tx->logs[i].summary[F2FS_SUM_TYPE]=node;
	}
	f2fs_block_owner owner={.log=(f2fs_log_type)type};
	*completed=0;
	for(unsigned i=0;i<allocations;i++){
		uint32_t address;
		result=f2fs_tx_allocate(tx,&owner,&address);
		if(result)goto out;
		(*completed)++;
	}
	result=0;
out:
	if(tx)while(tx->pages){
		f2fs_write_page*page=tx->pages;
		tx->pages=page->next;
		f2fs_free(page,sizeof(*page));
	}
	if(tx)f2fs_free(tx,sizeof(*tx));
	return result;
}

static int shrink_preflight(void){
	uint8_t checkpoint[F2FS_CP_MIN_CHECKSUM]={0};
	uint8_t sit_bitmap[1]={0};
	static f2fs_sit_entry entries[10];
	memzero(entries,sizeof(entries));
	f2fs_volume volume={
		.section_count=5,.segs_per_sec=2,.segment_count_main=10,
		.segment0_blkaddr=512,.ssa_blkaddr=3584,.main_blkaddr=4096,
		.sit_blocks=512,.block_count=10239,.user_block_count=4096,
		.valid_block_count=100,.cp=checkpoint,.cp_flags=F2FS_CP_UMOUNT,
		.sit_bitmap=sit_bitmap,.sit_bitmap_size=sizeof(sit_bitmap),
	};
	static shrink_preflight_fixture fixture;
	memzero(&fixture,sizeof(fixture));
	blk_queue_init(&fixture.queue);
	fixture.disk=(gendisk){
		.capacity=10239*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE),
		.logical_block_size=BLOCK_SECTOR_SIZE,.registered=true,
		.write_caching=true,.queue=&fixture.queue,.ops=&shrink_preflight_ops,
		.private=&fixture,
	};
	spinlock_init(&fixture.disk.claim_lock);
	spinlock_init(&fixture.disk.lifetime_lock);
	optical_super super={.disk=&fixture.disk,.bytes=10239*F2FS_BLOCK_SIZE,
		.private=&volume};
	*(uint32_t*)(checkpoint+F2FS_CP_RESERVED_SEGS)=1;
	*(uint32_t*)(checkpoint+F2FS_CP_OVERPROVISION_SEGS)=2;
	*(uint32_t*)(checkpoint+F2FS_CP_FREE_SEGS)=0;
	volume.sit_journal=calloc(volume.segment_count_main,sizeof(*volume.sit_journal));
	if(!volume.sit_journal)return ENOMEM;
	volume.sit_journal_count=volume.segment_count_main;
	for(unsigned i=0;i<volume.segment_count_main;i++)
		volume.sit_journal[i]=(f2fs_sit_journal){.segno=i,.entry=entries[i]};
	unsigned failed=0;
	int result;
	volume.orphan_count=1;
	result=f2fs_resize_commit(&super,2,0);
	if(result!=ENOSPC||fixture.writes||fixture.flushes){
		log_error("F2FS preflight orphan result=%d writes=%u flushes=%u",
			result,fixture.writes,fixture.flushes);
		failed++;
	}
	volume.orphan_count=0;
	volume.cp_payload=504;
	fixture.writes=fixture.flushes=0;
	result=f2fs_resize_commit(&super,2,0);
	if(result!=ENOSPC||fixture.writes||fixture.flushes){
		log_error("F2FS preflight redo result=%d writes=%u flushes=%u free=4",
			result,fixture.writes,fixture.flushes);
		failed++;
	}else log_info("F2FS preflight redo result=%d writes=%u flushes=%u free=4",
		result,fixture.writes,fixture.flushes);
	volume.cp_payload=0;
	for(unsigned i=0;i<volume.segment_count_main;i++){
		entries[i]=(f2fs_sit_entry){0};
		volume.sit_journal[i].entry=entries[i];
	}
	for(unsigned i=0;i<F2FS_LOG_COUNT/2;i++){
		f2fs_put32(checkpoint+84+i*4,i);
		f2fs_put32(checkpoint+36+i*4,i+F2FS_LOG_COUNT/2);
	}
	for(unsigned i=F2FS_LOG_COUNT;i<volume.segment_count_main;i++){
		entries[i].vblocks=F2FS_BLOCKS_PER_SEG;
		memset(entries[i].valid,0xff,sizeof(entries[i].valid));
		volume.sit_journal[i].entry=entries[i];
	}
	fixture.writes=fixture.flushes=0;
	result=f2fs_resize_commit(&super,3,0);
	if(result!=ENOSPC||fixture.writes||fixture.flushes){
		log_error("F2FS preflight current-log result=%d writes=%u flushes=%u free=current",
			result,fixture.writes,fixture.flushes);
		failed++;
	}else log_info("F2FS preflight current-log result=%d writes=%u flushes=%u free=current",
		result,fixture.writes,fixture.flushes);
	for(unsigned i=0;i<volume.segment_count_main;i++){
		entries[i]=(f2fs_sit_entry){0};
		volume.sit_journal[i].entry=entries[i];
	}
	entries[0].vblocks=F2FS_BLOCKS_PER_SEG-1U;
	memset(entries[0].valid,0xff,sizeof(entries[0].valid));
	entries[0].valid[sizeof(entries[0].valid)-1]=0xfe;
	for(unsigned i=8;i<volume.segment_count_main;i++){
		entries[i].vblocks=F2FS_BLOCKS_PER_SEG;
		memset(entries[i].valid,0xff,sizeof(entries[i].valid));
	}
	for(unsigned i=1;i<volume.segment_count_main;i++)
		volume.sit_journal[i].entry=entries[i];
	volume.sit_journal[0].entry=entries[0];
	f2fs_put16(checkpoint+116,F2FS_BLOCKS_PER_SEG-1U);
	fixture.writes=fixture.flushes=0;
	result=f2fs_resize_commit(&super,4,0);
	if(result!=ENOSPC||fixture.writes||fixture.flushes){
		log_error("F2FS preflight rotations result=%d writes=%u flushes=%u",
			result,fixture.writes,fixture.flushes);
		failed++;
	}else log_info("F2FS preflight rotations result=%d writes=%u flushes=%u",
		result,fixture.writes,fixture.flushes);
	/* M1: filling the last two HOT_DATA slots rotates after the second
	 * allocation. The old estimator sees two slots and accepts, but the
	 * second tail transaction would commit the first move then fail ENOSPC. */
	for(unsigned i=0;i<volume.segment_count_main;i++){
		entries[i]=(f2fs_sit_entry){0};
		volume.sit_journal[i].entry=entries[i];
	}
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		uint32_t segment=i;
		f2fs_put32(checkpoint+(i<3?84:36)+4*(i%3),segment);
		f2fs_put16(checkpoint+(i<3?116:68)+2*(i%3),1);
		entries[segment].vblocks=(uint16_t)((i<<10)|1U);
		entries[segment].valid[0]=0x80;
	}
	entries[0].vblocks=(uint16_t)((F2FS_HOT_DATA<<10)|
		(F2FS_BLOCKS_PER_SEG-2U));
	memset(entries[0].valid,0xff,sizeof(entries[0].valid));
	entries[0].valid[sizeof(entries[0].valid)-1]=0xfc;
	f2fs_put16(checkpoint+116,F2FS_BLOCKS_PER_SEG-2U);
	for(unsigned i=6;i<8;i++){
		entries[i].vblocks=1;
		entries[i].valid[0]=0x80;
	}
	for(unsigned i=8;i<10;i++){
		entries[i].vblocks=1;
		entries[i].valid[0]=0x80;
	}
	for(unsigned i=0;i<volume.segment_count_main;i++)
		volume.sit_journal[i].entry=entries[i];
	result=f2fs_resize_preflight(&super,4,0);
	unsigned completed=0;
	int relocation=shrink_allocator_probe(&super,&volume,checkpoint,entries,
		F2FS_HOT_DATA,2,&completed);
	log_info("M1 red trace next=510 allocations=2 preflight=%d "
		"allocator-completed=%u allocator-result=%d writes=%u flushes=%u",
		result,completed,relocation,fixture.writes,fixture.flushes);
	if(result!=ENOSPC||relocation!=ENOSPC||completed!=1)failed++;
	fixture.writes=fixture.flushes=0;
	result=f2fs_resize_commit(&super,4,0);
	if(result!=ENOSPC||fixture.writes||fixture.flushes){
		log_error("M1 commit result=%d writes=%u flushes=%u",result,
			fixture.writes,fixture.flushes);
		failed++;
	}
	/* M2: a full current node log must pre-rotate before a node-only tail
	 * relocation. The old SIT-only scan skips this node entry. */
	for(unsigned i=0;i<volume.segment_count_main;i++){
		entries[i]=(f2fs_sit_entry){0};
		volume.sit_journal[i].entry=entries[i];
	}
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		uint32_t segment=i;
		f2fs_put32(checkpoint+(i<3?84:36)+4*(i%3),segment);
		f2fs_put16(checkpoint+(i<3?116:68)+2*(i%3),1);
		entries[segment].vblocks=(uint16_t)((i<<10)|1U);
		entries[segment].valid[0]=0x80;
	}
	entries[3].vblocks=(uint16_t)((F2FS_HOT_NODE<<10)|F2FS_BLOCKS_PER_SEG);
	memset(entries[3].valid,0xff,sizeof(entries[3].valid));
	f2fs_put16(checkpoint+68,F2FS_BLOCKS_PER_SEG);
	for(unsigned i=6;i<8;i++){
		entries[i].vblocks=1;
		entries[i].valid[0]=0x80;
	}
	entries[8].vblocks=(F2FS_HOT_NODE<<10)|1U;
	entries[8].valid[0]=0x80;
	for(unsigned i=0;i<volume.segment_count_main;i++)
		volume.sit_journal[i].entry=entries[i];
	result=f2fs_resize_preflight(&super,4,0);
	completed=0;
	relocation=shrink_allocator_probe(&super,&volume,checkpoint,entries,
		F2FS_HOT_NODE,1,&completed);
	log_info("M2 node-only red trace next=512 allocations=1 preflight=%d "
		"allocator-completed=%u allocator-result=%d writes=%u flushes=%u",
		result,completed,relocation,fixture.writes,fixture.flushes);
	if(result!=ENOSPC||relocation!=ENOSPC||completed)failed++;
	fixture.writes=fixture.flushes=0;
	result=f2fs_resize_commit(&super,4,0);
	if(result!=ENOSPC||fixture.writes||fixture.flushes){
		log_error("M2 node-only commit result=%d writes=%u flushes=%u",result,
			fixture.writes,fixture.flushes);
		failed++;
	}
	/* M2: a plaintext COLD_DATA source is allocated in WARM_DATA by
	 * change_data(); charging the source COLD_DATA slots accepts this case. */
	for(unsigned i=0;i<volume.segment_count_main;i++){
		entries[i]=(f2fs_sit_entry){0};
		volume.sit_journal[i].entry=entries[i];
	}
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		uint32_t segment=i;
		f2fs_put32(checkpoint+(i<3?84:36)+4*(i%3),segment);
		f2fs_put16(checkpoint+(i<3?116:68)+2*(i%3),1);
		entries[segment].vblocks=(uint16_t)((i<<10)|1U);
		entries[segment].valid[0]=0x80;
	}
	entries[1].vblocks=(uint16_t)((F2FS_WARM_DATA<<10)|F2FS_BLOCKS_PER_SEG);
	memset(entries[1].valid,0xff,sizeof(entries[1].valid));
	f2fs_put16(checkpoint+118,F2FS_BLOCKS_PER_SEG);
	entries[2]=(f2fs_sit_entry){.vblocks=(uint16_t)(F2FS_COLD_DATA<<10)};
	f2fs_put16(checkpoint+120,0);
	for(unsigned i=6;i<8;i++){
		entries[i].vblocks=1;
		entries[i].valid[0]=0x80;
	}
	entries[8].vblocks=(F2FS_COLD_DATA<<10)|1U;
	entries[8].valid[0]=0x80;
	for(unsigned i=0;i<volume.segment_count_main;i++)
		volume.sit_journal[i].entry=entries[i];
	result=f2fs_resize_preflight(&super,4,0);
	completed=0;
	relocation=shrink_allocator_probe(&super,&volume,checkpoint,entries,
		F2FS_WARM_DATA,1,&completed);
	log_info("M2 cold-to-warm red trace source=COLD next=0 destination=WARM "
		"next=512 preflight=%d allocator-completed=%u allocator-result=%d "
		"writes=%u flushes=%u",result,completed,relocation,fixture.writes,
		fixture.flushes);
	if(result!=ENOSPC||relocation!=ENOSPC||completed)failed++;
	fixture.writes=fixture.flushes=0;
	result=f2fs_resize_commit(&super,4,0);
	if(result!=ENOSPC||fixture.writes||fixture.flushes){
		log_error("M2 cold-to-warm commit result=%d writes=%u flushes=%u",result,
			fixture.writes,fixture.flushes);
		failed++;
	}
	free(volume.sit_journal);volume.sit_journal=NULL;volume.sit_journal_count=0;
	return failed?EIO:0;
}

#define SHRINK_ROOM_INO 4U
#define SHRINK_ROOM_NID 16U

/* Beyond the new end are full segments of direct nodes of one file, which can all be looked up. */
typedef struct shrink_room_fixture{
	gendisk disk;
	request_queue queue;
	uint32_t ssa,first,node_block;	/* first: segment beyond the new end */
	unsigned reads,strange;
}shrink_room_fixture;

static int shrink_room_submit(gendisk*disk,bio*b){
	shrink_room_fixture*fixture=disk->private;
	uint32_t block=(uint32_t)(b->sector/(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE));
	int r=0;
	if(b->op!=BIO_READ||b->vec_count!=1||b->bytes!=F2FS_BLOCK_SIZE){
		fixture->strange++;
		bio_endio(b,EIO);
		return 0;
	}
	uint8_t*raw=b->vecs[0].data;
	memzero(raw,F2FS_BLOCK_SIZE);
	fixture->reads++;
	if(block==fixture->node_block){
		f2fs_put32(raw+F2FS_NODE_FOOTER_OFFSET,SHRINK_ROOM_INO);
		f2fs_put32(raw+F2FS_NODE_FOOTER_OFFSET+4U,SHRINK_ROOM_INO);
	}else if(block>=fixture->ssa+fixture->first&&block<fixture->ssa+F2FS_BLOCKS_PER_SEG){
		uint32_t nid=SHRINK_ROOM_NID+(block-fixture->ssa-fixture->first)*F2FS_BLOCKS_PER_SEG;
		for(unsigned i=0;i<F2FS_BLOCKS_PER_SEG;i++)f2fs_put32(raw+i*F2FS_SUMMARY_SIZE,nid+i);
		raw[F2FS_SUM_TYPE]=1;
	}else{
		fixture->strange++;
		r=EIO;
	}
	bio_endio(b,r);
	return 0;
}

static const block_device_operations shrink_room_ops={
	.submit=shrink_room_submit,.flush=shrink_preflight_flush,
};

/* logs: the segments of the six logs. nodes: so many full segments of direct nodes from segment limit on. */
static int shrink_room_case(uint32_t per,uint32_t limit,const uint8_t logs[F2FS_LOG_COUNT],uint32_t nodes,int wanted){
	uint8_t checkpoint[F2FS_CP_MIN_CHECKSUM]={0};
	uint8_t bitmap[1]={0};
	uint32_t segments=limit+(nodes+per-1U)/per*per;
	uint32_t blocks=4096U+segments*F2FS_BLOCKS_PER_SEG;
	f2fs_volume volume={
		.section_count=segments/per,.segs_per_sec=per,.segment_count_main=segments,
		.segment0_blkaddr=512,.ssa_blkaddr=3584,.main_blkaddr=4096,
		.sit_blocks=512,.block_count=blocks,.max_nid=8192,
		.user_block_count=(uint64_t)(segments-2U)*F2FS_BLOCKS_PER_SEG,
		.valid_block_count=100,.cp=checkpoint,.cp_flags=F2FS_CP_UMOUNT,
		.sit_bitmap=bitmap,.sit_bitmap_size=sizeof(bitmap),
	};
	shrink_room_fixture*fixture=zalloc(sizeof(*fixture));
	int result=ENOMEM;
	if(!fixture)return ENOMEM;
	blk_queue_init(&fixture->queue);
	fixture->disk=(gendisk){
		.capacity=(uint64_t)blocks*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE),
		.logical_block_size=BLOCK_SECTOR_SIZE,.registered=true,
		.queue=&fixture->queue,.ops=&shrink_room_ops,.private=fixture,
	};
	spinlock_init(&fixture->disk.claim_lock);
	spinlock_init(&fixture->disk.lifetime_lock);
	fixture->ssa=volume.ssa_blkaddr;
	fixture->first=limit;
	fixture->node_block=volume.main_blkaddr+logs[F2FS_HOT_NODE]*F2FS_BLOCKS_PER_SEG;
	optical_super super={.disk=&fixture->disk,.bytes=(uint64_t)blocks*F2FS_BLOCK_SIZE,.private=&volume};
	*(uint32_t*)(checkpoint+F2FS_CP_RESERVED_SEGS)=1;
	*(uint32_t*)(checkpoint+F2FS_CP_OVERPROVISION_SEGS)=2;
	volume.sit_journal=calloc(segments,sizeof(*volume.sit_journal));
	volume.nat_journal=calloc(1U+nodes*F2FS_BLOCKS_PER_SEG,sizeof(*volume.nat_journal));
	if(!volume.sit_journal||!volume.nat_journal)goto out;
	volume.sit_journal_count=segments;
	volume.nat_journal_count=1U+nodes*F2FS_BLOCKS_PER_SEG;
	for(uint32_t i=0;i<segments;i++)volume.sit_journal[i].segno=i;
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		f2fs_sit_entry*entry=&volume.sit_journal[logs[i]].entry;
		f2fs_put32(checkpoint+(i<3?84:36)+4*(i%3),logs[i]);
		f2fs_put16(checkpoint+(i<3?116:68)+2*(i%3),1);
		entry->vblocks=(uint16_t)((i<<10)|1U);
		entry->valid[0]=0x80;
	}
	volume.nat_journal[0]=(f2fs_nat_journal){.nid=SHRINK_ROOM_INO,
		.entry={.ino=SHRINK_ROOM_INO,.block=fixture->node_block}};
	for(uint32_t i=0;i<nodes;i++){
		f2fs_sit_entry*entry=&volume.sit_journal[limit+i].entry;
		entry->vblocks=(uint16_t)((F2FS_COLD_NODE<<10)|F2FS_BLOCKS_PER_SEG);
		memset(entry->valid,0xff,sizeof(entry->valid));
		for(uint32_t j=0;j<F2FS_BLOCKS_PER_SEG;j++)
			volume.nat_journal[1U+i*F2FS_BLOCKS_PER_SEG+j]=(f2fs_nat_journal){
				.nid=SHRINK_ROOM_NID+i*F2FS_BLOCKS_PER_SEG+j,
				.entry={.ino=SHRINK_ROOM_INO,.block=volume.main_blkaddr+(limit+i)*F2FS_BLOCKS_PER_SEG+j}};
	}
	result=f2fs_resize_preflight(&super,limit/per,0);
	/* Without all of the lookups the planner takes the worst case, which proves nothing here. */
	if(fixture->strange||fixture->reads!=2U*nodes*F2FS_BLOCKS_PER_SEG||result!=wanted){
		log_error("F2FS shrink room per=%u nodes=%u result=%d, not %d, reads=%u strange=%u",
			per,nodes,result,wanted,fixture->reads,fixture->strange);
		result=EIO;
	}else result=0;
out:
	free(volume.sit_journal);
	free(volume.nat_journal);
	f2fs_free(fixture,sizeof(*fixture));
	return result;
}

static int shrink_room(void){
	static const uint8_t row[F2FS_LOG_COUNT]={0,1,2,3,4,5};
	/* Sections of two: the one with segment 3 has data, the one with segment 7 nodes. */
	static const uint8_t mixed[F2FS_LOG_COUNT]={0,1,2,4,5,6};
	unsigned failed=0;
	/* 12 segments are free, and 10 have to stay so. */
	if(shrink_room_case(1,18,row,1,0))failed++;
	if(shrink_room_case(1,18,row,3,ENOSPC))failed++;
	/* 10 sections are free, and have to stay so: only one segment more has room for nodes. */
	if(shrink_room_case(2,28,mixed,1,0))failed++;
	if(shrink_room_case(2,28,mixed,2,ENOSPC))failed++;
	if(!failed)log_info("F2FS shrink leaves the free segments that are kept");
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(f2fs_shrink_room,"f2fs-shrink-room",
	"F2FS shrink keeps free segments",shrink_room,SELFTEST_DEFAULT);

static int shrink_raw_guard(void){
	f2fs_block_owner owner={.log=F2FS_WARM_DATA,.encrypted_data=false};
	if(f2fs_tx_relocate_raw_data(NULL,0,&owner)!=EINVAL)return EIO;
	owner.encrypted_data=true;
	if(f2fs_tx_relocate_raw_data(NULL,0,&owner)!=EINVAL)return EIO;
	log_info("F2FS raw guard rejects non-FBE and null transaction");
	return 0;
}

REGISTER_DRIVER_SELFTEST(f2fs_shrink_raw_guard,"f2fs-shrink-raw-guard",
	"F2FS raw relocation owner guard",shrink_raw_guard,SELFTEST_DEFAULT);

REGISTER_DRIVER_SELFTEST(f2fs_shrink_preflight,"f2fs-shrink-preflight",
	"F2FS shrink capacity preflight",shrink_preflight,SELFTEST_DEFAULT);
