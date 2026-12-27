// SPDX-License-Identifier: GPL-2.0-only
#define TAG "qcom-fastrpc-test"
#include <defines.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <libfdt.h>
#include <kernel/core/driver.h>
#include <kernel/core/of.h>
#include <kernel/core/log.h>
#include <kernel/fs/filesystem.h>
#include <kernel/fs/devtmpfs.h>
#include <kernel/fs/device-groups.h>
#include <kernel/remoteproc/remoteproc.h>
#include <kernel/soc/iommu.h>
#include <kernel/soc/qcom/fastrpc.h>
#include <kernel/soc/qcom/scm.h>
#include <kernel/task/perm.h>
#include <kernel/task/fd.h>
#include <kernel/task/task.h>
#include <kernel/tests/selftest.h>
#include "../../security/mac/mac-private.h"

extern int fastrpc_test_context_lifetime(void);
extern int fastrpc_test_user_ref_lifetime(void);
extern int fastrpc_test_remove_drain(void);
extern int fastrpc_test_register_node(const char *name, dev_t devt,
				      fastrpc_domain domain, bool secure);

/* Whether a process of that group alone may read and write the node, or do neither. */
static bool fastrpc_group_access(file *node, gid_t group, bool allowed)
{
	perm_cred cred = {.uid = 1000, .gid = 1000, .ngroups = group ? 1 : 0,
			  .groups = {group}};
	const int expected = allowed ? 0 : EACCES;

	security_subject_capture(NULL, &cred.security);
	/* Only the group is asked for here, whatever domain this runs in. */
	security_identity_set(&cred.security, &mac_operations, MAC_SID_KERNEL);
	return file_permission_cred(node, &cred, PERM_READ) == expected &&
	       file_permission_cred(node, &cred, PERM_WRITE) == expected;
}

static bool fastrpc_node_labelled(file *node, const char *context, bool open)
{
	uint32_t sid, expected, user, confd, server;

	if (!mac_active_serial())
		return true;
	return !mac_file_sid(node, &sid) &&
	       !mac_context_to_sid(context, &expected) && sid == expected &&
	       (open ||
		(!mac_context_to_sid("system_u:system_r:user_t:s0", &user) &&
		 !mac_context_to_sid("system_u:system_r:confd_t:s0", &confd) &&
		 !mac_context_to_sid("system_u:system_r:dspfiles_t:s0",
				     &server) &&
		 !mac_allowed(user, sid, "chr_file", "read") &&
		 !mac_allowed(confd, sid, "chr_file", "read") &&
		 !mac_allowed(MAC_SID_INIT, sid, "chr_file", "open") &&
		 !mac_allowed(MAC_SID_INIT, sid, "chr_file", "relabelfrom") &&
		 !mac_allowed(server, sid, "chr_file", "setattr") &&
		 mac_allowed(server, sid, "chr_file", "open") &&
		 mac_allowed(server, sid, "chr_file", "ioctl")));
}

/* A node as a probe makes it, by the rules that a kernel starts with. */
static bool fastrpc_node_permissions(const char *name, fastrpc_domain domain,
				     bool secure, uint32_t mode, gid_t group,
				     const char *context)
{
	const dev_t devt = makedev(246, 255);
	const bool sensors = group == DEVICE_GID_FASTRPC_SENSORS;
	char path[64];
	file *node = NULL;
	file_perm perm;
	bool valid;
	int r = fastrpc_test_register_node(name, devt, domain, secure);

	/* That of a DSP which is there will do as well. */
	if (r && r != EEXIST)
		return false;
	snprintf(path, sizeof(path), "/dev/%s", name);
	valid = file_open(NULL, &node, path, FILE_PATH) == 0;
	if (valid) {
		valid = file_get_perm(node, &perm) == 0;
		if (valid) {
			valid = !perm.uid && perm.gid == group &&
				(perm.mode & 0777) == mode;
			file_perm_fini(&perm);
		}
		valid = valid && fastrpc_group_access(node, 0, false) &&
			fastrpc_group_access(node, DEVICE_GID_FASTRPC,
					     group == DEVICE_GID_FASTRPC) &&
			fastrpc_group_access(node, DEVICE_GID_FASTRPC_SENSORS,
					     sensors) &&
			fastrpc_node_labelled(node, context, !sensors);
		file_unref(node);
	}
	return (r || devfs_unregister(name, FILE_CHAR, devt) == 0) && valid;
}
extern int fastrpc_test_fixed_pool_allocation(void);
extern int fastrpc_test_pool_release_failure(void);
extern int fastrpc_test_orphan_release_race(void);
extern int fastrpc_test_open_release_race(void);
extern int fastrpc_test_timeout_retention(void);
extern int fastrpc_test_dma_table_ownership(void);
extern int fastrpc_test_dma_table_exec(void);
extern int fastrpc_test_remove_devfs_busy(void);
extern int fastrpc_test_remove_reaps_all(void);
extern int fastrpc_test_late_response_lookup(void);
extern int fastrpc_test_late_response_callback(void);
extern int fastrpc_test_parallel_calls(void);
extern int fastrpc_test_user_limit(void);
extern int fastrpc_test_banks(void);
extern int fastrpc_test_banks_init(device *parent, of_node *node,
				   fastrpc_domain domain, bool *translated,
				   uint32_t *sessions);
extern int fastrpc_test_banks_removal(device *parent, of_node *node,
				      fastrpc_domain domain);
extern int fastrpc_test_program_calls(void);
extern int fastrpc_test_removal_waits(device *edge, remoteproc *rproc);

static int fastrpc_remote_load(remoteproc *rproc, const firmware *image)
{
	(void)rproc;
	(void)image;
	return 0;
}

static int fastrpc_remote_run(remoteproc *rproc)
{
	(void)rproc;
	return 0;
}

/* A DSP that goes on running when the link to it is gone already. */
static int fastrpc_test_remote(void)
{
	static const remoteproc_ops ops = {
		.load = fastrpc_remote_load,
		.start = fastrpc_remote_run,
		.stop = fastrpc_remote_run,
	};
	static const char image[] = "/tmp/qcom-fastrpc-remote.bin";
	static device dev, edge = {.parent = &dev};
	static remoteproc rproc;
	file *f = NULL;
	size_t done = 0;
	int r, cleanup;

	r = file_open(NULL, &f, image, FILE_CREATE | FILE_RW);
	if (!r)
		r = file_write(f, "TEST", 4, &done);
	if (f)
		file_unref(f);
	if (!r)
		r = remoteproc_init(&rproc, &dev, "qcom-fastrpc-test", &ops,
				    image, NULL, false);
	if (!r)
		r = remoteproc_register(&rproc);
	if (r)
		return r;
	r = remoteproc_boot(&rproc);
	if (!r)
		r = fastrpc_test_removal_waits(&edge, &rproc);
	cleanup = remoteproc_unregister(&rproc);
	return r ?: cleanup;
}

/* The session of the bank that the sensors of a DSP get, or the error, negative. */
static int fastrpc_test_sensor_bank(const of_node *node, fastrpc_domain domain)
{
	fastrpc_bank_desc banks[4];
	size_t count = fastrpc_banks_parse(node, domain, banks,
					   ARRAY_SIZE(banks)), index = 0;
	int r = fastrpc_banks_pick(banks, count, 0, FASTRPC_SENSORS_PD, &index);

	return r ? -r : (int)banks[index].session;
}
extern int fastrpc_test_dma_table_reclaim(void);
extern int fastrpc_test_devfs_terminal_error(void);

struct fastrpc_fixture {
	uint32_t storage[1024];
	fdt tree;
	of_node fastrpc;
	of_node glink;
	of_node vendor_edge;
	of_node remote;
	of_node vendor;
};

