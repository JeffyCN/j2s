/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#ifndef J2S_INTERNAL_H
#define J2S_INTERNAL_H

#include "j2s.h"
#include <stdatomic.h>
#include <string.h>

/* Precomputed hash slot for string -> index maps */
typedef struct {
	uint32_t hash;
	int32_t index; /* -1 = empty */
} j2s_name_slot_t;

/* Precomputed hash slot for enum value -> enum_values[] index */
typedef struct {
	int32_t value;
	int32_t ev_index;
	uint8_t used;
	uint8_t name_len;
} j2s_val_slot_t;

/* Flattened per-struct field metadata */
typedef struct {
	int32_t obj_index;
	uint32_t name_hash;
	uint32_t name_len;
	int32_t len_for_obj_index; /* >= 0 if this field is <other>_len */
} j2s_field_rt_t;

/* Precomputed per-struct lookup table */
typedef struct {
	uint32_t unpadded_size;
	uint32_t field_count;
	j2s_field_rt_t *fields;
	uint32_t hash_cap;
	j2s_name_slot_t *hash_slots; /* maps field name -> index in fields[] */
} j2s_struct_rt_t;

/* Precomputed per-enum bidirectional O(1) lookup tables */
typedef struct {
	uint32_t name_cap;
	j2s_name_slot_t *name_slots; /* maps enum value name -> enum_values[] idx */
	uint32_t val_cap;
	j2s_val_slot_t *val_slots;   /* maps int32 value -> enum_values[] idx */
} j2s_enum_rt_t;

/* Open-addressed ownership tracking entry */
typedef enum {
	J2S_SLOT_EMPTY = 0,
	J2S_SLOT_USED = 1,
	J2S_SLOT_TOMB = 2,
} j2s_slot_state_t;

typedef enum {
	J2S_FREE_HOOK = 0, /* rt->track.free_fn / ctx->hooks.free_fn */
	J2S_FREE_LIBC = 1, /* standard free() */
	J2S_FREE_WEAK = 2, /* strong override j2s_release_data(ctx, ptr) */
} j2s_free_kind_t;

typedef struct {
	void *ptr;
	uint8_t state;
	uint8_t free_kind;
	bool freeable;
} j2s_track_slot_t;

typedef struct {
	atomic_flag lock;
	size_t count;
	size_t used_and_tomb;
	size_t cap;
	j2s_track_slot_t *slots;
	void (*free_fn)(void *user, void *ptr);
	void *free_user;
} j2s_alloc_track_t;

/* Eagerly initialized runtime context stored at ctx->priv */
typedef struct {
	uint32_t magic;
	uint32_t schema_hash;	  /* Layout-sensitive magic (seed + ABI layout) */
	uint32_t struct_name_cap;
	j2s_name_slot_t *struct_name_slots;
	j2s_struct_rt_t *structs;
	j2s_enum_rt_t *enums;
	uint8_t *enum_val_lens;   /* Cached strlen for enum_values[i].name */
	uint8_t *obj_is_len_bits; /* Bitset: 1 if objs[i] is referenced by any len_index */
	j2s_alloc_track_t track;
} j2s_runtime_t;

static inline bool j2s_bitset_get(const uint8_t *bits, int32_t idx)
{
	return (bits[idx >> 3] & (uint8_t)(1u << (idx & 7))) != 0;
}

static inline void j2s_bitset_set(uint8_t *bits, int32_t idx)
{
	bits[idx >> 3] |= (uint8_t)(1u << (idx & 7));
}

#define J2S_RT_MAGIC 0x4A325352u /* "J2SR" */

/* Stack-local immutable descriptor view (eliminates mutating ctx->objs) */
typedef struct {
	int32_t obj_index;
	uint8_t type;
	uint8_t flags;
	uint32_t offset;
	uint32_t elem_size;
	uint32_t num_elem;
	uint32_t base_elem_size;
	int32_t struct_index;
	int32_t enum_index;
	int32_t len_index;
	const char *name;
} j2s_view_t;

/* Undo slice for in-place @<name>_index modifications inside existing buffers */
typedef struct {
	void *addr;
	void *old_bytes;
	size_t len;
} j2s_undo_slice_t;

