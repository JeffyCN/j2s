/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#ifndef J2S_JSON_H
#define J2S_JSON_H

#ifdef __cplusplus
extern "C" {
#endif

#include "j2s_types.h"

/* JSON node value type */
typedef enum {
	J2S_JSON_NULL = 0,
	J2S_JSON_BOOL,
	J2S_JSON_NUM,
	J2S_JSON_STR,
	J2S_JSON_ARR,
	J2S_JSON_OBJ,
} j2s_json_type_t;

/* Three-channel lossless numeric representation */
typedef enum {
	J2S_NUM_I64 = 0,
	J2S_NUM_U64 = 1,
	J2S_NUM_F64 = 2,
} j2s_num_kind_t;

typedef struct j2s_arena j2s_arena_t;
typedef struct j2s_json j2s_json_t;
typedef struct j2s_json_doc j2s_json_doc_t;
typedef struct j2s_json_slot j2s_json_slot_t;

/*
 * Dynamic byte buffer backed exclusively by standard malloc/realloc/free.
 * Formatting settings are passed explicitly to print/dump calls (single source
 * of truth), and detached strings are always safe to pass to free().
 */
typedef struct {
	char *data;
	size_t len;
	size_t cap;
	bool failed;
	bool fixed;
} j2s_buf_t;

/* Arena-allocated JSON DOM node */
struct j2s_json {
	uint8_t type;		 /* j2s_json_type_t */
	uint8_t num_kind;	 /* j2s_num_kind_t */
	bool has_at_key;	 /* True if any object key starts with '@' */
	bool owns_arena;	 /* True only on standalone DOM roots */
	uint32_t key_len;
	uint32_t key_hash;
	const char *key;
	j2s_json_t *next;
	j2s_arena_t *owned_arena; /* Owning arena; freed only if owns_arena */
	union {
		bool b;
		int64_t i64;
		uint64_t u64;
		double f64;
		struct {
			const char *ptr;
			size_t len;
		} s;
		struct {
			j2s_json_t *head;
			j2s_json_t *tail;
			uint32_t count;
			uint32_t index_cap;
			union {
				j2s_json_t **arr_items;
				j2s_json_slot_t *obj_slots;
			};
		} c;
	} v;
	size_t offset;		 /* Source byte offset (0 if synthetic) */
	uint32_t line;		 /* 1-based source line (0 if synthetic) */
	uint32_t col;		 /* 1-based source column (0 if synthetic) */
};

static inline bool j2s_json_obj_has_at_key(const j2s_json_t *obj)
{
	return obj && obj->type == J2S_JSON_OBJ && obj->has_at_key;
}

/* Buffer lifecycle */
void j2s_buf_init(j2s_buf_t *buf);
void j2s_buf_init_cap(j2s_buf_t *buf, size_t initial_cap);
void j2s_buf_init_fixed(j2s_buf_t *buf, char *storage, size_t cap);
void j2s_buf_reset(j2s_buf_t *buf);
void j2s_buf_free(j2s_buf_t *buf);
char *j2s_buf_steal(j2s_buf_t *buf, size_t *out_len);

/* Streaming JSON writer primitives */
bool j2s_buf_reserve(j2s_buf_t *buf, size_t extra);
bool j2s_buf_putc(j2s_buf_t *buf, char ch);
bool j2s_buf_append(j2s_buf_t *buf, const char *s, size_t len);
bool j2s_buf_append_cstr(j2s_buf_t *buf, const char *s);
bool j2s_buf_append_indent(j2s_buf_t *buf, uint32_t depth);
bool j2s_buf_append_escaped(j2s_buf_t *buf, const char *s, size_t len);
bool j2s_buf_append_i64(j2s_buf_t *buf, int64_t val);
bool j2s_buf_append_u64(j2s_buf_t *buf, uint64_t val);
bool j2s_buf_append_f64(j2s_buf_t *buf, double val, j2s_float_mode_t mode,
			bool is_f32);

/* FNV-1a 32-bit string hash */
uint32_t j2s_fnv1a32(const char *s, size_t len);

/* Parse & print (len is exact byte length; len == 0 returns J2S_ERR_PARSE) */
j2s_err_t j2s_json_parse(const char *input, size_t len, uint16_t max_depth,
			 j2s_json_doc_t **out_doc, j2s_parse_err_t *err);
j2s_json_t *j2s_json_doc_root(const j2s_json_doc_t *doc);
j2s_arena_t *j2s_json_doc_arena(j2s_json_doc_t *doc);
void j2s_json_free(j2s_json_doc_t *doc);
void j2s_json_node_free(j2s_json_t *root);

j2s_err_t j2s_json_print_to_buf(const j2s_json_t *node, bool pretty,
				j2s_float_mode_t fmode, j2s_buf_t *out_buf);
char *j2s_json_print(const j2s_json_t *node, bool pretty,
		     j2s_float_mode_t fmode, size_t *out_len);

/* Fast collision-safe DOM accessors */
j2s_json_t *j2s_json_obj_get(j2s_arena_t *arena, j2s_json_t *obj,
			     const char *key);
j2s_json_t *j2s_json_obj_get_hashed(j2s_arena_t *arena, j2s_json_t *obj,
				    const char *key, uint32_t key_len,
				    uint32_t key_hash);
j2s_json_t *j2s_json_arr_get(j2s_arena_t *arena, j2s_json_t *arr, uint32_t idx);

/* Arena DOM construction & mutation helpers */
j2s_json_t *j2s_json_create_standalone(j2s_json_type_t type);
j2s_json_t *j2s_json_new_node(j2s_arena_t *arena, j2s_json_type_t type);
j2s_json_t *j2s_json_new_str(j2s_arena_t *arena, const char *s, size_t len);
j2s_json_t *j2s_json_new_bool(j2s_arena_t *arena, bool val);
j2s_json_t *j2s_json_new_i64(j2s_arena_t *arena, int64_t val);
j2s_json_t *j2s_json_new_u64(j2s_arena_t *arena, uint64_t val);
j2s_json_t *j2s_json_new_f64(j2s_arena_t *arena, double val);

bool j2s_json_arr_append(j2s_json_t *arr, j2s_json_t *item);
bool j2s_json_obj_add(j2s_arena_t *arena, j2s_json_t *obj, const char *key,
		      size_t key_len, j2s_json_t *item);
bool j2s_json_obj_detach(j2s_json_t *obj, j2s_json_t *target);
bool j2s_json_obj_replace(j2s_arena_t *arena, j2s_json_t *obj, const char *key,
			  j2s_json_t *replacement);

bool j2s_json_set_str(j2s_arena_t *arena, j2s_json_t *node, const char *s,
		      size_t len);
void j2s_json_set_bool(j2s_json_t *node, bool val);
void j2s_json_set_i64(j2s_json_t *node, int64_t val);
void j2s_json_set_u64(j2s_json_t *node, uint64_t val);
void j2s_json_set_f64(j2s_json_t *node, double val);

#ifdef __cplusplus
}
#endif

#endif /* J2S_JSON_H */
