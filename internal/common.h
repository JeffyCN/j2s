/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#ifndef J2S_COMMON_H
#define J2S_COMMON_H

#ifdef __cplusplus
extern "C" {
#endif

#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef likely
#define likely(x) __builtin_expect(!!(x), 1)
#endif

#ifndef unlikely
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

#ifndef MSG
#define MSG(level, ...) \
	do { \
		fprintf(stderr, #level ": %s(%d) [%s]: ", \
			__FILE__, __LINE__, __func__); \
		fprintf(stderr, __VA_ARGS__); \
	} while (0)
#endif

#ifndef DBG
#if defined(NDEBUG)
#define DBG(...) do { } while (0)
#elif defined(DEBUG)
#define DBG(...) do { MSG(D, __VA_ARGS__); } while (0)
#else
#define DBG(...) \
	do { \
		if (unlikely(getenv("J2S_DEBUG") != NULL)) \
			MSG(D, __VA_ARGS__); \
	} while (0)
#endif
#endif

#ifndef INFO
#define INFO(...) do { MSG(I, __VA_ARGS__); } while (0)
#endif

#ifndef WARN
#define WARN(...) do { MSG(W, __VA_ARGS__); } while (0)
#endif

#ifndef ERR
#define ERR(...) do { MSG(E, __VA_ARGS__); } while (0)
#endif

#ifndef DASSERT
#define DASSERT(b, action) \
	do { \
		if (unlikely(!(b))) { \
			ERR("debug assertion failure (%s)\n", #b); \
			action; \
		} \
	} while (0)
#endif

#ifndef DASSERT_MSG
#define DASSERT_MSG(b, action, ...) \
	do { \
		if (unlikely(!(b))) { \
			ERR(__VA_ARGS__); \
			action; \
		} \
	} while (0)
#endif

#define MAX_LINE 8192
#define J2S_DESC_MAGIC "@desc:"

#include "j2s_types.h" /* j2s_type, j2s_flag, J2S_MAX_NAME for tools */


#ifdef __cplusplus
}
#endif

#endif /* J2S_COMMON_H */
