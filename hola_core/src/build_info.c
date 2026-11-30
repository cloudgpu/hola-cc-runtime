/* build_info.c — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/* build_info.c — embedded identity for the core linked into each Hola binary. */
#include "hola/build_info.h"

const char *hola_core_build_id(void) {
    return HOLA_BUILD_ID;
}

unsigned hola_core_abi_version(void) {
    return (unsigned)HOLA_CORE_ABI_VERSION;
}