#define J2S_TXN_INLINE_BACKUP 256u

/* Transactional mutation log for atomic replace & OOM rollback */
typedef struct {
	j2s_ctx *ctx;
	void *root_ptr;
	void *root_backup;
	size_t root_size;
	uint64_t root_backup_inline[J2S_TXN_INLINE_BACKUP / sizeof(uint64_t)];

	void **new_ptrs;
	size_t new_count;
	size_t new_cap;
	void **new_hash;
	size_t new_hash_cap;
	bool new_uses_custom;

	void **retired_ptrs;
	size_t retired_count;
	size_t retired_cap;
	void **retired_hash;
	size_t retired_hash_cap;

	j2s_undo_slice_t *undos;
	size_t undo_count;
	size_t undo_cap;
} j2s_txn_t;

/* Shared inline raw buffer writers (no per-token NUL write) */
static inline bool j2s_buf_ensure_inline(j2s_buf_t *buf, size_t extra)
{
	if (!buf || buf->failed)
		return false;
	if (buf->data && buf->cap - buf->len > extra)
		return true;
	return j2s_buf_reserve(buf, extra);
}

static inline bool j2s_buf_raw_putc(j2s_buf_t *buf, char ch)
{
	if (!j2s_buf_ensure_inline(buf, 1u))
		return false;
	buf->data[buf->len++] = ch;
	return true;
}

static inline bool j2s_buf_raw_append(j2s_buf_t *buf, const char *s, size_t len)
{
	if (!len)
		return buf && !buf->failed;
	if (!j2s_buf_ensure_inline(buf, len))
		return false;
	memcpy(buf->data + buf->len, s, len);
	buf->len += len;
	return true;
}

static inline bool j2s_buf_raw_indent(j2s_buf_t *buf, uint32_t depth)
{
	if (!depth)
		return buf && !buf->failed;
	if (!j2s_buf_ensure_inline(buf, depth))
		return false;
	memset(buf->data + buf->len, '\t', depth);
	buf->len += depth;
	return true;
}

/* Non-NUL-terminating buffer serializers (implemented in src/j2s_json.c) */
bool j2s_buf_raw_append_escaped(j2s_buf_t *buf, const char *s, size_t len);
bool j2s_buf_raw_append_i64(j2s_buf_t *buf, int64_t val);
bool j2s_buf_raw_append_u64(j2s_buf_t *buf, uint64_t val);
bool j2s_buf_raw_append_f64(j2s_buf_t *buf, double val, j2s_float_mode_t mode,
			    bool is_f32);

/* Shared C-locale 0-ULP float & UTF-8 / \uXXXX helpers */
bool j2s_parse_double_c_locale(const char *slice, size_t len, double *out);

static inline int j2s_hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

static inline bool j2s_parse_hex4(const char *s, uint32_t *out)
{
	uint32_t v = 0;

	for (int i = 0; i < 4; i++) {
		int hv = j2s_hex_val(s[i]);
		if (hv < 0)
			return false;
		v = (v << 4) | (uint32_t)hv;
	}
	*out = v;
	return true;
}

