/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef AUXILIARYOS_TZDATA_H
#define AUXILIARYOS_TZDATA_H

#include<stdbool.h>

#define TZDATA_DIR "/var/lib/auxiliaryos/tzdata"
#define TZDATA_OVERLAY TZDATA_DIR "/zoneinfo"

/* Whether libc takes text for a POSIX TZ string, and so never for the name of a file. */
extern bool tz_posix_valid(const char*text);

#endif
