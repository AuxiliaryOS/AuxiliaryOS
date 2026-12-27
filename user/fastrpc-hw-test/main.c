// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <kernel/uapi/fastrpc.h>

static void report(const char *format, ...)
{
	va_list args;

	fputs("FASTRPC-HW ", stdout);
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	fputs("\n", stdout);
	fflush(stdout);
}

/* What an ioctl that failed says: errno, or below -4095 a number of the DSP. */
static const char *failure(int result)
{
	static char text[32];

	if (result >= -4095)
		return strerror(errno);
	snprintf(text, sizeof(text), "status %#x of the DSP", (unsigned int)result);
	return text;
}

/*
 * The attributes of a DSP, by two files at a time: it has to read a request
 * and write the answer, each in the memory of that file. Attaches to nothing.
 */
static int query(const char *device)
{
	uint32_t seen[2][16];
	int fds[2], failed = 0;

	memset(seen, 0, sizeof(seen));
	for (unsigned int i = 0; i < 2; i++) {
		fds[i] = open(device, O_RDWR);
		if (fds[i] < 0) {
			report("open %s failed: %s", device, strerror(errno));
			failed = 1;
		}
	}
	for (unsigned int id = 0; id < 32 && !failed; id++) {
		struct fastrpc_ioctl_capability capability = {
			.attribute_id = id / 2 };
		int r = ioctl(fds[id % 2], FASTRPC_IOCTL_GET_DSP_INFO,
			      &capability);

		if (r < 0) {
			report("%s file %u attribute %u failed: %s", device,
			       id % 2, id / 2, failure(r));
			failed = 1;
		}
		seen[id % 2][id / 2] = capability.capability;
	}
	for (unsigned int id = 0; id < 16 && !failed; id++) {
		report("%s attribute %u: %#x", device, id, seen[0][id]);
		if (seen[0][id] != seen[1][id]) {
			report("the other file got %#x", seen[1][id]);
			failed = 1;
		}
	}
	for (unsigned int i = 0; i < 2; i++)
		if (fds[i] >= 0 && close(fds[i])) {
			report("close failed: %s", strerror(errno));
			failed = 1;
		}
	report("RESULT %s", failed ? "FAIL" : "PASS");
	return failed;
}

/* fastrpc-hw-test [--info NODE] */
int main(int argc, char **argv)
{
	static const char *const devices[] = {
		"/dev/fastrpc-sdsp",
		"/dev/fastrpc-sdsp-secure",
	};
	struct fastrpc_ioctl_capability capability = { .attribute_id = 1 };
	const char *device = devices[0];
	int fd = -1;
	int failed = 0;
	int attached = 0;
	int r;

	if (argc == 3 && !strcmp(argv[1], "--info"))
		return query(argv[2]);
	if (argc != 1) {
		report("usage: fastrpc-hw-test [--info NODE]");
		return 2;
	}
	for (unsigned int i = 0; i < 180; i++) {
		for (const char *const *candidate = devices;
		     candidate != devices + 2; candidate++) {
			fd = open(*candidate, O_RDWR);
			if (fd < 0)
				continue;
			device = *candidate;
			break;
		}
		if (fd >= 0)
			break;
		if (errno != ENOENT && errno != ENODEV) {
			report("open %s failed: %s", device, strerror(errno));
			return 2;
		}
		sleep(1);
	}
	if (fd < 0)
		report("open %s or secure node failed: %s",
		       devices[0], strerror(errno));
	else
		report("SDSP channel node %s opened", device);

	if (fd >= 0) {
		r = ioctl(fd, FASTRPC_IOCTL_GET_DSP_INFO, &capability);
		if (r < 0) {
			report("DSP capability attribute %u unknown: %s",
			       capability.attribute_id, failure(r));
			report("continuing with SDSP attach");
		} else {
			report("DSP capability attribute %u passed: %#x",
			       capability.attribute_id, capability.capability);
		}
	}

	if (fd >= 0 && !failed) {
		r = ioctl(fd, FASTRPC_IOCTL_INIT_ATTACH_SNS);
		if (r < 0) {
			report("SDSP attach failed: %s", failure(r));
			failed = 1;
		} else {
			report("SDSP attach passed");
			attached = 1;
		}
	}

	if (fd < 0) {
		report("SDSP query and attach skipped: channel unavailable");
		failed = 1;
	} else if (!attached && !failed) {
		report("SDSP attach skipped");
		failed = 1;
	}

	if (fd >= 0)
		close(fd);
	report("RESULT %s", failed ? "FAIL" : "PASS");
	return failed ? 1 : 0;
}