static int fastrpc_test_tree(struct fastrpc_fixture *fixture, bool restricted)
{
	fdt32_t spec[3] = {
	    cpu_to_fdt32(1), cpu_to_fdt32(0x800), cpu_to_fdt32(2)};
	fdt32_t vmids[4] = {
	    cpu_to_fdt32(3), cpu_to_fdt32(15), cpu_to_fdt32(5),
	    cpu_to_fdt32(6)};
	fdt32_t alloc_ranges[4] = {
	    cpu_to_fdt32(0), cpu_to_fdt32(0), cpu_to_fdt32(0),
	    cpu_to_fdt32(0x80000000)};
	fdt32_t region_size[2] = {cpu_to_fdt32(0), cpu_to_fdt32(0x1000000)};
	fdt32_t alignment[2] = {cpu_to_fdt32(0), cpu_to_fdt32(0x400000)};
	fdt32_t fixed_reg[4] = {
	    cpu_to_fdt32(0), cpu_to_fdt32(0x90000000), cpu_to_fdt32(0),
	    cpu_to_fdt32(0x200000)};
	fdt32_t fastrpc_mem = cpu_to_fdt32(3);
	int root, remote, glink, edge, node, vendor, cb, reserved;

	fixture->tree = fixture->storage;
	if (fdt_create_empty_tree(fixture->tree, sizeof(fixture->storage)))
		return EINVAL;
	root = fdt_add_subnode(fixture->tree, 0, "iommu");
	if (root < 0 || fdt_setprop_u32(fixture->tree, root, "phandle", 1) ||
	    fdt_setprop_u32(fixture->tree, root, "#iommu-cells", 2))
		return EINVAL;
	reserved = fdt_add_subnode(fixture->tree, 0, "reserved-memory");
	if (reserved < 0 ||
	    fdt_setprop_u32(fixture->tree, reserved, "#address-cells", 2) ||
	    fdt_setprop_u32(fixture->tree, reserved, "#size-cells", 2))
		return EINVAL;
	root = fdt_add_subnode(fixture->tree, reserved, "fastrpc");
	if (root < 0 || fdt_setprop_u32(fixture->tree, root, "phandle", 3) ||
	    fdt_setprop_string(fixture->tree, root, "compatible",
			       "shared-dma-pool") ||
	    fdt_setprop(fixture->tree, root, "alloc-ranges", alloc_ranges,
			sizeof(alloc_ranges)) ||
	    fdt_setprop(fixture->tree, root, "size", region_size,
			sizeof(region_size)) ||
	    fdt_setprop(fixture->tree, root, "alignment", alignment,
			sizeof(alignment)) ||
	    fdt_setprop_empty(fixture->tree, root, "reusable"))
		return EINVAL;
	root = fdt_add_subnode(fixture->tree, reserved, "fastrpc-fixed");
	if (root < 0 || fdt_setprop_u32(fixture->tree, root, "phandle", 4) ||
	    fdt_setprop_string(fixture->tree, root, "compatible",
			       "shared-dma-pool") ||
	    fdt_setprop(fixture->tree, root, "reg", fixed_reg,
			sizeof(fixed_reg)))
		return EINVAL;
	remote = fdt_add_subnode(fixture->tree, 0, "remoteproc");
	if (remote < 0 ||
	    fdt_setprop_string(
		fixture->tree, remote, "compatible", "qcom,sdm845-slpi-pas"))
		return EINVAL;
	glink = fdt_add_subnode(fixture->tree, remote, "glink-edge");
	if (glink < 0 ||
	    fdt_setprop_string(fixture->tree, glink, "label", "dsps"))
		return EINVAL;
	edge = fdt_add_subnode(fixture->tree, remote, "glink-edge-vendor");
	if (edge < 0 ||
	    fdt_setprop_string(fixture->tree, edge, "label", "dsps"))
		return EINVAL;
	glink = of_path_offset(fixture->tree, "/remoteproc/glink-edge");
	if (glink < 0)
		return EINVAL;
	node = fdt_add_subnode(fixture->tree, glink, "fastrpc");
	if (node < 0 ||
	    fdt_setprop_string(
		fixture->tree, node, "compatible", "qcom,fastrpc") ||
	    fdt_setprop_string(fixture->tree, node, "label", "sdsp") ||
	    fdt_setprop_string(fixture->tree, node, "qcom,glink-channels",
			       "fastrpcglink-apps-dsp") ||
	    fdt_setprop_string(fixture->tree, node, "qcom,smd-channels",
			       "fastrpcsmd-apps-dsp") ||
	    fdt_setprop(fixture->tree, node, "qcom,vmids", vmids,
			sizeof(vmids)) ||
	    fdt_setprop(fixture->tree, node, "memory-region", &fastrpc_mem,
			sizeof(fastrpc_mem)) ||
	    fdt_setprop(fixture->tree, node, "qcom,non-secure-domain", NULL, 0))
		return EINVAL;
	cb = fdt_add_subnode(fixture->tree, node, "compute-cb@0");

	if (cb < 0 ||
	    fdt_setprop_string(
		fixture->tree, cb, "compatible", "qcom,fastrpc-compute-cb") ||
	    fdt_setprop(fixture->tree, cb, "iommus", spec, sizeof(spec)))
		return EINVAL;
	vendor = fdt_add_subnode(fixture->tree, 0, "qcom,msm_fastrpc");
	if (vendor < 0 ||
	    fdt_setprop_string(fixture->tree, vendor, "compatible",
			       "qcom,msm-fastrpc-compute"))
		return EINVAL;
	cb = fdt_add_subnode(fixture->tree, vendor,
			     "qcom,msm_fastrpc_compute_cb1");
	if (cb < 0 ||
	    fdt_setprop_string(fixture->tree, cb, "compatible",
			       "qcom,msm-fastrpc-compute-cb") ||
	    fdt_setprop_string(fixture->tree, cb, "label", "cdsprpc-smd") ||
	    fdt_setprop(fixture->tree, cb, "iommus", spec, sizeof(spec)))
		return EINVAL;
	cb = fdt_add_subnode(fixture->tree, vendor,
			     "qcom,msm_fastrpc_compute_cb2");
	if (cb < 0 ||
	    fdt_setprop_string(fixture->tree, cb, "compatible",
			       "qcom,msm-fastrpc-compute-cb") ||
	    fdt_setprop_string(fixture->tree, cb, "label", "sdsprpc-smd") ||
	    fdt_setprop(fixture->tree, cb, "iommus", spec, sizeof(spec)))
		return EINVAL;
	node = fdt_add_subnode(fixture->tree, 0,
			       "qcom,msm-adsprpc-mem-region");
	if (node < 0 ||
	    fdt_setprop_string(fixture->tree, node, "compatible",
			       "qcom,msm-adsprpc-mem-region") ||
	    fdt_setprop(fixture->tree, node, "memory-region", &fastrpc_mem,
			sizeof(fastrpc_mem)) ||
	    (restricted &&
	     fdt_setprop_empty(fixture->tree, node, "restrict-access")))
		return EINVAL;
	node = of_path_offset(fixture->tree,
			       "/remoteproc/glink-edge/fastrpc");
	glink = of_path_offset(fixture->tree, "/remoteproc/glink-edge");
	edge = of_path_offset(fixture->tree,
			       "/remoteproc/glink-edge-vendor");
	remote = of_path_offset(fixture->tree, "/remoteproc");
	vendor = of_path_offset(fixture->tree, "/qcom,msm_fastrpc");
	if (node < 0 || glink < 0 || edge < 0 || remote < 0 || vendor < 0)
		return EINVAL;
	fixture->fastrpc = (of_node){.fdt = &fixture->tree, .node = node};
	fixture->glink = (of_node){.fdt = &fixture->tree, .node = glink};
	fixture->vendor_edge = (of_node){
	    .fdt = &fixture->tree, .node = edge};
	fixture->remote = (of_node){.fdt = &fixture->tree, .node = remote};
	fixture->vendor = (of_node){.fdt = &fixture->tree, .node = vendor};
	return 0;
}

