// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: what the running system tells about the remote
 * processors, for kexec-into-auxos-remotes.c: their drivers and states, and
 * the heaps that programs talking to the security processor use.
 */
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/uaccess.h>
#include "kexec-into-auxos-internal.h"

static int is_remote(struct device *dev, void *unused)
{
	return dev->type && dev->type->name && !strcmp(dev->type->name, "remoteproc");
}

/*
 * The driver bound to the processor at np, and where its state is, which
 * stays readable until remote_put(); NULL without.
 */
const char *remote_driver(struct device_node *np, unsigned long *state, void **held)
{
	struct platform_device *pdev = of_find_device_by_node(np);
	const char *name = NULL;
	struct device *dev;

	if (!pdev)
		return NULL;
	dev = device_find_child(&pdev->dev, NULL, is_remote);
	if (dev && pdev->dev.driver) {
		*state = (unsigned long)&container_of(dev, struct rproc, dev)->state;
		*held = dev;
		name = pdev->dev.driver->name;
	} else {
		put_device(dev);
	}
	put_device(&pdev->dev);
	return name;
}

void remote_put(void *held)
{
	put_device(held);
}

static int find_remote(struct device *dev, void *found)
{
	*(struct device **)found = device_find_child(dev, NULL, is_remote);
	return *(struct device **)found != NULL;
}

static int count_remote(struct device *dev, void *count)
{
	*(unsigned int *)count += is_remote(dev, NULL);
	return 0;
}

/*
 * How many processors the running system has registered, with a node in the
 * tree or not. Their class is asked for all of them, and any one platform
 * device leads to it. May sleep.
 */
unsigned int remote_total(void)
{
	struct device *any = NULL;
	unsigned int count = 0;

	bus_for_each_dev(&platform_bus_type, NULL, &any, find_remote);
	if (any && any->class)
		class_for_each_device(any->class, NULL, &count, count_remote);
	put_device(any);
	return count;
}

/* Whether some driver runs the device for the security processor's channels. */
static bool spcom_bound(void)
{
	struct device_node *np;
	bool bound = false;

	for_each_compatible_node(np, NULL, "qcom,spcom") {
		struct platform_device *pdev = of_find_device_by_node(np);

		if (pdev) {
			bound |= pdev->dev.driver != NULL;
			put_device(&pdev->dev);
		}
	}
	return bound;
}

/* At the jump. Only one that was never started, or was stopped again, is off. */
bool remote_state(unsigned long at, u32 *state)
{
	unsigned int now;

	*state = KEXEC_INTO_AUXOS_REMOTE_RUNNING;
	if (copy_from_kernel_nofault(&now, (const void *)at, sizeof(now)))
		return false;
	if (now == RPROC_OFFLINE)
		*state = KEXEC_INTO_AUXOS_REMOTE_OFFLINE;
	else if (now == RPROC_ATTACHED)
		*state = KEXEC_INTO_AUXOS_REMOTE_ATTACHED;
	return true;
}

static int talks_to_spss(const void *spcom, struct file *file, unsigned int fd)
{
	/* the driver's file operations lie in it */
	return within_module((unsigned long)file->f_op, (struct module *)spcom);
}

static int note_heap(const void *arg, struct file *file, unsigned int fd)
{
	struct remote_heaps *heaps = (struct remote_heaps *)arg;
	struct dentry *dentry = file->f_path.dentry;
	const char *name;

	if (!strcmp(file_inode(file)->i_sb->s_type->name, "dmabuf"))
		name = ((struct dma_buf *)file->private_data)->exp_name;
	else if (S_ISCHR(file_inode(file)->i_mode) && !strcmp(dentry->d_parent->d_name.name, "dma_heap"))
		name = dentry->d_name.name;
	else
		return 0;
	for (unsigned int i = 0; i < heaps->count; i++)
		if (!strcmp(heaps->name[i], name))
			return 0;
	if (heaps->count == ARRAY_SIZE(heaps->name) ||
	    strscpy(heaps->name[heaps->count], name, sizeof(heaps->name[0])) < 0) {
		heaps->full = true;
		return 1;
	}
	heaps->count++;
	return 0;
}

/*
 * The heaps of every buffer held by, and open in, the programs with a
 * channel to the security processor. False when that cannot be told.
 */
bool remote_heaps_held(struct remote_heaps *heaps)
{
	struct task_struct *process, *task;
	struct module *spcom;

	memset(heaps, 0, sizeof(*heaps));
	rcu_read_lock_sched();
	spcom = find_module("spcom");
	if (spcom && !try_module_get(spcom)) {
		rcu_read_unlock_sched();
		return false;
	}
	rcu_read_unlock_sched();
	/* under another name, or built in: its clients cannot be told apart */
	if (!spcom)
		return !spcom_bound();
	rcu_read_lock();
	for_each_process_thread(process, task) {
		struct files_struct *files;

		task_lock(task);
		files = task->files;
		if (files && (task == process || files != process->files) &&
		    iterate_fd(files, 0, talks_to_spss, spcom))
			iterate_fd(files, 0, note_heap, heaps);
		task_unlock(task);
	}
	rcu_read_unlock();
	module_put(spcom);
	return !heaps->full;
}
