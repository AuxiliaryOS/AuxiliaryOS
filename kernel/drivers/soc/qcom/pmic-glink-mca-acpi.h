/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef QCOM_PMIC_GLINK_MCA_ACPI_H
#define QCOM_PMIC_GLINK_MCA_ACPI_H

#include<kernel/firmware/acpi-dt.h>

/* Built-in cell descriptions, back to back and each padded to 8 bytes. */
typedef struct battery_description_pack{
	const void*data;
	size_t size;
}battery_description_pack;

/* Tests use their own descriptions; NULL goes back to the embedded ones. */
extern void battery_description_set_pack(const battery_description_pack*pack);
/* Appends the charge pump policy of the tree's cell; returns how many properties that made. */
extern size_t pmic_glink_mca_charge_properties(aml_bytes*properties,const void*fdt);

#endif