static void fastrpc_fd_ownership_test(unsigned int *passed,
				      unsigned int *failed)
{
	fd_table *original = task_current() ? task_current()->files : NULL;
	file *owner = file_new();
	file *foreign = file_new();
	file *alias = file_new();
	file *current;
	int owner_fd = -1, alias_fd = -1;

	if (task_current() && !task_current()->files) {
		task_current()->files = fdtable_new();
		if (!task_current()->files) {
			(*failed)++;
			goto out;
		}
	}

#define fdcheck(_condition, _message)                                          \
	do {                                                                   \
		if (_condition)                                                \
			(*passed)++;                                           \
		else {                                                         \
			(*failed)++;                                           \
			log_error("FAIL: %s", _message);                       \
		}                                                              \
	} while (0)
	fdcheck(owner && foreign && alias,
		"allocate file identities for descriptor ownership tests");
	if (!owner || !foreign || !alias)
		goto out;
	owner_fd = fd_install(owner, 0, FD_CLOEXEC);
	fdcheck(owner_fd >= 0, "install an owned descriptor");
	if (owner_fd < 0)
		goto out;
	fdcheck(fd_close_exact(owner_fd, foreign) == ESTALE,
		"refuse to close a descriptor naming another file");
	current = fd_get(owner_fd);
	fdcheck(current == owner, "leave the mismatched descriptor installed");
	file_unref(current);
	file_ref(owner);
	fdcheck(fd_close_exact(owner_fd, owner) == 0,
		"close the descriptor while its exact file still matches");
	alias_fd = fd_install_at(owner_fd, foreign, FD_CLOEXEC);
	fdcheck(alias_fd == owner_fd &&
			fd_close_exact(owner_fd, owner) == ESTALE,
		"refuse a stale close after the descriptor number is reused");
	current = fd_get(owner_fd);
	fdcheck(current == foreign, "leave the reused descriptor untouched");
	file_unref(current);
	file_unref(owner);
	owner = NULL;
	fdcheck(fd_close(owner_fd) == 0, "close the reused descriptor");
	foreign = NULL;
	alias_fd = fd_install(alias, 0, FD_CLOEXEC);
	fdcheck(alias_fd >= 0, "install an alias descriptor");
	if (alias_fd >= 0) {
		int other_fd = fd_install(file_ref(alias), 0, FD_CLOEXEC);

		fdcheck(other_fd >= 0 && fd_close_exact(alias_fd, alias) == 0,
			"close one descriptor of an aliased file");
		current = fd_get(other_fd);
		fdcheck(current == alias,
			"keep the other alias open after an exact close");
		file_unref(current);
		if (fd_close(other_fd) == 0) {
			alias = NULL;
			fdcheck(true, "close the remaining alias");
		} else {
			fdcheck(false, "close the remaining alias");
		}
	}
out:
	if (owner)
		file_unref(owner);
	if (foreign)
		file_unref(foreign);
	if (alias)
		file_unref(alias);
	if (task_current() && task_current()->files != original) {
		fdtable_unref(task_current()->files);
		task_current()->files = original;
	}
#undef fdcheck
}

/* An IOMMU that takes any stream, and translates or not as it is told. */
struct fastrpc_test_iommu {
	uint32_t storage[512];
	fdt tree;
	iommu_provider provider;
	device *dev;
	device parent;
	bool direct;
};

struct fastrpc_test_domain {
	iommu_domain core;
	struct {
		uint64_t iova, physical;
		size_t size;
	} maps[16];
};

static iommu_domain *fastrpc_test_domain_alloc(iommu_provider *provider,
					       device *consumer,
					       const iommu_fwspec *specs,
					       unsigned int count)
{
	struct fastrpc_test_iommu *test = provider->private;
	struct fastrpc_test_domain *domain = zalloc(sizeof(*domain));

	(void)consumer;
	(void)specs;
	(void)count;
	if (!domain)
		return NULL;
	domain->core.private = domain;
	domain->core.aperture_end = UINT64_MAX;
	domain->core.dma_direct = test->direct;
	return &domain->core;
}

static void fastrpc_test_domain_free(iommu_domain *domain)
{
	free(domain->private);
}

static int fastrpc_test_iommu_attach(iommu_domain *domain, device *consumer,
				     const iommu_fwspec *specs,
				     unsigned int count)
{
	(void)domain;
	(void)consumer;
	return specs && count == 1 ? 0 : EINVAL;
}

/* What is still mapped must not lose its streams. */
static int fastrpc_test_iommu_detach(iommu_domain *domain, device *consumer)
{
	struct fastrpc_test_domain *test = domain->private;

	(void)consumer;
	for (size_t i = 0; i < ARRAY_SIZE(test->maps); i++)
		if (test->maps[i].size)
			return EBUSY;
	return 0;
}

static int fastrpc_test_iommu_map(iommu_domain *domain, uint64_t iova,
				  uint64_t physical, size_t size,
				  unsigned int prot)
{
	struct fastrpc_test_domain *test = domain->private;

	(void)prot;
	for (size_t i = 0; i < ARRAY_SIZE(test->maps); i++) {
		if (test->maps[i].size)
			continue;
		test->maps[i].iova = iova;
		test->maps[i].physical = physical;
		test->maps[i].size = size;
		return 0;
	}
	return ENOSPC;
}

/* Whole pieces, or the front of one: what is mapped at once may go in parts. */
static size_t fastrpc_test_iommu_unmap(iommu_domain *domain, uint64_t iova,
				       size_t size)
{
	struct fastrpc_test_domain *test = domain->private;
	size_t done = 0;

	for (size_t i = 0; i < ARRAY_SIZE(test->maps) && done < size; i++) {
		size_t part;

		if (!test->maps[i].size || test->maps[i].iova != iova + done)
			continue;
		part = MIN(size - done, test->maps[i].size);
		test->maps[i].iova += part;
		test->maps[i].physical += part;
		test->maps[i].size -= part;
		done += part;
		/* The next piece may be anywhere. */
		i = SIZE_MAX;
	}
	return done;
}

static uint64_t fastrpc_test_iommu_physical(iommu_domain *domain, uint64_t iova)
{
	struct fastrpc_test_domain *test = domain->private;

	for (size_t i = 0; i < ARRAY_SIZE(test->maps); i++)
		if (iova >= test->maps[i].iova &&
		    iova - test->maps[i].iova < test->maps[i].size)
			return test->maps[i].physical + iova -
			       test->maps[i].iova;
	return UINT64_MAX;
}

static const iommu_ops fastrpc_test_iommu_ops = {
	.domain_alloc = fastrpc_test_domain_alloc,
	.domain_free = fastrpc_test_domain_free,
	.attach_dev = fastrpc_test_iommu_attach,
	.detach_dev = fastrpc_test_iommu_detach,
	.map = fastrpc_test_iommu_map,
	.unmap = fastrpc_test_iommu_unmap,
	.iova_to_phys = fastrpc_test_iommu_physical,
};

static int fastrpc_test_iommu_probe(device *dev)
{
	struct fastrpc_test_iommu *test =
	    *(struct fastrpc_test_iommu **)dev->data;

	test->provider = (iommu_provider){.dev = dev, .private = test,
					  .ops = &fastrpc_test_iommu_ops,
					  .iommu_cells = 1};
	return iommu_provider_register(&test->provider);
}

static int fastrpc_test_iommu_remove(device *dev)
{
	struct fastrpc_test_iommu *test =
	    *(struct fastrpc_test_iommu **)dev->data;

	return iommu_provider_unregister(&test->provider);
}

static const driver fastrpc_test_iommu_driver = {
	.id = "fastrpc-test-iommu", .name = "FastRPC test IOMMU",
	.type = DRIVER_GENERIC, .data_size = sizeof(struct fastrpc_test_iommu *),
	.probe = fastrpc_test_iommu_probe, .remove = fastrpc_test_iommu_remove,
};

