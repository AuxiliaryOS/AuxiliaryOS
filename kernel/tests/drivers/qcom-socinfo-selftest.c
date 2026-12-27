// SPDX-License-Identifier: LGPL-3.0-or-later

#define TAG "qcom-socinfo-test"
#include <defines.h>
#include <errno.h>
#include <string.h>
#include <kernel/core/log.h>
#include <kernel/fs/filesystem.h>
#include <kernel/soc/qcom/smem.h>
#include <kernel/tests/selftest.h>
#include <stdio.h>
#include "../../security/mac/mac-private.h"

static unsigned int passed, failed;

static void check(bool good, const char *message)
{
	if (good) {
		passed++;
		return;
	}
	failed++;
	log_error("FAIL: %s", message);
}

static void put_le32(uint8_t *data, uint32_t value)
{
	data[0] = value;
	data[1] = value >> 8;
	data[2] = value >> 16;
	data[3] = value >> 24;
}

static void test_names(void)
{
	check(!strcmp(qcom_soc_id_name(618), "SM_PAKALA"),
	      "keep the mainline SM8750 ID");
	check(!strcmp(qcom_soc_id_name(660), "SM_KAANAPALI"),
	      "keep the Kaanapali ID");
	check(!strcmp(qcom_soc_id_name(707), "SM_HAWI"),
	      "keep the existing Hawi ID");
	check(!strcmp(qcom_soc_id_name(735), "SM_MAILI"),
	      "name the posted Maili ID");
	check(!qcom_soc_id_name(736), "reject an unassigned ID");
	check(!qcom_soc_id_name(UINT32_MAX), "bound the ID lookup");
}

static void test_code(void)
{
	uint8_t info[184] = {0};
	uint32_t code = 0xffffffff;
	int r;

	r = qcom_socinfo_parse_code(info, sizeof(info), &code);
	check(r == ENOTSUP && code == 0xffffffff,
	      "reject a pre-v16 socinfo before using its feature");
	put_le32(info, 16);
	put_le32(info + 176, 0x10);
	r = qcom_socinfo_parse_code(info, sizeof(info), &code);
	check(!r && code == 0x10, "decode a plain feature code");
	put_le32(info + 176, 0xf5);
	put_le32(info + 180, 0x1234);
	r = qcom_socinfo_parse_code(info, sizeof(info), &code);
	check(!r && code == 0x123400f5U, "decode a product code");
	check(qcom_socinfo_parse_code(info, 3, &code) == EOVERFLOW,
	      "reject a short socinfo header");
	check(qcom_socinfo_parse_code(info, 179, &code) == EOVERFLOW,
	      "reject a truncated feature block");
	put_le32(info + 180, 0x10000);
	check(qcom_socinfo_parse_code(info, sizeof(info), &code) == ERANGE,
	      "reject an oversized product code");
	check(qcom_socinfo_parse_code(NULL, sizeof(info), &code) == EINVAL,
	      "reject a missing socinfo");
	check(qcom_socinfo_parse_code(info, sizeof(info), NULL) == EINVAL,
	      "reject a missing output");
}

/* The names in /sys/devices/soc0, in the order that the layout grew. */
static const struct soc0_file {
	const char *name;
	uint32_t version;
	size_t size;
	const char *text;
} soc0_files[] = {
	{"family", 1, 8, "Snapdragon\n"},
	{"soc_id", 1, 8, "639\n"},
	{"revision", 1, 12, "2.0\n"},
	{"hw_platform", 3, 56, "QRD\n"},
	{"platform_version", 4, 60, "131072\n"},
	{"platform_subtype_id", 6, 68, "0\n"},
	{"platform_subtype", 6, 68, "QRD\n"},
};

/* What a Y700 of the fourth generation tells, but for the version. */
static void fill_socinfo(uint8_t info[184], uint32_t version)
{
	memset(info, 0, 184);
	put_le32(info, version);
	put_le32(info + 4, 639);
	put_le32(info + 8, 0x20000);
	put_le32(info + 52, 11);
	put_le32(info + 56, 131072);
	put_le32(info + 96, 0x12345678);
}