static inline size_t j2s_encode_utf8(uint32_t cp, char *dst)
{
	if (cp <= 0x7Fu) {
		dst[0] = (char)cp;
		return 1u;
	}
	if (cp <= 0x7FFu) {
		dst[0] = (char)(0xC0u | (cp >> 6));
		dst[1] = (char)(0x80u | (cp & 0x3Fu));
		return 2u;
	}
	if (cp <= 0xFFFFu) {
		dst[0] = (char)(0xE0u | (cp >> 12));
		dst[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
		dst[2] = (char)(0x80u | (cp & 0x3Fu));
		return 3u;
	}
	dst[0] = (char)(0xF0u | (cp >> 18));
	dst[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
	dst[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
	dst[3] = (char)(0x80u | (cp & 0x3Fu));
	return 4u;
}

/* Validate one multi-byte UTF-8 sequence (s[0] >= 0x80); returns 2..4 or 0 */
static inline size_t j2s_utf8_validate_seq(const uint8_t *s, size_t rem)
{
	uint8_t c = s[0];

	if (c < 0xC2u)
		return 0u;
	if (c <= 0xDFu) {
		if (rem < 2u || (s[1] & 0xC0u) != 0x80u)
			return 0u;
		return 2u;
	}
	if (c <= 0xEFu) {
		uint8_t b1, b2;
		if (rem < 3u)
			return 0u;
		b1 = s[1];
		b2 = s[2];
		if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u)
			return 0u;
		if (c == 0xE0u && b1 < 0xA0u)
			return 0u; /* overlong */
		if (c == 0xEDu && b1 >= 0xA0u)
			return 0u; /* surrogate */
		return 3u;
	}
	if (c <= 0xF4u) {
		uint8_t b1, b2, b3;
		if (rem < 4u)
			return 0u;
		b1 = s[1];
		b2 = s[2];
		b3 = s[3];
		if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u ||
		    (b3 & 0xC0u) != 0x80u)
			return 0u;
		if (c == 0xF0u && b1 < 0x90u)
			return 0u; /* overlong */
		if (c == 0xF4u && b1 >= 0x90u)
			return 0u; /* > U+10FFFF */
		return 4u;
	}
	return 0u;
}

/* Library diagnostic log router (implemented in src/j2s_utils.c) */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 5, 6)))
#endif
void j2s_log_emit(j2s_log_level_t level, const char *file, int line,
		  const char *func, const char *fmt, ...);

/* Layout-sensitive effective schema magic (implemented in src/j2s_utils.c) */
uint32_t j2s_effective_schema_magic(const j2s_ctx *ctx);

/* Thread-local error reporting (never mutates shared const j2s_ctx) */
void j2s_tls_set_error(j2s_err_t code, const j2s_parse_err_t *perr);
void j2s_tls_clear_error(void);

/* Runtime index & allocator management (implemented in src/j2s_utils.c) */
j2s_err_t j2s_rt_build(j2s_ctx *ctx);
void j2s_rt_destroy(j2s_ctx *ctx);
const j2s_runtime_t *j2s_rt_get_const(const j2s_ctx *ctx);
j2s_err_t j2s_ensure_ready(j2s_ctx *ctx);

void *j2s_raw_alloc_unlocked(j2s_ctx *ctx, size_t size,
			     uint8_t *out_free_kind, bool *already_tracked);
void j2s_raw_free_unlocked(j2s_ctx *ctx, uint8_t free_kind, void *ptr);

bool j2s_track_has_active(const j2s_ctx *ctx);
j2s_err_t j2s_txn_init(j2s_txn_t *txn, j2s_ctx *ctx, void *root_ptr,
		       size_t root_size);
void *j2s_txn_alloc(j2s_txn_t *txn, size_t size, j2s_err_t *err_out);
j2s_err_t j2s_txn_retire_ptr(j2s_txn_t *txn, void *old_ptr);
j2s_err_t j2s_txn_record_undo(j2s_txn_t *txn, void *addr, size_t len);
j2s_err_t j2s_txn_commit(j2s_txn_t *txn);
void j2s_txn_abort(j2s_txn_t *txn);

/* Core conversion routines (implemented in src/j2s.c) */
int j2s_resolve_struct_index(const j2s_ctx *ctx, const char *name);
j2s_err_t j2s_apply_str_internal(j2s_ctx *ctx, const char *struct_name,
				 const char *json, size_t len,
				 void *struct_ptr, bool full_reset,
				 j2s_parse_err_t *err);
uint32_t j2s_compute_struct_size_raw(const j2s_ctx *ctx, int struct_index);
j2s_err_t j2s_cache_write_fd(const j2s_ctx *ctx, int struct_index, int fd,
			     const void *ptr);
j2s_err_t j2s_cache_read_fd(j2s_ctx *ctx, int struct_index, int fd, void *ptr,
			    uint64_t max_budget);
j2s_err_t j2s_write_all_fd(int fd, const void *buf, size_t len);
j2s_err_t j2s_read_exact_fd(int fd, void *buf, size_t len);

#endif /* J2S_INTERNAL_H */
