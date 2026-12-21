/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "j2s_internal.h"
#include "j2s_compat.h"
#include "common.h"
#include <string.h>

#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <sys/stat.h>

/* Route library diagnostics through configurable log handler */
#undef DBG
#undef INFO
#undef WARN
#undef ERR
#define DBG(...)  j2s_log_emit(J2S_LOG_DEBUG, __FILE__, __LINE__, __func__, __VA_ARGS__)
#define INFO(...) j2s_log_emit(J2S_LOG_INFO,  __FILE__, __LINE__, __func__, __VA_ARGS__)
#define WARN(...) j2s_log_emit(J2S_LOG_WARN,  __FILE__, __LINE__, __func__, __VA_ARGS__)
#define ERR(...)  j2s_log_emit(J2S_LOG_ERROR, __FILE__, __LINE__, __func__, __VA_ARGS__)

/* =========================================================================
 * 1. View Algebra & O(1) Schema Lookups (zero ctx->objs writes)
 * ========================================================================= */

static inline j2s_view_t view_from_obj(const j2s_ctx *ctx, int32_t obj_index)
{
	const j2s_obj *o = &ctx->objs[obj_index];
	j2s_view_t v;

	v.obj_index = obj_index;
	v.type = o->type;
	v.flags = o->flags;
	v.offset = o->offset;
	v.elem_size = o->elem_size;
	v.num_elem = o->num_elem;
	v.base_elem_size = o->base_elem_size;
	v.struct_index = o->struct_index;
	v.enum_index = o->enum_index;
	v.len_index = o->len_index;
	v.name = o->name;
	return v;
}

/*
 * Peel one fixed-array dimension without mutating descriptor memory.
 * Exact pure-function equivalent of baseline j2s_extract_array (j2s.c:366-377).
 */
static inline j2s_view_t view_peel_array(j2s_view_t v)
{
	if (v.flags & J2S_FLAG_DEP_ARRAY) {
		v.flags = (uint8_t)(v.flags & ~J2S_FLAG_DEP_ARRAY);
		v.num_elem = v.base_elem_size ? (v.elem_size / v.base_elem_size)
					      : 1u;
	} else {
		v.flags = (uint8_t)(v.flags & ~J2S_FLAG_ARRAY);
		v.num_elem = 1u;
	}
	v.elem_size = v.base_elem_size;
	return v;
}

/*
 * Peel one dynamic-pointer dimension into a concrete array view at offset 0.
 * Exact pure-function equivalent of baseline j2s_extract_dynamic_array
 * (j2s.c:380-407) across POINTER, POINTER|DEP_POINTER, and
 * ARRAY|POINTER|ARRAY_POINTER.
 */
static inline j2s_view_t view_peel_dynamic(j2s_view_t v, uint32_t len)
{
	v.offset = 0;
	v.len_index = -1;
	v.num_elem = len;

	if (v.flags & J2S_FLAG_DEP_POINTER) {
		v.flags = (uint8_t)(v.flags & ~J2S_FLAG_DEP_POINTER);
	} else {
		v.flags = (uint8_t)(v.flags & ~(J2S_FLAG_ARRAY_POINTER |
						J2S_FLAG_POINTER));
	}

	if (v.flags & J2S_FLAG_ARRAY)
		v.flags |= J2S_FLAG_DEP_ARRAY;
	else
		v.flags |= J2S_FLAG_ARRAY;

	return v;
}

static inline uint16_t ctx_max_depth(const j2s_ctx *ctx)
{
	if (!ctx || ctx->max_depth == 0)
		return (uint16_t)J2S_DEFAULT_MAX_DEPTH;
	if (ctx->max_depth > J2S_MAX_MAX_DEPTH)
		return (uint16_t)J2S_MAX_MAX_DEPTH;
	return ctx->max_depth;
}

int j2s_resolve_struct_index(const j2s_ctx *ctx, const char *name)
{
	const j2s_runtime_t *rt;

	if (!ctx)
		return -1;
	if (!name)
		return (ctx->root_index >= 0 &&
			ctx->root_index < ctx->num_struct)
			       ? ctx->root_index
			       : -1;

	rt = j2s_rt_get_const(ctx);
	if (rt && rt->struct_name_slots && rt->struct_name_cap > 0) {
		size_t len = strlen(name);
		uint32_t h = j2s_fnv1a32(name, len);
		uint32_t mask = rt->struct_name_cap - 1u;
		uint32_t idx = h & mask;

		for (;;) {
			const j2s_name_slot_t *s = &rt->struct_name_slots[idx];
			if (s->index < 0)
				return -1;
			if (s->hash == h &&
			    strcmp(ctx->structs[s->index].name, name) == 0)
				return s->index;
			idx = (idx + 1u) & mask;
		}
	}

	for (int i = 0; i < ctx->num_struct; i++) {
		if (strcmp(ctx->structs[i].name, name) == 0)
			return i;
	}
	return -1;
}

uint32_t j2s_compute_struct_size_raw(const j2s_ctx *ctx, int struct_index)
{
	const j2s_struct *st;
	const j2s_obj *child = NULL;
	uint64_t max_end = 0;
	int steps = 0;

	if (!ctx || struct_index < 0 || struct_index >= ctx->num_struct)
		return 0;

	st = &ctx->structs[struct_index];
	for (int idx = st->child_index;
	     idx >= 0 && idx < ctx->num_obj && steps <= ctx->num_obj;
	     idx = child->next_index, steps++) {
		uint64_t csz, end;
		child = &ctx->objs[idx];
		if (J2S_IS_POINTER(child))
			csz = (uint64_t)sizeof(void *);
		else if (J2S_IS_ARRAY(child))
			csz = (uint64_t)child->elem_size *
			      (uint64_t)child->num_elem;
		else
			csz = (uint64_t)child->elem_size;
		end = (uint64_t)child->offset + csz;
		if (end > UINT32_MAX)
			return 0;
		if (end > max_end)
			max_end = end;
	}
	return (uint32_t)max_end;
}

int j2s_struct_size(j2s_ctx *ctx, int struct_index)
{
	const j2s_runtime_t *rt;

	if (!ctx || struct_index < 0 || struct_index >= ctx->num_struct)
		return 0;
	rt = j2s_rt_get_const(ctx);
	if (rt && rt->structs)
		return (int)rt->structs[struct_index].unpadded_size;
	return (int)j2s_compute_struct_size_raw(ctx, struct_index);
}

static uint32_t j2s_struct_backup_size(const j2s_ctx *ctx, int struct_index)
{
	uint32_t unpadded = (uint32_t)j2s_struct_size(
		(j2s_ctx *)(uintptr_t)ctx, struct_index);
	uint32_t full = (ctx && struct_index >= 0 &&
			 struct_index < ctx->num_struct)
				? ctx->structs[struct_index].struct_size
				: 0u;
	return (full >= unpadded && full > 0u) ? full : unpadded;
}

const char *j2s_type_name(j2s_type type)
{
	switch (type) {
	case J2S_TYPE_INT_8:	return "int8_t";
	case J2S_TYPE_UINT_8:	return "uint8_t";
	case J2S_TYPE_INT_16:	return "int16_t";
	case J2S_TYPE_UINT_16:	return "uint16_t";
	case J2S_TYPE_INT_32:	return "int32_t";
	case J2S_TYPE_UINT_32:	return "uint32_t";
	case J2S_TYPE_INT_64:	return "int64_t";
	case J2S_TYPE_UINT_64:	return "uint64_t";
	case J2S_TYPE_FLOAT:	return "float";
	case J2S_TYPE_DOUBLE:	return "double";
	case J2S_TYPE_STRING:	return "char";
	case J2S_TYPE_STRUCT:	return "struct";
	case J2S_TYPE_BOOL:	return "bool";
	default:		return "unknown";
	}
}

static int32_t enum_name_to_val(const j2s_ctx *ctx, int32_t enum_idx,
				const char *name, bool *found_out)
{
	const j2s_runtime_t *rt;
	const j2s_enum *en;

	if (found_out)
		*found_out = false;
	if (!ctx || enum_idx < 0 || enum_idx >= ctx->num_enum)
		return -1;
	en = &ctx->enums[enum_idx];
	if (!name) {
		WARN("unknown enum name: <null> for %s\n", en->name);
		return -1;
	}

	rt = j2s_rt_get_const(ctx);
	if (rt && rt->enums && rt->enums[enum_idx].name_slots &&
	    rt->enums[enum_idx].name_cap > 0) {
		const j2s_enum_rt_t *ert = &rt->enums[enum_idx];
		size_t len = strlen(name);
		uint32_t h = j2s_fnv1a32(name, len);
		uint32_t mask = ert->name_cap - 1u;
		uint32_t idx = h & mask;

		for (;;) {
			const j2s_name_slot_t *s = &ert->name_slots[idx];
			if (s->index < 0)
				break;
			if (s->hash == h &&
			    strcmp(ctx->enum_values[s->index].name, name) == 0) {
				if (found_out)
					*found_out = true;
				return ctx->enum_values[s->index].value;
			}
			idx = (idx + 1u) & mask;
		}
	} else {
		for (int i = 0; i < en->num_value; i++) {
			const j2s_enum_value *ev =
				&ctx->enum_values[en->value_index + i];
			if (strcmp(ev->name, name) == 0) {
				if (found_out)
					*found_out = true;
				return ev->value;
			}
		}
	}

	WARN("unknown enum name: %s for %s\n", name, en->name);
	return -1;
}

static const char *enum_val_to_name_len(const j2s_ctx *ctx, int32_t enum_idx,
					int32_t val, size_t *len_out)
{
	const j2s_runtime_t *rt;
	const j2s_enum *en;

	if (!ctx || enum_idx < 0 || enum_idx >= ctx->num_enum) {
		if (len_out)
			*len_out = 7u;
		return "INVALID";
	}
	en = &ctx->enums[enum_idx];

	rt = j2s_rt_get_const(ctx);
	if (rt && rt->enums && rt->enums[enum_idx].val_slots &&
	    rt->enums[enum_idx].val_cap > 0) {
		const j2s_enum_rt_t *ert = &rt->enums[enum_idx];
		uint32_t mask = ert->val_cap - 1u;
		uint32_t h = ((uint32_t)val * 2654435761u);
		uint32_t idx = h & mask;

		for (;;) {
			const j2s_val_slot_t *s = &ert->val_slots[idx];
			if (!s->used)
				break;
			if (s->value == val) {
				if (len_out)
					*len_out = s->name_len;
				return ctx->enum_values[s->ev_index].name;
			}
			idx = (idx + 1u) & mask;
		}
	} else {
		for (int i = 0; i < en->num_value; i++) {
			int32_t ev_idx = en->value_index + i;
			const j2s_enum_value *ev = &ctx->enum_values[ev_idx];
			if (ev->value == val) {
				if (len_out)
					*len_out = (rt && rt->enum_val_lens)
							   ? rt->enum_val_lens[ev_idx]
							   : strlen(ev->name);
				return ev->name;
			}
		}
	}

	WARN("unknown enum value: %d for %s\n", (int)val, en->name);
	if (len_out)
		*len_out = 7u;
	return "INVALID";
}

/* =========================================================================
 * 2. Lossless Typed Scalar Read / Write Helpers
 * ========================================================================= */

static int64_t read_len_member(const j2s_ctx *ctx, int32_t len_index,
			       const void *struct_base)
{
	const j2s_obj *lo;
	const uint8_t *p;

	if (!ctx || !struct_base || len_index < 0 || len_index >= ctx->num_obj)
		return 0;
	lo = &ctx->objs[len_index];
	p = (const uint8_t *)struct_base + lo->offset;

	switch (lo->type) {
	case J2S_TYPE_INT_8:	return *(const int8_t *)p;
	case J2S_TYPE_UINT_8:	return *(const uint8_t *)p;
	case J2S_TYPE_INT_16:	return *(const int16_t *)p;
	case J2S_TYPE_UINT_16:	return *(const uint16_t *)p;
	case J2S_TYPE_INT_32:	return *(const int32_t *)p;
	case J2S_TYPE_UINT_32:	return (int64_t)*(const uint32_t *)p;
	case J2S_TYPE_INT_64:	return *(const int64_t *)p;
	case J2S_TYPE_UINT_64: {
		uint64_t u = *(const uint64_t *)p;
		return u > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)u;
	}
	default:
		return 0;
	}
}

static bool len_fits_member(const j2s_ctx *ctx, int32_t len_index, uint32_t len)
{
	const j2s_obj *lo;

	if (!ctx || len_index < 0 || len_index >= ctx->num_obj)
		return false;
	lo = &ctx->objs[len_index];
	switch (lo->type) {
	case J2S_TYPE_INT_8:	return len <= (uint32_t)INT8_MAX;
	case J2S_TYPE_UINT_8:	return len <= (uint32_t)UINT8_MAX;
	case J2S_TYPE_INT_16:	return len <= (uint32_t)INT16_MAX;
	case J2S_TYPE_UINT_16:	return len <= (uint32_t)UINT16_MAX;
	case J2S_TYPE_INT_32:	return len <= (uint32_t)INT32_MAX;
	case J2S_TYPE_UINT_32:
	case J2S_TYPE_INT_64:
	case J2S_TYPE_UINT_64:	return true;
	default:		return false;
	}
}

static j2s_err_t write_len_member(const j2s_ctx *ctx, int32_t len_index,
				  void *struct_base, uint32_t len)
{
	const j2s_obj *lo;
	uint8_t *p;

	if (!ctx || !struct_base || len_index < 0 || len_index >= ctx->num_obj)
		return J2S_ERR_SCHEMA;
	lo = &ctx->objs[len_index];
	p = (uint8_t *)struct_base + lo->offset;

	switch (lo->type) {
	case J2S_TYPE_INT_8:
		if (len > (uint32_t)INT8_MAX)
			return J2S_ERR_RANGE;
		*(int8_t *)p = (int8_t)len;
		return J2S_OK;
	case J2S_TYPE_UINT_8:
		if (len > (uint32_t)UINT8_MAX)
			return J2S_ERR_RANGE;
		*(uint8_t *)p = (uint8_t)len;
		return J2S_OK;
	case J2S_TYPE_INT_16:
		if (len > (uint32_t)INT16_MAX)
			return J2S_ERR_RANGE;
		*(int16_t *)p = (int16_t)len;
		return J2S_OK;
	case J2S_TYPE_UINT_16:
		if (len > (uint32_t)UINT16_MAX)
			return J2S_ERR_RANGE;
		*(uint16_t *)p = (uint16_t)len;
		return J2S_OK;
	case J2S_TYPE_INT_32:
		if (len > (uint32_t)INT32_MAX)
			return J2S_ERR_RANGE;
		*(int32_t *)p = (int32_t)len;
		return J2S_OK;
	case J2S_TYPE_UINT_32:
		*(uint32_t *)p = len;
		return J2S_OK;
	case J2S_TYPE_INT_64:
		*(int64_t *)p = (int64_t)len;
		return J2S_OK;
	case J2S_TYPE_UINT_64:
		*(uint64_t *)p = (uint64_t)len;
		return J2S_OK;
	default:
		return J2S_ERR_SCHEMA;
	}
}

static bool obj_is_len_field(const j2s_ctx *ctx, int32_t obj_index)
{
	const j2s_runtime_t *rt = j2s_rt_get_const(ctx);

	if (rt && rt->obj_is_len_bits && obj_index >= 0 &&
	    obj_index < ctx->num_obj)
		return j2s_bitset_get(rt->obj_is_len_bits, obj_index);

	for (int i = 0; i < ctx->num_obj; i++) {
		if (ctx->objs[i].len_index == obj_index)
			return true;
	}
	return false;
}

/* =========================================================================
 * 3. Streaming Dump Engine (Struct / Template / Multi-Struct -> j2s_buf_t)
 * ========================================================================= */

typedef struct {
	const j2s_ctx *ctx;
	j2s_dump_opts_t opts;
	uint16_t max_depth;
	bool is_template;
	j2s_buf_t *buf;
} j2s_dump_state_t;

static j2s_err_t dump_struct_stream(j2s_dump_state_t *st, int struct_index,
				    const void *base, uint16_t depth,
				    uint32_t indent_lvl, bool append_enums);

static j2s_err_t dump_view_stream(j2s_dump_state_t *st, j2s_view_t v,
				  const void *base, uint16_t depth,
				  uint32_t indent_lvl)
{
	if (depth > st->max_depth)
		return J2S_ERR_DEPTH;

	/* 1. Simple string: char[N] or char * */
	if (J2S_IS_SIMPLE_STRING(&v)) {
		const char *s = "";
		size_t slen = 0;

		if (!st->is_template && base) {
			const uint8_t *p = (const uint8_t *)base + v.offset;
			if (v.flags & J2S_FLAG_POINTER) {
				s = *(const char *const *)p;
				if (!s)
					s = "";
				slen = strlen(s);
			} else {
				s = (const char *)p;
				slen = strnlen(s, v.num_elem);
			}
		}
		return j2s_buf_raw_append_escaped(st->buf, s, slen)
			       ? J2S_OK
			       : J2S_ERR_NOMEM;
	}

	/* 2. Fixed 1D/2D array or peeled dynamic array */
	if (J2S_IS_ARRAY(&v)) {
		j2s_view_t inner = view_peel_array(v);

		if (!j2s_buf_raw_putc(st->buf, '['))
			return J2S_ERR_NOMEM;

		for (uint32_t i = 0; i < v.num_elem; i++) {
			j2s_view_t elem_v = inner;
			j2s_err_t rc;

			if (i > 0) {
				if (st->opts.pretty) {
					if (!j2s_buf_raw_append(st->buf, ", ", 2u))
						return J2S_ERR_NOMEM;
				} else if (!j2s_buf_raw_putc(st->buf, ',')) {
					return J2S_ERR_NOMEM;
				}
			}
			elem_v.offset = v.offset + i * v.elem_size;
			rc = dump_view_stream(st, elem_v, base,
					      (uint16_t)(depth + 1u),
					      indent_lvl);
			if (rc != J2S_OK)
				return rc;
		}
		return j2s_buf_raw_putc(st->buf, ']') ? J2S_OK : J2S_ERR_NOMEM;
	}

	/* 3. Dynamic pointer array (POINTER, POINTER|DEP_POINTER, ARRAY_POINTER) */
	if (J2S_IS_POINTER(&v)) {
		int64_t raw_len;
		const void *target = NULL;
		j2s_view_t peeled;

		if (v.len_index < 0 || v.len_index >= st->ctx->num_obj)
			return J2S_ERR_SCHEMA;

		if (st->is_template) {
			raw_len = 1;
		} else {
			raw_len = read_len_member(st->ctx, v.len_index, base);
			if (raw_len < 0)
				raw_len = 0;
			if ((uint64_t)raw_len > UINT32_MAX)
				return J2S_ERR_RANGE;
		}
		if (raw_len == 0)
			return j2s_buf_raw_append(st->buf, "[]", 2u)
				       ? J2S_OK
				       : J2S_ERR_NOMEM;

		if (!st->is_template) {
			target = *(const void *const *)((const uint8_t *)base +
							v.offset);
			if (!target) {
				if (st->ctx->strict_mode)
					return J2S_ERR_PARAM;
				return j2s_buf_raw_append(st->buf, "[]", 2u)
					       ? J2S_OK
					       : J2S_ERR_NOMEM;
			}
		}

		peeled = view_peel_dynamic(v, (uint32_t)raw_len);
		return dump_view_stream(st, peeled, target,
					(uint16_t)(depth + 1u), indent_lvl);
	}

	/* 4. Nested struct member */
	if (v.type == J2S_TYPE_STRUCT) {
		const void *sub = (!st->is_template && base)
					  ? ((const uint8_t *)base + v.offset)
					  : NULL;
		return dump_struct_stream(st, v.struct_index, sub,
					  (uint16_t)(depth + 1u),
					  indent_lvl, false);
	}

	/* 5. Scalar or enum member */
	if (st->is_template) {
		if (v.type == J2S_TYPE_BOOL)
			return j2s_buf_raw_append(st->buf, "false", 5u)
				       ? J2S_OK
				       : J2S_ERR_NOMEM;
		if (obj_is_len_field(st->ctx, v.obj_index))
			return j2s_buf_raw_putc(st->buf, '1')
				       ? J2S_OK
				       : J2S_ERR_NOMEM;
		if (v.enum_index >= 0 && v.enum_index < st->ctx->num_enum) {
			const j2s_enum *en = &st->ctx->enums[v.enum_index];
			const char *ename = "INVALID";
			size_t elen = 7u;
			if (en->num_value > 0) {
				const j2s_runtime_t *rt =
					j2s_rt_get_const(st->ctx);
				ename = st->ctx->enum_values[en->value_index]
						.name;
				elen = (rt && rt->enum_val_lens)
					       ? rt->enum_val_lens[en->value_index]
					       : strlen(ename);
			}
			return j2s_buf_raw_append_escaped(st->buf, ename, elen)
				       ? J2S_OK
				       : J2S_ERR_NOMEM;
		}
		return j2s_buf_raw_putc(st->buf, '0') ? J2S_OK : J2S_ERR_NOMEM;
	}

	{
		const uint8_t *p = (const uint8_t *)base + v.offset;
		bool ok = false;

		if (v.enum_index >= 0) {
			int32_t eval = *(const int32_t *)p;
			size_t elen = 0;
			const char *ename = enum_val_to_name_len(
				st->ctx, v.enum_index, eval, &elen);
			ok = j2s_buf_raw_append_escaped(st->buf, ename, elen);
			return ok ? J2S_OK : J2S_ERR_NOMEM;
		}

		switch (v.type) {
		case J2S_TYPE_BOOL:
			ok = (*(const uint8_t *)p != 0u)
				     ? j2s_buf_raw_append(st->buf, "true", 4u)
				     : j2s_buf_raw_append(st->buf, "false", 5u);
			break;
		case J2S_TYPE_INT_8:
			ok = j2s_buf_raw_append_i64(st->buf, *(const int8_t *)p);
			break;
		case J2S_TYPE_UINT_8:
			ok = j2s_buf_raw_append_u64(st->buf, *(const uint8_t *)p);
			break;
		case J2S_TYPE_INT_16:
			ok = j2s_buf_raw_append_i64(st->buf, *(const int16_t *)p);
			break;
		case J2S_TYPE_UINT_16:
			ok = j2s_buf_raw_append_u64(st->buf, *(const uint16_t *)p);
			break;
		case J2S_TYPE_INT_32:
			ok = j2s_buf_raw_append_i64(st->buf, *(const int32_t *)p);
			break;
		case J2S_TYPE_UINT_32:
			ok = j2s_buf_raw_append_u64(st->buf, *(const uint32_t *)p);
			break;
		case J2S_TYPE_INT_64:
			ok = j2s_buf_raw_append_i64(st->buf, *(const int64_t *)p);
			break;
		case J2S_TYPE_UINT_64:
			ok = j2s_buf_raw_append_u64(st->buf, *(const uint64_t *)p);
			break;
		case J2S_TYPE_FLOAT:
			ok = j2s_buf_raw_append_f64(st->buf,
						    (double)*(const float *)p,
						    st->opts.float_mode, true);
			break;
		case J2S_TYPE_DOUBLE:
			ok = j2s_buf_raw_append_f64(st->buf, *(const double *)p,
						    st->opts.float_mode, false);
			break;
		default:
			return J2S_ERR_SCHEMA;
		}
		return ok ? J2S_OK : J2S_ERR_NOMEM;
	}
}