/* A context bank in path, with cells numbers in its "reg", the first one session. */
static int fastrpc_test_add_bank(fdt tree, const char *path, uint32_t stream,
				 unsigned int cells, uint32_t session)
{
	const fdt32_t spec[] = {cpu_to_fdt32(1), cpu_to_fdt32(stream)};
	const fdt32_t reg[] = {cpu_to_fdt32(session), 0};
	int parent = of_path_offset(tree, path), node;
	char name[24];

	snprintf(name, sizeof(name), "compute-cb@%u", stream);
	if (parent < 0 || (node = fdt_add_subnode(tree, parent, name)) < 0 ||
	    fdt_setprop_string(tree, node, "compatible",
			       "qcom,fastrpc-compute-cb") ||
	    fdt_setprop(tree, node, "iommus", spec, sizeof(spec)) ||
	    (cells && fdt_setprop(tree, node, "reg", reg,
				  cells * sizeof(*reg))))
		return EINVAL;
	return 0;
}

static int fastrpc_test_iommu_init(struct fastrpc_test_iommu *test)
{
	static const char *const names[] = {"fastrpc", "fastrpc-none"};
	const fdt32_t spec[] = {cpu_to_fdt32(1), cpu_to_fdt32(64)};
	int node, r;

	test->tree = test->storage;
	if (fdt_create_empty_tree(test->tree, sizeof(test->storage)) ||
	    (node = fdt_add_subnode(test->tree, 0, "iommu")) < 0 ||
	    fdt_setprop_u32(test->tree, node, "phandle", 1) ||
	    fdt_setprop_u32(test->tree, node, "#iommu-cells", 1) ||
	    (node = fdt_add_subnode(test->tree, 0, "edge")) < 0 ||
	    fdt_setprop(test->tree, node, "iommus", spec, sizeof(spec)))
		return EINVAL;
	for (size_t i = 0; i < ARRAY_SIZE(names); i++)
		if ((node = fdt_add_subnode(test->tree, 0, names[i])) < 0 ||
		    fdt_setprop_string(test->tree, node, "compatible",
				       "qcom,fastrpc") ||
		    fdt_setprop_string(test->tree, node, "label", "cdsp"))
			return EINVAL;
	if (fastrpc_test_add_bank(test->tree, "/fastrpc", 1, 1, 1) ||
	    fastrpc_test_add_bank(test->tree, "/fastrpc", 2, 0, 0) ||
	    fastrpc_test_add_bank(test->tree, "/fastrpc", 3, 1, 1) ||
	    fastrpc_test_add_bank(test->tree, "/fastrpc", 4, 1, 4) ||
	    fastrpc_test_add_bank(test->tree, "/fastrpc", 5, 2, 5) ||
	    fastrpc_test_add_bank(test->tree, "/fastrpc-none", 6, 0, 0) ||
	    fastrpc_test_add_bank(test->tree, "/fastrpc-none", 7, 2, 7))
		return EINVAL;
	strlcpy(test->parent.id, "fastrpc-test-edge", sizeof(test->parent.id));
	test->parent.numa_nid = -1;
	test->parent.of = (of_node){.fdt = &test->tree,
				    .node = of_path_offset(test->tree, "/edge")};
	test->dev = device_create_by_driver(&fastrpc_test_iommu_driver);
	if (!test->dev)
		return ENOMEM;
	*(struct fastrpc_test_iommu **)test->dev->data = test;
	strlcpy(test->dev->id, "fastrpc-test-iommu", sizeof(test->dev->id));
	test->dev->of = (of_node){.fdt = &test->tree,
				  .node = of_path_offset(test->tree, "/iommu")};
	r = device_register(drv_system, test->dev);
	return r ?: driver_call_probe(test->dev);
}

/* Which banks a probe has, or none and an error, never what all files share. */
static void fastrpc_translation_test(unsigned int *passed, unsigned int *failed)
{
	/* The device keeps the tree after its removal: never freed. */
	struct fastrpc_test_iommu *test = zalloc(sizeof(*test));
	of_node banks, none;
	uint32_t sessions = 0;
	bool translated = false;
	int r;

#define bankcheck(_condition, _message)                                        \
	do {                                                                   \
		if (_condition)                                                \
			(*passed)++;                                           \
		else {                                                         \
			(*failed)++;                                           \
			log_error("FAIL: %s", _message);                       \
		}                                                              \
	} while (0)
	r = test ? fastrpc_test_iommu_init(test) : ENOMEM;
	bankcheck(!r, "start an IOMMU for context banks");
	if (r)
		goto out;
	banks = (of_node){.fdt = &test->tree,
			  .node = of_path_offset(test->tree, "/fastrpc")};
	none = (of_node){.fdt = &test->tree,
			 .node = of_path_offset(test->tree, "/fastrpc-none")};
	r = fastrpc_test_banks_init(&test->parent, &banks, FASTRPC_DOMAIN_CDSP,
				    &translated, &sessions);
	bankcheck(!r && translated && sessions == (BIT(1) | BIT(4)),
		  "use each session once, and no bank without one");
	r = fastrpc_test_banks_init(&test->parent, &none, FASTRPC_DOMAIN_CDSP,
				    &translated, &sessions);
	bankcheck(r == ENODEV && translated && !sessions,
		  "no device if no bank has a session");
	bankcheck(!fastrpc_test_banks_removal(&test->parent, &banks,
					      FASTRPC_DOMAIN_CDSP),
		  "leave the banks to the next channel, whoever is open still");
	r = iommu_attach_device(&test->parent);
	bankcheck(!r && iommu_device_is_attached(&test->parent),
		  "translate for the parent as a whole");
	r = fastrpc_test_banks_init(&test->parent, &banks, FASTRPC_DOMAIN_CDSP,
				    &translated, &sessions);
	bankcheck(r == ENOTSUP && !translated && !sessions,
		  "no device if all files would share the parent's translations");
	bankcheck(!iommu_detach_device(&test->parent), "detach the parent");
	test->direct = true;
	r = iommu_attach_device(&test->parent);
	bankcheck(!r && !fastrpc_test_banks_init(&test->parent, &banks,
						 FASTRPC_DOMAIN_CDSP,
						 &translated, &sessions) &&
		      !translated && !sessions,
		  "direct memory if the parent's IOMMU leaves addresses alone");
	bankcheck(!iommu_detach_device(&test->parent),
		  "detach the parent again");
	r = fastrpc_test_banks_init(&test->parent, &none, FASTRPC_DOMAIN_CDSP,
				    &translated, &sessions);
	bankcheck(!r && !translated,
		  "sessions do not matter if the banks do not translate");
out:
	if (test && test->provider.registered)
		bankcheck(!device_unregister(test->dev),
			  "remove the IOMMU for context banks");
#undef bankcheck
}

