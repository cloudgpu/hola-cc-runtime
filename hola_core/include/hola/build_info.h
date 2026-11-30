/* build_info.h — Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later. See LICENSE at the repository root.
 */
/*
 * build_info.h — runtime ABI/build identity for fail-fast compatibility checks.
 */
#ifndef HOLA_BUILD_INFO_H
#define HOLA_BUILD_INFO_H

#ifdef __cplusplus
extern "C" {
#endif

/* Bump manually when the public core ABI changes incompatibly. */
#ifndef HOLA_CORE_ABI_VERSION
#define HOLA_CORE_ABI_VERSION 1
#endif

/* Overridden by the Makefiles for every build invocation. */
#ifndef HOLA_BUILD_ID
#define HOLA_BUILD_ID "dev-unversioned"
#endif

const char *hola_core_build_id(void);
unsigned hola_core_abi_version(void);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_BUILD_INFO_H */