static bool dump_enums_object_stream(const j2s_ctx *ctx, bool pretty,
				     uint32_t indent_lvl, j2s_buf_t *buf)
{
	if (!j2s_buf_raw_putc(buf, '{'))
		return false;

	for (int i = 0; i < ctx->num_enum; i++) {
		const j2s_enum *en = &ctx->enums[i];
		if (i > 0 && !j2s_buf_raw_putc(buf, ','))
			return false;
		if (pretty &&
		    (!j2s_buf_raw_putc(buf, '\n') ||
		     !j2s_buf_raw_indent(buf, indent_lvl + 1u)))
			return false;
		if (!j2s_buf_raw_append_escaped(buf, en->name, strlen(en->name)))
			return false;
		if (pretty ? !j2s_buf_raw_append(buf, ":\t{", 3u)
			   : !j2s_buf_raw_append(buf, ":{", 2u))
			return false;

		for (int j = 0; j < en->num_value; j++) {
			const j2s_enum_value *ev =
				&ctx->enum_values[en->value_index + j];
			if (j > 0 && !j2s_buf_raw_putc(buf, ','))
				return false;
			if (pretty &&
			    (!j2s_buf_raw_putc(buf, '\n') ||
			     !j2s_buf_raw_indent(buf, indent_lvl + 2u)))
				return false;
			if (!j2s_buf_raw_append_escaped(buf, ev->name,
							strlen(ev->name)))
				return false;
			if (pretty ? !j2s_buf_raw_append(buf, ":\t", 2u)
				   : !j2s_buf_raw_putc(buf, ':'))
				return false;
			if (!j2s_buf_raw_append_i64(buf, ev->value))
				return false;
		}
		if (pretty && en->num_value > 0 &&
		    (!j2s_buf_raw_putc(buf, '\n') ||
		     !j2s_buf_raw_indent(buf, indent_lvl + 1u)))
			return false;
		if (!j2s_buf_raw_putc(buf, '}'))
			return false;
	}

	if (pretty && ctx->num_enum > 0 &&
	    (!j2s_buf_raw_putc(buf, '\n') ||
	     !j2s_buf_raw_indent(buf, indent_lvl)))
		return false;
	return j2s_buf_raw_putc(buf, '}');
}

static j2s_err_t emit_obj_key(j2s_buf_t *buf, bool pretty, uint32_t indent_lvl,
			      bool *first_io, const char *prefix,
			      const char *key, size_t key_len)
{
	if (!*first_io) {
		if (!j2s_buf_raw_putc(buf, ','))
			return J2S_ERR_NOMEM;
	}
	*first_io = false;

	if (pretty) {
		if (!j2s_buf_raw_putc(buf, '\n') ||
		    !j2s_buf_raw_indent(buf, indent_lvl))
			return J2S_ERR_NOMEM;
	}

	if (prefix) {
		char full_key[J2S_MAX_NAME + 4];
		size_t plen = strlen(prefix);
		if (plen + key_len >= sizeof(full_key))
			return J2S_ERR_RANGE;
		memcpy(full_key, prefix, plen);
		memcpy(full_key + plen, key, key_len);
		full_key[plen + key_len] = '\0';
		if (!j2s_buf_raw_append_escaped(buf, full_key, plen + key_len))
			return J2S_ERR_NOMEM;
	} else {
		if (!j2s_buf_raw_append_escaped(buf, key, key_len))
			return J2S_ERR_NOMEM;
	}

	return (pretty ? j2s_buf_raw_append(buf, ":\t", 2u)
		       : j2s_buf_raw_putc(buf, ':'))
		       ? J2S_OK
		       : J2S_ERR_NOMEM;
}

static j2s_err_t dump_struct_stream(j2s_dump_state_t *st, int struct_index,
				    const void *base, uint16_t depth,
				    uint32_t indent_lvl, bool append_enums)
{
	const j2s_ctx *ctx = st->ctx;
	const j2s_runtime_t *rt = j2s_rt_get_const(ctx);
	const j2s_struct *sobj;
	bool first = true;
	j2s_err_t rc;

	if (struct_index < 0 || struct_index >= ctx->num_struct)
		return J2S_ERR_PARSE;
	if (depth > st->max_depth)
		return J2S_ERR_DEPTH;

	sobj = &ctx->structs[struct_index];
	if (!j2s_buf_raw_putc(st->buf, '{'))
		return J2S_ERR_NOMEM;

	if (rt && rt->structs) {
		const j2s_struct_rt_t *srt = &rt->structs[struct_index];
		for (uint32_t i = 0; i < srt->field_count; i++) {
			const j2s_field_rt_t *f = &srt->fields[i];
			int cidx = f->obj_index;
			j2s_view_t v = view_from_obj(ctx, cidx);
			size_t name_len = f->name_len;

			if (st->opts.dump_desc && ctx->descs &&
			    cidx < ctx->num_desc && ctx->descs[cidx]) {
				const char *desc = ctx->descs[cidx];
				rc = emit_obj_key(st->buf, st->opts.pretty,
						  indent_lvl + 1u, &first, "@",
						  v.name, name_len);
				if (rc != J2S_OK)
					return rc;
				if (!j2s_buf_raw_append_escaped(st->buf, desc,
								strlen(desc)))
					return J2S_ERR_NOMEM;
			}

			rc = emit_obj_key(st->buf, st->opts.pretty,
					  indent_lvl + 1u, &first, NULL,
					  v.name, name_len);
			if (rc != J2S_OK)
				return rc;

			rc = dump_view_stream(st, v, base, depth,
					      indent_lvl + 1u);
			if (rc != J2S_OK)
				return rc;
		}
	} else {
		for (int cidx = sobj->child_index; cidx >= 0;
		     cidx = ctx->objs[cidx].next_index) {
			j2s_view_t v = view_from_obj(ctx, cidx);
			size_t name_len = strlen(v.name);

			if (st->opts.dump_desc && ctx->descs &&
			    cidx < ctx->num_desc && ctx->descs[cidx]) {
				const char *desc = ctx->descs[cidx];
				rc = emit_obj_key(st->buf, st->opts.pretty,
						  indent_lvl + 1u, &first, "@",
						  v.name, name_len);
				if (rc != J2S_OK)
					return rc;
				if (!j2s_buf_raw_append_escaped(st->buf, desc,
								strlen(desc)))
					return J2S_ERR_NOMEM;
			}

			rc = emit_obj_key(st->buf, st->opts.pretty,
					  indent_lvl + 1u, &first, NULL,
					  v.name, name_len);
			if (rc != J2S_OK)
				return rc;

			rc = dump_view_stream(st, v, base, depth,
					      indent_lvl + 1u);
			if (rc != J2S_OK)
				return rc;
		}
	}

	if (append_enums && st->opts.dump_enums && ctx->num_enum > 0) {
		rc = emit_obj_key(st->buf, st->opts.pretty, indent_lvl + 1u,
				  &first, NULL, "@enum", 5u);
		if (rc != J2S_OK)
			return rc;
		if (!dump_enums_object_stream(ctx, st->opts.pretty,
					      indent_lvl + 1u, st->buf))
			return J2S_ERR_NOMEM;
	}

	if (!first && st->opts.pretty) {
		if (!j2s_buf_raw_putc(st->buf, '\n') ||
		    !j2s_buf_raw_indent(st->buf, indent_lvl))
			return J2S_ERR_NOMEM;
	}
	return j2s_buf_raw_putc(st->buf, '}') ? J2S_OK : J2S_ERR_NOMEM;
}

#define J2S_DUMP_CAP_MAX (1024u * 1024u)

static size_t sat_add_cap(size_t a, size_t b)
{
	if (a >= J2S_DUMP_CAP_MAX || b >= J2S_DUMP_CAP_MAX - a)
		return J2S_DUMP_CAP_MAX;
	return a + b;
}

static size_t estimate_struct_bytes(const j2s_ctx *ctx, int sidx,
				    const void *base, uint16_t depth)
{
	const j2s_runtime_t *rt;
	size_t est = 8u;
	int steps = 0;

	if (!ctx || !ctx->structs || (ctx->num_obj > 0 && !ctx->objs) ||
	    sidx < 0 || sidx >= ctx->num_struct || depth > 4u)
		return 64u;
	rt = j2s_rt_get_const(ctx);
	if (!base) {
		size_t sz = (rt && rt->structs)
				    ? (size_t)rt->structs[sidx].unpadded_size
				    : (size_t)j2s_compute_struct_size_raw(ctx,
									  sidx);
		return (sz > J2S_DUMP_CAP_MAX / 3u) ? J2S_DUMP_CAP_MAX
						    : (sz * 3u);
	}

	for (int c = ctx->structs[sidx].child_index;
	     c >= 0 && c < ctx->num_obj && steps <= ctx->num_obj;
	     c = ctx->objs[c].next_index, steps++) {
		const j2s_obj *o = &ctx->objs[c];
		est = sat_add_cap(est, 16u);
		if (J2S_IS_SIMPLE_STRING(o)) {
			const uint8_t *p = (const uint8_t *)base + o->offset;
			if (o->flags == J2S_FLAG_POINTER) {
				const char *s = *(const char *const *)p;
				if (s)
					est = sat_add_cap(est,
							  strnlen(s, 4096u) + 4u);
			} else {
				est = sat_add_cap(est,
						  strnlen((const char *)p,
							  o->num_elem) + 4u);
			}
		} else if (J2S_IS_POINTER(o)) {
			const void *target =
				*(const void *const *)((const uint8_t *)base +
						       o->offset);
			int64_t raw_len = read_len_member(ctx, o->len_index,
							  base);
			if (target && raw_len > 0) {
				uint64_t n = (uint64_t)raw_len;
				size_t per_elem = 8u;
				if (o->type == J2S_TYPE_STRUCT &&
				    o->struct_index >= 0 &&
				    o->struct_index < ctx->num_struct) {
					size_t sub =
						(rt && rt->structs)
							? (size_t)rt->structs[o->struct_index]
								  .unpadded_size
							: (size_t)o->base_elem_size;
					per_elem = sub * 2u + 16u;
				} else if (o->type == J2S_TYPE_STRING) {
					per_elem = 20u;
				} else if (o->flags & J2S_FLAG_ARRAY_POINTER) {
					uint32_t cols =
						o->base_elem_size
							? (o->elem_size /
							   o->base_elem_size)
							: 1u;
					per_elem = (size_t)cols * 8u + 4u;
				}
				if (n > (uint64_t)(J2S_DUMP_CAP_MAX / per_elem))
					return J2S_DUMP_CAP_MAX;
				est = sat_add_cap(est, (size_t)n * per_elem);
			}
		} else if (J2S_IS_ARRAY(o)) {
			if (o->type == J2S_TYPE_STRUCT && depth < 4u) {
				uint32_t lim = o->num_elem < 32u ? o->num_elem
								 : 32u;
				size_t sub_est = 0u;
				for (uint32_t i = 0; i < lim; i++) {
					sub_est = sat_add_cap(
						sub_est,
						estimate_struct_bytes(
							ctx, o->struct_index,
							(const uint8_t *)base +
								o->offset +
								i * o->elem_size,
							(uint16_t)(depth + 1u)));
				}
				if (o->num_elem > lim && lim > 0u) {
					size_t avg = sub_est / lim;
					size_t rem = o->num_elem - lim;
					if (avg > 0u &&
					    rem > J2S_DUMP_CAP_MAX / avg)
						return J2S_DUMP_CAP_MAX;
					sub_est = sat_add_cap(sub_est,
							      rem * avg);
				}
				est = sat_add_cap(est, sub_est);
			} else {
				uint32_t cols =
					(o->flags & J2S_FLAG_DEP_ARRAY) &&
							o->base_elem_size
						? (o->elem_size /
						   o->base_elem_size)
						: 1u;
				uint64_t elems = (uint64_t)o->num_elem *
						 (uint64_t)cols;
				if (elems > (uint64_t)(J2S_DUMP_CAP_MAX / 8u))
					return J2S_DUMP_CAP_MAX;
				est = sat_add_cap(est, (size_t)elems * 8u);
			}
		} else if (o->type == J2S_TYPE_STRUCT && depth < 4u) {
			est = sat_add_cap(
				est,
				estimate_struct_bytes(
					ctx, o->struct_index,
					(const uint8_t *)base + o->offset,
					(uint16_t)(depth + 1u)));
		} else {
			est = sat_add_cap(est, 12u);
		}
		if (est >= J2S_DUMP_CAP_MAX)
			return J2S_DUMP_CAP_MAX;
	}
	return est;
}

static size_t estimate_dump_cap(const j2s_ctx *ctx, int sidx, const void *ptr)
{
	size_t sz = estimate_struct_bytes(ctx, sidx, ptr, 0u);

	if (sz < 512u)
		sz = 512u;
	if (sz > J2S_DUMP_CAP_MAX)
		sz = J2S_DUMP_CAP_MAX;
	return sz;
}

static j2s_dump_opts_t effective_dump_opts(const j2s_ctx *ctx,
					   const j2s_dump_opts_t *opts)
{
	j2s_dump_opts_t o;

	if (opts)
		return *opts;
	o.pretty = ctx->format_json;
	o.dump_desc = ctx->dump_desc;
	o.dump_enums = ctx->dump_enums;
	o.float_mode = (ctx->float_mode == J2S_FLOAT_SHORTEST)
			       ? J2S_FLOAT_SHORTEST
			       : J2S_FLOAT_LEGACY;
	return o;
}

j2s_err_t j2s_dump_to_buf(const j2s_ctx *ctx, const char *struct_name,
			  const void *struct_ptr, const j2s_dump_opts_t *opts,
			  j2s_buf_t *out_buf)
{
	j2s_dump_state_t st;
	int sidx;
	size_t saved_len;
	bool saved_failed;
	j2s_err_t rc;

	j2s_tls_clear_error();
	if (!ctx || !struct_ptr || !out_buf) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	if ((ctx->num_obj > 0 && !ctx->objs) || !ctx->structs) {
		j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
		return J2S_ERR_SCHEMA;
	}

	sidx = j2s_resolve_struct_index(ctx, struct_name);
	if (sidx < 0) {
		j2s_tls_set_error(J2S_ERR_PARSE, NULL);
		return J2S_ERR_PARSE;
	}

	if (out_buf->cap == 0 && !out_buf->failed)
		(void)j2s_buf_reserve(out_buf,
				      estimate_dump_cap(ctx, sidx, struct_ptr));

	st.ctx = ctx;
	st.opts = effective_dump_opts(ctx, opts);
	st.max_depth = ctx_max_depth(ctx);
	st.is_template = false;
	st.buf = out_buf;

	saved_len = out_buf->len;
	saved_failed = out_buf->failed;
	rc = dump_struct_stream(&st, sidx, struct_ptr, 1u, 0u, true);
	if (rc != J2S_OK) {
		out_buf->len = saved_len;
		out_buf->failed = saved_failed;
		if (out_buf->data)
			out_buf->data[saved_len] = '\0';
		j2s_tls_set_error(rc, NULL);
	} else if (out_buf->data) {
		out_buf->data[out_buf->len] = '\0';
	}
	return rc;
}

char *j2s_dump_ex(const j2s_ctx *ctx, const char *struct_name,
		  const void *struct_ptr, const j2s_dump_opts_t *opts,
		  size_t *out_len)
{
	j2s_buf_t buf;
	size_t init_cap = 0;
	j2s_err_t rc;

	if (out_len)
		*out_len = 0;
	if (ctx && ctx->structs && (ctx->num_obj == 0 || ctx->objs)) {
		int sidx = j2s_resolve_struct_index(ctx, struct_name);
		init_cap = estimate_dump_cap(ctx, sidx, struct_ptr);
	}
	j2s_buf_init_cap(&buf, init_cap);
	rc = j2s_dump_to_buf(ctx, struct_name, struct_ptr, opts, &buf);
	if (rc != J2S_OK) {
		j2s_buf_free(&buf);
		return NULL;
	}
	return j2s_buf_steal(&buf, out_len);
}

char *j2s_template_dump(const j2s_ctx *ctx, const char *struct_name,
			const j2s_dump_opts_t *opts, size_t *out_len)
{
	j2s_dump_state_t st;
	j2s_buf_t buf;
	int sidx;
	j2s_err_t rc;

	j2s_tls_clear_error();
	if (out_len)
		*out_len = 0;
	if (!ctx) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return NULL;
	}
	if ((ctx->num_obj > 0 && !ctx->objs) || !ctx->structs) {
		j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
		return NULL;
	}

	sidx = j2s_resolve_struct_index(ctx, struct_name);
	if (sidx < 0) {
		j2s_tls_set_error(J2S_ERR_PARSE, NULL);
		return NULL;
	}

	j2s_buf_init_cap(&buf, estimate_dump_cap(ctx, sidx, NULL));
	st.ctx = ctx;
	st.opts = effective_dump_opts(ctx, opts);
	st.max_depth = ctx_max_depth(ctx);
	st.is_template = true;
	st.buf = &buf;

	rc = dump_struct_stream(&st, sidx, NULL, 1u, 0u, true);
	if (rc != J2S_OK) {
		j2s_buf_free(&buf);
		j2s_tls_set_error(rc, NULL);
		return NULL;
	}
	if (buf.data)
		buf.data[buf.len] = '\0';
	return j2s_buf_steal(&buf, out_len);
}

/* =========================================================================
 * 4. Apply (Modify) & Query Engine
 * ========================================================================= */

typedef struct {
	const j2s_ctx *ctx;
	j2s_arena_t *arena;
	j2s_txn_t *txn; /* Non-NULL for apply; NULL for lock-free query */
	j2s_parse_err_t *err;
	uint16_t max_depth;
	bool strict;
	bool query;
} j2s_conv_state_t;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
static j2s_err_t conv_fail_node(j2s_conv_state_t *cs, const j2s_json_t *node,
				j2s_err_t code, const char *fmt, ...)
{
	if (cs && cs->err && cs->err->msg[0] == '\0') {
		va_list ap;
		cs->err->code = code;
		if (node) {
			cs->err->offset = node->offset;
			cs->err->line = node->line;
			cs->err->col = node->col;
		}
		va_start(ap, fmt);
		vsnprintf(cs->err->msg, sizeof(cs->err->msg), fmt, ap);
		va_end(ap);
	}
	return code;
}

/* Recursively collect existing pointers inside a subtree prior to replacement */
static j2s_err_t collect_existing_ptrs_view(const j2s_ctx *ctx, j2s_view_t v,
					    const void *base, uint16_t depth,
					    j2s_txn_t *txn)
{
	if (!base || depth > J2S_MAX_MAX_DEPTH)
		return J2S_OK;

	if (J2S_IS_SIMPLE_STRING(&v)) {
		if (v.flags == J2S_FLAG_POINTER) {
			void *p = *(void *const *)((const uint8_t *)base +
						   v.offset);
			if (p)
				return j2s_txn_retire_ptr(txn, p);
		}
		return J2S_OK;
	}

	if (J2S_IS_ARRAY(&v)) {
		j2s_view_t inner;
		if (v.type != J2S_TYPE_STRUCT && v.type != J2S_TYPE_STRING)
			return J2S_OK;
		inner = view_peel_array(v);
		for (uint32_t i = 0; i < v.num_elem; i++) {
			j2s_view_t ev = inner;
			j2s_err_t rc;
			ev.offset = v.offset + i * v.elem_size;
			rc = collect_existing_ptrs_view(ctx, ev, base,
							(uint16_t)(depth + 1u),
							txn);
			if (rc != J2S_OK)
				return rc;
		}
		return J2S_OK;
	}

	if (J2S_IS_POINTER(&v)) {
		void *p = *(void *const *)((const uint8_t *)base + v.offset);
		int64_t len = read_len_member(ctx, v.len_index, base);
		if (!p)
			return J2S_OK;
		if (len > 0 && (uint64_t)len > UINT32_MAX)
			return J2S_ERR_RANGE;
		if (len > 0 && (v.type == J2S_TYPE_STRUCT ||
				(v.flags & J2S_FLAG_DEP_POINTER))) {
			j2s_view_t peeled =
				view_peel_dynamic(v, (uint32_t)len);
			j2s_err_t rc = collect_existing_ptrs_view(
				ctx, peeled, p, (uint16_t)(depth + 1u), txn);
			if (rc != J2S_OK)
				return rc;
		}
		return j2s_txn_retire_ptr(txn, p);
	}

	if (v.type == J2S_TYPE_STRUCT && v.struct_index >= 0 &&
	    v.struct_index < ctx->num_struct) {
		const uint8_t *sub = (const uint8_t *)base + v.offset;
		const j2s_struct *st = &ctx->structs[v.struct_index];
		for (int c = st->child_index; c >= 0;
		     c = ctx->objs[c].next_index) {
			j2s_err_t rc = collect_existing_ptrs_view(
				ctx, view_from_obj(ctx, c), sub,
				(uint16_t)(depth + 1u), txn);
			if (rc != J2S_OK)
				return rc;
		}
	}
	return J2S_OK;
}

static j2s_err_t extract_json_i64(const j2s_json_t *node, bool strict,
				  int64_t *out_val)
{
	if (!node)
		return J2S_ERR_TYPE;
	if (node->type == J2S_JSON_NUM) {
		if (node->num_kind == J2S_NUM_I64) {
			*out_val = node->v.i64;
			return J2S_OK;
		}
		if (node->num_kind == J2S_NUM_U64) {
			if (node->v.u64 > (uint64_t)INT64_MAX)
				return J2S_ERR_RANGE;
			*out_val = (int64_t)node->v.u64;
			return J2S_OK;
		}
		{
			double d = node->v.f64;
			if (!isfinite(d) || d < -9223372036854775808.0 ||
			    d >= 9223372036854775808.0)
				return J2S_ERR_RANGE;
			if (strict)
				return J2S_ERR_TYPE;
			*out_val = (int64_t)d;
			return J2S_OK;
		}
	}
	if (!strict && node->type == J2S_JSON_BOOL) {
		*out_val = node->v.b ? 1 : 0;
		return J2S_OK;
	}
	return J2S_ERR_TYPE;
}

