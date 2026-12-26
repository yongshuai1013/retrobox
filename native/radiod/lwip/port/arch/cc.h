// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef RB_LWIP_CC_H
#define RB_LWIP_CC_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>

#define LWIP_PLATFORM_DIAG(x) do {} while (0)
#define LWIP_PLATFORM_ASSERT(x) \
    do { fprintf(stderr, "radiod: lwIP assert %s（%s:%d）\n", x, __FILE__, __LINE__); abort(); } while (0)

#endif