static bool soc0_is(const void *info, size_t size, const char *name, const char *want)
{
	qcom_soc0 *soc0 = qcom_soc0_describe(info, size);
	const char *text = qcom_soc0_text(soc0, name);
	bool same = want ? text && !strcmp(text, want) : soc0 && !text;

	qcom_soc0_free(soc0);
	return same;
}

static void test_soc0_layouts(void)
{
	uint8_t info[184];
	static const uint32_t later[] = {24, 65535};
	bool versions = true, lengths = true, first = true;

	for (uint32_t version = 1; version <= 23; version++) {
		fill_socinfo(info, version);
		for (size_t i = 0; i < ARRAY_SIZE(soc0_files); i++) {
			const struct soc0_file *file = &soc0_files[i];

			versions &= soc0_is(info, sizeof(info), file->name,
					    version >= file->version ? file->text : NULL);
		}
	}
	check(versions, "give each file from the version on that has its field");
	for (size_t version = 0; version < ARRAY_SIZE(later); version++) {
		fill_socinfo(info, later[version]);
		for (size_t i = 0; i < ARRAY_SIZE(soc0_files); i++)
			first &= soc0_is(info, sizeof(info), soc0_files[i].name,
					 soc0_files[i].version == 1 ? soc0_files[i].text : NULL);
	}
	check(first, "give only those of the first version for one that is not known yet");
	fill_socinfo(info, 23);
	for (size_t size = 8; size <= sizeof(info); size++)
		for (size_t i = 0; i < ARRAY_SIZE(soc0_files); i++)
			lengths &= soc0_is(info, size, soc0_files[i].name,
					   size >= soc0_files[i].size ? soc0_files[i].text : NULL);
	check(lengths, "give no file whose field is cut off");
	check(soc0_is(info, sizeof(info), "serial_number", NULL),
	      "keep the serial number to the kernel");
	check(soc0_is(info, sizeof(info), "machine", NULL),
	      "leave out the name of Linux's table that is not ours");
}

static void test_soc0_refused(void)
{
	uint8_t info[184];

	fill_socinfo(info, 23);
	check(!qcom_soc0_describe(NULL, sizeof(info)), "refuse no item");
	check(!qcom_soc0_describe(info, 0), "refuse an empty item");
	check(!qcom_soc0_describe(info, 7), "refuse an item without a whole chip ID");
	put_le32(info, 0);
	check(!qcom_soc0_describe(info, sizeof(info)), "refuse an item nobody filled");
	put_le32(info, 0x10017);
	check(!qcom_soc0_describe(info, sizeof(info)), "refuse a layout that is not known");
	check(!qcom_soc0_text(NULL, "soc_id"), "find no text without a chip");
}

static void test_soc0_names(void)
{
	uint8_t info[184];

	fill_socinfo(info, 23);
	put_le32(info + 52, 7);
	check(soc0_is(info, sizeof(info), "hw_platform", "MDM_MTP_NO_DISPLAY\n"),
	      "give the longest name whole");
	put_le32(info + 52, 8);
	put_le32(info + 64, 3);
	check(soc0_is(info, sizeof(info), "hw_platform", "MTP\n") &&
	      soc0_is(info, sizeof(info), "platform_subtype", "strange_2a\n"),
	      "name the subtype of a board that is no QRD");
	put_le32(info + 52, 11);
	check(soc0_is(info, sizeof(info), "platform_subtype", "SKUAB\n"),
	      "name the subtype of a QRD");
	put_le32(info + 64, 4);
	check(soc0_is(info, sizeof(info), "platform_subtype", NULL) &&
	      soc0_is(info, sizeof(info), "platform_subtype_id", "4\n"),
	      "give a subtype without a name as its number only");
	put_le32(info + 52, 12);
	check(soc0_is(info, sizeof(info), "hw_platform", NULL),
	      "invent no name for a gap in the table");
	put_le32(info + 52, 1100);
	check(soc0_is(info, sizeof(info), "hw_platform", NULL),
	      "compare whole numbers, not how they begin");
	put_le32(info + 52, 41);
	check(soc0_is(info, sizeof(info), "hw_platform", NULL),
	      "invent no name behind the end of the table");
	put_le32(info + 52, UINT32_MAX);
	check(soc0_is(info, sizeof(info), "hw_platform", NULL),
	      "invent no name for the greatest number");
	put_le32(info + 8, UINT32_MAX);
	check(soc0_is(info, sizeof(info), "revision", "65535.65535\n"),
	      "give the greatest revision whole");
}