static j2s_err_t store_json_scalar(const j2s_ctx *ctx, j2s_view_t v,
				   const j2s_json_t *node, void *dst_elem,
				   bool strict)
{
	if (v.enum_index >= 0) {
		bool found = false;
		int32_t ev;
		if (node->type != J2S_JSON_STR) {
			if (strict)
				return J2S_ERR_TYPE;
			*(int32_t *)dst_elem =
				enum_name_to_val(ctx, v.enum_index, NULL, NULL);
			return J2S_OK;
		}
		ev = enum_name_to_val(ctx, v.enum_index, node->v.s.ptr, &found);
		if (!found && strict)
			return J2S_ERR_RANGE;
		*(int32_t *)dst_elem = ev;
		return J2S_OK;
	}

	if (v.type == J2S_TYPE_BOOL) {
		if (node->type == J2S_JSON_BOOL) {
			*(bool *)dst_elem = node->v.b;
			return J2S_OK;
		}
		if (strict)
			return J2S_ERR_TYPE;
		if (node->type == J2S_JSON_NUM) {
			bool bv;
			if (node->num_kind == J2S_NUM_I64)
				bv = (node->v.i64 != 0);
			else if (node->num_kind == J2S_NUM_U64)
				bv = (node->v.u64 != 0u);
			else
				bv = (!isnan(node->v.f64) &&
				      node->v.f64 != 0.0);
			*(bool *)dst_elem = bv;
			return J2S_OK;
		}
		*(bool *)dst_elem = false;
		return J2S_OK;
	}

	if (v.type == J2S_TYPE_FLOAT || v.type == J2S_TYPE_DOUBLE) {
		double d = 0.0;
		if (node->type == J2S_JSON_NUM) {
			if (node->num_kind == J2S_NUM_I64)
				d = (double)node->v.i64;
			else if (node->num_kind == J2S_NUM_U64)
				d = (double)node->v.u64;
			else
				d = node->v.f64;
		} else if (!strict && node->type == J2S_JSON_BOOL) {
			d = node->v.b ? 1.0 : 0.0;
		} else if (strict) {
			return J2S_ERR_TYPE;
		}
		if (!isfinite(d))
			return J2S_ERR_RANGE;
		if (v.type == J2S_TYPE_FLOAT) {
			if (fabs(d) > (double)FLT_MAX)
				return J2S_ERR_RANGE;
			*(float *)dst_elem = (float)d;
		} else {
			*(double *)dst_elem = d;
		}
		return J2S_OK;
	}

	if (v.type == J2S_TYPE_UINT_64) {
		uint64_t u = 0;
		if (node->type == J2S_JSON_NUM) {
			if (node->num_kind == J2S_NUM_U64) {
				u = node->v.u64;
			} else if (node->num_kind == J2S_NUM_I64) {
				if (node->v.i64 < 0 && strict)
					return J2S_ERR_RANGE;
				u = (uint64_t)node->v.i64;
			} else {
				double d = node->v.f64;
				if (!isfinite(d) || d < 0.0 ||
				    d >= 18446744073709551616.0)
					return J2S_ERR_RANGE;
				if (strict)
					return J2S_ERR_TYPE;
				u = (uint64_t)d;
			}
		} else if (!strict && node->type == J2S_JSON_BOOL) {
			u = node->v.b ? 1u : 0u;
		} else if (strict) {
			return J2S_ERR_TYPE;
		}
		*(uint64_t *)dst_elem = u;
		return J2S_OK;
	}

	{
		int64_t iv = 0;
		j2s_err_t erc = extract_json_i64(node, strict, &iv);
		if (erc == J2S_ERR_RANGE)
			return J2S_ERR_RANGE;
		if (erc != J2S_OK) {
			if (strict)
				return erc;
			iv = 0;
		}
		switch (v.type) {
		case J2S_TYPE_INT_8:
			if (strict && (iv < INT8_MIN || iv > INT8_MAX))
				return J2S_ERR_RANGE;
			*(int8_t *)dst_elem = (int8_t)iv;
			break;
		case J2S_TYPE_UINT_8:
			if (strict && (iv < 0 || iv > UINT8_MAX))
				return J2S_ERR_RANGE;
			*(uint8_t *)dst_elem = (uint8_t)iv;
			break;
		case J2S_TYPE_INT_16:
			if (strict && (iv < INT16_MIN || iv > INT16_MAX))
				return J2S_ERR_RANGE;
			*(int16_t *)dst_elem = (int16_t)iv;
			break;
		case J2S_TYPE_UINT_16:
			if (strict && (iv < 0 || iv > UINT16_MAX))
				return J2S_ERR_RANGE;
			*(uint16_t *)dst_elem = (uint16_t)iv;
			break;
		case J2S_TYPE_INT_32:
			if (strict && (iv < INT32_MIN || iv > INT32_MAX))
				return J2S_ERR_RANGE;
			*(int32_t *)dst_elem = (int32_t)iv;
			break;
		case J2S_TYPE_UINT_32:
			if (strict && (iv < 0 || iv > (int64_t)UINT32_MAX))
				return J2S_ERR_RANGE;
			*(uint32_t *)dst_elem = (uint32_t)iv;
			break;
		case J2S_TYPE_INT_64:
			*(int64_t *)dst_elem = iv;
			break;
		default:
			return J2S_ERR_SCHEMA;
		}
		return J2S_OK;
	}
}

/* Build a DOM subtree from a struct view (used by query & legacy DOM APIs) */
static j2s_json_t *dom_from_view(const j2s_ctx *ctx, j2s_arena_t *arena,
				 j2s_view_t v, const void *base,
				 bool is_template, uint16_t depth,
				 uint16_t max_depth);

static j2s_json_t *dom_from_struct(const j2s_ctx *ctx, j2s_arena_t *arena,
				   int struct_index, const void *base,
				   bool is_template, uint16_t depth,
				   uint16_t max_depth)
{
	const j2s_struct *sobj;
	j2s_json_t *root;

	if (!ctx || !arena || struct_index < 0 ||
	    struct_index >= ctx->num_struct || depth > max_depth)
		return NULL;
	sobj = &ctx->structs[struct_index];

	root = j2s_json_new_node(arena, J2S_JSON_OBJ);
	if (!root)
		return NULL;

	for (int cidx = sobj->child_index; cidx >= 0;
	     cidx = ctx->objs[cidx].next_index) {
		j2s_view_t v = view_from_obj(ctx, cidx);
		j2s_json_t *item = dom_from_view(ctx, arena, v, base,
						 is_template, depth, max_depth);
		if (!item)
			return NULL;

		if (ctx->dump_desc && ctx->descs && cidx < ctx->num_desc &&
		    ctx->descs[cidx]) {
			char dkey[J2S_MAX_NAME + 2];
			const char *desc = ctx->descs[cidx];
			j2s_json_t *dnode =
				j2s_json_new_str(arena, desc, strlen(desc));
			if (!dnode)
				return NULL;
			snprintf(dkey, sizeof(dkey), "@%s", v.name);
			if (!j2s_json_obj_add(arena, root, dkey, strlen(dkey),
					      dnode))
				return NULL;
		}
		if (!j2s_json_obj_add(arena, root, v.name, strlen(v.name),
				      item))
			return NULL;
	}
	return root;
}

static j2s_json_t *dom_from_view(const j2s_ctx *ctx, j2s_arena_t *arena,
				 j2s_view_t v, const void *base,
				 bool is_template, uint16_t depth,
				 uint16_t max_depth)
{
	if (depth > max_depth)
		return NULL;

	if (J2S_IS_SIMPLE_STRING(&v)) {
		const char *s = "";
		size_t slen = 0;
		if (!is_template && base) {
			const uint8_t *p = (const uint8_t *)base + v.offset;
			if (v.flags & J2S_FLAG_POINTER) {
				s = *(const char *const *)p;
				if (!s)
					s = "";
				slen = strlen(s);
			} else {
				s = (const char *)p;
				slen = strnlen(s, v.num_elem);
			}
		}
		return j2s_json_new_str(arena, s, slen);
	}

	if (J2S_IS_ARRAY(&v)) {
		j2s_view_t inner = view_peel_array(v);
		j2s_json_t *arr = j2s_json_new_node(arena, J2S_JSON_ARR);
		if (!arr)
			return NULL;
		for (uint32_t i = 0; i < v.num_elem; i++) {
			j2s_view_t ev = inner;
			j2s_json_t *item;
			ev.offset = v.offset + i * v.elem_size;
			item = dom_from_view(ctx, arena, ev, base, is_template,
					     (uint16_t)(depth + 1u), max_depth);
			if (!item || !j2s_json_arr_append(arr, item))
				return NULL;
		}
		return arr;
	}

	if (J2S_IS_POINTER(&v)) {
		int64_t len;
		const void *target = NULL;
		if (v.len_index < 0 || v.len_index >= ctx->num_obj)
			return NULL;
		len = is_template ? 1
				  : read_len_member(ctx, v.len_index, base);
		if (len <= 0)
			return j2s_json_new_node(arena, J2S_JSON_ARR);
		if ((uint64_t)len > UINT32_MAX)
			return NULL;
		if (!is_template) {
			target = *(const void *const *)((const uint8_t *)base +
							v.offset);
			if (!target)
				return j2s_json_new_node(arena, J2S_JSON_ARR);
		}
		return dom_from_view(ctx, arena,
				     view_peel_dynamic(v, (uint32_t)len),
				     target, is_template,
				     (uint16_t)(depth + 1u), max_depth);
	}

	if (v.type == J2S_TYPE_STRUCT) {
		const void *sub = (!is_template && base)
					  ? ((const uint8_t *)base + v.offset)
					  : NULL;
		return dom_from_struct(ctx, arena, v.struct_index, sub,
				       is_template, (uint16_t)(depth + 1u),
				       max_depth);
	}

	if (is_template) {
		if (v.type == J2S_TYPE_BOOL)
			return j2s_json_new_bool(arena, false);
		if (obj_is_len_field(ctx, v.obj_index))
			return j2s_json_new_i64(arena, 1);
		if (v.enum_index >= 0 && v.enum_index < ctx->num_enum) {
			const j2s_enum *en = &ctx->enums[v.enum_index];
			const char *ename =
				en->num_value > 0
					? ctx->enum_values[en->value_index].name
					: "INVALID";
			return j2s_json_new_str(arena, ename, strlen(ename));
		}
		return j2s_json_new_i64(arena, 0);
	}

	{
		const uint8_t *p = (const uint8_t *)base + v.offset;
		if (v.enum_index >= 0) {
			size_t elen = 0;
			const char *ename = enum_val_to_name_len(
				ctx, v.enum_index, *(const int32_t *)p, &elen);
			return j2s_json_new_str(arena, ename, elen);
		}
		switch (v.type) {
		case J2S_TYPE_BOOL:
			return j2s_json_new_bool(arena,
						 (*(const uint8_t *)p != 0u));
		case J2S_TYPE_INT_8:
			return j2s_json_new_i64(arena, *(const int8_t *)p);
		case J2S_TYPE_UINT_8:
			return j2s_json_new_u64(arena, *(const uint8_t *)p);
		case J2S_TYPE_INT_16:
			return j2s_json_new_i64(arena, *(const int16_t *)p);
		case J2S_TYPE_UINT_16:
			return j2s_json_new_u64(arena, *(const uint16_t *)p);
		case J2S_TYPE_INT_32:
			return j2s_json_new_i64(arena, *(const int32_t *)p);
		case J2S_TYPE_UINT_32:
			return j2s_json_new_u64(arena, *(const uint32_t *)p);
		case J2S_TYPE_INT_64:
			return j2s_json_new_i64(arena, *(const int64_t *)p);
		case J2S_TYPE_UINT_64:
			return j2s_json_new_u64(arena, *(const uint64_t *)p);
		case J2S_TYPE_FLOAT:
			return j2s_json_new_f64(arena,
						(double)*(const float *)p);
		case J2S_TYPE_DOUBLE:
			return j2s_json_new_f64(arena, *(const double *)p);
		default:
			return NULL;
		}
	}
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static j2s_json_t *find_index_node(j2s_arena_t *arena, j2s_json_t *parent,
				   const char *field_name)
{
	char idx_key[J2S_MAX_NAME + 12];
	size_t flen;

	if (!parent || parent->type != J2S_JSON_OBJ || !field_name)
		return NULL;
	if (!j2s_json_obj_has_at_key(parent))
		return NULL;
	flen = strlen(field_name);
	if (flen + 8u > sizeof(idx_key))
		return NULL;
	idx_key[0] = '@';
	memcpy(idx_key + 1u, field_name, flen);
	memcpy(idx_key + 1u + flen, "_index", 7u);
	return j2s_json_obj_get(arena, parent, idx_key);
}

static j2s_err_t conv_struct(j2s_conv_state_t *cs, j2s_json_t *obj,
			     int struct_index, void *base, uint16_t depth,
			     bool in_existing_dyn);

static j2s_err_t conv_view(j2s_conv_state_t *cs, j2s_json_t *json,
			   j2s_json_t *parent, const j2s_view_t *v, void *base,
			   uint16_t depth, bool in_existing_dyn);

/*
 * Handle @<name>_index partial array apply & query (preserving out-of-bounds
 * skip / empty-object query semantics in compat mode).
 */
static j2s_err_t conv_indexed_array(j2s_conv_state_t *cs, j2s_json_t *json,
				    j2s_json_t *index_json, j2s_json_t *parent,
				    const j2s_view_t *v, void *base,
				    uint16_t depth, bool in_existing_dyn)
{
	j2s_view_t inner;
	uint32_t idx_cnt;

	if (index_json->type != J2S_JSON_ARR)
		return cs->strict
			       ? conv_fail_node(cs, index_json, J2S_ERR_TYPE,
						"expected array for '@%s_index'",
						v->name)
			       : J2S_OK;

	idx_cnt = index_json->v.c.count;
	if (idx_cnt == 0)
		return J2S_OK;

	inner = view_peel_array(*v);

	if (cs->query) {
		j2s_json_t *new_arr =
			j2s_json_new_node(cs->arena, J2S_JSON_ARR);
		if (!new_arr)
			return J2S_ERR_NOMEM;
		if (!j2s_json_obj_replace(cs->arena, parent, v->name, new_arr))
			return J2S_ERR_NOMEM;

		for (uint32_t i = 0; i < idx_cnt; i++) {
			j2s_json_t *idx_item =
				j2s_json_arr_get(cs->arena, index_json, i);
			int64_t idx = -1;
			j2s_json_t *qitem = NULL;
			j2s_err_t erc =
				extract_json_i64(idx_item, cs->strict, &idx);

			if (erc == J2S_ERR_RANGE) {
				if (cs->strict)
					return conv_fail_node(
						cs, idx_item, J2S_ERR_RANGE,
						"index out of range for '%s'",
						v->name);
				idx = -1;
			} else if (erc != J2S_OK) {
				if (cs->strict)
					return conv_fail_node(
						cs, idx_item, erc,
						"invalid index type for '%s'",
						v->name);
				idx = -1;
			}
			if (idx < 0 || (uint64_t)idx >= v->num_elem) {
				WARN("index %" PRId64 " out of bounds [0, %u) "
				     "for '%s'\n",
				     idx, v->num_elem, v->name);
				if (cs->strict)
					return conv_fail_node(
						cs, idx_item, J2S_ERR_RANGE,
						"index out of bounds for '%s'",
						v->name);
				qitem = j2s_json_new_node(cs->arena,
							  J2S_JSON_OBJ);
			} else {
				j2s_json_t *tmpl_item =
					(json && json->type == J2S_JSON_ARR)
						? j2s_json_arr_get(cs->arena,
								   json, i)
						: NULL;
				j2s_view_t ev = inner;
				ev.offset =
					v->offset + (uint32_t)idx * v->elem_size;
				if (tmpl_item) {
					j2s_err_t rc = conv_view(
						cs, tmpl_item, parent, &ev, base,
						(uint16_t)(depth + 1u), false);
					if (rc != J2S_OK)
						return rc;
					qitem = tmpl_item;
				} else {
					qitem = dom_from_view(
						cs->ctx, cs->arena, ev, base,
						false, (uint16_t)(depth + 1u),
						cs->max_depth);
				}
			}
			if (!qitem || !j2s_json_arr_append(new_arr, qitem))
				return J2S_ERR_NOMEM;
		}
		return J2S_OK;
	}

	if (!json || json->type != J2S_JSON_ARR)
		return cs->strict
			       ? conv_fail_node(cs, json, J2S_ERR_TYPE,
						"expected array for '%s'",
						v->name)
			       : J2S_OK;

	for (uint32_t i = 0; i < idx_cnt; i++) {
		j2s_json_t *idx_item =
			j2s_json_arr_get(cs->arena, index_json, i);
		j2s_json_t *val_item;
		int64_t idx = -1;
		j2s_view_t ev = inner;
		j2s_err_t rc, erc;

		erc = extract_json_i64(idx_item, cs->strict, &idx);
		if (erc == J2S_ERR_RANGE)
			return conv_fail_node(cs, idx_item, J2S_ERR_RANGE,
					      "index out of range for '%s'",
					      v->name);
		if (erc != J2S_OK) {
			if (cs->strict)
				return conv_fail_node(
					cs, idx_item, erc,
					"invalid index type for '%s'", v->name);
			continue;
		}
		if (idx < 0 || (uint64_t)idx >= v->num_elem) {
			WARN("index %" PRId64 " out of bounds [0, %u) "
			     "for '%s'\n",
			     idx, v->num_elem, v->name);
			if (cs->strict)
				return conv_fail_node(
					cs, idx_item, J2S_ERR_RANGE,
					"index out of bounds for '%s'",
					v->name);
			continue;
		}

		val_item = j2s_json_arr_get(cs->arena, json, i);
		if (!val_item)
			break;

		ev.offset = v->offset + (uint32_t)idx * v->elem_size;
		if (in_existing_dyn && cs->txn) {
			rc = j2s_txn_record_undo(cs->txn,
						 (uint8_t *)base + ev.offset,
						 v->elem_size);
			if (rc != J2S_OK)
				return rc;
		}
		rc = conv_view(cs, val_item, parent, &ev, base,
			       (uint16_t)(depth + 1u), in_existing_dyn);
		if (rc != J2S_OK)
			return rc;
	}
	return J2S_OK;
}

static j2s_err_t conv_view(j2s_conv_state_t *cs, j2s_json_t *json,
			   j2s_json_t *parent, const j2s_view_t *v, void *base,
			   uint16_t depth, bool in_existing_dyn)
{
	if (depth > cs->max_depth)
		return conv_fail_node(cs, json, J2S_ERR_DEPTH,
				      "maximum nesting depth %u exceeded",
				      (unsigned)cs->max_depth);

	/* 1. Simple string: char[N] or char * */
	if (J2S_IS_SIMPLE_STRING(v)) {
		uint8_t *slot = (uint8_t *)base + v->offset;

		if (cs->query) {
			const char *s = "";
			size_t slen = 0;
			if (v->flags == J2S_FLAG_POINTER) {
				s = *(const char *const *)slot;
				if (!s)
					s = "";
				slen = strlen(s);
			} else {
				s = (const char *)slot;
				slen = strnlen(s, v->num_elem);
			}
			return j2s_json_set_str(cs->arena, json, s, slen)
				       ? J2S_OK
				       : J2S_ERR_NOMEM;
		}

		if (json->type == J2S_JSON_NULL &&
		    v->flags == J2S_FLAG_POINTER) {
			void **pslot = (void **)slot;
			if (*pslot) {
				j2s_err_t rc =
					j2s_txn_retire_ptr(cs->txn, *pslot);
				if (rc != J2S_OK)
					return rc;
			}
			if (in_existing_dyn) {
				j2s_err_t rc = j2s_txn_record_undo(
					cs->txn, pslot, sizeof(void *));
				if (rc != J2S_OK)
					return rc;
			}
			*pslot = NULL;
			return J2S_OK;
		}

		if (json->type != J2S_JSON_STR) {
			if (cs->strict)
				return conv_fail_node(
					cs, json, J2S_ERR_TYPE,
					"expected string for '%s'", v->name);
		}

		{
			const char *src = (json->type == J2S_JSON_STR &&
					   json->v.s.ptr)
						  ? json->v.s.ptr
						  : "";
			size_t slen = (json->type == J2S_JSON_STR)
					      ? json->v.s.len
					      : 0u;

			if (v->flags == J2S_FLAG_ARRAY) {
				size_t cap = v->num_elem;
				size_t copy_n;
				if (cap == 0)
					return J2S_OK;
				if (in_existing_dyn) {
					j2s_err_t rc = j2s_txn_record_undo(
						cs->txn, slot, cap);
					if (rc != J2S_OK)
						return rc;
				}
				copy_n = slen < (cap - 1u) ? slen : (cap - 1u);
				if (copy_n)
					memcpy(slot, src, copy_n);
				memset(slot + copy_n, 0, cap - copy_n);
				return J2S_OK;
			} else {
				void **pslot = (void **)slot;
				j2s_err_t rc = J2S_OK;
				char *nbuf = (char *)j2s_txn_alloc(
					cs->txn, slen + 1u, &rc);
				if (!nbuf)
					return rc;
				if (slen)
					memcpy(nbuf, src, slen);
				nbuf[slen] = '\0';

				if (*pslot) {
					rc = j2s_txn_retire_ptr(cs->txn,
								*pslot);
					if (rc != J2S_OK)
						return rc;
				}
				if (in_existing_dyn) {
					rc = j2s_txn_record_undo(cs->txn, pslot,
								 sizeof(void *));
					if (rc != J2S_OK)
						return rc;
				}
				*pslot = nbuf;
				return J2S_OK;
			}
		}
	}

	/* 2. Fixed 1D/2D array or peeled dynamic array */
	if (J2S_IS_ARRAY(v)) {
		j2s_json_t *index_json =
			find_index_node(cs->arena, parent, v->name);
		j2s_view_t inner;

		if (index_json && v->type != J2S_TYPE_STRING &&
		    v->flags != J2S_FLAG_ARRAY) {
			j2s_json_obj_detach(parent, index_json);
			index_json = NULL;
			WARN("ignoring index for dep types %s\n", v->name);
		}
		if (index_json)
			return conv_indexed_array(cs, json, index_json, parent,
						  v, base, depth,
						  in_existing_dyn);

		if (json->type != J2S_JSON_ARR)
			return cs->strict
				       ? conv_fail_node(
						 cs, json, J2S_ERR_TYPE,
						 "expected array for '%s'",
						 v->name)
				       : J2S_OK;

		inner = view_peel_array(*v);
		for (uint32_t i = 0; i < v->num_elem; i++) {
			j2s_json_t *item =
				j2s_json_arr_get(cs->arena, json, i);
			j2s_view_t ev = inner;
			j2s_err_t rc;

			if (!item)
				continue;
			ev.offset = v->offset + i * v->elem_size;
			rc = conv_view(cs, item, NULL, &ev, base,
				       (uint16_t)(depth + 1u),
				       in_existing_dyn);
			if (rc != J2S_OK)
				return rc;
		}
		return J2S_OK;
	}

	/* 3. Dynamic pointer array (atomic staging replacement) */
	if (J2S_IS_POINTER(v)) {
		const char *len_name;
		j2s_json_t *len_json, *index_json;
		int64_t old_len, new_len;

		if (v->len_index < 0 || v->len_index >= cs->ctx->num_obj)
			return J2S_ERR_SCHEMA;
		len_name = cs->ctx->objs[v->len_index].name;
		len_json = j2s_json_obj_get(cs->arena, parent, len_name);
		index_json = find_index_node(cs->arena, parent, v->name);

		if (!len_json && !cs->query && !index_json)
			WARN("missing len in json for dynamic array '%s'\n",
			     v->name);

		if (cs->query && !index_json) {
			j2s_json_t *new_len_node, *new_arr_node;
			if (len_json)
				j2s_json_obj_detach(parent, len_json);
			new_len_node = dom_from_view(
				cs->ctx, cs->arena,
				view_from_obj(cs->ctx, v->len_index), base,
				false, (uint16_t)(depth + 1u), cs->max_depth);
			if (!new_len_node ||
			    !j2s_json_obj_add(cs->arena, parent, len_name,
					      strlen(len_name), new_len_node))
				return J2S_ERR_NOMEM;

			j2s_json_obj_detach(parent, json);
			new_arr_node = dom_from_view(
				cs->ctx, cs->arena, *v, base, false,
				(uint16_t)(depth + 1u), cs->max_depth);
			if (!new_arr_node ||
			    !j2s_json_obj_add(cs->arena, parent, v->name,
					      strlen(v->name), new_arr_node))
				return J2S_ERR_NOMEM;
			return J2S_OK;
		}

		old_len = read_len_member(cs->ctx, v->len_index, base);
		if (old_len < 0)
			old_len = 0;
		if ((uint64_t)old_len > UINT32_MAX)
			return J2S_ERR_RANGE;

		if (index_json) {
			void *existing =
				*(void **)((uint8_t *)base + v->offset);
			j2s_view_t peeled;
			if (old_len == 0 || !existing)
				return cs->query
					       ? J2S_OK
					       : (cs->strict
							  ? conv_fail_node(
								    cs,
								    index_json,
								    J2S_ERR_RANGE,
								    "indexed update on empty array '%s'",
								    v->name)
							  : J2S_OK);
			peeled = view_peel_dynamic(*v, (uint32_t)old_len);
			return conv_view(cs, json, parent, &peeled, existing,
					 (uint16_t)(depth + 1u), true);
		}

		if (json->type != J2S_JSON_ARR)
			return cs->strict
				       ? conv_fail_node(
						 cs, json, J2S_ERR_TYPE,
						 "expected array for '%s'",
						 v->name)
				       : J2S_OK;

		if (len_json) {
			j2s_err_t erc =
				extract_json_i64(len_json, cs->strict, &new_len);
			if (erc == J2S_ERR_RANGE)
				return conv_fail_node(
					cs, len_json, J2S_ERR_RANGE,
					"length out of range for '%s'",
					v->name);
			if (erc != J2S_OK) {
				if (cs->strict)
					return conv_fail_node(
						cs, len_json, erc,
						"invalid length type for '%s'",
						v->name);
				new_len = (int64_t)json->v.c.count;
			}
			if (cs->strict &&
			    (new_len < 0 ||
			     (uint64_t)new_len != (uint64_t)json->v.c.count))
				return conv_fail_node(
					cs, len_json, J2S_ERR_RANGE,
					"length mismatch for '%s'", v->name);
		} else {
			new_len = (int64_t)json->v.c.count;
		}

		if (new_len < 0 || (uint64_t)new_len > J2S_MAX_JSON_NODES ||
		    (uint64_t)new_len > UINT32_MAX ||
		    !len_fits_member(cs->ctx, v->len_index, (uint32_t)new_len))
			return conv_fail_node(cs, len_json ? len_json : json,
					      J2S_ERR_RANGE,
					      "array length out of range for '%s'",
					      v->name);
		if ((uint64_t)new_len > SIZE_MAX / v->elem_size)
			return J2S_ERR_NOMEM;

		{
			void **pslot = (void **)((uint8_t *)base + v->offset);
			void *new_blk = NULL;
			j2s_err_t rc = J2S_OK;

			if (new_len > 0) {
				j2s_view_t peeled;
				new_blk = j2s_txn_alloc(
					cs->txn,
					(size_t)new_len * (size_t)v->elem_size,
					&rc);
				if (!new_blk)
					return rc;
				peeled = view_peel_dynamic(*v, (uint32_t)new_len);
				rc = conv_view(cs, json, parent, &peeled,
					       new_blk, (uint16_t)(depth + 1u),
					       false);
				if (rc != J2S_OK)
					return rc;
			}

			rc = collect_existing_ptrs_view(cs->ctx, *v, base,
							depth, cs->txn);
			if (rc != J2S_OK)
				return rc;

			if (in_existing_dyn) {
				rc = j2s_txn_record_undo(cs->txn, pslot,
							 sizeof(void *));
				if (rc != J2S_OK)
					return rc;
				rc = j2s_txn_record_undo(
					cs->txn,
					(uint8_t *)base +
						cs->ctx->objs[v->len_index]
							.offset,
					cs->ctx->objs[v->len_index].elem_size);
				if (rc != J2S_OK)
					return rc;
			}

			rc = write_len_member(cs->ctx, v->len_index, base,
					      (uint32_t)new_len);
			if (rc != J2S_OK)
				return rc;
			*pslot = new_blk;
			return J2S_OK;
		}
	}

	/* 4. Nested struct member */
	if (v->type == J2S_TYPE_STRUCT) {
		return conv_struct(cs, json, v->struct_index,
				   (uint8_t *)base + v->offset,
				   (uint16_t)(depth + 1u), in_existing_dyn);
	}

	/* 5. Scalar or enum member */
	{
		uint8_t *p = (uint8_t *)base + v->offset;

		if (cs->query) {
			if (v->enum_index >= 0) {
				size_t elen = 0;
				const char *ename = enum_val_to_name_len(
					cs->ctx, v->enum_index,
					*(const int32_t *)p, &elen);
				return j2s_json_set_str(cs->arena, json, ename,
							elen)
					       ? J2S_OK
					       : J2S_ERR_NOMEM;
			}
			switch (v->type) {
			case J2S_TYPE_BOOL:
				j2s_json_set_bool(json,
						  (*(const uint8_t *)p != 0u));
				return J2S_OK;
			case J2S_TYPE_INT_8:
				j2s_json_set_i64(json, *(const int8_t *)p);
				return J2S_OK;
			case J2S_TYPE_UINT_8:
				j2s_json_set_u64(json, *(const uint8_t *)p);
				return J2S_OK;
			case J2S_TYPE_INT_16:
				j2s_json_set_i64(json, *(const int16_t *)p);
				return J2S_OK;
			case J2S_TYPE_UINT_16:
				j2s_json_set_u64(json, *(const uint16_t *)p);
				return J2S_OK;
			case J2S_TYPE_INT_32:
				j2s_json_set_i64(json, *(const int32_t *)p);
				return J2S_OK;
			case J2S_TYPE_UINT_32:
				j2s_json_set_u64(json, *(const uint32_t *)p);
				return J2S_OK;
			case J2S_TYPE_INT_64:
				j2s_json_set_i64(json, *(const int64_t *)p);
				return J2S_OK;
			case J2S_TYPE_UINT_64:
				j2s_json_set_u64(json, *(const uint64_t *)p);
				return J2S_OK;
			case J2S_TYPE_FLOAT:
				j2s_json_set_f64(json,
						 (double)*(const float *)p);
				return J2S_OK;
			case J2S_TYPE_DOUBLE:
				j2s_json_set_f64(json, *(const double *)p);
				return J2S_OK;
			default:
				return J2S_ERR_SCHEMA;
			}
		}

		if (in_existing_dyn && cs->txn) {
			j2s_err_t rc =
				j2s_txn_record_undo(cs->txn, p, v->elem_size);
			if (rc != J2S_OK)
				return rc;
		}
		{
			j2s_err_t rc =
				store_json_scalar(cs->ctx, *v, json, p,
						  cs->strict);
			if (rc == J2S_ERR_TYPE)
				return conv_fail_node(cs, json, rc,
						      "type mismatch for '%s'",
						      v->name);
			if (rc == J2S_ERR_RANGE)
				return conv_fail_node(
					cs, json, rc,
					"value out of range for '%s'", v->name);
			return rc;
		}
	}
}

static const j2s_field_rt_t *lookup_struct_field(const j2s_ctx *ctx,
						 const j2s_struct_rt_t *srt,
						 const char *key,
						 uint32_t key_len,
						 uint32_t key_hash)
{
	uint32_t mask, idx;

	if (!srt)
		return NULL;
	if (!srt->hash_slots || srt->hash_cap == 0) {
		for (uint32_t i = 0; i < srt->field_count; i++) {
			const j2s_field_rt_t *f = &srt->fields[i];
			if (f->name_hash == key_hash && f->name_len == key_len &&
			    memcmp(ctx->objs[f->obj_index].name, key,
				   key_len) == 0)
				return f;
		}
		return NULL;
	}
	mask = srt->hash_cap - 1u;
	idx = key_hash & mask;

	for (;;) {
		const j2s_name_slot_t *s = &srt->hash_slots[idx];
		if (s->index < 0)
			return NULL;
		if (s->hash == key_hash) {
			const j2s_field_rt_t *f = &srt->fields[s->index];
			if (f->name_len == key_len &&
			    memcmp(ctx->objs[f->obj_index].name, key,
				   key_len) == 0)
				return f;
		}
		idx = (idx + 1u) & mask;
	}
}

static int find_array_for_len_in_struct(const j2s_ctx *ctx, int struct_index,
					int len_obj_index)
{
	const j2s_struct *sobj = &ctx->structs[struct_index];

	for (int c = sobj->child_index; c >= 0; c = ctx->objs[c].next_index) {
		if (ctx->objs[c].len_index == len_obj_index)
			return c;
	}
	return -1;
}

static j2s_err_t conv_struct(j2s_conv_state_t *cs, j2s_json_t *obj,
			     int struct_index, void *base, uint16_t depth,
			     bool in_existing_dyn)
{
	const j2s_runtime_t *rt;

	if (struct_index < 0 || struct_index >= cs->ctx->num_struct)
		return J2S_ERR_PARSE;
	if (depth > cs->max_depth)
		return conv_fail_node(cs, obj, J2S_ERR_DEPTH,
				      "maximum nesting depth %u exceeded",
				      (unsigned)cs->max_depth);
	if (!obj || obj->type != J2S_JSON_OBJ)
		return cs->strict
			       ? conv_fail_node(cs, obj, J2S_ERR_TYPE,
						"expected object for struct '%s'",
						cs->ctx->structs[struct_index]
							.name)
			       : J2S_OK;

	rt = j2s_rt_get_const(cs->ctx);

	/*
	 * Single-pass O(M) apply when runtime field list is available:
	 * iterate incoming JSON members once, resolve last-occurrence
	 * duplicate keys deterministically, and probe struct field table in
	 * O(1) (or linear scan for <= 8 fields) with collision verification.
	 */
	if (!cs->query && rt && rt->structs) {
		const j2s_struct_rt_t *srt = &rt->structs[struct_index];
		for (j2s_json_t *ch = obj->v.c.head; ch; ch = ch->next) {
			const j2s_field_rt_t *f;
			j2s_json_t *latest;
			j2s_view_t fv;
			j2s_err_t rc;

			if (!ch->key || ch->key[0] == '@')
				continue;

			/* Enforce RFC 8259 last-key-wins on duplicate keys */
			latest = j2s_json_obj_get_hashed(cs->arena, obj,
							 ch->key, ch->key_len,
							 ch->key_hash);
			if (latest && latest != ch)
				continue;

			f = lookup_struct_field(cs->ctx, srt, ch->key,
						ch->key_len, ch->key_hash);
			if (!f)
				continue;

			/*
			 * Dynamic-array <arr>_len is owned exclusively by <arr>:
			 * skip when <arr> is present in the same JSON object,
			 * and reject orphan <arr>_len unconditionally to prevent
			 * pointer/length desynchronization.
			 */
			if (f->len_for_obj_index >= 0) {
				const char *aname =
					cs->ctx->objs[f->len_for_obj_index].name;
				if (j2s_json_obj_get(cs->arena, obj, aname))
					continue;
				return conv_fail_node(
					cs, ch, J2S_ERR_RANGE,
					"orphan length field '%s' without '%s'",
					ch->key, aname);
			}

			fv = view_from_obj(cs->ctx, f->obj_index);
			rc = conv_view(cs, ch, obj, &fv, base, depth,
				       in_existing_dyn);
			if (rc != J2S_OK)
				return rc;
		}
		return J2S_OK;
	}

	/*
	 * Query path (and unindexed fallback): iterate struct fields using
	 * O(1) hashed JSON object lookup so query output preserves exact legacy
	 * field ordering while achieving O(F + M) time complexity.
	 */
	if (rt && rt->structs) {
		const j2s_struct_rt_t *srt = &rt->structs[struct_index];
		for (uint32_t i = 0; i < srt->field_count; i++) {
			const j2s_field_rt_t *f = &srt->fields[i];
			const char *fname = cs->ctx->objs[f->obj_index].name;
			j2s_json_t *item = j2s_json_obj_get_hashed(
				cs->arena, obj, fname, f->name_len,
				f->name_hash);
			j2s_view_t fv;
			j2s_err_t rc;

			if (!item)
				continue;
			if (!cs->query && f->len_for_obj_index >= 0) {
				const char *aname =
					cs->ctx->objs[f->len_for_obj_index].name;
				if (j2s_json_obj_get(cs->arena, obj, aname))
					continue;
				return conv_fail_node(
					cs, item, J2S_ERR_RANGE,
					"orphan length field '%s' without '%s'",
					fname, aname);
			}
			fv = view_from_obj(cs->ctx, f->obj_index);
			rc = conv_view(cs, item, obj, &fv, base, depth,
				       in_existing_dyn);
			if (rc != J2S_OK)
				return rc;
		}
		return J2S_OK;
	}

	{
		const j2s_struct *sobj = &cs->ctx->structs[struct_index];
		for (int cidx = sobj->child_index; cidx >= 0;
		     cidx = cs->ctx->objs[cidx].next_index) {
			j2s_view_t v = view_from_obj(cs->ctx, cidx);
			j2s_json_t *item =
				j2s_json_obj_get(cs->arena, obj, v.name);
			j2s_err_t rc;

			if (!item)
				continue;
			if (!cs->query) {
				int arr_idx = find_array_for_len_in_struct(
					cs->ctx, struct_index, cidx);
				if (arr_idx >= 0) {
					const char *aname =
						cs->ctx->objs[arr_idx].name;
					if (j2s_json_obj_get(cs->arena, obj,
							     aname))
						continue;
					return conv_fail_node(
						cs, item, J2S_ERR_RANGE,
						"orphan length field '%s' without '%s'",
						v.name, aname);
				}
			}
			rc = conv_view(cs, item, obj, &v, base, depth,
				       in_existing_dyn);
			if (rc != J2S_OK)
				return rc;
		}
	}
	return J2S_OK;
}

/* =========================================================================
 * 4b. DOM-Bypassing Streaming RFC 8259 Apply Parser
 *
 * Parses JSON directly into target struct memory using j2s_txn_t for 100%
 * atomic rollback on any late syntax/type/range/OOM error. Falls back to the
 * DOM path seamlessly for inputs containing `"@` (sparse @<name>_index arrays),
 * escaped `\u0040` object keys, duplicate known struct keys, or reversed
 * `<arr>` before smaller `<arr>_len` with child pointers.
 * ========================================================================= */

#define J2S_SP_FALLBACK_DOM ((j2s_err_t)1)
#define J2S_SP_PREALLOC_MAX_BYTES 16384u

typedef struct {
	const char *src;
	size_t len;
	size_t pos;
	uint32_t line;
	uint32_t col;
	uint16_t max_depth;
	uint32_t node_count;
	const j2s_ctx *ctx;
	const j2s_runtime_t *rt;
	j2s_txn_t *txn;
	bool strict;
	j2s_parse_err_t *err;
} j2s_stream_t;

typedef struct {
	uint8_t type;
	uint8_t num_kind;
	union {
		bool b;
		int64_t i64;
		uint64_t u64;
		double f64;
	} v;
} sp_val_t;

typedef struct {
	const char *ptr;
	size_t len;
	char *heap;
} sp_str_t;

static inline bool sp_has_quoted_at(const char *s, size_t len)
{
	const char *p = s;
	const char *end = s + len;

	while (p < end) {
		const char *hit = (const char *)memchr(p, '@', (size_t)(end - p));
		if (!hit)
			return false;
		if (hit > s && hit[-1] == '"')
			return true;
		p = hit + 1;
	}
	return false;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 6, 7)))
