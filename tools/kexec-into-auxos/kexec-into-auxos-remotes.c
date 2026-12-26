// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: the remote processors that go on running after the jump.
 * AuxOS starts most of them again, but some it has no driver for, and may
 * not stop: it must know that they keep to memory it never uses. The tree
 * and the drivers here tell, and /chosen auxiliaryos,remotes, a placeholder
 * until the jump, takes it to AuxOS:
 *   u32 version (2), u32 count, u32 checksum, then per processor u32 phandle, u32 state
 *   and u32 flags (kexec-into-auxos.h), and zeroes to the end. Big-endian.
 *
 * A flag says that something was found to hold. What is not known, a driver
 * or a user of the processor not listed here say, leaves its flag out, and
 * AuxOS then takes no marked page back. No rule depends on the board.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include "kexec-into-auxos-internal.h"

bool remotes_wanted;
s64 remotes_offset;
static struct remote {
	u32 phandle, flags;
	u32 if_off;	/* more flags, which hold while it is off */
	unsigned long state;	/* for remote_state() */
	void *held;		/* for remote_put() */
} remotes[KEXEC_INTO_AUXOS_REMOTES_MAX];
static unsigned int remotes_count;
static bool remotes_full;
static bool remotes_nameless;
static bool remotes_missing;	/* the system has more or fewer of them than are listed */

/* Where a part of the region lies, once it has a place: from its reg, or where the kernel put it. */
static bool region_at(struct device_node *np, int part, u64 *base, u64 *size)
{
	struct reserved_mem *rmem;
	struct resource res;

	if (!of_address_to_resource(np, part, &res)) {
		*base = res.start;
		*size = resource_size(&res);
	} else if (part) {
		return false;
	} else {
		rmem = of_reserved_mem_lookup(np);
		if (!rmem)
			return false;
		*base = rmem->base;
		*size = rmem->size;
	}
	return *size != 0;
}

static u32 bus_cells(struct device_node *np, const char *name)
{
	int len = 0;
	const __be32 *cells = np->parent ? of_get_property(np->parent, name, &len) : NULL;
	u32 count = cells && len == 4 ? be32_to_cpup(cells) : 0;

	return count <= 2 ? count : 0;
}

/* The parts of the region's reg: 0 when it has none and the kernel placed it, -1 when it does not add up. */
static int region_parts(struct device_node *region)
{
	int len = 0, part = (bus_cells(region, "#address-cells") + bus_cells(region, "#size-cells")) * 4;

	if (!of_get_property(region, "reg", &len))
		return 0;
	if (!bus_cells(region, "#address-cells") || !bus_cells(region, "#size-cells") || !len || len % part)
		return -1;
	return len / part;
}

/*
 * Whether np's property names, by one phandle, a region no system uses as
 * RAM. Drivers take a region for one piece: one of several is refused, as
 * what they do with the others is not known.
 */
static bool region_fixed(struct device_node *np, const char *name, int index)
{
	struct device_node *region = of_parse_phandle(np, name, index);
	int parts = region ? region_parts(region) : -1;
	u64 base, size;
	bool fixed = (!parts || parts == 1) && of_get_property(region, "no-map", NULL) &&
		     region_at(region, 0, &base, &size);

	of_node_put(region);
	return fixed;
}

/* The same for each phandle of a property that must name one at least; 0 names none. */
static bool all_regions_fixed(struct device_node *np, const char *name)
{
	const __be32 *cell;
	bool named = false;
	int len = 0;

	cell = of_get_property(np, name, &len);
	if (!cell || len % 4)
		return false;
	for (int i = 0; i < len / 4; i++) {
		if (!be32_to_cpup(cell + i))
			continue;
		if (!region_fixed(np, name, i))
			return false;
		named = true;
	}
	return named;
}

/* Every part of a region that is RAM goes into the list of shared memory, or none is known to. */
static bool region_shared(struct device_node *region)
{
	int parts = region_parts(region);
	u64 base, size;

	if (parts < 0)
		return false;
	for (int part = 0; part < (parts ?: 1); part++)
		if (!region_at(region, part, &base, &size) || !shared_region_add(base, size))
			return false;
	return true;
}

static bool has_child(struct device_node *np, const char *name)
{
	struct device_node *child = of_get_child_by_name(np, name);

	of_node_put(child);
	return child != NULL;
}

/*
 * Whether the tree describes a remote processor: by what the bindings call
 * one, by the channel to it, or by the generic name of the node. AuxOS asks
 * the same (previous-masters.c) and refuses one that is not on the list.
 */
static bool remote_described(struct device_node *np)
{
	static const char *const endings[] = { "-pas", "-pil", "-rproc", "-remoteproc" };
	int len = 0;
	const char *at = (const char *)of_get_property(np, "compatible", &len), *end = at + len;

	if (of_node_name_prefix(np, "remoteproc") || has_child(np, "glink-edge") || has_child(np, "smd-edge"))
		return true;
	for (; at && at < end; at += strnlen(at, end - at) + 1) {
		size_t size = strnlen(at, end - at);
		const char *comma = memchr(at, ',', size), *model = comma ? comma + 1 : at;

		/* "pil-reloc-info" is only where a loader leaves notes */
		if (!strncmp(model, "pil-", 4)) {
			if (size < 5 || strncmp(at + size - 5, "-info", 5))
				return true;
			continue;
		}

		for (unsigned int i = 0; i < ARRAY_SIZE(endings); i++)
			if (size > strlen(endings[i]) &&
			    !strncmp(at + size - strlen(endings[i]), endings[i], strlen(endings[i])))
				return true;
	}
	return false;
}

