/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _LINUX_PIDFD_H
#define _LINUX_PIDFD_H
#include<sys/ioctl.h>
#include<stdint.h>

/* What mask asks for, and then says is there. */
#define PIDFD_INFO_PID      (UINT64_C(1)<<0)
#define PIDFD_INFO_CREDS    (UINT64_C(1)<<1)
#define PIDFD_INFO_CGROUPID (UINT64_C(1)<<2)
#define PIDFD_INFO_EXIT     (UINT64_C(1)<<3)

#define PIDFD_INFO_SIZE_VER0 64

struct pidfd_info{
	uint64_t mask;
	uint64_t cgroupid;
	uint32_t pid;
	uint32_t tgid;
	uint32_t ppid;
	uint32_t ruid;
	uint32_t rgid;
	uint32_t euid;
	uint32_t egid;
	uint32_t suid;
	uint32_t sgid;
	uint32_t fsuid;
	uint32_t fsgid;
	int32_t exit_code;
};

#define PIDFS_IOCTL_MAGIC 0xFF
#define PIDFD_GET_INFO _IOWR(PIDFS_IOCTL_MAGIC,11,struct pidfd_info)
#endif