#endif
static j2s_err_t sp_fail_at(j2s_stream_t *p, j2s_err_t code, size_t offset,
			    uint32_t line, uint32_t col, const char *fmt, ...)
{
	if (p->err) {
		va_list ap;
		p->err->code = code;
		p->err->offset = offset;
		p->err->line = line;
		p->err->col = col;
		va_start(ap, fmt);
		vsnprintf(p->err->msg, sizeof(p->err->msg), fmt, ap);
		va_end(ap);
	}
	return code;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static j2s_err_t sp_fail(j2s_stream_t *p, j2s_err_t code, const char *fmt, ...)
{
	if (p->err) {
		va_list ap;
		p->err->code = code;
		p->err->offset = p->pos;
		p->err->line = p->line;
		p->err->col = p->col;
		va_start(ap, fmt);
		vsnprintf(p->err->msg, sizeof(p->err->msg), fmt, ap);
		va_end(ap);
	}
	return code;
}

static inline void sp_skip_ws(j2s_stream_t *p)
{
	while (p->pos < p->len) {
		uint8_t c = (uint8_t)p->src[p->pos];
		if (c > (uint8_t)' ')
			break;
		if (c == ' ' || c == '\t' || c == '\r') {
			p->pos++;
			p->col++;
		} else if (c == '\n') {
			p->pos++;
			p->line++;
			p->col = 1u;
		} else {
			break;
		}
	}
}

static inline j2s_err_t sp_count_node(j2s_stream_t *p)
{
	if (p->node_count >= J2S_MAX_JSON_NODES)
		return sp_fail(p, J2S_ERR_NOMEM,
			       "JSON node count exceeds limit");
	p->node_count++;
	return J2S_OK;
}

static j2s_err_t sp_scan_string(j2s_stream_t *p, size_t *out_start,
				size_t *out_end, bool *out_has_esc)
{
	size_t start, scan;
	bool has_esc = false;

	p->pos++;
	p->col++;
	start = p->pos;
	scan = start;

	while (scan < p->len) {
		uint8_t c = (uint8_t)p->src[scan];
		if (c == '"')
			break;
		if (c < 0x20u) {
			p->col += (uint32_t)(scan - start);
			p->pos = scan;
			return sp_fail(p, J2S_ERR_PARSE,
				       "unescaped control character 0x%02x",
				       (unsigned)c);
		}
		if (c >= 0x80u) {
			size_t seq = j2s_utf8_validate_seq(
				(const uint8_t *)(p->src + scan),
				p->len - scan);
			if (seq == 0u) {
				p->col += (uint32_t)(scan - start);
				p->pos = scan;
				return sp_fail(p, J2S_ERR_PARSE,
					       "invalid UTF-8 byte sequence");
			}
			scan += seq;
			continue;
		}
		if (c == '\\') {
			has_esc = true;
			scan++;
			if (scan >= p->len) {
				p->col += (uint32_t)(scan - start);
				p->pos = scan;
				return sp_fail(p, J2S_ERR_PARSE,
					       "unterminated escape");
			}
		}
		scan++;
	}

	if (scan >= p->len) {
		p->col += (uint32_t)(scan - start);
		p->pos = scan;
		return sp_fail(p, J2S_ERR_PARSE, "unterminated string");
	}

	*out_start = start;
	*out_end = scan;
	*out_has_esc = has_esc;
	return J2S_OK;
}

static j2s_err_t sp_unescape_into(j2s_stream_t *p, size_t start, size_t end,
				  char *dst, size_t *out_len)
{
	size_t w = 0;

	for (size_t i = start; i < end; ) {
		char c = p->src[i];
		if (c != '\\') {
			dst[w++] = c;
			i++;
			continue;
		}
		i++;
		{
			char esc = p->src[i++];
			switch (esc) {
			case '"':  dst[w++] = '"';  break;
			case '\\': dst[w++] = '\\'; break;
			case '/':  dst[w++] = '/';  break;
			case 'b':  dst[w++] = '\b'; break;
			case 'f':  dst[w++] = '\f'; break;
			case 'n':  dst[w++] = '\n'; break;
			case 'r':  dst[w++] = '\r'; break;
			case 't':  dst[w++] = '\t'; break;
			case 'u': {
				uint32_t u1, cp;
				if (end - i < 4u ||
				    !j2s_parse_hex4(p->src + i, &u1)) {
					p->col += (uint32_t)(i - 2u - start);
					p->pos = i - 2u;
					return sp_fail(p, J2S_ERR_PARSE,
						       "invalid \\uXXXX escape");
				}
				i += 4u;
				if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
					p->col += (uint32_t)(i - 6u - start);
					p->pos = i - 6u;
					return sp_fail(
						p, J2S_ERR_PARSE,
						"lone UTF-16 low surrogate");
				}
				if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
					uint32_t u2;
					if (end - i < 6u ||
					    p->src[i] != '\\' ||
					    p->src[i + 1u] != 'u' ||
					    !j2s_parse_hex4(p->src + i + 2u,
							    &u2) ||
					    u2 < 0xDC00u || u2 > 0xDFFFu) {
						p->col += (uint32_t)(i - 6u -
								     start);
						p->pos = i - 6u;
						return sp_fail(
							p, J2S_ERR_PARSE,
							"unpaired UTF-16 high surrogate");
					}
					i += 6u;
					cp = 0x10000u +
					     (((u1 - 0xD800u) << 10) |
					      (u2 - 0xDC00u));
				} else {
					cp = u1;
				}
				w += j2s_encode_utf8(cp, dst + w);
				break;
			}
			default:
				p->col += (uint32_t)(i - 2u - start);
				p->pos = i - 2u;
				return sp_fail(p, J2S_ERR_PARSE,
					       "invalid escape '\\%c'", esc);
			}
		}
	}
	dst[w] = '\0';
	*out_len = w;
	return J2S_OK;
}

static j2s_err_t sp_parse_string(j2s_stream_t *p, char *stack_buf,
				 size_t stack_cap, sp_str_t *out)
{
	size_t start = 0, end = 0, raw_len, w = 0;
	bool has_esc = false;
	j2s_err_t rc;

	out->ptr = NULL;
	out->len = 0;
	out->heap = NULL;

	rc = sp_scan_string(p, &start, &end, &has_esc);
	if (rc != J2S_OK)
		return rc;
	raw_len = end - start;

	if (!has_esc) {
		out->ptr = p->src + start;
		out->len = raw_len;
		p->pos = end + 1u;
		p->col += (uint32_t)(raw_len + 1u);
		return J2S_OK;
	}

	if (raw_len < stack_cap) {
		rc = sp_unescape_into(p, start, end, stack_buf, &w);
		if (rc != J2S_OK)
			return rc;
		out->ptr = stack_buf;
		out->len = w;
	} else {
		char *heap = (char *)malloc(raw_len + 1u);
		if (!heap)
			return sp_fail(p, J2S_ERR_NOMEM, "out of memory");
		rc = sp_unescape_into(p, start, end, heap, &w);
		if (rc != J2S_OK) {
			free(heap);
			return rc;
		}
		out->ptr = heap;
		out->len = w;
		out->heap = heap;
	}

	p->pos = end + 1u;
	p->col += (uint32_t)(raw_len + 1u);
	return J2S_OK;
}

