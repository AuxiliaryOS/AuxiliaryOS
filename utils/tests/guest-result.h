/* SPDX-License-Identifier: LGPL-3.0-or-later */

/*
 * How a guest tells its test what came of it: in the first block of a disk of
 * its own, which the host reads once the guest is off. The console is no place
 * for that, as a message of the kernel can come in the middle of any line.
 */
#ifndef AUXILIARYOS_TESTS_GUEST_RESULT_H
#define AUXILIARYOS_TESTS_GUEST_RESULT_H

#include<fcntl.h>
#include<stdarg.h>
#include<stdbool.h>
#include<stdio.h>
#include<string.h>
#include<unistd.h>

/* What the host left on the disk, and the size of its first block. */
#define GUEST_RESULT_MAGIC "AUX-GUEST-RESULT"
#define GUEST_RESULT_BLOCK 4096

/* The disk under test: whichever of the two is not the one for the result. */
static const char*guest_fixture="/dev/vda";
static int guest_result_fd=-1;

/* Waits for both disks and tells them apart by what the host wrote, as either may come first. */
static bool guest_result_open(void){
	static const char*const disks[]={"/dev/vdb","/dev/vda"};
	for(unsigned attempt=0;attempt<100U;attempt++){
		for(unsigned i=0;i<2U&&access(disks[0],F_OK)==0&&access(disks[1],F_OK)==0;i++){
			char magic[sizeof(GUEST_RESULT_MAGIC)-1]={0};
			int fd=open(disks[i],O_RDWR|O_SYNC|O_CLOEXEC);
			if(fd<0)continue;
			if(pread(fd,magic,sizeof(magic),0)==(ssize_t)sizeof(magic)&&
				!memcmp(magic,GUEST_RESULT_MAGIC,sizeof(magic))){
				guest_result_fd=fd,guest_fixture=disks[1U-i];
				return true;
			}
			close(fd);
		}
		usleep(50000);
	}
	return false;
}

/*
 * The last one written counts, and is on the disk when this returns. It goes to
 * the console only when the disk does not take it: the test looks there for
 * lines of the kernel, which this could break in turn.
 */
static bool __attribute__((format(printf,1,2))) guest_result(const char*format,...){
	static char block[GUEST_RESULT_BLOCK] __attribute__((aligned(GUEST_RESULT_BLOCK)));
	va_list args;
	memset(block,0,sizeof(block));
	va_start(args,format);
	(void)vsnprintf(block,sizeof(block),format,args);
	va_end(args);
	if(guest_result_fd>=0&&pwrite(guest_result_fd,block,sizeof(block),0)==(ssize_t)sizeof(block)&&
		fsync(guest_result_fd)==0)return true;
	dprintf(2,"GUEST-RESULT not on the disk: %s\n",block);
	return false;
}

#endif
