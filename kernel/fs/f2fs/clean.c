/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "writer-private.h"

/*
 * A log goes on only in a segment without a live block, and every commit
 * leaves stale blocks behind. The segments with the fewest live blocks are
 * emptied while there are still free ones to copy into.
 */
#define CLEAN_PASSES 16U
#define CLEAN_VICTIMS 32U
#define CLEAN_MAX_LIVE (F2FS_BLOCKS_PER_SEG/8U*7U)

typedef struct clean_victim{
	uint32_t seg;
	unsigned live;
}clean_victim;

int f2fs_tx_evacuate(f2fs_tx*tx,uint32_t seg){
	f2fs_sit_entry entry;
	int r=f2fs_tx_stable_sit(tx,seg,&entry);
	if(r||!(entry.vblocks&F2FS_SIT_VBLOCKS_MASK))return r;
	uint32_t base=tx->v->main_blkaddr+seg*F2FS_BLOCKS_PER_SEG;
	/* First look at all of them, then move. */
	for(unsigned move=0;move<2U;move++)for(unsigned off=0;off<F2FS_BLOCKS_PER_SEG;off++){
		f2fs_block_owner owner;
		if(!f2fs_test_bit(off,entry.valid))continue;
		r=f2fs_tx_owner(tx,base+off,&owner);
		/* Moving data can already have moved a node in this segment. */
		if(r==ENOENT)continue;
		if(r)return r;
		if((unsigned)owner.log>=F2FS_LOG_COUNT)return EUCLEAN;
		/* Preserve ciphertext without requiring the file key. */
		r=owner.pinned?ETXTBSY:move?f2fs_tx_relocate_raw(tx,base+off,&owner):0;
		/* Pinned since the first look: some of them were moved, and none of that may be committed. */
		if(r)return move&&r==ETXTBSY?EBUSY:r;
	}
	return 0;
}

static bool in_log(const f2fs_tx*tx,uint32_t seg){
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++)if(tx->logs[i].segno==seg)return true;
	return false;
}

/* The segments with the fewest live blocks, in that order. */
static int choose(f2fs_tx*tx,const uint8_t*skip,clean_victim*victims,unsigned*found){
	unsigned count=0;
	for(uint32_t seg=0;seg<tx->v->segment_count_main;seg++){
		f2fs_sit_entry entry;
		if(in_log(tx,seg)||f2fs_test_bit(seg,skip))continue;
		int r=f2fs_tx_stable_sit(tx,seg,&entry);
		if(r)return r;
		unsigned live=entry.vblocks&F2FS_SIT_VBLOCKS_MASK,at=count;
		if(!live||live>CLEAN_MAX_LIVE)continue;
		while(at&&victims[at-1].live>live)at--;
		if(at==CLEAN_VICTIMS)continue;
		if(count<CLEAN_VICTIMS)count++;
		for(unsigned i=count-1;i>at;i--)victims[i]=victims[i-1];
		victims[at]=(clean_victim){.seg=seg,.live=live};
	}
	*found=count;
	return 0;
}

/* Empty segments with together at most one segment of live blocks. */
static int clean_pass(optical_super*super,uint8_t*skip){
	clean_victim victims[CLEAN_VICTIMS];
	unsigned count=0,live=0;
	f2fs_tx*tx;
	int r=f2fs_tx_begin(super,0,&tx);
	if(r)return r;
	if(!(r=choose(tx,skip,victims,&count))&&!count)r=ENOSPC;
	for(unsigned i=0;!r&&i<count;i++){
		if(live&&live+victims[i].live>F2FS_BLOCKS_PER_SEG)break;
		r=f2fs_tx_evacuate(tx,victims[i].seg);
		if(r==ETXTBSY){
			/* A pinned file keeps its blocks: go on without this segment. */
			skip[victims[i].seg/8U]|=0x80U>>(victims[i].seg%8U);
			r=0;
		}else live+=victims[i].live;
	}
	if(!r&&live)return f2fs_tx_commit(tx);
	f2fs_tx_abort(tx);
	return r;
}

void f2fs_make_room(optical_super*super,size_t bytes){
	f2fs_volume*v=f2fs_volume_of(super);
	/* A guarded shrink plans its own moves. */
	if(!v||!v->write_claim||super->write_context)return;
	uint64_t wanted=MAX(MIN(v->segment_count_main/16U,(uint32_t)F2FS_LOG_COUNT),2U)+
		bytes/((uint64_t)F2FS_BLOCKS_PER_SEG*F2FS_BLOCK_SIZE);
	/* A hint only: each pass looks again under write_lock. */
	if(v->free_segment_count>wanted)return;
	uint8_t*skip=zalloc((v->segment_count_main+7U)/8U);
	if(!skip)return;
	for(unsigned i=0;i<CLEAN_PASSES&&v->free_segment_count<=wanted;i++)
		if(clean_pass(super,skip))break;
	free(skip);
}
