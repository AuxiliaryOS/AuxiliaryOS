// SPDX-License-Identifier: GPL-2.0
/*
 * Host checks for the list of remote processors: which are on it, and that
 * each flag goes once what it stands for does not hold or is not known.
 */
#include <stdio.h>
#include "kernel-shim/kia_shim.h"

#define be32_to_cpup(p) (*(const __be32 *)(p))
#define for_each_of_allnodes(np) for ((np) = of_find_all_nodes(NULL); (np); (np) = of_find_all_nodes(np))
#define for_each_property_of_node(np, pp) for ((pp) = (np)->properties; (pp); (pp) = (pp)->next)

static struct property *find(struct device_node *np, const char *name)
{
	struct property *pp;

	for_each_property_of_node(np, pp)
		if (!strcmp(pp->name, name))
			return pp;
	return NULL;
}

const __be32 *of_get_property(struct device_node *np, const char *name, int *lenp)
{
	struct property *pp = find(np, name);

	if (pp && lenp)
		*lenp = pp->length;
	return pp ? pp->value : NULL;
}

static bool of_device_is_available(struct device_node *np)
{
	return !find(np, "status");	/* only "disabled" is written here */
}

static bool of_device_is_compatible(struct device_node *np, const char *what)
{
	struct property *pp = find(np, "compatible");

	return pp && !strcmp(pp->value, what);
}

static bool of_node_name_prefix(struct device_node *np, const char *prefix)
{
	return !strncmp(np->full_name, prefix, strlen(prefix));
}

static struct device_node *of_get_child_by_name(struct device_node *np, const char *name)
{
	struct device_node *child;

	for_each_child_of_node(np, child)
		if (!strcmp(child->full_name, name))
			return child;
	return NULL;
}

static struct device_node *of_parse_phandle(struct device_node *np, const char *name, int index)
{
	struct property *pp = find(np, name);
	struct device_node *at;

	if (!pp || (index + 1) * 4 > pp->length)
		return NULL;
	for (at = of_find_all_nodes(NULL); at; at = of_find_all_nodes(at))
		if (at->phandle == ((const __be32 *)pp->value)[index])
			return at;
	return NULL;
}

static struct device_node *of_find_node_by_phandle(u32 phandle)
{
	struct device_node *at;

	for (at = of_find_all_nodes(NULL); at; at = of_find_all_nodes(at))
		if (at->phandle == phandle)
			return at;
	return NULL;
}

static struct device_node *two_parts;	/* a region with a second part, right after the first */

int of_address_to_resource(struct device_node *np, int index, struct resource *res)
{
	u64 size = np->res.end + 1 - np->res.start;

	*res = np->res;
	res->start += index * size;
	res->end += index * size;
	return np->has_res && index <= (np == two_parts) ? 0 : -EINVAL;
}

struct reserved_mem *of_reserved_mem_lookup(struct device_node *np)
{
	return np->rmem;
}

#include "../kexec-into-auxos-remotes.c"

/* the tree: regions, heaps, processors, and who uses them */
enum {
	SEC_MEM, SEC_HEAP_MEM, SEC_TZ_MEM, FENCE_MEM, SOC_MEM, DSP_MEM,	/* phandles from 1 */
	HEAP, HEAP_TZ, HEAP_SYSTEM,
	SEC, SOC, DSP, OFF, FENCE, GPU, DISPLAY, CLIENT, UTILS, NODES
};
#define HANDLE(node) ((node) + 1)
#define CELL(name, value) { NULL, name, 4, (const __be32[]){ value } }
#define TEXT(name, value) { NULL, name, sizeof(value), value }
#define FLAG(name) { NULL, name, 0, "" }
#define AT(start, size) .res = { start, (start) + (size) - 1 }, .has_res = true