static int qcom_fastrpc_selftest(void)
{
	struct fastrpc_fixture *fixture = zalloc(sizeof(*fixture));
	uint8_t *payload = zalloc(2048);
	fastrpc_direct_config direct;
	fastrpc_domain_desc domain;
	of_node iommu_node;
	uint64_t pages[] = {
	    UINT64_C(0x81000000), UINT64_C(0x82000000)};
	fastrpc_protocol_buffer buffers[] = {
	    {.remote_address = UINT64_C(0x10010000),
	     .length = 3},
	    {.remote_address = UINT64_C(0x10011000),
	     .length = 5},
	};
	uint32_t scalars = FASTRPC_SCALARS(5, 1, 1);
	static const char *const advertised[] = {
	    "fastrpcglink-apps-dsp",
	    "fastrpcsmd-apps-dsp",
	    "apr_audio_svc",
	};
	fastrpc_protocol_layout layout;
	fastrpc_wire_response response = {0};
	unsigned int passed = 0, failed = 0;
	int r = 0;
#define check(_condition, _message)                                            \
	do {                                                                   \
		if (_condition)                                                \
			passed++;                                              \
		else {                                                         \
			failed++;                                              \
			log_error("FAIL: %s", _message);                       \
		}                                                              \
	} while (0)
	r = fastrpc_test_tree(fixture, false);
	if (r)
		goto out;
	fastrpc_fd_ownership_test(&passed, &failed);
	fastrpc_translation_test(&passed, &failed);
	check(!fastrpc_test_user_ref_lifetime(),
	      "do not revive a FastRPC user after its final reference is dropped");
	check(!fastrpc_test_context_lifetime(),
	      "keep timed-out context state alive through close and late response");
	check(!fastrpc_test_remove_drain(),
	      "removal claims every context before a concurrent reaper frees it");
	check(!fastrpc_test_remove_reaps_all(),
	      "remove drains every timed-out context before releasing a channel");
	check(!fastrpc_test_late_response_lookup(),
	      "route a late response to the quarantined context after slot reuse");
	check(!fastrpc_test_late_response_callback(),
	      "route a late DSP response after a context slot is reused");
	check(!fastrpc_test_parallel_calls(),
	      "a call the DSP does not answer holds up no other and no removal");
	check(!fastrpc_test_remote(),
	      "what the DSP may still write to is kept until it is stopped");
	check(!fastrpc_test_program_calls(),
	      "a program's call takes as long as the DSP does, or until a signal");
	check(!fastrpc_test_banks(),
	      "give each file a bank, for as long as the DSP may use it");
	check(!fastrpc_test_user_limit(),
	      "calls of a user that were never answered count towards its limit");
	r = fastrpc_select_domain(&fixture->fastrpc, &domain);
	check(!r &&
		  domain.domain == FASTRPC_DOMAIN_SDSP && !domain.secure &&
		  !strcmp(domain.name, "sdsp"),
	      "select SDSP from an explicit label");
	check(!fastrpc_select_domain(&fixture->glink, &domain) &&
		  domain.domain == FASTRPC_DOMAIN_SDSP &&
		  !strcmp(domain.name, "sdsp"),
	      "map the legacy dsps GLINK edge to SDSP");
	check(!fastrpc_direct_config_parse(&fixture->fastrpc, &direct) &&
			  direct.vmcount == 4 && direct.vmids[0] == 3 &&
			  direct.vmids[1] == 15 && direct.vmids[2] == 5 &&
			  direct.vmids[3] == 6 && direct.has_region &&
			  direct.region_size == 0x1000000 &&
			  direct.alignment == 0x400000 &&
			  direct.alloc_start == 0 &&
			  direct.alloc_end == 0x80000000 &&
			  !direct.region_fixed &&
			  direct.region.node ==
			      of_path_offset(fixture->tree,
					      "/reserved-memory/fastrpc"),
	      "parse FastRPC VMIDs and the direct-mapping pool");
	check(!fastrpc_select_direct_config(&fixture->fastrpc,
					    FASTRPC_DOMAIN_SDSP, &direct) &&
			  direct.vmcount == 4 && direct.has_region &&
			  direct.region.node ==
			      of_path_offset(fixture->tree,
					      "/reserved-memory/fastrpc"),
	      "prefer configuration on an explicit FastRPC node");
	check(fastrpc_vmid_mask(direct.vmids, direct.vmcount) ==
			  (BIT(3) | BIT(15) | BIT(5) | BIT(6)),
	      "build the SCM destination mask from the DT VMIDs");
	check(!fastrpc_select_direct_config(&fixture->vendor_edge,
					    FASTRPC_DOMAIN_SDSP, &direct) &&
			  direct.vmcount == 4 && direct.vmids[0] == 3 &&
			  direct.vmids[1] == 15 && direct.vmids[2] == 5 &&
			  direct.vmids[3] == 6 && direct.has_region &&
			  direct.region_size == 0x1000000 &&
			  direct.alignment == 0x400000 &&
			  direct.region.node ==
			      of_path_offset(fixture->tree,
					      "/reserved-memory/fastrpc"),
	      "assign the vendor FastRPC memory to the DSP VMIDs");
	struct fastrpc_fixture *restricted = zalloc(sizeof(*restricted));

	check(restricted &&
		  !fastrpc_test_tree(restricted, true) &&
		  !fastrpc_select_direct_config(&restricted->vendor_edge,
						FASTRPC_DOMAIN_SDSP, &direct) &&
		  !direct.vmcount && direct.has_region,
	      "keep vendor FastRPC memory HLOS-owned with restrict-access");
	free(restricted);
	check(fastrpc_select_direct_config(NULL, FASTRPC_DOMAIN_SDSP,
					   &direct) == ENOENT &&
		  !direct.vmcount && !direct.has_region,
	      "clear the direct configuration for a missing node");
	check(fastrpc_direct_config_parse(&fixture->glink, &direct) == ENOENT,
	      "leave a vendor GLINK edge without a direct-mapping pool");
	check(fastrpc_direct_config_parse(NULL, &direct) == ENOENT &&
	      !direct.vmcount && !direct.has_region,
	      "treat an OF-less RPMsg channel as having no direct pool");
	int config_node = fixture->fastrpc.node;
	fdt32_t bad_range[4] = {
	    cpu_to_fdt32(0), cpu_to_fdt32(0x1000), cpu_to_fdt32(0),
	    cpu_to_fdt32(0x1000)};
	fdt32_t full_range[4] = {
	    cpu_to_fdt32(0), cpu_to_fdt32(0), cpu_to_fdt32(0),
	    cpu_to_fdt32(0x80000000)};
	fdt32_t fixed_mem = cpu_to_fdt32(4);
	fdt32_t dynamic_mem = cpu_to_fdt32(3);

	int region_node = of_path_offset(fixture->tree,
					  "/reserved-memory/fastrpc");

	if (region_node < 0 ||
	    fdt_setprop(fixture->tree, region_node, "alloc-ranges", bad_range,
			sizeof(bad_range))) {
		r = EINVAL;
		goto out;
	}
	check(fastrpc_direct_config_parse(&fixture->fastrpc, &direct) ==
		  ENOSPC,
	      "reject an aligned range that starts beyond its end");
	if (fdt_setprop(fixture->tree, region_node, "alloc-ranges", full_range,
			sizeof(full_range))) {
		r = EINVAL;
		goto out;
	}
	if (fdt_setprop(fixture->tree, config_node, "memory-region", &fixed_mem,
			sizeof(fixed_mem))) {
		r = EINVAL;
		goto out;
	}
	check(!fastrpc_direct_config_parse(&fixture->fastrpc, &direct) &&
			  direct.has_region && direct.region_fixed &&
			  direct.region_size == 0x200000 &&
			  direct.alloc_start == 0x90000000 &&
			  direct.alloc_end == 0x90200000,
	      "parse a fixed reserved-memory reg tuple");
	check(!fastrpc_test_fixed_pool_allocation(),
	      "fit a fixed reserved-memory pool without an alignment overrun");
	check(!fastrpc_test_pool_release_failure(),
	      "retain an assigned pool when secure ownership restore fails");
	check(!fastrpc_test_orphan_release_race(),
	      "release an orphan channel only once when reaping races with close");
	check(!fastrpc_test_open_release_race(),
	      "release a channel after open allocation fails during removal");
	check(!fastrpc_test_timeout_retention(),
	      "retain a timed-out context until a response completes it");
	check(!fastrpc_test_dma_table_ownership(),
	      "keep a DMA record owned by a different descriptor table");
	check(!fastrpc_test_dma_table_exec(),
	      "drop only the DMA records whose descriptors an exec closed");
	check(!fastrpc_test_dma_table_reclaim(),
	      "drop DMA records when their descriptor table is destroyed");
	check(!fastrpc_test_remove_devfs_busy(),
	      "retain a devfs registration while a binder is active");
	check(!fastrpc_test_devfs_terminal_error(),
	      "finish channel cleanup after a permanent devfs error");
	if (fdt_setprop(fixture->tree, config_node, "memory-region",
			&dynamic_mem, sizeof(dynamic_mem))) {
		r = EINVAL;
		goto out;
	}

	if (fdt_setprop_empty(fixture->tree, config_node, "qcom,vmids")) {
		r = EINVAL;
		goto out;
	}
	check(fastrpc_direct_config_parse(&fixture->fastrpc, &direct) ==
		  EINVAL,
	      "reject an empty FastRPC VMID list");
	if (fdt_delprop(fixture->tree, config_node, "qcom,vmids")) {
		r = EINVAL;
		goto out;
	}
	check(!fastrpc_direct_config_parse(&fixture->fastrpc, &direct) &&
		  !direct.vmcount && direct.has_region,
	      "allow a direct-mapping pool without VMIDs");
	fixture->fastrpc.node = of_path_offset(
	    fixture->tree, "/remoteproc/glink-edge/fastrpc");
	fixture->glink.node =
	    of_path_offset(fixture->tree, "/remoteproc/glink-edge");
	fixture->vendor.node =
	    of_path_offset(fixture->tree, "/qcom,msm_fastrpc");
	if (fixture->fastrpc.node < 0 || fixture->glink.node < 0 ||
	    fixture->vendor.node < 0) {
		r = EINVAL;
		goto out;
	}
	check(!fastrpc_select_iommu_node(&fixture->fastrpc,
					 FASTRPC_DOMAIN_SDSP, &iommu_node) &&
		  of_node_get_fdt(&iommu_node) == fixture->tree &&
		  iommu_node.node ==
		      of_path_offset(
			  fixture->tree,
			  "/remoteproc/glink-edge/fastrpc/compute-cb@0"),
	      "select the FastRPC compute context bank");
	check(!fastrpc_select_iommu_node(&fixture->glink,
					 FASTRPC_DOMAIN_SDSP, &iommu_node) &&
		  of_node_get_fdt(&iommu_node) == fixture->tree &&
		  iommu_node.node ==
		      of_path_offset(
			  fixture->tree,
			  "/qcom,msm_fastrpc/qcom,msm_fastrpc_compute_cb2"),
	      "select the vendor SDSP context bank by label");
	check(!fastrpc_select_iommu_node(&fixture->glink,
					 FASTRPC_DOMAIN_CDSP, &iommu_node) &&
		  iommu_node.node ==
		      of_path_offset(
			  fixture->tree,
			  "/qcom,msm_fastrpc/qcom,msm_fastrpc_compute_cb1"),
	      "select the vendor CDSP context bank by label");
	check(fastrpc_select_iommu_node(&fixture->glink,
					FASTRPC_DOMAIN_MDSP,
					&iommu_node) == ENOENT,
	      "do not guess a vendor context bank for a missing domain");
	const fastrpc_direct_config assigned = {
	    .vmids = {QCOM_SCM_VMID_HLOS, QCOM_SCM_VMID_MSS_MSA,
		      QCOM_SCM_VMID_SSC_Q6, QCOM_SCM_VMID_ADSP_Q6},
	    .vmcount = 4, .has_region = true};
	const fastrpc_direct_config unassigned = {.has_region = true};
	const fastrpc_direct_config host_only = {
	    .vmids = {QCOM_SCM_VMID_HLOS}, .vmcount = 1, .has_region = true};
	const fastrpc_direct_config no_region = {
	    .vmids = {QCOM_SCM_VMID_SSC_Q6}, .vmcount = 1};

	check(fastrpc_sensors_direct(FASTRPC_DOMAIN_SDSP, false, &assigned) &&
		  !fastrpc_sensors_direct(FASTRPC_DOMAIN_ADSP, false,
					  &assigned),
	      "no SMMU for sensors but on a DSP of their own");
	check(!fastrpc_sensors_direct(FASTRPC_DOMAIN_SDSP, false, &unassigned) &&
		  !fastrpc_sensors_direct(FASTRPC_DOMAIN_SDSP, false,
					  &host_only) &&
		  !fastrpc_sensors_direct(FASTRPC_DOMAIN_SDSP, false,
					  &no_region) &&
		  !fastrpc_sensors_direct(FASTRPC_DOMAIN_SDSP, false, NULL),
	      "nor there without memory that is assigned to that DSP");
	check(!fastrpc_sensors_direct(FASTRPC_DOMAIN_SDSP, true, &assigned),
	      "no sensors behind an SMMU that leaves the addresses as they are");
	check(fastrpc_test_sensor_bank(&fixture->glink, FASTRPC_DOMAIN_SDSP) ==
		  -ENODEV,
	      "no sensors with a stream that is not of a context bank");
	iommu_node = (of_node){
	    .fdt = &fixture->tree,
	    .node = of_path_offset(
		fixture->tree, "/remoteproc/glink-edge/fastrpc/compute-cb@0")};
	check(fastrpc_test_sensor_bank(&iommu_node, FASTRPC_DOMAIN_SDSP) ==
		  -ENODEV,
	      "no sensors with a context bank of an unknown session");
	if (fdt_setprop_u32(fixture->tree, iommu_node.node, "reg", 3)) {
		r = EINVAL;
		goto out;
	}
	check(fastrpc_test_sensor_bank(&iommu_node, FASTRPC_DOMAIN_SDSP) == 3 &&
		  fastrpc_test_sensor_bank(&iommu_node, FASTRPC_DOMAIN_ADSP) ==
		      -ENODEV,
	      "sensors with a context bank of the DSP named around it");
	if (fdt_setprop_string(fixture->tree, iommu_node.node, "label",
			       "adsprpc-smd")) {
		r = EINVAL;
		goto out;
	}
	check(fastrpc_test_sensor_bank(&iommu_node, FASTRPC_DOMAIN_ADSP) == 3 &&
		  fastrpc_test_sensor_bank(&iommu_node, FASTRPC_DOMAIN_SDSP) ==
		      -ENODEV,
	      "or of the one it names itself, and of no other");
	for (uint32_t type = 0; type < 10; type++) {
		if (fdt_setprop_u32(fixture->tree, iommu_node.node, "pd-type",
				    type)) {
			r = EINVAL;
			goto out;
		}
		check(fastrpc_test_sensor_bank(&iommu_node,
					       FASTRPC_DOMAIN_ADSP) ==
			  (type == 0 || type == 3 ? 3 : -ENODEV),
		      "sensors with a context bank for them, or for anything");
	}
	if (fdt_delprop(fixture->tree, iommu_node.node, "pd-type")) {
		r = EINVAL;
		goto out;
	}
	fastrpc_bank_desc typed[] = {
	    {.type = FASTRPC_BANK_USER, .session = 7},
	    {.type = FASTRPC_BANK_SENSORS, .session = 4, .has_session = true,
	     .named = true},
	    {.type = 2, .session = 5},
	    {.type = FASTRPC_BANK_ROOT, .session = 3},
	};
	size_t picked = SIZE_MAX;

	check(!fastrpc_banks_pick(typed, ARRAY_SIZE(typed), 0, FASTRPC_ROOT_PD,
				  &picked) && picked == 3 &&
		  !fastrpc_banks_pick(typed, ARRAY_SIZE(typed), 8,
				      FASTRPC_ROOT_PD, &picked) && picked == 0 &&
		  fastrpc_banks_pick(typed, ARRAY_SIZE(typed), 9,
				     FASTRPC_ROOT_PD, &picked) == EBUSY,
	      "the root domain gets its own bank, then one of the users'");
	check(!fastrpc_banks_pick(typed, ARRAY_SIZE(typed), 13,
				  FASTRPC_SENSORS_PD, &picked) && picked == 1 &&
		  fastrpc_banks_pick(typed, ARRAY_SIZE(typed), 2,
				     FASTRPC_SENSORS_PD, &picked) == EBUSY &&
		  fastrpc_banks_pick(typed, 1, 0, FASTRPC_SENSORS_PD,
				     &picked) == ENODEV,
	      "the sensors get theirs, and no other in its place");
	fastrpc_bank_desc numbered[] = {
	    {.session = 255, .has_session = true},
	    {.session = 256, .has_session = true},
	    {.session = 256, .has_session = true},
	    {.session = 255, .has_session = true},
	    {.session = 0},
	    {.session = 0, .has_session = true},
	};

	check(fastrpc_banks_check(numbered, ARRAY_SIZE(numbered), 32) == 3 &&
		  !numbered[0].unusable && !numbered[1].unusable &&
		  numbered[2].unusable && numbered[3].unusable &&
		  numbered[4].unusable && !numbered[5].unusable,
	      "a session is of one bank only, and none is not zero");
	check(fastrpc_banks_check(numbered, ARRAY_SIZE(numbered), 56) == 2 &&
		  !numbered[0].unusable && numbered[1].unusable &&
		  numbered[2].unusable && !numbered[5].unusable,
	      "a session has to fit into the address");
	check(fastrpc_session_shift(&iommu_node) == 32,
	      "the session is above 32 bits of address");
	if (fdt_delprop(fixture->tree, iommu_node.node, "label") ||
	    fdt_delprop(fixture->tree, fixture->fastrpc.node, "label")) {
		r = EINVAL;
		goto out;
	}
	iommu_node.node = of_path_offset(
	    fixture->tree, "/remoteproc/glink-edge/fastrpc/compute-cb@0");
	check(fastrpc_test_sensor_bank(&iommu_node, FASTRPC_DOMAIN_SDSP) ==
		  -ENODEV,
	      "no sensors with a context bank that nothing names");
	/* The offsets of the nodes behind it are used again. */
	if (fdt_delprop(fixture->tree, iommu_node.node, "reg") ||
	    fdt_setprop_string(fixture->tree, fixture->fastrpc.node, "label",
			       "sdsp")) {
		r = EINVAL;
		goto out;
	}
	unsigned int matched = 0;

	for (size_t i = 0; i < ARRAY_SIZE(advertised); i++)
		if (fastrpc_channel_match(&fixture->fastrpc, advertised[i]))
			matched++;
	check(matched == 2 &&
		  fastrpc_channel_match(&fixture->fastrpc,
					"fastrpcglink-apps-dsp") &&
		  fastrpc_channel_match(&fixture->fastrpc,
					"fastrpcsmd-apps-dsp") &&
		  !fastrpc_channel_match(&fixture->fastrpc,
					 "apr_audio_svc"),
	      "match the advertised FastRPC GLINK and SMD channels");
	int node =
	    of_path_offset(fixture->tree, "/remoteproc/glink-edge/fastrpc");

	if (fdt_delprop(fixture->tree, node, "qcom,smd-channels") ||
	    fdt_setprop_empty(fixture->tree, node, "qcom,glink-channels")) {
		r = EINVAL;
		goto out;
	}
	check(!fastrpc_channel_match(&fixture->fastrpc,
				     "fastrpcglink-apps-dsp"),
	      "reject an empty advertised channel list");
	if (fdt_delprop(fixture->tree, node, "qcom,glink-channels") ||
	    fdt_delprop(fixture->tree, node, "label")) {
		r = EINVAL;
		goto out;
	}
	check(!fastrpc_channel_match(&fixture->fastrpc,
				     "fastrpcsmd-apps-dsp"),
	      "reject a missing advertised channel list");
	check(!fastrpc_select_domain(&fixture->fastrpc, &domain) &&
		  domain.domain == FASTRPC_DOMAIN_SDSP,
	      "infer SDSP from the SLPI remoteproc ancestry");
	check(FASTRPC_SCALARS_INBUFS(scalars) == 1 &&
		  FASTRPC_SCALARS_OUTBUFS(scalars) == 1 &&
		  FASTRPC_SCALARS_LENGTH(scalars) == 2,
	      "decode input and output scalar counts");
	check(FASTRPC_SCALARS(0, 1, 1) == 0x10100U &&
		  FASTRPC_SENSORS_PD == 2U,
	      "encode the sensors capability query handle and method");
	check(fastrpc_invoke_allowed(false, true, FASTRPC_DSP_UTILITIES_HANDLE) &&
		  !fastrpc_invoke_allowed(false, true, FASTRPC_INIT_HANDLE) &&
		  !fastrpc_invoke_allowed(false, false,
					   FASTRPC_DSP_UTILITIES_HANDLE) &&
		  fastrpc_invoke_allowed(true, false, FASTRPC_INIT_HANDLE),
	      "leave static utility calls to the remote policy for userspace");
	check(fastrpc_remote_status(0) == 0 &&
			  fastrpc_remote_status(-EPERM) == -EPERM &&
			  fastrpc_remote_status(17) == 17 &&
			  fastrpc_remote_status(INT32_MIN) == INT32_MIN &&
			  fastrpc_remote_status(FASTRPC_DSP_UNSUPPORTED_API) ==
			      -EOPNOTSUPP,
		      "preserve remote status and unsupported-API translation");
	intn_t ioctl_result = 0;

	check(fastrpc_remote_result(17, &ioctl_result) == 0 &&
			  ioctl_result == 17 &&
			  fastrpc_remote_result(INT32_MAX, &ioctl_result) == 0 &&
			  ioctl_result == INT32_MAX &&
			  fastrpc_remote_result(-EPERM, &ioctl_result) == EPERM &&
			  fastrpc_remote_result(
			      fastrpc_remote_status(FASTRPC_DSP_UNSUPPORTED_API),
			      &ioctl_result) == EOPNOTSUPP &&
			  fastrpc_remote_result(INT32_MIN, &ioctl_result) == EIO,
		      "deliver positive results and map negative status to errno");
	/* The program gets -0x7ffffbf2, which is 0x8000040e again: no errno has such a number. */
	check(fastrpc_remote_result((int32_t)0x8000040eU, &ioctl_result) == 0x7ffffbf2,
	      "keep the number of an error of the DSP's own");
	size_t array_size = 0;

	check(fastrpc_user_range_valid(VIRT_USER_START, 1) &&
			  fastrpc_user_range_valid((uint64_t)VIRT_USER_END - 4U, 4) &&
			  !fastrpc_user_range_valid((uint64_t)VIRT_USER_START - 1U,
						    1) &&
			  !fastrpc_user_range_valid((uint64_t)VIRT_USER_END, 1) &&
			  !fastrpc_user_range_valid((uint64_t)VIRT_USER_END - 1U,
						    2) &&
			  !fastrpc_user_range_valid(UINT64_MAX, 2) &&
			  !fastrpc_user_range_valid(VIRT_USER_START, 0),
		      "accept only non-wrapping user ranges in the user half");
	check(fastrpc_user_array_size(FASTRPC_MAX_ARGS,
				      sizeof(struct fastrpc_invoke_args),
				      &array_size) &&
			  array_size ==
			      FASTRPC_MAX_ARGS *
				  sizeof(struct fastrpc_invoke_args) &&
			  !fastrpc_user_array_size(2, SIZE_MAX, &array_size),
		      "reject overflowing invoke argument arrays");
	check(!fastrpc_user_buffer_check(VIRT_USER_START, 16, -1) &&
			  fastrpc_user_buffer_check(0, 0, -1) == 0 &&
			  fastrpc_user_buffer_check(UINT64_MAX - 7U, 16, -1) ==
			      EFAULT &&
			  fastrpc_user_buffer_check(VIRT_USER_START, 16, 0) ==
			      ENOTSUP &&
			  fastrpc_user_buffer_check(
			      VIRT_USER_START, FASTRPC_MAX_BUFFER_SIZE + 1U,
			      -1) == E2BIG,
		      "reject wrapped buffers and non-inline invoke fds");
	struct fastrpc_ioctl_capability capability = {
	    .attribute_id = 1,
	    .reserved = {0, 0, 0, 0},
	};

	check(fastrpc_capability_reserved_zero(&capability) &&
			  !fastrpc_capability_reserved_zero(NULL),
		      "accept a capability query with zero reserved fields");
	capability.unused = 1;
	check(!fastrpc_capability_reserved_zero(&capability),
		      "reject a nonzero capability compatibility field");
	capability.unused = 0;
	capability.reserved[3] = 1;
	check(!fastrpc_capability_reserved_zero(&capability),
		      "reject a nonzero capability reserved word");
	check(fastrpc_ioctl_supported(FASTRPC_IOCTL_ALLOC_DMA_BUFF) &&
			  fastrpc_ioctl_supported(FASTRPC_IOCTL_FREE_DMA_BUFF) &&
			  fastrpc_ioctl_supported(FASTRPC_IOCTL_INVOKE) &&
			  fastrpc_ioctl_supported(FASTRPC_IOCTL_INIT_ATTACH) &&
			  fastrpc_ioctl_supported(FASTRPC_IOCTL_INIT_ATTACH_SNS) &&
			  fastrpc_ioctl_supported(FASTRPC_IOCTL_GET_DSP_INFO) &&
			  !fastrpc_ioctl_supported(_IO('R', 5)) &&
			  !fastrpc_ioctl_supported(_IO('R', 6)) &&
			  !fastrpc_ioctl_supported(_IO('R', 7)) &&
			  !fastrpc_ioctl_supported(_IO('R', 9)) &&
			  !fastrpc_ioctl_supported(_IO('R', 10)) &&
			  !fastrpc_ioctl_supported(_IO('R', 11)) &&
			  !fastrpc_ioctl_supported(_IO('R', 12)),
		      "expose no unsupported create or mapping ioctls");
	check(fastrpc_node_permissions(
		  "fastrpc-permission-selftest", FASTRPC_DOMAIN_CDSP, false,
		  0660, DEVICE_GID_FASTRPC, "system_u:object_r:device_t:s0"),
	      "restrict synthetic FastRPC node to its group");
	check(fastrpc_node_permissions(
		  "fastrpc-selftest-secure", FASTRPC_DOMAIN_CDSP, true, 0600, 0,
		  "system_u:object_r:device_t:s0"),
	      "leave a secure node to root");
	/* A DSP that starts anew makes it a second time. */
	for (unsigned int i = 0; i < 2; i++)
		check(fastrpc_node_permissions(
			  "fastrpc-adsp-secure", FASTRPC_DOMAIN_ADSP, true,
			  0660, DEVICE_GID_FASTRPC_SENSORS,
			  "system_u:object_r:fastrpc_adsp_secure_device_t:s0"),
		      "give the secure node of the ADSP to the sensors' group alone");
	check(fastrpc_device_mode(FASTRPC_DOMAIN_SDSP, true) == 0600 &&
		  !fastrpc_device_gid(FASTRPC_DOMAIN_SDSP, true) &&
		  fastrpc_device_mode(FASTRPC_DOMAIN_ADSP, false) == 0660 &&
		  fastrpc_device_gid(FASTRPC_DOMAIN_ADSP, false) ==
		      DEVICE_GID_FASTRPC,
	      "restrict FastRPC channel modes");
	uint32_t info_value, info_length, info_output;

	check(!fastrpc_dsp_info_lengths(FASTRPC_MAX_DSP_ATTRIBUTES,
					 &info_value, &info_length,
					 &info_output) &&
		  info_value == FASTRPC_MAX_DSP_ATTRIBUTES - 1U &&
		  info_length == sizeof(uint32_t) &&
		  info_output == (FASTRPC_MAX_DSP_ATTRIBUTES - 1U) *
					 sizeof(uint32_t),
	      "size the DSP capability query as 256 words");
	check(fastrpc_dsp_info_lengths(1, &info_value, &info_length,
				       &info_output) == EINVAL &&
		  fastrpc_dsp_info_lengths(FASTRPC_MAX_DSP_ATTRIBUTES + 1U,
					    &info_value, &info_length,
					    &info_output) ==
		      EINVAL,
	      "reject DSP capability queries without an output word");
	r = fastrpc_protocol_layout_init(&layout, payload, 2048U, scalars,
					ARRAY_SIZE(buffers));
	if (r)
		goto out;
	check(layout.nscalars == 2 && layout.page_count == 2 &&
		  layout.metadata_size == 468 && layout.payload_size == 512,
	      "lay out metadata and align the remote payload");
	check((uint8_t *)layout.pages == payload + 48 &&
		  (uint8_t *)layout.fdlist == payload + 80 &&
		  (uint8_t *)layout.crclist == payload + 208 &&
		  (uint8_t *)layout.poll == payload + 464,
	      "place the FD, CRC and poll trailers where the DSP expects them");
	check(!fastrpc_protocol_populate(&layout,
					 scalars,
					 buffers,
					 ARRAY_SIZE(buffers),
					 pages,
					 ARRAY_SIZE(buffers)),
	      "populate request buffers and page lists");
	check(layout.args[0].buf.pv == buffers[0].remote_address &&
		  layout.args[0].buf.length == 3 &&
		  layout.invokes[0].count == 1 &&
		  layout.invokes[0].first_page == 0 &&
		  layout.pages[0].address == pages[0] &&
		  layout.pages[0].size == PAGE_SIZE &&
		  layout.args[1].buf.pv == buffers[1].remote_address &&
		  layout.args[1].buf.length == 5 &&
		  layout.invokes[1].count == 1 &&
		  layout.invokes[1].first_page == 1 &&
		  layout.pages[1].address == pages[1] &&
		  layout.pages[1].size == PAGE_SIZE,
	      "encode one translated contiguous region per buffer");
	uint64_t context = fastrpc_context_id(7, 0x1234, 2);

	check(context == UINT64_C(0x12340702) &&
		  fastrpc_context_slot(context) == 7 &&
		  fastrpc_context_sequence(context) == 0x1234,
	      "encode context slot, sequence and process domain");
	response.ctx = context;
	response.result = 17;
	int32_t remote_result = 0;

	check(!fastrpc_protocol_response(
		  context, &response, sizeof(response), &remote_result) &&
		  remote_result == 17,
	      "accept the matching response");
	check(fastrpc_protocol_response(
		  context, &response, sizeof(response) - 1, &remote_result) ==
		  EINVAL,
	      "reject a truncated response");
	check(fastrpc_protocol_response(context + UINT64_C(0x10000),
					&response,
					sizeof(response),
					&remote_result) == ESTALE,
	      "reject a stale context response");
	response.ctx = FASTRPC_DSP_PD_NOTIFY_CTX;
	check(fastrpc_protocol_response(
		  context, &response, sizeof(response), &remote_result) ==
		  ENOENT,
	      "drop a protection-domain notification");
	check(fastrpc_protocol_layout_init(
		  &layout,
		  payload,
		  2048U,
		  FASTRPC_SCALARS(1, FASTRPC_MAX_ARGS, 1),
		  1) == EINVAL,
	      "reject an oversized scalar list");
	fastrpc_protocol_buffer bad = {
	    .remote_address = 0,
	    .length = 1,
	};
	r = fastrpc_protocol_layout_init(&layout, payload, 2048U,
					FASTRPC_SCALARS(1, 1, 0), 1);
	if (r)
		goto out;
	check(fastrpc_protocol_populate(
		  &layout, FASTRPC_SCALARS(1, 1, 0), &bad, 1, pages, 1) ==
		  EINVAL,
	      "reject a buffer without a remote address");
	bad = (fastrpc_protocol_buffer){
	    .remote_address = UINT64_C(0x10000000),
	    .length = SIZE_MAX,
	};
	check(fastrpc_protocol_populate(
		  &layout, FASTRPC_SCALARS(1, 1, 0), &bad, 1, pages, 1) ==
		  EOVERFLOW,
	      "reject a buffer length that overflows page alignment");
	r = 0;
#undef check
out:
	log_info(
	    "QCOM FastRPC self test: %u passed, %u failed", passed, failed);
	free(payload);
	free(fixture);
	return r ?: failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(qcom_fastrpc,
			 "qcom-fastrpc",
			 "Qualcomm FastRPC protocol and binding",
			 qcom_fastrpc_selftest,
			 SELFTEST_DEFAULT);
