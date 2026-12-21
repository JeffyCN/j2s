/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#ifndef J2S_H
#define J2S_H

#ifdef __cplusplus
extern "C" {
#endif

#include "j2s_json.h"
#include "j2s_types.h"

/* =========================================================================
 * j2s Public API, release 1.0 (const-correct, unified j2s_err_t,
 * thread-safe reads)
 *
 * This is the complete public surface of j2s 1.0.  The legacy j2s entry
 * points (j2s_dump_root_struct, j2s_modify_struct, j2s_query_struct,
 * j2s_json_file_to_struct, the JSON-DOM helpers and cache-fd helpers)
 * are NOT declared here; source-compatible declarations live in the
 * opt-in header "j2s_compat.h" (see docs/migration-from-legacy-j2s.md).
 * ========================================================================= */

/* --- Context lifecycle --------------------------------------------------- */

/*
 * Initialize a context from the parser-generated schema bundle.
 *
 * When "j2s_generated.h" is included in the same translation unit the
 * generated tables are used directly; when linking against libj2s.a the
 * weak "_j2s_default_schema()" provider emitted by the generated header
 * resolves the schema across translation units.  Without any generated
 * header, j2s_init fails gracefully with TLS J2S_ERR_SCHEMA.
 */
void j2s_init(j2s_ctx *ctx);
void j2s_deinit(j2s_ctx *ctx);

/* Initialize / tear down a runtime context from an explicit schema bundle */
j2s_err_t j2s_ctx_init(j2s_ctx *ctx, const j2s_schema_t *schema,
		       int root_struct_index);
void j2s_ctx_deinit(j2s_ctx *ctx);

/* Validate a schema bundle (cycle-free DAG, legal flags, valid indices) */
j2s_err_t j2s_validate_schema(const j2s_schema_t *schema);

/* --- Configuration (call before concurrent multi-thread use) ------------- */

j2s_err_t j2s_set_alloc_hooks(j2s_ctx *ctx, const j2s_alloc_hooks_t *hooks);
j2s_err_t j2s_set_float_mode(j2s_ctx *ctx, j2s_float_mode_t mode);
j2s_err_t j2s_set_max_depth(j2s_ctx *ctx, uint16_t max_depth);
void j2s_set_strict_mode(j2s_ctx *ctx, bool strict);
void j2s_set_format_json(j2s_ctx *ctx, bool format);
void j2s_set_dump_desc(j2s_ctx *ctx, bool dump_desc);
void j2s_set_dump_enums(j2s_ctx *ctx, bool dump_enums);
void j2s_set_manage_data(j2s_ctx *ctx, bool manage);

/* --- Context-owned memory registry ---------------------------------------
 *
 * Allocations registered with the context are released automatically on
 * j2s_deinit()/j2s_ctx_deinit(); dynamic pointer fields replaced by
 * j2s_apply*() are unregistered and freed transactionally.
 */
void *j2s_alloc_data(j2s_ctx *ctx, size_t size);
int j2s_add_data(j2s_ctx *ctx, void *ptr, bool freeable);
void j2s_release_data(j2s_ctx *ctx, void *ptr);

/* --- Diagnostics ---------------------------------------------------------- */

/* Thread-local error diagnostics and human-readable error strings */
j2s_err_t j2s_last_error(const j2s_ctx *ctx);
const j2s_parse_err_t *j2s_last_parse_error(const j2s_ctx *ctx);
const char *j2s_strerror(j2s_err_t err);

/* Global diagnostic log routing (NULL restores default stderr; J2S_LOG_NONE silences) */
void j2s_set_log_handler(j2s_log_fn fn, void *user);
void j2s_set_log_level(j2s_log_level_t min_level);

/* Free a malloc-backed string returned by j2s_dump* / j2s_query* */
void j2s_free_str(char *str);

/* Read a whole file into a malloc buffer (release with free()) */
void *j2s_read_file(const char *file, size_t *size);

/* Get the printable name of a j2s type */
const char *j2s_type_name(j2s_type type);

/* --- Struct -> JSON serialization (lock-free, never mutates ctx) ---------- */

/* Streaming serialization straight into a caller-provided contiguous buffer */
j2s_err_t j2s_dump_to_buf(const j2s_ctx *ctx, const char *struct_name,
			  const void *struct_ptr, const j2s_dump_opts_t *opts,
			  j2s_buf_t *out_buf);
char *j2s_dump_ex(const j2s_ctx *ctx, const char *struct_name,
		  const void *struct_ptr, const j2s_dump_opts_t *opts,
		  size_t *out_len);
static inline char *j2s_dump(const j2s_ctx *ctx, const void *root_ptr,
			     size_t *out_len)
{
	return j2s_dump_ex(ctx, NULL, root_ptr, NULL, out_len);
}

/* Template JSON generation (@member annotations, enum placeholders) */
char *j2s_template_dump(const j2s_ctx *ctx, const char *struct_name,
			const j2s_dump_opts_t *opts, size_t *out_len);

/* --- JSON -> struct deserialization (transactional pointer replacement) -- */

/*
 * Apply a JSON document to a struct.  len == 0 with a non-NULL json means
 * "NUL-terminated C string" (strlen is applied internally; callers passing
 * non-NUL-terminated slices should reject zero-length slices themselves).
 */
j2s_err_t j2s_apply_str_ex(j2s_ctx *ctx, const char *struct_name,
			   const char *json, size_t len, void *struct_ptr,
			   j2s_parse_err_t *err);
/*
 * Apply a JSON document to the root struct.  len == 0 with a non-NULL
 * json means "NUL-terminated C string" (strlen is applied internally).
 */
static inline j2s_err_t j2s_apply_str(j2s_ctx *ctx, const char *json,
				      size_t len, void *root_ptr,
				      j2s_parse_err_t *err)
{
	return j2s_apply_str_ex(ctx, NULL, json, len, root_ptr, err);
}
j2s_err_t j2s_apply_file(j2s_ctx *ctx, const char *struct_name,
			 const char *path, void *struct_ptr,
			 j2s_parse_err_t *err);

/* --- Partial JSON query projection (lock-free, never mutates ctx) -------- */

/*
 * Project requested fields from struct_ptr into a JSON string.
 * len == 0 with a non-NULL query string means "NUL-terminated C string"
 * (strlen is applied internally).
 */
j2s_err_t j2s_query_str(const j2s_ctx *ctx, const char *struct_name,
			const char *query_json, size_t len,
			const void *struct_ptr, char **out_json,
			size_t *out_len, j2s_parse_err_t *err);
char *j2s_query_ex(const j2s_ctx *ctx, const char *query, size_t len,
		   const void *ptr, const j2s_dump_opts_t *opts,
		   j2s_parse_err_t *perr);

/* --- Binary struct cache (atomic mkstemp+fsync+rename, O_NOFOLLOW) ------- */

j2s_err_t j2s_cache_save(const j2s_ctx *ctx, const char *struct_name,
			 const char *cache_path, const void *struct_ptr,
			 const void *auth, size_t auth_len);
j2s_err_t j2s_cache_load(j2s_ctx *ctx, const char *struct_name,
			 const char *cache_path, void *struct_ptr,
			 const void *auth, size_t auth_len);

/* --- JSON DOM utilities --------------------------------------------------- */

/* Dump every registered enum constant to a JSON DOM object */
j2s_json_t *j2s_enums_to_json(const j2s_ctx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* J2S_H */