static struct reserved_mem heap_place = { 0xf2800000, 0x1000000 };
static struct property props[NODES][8] = {
	[SEC_MEM] = { FLAG("no-map") }, [SEC_HEAP_MEM] = { FLAG("reusable") }, [SEC_TZ_MEM] = { FLAG("no-map") },
	[FENCE_MEM] = { FLAG("no-map") }, [SOC_MEM] = { FLAG("no-map") }, [DSP_MEM] = { FLAG("no-map") },
	[HEAP] = { TEXT("qcom,dma-heap-name", "sec-hlos"), CELL("memory-region", HANDLE(SEC_HEAP_MEM)) },
	[HEAP_TZ] = { TEXT("qcom,dma-heap-name", "sec-tz"), CELL("memory-region", HANDLE(SEC_TZ_MEM)) },
	[HEAP_SYSTEM] = { TEXT("qcom,dma-heap-name", "system") },
	[SEC] = { CELL("memory-region", HANDLE(SEC_MEM)), CELL("phandle", HANDLE(SEC)) },
	[SOC] = { CELL("memory-region", HANDLE(SOC_MEM)), CELL("phandle", HANDLE(SOC)) },
	[DSP] = { CELL("memory-region", HANDLE(DSP_MEM)) },
	[OFF] = { TEXT("status", "disabled") },
	[FENCE] = { TEXT("compatible", "qcom,msm-hw-fence"), CELL("soccp_controller", HANDLE(SOC)) },
	[GPU] = { CELL("qcom,soccp-controller", HANDLE(SOC)) },
	[DISPLAY] = { CELL("qcom,sde-soccp-controller", HANDLE(SOC)) },
	[CLIENT] = { TEXT("compatible", "qcom,spcom"), CELL("qcom,rproc-handle", HANDLE(SEC)) },
	[UTILS] = { TEXT("compatible", "qcom,spss-utils"), CELL("qcom,rproc-handle", HANDLE(SEC)),
		CELL("pil-mem", HANDLE(SEC_MEM)) },
};
static struct property fence_props[] = {
	TEXT("compatible", "qcom,msm-hw-fence-mem"), CELL("shared-buffer", HANDLE(FENCE_MEM)),
};
static struct property second_props[] = {
	TEXT("compatible", "qcom,msm-hw-fence-mem"), CELL("shared-buffer", HANDLE(SEC_HEAP_MEM)),
};
static struct device_node second_child = { .full_name = "hw_fence@2", .properties = second_props };
static struct device_node fence_child = { .full_name = "hw_fence@1", .properties = fence_props };
static struct device_node sec_channel = { .full_name = "glink-edge" }, dsp_channel = { .full_name = "glink-edge" };
static struct device_node nodes[NODES] = {
	[SEC_MEM] = { .full_name = "sec@9b000000", AT(0x9b000000, 0x200000) },
	[SEC_HEAP_MEM] = { .full_name = "sec_heap", .rmem = &heap_place },
	[SEC_TZ_MEM] = { .full_name = "sec_tz@9b200000", AT(0x9b200000, 0x40000) },
	[FENCE_MEM] = { .full_name = "fences@d4e23000", AT(0xd4e23000, 0x2dd000) },
	[SOC_MEM] = { .full_name = "soc@9ec00000", AT(0x9ec00000, 0x180000) },
	[DSP_MEM] = { .full_name = "dsp@9d000000", AT(0x9d000000, 0x100000) },
	[HEAP] = { .full_name = "heap" }, [HEAP_TZ] = { .full_name = "heap_tz" }, [HEAP_SYSTEM] = { .full_name = "heap_system" },
	[SEC] = { .full_name = "remoteproc-sec@1880000", .children = &sec_channel },
	[SOC] = { .full_name = "remoteproc-soc@a3380000" },
	[DSP] = { .full_name = "remoteproc-dsp@3000000", .children = &dsp_channel },
	[OFF] = { .full_name = "remoteproc-off@4080000" },
	[FENCE] = { .full_name = "fence", .children = &fence_child },
	[GPU] = { .full_name = "gmu" }, [DISPLAY] = { .full_name = "display" },
	[CLIENT] = { .full_name = "client" }, [UTILS] = { .full_name = "utils" },
};