static j2s_err_t sp_skip_string(j2s_stream_t *p)
{
	size_t start = 0, end = 0;
	bool has_esc = false;
	j2s_err_t rc;

	rc = sp_scan_string(p, &start, &end, &has_esc);
	if (rc != J2S_OK)
		return rc;

	if (has_esc) {
		for (size_t i = start; i < end; ) {
			if (p->src[i] != '\\') {
				i++;
				continue;
			}
			i++;
			{
				char esc = p->src[i++];
				switch (esc) {
				case '"': case '\\': case '/': case 'b':
				case 'f': case 'n':  case 'r': case 't':
					break;
				case 'u': {
					uint32_t u1;
					if (end - i < 4u ||
					    !j2s_parse_hex4(p->src + i, &u1)) {
						p->col += (uint32_t)(i - 2u -
								     start);
						p->pos = i - 2u;
						return sp_fail(
							p, J2S_ERR_PARSE,
							"invalid \\uXXXX escape");
					}
					i += 4u;
					if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
						p->col += (uint32_t)(i - 6u -
								     start);
						p->pos = i - 6u;
						return sp_fail(
							p, J2S_ERR_PARSE,
							"lone UTF-16 low surrogate");
					}
					if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
						uint32_t u2;
						if (end - i < 6u ||
						    p->src[i] != '\\' ||
						    p->src[i + 1u] != 'u' ||
						    !j2s_parse_hex4(
							    p->src + i + 2u,
							    &u2) ||
						    u2 < 0xDC00u ||
						    u2 > 0xDFFFu) {
							p->col += (uint32_t)(
								i - 6u - start);
							p->pos = i - 6u;
							return sp_fail(
								p,
								J2S_ERR_PARSE,
								"unpaired UTF-16 high surrogate");
						}
						i += 6u;
					}
					break;
				}
				default:
					p->col += (uint32_t)(i - 2u - start);
					p->pos = i - 2u;
					return sp_fail(p, J2S_ERR_PARSE,
						       "invalid escape '\\%c'",
						       esc);
				}
			}
		}
	}

	p->pos = end + 1u;
	p->col += (uint32_t)((end - start) + 1u);
	return J2S_OK;
}

