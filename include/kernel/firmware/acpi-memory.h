/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_FIRMWARE_ACPI_MEMORY_H
#define KERNEL_FIRMWARE_ACPI_MEMORY_H

/*
 * Memory for tables as they are made. Many are larger than a page, and there
 * may be no two free pages side by side. Only the CPU reads these: what the
 * next system is given is a copy.
 */
#include<stddef.h>
#include<stdint.h>
#include<stdlib.h>
#include<string.h>
#ifdef ACPI_DT_HOST
#define acpi_mem_alloc(size) malloc(size)
#define acpi_mem_grow(buffer,old_size,size) ((void)(old_size),realloc(buffer,size))
#define acpi_mem_free(buffer) free(buffer)
#else
#include<kernel/mm/memory.h>
#define acpi_mem_alloc(size) kvmalloc(size)
#define acpi_mem_grow(buffer,old_size,size) kvrealloc(buffer,old_size,size)
#define acpi_mem_free(buffer) kvfree(buffer)
#endif

static inline void*acpi_mem_zalloc(size_t count,size_t size){
	void*buffer=size&&count>SIZE_MAX/size?NULL:acpi_mem_alloc(count*size);
	return buffer?memset(buffer,0,count*size):NULL;
}

static inline void*acpi_mem_dup(const void*data,size_t size){
	void*buffer=acpi_mem_alloc(size);
	return buffer?memcpy(buffer,data,size):NULL;
}

#endif