struct device_node *of_find_all_nodes(struct device_node *prev)
{
	size_t next = prev ? (size_t)(prev - nodes) + 1 : 0;

	return next < NODES ? &nodes[next] : NULL;
}

static const char *driver[NODES];
static u32 states[NODES];
static int unreadable = -1;
static struct remote_heaps held;
static bool held_known = true;

static int devices_held;

const char *remote_driver(struct device_node *np, unsigned long *state, void **device)
{
	*state = (unsigned long)(np - nodes);
	*device = np;
	devices_held += driver[np - nodes] != NULL;
	return driver[np - nodes];
}

void remote_put(void *device)
{
	devices_held -= device != NULL;
}

static unsigned int elsewhere;	/* registered, but at no node of the tree */

unsigned int remote_total(void)
{
	unsigned int count = elsewhere;

	for (int i = 0; i < NODES; i++)
		count += driver[i] && of_device_is_available(&nodes[i]);
	return count;
}

bool remote_state(unsigned long at, u32 *state)
{
	*state = states[at];
	return (int)at != unreadable;
}

bool remote_heaps_held(struct remote_heaps *heaps)
{
	*heaps = held;
	return held_known;
}

static struct kexec_into_auxos_run region;
static unsigned int regions;

bool shared_region_add(u64 base, u64 size)
{
	region = (struct kexec_into_auxos_run){ base, base + size };
	regions++;
	return true;
}

u64 full_mem_bitmap_reg = 0x1000;
static __be32 written[KEXEC_INTO_AUXOS_REMOTES_BYTES / 4];
#define FIRST (KEXEC_INTO_AUXOS_REMOTES_HEADER / 4)
static u64 written_at;
static unsigned int passed, failed;

/* The rule is kexec-into-auxos-shared.c's, which is not in this test. */
void list_seal(void *list, size_t size)
{
	__be32 *head = list;

	head[2] = 0;
	head[2] = cpu_to_be32(crc32_le(~0U, list, size) ^ ~0U);
}

static bool sealed(void)
{
	__be32 copy[ARRAY_SIZE(written)];

	memcpy(copy, written, sizeof(copy));
	list_seal(copy, sizeof(copy));
	return !memcmp(copy, written, sizeof(copy));
}

/* /reserved-memory, and a reg to give one of its regions */
static struct property bus_props[] = { CELL("#address-cells", 2), CELL("#size-cells", 2) };
static struct device_node bus = { .full_name = "reserved-memory", .properties = bus_props };
static struct property reg = { NULL, "reg", 16, "" };

bool staged_write(u64 dst, const void *buf, size_t len)
{
	written_at = dst;
	memcpy(written, buf, len);
	return len == sizeof(written);
}

static void check(bool ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	ok ? passed++ : failed++;
}

static bool jump(void)
{
	memset(written, 0xff, sizeof(written));
	regions = 0;
	remotes_wanted = true;
	remotes_offset = 0x40;
	remotes_find();
	return remotes_write() && written_at == 0x1040;
}

/* The flags a jump lists for this processor, or -1 when it is not on the list. */
static int flags(int node)
{
	if (!jump() || written[0] != KEXEC_INTO_AUXOS_REMOTES_VERSION)
		return -1;
	for (unsigned int i = 0; i < written[1]; i++)
		if (written[FIRST + i * 3] == (u32)HANDLE(node))
			return written[FIRST + 1 + i * 3] == states[node] ? (int)written[FIRST + 2 + i * 3] : -2;
	return -1;
}

/* A check while the tree lacks a property. */
#define WITHOUT(pp, expect, what) do { \
	const char *kept = (pp)->name; \
	(pp)->name = "hidden"; \
	check(expect, what); \
	(pp)->name = kept; \
} while (0)

