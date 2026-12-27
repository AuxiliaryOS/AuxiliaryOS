/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef QCOM_SMEM_ACPI_GLINK_H
#define QCOM_SMEM_ACPI_GLINK_H

#include<kernel/firmware/acpi-dt.h>

extern const driver_acpi_ops qcom_smem_acpi;
void qcom_glink_acpi_finalize(aml_bytes*scope,acpi_dt_context*context,size_t count);

#endif
