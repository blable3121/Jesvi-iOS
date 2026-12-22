/* SPDX-License-Identifier: MIT */
/* Shared internals of mali-metal/tables .c files. Built with -DPAN_ARCH=6 (Mali-G72) or 9 (Mali-G77). */
#ifndef MMT_INTERNAL_H
#define MMT_INTERNAL_H

#include "mmt_tables.h"

#include "genxml/gen_macros.h"
#include "lib/pan_format.h"
#include "util/format/u_format.h"

#if PAN_ARCH != 6 && PAN_ARCH != 9
#error "mali-metal/tables is built for Bifrost v6 (Mali-G72) and Valhall v9 (Mali-G77)"
#endif

#endif