/*
 * Whether every heap the security processor's clients take buffers from
 * lies in a region of its own. One that is no-map is never RAM; any other
 * goes whole into the list of shared memory, as the processor may keep
 * using a buffer in it, and nothing tells which.
 */
static struct remote_heaps heaps;	/* as found when the plan was armed */
static bool heaps_changed;		/* and another one since */

static bool heaps_apart(void)
{
	struct device_node *np;

	heaps_changed = false;
	if (!remote_heaps_held(&heaps))
		return false;
	for (unsigned int i = 0; i < heaps.count; i++) {
		bool apart = false;

		for_each_of_allnodes(np) {
			const char *name = (const char *)of_get_property(np, "qcom,dma-heap-name", NULL);
			struct device_node *region;

			if (!name || strcmp(name, heaps.name[i]))
				continue;
			region = of_parse_phandle(np, "memory-region", 0);
			apart = region != NULL;
			for (int k = 0; apart && region; k++) {
				apart = region_fixed(np, "memory-region", k) || region_shared(region);
				of_node_put(region);
				region = of_parse_phandle(np, "memory-region", k + 1);
			}
			of_node_put(region);
			of_node_put(np);
			break;
		}
		if (!apart) {
			pr_info("kexec-into-auxos: buffers of heap %s may be with the security processor\n",
				heaps.name[i]);
			return false;
		}
	}
	return true;
}

/*
 * At the jump, while this may still sleep. The programs are gone by then,
 * and their buffers were released as at any program's end. One that is not,
 * and holds a heap that was not looked at, leaves no list.
 */
void remotes_recheck(void)
{
	static struct remote_heaps now;

	if (!remotes_wanted)
		return;
	/* one that was added since, or went */
	remotes_missing = remote_total() != remotes_count;
	heaps_changed = !remote_heaps_held(&now);
	for (unsigned int i = 0; i < now.count; i++) {
		bool known = false;

		for (unsigned int k = 0; k < heaps.count; k++)
			known |= !strcmp(now.name[i], heaps.name[k]);
		if (!known)
			heaps_changed = true;
	}
}

/* The table of fences the processor shares with the GPU and the display. */
static bool fences_fixed(struct device_node *np)
{
	struct device_node *child;
	unsigned int tables = 0, fixed = 0;

	for_each_child_of_node(np, child)
		if (of_device_is_compatible(child, "qcom,msm-hw-fence-mem")) {
			tables++;
			fixed += all_regions_fixed(child, "shared-buffer");
		}
	return tables && fixed == tables;
}

/* Whether the driver of np gives the processor only memory that is never RAM. */
static bool user_harmless(struct device_node *np, const char *property, bool apart)
{
	/* these only turn it on and off */
	if (!strcmp(property, "qcom,soccp-controller") || !strcmp(property, "qcom,sde-soccp-controller"))
		return true;
	if (of_device_is_compatible(np, "qcom,msm-hw-fence"))
		return fences_fixed(np);
	if (of_device_is_compatible(np, "qcom,spss-utils"))
		return all_regions_fixed(np, "pil-mem");
	if (of_device_is_compatible(np, "qcom,spcom"))
		return apart;
	return false;
}

/* Whether a driver of remote processors runs it, whatever the tree says of it. */
static bool remote_bound(struct device_node *np)
{
	unsigned long state;
	void *held;

	if (!remote_driver(np, &state, &held))
		return false;
	remote_put(held);
	return true;
}

/*
 * Whether the property may name the processor. A single cell of its value
 * does, as a number that happens to be equal is no loss. Among several cells
 * equal numbers are common (clocks and their indices, say): there it takes a
 * name that speaks of remote processors, or a list of nothing else.
 */
static bool names_remote(const struct property *pp, u32 phandle)
{
	const __be32 *cell = pp->value;
	unsigned int cells = pp->length / 4;
	bool found = false, only = true;

	if (pp->length < 4 || pp->length % 4 ||
	    !strcmp(pp->name, "phandle") || !strcmp(pp->name, "linux,phandle"))
		return false;
	for (unsigned int i = 0; i < cells; i++)
		found |= be32_to_cpup(cell + i) == phandle;
	if (!found || cells == 1 || strstr(pp->name, "rproc") || strstr(pp->name, "remoteproc"))
		return found;
	for (unsigned int i = 0; only && i < cells; i++) {
		struct device_node *np = of_find_node_by_phandle(be32_to_cpup(cell + i));

		only = np && (remote_described(np) || remote_bound(np));
		of_node_put(np);
	}
	return only;
}

