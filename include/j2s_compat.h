/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#ifndef J2S_COMPAT_H
#define J2S_COMPAT_H

/* =========================================================================
 * legacy-j2s source-compatibility layer (OPT-IN)
 *
 * This header is NOT included by "j2s.h".  Existing legacy-j2s source files keep
 * compiling by adding a single line:
 *
 *     #include "j2s_compat.h"
 *
 * All entry points below are implemented on top of the 1.0 engine and keep
 * the exact legacy signatures and semantics (returning int/-1/NULL instead of
 * j2s_err_t).  New code should prefer the primary API declared in "j2s.h".
 * See docs/migration-from-legacy-j2s.md for the per-symbol mapping table.
 * ========================================================================= */

#include "j2s.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Get size of struct (without trailing alignment padding, legacy rule) */
int j2s_struct_size(j2s_ctx *ctx, int struct_index);

/* --- JSON DOM helpers (free DOM nodes with j2s_json_node_free) ------------ */

j2s_json_t *j2s_struct_to_template_json(j2s_ctx *ctx, const char *name);
j2s_json_t *j2s_struct_to_json(j2s_ctx *ctx, const char *name, void *ptr);
int j2s_json_to_struct(j2s_ctx *ctx, j2s_json_t *json, const char *name,
		       void *ptr);
int j2s_json_from_struct(j2s_ctx *ctx, j2s_json_t *json, const char *name,
			 void *ptr);

/* Dump root struct to template JSON DOM */
#define j2s_root_struct_to_template_json(ctx) \
	j2s_struct_to_template_json(ctx, NULL)

/* Dump root struct to JSON DOM */
#define j2s_root_struct_to_json(ctx, ptr) \
	j2s_struct_to_json(ctx, NULL, ptr)

/* Apply JSON DOM to root struct */
#define j2s_json_to_root_struct(ctx, json, ptr) \
	j2s_json_to_struct(ctx, json, NULL, ptr)

/* Query JSON DOM from root struct */
#define j2s_json_from_root_struct(ctx, json, ptr) \
	j2s_json_from_struct(ctx, json, NULL, ptr)

/* --- fd-based binary cache (legacy wire format) ------------------------------- */

void j2s_struct_to_cache(j2s_ctx *ctx, const char *name, int fd, void *ptr);
int j2s_struct_from_cache(j2s_ctx *ctx, const char *name, int fd, void *ptr);

/* Store root struct to cache fd */
#define j2s_root_struct_to_cache(ctx, fd, ptr) \
	j2s_struct_to_cache(ctx, NULL, fd, ptr)

/* Restore root struct from cache fd */
#define j2s_root_struct_from_cache(ctx, fd, ptr) \
	j2s_struct_from_cache(ctx, NULL, fd, ptr)

/* --- String/file convenience wrappers ------------------------------------- */

/* Apply JSON file to root struct (returns -1 on error, legacy style) */
int j2s_json_file_to_struct(j2s_ctx *ctx, const char *file, void *ptr);

/* Dump struct (name == NULL: root struct) to a malloc'd JSON string */
char *j2s_dump_struct(j2s_ctx *ctx, const char *name, void *ptr);

/* Dump root struct to JSON */
#define j2s_dump_root_struct(ctx, ptr) \
	j2s_dump_struct(ctx, NULL, ptr)

/* Dump structs to JSON, info should end with {NULL, NULL} */
char *j2s_dump_structs(j2s_ctx *ctx, j2s_struct_info *info);

/* Dump struct (name == NULL: root struct) to a malloc'd template string */
char *j2s_dump_template_struct(j2s_ctx *ctx, const char *name);

/* Dump root struct to template JSON */
#define j2s_dump_template_root_struct(ctx) \
	j2s_dump_template_struct(ctx, NULL)

/* Apply a NUL-terminated JSON string to root struct (-1 on error) */
int j2s_modify_struct(j2s_ctx *ctx, const char *str, void *ptr);

/* Query JSON projection from root struct (malloc'd, NULL on error) */
char *j2s_query_struct(j2s_ctx *ctx, const char *str, void *ptr);

/* --- File-based binary cache ----------------------------------------------- */

int j2s_load_struct_cache(j2s_ctx *ctx, const char *cache_file, void *ptr,
			  void *auth_data, int auth_size);
void j2s_save_struct_cache(j2s_ctx *ctx, const char *cache_file, void *ptr,
			   void *auth_data, int auth_size);

/* Load/save root struct to cache file (unauthenticated) */
#define j2s_load_cache(ctx, cache_file, ptr) \
	j2s_load_struct_cache(ctx, cache_file, ptr, NULL, 0)
#define j2s_save_cache(ctx, cache_file, ptr) \
	j2s_save_struct_cache(ctx, cache_file, ptr, NULL, 0)

#ifdef __cplusplus
}
#endif

#endif /* J2S_COMPAT_H */