/* What the server of the DSPs' files may do with the files here, and no more. */
static void test_soc0_access(void)
{
	uint32_t server, file_sid = 0, dir_sid = 0;
	file *id = NULL, *dir = NULL;

	if (!mac_active_serial())
		return;
	check(!file_open(NULL, &id, "/sys/devices/soc0/soc_id", FILE_READ) &&
	      !file_open(NULL, &dir, "/sys/devices/soc0", FILE_PATH) &&
	      !mac_file_sid(id, &file_sid) && !mac_file_sid(dir, &dir_sid),
	      "find the labels of the chip ID and of its directory");
	if (file_sid && dir_sid &&
	    !mac_context_to_sid("system_u:system_r:dspfiles_t:s0", &server)) {
		check(mac_allowed(server, dir_sid, "dir", "search") &&
		      mac_allowed(server, file_sid, "file", "open") &&
		      mac_allowed(server, file_sid, "file", "read"),
		      "let the server of the DSPs' files read the chip ID");
		check(!mac_allowed(server, dir_sid, "dir", "open") &&
		      !mac_allowed(server, dir_sid, "dir", "read") &&
		      !mac_allowed(server, file_sid, "file", "write"),
		      "do not let it list the directory or write the chip ID");
	} else {
		check(false, "know the domain of the server of the DSPs' files");
	}
	if (dir)
		file_unref(dir);
	if (id)
		file_unref(id);
}

static void test_soc0_sysfs(void)
{
	uint8_t info[184];
	qcom_soc0 *soc0, *second;
	bool same = true;
	file *opened;
	int r;

	fill_socinfo(info, 23);
	soc0 = qcom_soc0_describe(info, sizeof(info));
	second = qcom_soc0_describe(info, sizeof(info));
	memset(info, 0xff, sizeof(info));
	r = qcom_soc0_publish(soc0);
	if (r == EEXIST) {
		log_info("this machine has a soc0 of its own, its files are not replaced");
		test_soc0_access();
		goto done;
	}
	check(!r, "publish the files of a chip");
	test_soc0_access();
	for (size_t i = 0; i < ARRAY_SIZE(soc0_files); i++) {
		char path[64], text[40] = {0};
		size_t length = 0;

		opened = NULL;
		snprintf(path, sizeof(path), "/sys/devices/soc0/%s", soc0_files[i].name);
		if (file_open(NULL, &opened, path, FILE_READ)) {
			same = false;
			continue;
		}
		same &= !file_read(opened, text, sizeof(text) - 1, &length) &&
			length == strlen(soc0_files[i].text) && !strcmp(text, soc0_files[i].text);
		file_unref(opened);
	}
	check(same, "read each file as it was when the item was described");
	opened = NULL;
	check(file_open(NULL, &opened, "/sys/devices/soc0/serial_number", FILE_READ) == ENOENT,
	      "have no file with the serial number");
	check(qcom_soc0_publish(soc0) == EALREADY, "publish a chip once");
	check(qcom_soc0_publish(second) == EEXIST, "refuse a second chip");
	qcom_soc0_free(second);
	second = NULL;
	check(!file_open(NULL, &opened, "/sys/devices/soc0/soc_id", FILE_READ),
	      "keep the first chip when the second goes");
	if (opened)
		file_unref(opened);
	qcom_soc0_free(soc0);
	soc0 = NULL;
	opened = NULL;
	check(file_open(NULL, &opened, "/sys/devices/soc0/soc_id", FILE_READ) == ENOENT,
	      "leave no file behind");
done:
	qcom_soc0_free(second);
	qcom_soc0_free(soc0);
}

static int qcom_socinfo_test(void)
{
	passed = failed = 0;
	test_names();
	test_code();
	test_soc0_layouts();
	test_soc0_refused();
	test_soc0_names();
	test_soc0_sysfs();
	log_info("Qualcomm SoC ID: %u passed, %u failed", passed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(qcom_socinfo, "qcom-socinfo",
			 "Qualcomm SoC ID and socinfo decoding",
			 qcom_socinfo_test, SELFTEST_ALLOW_ENODEV);