static bool users_harmless(u32 phandle, bool apart)
{
	struct device_node *np;
	struct property *pp;

	for_each_of_allnodes(np) {
		if (!of_device_is_available(np))
			continue;
		for_each_property_of_node(np, pp) {
			if (!names_remote(pp, phandle))
				continue;
			pr_info("kexec-into-auxos: %pOF %s names remote processor %#x\n", np, pp->name, phandle);
			if (!user_harmless(np, pp->name, apart)) {
				pr_info("kexec-into-auxos: %pOF may give a remote processor memory\n", np);
				of_node_put(np);
				return false;
			}
		}
	}
	return true;
}

/* Nothing here depends on the state: one the bootloader started counts as off, but runs. */
static u32 remote_flags(struct device_node *np, u32 phandle, const char *driver, bool apart, u32 *if_off)
{
	/* what these two assign to the processor are its regions, and nothing else */
	bool spss = !strcmp(driver, "qcom_spss"), known = spss || !strcmp(driver, "qcom_q6v5_pas");
	bool channel = has_child(np, "glink-edge") || has_child(np, "smd-edge");
	u32 flags = 0;

	if (all_regions_fixed(np, "memory-region"))
		flags |= KEXEC_INTO_AUXOS_REMOTE_REGIONS | (known ? KEXEC_INTO_AUXOS_REMOTE_ASSIGNED : 0);
	/* the security processor's channel lies in SMEM; its messages name buffers */
	if (known && (!channel || (spss && apart)))
		flags |= KEXEC_INTO_AUXOS_REMOTE_CHANNEL;
	/*
	 * A channel comes up with the driver's start: a processor it never
	 * started was told no address, whatever the bootloader left running,
	 * and one it stopped was shut down by the secure world.
	 */
	*if_off = known && channel && !spss ? KEXEC_INTO_AUXOS_REMOTE_CHANNEL : 0;
	if (users_harmless(phandle, apart))
		flags |= KEXEC_INTO_AUXOS_REMOTE_USERS;
	return flags;
}

/* Their devices, whose state is read at the jump, are held until the plan goes. */
void remotes_release(void)
{
	while (remotes_count)
		remote_put(remotes[--remotes_count].held);
	remotes_full = false;
	remotes_nameless = false;
}

/* When the plan is armed: the tree, and who uses what. The state is read at the jump. */
void remotes_find(void)
{
	bool apart = heaps_apart();
	struct device_node *np;

	remotes_release();
	for_each_of_allnodes(np) {
		struct remote *r = &remotes[remotes_count];
		const char *driver;

		/* one described that has no driver to know its state is left out: AuxOS finds it missing */
		if (!of_device_is_available(np) || !(driver = remote_driver(np, &r->state, &r->held)))
			continue;
		if (!np->phandle) {
			/* and so it does one without a phandle, but not what only its driver tells */
			remotes_nameless |= !remote_described(np);
			remote_put(r->held);
			continue;
		}
		if (remotes_count == ARRAY_SIZE(remotes) - 1) {
			remote_put(r->held);
			remotes_full = true;
			of_node_put(np);
			break;
		}
		r->phandle = np->phandle;
		r->flags = remote_flags(np, r->phandle, driver, apart, &r->if_off);
		remotes_count++;
		pr_info("kexec-into-auxos: %pOFn: flags %#x, %#x more while off\n", np, r->flags, r->if_off);
	}
	remotes_missing = remote_total() != remotes_count;
	if (remotes_missing)
		pr_info("kexec-into-auxos: %u remote processors listed, %u registered\n", remotes_count, remote_total());
}

/* With only this CPU left and IRQs off. Gives false only when the staged tree cannot be written. */
bool remotes_write(void)
{
	static __be32 data[KEXEC_INTO_AUXOS_REMOTES_BYTES / 4];
	bool good = !remotes_full && !remotes_nameless && !remotes_missing && !heaps_changed;

	if (!remotes_wanted)
		return true;
	memset(data, 0, sizeof(data));
	for (unsigned int i = 0; good && i < remotes_count; i++) {
		__be32 *entry = data + KEXEC_INTO_AUXOS_REMOTES_HEADER / 4 + i * 3;
		u32 state;

		good = remote_state(remotes[i].state, &state);
		entry[0] = cpu_to_be32(remotes[i].phandle);
		entry[1] = cpu_to_be32(state);
		entry[2] = cpu_to_be32(remotes[i].flags |
				       (state == KEXEC_INTO_AUXOS_REMOTE_OFFLINE ? remotes[i].if_off : 0));
	}
	if (!good)
		memset(data, 0, sizeof(data));
	data[0] = cpu_to_be32(good ? KEXEC_INTO_AUXOS_REMOTES_VERSION : 0);
	/*
	 * without a list: why, 1 no room, 2 a state that cannot be read, 3 a heap that came later,
	 * 4 one with no phandle, 5 the system has another number of them
	 */
	data[1] = cpu_to_be32(good ? remotes_count : remotes_full ? 1 : remotes_nameless ? 4 :
			      remotes_missing ? 5 : heaps_changed ? 3 : 2);
	if (good)
		list_seal(data, sizeof(data));
	return staged_write(full_mem_bitmap_reg + remotes_offset, data, sizeof(data));
}