int main(void)
{
	const u32 regions_ok = KEXEC_INTO_AUXOS_REMOTE_REGIONS, assigned = KEXEC_INTO_AUXOS_REMOTE_ASSIGNED;
	const u32 channel = KEXEC_INTO_AUXOS_REMOTE_CHANNEL, users = KEXEC_INTO_AUXOS_REMOTE_USERS;
	const u32 all = regions_ok | assigned | channel | users;

	for (int i = 0; i < NODES; i++) {
		nodes[i].phandle = HANDLE(i);
		for (int p = 7; p >= 0; p--)
			if (props[i][p].name) {
				props[i][p].next = nodes[i].properties;
				nodes[i].properties = &props[i][p];
			}
	}
	fence_props[0].next = &fence_props[1];
	bus_props[0].next = &bus_props[1];
	for (int i = SEC_MEM; i <= DSP_MEM; i++)
		nodes[i].parent = &bus;
	driver[SEC] = "qcom_spss";
	driver[SOC] = driver[DSP] = driver[OFF] = "qcom_q6v5_pas";
	states[SEC] = KEXEC_INTO_AUXOS_REMOTE_ATTACHED;
	states[SOC] = states[DSP] = KEXEC_INTO_AUXOS_REMOTE_RUNNING;
	held.count = 2;
	strcpy(held.name[0], "sec-hlos");
	strcpy(held.name[1], "sec-tz");

	check(flags(SOC) == (int)all, "a processor with its own region, a fence table and two that switch it on");
	check(flags(SEC) == (int)all && regions == 1 && region.start == 0xf2800000 && region.end == 0xf3800000,
	      "the security processor, whose clients' heap goes into the shared list, and only the one that is RAM");
	check(flags(DSP) == (int)(all & ~channel), "one with a channel, over which anything may have been named");
	states[DSP] = states[SEC] = KEXEC_INTO_AUXOS_REMOTE_OFFLINE;
	check(flags(DSP) == (int)all, "but over a channel that is not up, nothing was");
	WITHOUT(&props[DSP_MEM][0], flags(DSP) == (int)(channel | users), "being off makes up for nothing else");
	strcpy(held.name[1], "system");
	check(flags(SEC) == (int)(regions_ok | assigned), "nor for what the security processor was given");
	strcpy(held.name[1], "sec-tz");
	states[DSP] = KEXEC_INTO_AUXOS_REMOTE_RUNNING;
	states[SEC] = KEXEC_INTO_AUXOS_REMOTE_ATTACHED;
	check(flags(OFF) == -1 && written[1] == 3, "none that is disabled is listed");
	check(!written[FIRST + 3 * 3] && !written[ARRAY_SIZE(written) - 1], "and zeroes follow");

	WITHOUT(&props[SOC_MEM][0], flags(SOC) == (int)(all & ~(regions_ok | assigned)), "a region that is RAM");
	WITHOUT(&props[SOC][0], flags(SOC) == (int)(all & ~(regions_ok | assigned)), "no region at all");
	props[SOC][0].length = 8;
	props[SOC][0].value = (const __be32[]){ HANDLE(SOC_MEM), 0 };
	check(flags(SOC) == (int)all, "a cell of 0 names no region");
	props[SOC][0].value = (const __be32[]){ 0, 0 };
	check(flags(SOC) == (int)(all & ~(regions_ok | assigned)), "but some region there must be");
	props[SOC][0].value = (const __be32[]){ HANDLE(SOC_MEM), HANDLE(SEC_HEAP_MEM) };
	check(flags(SOC) == (int)(all & ~(regions_ok | assigned)), "and none of several may be RAM");
	props[SOC][0].length = 4;
	nodes[SOC_MEM].has_res = false;
	check(flags(SOC) == (int)(all & ~(regions_ok | assigned)), "a region without a place");
	nodes[SOC_MEM].has_res = true;
	reg.next = nodes[SOC_MEM].properties;
	nodes[SOC_MEM].properties = &reg;
	check(flags(SOC) == (int)all, "a region of one part by its reg");
	reg.length = 32;
	check(flags(SOC) == (int)(all & ~(regions_ok | assigned)), "not one of two parts");
	reg.length = 20;
	check(flags(SOC) == (int)(all & ~(regions_ok | assigned)), "nor one whose reg has a cell too many");
	reg.length = 0;
	check(flags(SOC) == (int)(all & ~(regions_ok | assigned)), "or no cells at all");
	reg.length = 16;
	bus_props[1].name = "hidden";
	check(flags(SOC) == (int)(all & ~(regions_ok | assigned)), "nor one whose cells cannot be told apart");
	bus_props[1].name = "#size-cells";
	nodes[SOC_MEM].properties = reg.next;
	nodes[SOC].full_name = "secondary@a3380000";
	check(flags(SOC) == (int)all && written[1] == 3, "one with a driver is listed, though the tree does not tell");
	nodes[SOC].phandle = 0;
	check(jump() && !written[0] && written[1] == 4, "without a phandle for it no list is given");
	nodes[SOC].phandle = HANDLE(SOC);
	/* what the tree tells of one counts where a property may name several */
	const struct property heap = props[HEAP][1];
	props[HEAP][1] = (struct property){ heap.next, "listeners", 8, (const __be32[]){ HANDLE(DSP), HANDLE(SOC) } };
	check(flags(DSP) == (int)(all & ~channel & ~users), "a list of remote processors has one only its driver tells of");
	driver[SOC] = NULL;
	check(flags(DSP) == (int)(all & ~channel) && written[1] == 2, "a node of another name that says nothing is none");
	props[SOC][2] = (struct property){ nodes[SOC].properties, "compatible", sizeof("vendor,soc\0vendor,chip-soc-pas"),
		"vendor,soc\0vendor,chip-soc-pas" };
	nodes[SOC].properties = &props[SOC][2];
	check(flags(DSP) == (int)(all & ~channel & ~users), "one is found by its compatible, whatever the node is called");
	props[SOC][2].value = "vendor,soc\0vendor,chip-soc-pam";
	check(flags(DSP) == (int)(all & ~channel), "by its ending, and nothing like it");
	nodes[SOC].properties = props[SOC][2].next;
	nodes[SOC].children = &dsp_channel;
	check(flags(DSP) == (int)(all & ~channel & ~users), "or by the channel to it");
	nodes[SOC].children = NULL;
	driver[SOC] = "qcom_q6v5_pas";
	props[HEAP][1] = heap;
	nodes[SOC].full_name = "remoteproc-soc@a3380000";
	check(jump() && sealed() && written[2], "the list has its checksum");
	driver[SOC] = "other";
	check(flags(SOC) == (int)(regions_ok | users), "a driver that may assign or tell it more");
	driver[SOC] = NULL;
	check(flags(SOC) == -1 && written[1] == 2, "one without a driver is left out");
	driver[SOC] = "qcom_q6v5_pas";
	nodes[SOC].phandle = 0;
	check(jump() && !written[0] && written[1] == 5, "one with a driver but no phandle leaves no list");
	nodes[SOC].phandle = HANDLE(SOC);
	elsewhere = 1;
	check(jump() && !written[0] && written[1] == 5 && !written[FIRST], "nor does one the tree does not have");
	elsewhere = 0;
	remotes_find();
	elsewhere = 1;
	remotes_recheck();
	check(remotes_write() && !written[0] && written[1] == 5, "or one that was registered after the plan");
	elsewhere = 0;
	check(jump() && written[0] == KEXEC_INTO_AUXOS_REMOTES_VERSION, "with every one of them listed there is a list");

	WITHOUT(&fence_props[0], flags(SOC) == (int)(all & ~users), "a fence table without a region of its own");
	WITHOUT(&props[FENCE_MEM][0], flags(SOC) == (int)(all & ~users), "or in RAM");
	second_props[0].next = &second_props[1];
	fence_child.sibling = &second_child;
	check(flags(SOC) == (int)(all & ~users), "or a second one that is");
	fence_child.sibling = NULL;
	nodes[SEC_HEAP_MEM].res = (struct resource){ 0xf2800000, 0xf2ffffff };
	nodes[SEC_HEAP_MEM].has_res = true;
	two_parts = &nodes[SEC_HEAP_MEM];
	reg.length = 32;
	reg.next = nodes[SEC_HEAP_MEM].properties;
	nodes[SEC_HEAP_MEM].properties = &reg;
	check(flags(SEC) == (int)all && regions == 2 && region.start == 0xf3000000 && region.end == 0xf3800000,
	      "every part of a heap's region is listed");
	reg.length = 48;
	check(flags(SEC) == (int)(regions_ok | assigned), "and one that cannot be found leaves the heap unknown");
	nodes[SEC_HEAP_MEM].properties = reg.next;
	nodes[SEC_HEAP_MEM].has_res = false;
	two_parts = NULL;
	check(jump() && devices_held == 3, "the devices are held once");
	remotes_release();
	check(!devices_held, "and let go with the plan");
	props[GPU][0].name = "other-controller";
	check(flags(SOC) == (int)(all & ~users), "a user nothing is known of");
	props[GPU][0].name = "qcom,soccp-controller";
	WITHOUT(&props[UTILS][2], flags(SEC) == (int)(all & ~users), "a user whose memory is not named");
	props[HEAP][1] = (struct property){ props[HEAP][1].next, "clocks", 16,
		(const __be32[]){ HANDLE(HEAP), HANDLE(SOC), HANDLE(GPU), HANDLE(SOC) } };
	check(flags(SOC) == (int)all, "an index among clocks that happens to be equal is none");
	props[HEAP][1].name = "qcom,rproc-handles";
	check(flags(SOC) == (int)(all & ~users), "one of several cells of a name that speaks of them is");
	props[HEAP][1] = (struct property){ props[HEAP][1].next, "listeners", 8,
		(const __be32[]){ HANDLE(DSP), HANDLE(SOC) } };
	check(flags(SOC) == (int)(all & ~users), "and so is a list of nothing but remote processors");
	props[HEAP][1] = (struct property){ props[HEAP][1].next, "memory-region", 4, (const __be32[]){ HANDLE(SEC_HEAP_MEM) } };
	check(flags(SOC) == (int)all && flags(SEC) == (int)all, "without them all is as before");

	strcpy(held.name[1], "system");
	check(flags(SEC) == (int)(regions_ok | assigned) && flags(SOC) == (int)all,
	      "a client with a buffer from anywhere in RAM");
	strcpy(held.name[1], "unknown");
	check(flags(SEC) == (int)(regions_ok | assigned), "or from a heap the tree does not have");
	strcpy(held.name[1], "sec-tz");
	held_known = false;
	check(flags(SEC) == (int)(regions_ok | assigned), "or more heaps than there is room for");
	held_known = true;

	remotes_find();
	held.count = 1;
	remotes_recheck();
	check(remotes_write() && written[0] == KEXEC_INTO_AUXOS_REMOTES_VERSION, "clients that ended or kept their heaps until the jump");
	held.count = 2;
	strcpy(held.name[1], "system");
	remotes_recheck();
	check(remotes_write() && !written[0] && written[1] == 3 && !written[FIRST], "a heap that came after the plan: no list");
	strcpy(held.name[1], "sec-tz");
	held_known = false;
	remotes_recheck();
	check(remotes_write() && !written[0] && written[1] == 3, "nor when they cannot be told any more");
	held_known = true;
	check(jump() && written[0] == KEXEC_INTO_AUXOS_REMOTES_VERSION, "and a new plan starts anew");
	held.count = 0;
	check(flags(SEC) == (int)all && !regions, "without a client nothing is shared");

	unreadable = SOC;
	check(jump() && !written[0] && written[1] == 2 && !written[FIRST], "a state that cannot be read: no list");
	unreadable = -1;
	remotes_wanted = false;
	written_at = 0;
	check(remotes_write() && !written_at, "a tree without the room is left alone");
	printf("%u passed, %u failed\n", passed, failed);
	return failed != 0;
}