static j2s_err_t sp_parse_number(j2s_stream_t *p, sp_val_t *out)
{
	size_t start = p->pos;
	size_t i = start;
	bool neg = false;
	bool is_float = false;
	j2s_err_t rc;

	if (i < p->len && p->src[i] == '-') {
		neg = true;
		i++;
	}
	if (i >= p->len || p->src[i] < '0' || p->src[i] > '9')
		return sp_fail(p, J2S_ERR_PARSE, "invalid number");

	if (p->src[i] == '0') {
		i++;
		if (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			return sp_fail(p, J2S_ERR_PARSE,
				       "leading zero in number");
	} else {
		while (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			i++;
	}

	if (i < p->len && p->src[i] == '.') {
		is_float = true;
		i++;
		if (i >= p->len || p->src[i] < '0' || p->src[i] > '9')
			return sp_fail(p, J2S_ERR_PARSE,
				       "missing fraction digits");
		while (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			i++;
	}

	if (i < p->len && (p->src[i] == 'e' || p->src[i] == 'E')) {
		is_float = true;
		i++;
		if (i < p->len && (p->src[i] == '+' || p->src[i] == '-'))
			i++;
		if (i >= p->len || p->src[i] < '0' || p->src[i] > '9')
			return sp_fail(p, J2S_ERR_PARSE,
				       "missing exponent digits");
		while (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			i++;
	}

	rc = sp_count_node(p);
	if (rc != J2S_OK)
		return rc;

	out->type = J2S_JSON_NUM;
	if (!is_float) {
		size_t dpos = neg ? start + 1u : start;
		uint64_t acc = 0;
		bool ovf = false;

		for (; dpos < i; dpos++) {
			uint64_t d = (uint64_t)(p->src[dpos] - '0');
			if (acc > (UINT64_MAX - d) / 10u) {
				ovf = true;
				break;
			}
			acc = acc * 10u + d;
		}
		if (!ovf) {
			if (neg) {
				uint64_t lim = (uint64_t)INT64_MAX + 1u;
				if (acc < lim) {
					out->num_kind = J2S_NUM_I64;
					out->v.i64 = -(int64_t)acc;
					goto done;
				} else if (acc == lim) {
					out->num_kind = J2S_NUM_I64;
					out->v.i64 = INT64_MIN;
					goto done;
				}
			} else if (acc <= (uint64_t)INT64_MAX) {
				out->num_kind = J2S_NUM_I64;
				out->v.i64 = (int64_t)acc;
				goto done;
			} else {
				out->num_kind = J2S_NUM_U64;
				out->v.u64 = acc;
				goto done;
			}
		}
	}

	{
		double fval = 0.0;
		if (!j2s_parse_double_c_locale(p->src + start, i - start, &fval))
			return sp_fail(p, J2S_ERR_PARSE,
				       "numeric overflow or invalid float");
		out->num_kind = J2S_NUM_F64;
		out->v.f64 = fval;
	}

done:
	p->col += (uint32_t)(i - start);
	p->pos = i;
	return J2S_OK;
}

static j2s_err_t sp_skip_value(j2s_stream_t *p, uint16_t depth)
{
	char c;
	j2s_err_t rc;

	sp_skip_ws(p);
	if (p->pos >= p->len)
		return sp_fail(p, J2S_ERR_PARSE, "unexpected end of JSON");

	c = p->src[p->pos];
	if (c == '{') {
		if (depth > p->max_depth)
			return sp_fail(p, J2S_ERR_DEPTH,
				       "maximum nesting depth %u exceeded",
				       (unsigned)p->max_depth);
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		p->pos++;
		p->col++;
		sp_skip_ws(p);
		if (p->pos < p->len && p->src[p->pos] == '}') {
			p->pos++;
			p->col++;
			return J2S_OK;
		}
		for (;;) {
			if (p->pos >= p->len || p->src[p->pos] != '"')
				return sp_fail(p, J2S_ERR_PARSE,
					       "expected string key in object");
			{
				size_t ks = p->pos;
				rc = sp_skip_string(p);
				if (rc != J2S_OK)
					return rc;
				if ((p->pos - ks - 2u) >= UINT32_MAX)
					return sp_fail(
						p, J2S_ERR_PARAM,
						"object key length exceeds limit");
			}
			sp_skip_ws(p);
			if (p->pos >= p->len || p->src[p->pos] != ':')
				return sp_fail(
					p, J2S_ERR_PARSE,
					"expected ':' after object key");
			p->pos++;
			p->col++;
			rc = sp_skip_value(p, (uint16_t)(depth + 1u));
			if (rc != J2S_OK)
				return rc;
			sp_skip_ws(p);
			if (p->pos >= p->len)
				return sp_fail(p, J2S_ERR_PARSE,
					       "unterminated object");
			if (p->src[p->pos] == '}') {
				p->pos++;
				p->col++;
				return J2S_OK;
			}
			if (p->src[p->pos] != ',')
				return sp_fail(p, J2S_ERR_PARSE,
					       "expected ',' or '}' in object");
			p->pos++;
			p->col++;
			sp_skip_ws(p);
			if (p->pos < p->len && p->src[p->pos] == '}')
				return sp_fail(p, J2S_ERR_PARSE,
					       "trailing comma in object");
		}
	}
	if (c == '[') {
		if (depth > p->max_depth)
			return sp_fail(p, J2S_ERR_DEPTH,
				       "maximum nesting depth %u exceeded",
				       (unsigned)p->max_depth);
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		p->pos++;
		p->col++;
		sp_skip_ws(p);
		if (p->pos < p->len && p->src[p->pos] == ']') {
			p->pos++;
			p->col++;
			return J2S_OK;
		}
		for (;;) {
			rc = sp_skip_value(p, (uint16_t)(depth + 1u));
			if (rc != J2S_OK)
				return rc;
			sp_skip_ws(p);
			if (p->pos >= p->len)
				return sp_fail(p, J2S_ERR_PARSE,
					       "unterminated array");
			if (p->src[p->pos] == ']') {
				p->pos++;
				p->col++;
				return J2S_OK;
			}
			if (p->src[p->pos] != ',')
				return sp_fail(p, J2S_ERR_PARSE,
					       "expected ',' or ']' in array");
			p->pos++;
			p->col++;
			sp_skip_ws(p);
			if (p->pos < p->len && p->src[p->pos] == ']')
				return sp_fail(p, J2S_ERR_PARSE,
					       "trailing comma in array");
		}
	}
	if (c == '"') {
		rc = sp_skip_string(p);
		if (rc != J2S_OK)
			return rc;
		return sp_count_node(p);
	}
	if (c == '-' || (c >= '0' && c <= '9')) {
		sp_val_t dummy;
		return sp_parse_number(p, &dummy);
	}
	if (c == 't' && p->len - p->pos >= 4u &&
	    memcmp(p->src + p->pos, "true", 4u) == 0) {
		p->pos += 4u;
		p->col += 4u;
		return sp_count_node(p);
	}
	if (c == 'f' && p->len - p->pos >= 5u &&
	    memcmp(p->src + p->pos, "false", 5u) == 0) {
		p->pos += 5u;
		p->col += 5u;
		return sp_count_node(p);
	}
	if (c == 'n' && p->len - p->pos >= 4u &&
	    memcmp(p->src + p->pos, "null", 4u) == 0) {
		p->pos += 4u;
		p->col += 4u;
		return sp_count_node(p);
	}
	return sp_fail(p, J2S_ERR_PARSE, "unexpected token '%c'", c);
}

static int32_t sp_enum_name_to_val(const j2s_ctx *ctx, int32_t enum_idx,
				   const char *name, size_t len,
				   bool *found_out)
{
	char stack_buf[128];
	char *buf = stack_buf;
	const char *nul;
	int32_t val;

	nul = (const char *)memchr(name, '\0', len);
	if (nul)
		len = (size_t)(nul - name);

	if (len < sizeof(stack_buf)) {
		if (len)
			memcpy(buf, name, len);
		buf[len] = '\0';
		return enum_name_to_val(ctx, enum_idx, buf, found_out);
	}
	buf = (char *)malloc(len + 1u);
	if (!buf) {
		if (found_out)
			*found_out = false;
		return -1;
	}
	memcpy(buf, name, len);
	buf[len] = '\0';
	val = enum_name_to_val(ctx, enum_idx, buf, found_out);
	free(buf);
	return val;
}

static j2s_err_t sp_extract_i64(const sp_val_t *val, bool strict,
				int64_t *out_val)
{
	if (val->type == J2S_JSON_NUM) {
		if (val->num_kind == J2S_NUM_I64) {
			*out_val = val->v.i64;
			return J2S_OK;
		}
		if (val->num_kind == J2S_NUM_U64) {
			if (val->v.u64 > (uint64_t)INT64_MAX)
				return J2S_ERR_RANGE;
			*out_val = (int64_t)val->v.u64;
			return J2S_OK;
		}
		{
			double d = val->v.f64;
			if (!isfinite(d) || d < -9223372036854775808.0 ||
			    d >= 9223372036854775808.0)
				return J2S_ERR_RANGE;
			if (strict)
				return J2S_ERR_TYPE;
			*out_val = (int64_t)d;
			return J2S_OK;
		}
	}
	if (!strict && val->type == J2S_JSON_BOOL) {
		*out_val = val->v.b ? 1 : 0;
		return J2S_OK;
	}
	return J2S_ERR_TYPE;
}

static j2s_err_t sp_store_scalar_val(const j2s_ctx *ctx, j2s_view_t v,
				     const sp_val_t *val, void *dst_elem,
				     bool strict)
{
	if (v.enum_index >= 0) {
		if (strict)
			return J2S_ERR_TYPE;
		*(int32_t *)dst_elem =
			enum_name_to_val(ctx, v.enum_index, NULL, NULL);
		return J2S_OK;
	}

	if (v.type == J2S_TYPE_BOOL) {
		if (val->type == J2S_JSON_BOOL) {
			*(bool *)dst_elem = val->v.b;
			return J2S_OK;
		}
		if (strict)
			return J2S_ERR_TYPE;
		if (val->type == J2S_JSON_NUM) {
			bool bv;
			if (val->num_kind == J2S_NUM_I64)
				bv = (val->v.i64 != 0);
			else if (val->num_kind == J2S_NUM_U64)
				bv = (val->v.u64 != 0u);
			else
				bv = (!isnan(val->v.f64) && val->v.f64 != 0.0);
			*(bool *)dst_elem = bv;
			return J2S_OK;
		}
		*(bool *)dst_elem = false;
		return J2S_OK;
	}

	if (v.type == J2S_TYPE_FLOAT || v.type == J2S_TYPE_DOUBLE) {
		double d = 0.0;
		if (val->type == J2S_JSON_NUM) {
			if (val->num_kind == J2S_NUM_I64)
				d = (double)val->v.i64;
			else if (val->num_kind == J2S_NUM_U64)
				d = (double)val->v.u64;
			else
				d = val->v.f64;
		} else if (!strict && val->type == J2S_JSON_BOOL) {
			d = val->v.b ? 1.0 : 0.0;
		} else if (strict) {
			return J2S_ERR_TYPE;
		}
		if (!isfinite(d))
			return J2S_ERR_RANGE;
		if (v.type == J2S_TYPE_FLOAT) {
			if (fabs(d) > (double)FLT_MAX)
				return J2S_ERR_RANGE;
			*(float *)dst_elem = (float)d;
		} else {
			*(double *)dst_elem = d;
		}
		return J2S_OK;
	}

	if (v.type == J2S_TYPE_UINT_64) {
		uint64_t u = 0;
		if (val->type == J2S_JSON_NUM) {
			if (val->num_kind == J2S_NUM_U64) {
				u = val->v.u64;
			} else if (val->num_kind == J2S_NUM_I64) {
				if (val->v.i64 < 0 && strict)
					return J2S_ERR_RANGE;
				u = (uint64_t)val->v.i64;
			} else {
				double d = val->v.f64;
				if (!isfinite(d) || d < 0.0 ||
				    d >= 18446744073709551616.0)
					return J2S_ERR_RANGE;
				if (strict)
					return J2S_ERR_TYPE;
				u = (uint64_t)d;
			}
		} else if (!strict && val->type == J2S_JSON_BOOL) {
			u = val->v.b ? 1u : 0u;
		} else if (strict) {
			return J2S_ERR_TYPE;
		}
		*(uint64_t *)dst_elem = u;
		return J2S_OK;
	}

	{
		int64_t iv = 0;
		j2s_err_t erc = sp_extract_i64(val, strict, &iv);
		if (erc == J2S_ERR_RANGE)
			return J2S_ERR_RANGE;
		if (erc != J2S_OK) {
			if (strict)
				return erc;
			iv = 0;
		}
		switch (v.type) {
		case J2S_TYPE_INT_8:
			if (strict && (iv < INT8_MIN || iv > INT8_MAX))
				return J2S_ERR_RANGE;
			*(int8_t *)dst_elem = (int8_t)iv;
			break;
		case J2S_TYPE_UINT_8:
			if (strict && (iv < 0 || iv > UINT8_MAX))
				return J2S_ERR_RANGE;
			*(uint8_t *)dst_elem = (uint8_t)iv;
			break;
		case J2S_TYPE_INT_16:
			if (strict && (iv < INT16_MIN || iv > INT16_MAX))
				return J2S_ERR_RANGE;
			*(int16_t *)dst_elem = (int16_t)iv;
			break;
		case J2S_TYPE_UINT_16:
			if (strict && (iv < 0 || iv > UINT16_MAX))
				return J2S_ERR_RANGE;
			*(uint16_t *)dst_elem = (uint16_t)iv;
			break;
		case J2S_TYPE_INT_32:
			if (strict && (iv < INT32_MIN || iv > INT32_MAX))
				return J2S_ERR_RANGE;
			*(int32_t *)dst_elem = (int32_t)iv;
			break;
		case J2S_TYPE_UINT_32:
			if (strict && (iv < 0 || iv > (int64_t)UINT32_MAX))
				return J2S_ERR_RANGE;
			*(uint32_t *)dst_elem = (uint32_t)iv;
			break;
		case J2S_TYPE_INT_64:
			*(int64_t *)dst_elem = iv;
			break;
		default:
			return J2S_ERR_SCHEMA;
		}
		return J2S_OK;
	}
}

static inline bool sp_view_has_child_ptrs(j2s_view_t v)
{
	return v.type == J2S_TYPE_STRUCT ||
	       (v.flags & J2S_FLAG_DEP_POINTER) != 0;
}

/* Deferred dynamic array / <name>_len entry for a single struct object */
typedef struct {
	int32_t arr_obj_index;
	bool has_arr;
	bool has_arr_nonarr;
	bool has_len;
	bool staged_in_txn; /* true if staged_blk came from j2s_txn_alloc */
	uint32_t arr_count;
	uint32_t staged_cap; /* element capacity of staged_blk */
	void *staged_blk;
	sp_val_t len_val;
	size_t len_pos;
	uint32_t len_line;
	uint32_t len_col;
	size_t arr_pos;
	uint32_t arr_line;
	uint32_t arr_col;
} sp_dyn_entry_t;

typedef struct {
	sp_dyn_entry_t stack[8];
	sp_dyn_entry_t *items;
	uint32_t count;
	uint32_t cap;
} sp_dyn_list_t;

static void sp_dyn_init(sp_dyn_list_t *dl)
{
	dl->items = dl->stack;
	dl->count = 0;
	dl->cap = 8u;
}

static void sp_dyn_cleanup(sp_dyn_list_t *dl)
{
	for (uint32_t i = 0; i < dl->count; i++) {
		if (!dl->items[i].staged_in_txn)
			free(dl->items[i].staged_blk);
		dl->items[i].staged_blk = NULL;
	}
	if (dl->items != dl->stack)
		free(dl->items);
	dl->items = dl->stack;
	dl->count = 0;
	dl->cap = 8u;
}

static sp_dyn_entry_t *sp_dyn_get_or_add(sp_dyn_list_t *dl,
					 int32_t arr_obj_index)
{
	for (uint32_t i = 0; i < dl->count; i++) {
		if (dl->items[i].arr_obj_index == arr_obj_index)
			return &dl->items[i];
	}
	if (dl->count == dl->cap) {
		uint32_t ncap = dl->cap * 2u;
		sp_dyn_entry_t *narr;
		if (dl->items == dl->stack) {
			narr = (sp_dyn_entry_t *)malloc((size_t)ncap *
							sizeof(*narr));
			if (!narr)
				return NULL;
			memcpy(narr, dl->stack,
			       (size_t)dl->count * sizeof(*narr));
		} else {
			narr = (sp_dyn_entry_t *)realloc(
				dl->items, (size_t)ncap * sizeof(*narr));
			if (!narr)
				return NULL;
		}
		dl->items = narr;
		dl->cap = ncap;
	}
	{
		sp_dyn_entry_t *e = &dl->items[dl->count++];
		memset(e, 0, sizeof(*e));
		e->arr_obj_index = arr_obj_index;
		return e;
	}
}

static j2s_err_t sp_parse_struct(j2s_stream_t *p, int struct_index, void *base,
				 uint16_t depth);

static j2s_err_t sp_parse_view(j2s_stream_t *p, const j2s_view_t *v, void *base,
			       uint16_t depth);

static j2s_err_t sp_parse_simple_string_slot(j2s_stream_t *p,
					     const j2s_view_t *v, void *base,
					     uint16_t depth)
{
	uint8_t *slot = (uint8_t *)base + v->offset;
	size_t vpos;
	uint32_t vline, vcol;
	char c;
	j2s_err_t rc;

	sp_skip_ws(p);
	if (p->pos >= p->len)
		return sp_fail(p, J2S_ERR_PARSE, "unexpected end of JSON");
	vpos = p->pos;
	vline = p->line;
	vcol = p->col;
	c = p->src[p->pos];

	if (c == 'n' && p->len - p->pos >= 4u &&
	    memcmp(p->src + p->pos, "null", 4u) == 0 &&
	    v->flags == J2S_FLAG_POINTER) {
		void **pslot = (void **)slot;
		p->pos += 4u;
		p->col += 4u;
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		if (*pslot) {
			rc = j2s_txn_retire_ptr(p->txn, *pslot);
			if (rc != J2S_OK)
				return rc;
		}
		*pslot = NULL;
		return J2S_OK;
	}

	if (c != '"') {
		rc = sp_skip_value(p, depth);
		if (rc != J2S_OK)
			return rc;
		if (p->strict)
			return sp_fail_at(p, J2S_ERR_TYPE, vpos, vline, vcol,
					  "expected string for '%s'", v->name);
		if (v->flags == J2S_FLAG_ARRAY) {
			if (v->num_elem > 0)
				memset(slot, 0, v->num_elem);
			return J2S_OK;
		} else {
			void **pslot = (void **)slot;
			char *nbuf = (char *)j2s_txn_alloc(p->txn, 1u, &rc);
			if (!nbuf)
				return rc;
			nbuf[0] = '\0';
			if (*pslot) {
				rc = j2s_txn_retire_ptr(p->txn, *pslot);
				if (rc != J2S_OK)
					return rc;
			}
			*pslot = nbuf;
			return J2S_OK;
		}
	}

	{
		char stack_buf[256];
		sp_str_t s;
		rc = sp_parse_string(p, stack_buf, sizeof(stack_buf), &s);
		if (rc != J2S_OK)
			return rc;
		rc = sp_count_node(p);
		if (rc != J2S_OK) {
			free(s.heap);
			return rc;
		}
		if (v->flags == J2S_FLAG_ARRAY) {
			size_t cap = v->num_elem;
			if (cap > 0) {
				size_t copy_n =
					s.len < (cap - 1u) ? s.len : (cap - 1u);
				if (copy_n)
					memcpy(slot, s.ptr, copy_n);
				memset(slot + copy_n, 0, cap - copy_n);
			}
			free(s.heap);
			return J2S_OK;
		} else {
			void **pslot = (void **)slot;
			char *nbuf = (char *)j2s_txn_alloc(
				p->txn, s.len + 1u, &rc);
			if (!nbuf) {
				free(s.heap);
				return rc;
			}
			if (s.len)
				memcpy(nbuf, s.ptr, s.len);
			nbuf[s.len] = '\0';
			free(s.heap);
			if (*pslot) {
				rc = j2s_txn_retire_ptr(p->txn, *pslot);
				if (rc != J2S_OK)
					return rc;
			}
			*pslot = nbuf;
			return J2S_OK;
		}
	}
}

static j2s_err_t sp_parse_scalar_slot(j2s_stream_t *p, const j2s_view_t *v,
				      void *base, uint16_t depth)
{
	uint8_t *dst = (uint8_t *)base + v->offset;
	size_t vpos;
	uint32_t vline, vcol;
	char c;
	j2s_err_t rc;

	sp_skip_ws(p);
	if (p->pos >= p->len)
		return sp_fail(p, J2S_ERR_PARSE, "unexpected end of JSON");
	vpos = p->pos;
	vline = p->line;
	vcol = p->col;
	c = p->src[p->pos];

	if (v->enum_index >= 0) {
		if (c == '"') {
			char stack_buf[128];
			sp_str_t s;
			bool found = false;
			int32_t ev;

			rc = sp_parse_string(p, stack_buf, sizeof(stack_buf),
					     &s);
			if (rc != J2S_OK)
				return rc;
			rc = sp_count_node(p);
			if (rc != J2S_OK) {
				free(s.heap);
				return rc;
			}
			ev = sp_enum_name_to_val(p->ctx, v->enum_index, s.ptr,
						 s.len, &found);
			free(s.heap);
			if (!found && p->strict)
				return sp_fail_at(
					p, J2S_ERR_RANGE, vpos, vline, vcol,
					"unknown enum value for '%s'", v->name);
			*(int32_t *)dst = ev;
			return J2S_OK;
		}
		rc = sp_skip_value(p, depth);
		if (rc != J2S_OK)
			return rc;
		if (p->strict)
			return sp_fail_at(p, J2S_ERR_TYPE, vpos, vline, vcol,
					  "expected enum string for '%s'",
					  v->name);
		*(int32_t *)dst =
			enum_name_to_val(p->ctx, v->enum_index, NULL, NULL);
		return J2S_OK;
	}

	if (c == '-' || (c >= '0' && c <= '9')) {
		sp_val_t val;
		rc = sp_parse_number(p, &val);
		if (rc != J2S_OK)
			return rc;
		rc = sp_store_scalar_val(p->ctx, *v, &val, dst, p->strict);
		if (rc == J2S_ERR_TYPE)
			return sp_fail_at(p, rc, vpos, vline, vcol,
					  "type mismatch for '%s'", v->name);
		if (rc == J2S_ERR_RANGE)
			return sp_fail_at(p, rc, vpos, vline, vcol,
					  "value out of range for '%s'",
					  v->name);
		return rc;
	}
	if (c == 't' && p->len - p->pos >= 4u &&
	    memcmp(p->src + p->pos, "true", 4u) == 0) {
		sp_val_t val;
		p->pos += 4u;
		p->col += 4u;
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		val.type = J2S_JSON_BOOL;
		val.num_kind = 0;
		val.v.b = true;
		rc = sp_store_scalar_val(p->ctx, *v, &val, dst, p->strict);
		if (rc == J2S_ERR_TYPE)
			return sp_fail_at(p, rc, vpos, vline, vcol,
					  "type mismatch for '%s'", v->name);
		if (rc == J2S_ERR_RANGE)
			return sp_fail_at(p, rc, vpos, vline, vcol,
					  "value out of range for '%s'",
					  v->name);
		return rc;
	}
	if (c == 'f' && p->len - p->pos >= 5u &&
	    memcmp(p->src + p->pos, "false", 5u) == 0) {
		sp_val_t val;
		p->pos += 5u;
		p->col += 5u;
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		val.type = J2S_JSON_BOOL;
		val.num_kind = 0;
		val.v.b = false;
		rc = sp_store_scalar_val(p->ctx, *v, &val, dst, p->strict);
		if (rc == J2S_ERR_TYPE)
			return sp_fail_at(p, rc, vpos, vline, vcol,
					  "type mismatch for '%s'", v->name);
		if (rc == J2S_ERR_RANGE)
			return sp_fail_at(p, rc, vpos, vline, vcol,
					  "value out of range for '%s'",
					  v->name);
		return rc;
	}

	rc = sp_skip_value(p, depth);
	if (rc != J2S_OK)
		return rc;
	if (p->strict)
		return sp_fail_at(p, J2S_ERR_TYPE, vpos, vline, vcol,
				  "type mismatch for '%s'", v->name);
	{
		sp_val_t val;
		memset(&val, 0, sizeof(val));
		val.type = J2S_JSON_NULL;
		return sp_store_scalar_val(p->ctx, *v, &val, dst, false);
	}
}

static j2s_err_t sp_parse_view(j2s_stream_t *p, const j2s_view_t *v, void *base,
			       uint16_t depth)
{
	j2s_err_t rc;

	if (J2S_IS_SIMPLE_STRING(v))
		return sp_parse_simple_string_slot(p, v, base, depth);

	if (J2S_IS_ARRAY(v)) {
		j2s_view_t inner;
		uint32_t idx = 0;
		size_t vpos;
		uint32_t vline, vcol;

		sp_skip_ws(p);
		if (p->pos >= p->len)
			return sp_fail(p, J2S_ERR_PARSE,
				       "unexpected end of JSON");
		vpos = p->pos;
		vline = p->line;
		vcol = p->col;
		if (p->src[p->pos] != '[') {
			rc = sp_skip_value(p, depth);
			if (rc != J2S_OK)
				return rc;
			return p->strict
				       ? sp_fail_at(p, J2S_ERR_TYPE, vpos,
						    vline, vcol,
						    "expected array for '%s'",
						    v->name)
				       : J2S_OK;
		}
		if (depth > p->max_depth)
			return sp_fail(p, J2S_ERR_DEPTH,
				       "maximum nesting depth %u exceeded",
				       (unsigned)p->max_depth);
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		p->pos++;
		p->col++;
		sp_skip_ws(p);
		if (p->pos < p->len && p->src[p->pos] == ']') {
			p->pos++;
			p->col++;
			return J2S_OK;
		}

		inner = view_peel_array(*v);
		for (;;) {
			if (idx < v->num_elem) {
				j2s_view_t ev = inner;
				ev.offset = v->offset + idx * v->elem_size;
				rc = sp_parse_view(p, &ev, base,
						   (uint16_t)(depth + 1u));
			} else {
				rc = sp_skip_value(p, (uint16_t)(depth + 1u));
			}
			if (rc != J2S_OK)
				return rc;
			idx++;

			sp_skip_ws(p);
			if (p->pos >= p->len)
				return sp_fail(p, J2S_ERR_PARSE,
					       "unterminated array");
			if (p->src[p->pos] == ']') {
				p->pos++;
				p->col++;
				return J2S_OK;
			}
			if (p->src[p->pos] != ',')
				return sp_fail(p, J2S_ERR_PARSE,
					       "expected ',' or ']' in array");
			p->pos++;
			p->col++;
			sp_skip_ws(p);
			if (p->pos < p->len && p->src[p->pos] == ']')
				return sp_fail(p, J2S_ERR_PARSE,
					       "trailing comma in array");
		}
	}

	if (v->type == J2S_TYPE_STRUCT) {
		size_t vpos;
		uint32_t vline, vcol;

		sp_skip_ws(p);
		if (p->pos >= p->len)
			return sp_fail(p, J2S_ERR_PARSE,
				       "unexpected end of JSON");
		vpos = p->pos;
		vline = p->line;
		vcol = p->col;
		if (p->src[p->pos] != '{') {
			rc = sp_skip_value(p, depth);
			if (rc != J2S_OK)
				return rc;
			return p->strict
				       ? sp_fail_at(p, J2S_ERR_TYPE, vpos,
						    vline, vcol,
						    "expected object for '%s'",
						    v->name)
				       : J2S_OK;
		}
		return sp_parse_struct(p, v->struct_index,
				       (uint8_t *)base + v->offset, depth);
	}

	return sp_parse_scalar_slot(p, v, base, depth);
}

static j2s_err_t sp_parse_dyn_array(j2s_stream_t *p, const j2s_view_t *v,
				    sp_dyn_entry_t *de, uint16_t depth)
{
	j2s_view_t elem_v;
	bool use_fixed_cap = false;
	uint32_t fixed_cap = 0;
	uint32_t count = 0;
	size_t vpos;
	uint32_t vline, vcol;
	j2s_err_t rc;

	sp_skip_ws(p);
	if (p->pos >= p->len)
		return sp_fail(p, J2S_ERR_PARSE, "unexpected end of JSON");
	vpos = p->pos;
	vline = p->line;
	vcol = p->col;
	de->arr_pos = vpos;
	de->arr_line = vline;
	de->arr_col = vcol;

	if (p->src[p->pos] != '[') {
		rc = sp_skip_value(p, depth);
		if (rc != J2S_OK)
			return rc;
		if (p->strict)
			return sp_fail_at(p, J2S_ERR_TYPE, vpos, vline, vcol,
					  "expected array for '%s'", v->name);
		de->has_arr_nonarr = true;
		return J2S_OK;
	}
	if (depth > p->max_depth)
		return sp_fail(p, J2S_ERR_DEPTH,
			       "maximum nesting depth %u exceeded",
			       (unsigned)p->max_depth);
	rc = sp_count_node(p);
	if (rc != J2S_OK)
		return rc;

	/*
	 * Fast path: if sibling <name>_len was already seen and is a safe,
	 * small non-negative integer, allocate directly in j2s_txn_t so there
	 * are zero temp buffers, zero reallocs, and zero extra copies.
	 */
	if (de->has_len) {
		int64_t lv = 0;
		if (sp_extract_i64(&de->len_val, p->strict, &lv) == J2S_OK &&
		    lv >= 0 && (uint64_t)lv <= J2S_MAX_JSON_NODES &&
		    (uint64_t)lv <= UINT32_MAX &&
		    len_fits_member(p->ctx, v->len_index, (uint32_t)lv) &&
		    (uint64_t)lv <=
			    J2S_SP_PREALLOC_MAX_BYTES / v->elem_size) {
			fixed_cap = (uint32_t)lv;
			use_fixed_cap = true;
			if (fixed_cap > 0) {
				void *blk = j2s_txn_alloc(
					p->txn,
					(size_t)fixed_cap *
						(size_t)v->elem_size,
					&rc);
				if (!blk)
					return rc;
				de->staged_blk = blk;
				de->staged_cap = fixed_cap;
				de->staged_in_txn = true;
			}
		}
	}

	p->pos++;
	p->col++;
	sp_skip_ws(p);
	if (p->pos < p->len && p->src[p->pos] == ']') {
		p->pos++;
		p->col++;
		de->has_arr = true;
		de->arr_count = 0;
		return J2S_OK;
	}

	elem_v = view_peel_array(view_peel_dynamic(*v, 1u));
	for (;;) {
		if (use_fixed_cap) {
			if (count < fixed_cap) {
				j2s_view_t ev = elem_v;
				ev.offset = count * v->elem_size;
				rc = sp_parse_view(p, &ev, de->staged_blk,
						   (uint16_t)(depth + 1u));
			} else {
				if (p->strict)
					return sp_fail_at(
						p, J2S_ERR_RANGE, de->len_pos,
						de->len_line, de->len_col,
						"length mismatch for '%s'",
						v->name);
				rc = sp_skip_value(p, (uint16_t)(depth + 1u));
			}
		} else {
			if (count == de->staged_cap) {
				uint32_t ncap;
				void *nblk;

				if (de->staged_cap == 0) {
					ncap = (v->elem_size <= 4u) ? 64u
					       : (v->elem_size <= 8u) ? 32u
					       : 16u;
				} else {
					ncap = de->staged_cap * 2u;
				}
				if ((uint64_t)ncap > SIZE_MAX / v->elem_size)
					return sp_fail(p, J2S_ERR_NOMEM,
						       "out of memory");
				if (!de->staged_blk) {
					nblk = calloc((size_t)ncap,
						      (size_t)v->elem_size);
					if (!nblk)
						return sp_fail(p, J2S_ERR_NOMEM,
							       "out of memory");
				} else {
					nblk = realloc(de->staged_blk,
						       (size_t)ncap *
							       (size_t)v->elem_size);
					if (!nblk)
						return sp_fail(p, J2S_ERR_NOMEM,
							       "out of memory");
					memset((uint8_t *)nblk +
						       (size_t)de->staged_cap *
							       (size_t)v->elem_size,
					       0,
					       (size_t)(ncap - de->staged_cap) *
						       (size_t)v->elem_size);
				}
				de->staged_blk = nblk;
				de->staged_cap = ncap;
			}
			{
				j2s_view_t ev = elem_v;
				ev.offset = count * v->elem_size;
				rc = sp_parse_view(p, &ev, de->staged_blk,
						   (uint16_t)(depth + 1u));
			}
		}
		if (rc != J2S_OK)
			return rc;
		count++;

		sp_skip_ws(p);
		if (p->pos >= p->len)
			return sp_fail(p, J2S_ERR_PARSE, "unterminated array");
		if (p->src[p->pos] == ']') {
			p->pos++;
			p->col++;
			de->has_arr = true;
			de->arr_count = count;
			return J2S_OK;
		}
		if (p->src[p->pos] != ',')
			return sp_fail(p, J2S_ERR_PARSE,
				       "expected ',' or ']' in array");
		p->pos++;
		p->col++;
		sp_skip_ws(p);
		if (p->pos < p->len && p->src[p->pos] == ']')
			return sp_fail(p, J2S_ERR_PARSE,
				       "trailing comma in array");
	}
}

static j2s_err_t sp_parse_deferred_len(j2s_stream_t *p, sp_dyn_entry_t *de,
				       uint16_t depth)
{
	char c;
	j2s_err_t rc;

	sp_skip_ws(p);
	if (p->pos >= p->len)
		return sp_fail(p, J2S_ERR_PARSE, "unexpected end of JSON");
	de->len_pos = p->pos;
	de->len_line = p->line;
	de->len_col = p->col;
	c = p->src[p->pos];

	if (c == '-' || (c >= '0' && c <= '9')) {
		rc = sp_parse_number(p, &de->len_val);
		if (rc != J2S_OK)
			return rc;
		de->has_len = true;
		return J2S_OK;
	}
	if (c == 't' && p->len - p->pos >= 4u &&
	    memcmp(p->src + p->pos, "true", 4u) == 0) {
		p->pos += 4u;
		p->col += 4u;
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		de->len_val.type = J2S_JSON_BOOL;
		de->len_val.v.b = true;
		de->has_len = true;
		return J2S_OK;
	}
	if (c == 'f' && p->len - p->pos >= 5u &&
	    memcmp(p->src + p->pos, "false", 5u) == 0) {
		p->pos += 5u;
		p->col += 5u;
		rc = sp_count_node(p);
		if (rc != J2S_OK)
			return rc;
		de->len_val.type = J2S_JSON_BOOL;
		de->len_val.v.b = false;
		de->has_len = true;
		return J2S_OK;
	}

	rc = sp_skip_value(p, depth);
	if (rc != J2S_OK)
		return rc;
	de->len_val.type = J2S_JSON_NULL;
	de->has_len = true;
	return J2S_OK;
}

static j2s_err_t sp_finalize_dyn(j2s_stream_t *p, sp_dyn_entry_t *de,
				 void *base, uint16_t depth)
{
	j2s_view_t v = view_from_obj(p->ctx, de->arr_obj_index);
	int64_t new_len;
	void **pslot;
	void *final_blk = NULL;
	j2s_err_t rc;

	if (de->has_arr_nonarr)
		return J2S_OK;

	if (!de->has_arr) {
		if (de->has_len) {
			return sp_fail_at(
				p, J2S_ERR_RANGE, de->len_pos, de->len_line,
				de->len_col,
				"orphan length field '%s' without '%s'",
				p->ctx->objs[v.len_index].name, v.name);
		}
		return J2S_OK;
	}

	if (!de->has_len)
		WARN("missing len in json for dynamic array '%s'\n", v.name);

	if (de->has_len) {
		j2s_err_t erc = sp_extract_i64(&de->len_val, p->strict, &new_len);
		if (erc == J2S_ERR_RANGE)
			return sp_fail_at(p, J2S_ERR_RANGE, de->len_pos,
					  de->len_line, de->len_col,
					  "length out of range for '%s'",
					  v.name);
		if (erc != J2S_OK) {
			if (p->strict)
				return sp_fail_at(p, erc, de->len_pos,
						  de->len_line, de->len_col,
						  "invalid length type for '%s'",
						  v.name);
			new_len = (int64_t)de->arr_count;
		}
		if (p->strict &&
		    (new_len < 0 || (uint64_t)new_len != (uint64_t)de->arr_count))
			return sp_fail_at(p, J2S_ERR_RANGE, de->len_pos,
					  de->len_line, de->len_col,
					  "length mismatch for '%s'", v.name);
	} else {
		new_len = (int64_t)de->arr_count;
	}

	if (new_len < 0 || (uint64_t)new_len > J2S_MAX_JSON_NODES ||
	    (uint64_t)new_len > UINT32_MAX ||
	    !len_fits_member(p->ctx, v.len_index, (uint32_t)new_len))
		return sp_fail_at(
			p, J2S_ERR_RANGE,
			de->has_len ? de->len_pos : de->arr_pos,
			de->has_len ? de->len_line : de->arr_line,
			de->has_len ? de->len_col : de->arr_col,
			"array length out of range for '%s'", v.name);
	if ((uint64_t)new_len > SIZE_MAX / v.elem_size)
		return J2S_ERR_NOMEM;

	if (de->staged_in_txn && (uint64_t)new_len == (uint64_t)de->staged_cap) {
		final_blk = de->staged_blk;
	} else {
		if ((uint64_t)new_len < (uint64_t)de->arr_count &&
		    sp_view_has_child_ptrs(v))
			return J2S_SP_FALLBACK_DOM;
		if (new_len > 0) {
			uint32_t copy_elems =
				de->arr_count < (uint32_t)new_len
					? de->arr_count
					: (uint32_t)new_len;
			final_blk = j2s_txn_alloc(
				p->txn,
				(size_t)new_len * (size_t)v.elem_size, &rc);
			if (!final_blk)
				return rc;
			if (copy_elems > 0 && de->staged_blk)
				memcpy(final_blk, de->staged_blk,
				       (size_t)copy_elems *
					       (size_t)v.elem_size);
		}
	}

	pslot = (void **)((uint8_t *)base + v.offset);
	rc = collect_existing_ptrs_view(p->ctx, v, base, depth, p->txn);
	if (rc != J2S_OK)
		return rc;
	rc = write_len_member(p->ctx, v.len_index, base, (uint32_t)new_len);
	if (rc != J2S_OK)
		return rc;
	*pslot = final_blk;
	return J2S_OK;
}

static j2s_err_t sp_parse_struct(j2s_stream_t *p, int struct_index, void *base,
				 uint16_t depth)
{
	const j2s_struct_rt_t *srt;
	sp_dyn_list_t dyns;
	uint64_t seen_inline = 0;
	uint8_t *seen_heap = NULL;
	j2s_err_t rc;

	if (struct_index < 0 || struct_index >= p->ctx->num_struct)
		return J2S_ERR_PARSE;
	if (depth > p->max_depth)
		return sp_fail(p, J2S_ERR_DEPTH,
			       "maximum nesting depth %u exceeded",
			       (unsigned)p->max_depth);

	srt = &p->rt->structs[struct_index];
	if (srt->field_count > 64u) {
		seen_heap = (uint8_t *)calloc(
			((size_t)srt->field_count + 7u) / 8u, 1u);
		if (!seen_heap)
			return sp_fail(p, J2S_ERR_NOMEM, "out of memory");
	}
	sp_dyn_init(&dyns);

	rc = sp_count_node(p);
	if (rc != J2S_OK)
		goto out;

	p->pos++; /* consume '{' */
	p->col++;
	sp_skip_ws(p);
	if (p->pos < p->len && p->src[p->pos] == '}') {
		p->pos++;
		p->col++;
		goto out;
	}

	for (;;) {
		char key_stack[128];
		sp_str_t key;
		const j2s_field_rt_t *f;
		uint32_t khash;

		if (p->pos >= p->len || p->src[p->pos] != '"') {
			rc = sp_fail(p, J2S_ERR_PARSE,
				     "expected string key in object");
			goto out;
		}
		rc = sp_parse_string(p, key_stack, sizeof(key_stack), &key);
		if (rc != J2S_OK)
			goto out;
		if (key.len >= UINT32_MAX) {
			free(key.heap);
			rc = sp_fail(p, J2S_ERR_PARAM,
				     "object key length exceeds limit");
			goto out;
		}
		if (key.len > 0 && key.ptr[0] == '@') {
			/* Escaped \u0040 key: defer cleanly to DOM path */
			free(key.heap);
			rc = J2S_SP_FALLBACK_DOM;
			goto out;
		}

		sp_skip_ws(p);
		if (p->pos >= p->len || p->src[p->pos] != ':') {
			free(key.heap);
			rc = sp_fail(p, J2S_ERR_PARSE,
				     "expected ':' after object key");
			goto out;
		}
		p->pos++;
		p->col++;

		khash = j2s_fnv1a32(key.ptr, key.len);
		f = lookup_struct_field(p->ctx, srt, key.ptr, (uint32_t)key.len,
					khash);
		free(key.heap);

		if (!f) {
			rc = sp_skip_value(p, (uint16_t)(depth + 1u));
			if (rc != J2S_OK)
				goto out;
		} else {
			uint32_t fidx = (uint32_t)(f - srt->fields);
			bool dup;
			if (seen_heap) {
				dup = (seen_heap[fidx >> 3] &
				       (uint8_t)(1u << (fidx & 7u))) != 0;
				seen_heap[fidx >> 3] |=
					(uint8_t)(1u << (fidx & 7u));
			} else {
				uint64_t bit = 1ULL << fidx;
				dup = (seen_inline & bit) != 0;
				seen_inline |= bit;
			}
			if (dup) {
				/* Duplicate known key: defer to DOM last-key-wins */
				rc = J2S_SP_FALLBACK_DOM;
				goto out;
			}

			if (f->len_for_obj_index >= 0) {
				sp_dyn_entry_t *de = sp_dyn_get_or_add(
					&dyns, f->len_for_obj_index);
				if (!de) {
					rc = sp_fail(p, J2S_ERR_NOMEM,
						     "out of memory");
					goto out;
				}
				rc = sp_parse_deferred_len(
					p, de, (uint16_t)(depth + 1u));
				if (rc != J2S_OK)
					goto out;
			} else {
				j2s_view_t fv =
					view_from_obj(p->ctx, f->obj_index);
				if (J2S_IS_POINTER(&fv) &&
				    !J2S_IS_SIMPLE_STRING(&fv)) {
					sp_dyn_entry_t *de = sp_dyn_get_or_add(
						&dyns, f->obj_index);
					if (!de) {
						rc = sp_fail(p, J2S_ERR_NOMEM,
							     "out of memory");
						goto out;
					}
					rc = sp_parse_dyn_array(
						p, &fv, de,
						(uint16_t)(depth + 1u));
					if (rc != J2S_OK)
						goto out;
				} else {
					rc = sp_parse_view(
						p, &fv, base,
						(uint16_t)(depth + 1u));
					if (rc != J2S_OK)
						goto out;
				}
			}
		}

		sp_skip_ws(p);
		if (p->pos >= p->len) {
			rc = sp_fail(p, J2S_ERR_PARSE, "unterminated object");
			goto out;
		}
		if (p->src[p->pos] == '}') {
			p->pos++;
			p->col++;
			break;
		}
		if (p->src[p->pos] != ',') {
			rc = sp_fail(p, J2S_ERR_PARSE,
				     "expected ',' or '}' in object");
			goto out;
		}
		p->pos++;
		p->col++;
		sp_skip_ws(p);
		if (p->pos < p->len && p->src[p->pos] == '}') {
			rc = sp_fail(p, J2S_ERR_PARSE,
				     "trailing comma in object");
			goto out;
		}
	}

	for (uint32_t i = 0; i < dyns.count; i++) {
		rc = sp_finalize_dyn(p, &dyns.items[i], base, depth);
		if (rc != J2S_OK)
			goto out;
	}
	rc = J2S_OK;

out:
	sp_dyn_cleanup(&dyns);
	free(seen_heap);
	return rc;
}

static j2s_err_t j2s_apply_str_stream(j2s_ctx *ctx, const j2s_runtime_t *rt,
				      int sidx, const char *json, size_t len,
				      void *target_ptr, j2s_txn_t *txn,
				      j2s_parse_err_t *ep)
{
	j2s_stream_t sp;
	j2s_err_t rc;

	memset(&sp, 0, sizeof(sp));
	sp.src = json;
	sp.len = len;
	sp.pos = 0;
	sp.line = 1u;
	sp.col = 1u;
	sp.max_depth = ctx_max_depth(ctx);
	sp.ctx = ctx;
	sp.rt = rt;
	sp.txn = txn;
	sp.strict = ctx->strict_mode;
	sp.err = ep;

	/* Optional UTF-8 BOM */
	if (len >= 3u && (uint8_t)json[0] == 0xEFu &&
	    (uint8_t)json[1] == 0xBBu && (uint8_t)json[2] == 0xBFu) {
		sp.pos = 3u;
		sp.col = 4u;
	}

	sp_skip_ws(&sp);
	if (sp.pos >= sp.len)
		return J2S_SP_FALLBACK_DOM;

	if (sp.src[sp.pos] != '{') {
		size_t vpos = sp.pos;
		uint32_t vline = sp.line;
		uint32_t vcol = sp.col;

		/* Validate root token so syntax errors still report J2S_ERR_PARSE */
		rc = sp_skip_value(&sp, 1u);
		if (rc == J2S_ERR_PARSE)
			return J2S_SP_FALLBACK_DOM;
		if (rc != J2S_OK)
			return rc;
		sp_skip_ws(&sp);
		if (sp.pos != sp.len)
			return J2S_SP_FALLBACK_DOM;
		return sp_fail_at(&sp, J2S_ERR_TYPE, vpos, vline, vcol,
				  "root JSON value must be an object");
	}

	rc = sp_parse_struct(&sp, sidx, target_ptr, 1u);
	if (rc == J2S_ERR_PARSE)
		return J2S_SP_FALLBACK_DOM;
	if (rc != J2S_OK)
		return rc;

	sp_skip_ws(&sp);
	if (sp.pos != sp.len)
		return J2S_SP_FALLBACK_DOM;
	return J2S_OK;
}

j2s_err_t j2s_apply_str_internal(j2s_ctx *ctx, const char *struct_name,
				 const char *json, size_t len,
				 void *struct_ptr, bool full_reset,
				 j2s_parse_err_t *err)
{
	j2s_parse_err_t local_err;
	j2s_parse_err_t *ep = err ? err : &local_err;
	const j2s_runtime_t *rt;
	j2s_json_doc_t *doc = NULL;
	j2s_txn_t txn;
	j2s_conv_state_t cs;
	void *target_ptr = struct_ptr;
	void *staging = NULL;
	int sidx;
	uint32_t st_size;
	j2s_err_t rc;

	memset(ep, 0, sizeof(*ep));
	j2s_tls_clear_error();

	if (!ctx || !json || !struct_ptr) {
		ep->code = J2S_ERR_PARAM;
		j2s_tls_set_error(J2S_ERR_PARAM, ep);
		return J2S_ERR_PARAM;
	}
	/* len == 0 with a non-NULL json means "NUL-terminated C string" */
	if (len == 0)
		len = strlen(json);
	if (len > J2S_MAX_INPUT_SIZE) {
		ep->code = J2S_ERR_PARAM;
		snprintf(ep->msg, sizeof(ep->msg),
			 "JSON input exceeds %u bytes", J2S_MAX_INPUT_SIZE);
		j2s_tls_set_error(J2S_ERR_PARAM, ep);
		return J2S_ERR_PARAM;
	}

	rc = j2s_ensure_ready(ctx);
	if (rc != J2S_OK) {
		ep->code = rc;
		j2s_tls_set_error(rc, ep);
		return rc;
	}

	sidx = j2s_resolve_struct_index(ctx, struct_name);
	if (sidx < 0) {
		ep->code = J2S_ERR_PARSE;
		snprintf(ep->msg, sizeof(ep->msg), "unknown struct '%s'",
			 struct_name ? struct_name : "<root>");
		j2s_tls_set_error(J2S_ERR_PARSE, ep);
		return J2S_ERR_PARSE;
	}

	st_size = j2s_struct_backup_size(ctx, sidx);
	rt = j2s_rt_get_const(ctx);

	/* Fast DOM-bypassing streaming path when no `"@` keys are present */
	if (rt && rt->structs && !sp_has_quoted_at(json, len)) {
		if (full_reset) {
			staging = calloc(1u, st_size ? st_size : 1u);
			if (!staging) {
				ep->code = J2S_ERR_NOMEM;
				j2s_tls_set_error(J2S_ERR_NOMEM, ep);
				return J2S_ERR_NOMEM;
			}
			rc = j2s_txn_init(&txn, ctx, NULL, 0u);
			target_ptr = staging;
		} else {
			rc = j2s_txn_init(&txn, ctx, struct_ptr, st_size);
			target_ptr = struct_ptr;
		}
		if (rc != J2S_OK) {
			free(staging);
			ep->code = rc;
			j2s_tls_set_error(rc, ep);
			return rc;
		}

		rc = j2s_apply_str_stream(ctx, rt, sidx, json, len, target_ptr,
					  &txn, ep);
		if (rc == J2S_SP_FALLBACK_DOM) {
			j2s_txn_abort(&txn);
			free(staging);
			staging = NULL;
			target_ptr = struct_ptr;
			memset(ep, 0, sizeof(*ep));
			goto dom_fallback;
		}
		if (rc == J2S_OK && full_reset) {
			for (int c = ctx->structs[sidx].child_index; c >= 0;
			     c = ctx->objs[c].next_index) {
				rc = collect_existing_ptrs_view(
					ctx, view_from_obj(ctx, c), struct_ptr,
					1u, &txn);
				if (rc != J2S_OK)
					break;
			}
		}
		if (rc == J2S_OK) {
			rc = j2s_txn_commit(&txn);
			if (rc == J2S_OK && full_reset && st_size > 0)
				memcpy(struct_ptr, staging, st_size);
		} else {
			j2s_txn_abort(&txn);
		}

		free(staging);
		if (rc != J2S_OK) {
			ep->code = rc;
			j2s_tls_set_error(rc, ep);
		}
		return rc;
	}

dom_fallback:
	rc = j2s_json_parse(json, len, ctx_max_depth(ctx), &doc, ep);
	if (rc != J2S_OK) {
		j2s_tls_set_error(rc, ep);
		return rc;
	}

	if (j2s_json_doc_root(doc)->type != J2S_JSON_OBJ) {
		j2s_json_t *r = j2s_json_doc_root(doc);
		ep->code = J2S_ERR_TYPE;
		ep->offset = r->offset;
		ep->line = r->line;
		ep->col = r->col;
		snprintf(ep->msg, sizeof(ep->msg),
			 "root JSON value must be an object");
		j2s_json_free(doc);
		j2s_tls_set_error(J2S_ERR_TYPE, ep);
		return J2S_ERR_TYPE;
	}

	if (full_reset) {
		staging = calloc(1u, st_size ? st_size : 1u);
		if (!staging) {
			j2s_json_free(doc);
			ep->code = J2S_ERR_NOMEM;
			j2s_tls_set_error(J2S_ERR_NOMEM, ep);
			return J2S_ERR_NOMEM;
		}
		rc = j2s_txn_init(&txn, ctx, NULL, 0u);
		target_ptr = staging;
	} else {
		rc = j2s_txn_init(&txn, ctx, struct_ptr, st_size);
		target_ptr = struct_ptr;
	}
	if (rc != J2S_OK) {
		free(staging);
		j2s_json_free(doc);
		ep->code = rc;
		j2s_tls_set_error(rc, ep);
		return rc;
	}

	cs.ctx = ctx;
	cs.arena = j2s_json_doc_arena(doc);
	cs.txn = &txn;
	cs.err = ep;
	cs.max_depth = ctx_max_depth(ctx);
	cs.strict = ctx->strict_mode;
	cs.query = false;

	rc = conv_struct(&cs, j2s_json_doc_root(doc), sidx, target_ptr, 1u,
			 false);
	if (rc == J2S_OK && full_reset) {
		for (int c = ctx->structs[sidx].child_index; c >= 0;
		     c = ctx->objs[c].next_index) {
			rc = collect_existing_ptrs_view(
				ctx, view_from_obj(ctx, c), struct_ptr, 1u,
				&txn);
			if (rc != J2S_OK)
				break;
		}
	}
	if (rc == J2S_OK) {
		rc = j2s_txn_commit(&txn);
		if (rc == J2S_OK && full_reset && st_size > 0)
			memcpy(struct_ptr, staging, st_size);
	} else {
		j2s_txn_abort(&txn);
	}

	free(staging);
	j2s_json_free(doc);
	if (rc != J2S_OK) {
		ep->code = rc;
		j2s_tls_set_error(rc, ep);
	}
	return rc;
}

j2s_err_t j2s_apply_str_ex(j2s_ctx *ctx, const char *struct_name,
			   const char *json, size_t len, void *struct_ptr,
			   j2s_parse_err_t *err)
{
	return j2s_apply_str_internal(ctx, struct_name, json, len, struct_ptr,
				      false, err);
}

static j2s_err_t j2s_query_str_internal(const j2s_ctx *ctx,
					const char *struct_name,
					const char *query_json, size_t len,
					const void *struct_ptr,
					const j2s_dump_opts_t *opts,
					char **out_json, size_t *out_len,
					j2s_parse_err_t *err)
{
	j2s_parse_err_t local_err;
	j2s_parse_err_t *ep = err ? err : &local_err;
	j2s_json_doc_t *doc = NULL;
	j2s_conv_state_t cs;
	j2s_dump_opts_t eff_opts;
	int sidx;
	j2s_err_t rc;
	char *printed;

	memset(ep, 0, sizeof(*ep));
	j2s_tls_clear_error();
	if (out_json)
		*out_json = NULL;
	if (out_len)
		*out_len = 0;

	if (!ctx || !query_json || !struct_ptr || !out_json) {
		ep->code = J2S_ERR_PARAM;
		j2s_tls_set_error(J2S_ERR_PARAM, ep);
		return J2S_ERR_PARAM;
	}
	if ((ctx->num_obj > 0 && !ctx->objs) || !ctx->structs) {
		ep->code = J2S_ERR_SCHEMA;
		j2s_tls_set_error(J2S_ERR_SCHEMA, ep);
		return J2S_ERR_SCHEMA;
	}
	/* len == 0 with a non-NULL query_json means "NUL-terminated C string" */
	if (len == 0)
		len = strlen(query_json);

	sidx = j2s_resolve_struct_index(ctx, struct_name);
	if (sidx < 0) {
		ep->code = J2S_ERR_PARSE;
		j2s_tls_set_error(J2S_ERR_PARSE, ep);
		return J2S_ERR_PARSE;
	}

	rc = j2s_json_parse(query_json, len, ctx_max_depth(ctx), &doc, ep);
	if (rc != J2S_OK) {
		j2s_tls_set_error(rc, ep);
		return rc;
	}

	if (j2s_json_doc_root(doc)->type != J2S_JSON_OBJ) {
		j2s_json_t *r = j2s_json_doc_root(doc);
		ep->code = J2S_ERR_TYPE;
		ep->offset = r->offset;
		ep->line = r->line;
		ep->col = r->col;
		snprintf(ep->msg, sizeof(ep->msg),
			 "root JSON value must be an object");
		j2s_json_free(doc);
		j2s_tls_set_error(J2S_ERR_TYPE, ep);
		return J2S_ERR_TYPE;
	}

	cs.ctx = ctx;
	cs.arena = j2s_json_doc_arena(doc);
	cs.txn = NULL;
	cs.err = ep;
	cs.max_depth = ctx_max_depth(ctx);
	cs.strict = ctx->strict_mode;
	cs.query = true;

	rc = conv_struct(&cs, j2s_json_doc_root(doc), sidx,
			 (void *)(uintptr_t)struct_ptr, 1u, false);
	if (rc != J2S_OK) {
		j2s_json_free(doc);
		ep->code = rc;
		j2s_tls_set_error(rc, ep);
		return rc;
	}

	eff_opts = effective_dump_opts(ctx, opts);
	printed = j2s_json_print(j2s_json_doc_root(doc), eff_opts.pretty,
				 eff_opts.float_mode, out_len);
	j2s_json_free(doc);
	if (!printed) {
		ep->code = J2S_ERR_NOMEM;
		j2s_tls_set_error(J2S_ERR_NOMEM, ep);
		return J2S_ERR_NOMEM;
	}

	*out_json = printed;
	return J2S_OK;
}

j2s_err_t j2s_query_str(const j2s_ctx *ctx, const char *struct_name,
			const char *query_json, size_t len,
			const void *struct_ptr, char **out_json,
			size_t *out_len, j2s_parse_err_t *err)
{
	return j2s_query_str_internal(ctx, struct_name, query_json, len,
				      struct_ptr, NULL, out_json, out_len, err);
}

char *j2s_query_ex(const j2s_ctx *ctx, const char *query, size_t len,
		   const void *ptr, const j2s_dump_opts_t *opts,
		   j2s_parse_err_t *perr)
{
	char *out = NULL;

	if (j2s_query_str_internal(ctx, NULL, query, len, ptr, opts, &out, NULL,
				   perr) != J2S_OK)
		return NULL;
	return out;
}

/* =========================================================================
 * 5. Legacy Compatibility DOM Functions
 * ========================================================================= */

j2s_json_t *j2s_enums_to_json(const j2s_ctx *ctx)
{
	j2s_json_t *root;

	if (!ctx || ctx->num_enum <= 0 || !ctx->enums || !ctx->enum_values)
		return NULL;

	root = j2s_json_create_standalone(J2S_JSON_OBJ);
	if (!root)
		return NULL;

	for (int i = 0; i < ctx->num_enum; i++) {
		const j2s_enum *en = &ctx->enums[i];
		j2s_json_t *eobj =
			j2s_json_new_node(root->owned_arena, J2S_JSON_OBJ);
		if (!eobj) {
			j2s_json_node_free(root);
			return NULL;
		}
		for (int j = 0; j < en->num_value; j++) {
			const j2s_enum_value *ev =
				&ctx->enum_values[en->value_index + j];
			j2s_json_t *vnode = j2s_json_new_i64(root->owned_arena,
							     ev->value);
			if (!vnode || !j2s_json_obj_add(root->owned_arena, eobj,
							ev->name,
							strlen(ev->name),
							vnode)) {
				j2s_json_node_free(root);
				return NULL;
			}
		}
		if (!j2s_json_obj_add(root->owned_arena, root, en->name,
				      strlen(en->name), eobj)) {
			j2s_json_node_free(root);
			return NULL;
		}
	}
	return root;
}

j2s_json_t *j2s_struct_to_template_json(j2s_ctx *ctx, const char *name)
{
	j2s_json_t *holder, *res;
	int sidx;

	if (!ctx || j2s_ensure_ready(ctx) != J2S_OK)
		return NULL;
	sidx = j2s_resolve_struct_index(ctx, name);
	if (sidx < 0)
		return NULL;

	holder = j2s_json_create_standalone(J2S_JSON_NULL);
	if (!holder)
		return NULL;
	res = dom_from_struct(ctx, holder->owned_arena, sidx, NULL, true, 1u,
			      ctx_max_depth(ctx));
	if (!res) {
		j2s_json_node_free(holder);
		return NULL;
	}
	holder->owns_arena = false;
	res->owned_arena = holder->owned_arena;
	res->owns_arena = true;
	return res;
}

j2s_json_t *j2s_struct_to_json(j2s_ctx *ctx, const char *name, void *ptr)
{
	j2s_json_t *holder, *res;
	int sidx;

	if (!ctx || !ptr || j2s_ensure_ready(ctx) != J2S_OK)
		return NULL;
	sidx = j2s_resolve_struct_index(ctx, name);
	if (sidx < 0)
		return NULL;

	holder = j2s_json_create_standalone(J2S_JSON_NULL);
	if (!holder)
		return NULL;
	res = dom_from_struct(ctx, holder->owned_arena, sidx, ptr, false, 1u,
			      ctx_max_depth(ctx));
	if (!res) {
		j2s_json_node_free(holder);
		return NULL;
	}
	holder->owns_arena = false;
	res->owned_arena = holder->owned_arena;
	res->owns_arena = true;
	return res;
}

int j2s_json_to_struct(j2s_ctx *ctx, j2s_json_t *json, const char *name,
		       void *ptr)
{
	j2s_txn_t txn;
	j2s_conv_state_t cs;
	j2s_parse_err_t perr;
	int sidx;
	j2s_err_t rc;

	memset(&perr, 0, sizeof(perr));
	if (!ctx || !json || !ptr)
		return -1;
	if (j2s_ensure_ready(ctx) != J2S_OK)
		return -1;
	sidx = j2s_resolve_struct_index(ctx, name);
	if (sidx < 0)
		return -1;

	rc = j2s_txn_init(&txn, ctx, ptr, j2s_struct_backup_size(ctx, sidx));
	if (rc != J2S_OK)
		return -1;

	cs.ctx = ctx;
	cs.arena = json->owned_arena;
	cs.txn = &txn;
	cs.err = &perr;
	cs.max_depth = ctx_max_depth(ctx);
	cs.strict = ctx->strict_mode;
	cs.query = false;

	rc = conv_struct(&cs, json, sidx, ptr, 1u, false);
	if (rc == J2S_OK)
		rc = j2s_txn_commit(&txn);
	else
		j2s_txn_abort(&txn);
	if (rc != J2S_OK)
		j2s_tls_set_error(rc, &perr);
	return rc == J2S_OK ? 0 : -1;
}

int j2s_json_from_struct(j2s_ctx *ctx, j2s_json_t *json, const char *name,
			 void *ptr)
{
	j2s_conv_state_t cs;
	j2s_parse_err_t perr;
	int sidx;
	j2s_err_t rc;

	memset(&perr, 0, sizeof(perr));
	if (!ctx || !json || !ptr || !json->owned_arena)
		return -1;
	if (j2s_ensure_ready(ctx) != J2S_OK)
		return -1;
	sidx = j2s_resolve_struct_index(ctx, name);
	if (sidx < 0)
		return -1;

	cs.ctx = ctx;
	cs.arena = json->owned_arena;
	cs.txn = NULL;
	cs.err = &perr;
	cs.max_depth = ctx_max_depth(ctx);
	cs.strict = ctx->strict_mode;
	cs.query = true;

	rc = conv_struct(&cs, json, sidx, ptr, 1u, false);
	if (rc != J2S_OK)
		j2s_tls_set_error(rc, &perr);
	return rc == J2S_OK ? 0 : -1;
}

char *j2s_dump_structs(j2s_ctx *ctx, j2s_struct_info *info)
{
	j2s_dump_state_t st;
	j2s_buf_t buf;
	bool first = true;

	if (!ctx || !info || !info->name)
		return NULL;
	if (j2s_ensure_ready(ctx) != J2S_OK)
		return NULL;

	j2s_buf_init_cap(&buf, 256u);
	st.ctx = ctx;
	st.opts = effective_dump_opts(ctx, NULL);
	st.max_depth = ctx_max_depth(ctx);
	st.is_template = false;
	st.buf = &buf;

	if (!j2s_buf_raw_putc(&buf, '{')) {
		j2s_buf_free(&buf);
		return NULL;
	}

	for (; info->name; info++) {
		int sidx = j2s_resolve_struct_index(ctx, info->name);
		if (sidx < 0 || !info->ptr)
			continue;
		if (emit_obj_key(&buf, st.opts.pretty, 1u, &first, NULL,
				 info->name, strlen(info->name)) != J2S_OK) {
			j2s_buf_free(&buf);
			return NULL;
		}
		if (dump_struct_stream(&st, sidx, info->ptr, 1u, 1u, false) !=
		    J2S_OK) {
			j2s_buf_free(&buf);
			return NULL;
		}
	}

	if (st.opts.dump_enums && ctx->num_enum > 0) {
		if (emit_obj_key(&buf, st.opts.pretty, 1u, &first, NULL,
				 "@enum", 5u) != J2S_OK ||
		    !dump_enums_object_stream(ctx, st.opts.pretty, 1u, &buf)) {
			j2s_buf_free(&buf);
			return NULL;
		}
	}

	if (!first && st.opts.pretty && !j2s_buf_raw_putc(&buf, '\n')) {
		j2s_buf_free(&buf);
		return NULL;
	}
	if (!j2s_buf_raw_putc(&buf, '}')) {
		j2s_buf_free(&buf);
		return NULL;
	}
	if (buf.data)
		buf.data[buf.len] = '\0';
	return j2s_buf_steal(&buf, NULL);
}

/* =========================================================================
 * 6. Binary Struct Cache Stream Format ("J2S2", version 3)
 *
 * Grammar:
 *   j2s_cache_stream_hdr_t {
 *     uint32_t magic = 0x3253324Au ("J2S2");
 *     uint32_t version = 3;
 *     uint32_t schema_magic;         // == (uint32_t)ctx->magic
 *     uint8_t  endian;               // 1 = little, 2 = big
 *     uint8_t  ptr_size;             // (uint8_t)sizeof(void *)
 *     uint16_t reserved;             // 0
 *     char     struct_name[64];
 *     uint32_t root_size;            // == j2s_struct_size(ctx, struct_idx)
 *     uint32_t record_count;         // <= 65536
 *     uint64_t total_payload_bytes;  // <= 64 MiB
 *   }
 *   uint8_t root_image[root_size];   // scalar/fixed-array image (ptrs zeroed)
 *   j2s_cache_rec_hdr_t + payload[byte_len] * record_count (DFS pointer order)
 * ========================================================================= */

#define J2S_CACHE_STREAM_MAGIC 0x3253324Au /* "J2S2" */
#define J2S_CACHE_STREAM_VER   3u

static inline uint8_t j2s_host_endian(void)
{
	const uint16_t x = 0x0102u;
	return (*(const uint8_t *)&x == 0x02u) ? 1u : 2u;
}

typedef struct {
	uint32_t magic;
	uint32_t version;
	uint32_t schema_magic;
	uint8_t endian;
	uint8_t ptr_size;
	uint16_t reserved;
	char struct_name[J2S_MAX_NAME];
	uint32_t root_size;
	uint32_t record_count;
	uint64_t total_payload_bytes;
} j2s_cache_stream_hdr_t;

typedef struct {
	char name[J2S_MAX_NAME];
	uint8_t is_null;
	uint8_t flags;
	uint16_t reserved;
	uint32_t elem_count;
	uint32_t byte_len;
} j2s_cache_rec_hdr_t;

j2s_err_t j2s_write_all_fd(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t left = len;

	while (left > 0) {
		ssize_t w = write(fd, p, left);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return J2S_ERR_IO;
		}
		if (w == 0)
			return J2S_ERR_IO;
		p += (size_t)w;
		left -= (size_t)w;
	}
	return J2S_OK;
}

j2s_err_t j2s_read_exact_fd(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t left = len;

	while (left > 0) {
		ssize_t r = read(fd, p, left);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return J2S_ERR_IO;
		}
		if (r == 0)
			return J2S_ERR_CACHE; /* Premature EOF / truncated */
		p += (size_t)r;
		left -= (size_t)r;
	}
	return J2S_OK;
}

static void zero_pointer_slots_view(const j2s_ctx *ctx, j2s_view_t v,
				    void *base, uint16_t depth)
{
	if (!base || depth > J2S_MAX_MAX_DEPTH)
		return;

	if (J2S_IS_SIMPLE_STRING(&v)) {
		if (v.flags == J2S_FLAG_POINTER)
			*(void **)((uint8_t *)base + v.offset) = NULL;
		return;
	}
	if (J2S_IS_ARRAY(&v)) {
		j2s_view_t inner;
		if (v.type != J2S_TYPE_STRUCT && v.type != J2S_TYPE_STRING)
			return;
		inner = view_peel_array(v);
		for (uint32_t i = 0; i < v.num_elem; i++) {
			j2s_view_t ev = inner;
			ev.offset = v.offset + i * v.elem_size;
			zero_pointer_slots_view(ctx, ev, base,
						(uint16_t)(depth + 1u));
		}
		return;
	}
	if (J2S_IS_POINTER(&v)) {
		*(void **)((uint8_t *)base + v.offset) = NULL;
		return;
	}
	if (v.type == J2S_TYPE_STRUCT && v.struct_index >= 0 &&
	    v.struct_index < ctx->num_struct) {
		uint8_t *sub = (uint8_t *)base + v.offset;
		for (int c = ctx->structs[v.struct_index].child_index; c >= 0;
		     c = ctx->objs[c].next_index) {
			zero_pointer_slots_view(ctx, view_from_obj(ctx, c), sub,
						(uint16_t)(depth + 1u));
		}
	}
}

static void zero_pointer_slots_struct(const j2s_ctx *ctx, int struct_index,
				      void *base)
{
	if (!ctx || !base || struct_index < 0 ||
	    struct_index >= ctx->num_struct)
		return;
	for (int c = ctx->structs[struct_index].child_index; c >= 0;
	     c = ctx->objs[c].next_index) {
		zero_pointer_slots_view(ctx, view_from_obj(ctx, c), base, 1u);
	}
}

typedef struct {
	const j2s_ctx *ctx;
	uint16_t max_depth;
	bool dry_run;
	int fd;
	uint32_t rec_count;
	uint64_t payload_bytes;
} j2s_cache_wstate_t;

static j2s_err_t cache_emit_struct(j2s_cache_wstate_t *ws, int struct_index,
				   const void *base, uint16_t depth);

static j2s_err_t cache_emit_record(j2s_cache_wstate_t *ws, const char *name,
				   uint8_t flags, bool is_null,
				   uint32_t elem_count, const void *payload,
				   uint32_t byte_len, j2s_view_t sanitize_v,
				   bool need_sanitize)
{
	j2s_cache_rec_hdr_t rh;

	if (ws->rec_count >= J2S_CACHE_MAX_RECORDS)
		return J2S_ERR_RANGE;
	if (byte_len > J2S_CACHE_MAX_BYTES ||
	    ws->payload_bytes + byte_len > J2S_CACHE_MAX_BYTES)
		return J2S_ERR_RANGE;

	ws->rec_count++;
	ws->payload_bytes += byte_len;
	if (ws->dry_run)
		return J2S_OK;

	memset(&rh, 0, sizeof(rh));
	snprintf(rh.name, sizeof(rh.name), "%s", name);
	rh.is_null = is_null ? 1u : 0u;
	rh.flags = flags;
	rh.elem_count = elem_count;
	rh.byte_len = byte_len;

	if (j2s_write_all_fd(ws->fd, &rh, sizeof(rh)) != J2S_OK)
		return J2S_ERR_IO;
	if (byte_len == 0)
		return J2S_OK;

	if (!need_sanitize)
		return j2s_write_all_fd(ws->fd, payload, byte_len);

	{
		void *clean = malloc(byte_len);
		j2s_err_t rc;
		if (!clean)
			return J2S_ERR_NOMEM;
		memcpy(clean, payload, byte_len);
		zero_pointer_slots_view(ws->ctx, sanitize_v, clean, 1u);
		rc = j2s_write_all_fd(ws->fd, clean, byte_len);
		free(clean);
		return rc;
	}
}

static j2s_err_t cache_emit_view(j2s_cache_wstate_t *ws, j2s_view_t v,
				 const void *base, uint16_t depth)
{
	if (depth > ws->max_depth)
		return J2S_ERR_DEPTH;

	if (J2S_IS_SIMPLE_STRING(&v)) {
		if (v.flags == J2S_FLAG_POINTER) {
			const char *s = *(const char *const *)((
				const uint8_t *)base + v.offset);
			if (!s) {
				j2s_view_t dummy = v;
				return cache_emit_record(ws, v.name, v.flags,
							 true, 0u, NULL, 0u,
							 dummy, false);
			} else {
				size_t slen = strlen(s) + 1u;
				j2s_view_t dummy = v;
				if (slen > J2S_CACHE_MAX_BYTES)
					return J2S_ERR_RANGE;
				return cache_emit_record(
					ws, v.name, v.flags, false, 1u, s,
					(uint32_t)slen, dummy, false);
			}
		}
		return J2S_OK;
	}

	if (J2S_IS_ARRAY(&v)) {
		j2s_view_t inner;
		if (v.type != J2S_TYPE_STRUCT && v.type != J2S_TYPE_STRING)
			return J2S_OK;
		inner = view_peel_array(v);
		for (uint32_t i = 0; i < v.num_elem; i++) {
			j2s_view_t ev = inner;
			j2s_err_t rc;
			ev.offset = v.offset + i * v.elem_size;
			rc = cache_emit_view(ws, ev, base,
					     (uint16_t)(depth + 1u));
			if (rc != J2S_OK)
				return rc;
		}
		return J2S_OK;
	}

	if (J2S_IS_POINTER(&v)) {
		const void *target =
			*(const void *const *)((const uint8_t *)base +
					       v.offset);
		int64_t len = read_len_member(ws->ctx, v.len_index, base);
		j2s_view_t peeled;
		uint64_t blen;
		bool has_child_ptrs;
		j2s_err_t rc;

		if (v.len_index < 0 || v.len_index >= ws->ctx->num_obj)
			return J2S_ERR_SCHEMA;
		if (len <= 0 || !target) {
			return cache_emit_record(ws, v.name, v.flags,
						 target == NULL, 0u, NULL, 0u,
						 v, false);
		}
		if ((uint64_t)len > UINT32_MAX)
			return J2S_ERR_RANGE;
		blen = (uint64_t)len * (uint64_t)v.elem_size;
		if (blen > J2S_CACHE_MAX_BYTES)
			return J2S_ERR_RANGE;

		peeled = view_peel_dynamic(v, (uint32_t)len);
		has_child_ptrs = (v.type == J2S_TYPE_STRUCT) ||
				 ((v.flags & J2S_FLAG_DEP_POINTER) != 0);

		rc = cache_emit_record(ws, v.name, v.flags, false,
				       (uint32_t)len, target, (uint32_t)blen,
				       peeled, has_child_ptrs);
		if (rc != J2S_OK)
			return rc;
		return cache_emit_view(ws, peeled, target,
				       (uint16_t)(depth + 1u));
	}

	if (v.type == J2S_TYPE_STRUCT)
		return cache_emit_struct(ws, v.struct_index,
					 (const uint8_t *)base + v.offset,
					 (uint16_t)(depth + 1u));

	return J2S_OK;
}

static j2s_err_t cache_emit_struct(j2s_cache_wstate_t *ws, int struct_index,
				   const void *base, uint16_t depth)
{
	if (struct_index < 0 || struct_index >= ws->ctx->num_struct)
		return J2S_ERR_SCHEMA;
	if (depth > ws->max_depth)
		return J2S_ERR_DEPTH;

	for (int c = ws->ctx->structs[struct_index].child_index; c >= 0;
	     c = ws->ctx->objs[c].next_index) {
		j2s_err_t rc = cache_emit_view(
			ws, view_from_obj(ws->ctx, c), base, depth);
		if (rc != J2S_OK)
			return rc;
	}
	return J2S_OK;
}

static j2s_err_t j2s_pwrite_all_fd(int fd, const void *buf, size_t len,
				   off_t offset)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t left = len;
	off_t off = offset;

	while (left > 0) {
		ssize_t w = pwrite(fd, p, left, off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return J2S_ERR_IO;
		}
		if (w == 0)
			return J2S_ERR_IO;
		p += (size_t)w;
		left -= (size_t)w;
		off += w;
	}
	return J2S_OK;
}

j2s_err_t j2s_cache_write_fd(const j2s_ctx *ctx, int struct_index, int fd,
			     const void *ptr)
{
	j2s_cache_wstate_t ws;
	j2s_cache_stream_hdr_t sh;
	uint32_t root_size;
	void *root_img = NULL;
	off_t hdr_off;
	int fl;
	j2s_err_t rc;

	if (!ctx || !ptr || fd < 0 || struct_index < 0 ||
	    struct_index >= ctx->num_struct)
		return J2S_ERR_PARAM;

	root_size = j2s_compute_struct_size_raw(ctx, struct_index);
	if (root_size == 0 || root_size > J2S_CACHE_MAX_BYTES)
		return J2S_ERR_SCHEMA;

	memset(&sh, 0, sizeof(sh));
	sh.magic = J2S_CACHE_STREAM_MAGIC;
	sh.version = J2S_CACHE_STREAM_VER;
	sh.schema_magic = j2s_effective_schema_magic(ctx);
	sh.endian = j2s_host_endian();
	sh.ptr_size = (uint8_t)sizeof(void *);
	snprintf(sh.struct_name, sizeof(sh.struct_name), "%s",
		 ctx->structs[struct_index].name);
	sh.root_size = root_size;

	memset(&ws, 0, sizeof(ws));
	ws.ctx = ctx;
	ws.max_depth = ctx_max_depth(ctx);
	ws.fd = fd;

	/* Single-pass write + pwrite header backfill on seekable non-append fds */
	fl = fcntl(fd, F_GETFL);
	hdr_off = (fl >= 0 && (fl & O_APPEND) == 0) ? lseek(fd, 0, SEEK_CUR)
						    : (off_t)-1;
	if (hdr_off >= 0) {
		rc = j2s_write_all_fd(fd, &sh, sizeof(sh));
		if (rc != J2S_OK)
			return rc;

		root_img = malloc(root_size);
		if (!root_img)
			return J2S_ERR_NOMEM;
		memcpy(root_img, ptr, root_size);
		zero_pointer_slots_struct(ctx, struct_index, root_img);
		rc = j2s_write_all_fd(fd, root_img, root_size);
		free(root_img);
		if (rc != J2S_OK)
			return rc;

		ws.dry_run = false;
		rc = cache_emit_struct(&ws, struct_index, ptr, 1u);
		if (rc != J2S_OK)
			return rc;

		sh.record_count = ws.rec_count;
		sh.total_payload_bytes = ws.payload_bytes;
		return j2s_pwrite_all_fd(fd, &sh, sizeof(sh), hdr_off);
	}

	/* Non-seekable fd fallback: Pass 1 dry-run + Pass 2 stream write */
	ws.dry_run = true;
	rc = cache_emit_struct(&ws, struct_index, ptr, 1u);
	if (rc != J2S_OK)
		return rc;

	sh.record_count = ws.rec_count;
	sh.total_payload_bytes = ws.payload_bytes;
	rc = j2s_write_all_fd(fd, &sh, sizeof(sh));
	if (rc != J2S_OK)
		return rc;

	root_img = malloc(root_size);
	if (!root_img)
		return J2S_ERR_NOMEM;
	memcpy(root_img, ptr, root_size);
	zero_pointer_slots_struct(ctx, struct_index, root_img);
	rc = j2s_write_all_fd(fd, root_img, root_size);
	free(root_img);
	if (rc != J2S_OK)
		return rc;

	ws.dry_run = false;
	ws.rec_count = 0;
	ws.payload_bytes = 0;
	return cache_emit_struct(&ws, struct_index, ptr, 1u);
}

typedef struct {
	const j2s_ctx *ctx;
	j2s_txn_t *txn;
	int fd;
	uint16_t max_depth;
	uint32_t expected_records;
	uint32_t consumed_records;
	uint64_t expected_bytes;
	uint64_t consumed_bytes;
} j2s_cache_rstate_t;

static j2s_err_t cache_restore_struct(j2s_cache_rstate_t *rs, int struct_index,
				      void *base, uint16_t depth);

static j2s_err_t cache_read_one_record(j2s_cache_rstate_t *rs,
				       const char *expected_name,
				       uint8_t expected_flags,
				       j2s_cache_rec_hdr_t *out_hdr)
{
	j2s_err_t rc;

	if (rs->consumed_records >= rs->expected_records)
		return J2S_ERR_CACHE;
	rc = j2s_read_exact_fd(rs->fd, out_hdr, sizeof(*out_hdr));
	if (rc != J2S_OK)
		return rc;

	out_hdr->name[J2S_MAX_NAME - 1] = '\0';
	/* Exact member name match */
	if (strncmp(out_hdr->name, expected_name, J2S_MAX_NAME) != 0 ||
	    out_hdr->flags != expected_flags || out_hdr->is_null > 1u)
		return J2S_ERR_CACHE;

	if (out_hdr->is_null && out_hdr->byte_len != 0)
		return J2S_ERR_CACHE;
	if (out_hdr->byte_len > J2S_CACHE_MAX_BYTES ||
	    rs->consumed_bytes + out_hdr->byte_len > rs->expected_bytes)
		return J2S_ERR_CACHE;

	rs->consumed_records++;
	rs->consumed_bytes += out_hdr->byte_len;
	return J2S_OK;
}

static j2s_err_t cache_restore_view(j2s_cache_rstate_t *rs, j2s_view_t v,
				    void *base, uint16_t depth)
{
	if (depth > rs->max_depth)
		return J2S_ERR_DEPTH;

	if (J2S_IS_SIMPLE_STRING(&v)) {
		if (v.flags == J2S_FLAG_POINTER) {
			j2s_cache_rec_hdr_t rh;
			void **pslot = (void **)((uint8_t *)base + v.offset);
			char *sbuf;
			j2s_err_t rc = cache_read_one_record(rs, v.name,
							     v.flags, &rh);
			if (rc != J2S_OK)
				return rc;
			if (rh.is_null) {
				*pslot = NULL;
				return J2S_OK;
			}
			if (rh.byte_len == 0 || rh.elem_count != 1u)
				return J2S_ERR_CACHE;
			sbuf = (char *)j2s_txn_alloc(rs->txn, rh.byte_len, &rc);
			if (!sbuf)
				return rc;
			rc = j2s_read_exact_fd(rs->fd, sbuf, rh.byte_len);
			if (rc != J2S_OK)
				return rc;
			sbuf[rh.byte_len - 1u] = '\0';
			*pslot = sbuf;
		} else {
			/* Ensure fixed char[N] loaded in root_image is NUL-safe */
			if (v.num_elem > 0)
				((char *)base + v.offset)[v.num_elem - 1u] =
					'\0';
		}
		return J2S_OK;
	}

	if (J2S_IS_ARRAY(&v)) {
		j2s_view_t inner = view_peel_array(v);
		if (v.type != J2S_TYPE_STRUCT && v.type != J2S_TYPE_STRING)
			return J2S_OK;
		for (uint32_t i = 0; i < v.num_elem; i++) {
			j2s_view_t ev = inner;
			j2s_err_t rc;
			ev.offset = v.offset + i * v.elem_size;
			rc = cache_restore_view(rs, ev, base,
						(uint16_t)(depth + 1u));
			if (rc != J2S_OK)
				return rc;
		}
		return J2S_OK;
	}

	if (J2S_IS_POINTER(&v)) {
		j2s_cache_rec_hdr_t rh;
		void **pslot = (void **)((uint8_t *)base + v.offset);
		int64_t img_len;
		j2s_view_t peeled;
		void *blk;
		j2s_err_t rc;

		if (v.len_index < 0 || v.len_index >= rs->ctx->num_obj)
			return J2S_ERR_SCHEMA;

		rc = cache_read_one_record(rs, v.name, v.flags, &rh);
		if (rc != J2S_OK)
			return rc;

		img_len = read_len_member(rs->ctx, v.len_index, base);
		if (img_len < 0 || (uint64_t)img_len > UINT32_MAX)
			return J2S_ERR_CACHE;

		if (rh.is_null || rh.elem_count == 0) {
			if (rh.byte_len != 0)
				return J2S_ERR_CACHE;
			if (!rh.is_null && img_len != 0)
				return J2S_ERR_CACHE;
			*pslot = NULL;
			if (rh.is_null) {
				rc = write_len_member(rs->ctx, v.len_index,
						      base, 0);
				if (rc != J2S_OK)
					return rc;
			}
			return J2S_OK;
		}

		if ((uint64_t)rh.elem_count != (uint64_t)img_len)
			return J2S_ERR_CACHE;
		if ((uint64_t)rh.elem_count * (uint64_t)v.elem_size !=
		    (uint64_t)rh.byte_len)
			return J2S_ERR_CACHE;

		blk = j2s_txn_alloc(rs->txn, rh.byte_len, &rc);
		if (!blk)
			return rc;
		rc = j2s_read_exact_fd(rs->fd, blk, rh.byte_len);
		if (rc != J2S_OK)
			return rc;

		peeled = view_peel_dynamic(v, rh.elem_count);
		zero_pointer_slots_view(rs->ctx, peeled, blk, 1u);
		*pslot = blk;
		return cache_restore_view(rs, peeled, blk,
					  (uint16_t)(depth + 1u));
	}

	if (v.type == J2S_TYPE_STRUCT)
		return cache_restore_struct(rs, v.struct_index,
					    (uint8_t *)base + v.offset,
					    (uint16_t)(depth + 1u));

	return J2S_OK;
}

static j2s_err_t cache_restore_struct(j2s_cache_rstate_t *rs, int struct_index,
				      void *base, uint16_t depth)
{
	if (struct_index < 0 || struct_index >= rs->ctx->num_struct)
		return J2S_ERR_SCHEMA;
	if (depth > rs->max_depth)
		return J2S_ERR_DEPTH;

	for (int c = rs->ctx->structs[struct_index].child_index; c >= 0;
	     c = rs->ctx->objs[c].next_index) {
		j2s_err_t rc = cache_restore_view(
			rs, view_from_obj(rs->ctx, c), base, depth);
		if (rc != J2S_OK)
			return rc;
	}
	return J2S_OK;
}

j2s_err_t j2s_cache_read_fd(j2s_ctx *ctx, int struct_index, int fd, void *ptr,
			    uint64_t max_budget)
{
	j2s_cache_stream_hdr_t sh;
	j2s_cache_rstate_t rs;
	j2s_txn_t txn;
	uint32_t expected_root_size;
	uint64_t min_stream_bytes;
	void *staging = NULL;
	j2s_err_t rc;

	if (!ctx || !ptr || fd < 0)
		return J2S_ERR_PARAM;
	rc = j2s_ensure_ready(ctx);
	if (rc != J2S_OK)
		return rc;
	if (struct_index < 0 || struct_index >= ctx->num_struct)
		return J2S_ERR_PARSE;

	expected_root_size = (uint32_t)j2s_struct_size(ctx, struct_index);
	if (expected_root_size == 0)
		return J2S_ERR_SCHEMA;

	rc = j2s_read_exact_fd(fd, &sh, sizeof(sh));
	if (rc != J2S_OK)
		return rc;

	sh.struct_name[J2S_MAX_NAME - 1] = '\0';
	if (sh.magic != J2S_CACHE_STREAM_MAGIC ||
	    sh.version != J2S_CACHE_STREAM_VER ||
	    sh.schema_magic != j2s_effective_schema_magic(ctx) ||
	    sh.endian != j2s_host_endian() ||
	    sh.ptr_size != (uint8_t)sizeof(void *) ||
	    strcmp(sh.struct_name, ctx->structs[struct_index].name) != 0 ||
	    sh.root_size != expected_root_size ||
	    sh.record_count > J2S_CACHE_MAX_RECORDS ||
	    sh.total_payload_bytes > J2S_CACHE_MAX_BYTES)
		return J2S_ERR_CACHE;

	min_stream_bytes = (uint64_t)sizeof(sh) + (uint64_t)sh.root_size +
			   (uint64_t)sh.record_count *
				   (uint64_t)sizeof(j2s_cache_rec_hdr_t) +
			   sh.total_payload_bytes;
	if (max_budget > 0 && min_stream_bytes > max_budget)
		return J2S_ERR_CACHE;

	/* Stage into temporary buffer so dst_ptr is untouched on error */
	staging = calloc(1u, expected_root_size);
	if (!staging)
		return J2S_ERR_NOMEM;

	rc = j2s_txn_init(&txn, ctx, NULL, 0u);
	if (rc != J2S_OK) {
		free(staging);
		return rc;
	}

	rc = j2s_read_exact_fd(fd, staging, expected_root_size);
	if (rc != J2S_OK)
		goto fail;

	/* Defensively zero all pointer slots before restoring records */
	zero_pointer_slots_struct(ctx, struct_index, staging);

	memset(&rs, 0, sizeof(rs));
	rs.ctx = ctx;
	rs.txn = &txn;
	rs.fd = fd;
	rs.max_depth = ctx_max_depth(ctx);
	rs.expected_records = sh.record_count;
	rs.expected_bytes = sh.total_payload_bytes;

	rc = cache_restore_struct(&rs, struct_index, staging, 1u);
	if (rc != J2S_OK)
		goto fail;

	if (rs.consumed_records != rs.expected_records ||
	    rs.consumed_bytes != rs.expected_bytes) {
		rc = J2S_ERR_CACHE;
		goto fail;
	}

	/* Collect previously-tracked pointers in target ptr for atomic retire */
	for (int c = ctx->structs[struct_index].child_index; c >= 0;
	     c = ctx->objs[c].next_index) {
		rc = collect_existing_ptrs_view(ctx, view_from_obj(ctx, c), ptr,
						1u, &txn);
		if (rc != J2S_OK)
			goto fail;
	}

	rc = j2s_txn_commit(&txn);
	if (rc != J2S_OK) {
		free(staging);
		return rc;
	}

	memcpy(ptr, staging, expected_root_size);
	free(staging);
	return J2S_OK;

fail:
	j2s_txn_abort(&txn);
	free(staging);
	return rc;
}

void j2s_struct_to_cache(j2s_ctx *ctx, const char *name, int fd, void *ptr)
{
	int sidx;
	j2s_err_t rc;

	if (!ctx || !ptr || fd < 0) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return;
	}
	if (j2s_ensure_ready(ctx) != J2S_OK)
		return;
	sidx = j2s_resolve_struct_index(ctx, name);
	rc = j2s_cache_write_fd(ctx, sidx, fd, ptr);
	if (rc != J2S_OK)
		j2s_tls_set_error(rc, NULL);
}

int j2s_struct_from_cache(j2s_ctx *ctx, const char *name, int fd, void *ptr)
{
	int sidx;
	struct stat st;
	uint64_t budget = 0;
	j2s_err_t rc;

	if (!ctx || !ptr || fd < 0) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return -1;
	}
	if (j2s_ensure_ready(ctx) != J2S_OK)
		return -1;
	sidx = j2s_resolve_struct_index(ctx, name);
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
		off_t cur = lseek(fd, 0, SEEK_CUR);
		if (cur >= 0 && st.st_size >= cur)
			budget = (uint64_t)(st.st_size - cur);
	}
	rc = j2s_cache_read_fd(ctx, sidx, fd, ptr, budget);
	if (rc != J2S_OK) {
		j2s_tls_set_error(rc, NULL);
		return -1;
	}
	return 0;
}
