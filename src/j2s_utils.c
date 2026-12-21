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
#include <pthread.h>
#include <stdarg.h>
#include <string.h>

/* Route library diagnostics through configurable log handler */
#undef DBG
#undef INFO
#undef WARN
#undef ERR
#define DBG(...)  j2s_log_emit(J2S_LOG_DEBUG, __FILE__, __LINE__, __func__, __VA_ARGS__)
#define INFO(...) j2s_log_emit(J2S_LOG_INFO,  __FILE__, __LINE__, __func__, __VA_ARGS__)
#define WARN(...) j2s_log_emit(J2S_LOG_WARN,  __FILE__, __LINE__, __func__, __VA_ARGS__)
#define ERR(...)  j2s_log_emit(J2S_LOG_ERROR, __FILE__, __LINE__, __func__, __VA_ARGS__)

#if !defined(J2S_LIB_ONLY) && defined(__has_include)
#if __has_include("j2s_generated.h")
#define J2S_HAVE_EMBEDDED_GENERATED_H 1
/* The generated header pulls in the application's own input header,
 * whose helper objects (descriptor instances, template arrays) are
 * referenced by the application TU only.  Silence the resulting
 * unused-variable diagnostics for this include. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "j2s_generated.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#endif
#endif

#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <sys/stat.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

/* =========================================================================
 * 1. Thread-Local Error Storage (TSan-clean on const ctx)
 * ========================================================================= */

static _Thread_local j2s_err_t tls_last_err = J2S_OK;
static _Thread_local j2s_parse_err_t tls_last_parse_err;

void j2s_tls_clear_error(void)
{
	tls_last_err = J2S_OK;
	memset(&tls_last_parse_err, 0, sizeof(tls_last_parse_err));
}

void j2s_tls_set_error(j2s_err_t code, const j2s_parse_err_t *perr)
{
	tls_last_err = code;
	if (perr) {
		tls_last_parse_err = *perr;
		tls_last_parse_err.code = code;
	} else {
		memset(&tls_last_parse_err, 0, sizeof(tls_last_parse_err));
		tls_last_parse_err.code = code;
	}
}

j2s_err_t j2s_last_error(const j2s_ctx *ctx)
{
	(void)ctx;
	return tls_last_err;
}

const j2s_parse_err_t *j2s_last_parse_error(const j2s_ctx *ctx)
{
	(void)ctx;
	return &tls_last_parse_err;
}

const char *j2s_strerror(j2s_err_t err)
{
	switch (err) {
	case J2S_OK:		return "success";
	case J2S_ERR_PARAM:	return "invalid parameter";
	case J2S_ERR_PARSE:	return "JSON parse or lookup error";
	case J2S_ERR_IO:	return "I/O failure";
	case J2S_ERR_NOMEM:	return "out of memory";
	case J2S_ERR_DEPTH:	return "maximum nesting depth exceeded";
	case J2S_ERR_SCHEMA:	return "invalid or cyclic descriptor schema";
	case J2S_ERR_RANGE:	return "value or index out of range";
	case J2S_ERR_CACHE:	return "invalid or corrupted struct cache";
	case J2S_ERR_TYPE:	return "incompatible JSON value type";
	case J2S_ERR_ALIAS:	return "duplicate pointer ownership alias";
	default:		return "unknown error";
	}
}

void j2s_free_str(char *str)
{
	free(str);
}

/* =========================================================================
 * 1b. Configurable Thread-Safe Diagnostic Logger
 * ========================================================================= */

static _Atomic(int) g_log_min_level = (int)J2S_LOG_WARN;
static _Atomic(int) g_log_level_explicit = 0;
static atomic_flag g_log_lock = ATOMIC_FLAG_INIT;
static j2s_log_fn g_log_fn = NULL;
static void *g_log_user = NULL;
static pthread_once_t g_debug_env_once = PTHREAD_ONCE_INIT;
static bool g_debug_env_enabled = false;

static void init_debug_env(void)
{
	g_debug_env_enabled = (getenv("J2S_DEBUG") != NULL);
}

static inline void log_spin_lock(void)
{
	unsigned spins = 0;

	while (atomic_flag_test_and_set_explicit(&g_log_lock,
						 memory_order_acquire)) {
		if (++spins >= 64u) {
			spins = 0;
			sched_yield();
		}
	}
}

static inline void log_spin_unlock(void)
{
	atomic_flag_clear_explicit(&g_log_lock, memory_order_release);
}

void j2s_set_log_handler(j2s_log_fn fn, void *user)
{
	log_spin_lock();
	g_log_fn = fn;
	g_log_user = user;
	log_spin_unlock();
}

void j2s_set_log_level(j2s_log_level_t min_level)
{
	int lvl = (int)min_level;

	if (lvl < (int)J2S_LOG_DEBUG)
		lvl = (int)J2S_LOG_DEBUG;
	if (lvl > (int)J2S_LOG_NONE)
		lvl = (int)J2S_LOG_NONE;
	atomic_store_explicit(&g_log_level_explicit, 1, memory_order_relaxed);
	atomic_store_explicit(&g_log_min_level, lvl, memory_order_relaxed);
}

void j2s_log_emit(j2s_log_level_t level, const char *file, int line,
		  const char *func, const char *fmt, ...)
{
	int min_lvl = atomic_load_explicit(&g_log_min_level,
					   memory_order_relaxed);
	j2s_log_fn fn;
	void *user;
	char msg[256];
	va_list ap;

	if ((int)level < min_lvl) {
		if (level == J2S_LOG_DEBUG &&
		    atomic_load_explicit(&g_log_level_explicit,
					 memory_order_relaxed) == 0) {
			pthread_once(&g_debug_env_once, init_debug_env);
			if (!g_debug_env_enabled)
				return;
		} else {
			return;
		}
	}

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	log_spin_lock();
	fn = g_log_fn;
	user = g_log_user;
	log_spin_unlock();

	if (fn) {
		fn(user, level, file, line, func, msg);
	} else {
		static const char lvl_chars[] = { 'D', 'I', 'W', 'E', 'N' };
		char ch = ((unsigned)level < sizeof(lvl_chars))
				  ? lvl_chars[(unsigned)level]
				  : '?';
		fprintf(stderr, "%c: %s(%d) [%s]: %s", ch, file, line, func,
			msg);
	}
}

/* =========================================================================
 * 2. Schema Validator & Eager O(1) Runtime Index Builder
 * ========================================================================= */

static uint32_t next_pow2(uint32_t n)
{
	uint32_t cap = 8u;

	if (n > (1u << 31))
		return 0u;
	while (cap < n)
		cap <<= 1;
	return cap;
}

static bool valid_schema_name(const char *name)
{
	return name != NULL && name[0] != '\0' &&
	       strnlen(name, J2S_MAX_NAME) < J2S_MAX_NAME;
}

static uint32_t expected_scalar_size(uint8_t type)
{
	switch (type) {
	case J2S_TYPE_INT_8:	return (uint32_t)sizeof(int8_t);
	case J2S_TYPE_UINT_8:	return (uint32_t)sizeof(uint8_t);
	case J2S_TYPE_INT_16:	return (uint32_t)sizeof(int16_t);
	case J2S_TYPE_UINT_16:	return (uint32_t)sizeof(uint16_t);
	case J2S_TYPE_INT_32:	return (uint32_t)sizeof(int32_t);
	case J2S_TYPE_UINT_32:	return (uint32_t)sizeof(uint32_t);
	case J2S_TYPE_INT_64:	return (uint32_t)sizeof(int64_t);
	case J2S_TYPE_UINT_64:	return (uint32_t)sizeof(uint64_t);
	case J2S_TYPE_FLOAT:	return (uint32_t)sizeof(float);
	case J2S_TYPE_DOUBLE:	return (uint32_t)sizeof(double);
	case J2S_TYPE_BOOL:	return (uint32_t)sizeof(bool);
	case J2S_TYPE_STRING:	return 1u;
	default:		return 0u;
	}
}

static bool is_valid_flag_combo(uint8_t type, uint8_t flags)
{
	const uint8_t all_known =
		(uint8_t)(J2S_FLAG_ARRAY | J2S_FLAG_POINTER |
			  J2S_FLAG_DEP_ARRAY | J2S_FLAG_DEP_POINTER |
			  J2S_FLAG_ARRAY_POINTER);

	if (flags & ~all_known)
		return false;

	switch (flags) {
	case 0:
		return type != J2S_TYPE_STRING;
	case J2S_FLAG_ARRAY:
	case J2S_FLAG_POINTER:
	case (J2S_FLAG_ARRAY | J2S_FLAG_DEP_ARRAY):
	case (J2S_FLAG_ARRAY | J2S_FLAG_POINTER | J2S_FLAG_ARRAY_POINTER):
		return true;
	case (J2S_FLAG_POINTER | J2S_FLAG_DEP_POINTER):
	case (J2S_FLAG_ARRAY | J2S_FLAG_POINTER):
		return type == J2S_TYPE_STRING;
	default:
		return false;
	}
}

static bool dfs_has_struct_cycle(const j2s_schema_t *sc, int sidx,
				 uint8_t *color)
{
	color[sidx] = 1u; /* VISITING */
	for (int c = sc->structs[sidx].child_index; c >= 0;
	     c = sc->objs[c].next_index) {
		const j2s_obj *o = &sc->objs[c];
		if (o->type == J2S_TYPE_STRUCT) {
			int child_st = o->struct_index;
			if (child_st < 0 || child_st >= sc->num_struct)
				return true;
			if (color[child_st] == 1u)
				return true;
			if (color[child_st] == 0u &&
			    dfs_has_struct_cycle(sc, child_st, color))
				return true;
		}
	}
	color[sidx] = 2u; /* VISITED */
	return false;
}

static bool name_set_insert(j2s_name_slot_t *slots, uint32_t cap,
			    const char *name, int32_t idx,
			    const char *(*get_name)(const void *, int32_t),
			    const void *ctx)
{
	uint32_t h = j2s_fnv1a32(name, strlen(name));
	uint32_t mask = cap - 1u;
	uint32_t pos = h & mask;

	for (;;) {
		if (slots[pos].index < 0) {
			slots[pos].hash = h;
			slots[pos].index = idx;
			return true;
		}
		if (slots[pos].hash == h &&
		    strcmp(get_name(ctx, slots[pos].index), name) == 0)
			return false; /* duplicate */
		pos = (pos + 1u) & mask;
	}
}

static const char *schema_get_struct_name(const void *p, int32_t idx)
{
	return ((const j2s_schema_t *)p)->structs[idx].name;
}

static const char *schema_get_obj_name(const void *p, int32_t idx)
{
	return ((const j2s_schema_t *)p)->objs[idx].name;
}

j2s_err_t j2s_validate_schema(const j2s_schema_t *sc)
{
	int32_t *obj_owner = NULL;
	uint8_t *len_claimed = NULL;
	uint8_t *color = NULL;
	j2s_name_slot_t *struct_names = NULL;
	j2s_name_slot_t *field_names = NULL;
	uint32_t struct_cap = 0, field_cap = 0;
	j2s_err_t rc = J2S_ERR_SCHEMA;

	j2s_tls_clear_error();
	if (!sc || sc->num_struct <= 0 || sc->num_obj < 0 ||
	    sc->num_enum < 0 || sc->num_enum_value < 0 ||
	    !sc->structs || (sc->num_obj > 0 && !sc->objs) ||
	    (sc->num_enum > 0 && !sc->enums) ||
	    (sc->num_enum_value > 0 && !sc->enum_values) ||
	    sc->root_index < 0 || sc->root_index >= sc->num_struct) {
		j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
		return J2S_ERR_SCHEMA;
	}

	if (sc->num_desc > 0 && !sc->descs) {
		j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
		return J2S_ERR_SCHEMA;
	}

	for (int e = 0; e < sc->num_enum; e++) {
		const j2s_enum *en = &sc->enums[e];
		if (!valid_schema_name(en->name) || en->num_value < 0) {
			j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
			return J2S_ERR_SCHEMA;
		}
		if (en->num_value > 0 &&
		    (en->value_index < 0 ||
		     en->value_index > sc->num_enum_value ||
		     en->num_value > sc->num_enum_value - en->value_index)) {
			j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
			return J2S_ERR_SCHEMA;
		}
		for (int j = 0; j < en->num_value; j++) {
			if (!valid_schema_name(
				    sc->enum_values[en->value_index + j].name)) {
				j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
				return J2S_ERR_SCHEMA;
			}
		}
	}

	if (sc->num_obj > 0) {
		obj_owner =
			(int32_t *)malloc((size_t)sc->num_obj * sizeof(int32_t));
		len_claimed = (uint8_t *)calloc((size_t)sc->num_obj, 1u);
		if (!obj_owner || !len_claimed) {
			rc = J2S_ERR_NOMEM;
			goto out;
		}
		for (int i = 0; i < sc->num_obj; i++)
			obj_owner[i] = -1;
	}
	color = (uint8_t *)calloc((size_t)sc->num_struct, 1u);
	if (!color) {
		rc = J2S_ERR_NOMEM;
		goto out;
	}

	if ((uint32_t)sc->num_struct >= (1u << 30)) {
		rc = J2S_ERR_NOMEM;
		goto out;
	}
	struct_cap = next_pow2((uint32_t)sc->num_struct * 2u + 1u);
	if (struct_cap == 0) {
		rc = J2S_ERR_NOMEM;
		goto out;
	}
	struct_names = (j2s_name_slot_t *)malloc(
		(size_t)struct_cap * sizeof(j2s_name_slot_t));
	if (!struct_names) {
		rc = J2S_ERR_NOMEM;
		goto out;
	}
	for (uint32_t i = 0; i < struct_cap; i++)
		struct_names[i].index = -1;

	/* Verify struct names, member lists, invariants, and uniqueness */
	for (int s = 0; s < sc->num_struct; s++) {
		const j2s_struct *st = &sc->structs[s];
		uint32_t field_cnt = 0;
		uint64_t max_end = 0;

		if (!valid_schema_name(st->name))
			goto out;
		if (!name_set_insert(struct_names, struct_cap, st->name, s,
				     schema_get_struct_name, sc))
			goto out; /* Duplicate struct name */
		if (st->child_index < -1 || st->child_index >= sc->num_obj)
			goto out;

		for (int c = st->child_index; c >= 0;
		     c = sc->objs[c].next_index) {
			const j2s_obj *o = &sc->objs[c];
			uint64_t csz64, end64;

			if (obj_owner[c] != -1)
				goto out; /* Cycle or cross-struct link! */
			obj_owner[c] = s;
			field_cnt++;

			if (!valid_schema_name(o->name))
				goto out;
			if (o->type < J2S_TYPE_INT_8 ||
			    o->type > J2S_TYPE_BOOL)
				goto out;
			if (!is_valid_flag_combo(o->type, o->flags))
				goto out;
			if (o->elem_size == 0 || o->base_elem_size == 0 ||
			    (o->elem_size % o->base_elem_size) != 0)
				goto out;
			if (J2S_IS_ARRAY(o) && o->num_elem == 0)
				goto out;
			if (o->next_index < -1 || o->next_index >= sc->num_obj)
				goto out;

			/* Enforce exact scalar ABI widths to catch cross-arch mismatches */
			if (o->type != J2S_TYPE_STRUCT) {
				uint32_t exp_sz = expected_scalar_size(o->type);
				if (exp_sz == 0u || o->base_elem_size != exp_sz)
					goto out;
				if (o->flags == (J2S_FLAG_POINTER |
						 J2S_FLAG_DEP_POINTER) ||
				    o->flags == (J2S_FLAG_ARRAY |
						 J2S_FLAG_POINTER)) {
					if (o->elem_size !=
					    (uint32_t)sizeof(char *))
						goto out;
				} else if (!(o->flags &
					     (J2S_FLAG_DEP_ARRAY |
					      J2S_FLAG_ARRAY_POINTER))) {
					if (o->elem_size != exp_sz)
						goto out;
				}
			} else if (!(o->flags & (J2S_FLAG_DEP_ARRAY |
						 J2S_FLAG_ARRAY_POINTER))) {
				if (o->elem_size != o->base_elem_size)
					goto out;
			}

			if (J2S_IS_POINTER(o))
				csz64 = (uint64_t)sizeof(void *);
			else if (J2S_IS_ARRAY(o))
				csz64 = (uint64_t)o->elem_size *
					(uint64_t)o->num_elem;
			else
				csz64 = (uint64_t)o->elem_size;
			end64 = (uint64_t)o->offset + csz64;
			if (csz64 > UINT32_MAX || end64 > UINT32_MAX)
				goto out;
			if (end64 > max_end)
				max_end = end64;

			if (o->type == J2S_TYPE_STRUCT) {
				if (o->struct_index < 0 ||
				    o->struct_index >= sc->num_struct)
					goto out;
			} else if (o->struct_index != -1) {
				goto out;
			}

			if (o->enum_index >= 0) {
				if (o->enum_index >= sc->num_enum ||
				    o->type != J2S_TYPE_INT_32)
					goto out;
			}
		}

		if (st->struct_size != 0u && max_end > (uint64_t)st->struct_size)
			goto out;

		/* Second pass on struct s: unique field names + same-struct len_index */
		if (field_cnt > 0) {
			if (field_cnt >= (1u << 30)) {
				rc = J2S_ERR_NOMEM;
				goto out;
			}
			uint32_t need_cap = next_pow2(field_cnt * 2u + 1u);
			if (need_cap == 0) {
				rc = J2S_ERR_NOMEM;
				goto out;
			}
			if (need_cap > field_cap) {
				j2s_name_slot_t *nf = (j2s_name_slot_t *)realloc(
					field_names,
					(size_t)need_cap *
						sizeof(j2s_name_slot_t));
				if (!nf) {
					rc = J2S_ERR_NOMEM;
					goto out;
				}
				field_names = nf;
				field_cap = need_cap;
			}
			for (uint32_t i = 0; i < field_cap; i++)
				field_names[i].index = -1;

			for (int c = st->child_index; c >= 0;
			     c = sc->objs[c].next_index) {
				const j2s_obj *o = &sc->objs[c];
				bool needs_len = J2S_IS_POINTER(o) &&
						 !J2S_IS_SIMPLE_STRING(o);

				if (!name_set_insert(field_names, field_cap,
						     o->name, c,
						     schema_get_obj_name, sc))
					goto out; /* Duplicate field name */

				if (needs_len) {
					const j2s_obj *lo;
					if (o->len_index < 0 ||
					    o->len_index >= sc->num_obj ||
					    o->len_index == c ||
					    obj_owner[o->len_index] != s ||
					    len_claimed[o->len_index] != 0u)
						goto out;
					lo = &sc->objs[o->len_index];
					if (lo->type < J2S_TYPE_INT_8 ||
					    lo->type > J2S_TYPE_UINT_64 ||
					    lo->flags != 0)
						goto out;
					len_claimed[o->len_index] = 1u;
				} else if (o->len_index != -1) {
					goto out;
				}
			}
		}
	}

	/* 3-color DFS across struct dependency graph to reject cycles */
	for (int s = 0; s < sc->num_struct; s++) {
		if (color[s] == 0u && dfs_has_struct_cycle(sc, s, color))
			goto out;
	}

	rc = J2S_OK;
out:
	free(field_names);
	free(struct_names);
	free(len_claimed);
	free(obj_owner);
	free(color);
	if (rc != J2S_OK)
		j2s_tls_set_error(rc, NULL);
	return rc;
}

static uint32_t hash_u32_mix(uint32_t h, uint32_t v)
{
	const uint8_t *p = (const uint8_t *)&v;

	for (size_t i = 0; i < sizeof(v); i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

static uint32_t compute_runtime_schema_hash(const j2s_ctx *ctx,
					    const j2s_runtime_t *rt)
{
	uint32_t h = 2166136261u;

	h = hash_u32_mix(h, (uint32_t)ctx->magic);
	h = hash_u32_mix(h, (uint32_t)ctx->num_struct);
	h = hash_u32_mix(h, (uint32_t)ctx->num_obj);
	for (int s = 0; s < ctx->num_struct; s++) {
		h = hash_u32_mix(h, ctx->structs[s].struct_size);
		if (rt && rt->structs)
			h = hash_u32_mix(h, rt->structs[s].unpadded_size);
	}
	for (int i = 0; i < ctx->num_obj; i++) {
		const j2s_obj *o = &ctx->objs[i];
		h = hash_u32_mix(h, (uint32_t)o->type |
					    ((uint32_t)o->flags << 8));
		h = hash_u32_mix(h, o->offset);
		h = hash_u32_mix(h, o->elem_size);
		h = hash_u32_mix(h, o->num_elem);
		h = hash_u32_mix(h, o->base_elem_size);
		h = hash_u32_mix(h, (uint32_t)o->struct_index);
		h = hash_u32_mix(h, (uint32_t)o->enum_index);
		h = hash_u32_mix(h, (uint32_t)o->len_index);
	}
	h &= 0x7FFFFFFFu;
	return h ? h : 0x4A325332u;
}

uint32_t j2s_effective_schema_magic(const j2s_ctx *ctx)
{
	const j2s_runtime_t *rt;

	if (!ctx)
		return 0u;
	rt = j2s_rt_get_const(ctx);
	if (rt && rt->schema_hash != 0u)
		return rt->schema_hash;
	return (uint32_t)ctx->magic;
}

const j2s_runtime_t *j2s_rt_get_const(const j2s_ctx *ctx)
{
	const j2s_runtime_t *rt;

	if (!ctx || !ctx->priv)
		return NULL;
	rt = (const j2s_runtime_t *)ctx->priv;
	return (rt->magic == J2S_RT_MAGIC) ? rt : NULL;
}

static j2s_runtime_t *j2s_rt_get_mut(j2s_ctx *ctx)
{
	j2s_runtime_t *rt;

	if (!ctx || !ctx->priv)
		return NULL;
	rt = (j2s_runtime_t *)ctx->priv;
	return (rt->magic == J2S_RT_MAGIC) ? rt : NULL;
}

j2s_err_t j2s_rt_build(j2s_ctx *ctx)
{
	j2s_schema_t sc;
	j2s_runtime_t *rt;
	int32_t *obj_to_slot = NULL;
	j2s_err_t rc;

	if (!ctx)
		return J2S_ERR_PARAM;

	sc.magic = (uint32_t)ctx->magic;
	sc.root_index = ctx->root_index;
	sc.num_obj = ctx->num_obj;
	sc.num_struct = ctx->num_struct;
	sc.num_enum = ctx->num_enum;
	sc.num_enum_value = ctx->num_enum_value;
	sc.num_desc = ctx->num_desc;
	sc.objs = ctx->objs;
	sc.structs = ctx->structs;
	sc.enums = ctx->enums;
	sc.enum_values = ctx->enum_values;
	sc.descs = ctx->descs;

	rc = j2s_validate_schema(&sc);
	if (rc != J2S_OK)
		return rc;

	rt = (j2s_runtime_t *)calloc(1u, sizeof(*rt));
	if (!rt)
		return J2S_ERR_NOMEM;
	rt->magic = J2S_RT_MAGIC;
	atomic_flag_clear(&rt->track.lock);
	rt->track.free_fn = ctx->hooks.free_fn;
	rt->track.free_user = ctx->hooks.user;

	if (ctx->num_obj > 0) {
		size_t bit_bytes = ((size_t)ctx->num_obj + 7u) / 8u;
		rt->obj_is_len_bits = (uint8_t *)calloc(bit_bytes, 1u);
		obj_to_slot = (int32_t *)malloc((size_t)ctx->num_obj *
						sizeof(int32_t));
		if (!rt->obj_is_len_bits || !obj_to_slot)
			goto nomem;
		for (int i = 0; i < ctx->num_obj; i++) {
			int32_t lidx = ctx->objs[i].len_index;
			obj_to_slot[i] = -1;
			if (lidx >= 0 && lidx < ctx->num_obj)
				j2s_bitset_set(rt->obj_is_len_bits, lidx);
		}
	}

	/* Struct name -> struct_index hash table (skip for small schemas) */
	if (ctx->num_struct > 8) {
		if ((uint32_t)ctx->num_struct >= (1u << 30))
			goto nomem;
		rt->struct_name_cap =
			next_pow2((uint32_t)ctx->num_struct * 2u + 1u);
		if (rt->struct_name_cap == 0)
			goto nomem;
		rt->struct_name_slots = (j2s_name_slot_t *)malloc(
			(size_t)rt->struct_name_cap * sizeof(j2s_name_slot_t));
		if (!rt->struct_name_slots)
			goto nomem;
		for (uint32_t i = 0; i < rt->struct_name_cap; i++)
			rt->struct_name_slots[i].index = -1;

		for (int s = 0; s < ctx->num_struct; s++) {
			const char *sname = ctx->structs[s].name;
			uint32_t h = j2s_fnv1a32(sname, strlen(sname));
			uint32_t mask = rt->struct_name_cap - 1u;
			uint32_t idx = h & mask;
			while (rt->struct_name_slots[idx].index >= 0) {
				if (strcmp(ctx->structs[rt->struct_name_slots[idx]
								.index]
						   .name,
					   sname) == 0)
					break;
				idx = (idx + 1u) & mask;
			}
			rt->struct_name_slots[idx].hash = h;
			rt->struct_name_slots[idx].index = s;
		}
	}

	/* Per-struct flattened field list & optional O(1) field hash table */
	rt->structs = (j2s_struct_rt_t *)calloc((size_t)ctx->num_struct,
						sizeof(j2s_struct_rt_t));
	if (!rt->structs)
		goto nomem;

	for (int s = 0; s < ctx->num_struct; s++) {
		j2s_struct_rt_t *srt = &rt->structs[s];
		uint32_t cnt = 0;

		srt->unpadded_size = j2s_compute_struct_size_raw(ctx, s);
		for (int c = ctx->structs[s].child_index; c >= 0;
		     c = ctx->objs[c].next_index)
			cnt++;

		srt->field_count = cnt;
		if (cnt == 0)
			continue;

		srt->fields = (j2s_field_rt_t *)calloc(cnt,
						       sizeof(j2s_field_rt_t));
		if (!srt->fields)
			goto nomem;

		if (cnt > 8u) {
			if (cnt >= (1u << 30))
				goto nomem;
			srt->hash_cap = next_pow2(cnt * 2u + 1u);
			if (srt->hash_cap == 0)
				goto nomem;
			srt->hash_slots = (j2s_name_slot_t *)malloc(
				(size_t)srt->hash_cap *
				sizeof(j2s_name_slot_t));
			if (!srt->hash_slots)
				goto nomem;
			for (uint32_t i = 0; i < srt->hash_cap; i++)
				srt->hash_slots[i].index = -1;
		}

		uint32_t k = 0;
		for (int c = ctx->structs[s].child_index; c >= 0;
		     c = ctx->objs[c].next_index, k++) {
			const char *fname = ctx->objs[c].name;
			size_t flen = strlen(fname);
			uint32_t h = j2s_fnv1a32(fname, flen);

			srt->fields[k].obj_index = c;
			srt->fields[k].name_len = (uint32_t)flen;
			srt->fields[k].name_hash = h;
			srt->fields[k].len_for_obj_index = -1;
			obj_to_slot[c] = (int32_t)k;

			if (srt->hash_slots) {
				uint32_t mask = srt->hash_cap - 1u;
				uint32_t idx = h & mask;
				while (srt->hash_slots[idx].index >= 0)
					idx = (idx + 1u) & mask;
				srt->hash_slots[idx].hash = h;
				srt->hash_slots[idx].index = (int32_t)k;
			}
		}

		/* O(F) link dynamic-array <name>_len fields back to their array */
		for (uint32_t i = 0; i < cnt; i++) {
			int32_t oidx = srt->fields[i].obj_index;
			int32_t lidx = ctx->objs[oidx].len_index;
			if (lidx >= 0 && lidx < ctx->num_obj &&
			    obj_to_slot[lidx] >= 0) {
				srt->fields[obj_to_slot[lidx]]
					.len_for_obj_index = oidx;
			}
		}
		for (uint32_t i = 0; i < cnt; i++)
			obj_to_slot[srt->fields[i].obj_index] = -1;
	}

	free(obj_to_slot);
	obj_to_slot = NULL;

	/* Cached enum value name lengths & optional O(1) lookup tables */
	if (ctx->num_enum_value > 0) {
		rt->enum_val_lens =
			(uint8_t *)malloc((size_t)ctx->num_enum_value);
		if (!rt->enum_val_lens)
			goto nomem;
		for (int i = 0; i < ctx->num_enum_value; i++)
			rt->enum_val_lens[i] =
				(uint8_t)strlen(ctx->enum_values[i].name);
	}

	if (ctx->num_enum > 0) {
		rt->enums = (j2s_enum_rt_t *)calloc((size_t)ctx->num_enum,
						    sizeof(j2s_enum_rt_t));
		if (!rt->enums)
			goto nomem;

		for (int e = 0; e < ctx->num_enum; e++) {
			const j2s_enum *en = &ctx->enums[e];
			j2s_enum_rt_t *ert = &rt->enums[e];

			if (en->num_value <= 8)
				continue; /* linear scan is faster & smaller */
			if ((uint32_t)en->num_value >= (1u << 30))
				goto nomem;
			ert->name_cap =
				next_pow2((uint32_t)en->num_value * 2u + 1u);
			if (ert->name_cap == 0)
				goto nomem;
			ert->name_slots = (j2s_name_slot_t *)malloc(
				(size_t)ert->name_cap * sizeof(j2s_name_slot_t));
			ert->val_cap = ert->name_cap;
			ert->val_slots = (j2s_val_slot_t *)calloc(
				ert->val_cap, sizeof(j2s_val_slot_t));
			if (!ert->name_slots || !ert->val_slots)
				goto nomem;

			for (uint32_t i = 0; i < ert->name_cap; i++)
				ert->name_slots[i].index = -1;

			for (int j = 0; j < en->num_value; j++) {
				int32_t ev_idx = en->value_index + j;
				const j2s_enum_value *ev =
					&ctx->enum_values[ev_idx];
				uint8_t nlen = rt->enum_val_lens[ev_idx];
				uint32_t nh = j2s_fnv1a32(ev->name, nlen);
				uint32_t nmask = ert->name_cap - 1u;
				uint32_t npos = nh & nmask;
				while (ert->name_slots[npos].index >= 0)
					npos = (npos + 1u) & nmask;
				ert->name_slots[npos].hash = nh;
				ert->name_slots[npos].index = ev_idx;

				uint32_t vh =
					(uint32_t)ev->value * 2654435761u;
				uint32_t vpos = vh & (ert->val_cap - 1u);
				while (ert->val_slots[vpos].used &&
				       ert->val_slots[vpos].value != ev->value)
					vpos = (vpos + 1u) &
					       (ert->val_cap - 1u);
				if (!ert->val_slots[vpos].used) {
					ert->val_slots[vpos].used = 1u;
					ert->val_slots[vpos].value = ev->value;
					ert->val_slots[vpos].ev_index = ev_idx;
					ert->val_slots[vpos].name_len = nlen;
				}
			}
		}
	}

	rt->schema_hash = compute_runtime_schema_hash(ctx, rt);
	ctx->priv = rt;
	return J2S_OK;

nomem:
	free(obj_to_slot);
	ctx->priv = rt;
	j2s_rt_destroy(ctx);
	return J2S_ERR_NOMEM;
}

j2s_err_t j2s_ensure_ready(j2s_ctx *ctx)
{
	if (!ctx)
		return J2S_ERR_PARAM;
	if (j2s_rt_get_const(ctx))
		return J2S_OK;
	return j2s_rt_build(ctx);
}

/* =========================================================================
 * 3. Spinlock Protocol, Ownership Table & Atomic Transactions
 *
 * Lock Discipline:
 *   - track->lock ONLY protects in-memory hash slot lookups, insertions,
 *     tombstones, and pre-allocated table pointer swap.
 *   - User alloc_fn/free_fn, weak j2s_alloc_data/j2s_release_data, table
 *     resize calloc/free, and logging are NEVER invoked while holding lock.
 *   - Contended spins call sched_yield() after 64 iterations.
 * ========================================================================= */

static inline void track_spin_lock(atomic_flag *lk)
{
	unsigned spins = 0;

	while (atomic_flag_test_and_set_explicit(lk, memory_order_acquire)) {
		if (++spins >= 64u) {
			spins = 0;
			sched_yield();
		}
	}
}

static inline void track_spin_unlock(atomic_flag *lk)
{
	atomic_flag_clear_explicit(lk, memory_order_release);
}

static inline size_t hash_ptr(const void *p)
{
	uintptr_t v = (uintptr_t)p;
	v ^= v >> 33;
	v *= (uintptr_t)0xff51afd7ed558ccdULL;
	v ^= v >> 33;
	return (size_t)v;
}

__attribute__((weak)) void *j2s_alloc_data(j2s_ctx *ctx, size_t size);
__attribute__((weak)) void j2s_release_data(j2s_ctx *ctx, void *ptr);
static void *builtin_alloc_data_impl(j2s_ctx *ctx, size_t size);
static void builtin_release_data_impl(j2s_ctx *ctx, void *ptr);

static _Thread_local int tls_in_hook_depth = 0;
static _Thread_local void *tls_last_added_ptr = NULL;

static inline bool weak_alloc_overridden(void)
{
#if defined(__GNUC__) || defined(__clang__)
	void *(*volatile p_weak)(j2s_ctx *, size_t) = &j2s_alloc_data;
	void *(*volatile p_def)(j2s_ctx *, size_t) = &builtin_alloc_data_impl;
	return p_weak != p_def;
#else
	return true;
#endif
}

static inline bool weak_release_overridden(void)
{
#if defined(__GNUC__) || defined(__clang__)
	void (*volatile p_weak)(j2s_ctx *, void *) = &j2s_release_data;
	void (*volatile p_def)(j2s_ctx *, void *) = &builtin_release_data_impl;
	return p_weak != p_def;
#else
	return true;
#endif
}

void *j2s_raw_alloc_unlocked(j2s_ctx *ctx, size_t size,
			     uint8_t *out_free_kind, bool *already_tracked)
{
	size_t eff_size = size ? size : 1u;
	void *ptr = NULL;

	if (already_tracked)
		*already_tracked = false;

	if (ctx && ctx->hooks.alloc_fn && ctx->hooks.free_fn) {
		ptr = ctx->hooks.alloc_fn(ctx->hooks.user, eff_size);
		if (!ptr)
			return NULL;
		memset(ptr, 0, eff_size);
		*out_free_kind = J2S_FREE_HOOK;
		return ptr;
	}

	/* Support applications linking a strong override of j2s_alloc_data */
	if (ctx && weak_alloc_overridden()) {
		tls_in_hook_depth++;
		tls_last_added_ptr = NULL;
		ptr = j2s_alloc_data(ctx, eff_size);
		if (already_tracked && tls_last_added_ptr == ptr && ptr != NULL)
			*already_tracked = true;
		tls_in_hook_depth--;
		if (!ptr)
			return NULL;
		memset(ptr, 0, eff_size);
		*out_free_kind = weak_release_overridden() ? J2S_FREE_WEAK
							   : J2S_FREE_LIBC;
		return ptr;
	}

	ptr = calloc(1u, eff_size);
	if (!ptr)
		return NULL;
	*out_free_kind = J2S_FREE_LIBC;
	return ptr;
}

void j2s_raw_free_unlocked(j2s_ctx *ctx, uint8_t free_kind, void *ptr)
{
	if (!ptr)
		return;
	if (free_kind == J2S_FREE_HOOK) {
		j2s_runtime_t *rt = j2s_rt_get_mut(ctx);
		if (rt && rt->track.free_fn)
			rt->track.free_fn(rt->track.free_user, ptr);
		else if (ctx && ctx->hooks.free_fn)
			ctx->hooks.free_fn(ctx->hooks.user, ptr);
		else
			free(ptr);
	} else if (free_kind == J2S_FREE_WEAK) {
		j2s_release_data(ctx, ptr);
	} else {
		free(ptr);
	}
}

static j2s_track_slot_t *track_find_locked(j2s_alloc_track_t *tr,
					   const void *ptr)
{
	size_t mask, idx;

	if (!tr->slots || tr->cap == 0 || !ptr)
		return NULL;
	mask = tr->cap - 1u;
	idx = hash_ptr(ptr) & mask;

	for (;;) {
		j2s_track_slot_t *s = &tr->slots[idx];
		if (s->state == J2S_SLOT_EMPTY)
			return NULL;
		if (s->state == J2S_SLOT_USED && s->ptr == ptr)
			return s;
		idx = (idx + 1u) & mask;
	}
}

static void track_insert_slot_raw(j2s_track_slot_t *slots, size_t cap,
				  void *ptr, uint8_t free_kind, bool freeable,
				  bool *used_new_empty)
{
	size_t mask = cap - 1u;
	size_t idx = hash_ptr(ptr) & mask;
	j2s_track_slot_t *first_tomb = NULL;

	for (;;) {
		j2s_track_slot_t *s = &slots[idx];
		if (s->state == J2S_SLOT_EMPTY) {
			j2s_track_slot_t *dst = first_tomb ? first_tomb : s;
			if (used_new_empty)
				*used_new_empty = (first_tomb == NULL);
			dst->ptr = ptr;
			dst->free_kind = free_kind;
			dst->freeable = freeable;
			dst->state = J2S_SLOT_USED;
			return;
		}
		if (s->state == J2S_SLOT_TOMB && !first_tomb)
			first_tomb = s;
		idx = (idx + 1u) & mask;
	}
}

static inline bool fits_load_70(size_t used, size_t cap)
{
	return used <= (cap / 10u) * 7u + ((cap % 10u) * 7u) / 10u;
}

/*
 * Ensure alloc_track has room for `extra_items` at <= 70% load factor.
 * Rehashes in-place when tombstones alone pushed load past 70%.
 * New slot array is allocated OUTSIDE the spinlock, populated under the
 * spinlock, and old slot array is freed OUTSIDE the spinlock.
 */
static j2s_err_t track_reserve_capacity(j2s_alloc_track_t *tr,
					size_t extra_items)
{
	for (;;) {
		size_t cur_cap, need_live, need_used, target_cap;
		j2s_track_slot_t *new_slots, *old_slots = NULL;

		track_spin_lock(&tr->lock);
		cur_cap = tr->cap;
		if (extra_items > SIZE_MAX - tr->count) {
			track_spin_unlock(&tr->lock);
			return J2S_ERR_NOMEM;
		}
		need_live = tr->count + extra_items;
		need_used = (extra_items <= SIZE_MAX - tr->used_and_tomb)
				    ? (tr->used_and_tomb + extra_items)
				    : SIZE_MAX;
		if (cur_cap > 0 && fits_load_70(need_used, cur_cap)) {
			track_spin_unlock(&tr->lock);
			return J2S_OK;
		}
		track_spin_unlock(&tr->lock);

		target_cap = (cur_cap > 0) ? cur_cap : 32u;
		while (!fits_load_70(need_live, target_cap)) {
			if (target_cap > SIZE_MAX / 2u)
				return J2S_ERR_NOMEM;
			target_cap <<= 1;
		}

		new_slots = (j2s_track_slot_t *)calloc(
			target_cap, sizeof(j2s_track_slot_t));
		if (!new_slots)
			return J2S_ERR_NOMEM;

		track_spin_lock(&tr->lock);
		if (extra_items <= SIZE_MAX - tr->count &&
		    fits_load_70(tr->count + extra_items, target_cap)) {
			for (size_t i = 0; i < tr->cap; i++) {
				j2s_track_slot_t *s = &tr->slots[i];
				if (s->state == J2S_SLOT_USED) {
					track_insert_slot_raw(
						new_slots, target_cap, s->ptr,
						s->free_kind, s->freeable,
						NULL);
				}
			}
			old_slots = tr->slots;
			tr->slots = new_slots;
			tr->cap = target_cap;
			tr->used_and_tomb = tr->count;
			track_spin_unlock(&tr->lock);
			free(old_slots);
			return J2S_OK;
		}
		track_spin_unlock(&tr->lock);
		free(new_slots);
	}
}

bool j2s_track_has_active(const j2s_ctx *ctx)
{
	const j2s_runtime_t *rt = j2s_rt_get_const(ctx);
	bool active;

	if (!rt)
		return false;
	track_spin_lock(&((j2s_runtime_t *)(uintptr_t)rt)->track.lock);
	active = (rt->track.count > 0);
	track_spin_unlock(&((j2s_runtime_t *)(uintptr_t)rt)->track.lock);
	return active;
}

typedef struct {
	void *ptr;
	uint8_t free_kind;
	bool already_tracked;
} j2s_txn_new_entry_t;

static void ptr_hash_insert(void **table, size_t cap, void *ptr)
{
	size_t mask = cap - 1u;
	size_t idx = hash_ptr(ptr) & mask;
	while (table[idx] != NULL) {
		if (table[idx] == ptr)
			return;
		idx = (idx + 1u) & mask;
	}
	table[idx] = ptr;
}

static bool ptr_hash_contains(void **table, size_t cap, const void *ptr)
{
	size_t mask = cap - 1u;
	size_t idx = hash_ptr(ptr) & mask;
	while (table[idx] != NULL) {
		if (table[idx] == ptr)
			return true;
		idx = (idx + 1u) & mask;
	}
	return false;
}

static j2s_err_t txn_new_hash_ensure(j2s_txn_t *txn, size_t need_count)
{
	if (txn->new_hash_cap > 0 && fits_load_70(need_count, txn->new_hash_cap))
		return J2S_OK;
	size_t ncap = txn->new_hash_cap ? txn->new_hash_cap : 64u;
	while (!fits_load_70(need_count, ncap)) {
		if (ncap > SIZE_MAX / 2u)
			return J2S_ERR_NOMEM;
		ncap <<= 1;
	}
	void **ntab = (void **)calloc(ncap, sizeof(void *));
	if (!ntab)
		return J2S_ERR_NOMEM;
	j2s_txn_new_entry_t *entries = (j2s_txn_new_entry_t *)txn->new_ptrs;
	for (size_t i = 0; i < txn->new_count; i++)
		ptr_hash_insert(ntab, ncap, entries[i].ptr);
	free(txn->new_hash);
	txn->new_hash = ntab;
	txn->new_hash_cap = ncap;
	return J2S_OK;
}

static j2s_err_t txn_retired_hash_ensure(j2s_txn_t *txn, size_t need_count)
{
	if (txn->retired_hash_cap > 0 &&
	    fits_load_70(need_count, txn->retired_hash_cap))
		return J2S_OK;
	size_t ncap = txn->retired_hash_cap ? txn->retired_hash_cap : 64u;
	while (!fits_load_70(need_count, ncap)) {
		if (ncap > SIZE_MAX / 2u)
			return J2S_ERR_NOMEM;
		ncap <<= 1;
	}
	void **ntab = (void **)calloc(ncap, sizeof(void *));
	if (!ntab)
		return J2S_ERR_NOMEM;
	for (size_t i = 0; i < txn->retired_count; i++)
		ptr_hash_insert(ntab, ncap, txn->retired_ptrs[i]);
	free(txn->retired_hash);
	txn->retired_hash = ntab;
	txn->retired_hash_cap = ncap;
	return J2S_OK;
}

static bool txn_retired_contains(const j2s_txn_t *txn, const void *ptr)
{
	if (txn->retired_hash && txn->retired_hash_cap > 0)
		return ptr_hash_contains(txn->retired_hash,
					 txn->retired_hash_cap, ptr);
	for (size_t r = 0; r < txn->retired_count; r++) {
		if (txn->retired_ptrs[r] == ptr)
			return true;
	}
	return false;
}

j2s_err_t j2s_txn_init(j2s_txn_t *txn, j2s_ctx *ctx, void *root_ptr,
		       size_t root_size)
{
	memset(txn, 0, sizeof(*txn));
	txn->ctx = ctx;
	txn->root_ptr = root_ptr;
	txn->root_size = root_size;

	if (root_ptr && root_size > 0) {
		if (root_size <= sizeof(txn->root_backup_inline)) {
			txn->root_backup = txn->root_backup_inline;
		} else {
			txn->root_backup = malloc(root_size);
			if (!txn->root_backup)
				return J2S_ERR_NOMEM;
		}
		memcpy(txn->root_backup, root_ptr, root_size);
	}
	return J2S_OK;
}

void *j2s_txn_alloc(j2s_txn_t *txn, size_t size, j2s_err_t *err_out)
{
	j2s_txn_new_entry_t *entries = (j2s_txn_new_entry_t *)txn->new_ptrs;
	uint8_t free_kind = J2S_FREE_LIBC;
	bool already_tracked = false;
	void *ptr;

	if (txn->new_count == txn->new_cap) {
		size_t ncap = txn->new_cap ? txn->new_cap * 2u : 16u;
		j2s_txn_new_entry_t *narr = (j2s_txn_new_entry_t *)realloc(
			entries, ncap * sizeof(*narr));
		if (!narr) {
			if (err_out)
				*err_out = J2S_ERR_NOMEM;
			return NULL;
		}
		entries = narr;
		txn->new_ptrs = (void **)narr;
		txn->new_cap = ncap;
	}

	ptr = j2s_raw_alloc_unlocked(txn->ctx, size, &free_kind,
				     &already_tracked);
	if (!ptr) {
		if (err_out)
			*err_out = J2S_ERR_NOMEM;
		return NULL;
	}

	if (free_kind != J2S_FREE_LIBC)
		txn->new_uses_custom = true;

	/*
	 * Reject duplicate pointer return from buggy custom alloc_fn / weak
	 * override in O(1) once count > 32. Skip scan for built-in calloc.
	 */
	if (txn->new_uses_custom) {
		if (txn->new_count > 32u) {
			j2s_err_t hrc = txn_new_hash_ensure(txn,
							    txn->new_count + 1u);
			if (hrc != J2S_OK) {
				j2s_raw_free_unlocked(txn->ctx, free_kind, ptr);
				if (err_out)
					*err_out = hrc;
				return NULL;
			}
			if (ptr_hash_contains(txn->new_hash, txn->new_hash_cap,
					      ptr)) {
				j2s_raw_free_unlocked(txn->ctx, free_kind, ptr);
				if (err_out)
					*err_out = J2S_ERR_ALIAS;
				return NULL;
			}
			ptr_hash_insert(txn->new_hash, txn->new_hash_cap, ptr);
		} else {
			for (size_t i = 0; i < txn->new_count; i++) {
				if (entries[i].ptr == ptr) {
					j2s_raw_free_unlocked(txn->ctx,
							      free_kind, ptr);
					if (err_out)
						*err_out = J2S_ERR_ALIAS;
					return NULL;
				}
			}
		}
	}

	entries[txn->new_count].ptr = ptr;
	entries[txn->new_count].free_kind = free_kind;
	entries[txn->new_count].already_tracked = already_tracked;
	txn->new_count++;
	if (err_out)
		*err_out = J2S_OK;
	return ptr;
}

j2s_err_t j2s_txn_retire_ptr(j2s_txn_t *txn, void *old_ptr)
{
	if (!old_ptr)
		return J2S_OK;
	if (txn->retired_count > 32u) {
		j2s_err_t hrc = txn_retired_hash_ensure(txn,
							txn->retired_count + 1u);
		if (hrc != J2S_OK)
			return hrc;
		if (ptr_hash_contains(txn->retired_hash, txn->retired_hash_cap,
				      old_ptr))
			return J2S_OK;
	} else {
		for (size_t i = 0; i < txn->retired_count; i++) {
			if (txn->retired_ptrs[i] == old_ptr)
				return J2S_OK;
		}
	}
	if (txn->retired_count == txn->retired_cap) {
		size_t ncap = txn->retired_cap ? txn->retired_cap * 2u : 16u;
		void **narr = (void **)realloc(txn->retired_ptrs,
					       ncap * sizeof(void *));
		if (!narr)
			return J2S_ERR_NOMEM;
		txn->retired_ptrs = narr;
		txn->retired_cap = ncap;
	}
	txn->retired_ptrs[txn->retired_count++] = old_ptr;
	if (txn->retired_hash)
		ptr_hash_insert(txn->retired_hash, txn->retired_hash_cap,
				old_ptr);
	return J2S_OK;
}

j2s_err_t j2s_txn_record_undo(j2s_txn_t *txn, void *addr, size_t len)
{
	void *copy;

	if (!addr || len == 0)
		return J2S_OK;
	if (txn->undo_count == txn->undo_cap) {
		size_t ncap = txn->undo_cap ? txn->undo_cap * 2u : 8u;
		j2s_undo_slice_t *narr = (j2s_undo_slice_t *)realloc(
			txn->undos, ncap * sizeof(*narr));
		if (!narr)
			return J2S_ERR_NOMEM;
		txn->undos = narr;
		txn->undo_cap = ncap;
	}
	copy = malloc(len);
	if (!copy)
		return J2S_ERR_NOMEM;
	memcpy(copy, addr, len);
	txn->undos[txn->undo_count].addr = addr;
	txn->undos[txn->undo_count].old_bytes = copy;
	txn->undos[txn->undo_count].len = len;
	txn->undo_count++;
	return J2S_OK;
}

static void txn_cleanup_scratch(j2s_txn_t *txn)
{
	if (txn->root_backup != txn->root_backup_inline)
		free(txn->root_backup);
	free(txn->new_ptrs);
	free(txn->new_hash);
	free(txn->retired_ptrs);
	free(txn->retired_hash);
	for (size_t i = 0; i < txn->undo_count; i++)
		free(txn->undos[i].old_bytes);
	free(txn->undos);
	memset(txn, 0, sizeof(*txn));
}

void j2s_txn_abort(j2s_txn_t *txn)
{
	j2s_runtime_t *rt = j2s_rt_get_mut(txn->ctx);
	j2s_txn_new_entry_t *entries = (j2s_txn_new_entry_t *)txn->new_ptrs;

	/* Restore in-place @index undo slices in reverse order, then root */
	for (size_t i = txn->undo_count; i > 0; i--) {
		j2s_undo_slice_t *u = &txn->undos[i - 1u];
		memcpy(u->addr, u->old_bytes, u->len);
	}
	if (txn->root_ptr && txn->root_backup && txn->root_size > 0)
		memcpy(txn->root_ptr, txn->root_backup, txn->root_size);

	/* Release every block newly allocated during this failed operation */
	for (size_t i = 0; i < txn->new_count; i++) {
		if (entries[i].already_tracked && rt) {
			track_spin_lock(&rt->track.lock);
			j2s_track_slot_t *s =
				track_find_locked(&rt->track, entries[i].ptr);
			if (s) {
				s->state = J2S_SLOT_TOMB;
				s->ptr = NULL;
				rt->track.count--;
			}
			track_spin_unlock(&rt->track.lock);
		}
		j2s_raw_free_unlocked(txn->ctx, entries[i].free_kind,
				      entries[i].ptr);
	}

	txn_cleanup_scratch(txn);
}

typedef struct {
	void *ptr;
	uint8_t free_kind;
} j2s_deferred_free_t;

static size_t txn_count_live_retired_locked(j2s_alloc_track_t *tr,
					    const j2s_txn_t *txn)
{
	size_t n = 0;

	for (size_t r = 0; r < txn->retired_count; r++) {
		if (track_find_locked(tr, txn->retired_ptrs[r]) != NULL)
			n++;
	}
	return n;
}

static bool txn_check_no_alias_locked(j2s_alloc_track_t *tr,
				      const j2s_txn_t *txn,
				      const j2s_txn_new_entry_t *entries)
{
	for (size_t i = 0; i < txn->new_count; i++) {
		j2s_track_slot_t *s;

		if (entries[i].already_tracked)
			continue;
		s = track_find_locked(tr, entries[i].ptr);
		if (!s)
			continue;
		if (!txn_retired_contains(txn, entries[i].ptr))
			return false;
	}
	return true;
}

static size_t txn_retire_locked(j2s_alloc_track_t *tr, const j2s_txn_t *txn,
				j2s_deferred_free_t *to_free)
{
	size_t to_free_count = 0;

	for (size_t r = 0; r < txn->retired_count; r++) {
		j2s_track_slot_t *s =
			track_find_locked(tr, txn->retired_ptrs[r]);
		if (!s)
			continue;
		if (s->freeable) {
			to_free[to_free_count].ptr = s->ptr;
			to_free[to_free_count].free_kind = s->free_kind;
			to_free_count++;
		}
		s->ptr = NULL;
		s->state = J2S_SLOT_TOMB;
		tr->count--;
	}
	return to_free_count;
}

j2s_err_t j2s_txn_commit(j2s_txn_t *txn)
{
	j2s_runtime_t *rt = j2s_rt_get_mut(txn->ctx);
	j2s_txn_new_entry_t *entries = (j2s_txn_new_entry_t *)txn->new_ptrs;
	j2s_deferred_free_t *to_free = NULL;
	j2s_track_slot_t *old_slots_to_free = NULL;
	size_t to_free_count = 0;
	size_t unreg_new = 0;

	if (!rt) {
		j2s_txn_abort(txn);
		return J2S_ERR_SCHEMA;
	}

	for (size_t i = 0; i < txn->new_count; i++) {
		if (!entries[i].already_tracked)
			unreg_new++;
	}

	if (txn->retired_count > 0) {
		to_free = (j2s_deferred_free_t *)malloc(
			txn->retired_count * sizeof(*to_free));
		if (!to_free) {
			j2s_txn_abort(txn);
			return J2S_ERR_NOMEM;
		}
	}

	if (unreg_new > 0) {
		j2s_track_slot_t *new_slots = NULL;
		size_t new_cap = 0;

		for (;;) {
			size_t cur_cap, will_retire, rem_live, live_after;
			size_t target_cap;

			track_spin_lock(&rt->track.lock);
			if (!txn_check_no_alias_locked(&rt->track, txn,
						       entries)) {
				track_spin_unlock(&rt->track.lock);
				free(new_slots);
				free(to_free);
				j2s_txn_abort(txn);
				return J2S_ERR_ALIAS;
			}

			cur_cap = rt->track.cap;
			/* Fast path: existing table fits without rehashing */
			if (cur_cap > 0 &&
			    unreg_new <= SIZE_MAX - rt->track.used_and_tomb &&
			    fits_load_70(rt->track.used_and_tomb + unreg_new,
					 cur_cap)) {
				old_slots_to_free = new_slots;
				new_slots = NULL;
				to_free_count = txn_retire_locked(
					&rt->track, txn, to_free);
				goto insert_locked;
			}

			/* Credit live retiring slots so replacements reuse cap */
			will_retire = txn_count_live_retired_locked(
				&rt->track, txn);
			rem_live = rt->track.count - will_retire;
			if (unreg_new > SIZE_MAX - rem_live) {
				track_spin_unlock(&rt->track.lock);
				free(new_slots);
				free(to_free);
				j2s_txn_abort(txn);
				return J2S_ERR_NOMEM;
			}
			live_after = rem_live + unreg_new;

			if (new_slots && fits_load_70(live_after, new_cap)) {
				to_free_count = txn_retire_locked(
					&rt->track, txn, to_free);
				for (size_t i = 0; i < rt->track.cap; i++) {
					j2s_track_slot_t *s =
						&rt->track.slots[i];
					if (s->state == J2S_SLOT_USED) {
						track_insert_slot_raw(
							new_slots, new_cap,
							s->ptr, s->free_kind,
							s->freeable, NULL);
					}
				}
				old_slots_to_free = rt->track.slots;
				rt->track.slots = new_slots;
				rt->track.cap = new_cap;
				rt->track.used_and_tomb = rt->track.count;
				new_slots = NULL;
				goto insert_locked;
			}

			target_cap = (cur_cap > 0) ? cur_cap : 32u;
			while (!fits_load_70(live_after, target_cap)) {
				if (target_cap > SIZE_MAX / 2u) {
					track_spin_unlock(&rt->track.lock);
					free(new_slots);
					free(to_free);
					j2s_txn_abort(txn);
					return J2S_ERR_NOMEM;
				}
				target_cap <<= 1;
			}
			track_spin_unlock(&rt->track.lock);

			free(new_slots);
			new_slots = (j2s_track_slot_t *)calloc(
				target_cap, sizeof(j2s_track_slot_t));
			if (!new_slots) {
				free(to_free);
				j2s_txn_abort(txn);
				return J2S_ERR_NOMEM;
			}
			new_cap = target_cap;
		}
	}

	track_spin_lock(&rt->track.lock);
	if (!txn_check_no_alias_locked(&rt->track, txn, entries)) {
		track_spin_unlock(&rt->track.lock);
		free(to_free);
		j2s_txn_abort(txn);
		return J2S_ERR_ALIAS;
	}
	to_free_count = txn_retire_locked(&rt->track, txn, to_free);

insert_locked:
	if (rt->track.count == 0) {
		rt->track.free_fn = txn->ctx->hooks.free_fn;
		rt->track.free_user = txn->ctx->hooks.user;
	}

	/* Atomically register all new pointers */
	for (size_t i = 0; i < txn->new_count; i++) {
		bool used_empty = false;
		if (entries[i].already_tracked)
			continue;
		track_insert_slot_raw(rt->track.slots, rt->track.cap,
				      entries[i].ptr, entries[i].free_kind,
				      true, &used_empty);
		rt->track.count++;
		if (used_empty)
			rt->track.used_and_tomb++;
	}

	track_spin_unlock(&rt->track.lock);

	/* Free old slot table and retired blocks strictly OUTSIDE the lock */
	free(old_slots_to_free);
	for (size_t i = 0; i < to_free_count; i++)
		j2s_raw_free_unlocked(txn->ctx, to_free[i].free_kind,
				      to_free[i].ptr);
	free(to_free);
	txn_cleanup_scratch(txn);
	return J2S_OK;
}

void j2s_rt_destroy(j2s_ctx *ctx)
{
	j2s_runtime_t *rt = j2s_rt_get_mut(ctx);

	if (!rt)
		return;
	ctx->priv = NULL;
	rt->magic = 0;

	/* Free tracked allocations outside lock if manage_data is enabled */
	if (rt->track.slots) {
		if (ctx->manage_data) {
			for (size_t i = 0; i < rt->track.cap; i++) {
				j2s_track_slot_t *s = &rt->track.slots[i];
				if (s->state == J2S_SLOT_USED && s->ptr &&
				    s->freeable) {
					if (s->free_kind == J2S_FREE_HOOK &&
					    rt->track.free_fn)
						rt->track.free_fn(
							rt->track.free_user,
							s->ptr);
					else
						j2s_raw_free_unlocked(
							ctx, s->free_kind,
							s->ptr);
				}
			}
		}
		free(rt->track.slots);
	}

	if (rt->structs) {
		for (int s = 0; s < ctx->num_struct; s++) {
			free(rt->structs[s].fields);
			free(rt->structs[s].hash_slots);
		}
		free(rt->structs);
	}
	if (rt->enums) {
		for (int e = 0; e < ctx->num_enum; e++) {
			free(rt->enums[e].name_slots);
			free(rt->enums[e].val_slots);
		}
		free(rt->enums);
	}
	free(rt->enum_val_lens);
	free(rt->struct_name_slots);
	free(rt->obj_is_len_bits);
	free(rt);
}

/* =========================================================================
 * 4. Public Ownership Helpers
 * ========================================================================= */

int j2s_add_data(j2s_ctx *ctx, void *ptr, bool freeable)
{
	j2s_runtime_t *rt;
	uint8_t free_kind = J2S_FREE_LIBC;
	bool used_empty = false;

	if (!ctx || !ptr)
		return -1;
	if (j2s_ensure_ready(ctx) != J2S_OK)
		return -1;
	rt = j2s_rt_get_mut(ctx);
	if (!rt)
		return -1;

	if (ctx->hooks.alloc_fn && ctx->hooks.free_fn)
		free_kind = J2S_FREE_HOOK;
	else if (weak_release_overridden())
		free_kind = J2S_FREE_WEAK;

	if (track_reserve_capacity(&rt->track, 1u) != J2S_OK)
		return -1;

	track_spin_lock(&rt->track.lock);
	if (track_find_locked(&rt->track, ptr) != NULL) {
		/* Reject duplicate alias registration to prevent double-free */
		track_spin_unlock(&rt->track.lock);
		j2s_tls_set_error(J2S_ERR_ALIAS, NULL);
		return -1;
	}
	if (rt->track.count == 0) {
		rt->track.free_fn = ctx->hooks.free_fn;
		rt->track.free_user = ctx->hooks.user;
	}
	track_insert_slot_raw(rt->track.slots, rt->track.cap, ptr, free_kind,
			      freeable, &used_empty);
	rt->track.count++;
	if (used_empty)
		rt->track.used_and_tomb++;
	track_spin_unlock(&rt->track.lock);

	if (tls_in_hook_depth > 0)
		tls_last_added_ptr = ptr;
	return 0;
}

static void *builtin_alloc_data_impl(j2s_ctx *ctx, size_t size)
{
	uint8_t free_kind = J2S_FREE_LIBC;
	size_t eff_size = size ? size : 1u;
	void *ptr;

	if (!ctx)
		return NULL;

	if (ctx->hooks.alloc_fn && ctx->hooks.free_fn) {
		ptr = ctx->hooks.alloc_fn(ctx->hooks.user, eff_size);
		if (!ptr)
			return NULL;
		memset(ptr, 0, eff_size);
		free_kind = J2S_FREE_HOOK;
	} else {
		ptr = calloc(1u, eff_size);
		if (!ptr)
			return NULL;
	}

	if (j2s_add_data(ctx, ptr, true) < 0) {
		j2s_raw_free_unlocked(ctx, free_kind, ptr);
		return NULL;
	}
	return ptr;
}

static void builtin_release_data_impl(j2s_ctx *ctx, void *ptr)
{
	j2s_runtime_t *rt;
	uint8_t free_kind = J2S_FREE_LIBC;
	bool should_free = false;
	bool found = false;

	if (!ptr)
		return;

	rt = j2s_rt_get_mut(ctx);
	if (rt) {
		track_spin_lock(&rt->track.lock);
		j2s_track_slot_t *s = track_find_locked(&rt->track, ptr);
		if (s) {
			found = true;
			should_free = s->freeable;
			free_kind = s->free_kind;
			s->ptr = NULL;
			s->state = J2S_SLOT_TOMB;
			rt->track.count--;
		}
		track_spin_unlock(&rt->track.lock);
	}

	if (found) {
		if (should_free)
			j2s_raw_free_unlocked(ctx, free_kind, ptr);
		return;
	}

	/* Preserve legacy fallback for caller-malloc'd buffers */
	if (!ctx || (!ctx->hooks.alloc_fn && !ctx->hooks.free_fn))
		free(ptr);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak, alias("builtin_alloc_data_impl")))
void *j2s_alloc_data(j2s_ctx *ctx, size_t size);

__attribute__((weak, alias("builtin_release_data_impl")))
void j2s_release_data(j2s_ctx *ctx, void *ptr);
#else
__attribute__((weak))
void *j2s_alloc_data(j2s_ctx *ctx, size_t size)
{
	return builtin_alloc_data_impl(ctx, size);
}

__attribute__((weak))
void j2s_release_data(j2s_ctx *ctx, void *ptr)
{
	builtin_release_data_impl(ctx, ptr);
}
#endif

/* =========================================================================
 * 5. Context Initialization & Configuration Setters
 * ========================================================================= */

#if !defined(J2S_HAVE_EMBEDDED_GENERATED_H)
/* lib-only builds: generated schema absent; weak NULL resolution */
__attribute__((weak)) const j2s_schema_t *_j2s_default_schema(void);
#endif

j2s_err_t j2s_ctx_init(j2s_ctx *ctx, const j2s_schema_t *schema,
		       int root_struct_index)
{
	j2s_err_t rc;

	j2s_tls_clear_error();
	if (!ctx || !schema) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}

	memset(ctx, 0, sizeof(*ctx));
	ctx->magic = (int)schema->magic;
	ctx->num_obj = schema->num_obj;
	ctx->objs = schema->objs;
	ctx->num_struct = schema->num_struct;
	ctx->structs = schema->structs;
	ctx->num_enum = schema->num_enum;
	ctx->enums = schema->enums;
	ctx->num_enum_value = schema->num_enum_value;
	ctx->enum_values = schema->enum_values;
	ctx->num_desc = schema->num_desc;
	ctx->descs = schema->descs;
	ctx->root_index = (root_struct_index >= 0) ? root_struct_index
						   : schema->root_index;
	ctx->manage_data = true;
	ctx->float_mode = J2S_FLOAT_LEGACY;
	ctx->max_depth = (uint16_t)J2S_DEFAULT_MAX_DEPTH;

	rc = j2s_rt_build(ctx);
	if (rc != J2S_OK) {
		memset(ctx, 0, sizeof(*ctx));
		j2s_tls_set_error(rc, NULL);
		return rc;
	}
	return J2S_OK;
}

void j2s_ctx_deinit(j2s_ctx *ctx)
{
	if (!ctx)
		return;
	j2s_rt_destroy(ctx);
}

void j2s_init(j2s_ctx *ctx)
{
	j2s_tls_clear_error();
	if (!ctx) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return;
	}
	DBG("J2S version: %s\n", J2S_VERSION);

#if defined(J2S_HAVE_EMBEDDED_GENERATED_H)
	_j2s_init(ctx);
	ctx->manage_data = true;
	ctx->float_mode = J2S_FLOAT_LEGACY;
	if (ctx->max_depth == 0)
		ctx->max_depth = (uint16_t)J2S_DEFAULT_MAX_DEPTH;
	j2s_err_t rc = j2s_rt_build(ctx);
	if (rc != J2S_OK) {
		memset(ctx, 0, sizeof(*ctx));
		j2s_tls_set_error(rc, NULL);
	}
#else
	if (_j2s_default_schema && _j2s_default_schema() != NULL) {
		(void)j2s_ctx_init(ctx, _j2s_default_schema(), -1);
	} else {
		memset(ctx, 0, sizeof(*ctx));
		j2s_tls_set_error(J2S_ERR_SCHEMA, NULL);
	}
#endif
}

void j2s_deinit(j2s_ctx *ctx)
{
	j2s_ctx_deinit(ctx);
}

j2s_err_t j2s_set_alloc_hooks(j2s_ctx *ctx, const j2s_alloc_hooks_t *hooks)
{
	j2s_runtime_t *rt;

	j2s_tls_clear_error();
	if (!ctx) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	/* Forbid swapping hooks while tracked blocks are live */
	if (j2s_track_has_active(ctx)) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	if (!hooks) {
		memset(&ctx->hooks, 0, sizeof(ctx->hooks));
	} else {
		if ((hooks->alloc_fn == NULL) != (hooks->free_fn == NULL)) {
			j2s_tls_set_error(J2S_ERR_PARAM, NULL);
			return J2S_ERR_PARAM;
		}
		ctx->hooks = *hooks;
	}
	rt = j2s_rt_get_mut(ctx);
	if (rt) {
		track_spin_lock(&rt->track.lock);
		rt->track.free_fn = ctx->hooks.free_fn;
		rt->track.free_user = ctx->hooks.user;
		track_spin_unlock(&rt->track.lock);
	}
	return J2S_OK;
}

j2s_err_t j2s_set_float_mode(j2s_ctx *ctx, j2s_float_mode_t mode)
{
	j2s_tls_clear_error();
	if (!ctx ||
	    (mode != J2S_FLOAT_LEGACY && mode != J2S_FLOAT_SHORTEST)) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	ctx->float_mode = (uint8_t)mode;
	return J2S_OK;
}

j2s_err_t j2s_set_max_depth(j2s_ctx *ctx, uint16_t max_depth)
{
	j2s_tls_clear_error();
	if (!ctx || max_depth < J2S_MIN_MAX_DEPTH ||
	    max_depth > J2S_MAX_MAX_DEPTH) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	ctx->max_depth = max_depth;
	return J2S_OK;
}

void j2s_set_strict_mode(j2s_ctx *ctx, bool strict)
{
	if (ctx)
		ctx->strict_mode = strict;
}

void j2s_set_format_json(j2s_ctx *ctx, bool format)
{
	if (ctx)
		ctx->format_json = format;
}

void j2s_set_dump_desc(j2s_ctx *ctx, bool dump_desc)
{
	if (ctx)
		ctx->dump_desc = dump_desc;
}

void j2s_set_dump_enums(j2s_ctx *ctx, bool dump_enums)
{
	if (ctx)
		ctx->dump_enums = dump_enums;
}

void j2s_set_manage_data(j2s_ctx *ctx, bool manage)
{
	if (ctx)
		ctx->manage_data = manage;
}

/* =========================================================================
 * 6. TOCTOU-Free File I/O & Atomic File Cache
 *
 * File Envelope Format ("JS2F"):
 *   uint32_t env_magic = 0x4632534Au ("JS2F");
 *   uint32_t version   = 2;
 *   uint32_t auth_size; // <= 4096, must equal caller's auth_len
 *   uint32_t reserved  = 0;
 *   uint8_t  auth_data[auth_size];
 *   <J2S2 struct stream>
 * ========================================================================= */

#define J2S_CACHE_FILE_MAGIC 0x4632534Au /* "JS2F" */
#define J2S_CACHE_FILE_VER   2u

typedef struct {
	uint32_t env_magic;
	uint32_t version;
	uint32_t auth_size;
	uint32_t reserved;
} j2s_cache_file_hdr_t;

static j2s_err_t read_fd_all(int fd, struct stat *st_out, char **buf_out,
			     size_t *len_out)
{
	struct stat st;
	char *buf;
	size_t sz;
	j2s_err_t rc;

	if (fstat(fd, &st) < 0)
		return J2S_ERR_IO;
	if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
	    (uint64_t)st.st_size > J2S_MAX_INPUT_SIZE)
		return J2S_ERR_IO;

	sz = (size_t)st.st_size;
	buf = (char *)malloc(sz + 1u);
	if (!buf)
		return J2S_ERR_NOMEM;

	rc = j2s_read_exact_fd(fd, buf, sz);
	if (rc != J2S_OK) {
		free(buf);
		return J2S_ERR_IO;
	}
	buf[sz] = '\0';
	if (st_out)
		*st_out = st;
	*buf_out = buf;
	if (len_out)
		*len_out = sz;
	return J2S_OK;
}

void *j2s_read_file(const char *file, size_t *size)
{
	int fd;
	char *buf = NULL;
	size_t sz = 0;

	if (size)
		*size = 0;
	DASSERT_MSG(file != NULL, return NULL, "no such file: '<null>'\n");

	fd = open(file, O_RDONLY | O_CLOEXEC);
	DASSERT_MSG(fd >= 0, return NULL, "failed to open: '%s'\n", file);

	if (read_fd_all(fd, NULL, &buf, &sz) != J2S_OK) {
		ERR("failed to read: '%s'\n", file);
		close(fd);
		return NULL;
	}
	close(fd);
	if (size)
		*size = sz;
	return buf;
}

/*
 * Dynamically build explicit cache path only when J2S_CACHE is explicitly set
 * (and J2S_NO_CACHE is unset). Includes a path hash so /dir1/cfg.json and
 * /dir2/cfg.json do not collide.
 */
static char *derive_explicit_cache_path(const char *file)
{
	const char *prefix, *base;
	size_t plen, blen, total;
	uint32_t path_hash;
	char *out;

	if (!file || getenv("J2S_NO_CACHE") != NULL)
		return NULL;
	prefix = getenv("J2S_CACHE");
	if (!prefix || prefix[0] == '\0')
		return NULL;

	base = strrchr(file, '/');
	base = base ? (base + 1) : file;
	plen = strlen(prefix);
	blen = strlen(base);
	if (plen > 4096u || blen > 1024u)
		return NULL;

	path_hash = j2s_fnv1a32(file, strlen(file));
	total = plen + 1u + 8u + 1u + blen + 1u;
	out = (char *)malloc(total);
	if (!out)
		return NULL;
	snprintf(out, total, "%s-%08x-%s", prefix, path_hash, base);
	for (size_t i = plen + 10u; out[i] != '\0'; i++) {
		if (out[i] == '.')
			out[i] = '-';
	}
	return out;
}

j2s_err_t j2s_cache_save(const j2s_ctx *ctx, const char *struct_name,
			 const char *cache_path, const void *struct_ptr,
			 const void *auth, size_t auth_len)
{
	const char *slash;
	size_t dir_len, tmp_len;
	char *dir_path = NULL, *tmp_path = NULL;
	int tmp_fd = -1, dir_fd = -1, sidx;
	j2s_cache_file_hdr_t fh;
	j2s_err_t rc = J2S_ERR_IO;

	j2s_tls_clear_error();
	if (!ctx || !cache_path || cache_path[0] == '\0' || !struct_ptr) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	if (auth_len > J2S_CACHE_MAX_AUTH || (auth_len > 0 && !auth)) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	sidx = j2s_resolve_struct_index(ctx, struct_name);
	if (sidx < 0) {
		j2s_tls_set_error(J2S_ERR_PARSE, NULL);
		return J2S_ERR_PARSE;
	}

	slash = strrchr(cache_path, '/');
	if (slash) {
		dir_len = (slash == cache_path) ? 1u
						: (size_t)(slash - cache_path);
		dir_path = (char *)malloc(dir_len + 1u);
		if (!dir_path) {
			rc = J2S_ERR_NOMEM;
			goto fail;
		}
		memcpy(dir_path, cache_path, dir_len);
		dir_path[dir_len] = '\0';
	} else {
		dir_path = strdup(".");
		if (!dir_path) {
			rc = J2S_ERR_NOMEM;
			goto fail;
		}
		dir_len = 1u;
	}

	tmp_len = dir_len + 24u;
	tmp_path = (char *)malloc(tmp_len);
	if (!tmp_path) {
		rc = J2S_ERR_NOMEM;
		goto fail;
	}
	snprintf(tmp_path, tmp_len, "%s/.j2s-tmp-XXXXXX", dir_path);

	tmp_fd = mkstemp(tmp_path);
	if (tmp_fd < 0) {
		rc = J2S_ERR_IO;
		goto fail;
	}
	(void)fchmod(tmp_fd, S_IRUSR | S_IWUSR);

	memset(&fh, 0, sizeof(fh));
	fh.env_magic = J2S_CACHE_FILE_MAGIC;
	fh.version = J2S_CACHE_FILE_VER;
	fh.auth_size = (uint32_t)auth_len;

	rc = j2s_write_all_fd(tmp_fd, &fh, sizeof(fh));
	if (rc != J2S_OK)
		goto fail;
	if (auth_len > 0) {
		rc = j2s_write_all_fd(tmp_fd, auth, auth_len);
		if (rc != J2S_OK)
			goto fail;
	}
	rc = j2s_cache_write_fd(ctx, sidx, tmp_fd, struct_ptr);
	if (rc != J2S_OK)
		goto fail;

	if (fsync(tmp_fd) < 0) {
		rc = J2S_ERR_IO;
		goto fail;
	}
	if (close(tmp_fd) < 0) {
		tmp_fd = -1;
		rc = J2S_ERR_IO;
		goto fail;
	}
	tmp_fd = -1;

	if (rename(tmp_path, cache_path) < 0) {
		rc = J2S_ERR_IO;
		goto fail;
	}

	dir_fd = open(dir_path, O_RDONLY | O_CLOEXEC);
	if (dir_fd >= 0) {
		(void)fsync(dir_fd);
		close(dir_fd);
	}

	free(tmp_path);
	free(dir_path);
	return J2S_OK;

fail:
	if (tmp_fd >= 0)
		close(tmp_fd);
	if (tmp_path && tmp_path[0] != '\0')
		(void)unlink(tmp_path);
	free(tmp_path);
	free(dir_path);
	j2s_tls_set_error(rc, NULL);
	return rc;
}

j2s_err_t j2s_cache_load(j2s_ctx *ctx, const char *struct_name,
			 const char *cache_path, void *struct_ptr,
			 const void *auth, size_t auth_len)
{
	int fd = -1, sidx;
	struct stat st;
	j2s_cache_file_hdr_t fh;
	uint64_t rem_budget;
	uint8_t eof_probe;
	j2s_err_t rc;

	j2s_tls_clear_error();
	if (!ctx || !cache_path || cache_path[0] == '\0' || !struct_ptr) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	if (auth_len > J2S_CACHE_MAX_AUTH || (auth_len > 0 && !auth)) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	rc = j2s_ensure_ready(ctx);
	if (rc != J2S_OK) {
		j2s_tls_set_error(rc, NULL);
		return rc;
	}
	sidx = j2s_resolve_struct_index(ctx, struct_name);
	if (sidx < 0) {
		j2s_tls_set_error(J2S_ERR_PARSE, NULL);
		return J2S_ERR_PARSE;
	}

	/* Single-open O_NOFOLLOW + fstat eliminates symlink/owner TOCTOU */
	fd = open(cache_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		j2s_tls_set_error(J2S_ERR_IO, NULL);
		return J2S_ERR_IO;
	}
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != getuid() ||
	    (uint64_t)st.st_size < sizeof(fh) ||
	    (uint64_t)st.st_size > J2S_CACHE_MAX_BYTES) {
		close(fd);
		j2s_tls_set_error(J2S_ERR_CACHE, NULL);
		return J2S_ERR_CACHE;
	}

	rc = j2s_read_exact_fd(fd, &fh, sizeof(fh));
	if (rc != J2S_OK)
		goto out;
	if (fh.env_magic != J2S_CACHE_FILE_MAGIC ||
	    fh.version != J2S_CACHE_FILE_VER ||
	    fh.auth_size != (uint32_t)auth_len ||
	    (uint64_t)st.st_size < sizeof(fh) + (uint64_t)fh.auth_size) {
		rc = J2S_ERR_CACHE;
		goto out;
	}

	if (auth_len > 0) {
		void *abuf = malloc(auth_len);
		if (!abuf) {
			rc = J2S_ERR_NOMEM;
			goto out;
		}
		rc = j2s_read_exact_fd(fd, abuf, auth_len);
		if (rc == J2S_OK && memcmp(abuf, auth, auth_len) != 0)
			rc = J2S_ERR_CACHE;
		free(abuf);
		if (rc != J2S_OK)
			goto out;
	}

	rem_budget = (uint64_t)st.st_size - sizeof(fh) - (uint64_t)auth_len;
	rc = j2s_cache_read_fd(ctx, sidx, fd, struct_ptr, rem_budget);
	if (rc != J2S_OK)
		goto out;

	/* Reject trailing garbage bytes at end of cache file */
	if (read(fd, &eof_probe, 1u) != 0)
		rc = J2S_ERR_CACHE;

out:
	close(fd);
	if (rc != J2S_OK)
		j2s_tls_set_error(rc, NULL);
	return rc;
}

typedef struct {
	uint64_t dev;
	uint64_t ino;
	uint64_t size;
	int64_t mtime_sec;
	int64_t mtime_nsec;
	uint32_t schema_magic;
	uint32_t reserved;
} j2s_file_auth_t;

/* Single-open JSON file loader */
j2s_err_t j2s_apply_file(j2s_ctx *ctx, const char *struct_name,
			 const char *path, void *struct_ptr,
			 j2s_parse_err_t *err)
{
	int fd = -1, sidx;
	struct stat st;
	j2s_file_auth_t auth;
	char *cache_file = NULL, *buf = NULL;
	size_t len = 0;
	j2s_err_t rc;

	j2s_tls_clear_error();
	if (!ctx || !path || !struct_ptr) {
		j2s_tls_set_error(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	rc = j2s_ensure_ready(ctx);
	if (rc != J2S_OK) {
		j2s_tls_set_error(rc, NULL);
		return rc;
	}
	sidx = j2s_resolve_struct_index(ctx, struct_name);
	if (sidx < 0) {
		j2s_tls_set_error(J2S_ERR_PARSE, NULL);
		return J2S_ERR_PARSE;
	}

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		j2s_tls_set_error(J2S_ERR_IO, NULL);
		return J2S_ERR_IO;
	}
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		j2s_tls_set_error(J2S_ERR_IO, NULL);
		return J2S_ERR_IO;
	}

	memset(&auth, 0, sizeof(auth));
	auth.dev = (uint64_t)st.st_dev;
	auth.ino = (uint64_t)st.st_ino;
	auth.size = (uint64_t)st.st_size;
	auth.mtime_sec = (int64_t)st.st_mtim.tv_sec;
	auth.mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
	auth.schema_magic = j2s_effective_schema_magic(ctx);

	cache_file = derive_explicit_cache_path(path);
	if (cache_file) {
		if (j2s_cache_load(ctx, struct_name, cache_file, struct_ptr,
				   &auth, sizeof(auth)) == J2S_OK) {
			free(cache_file);
			close(fd);
			return J2S_OK;
		}
	}

	rc = read_fd_all(fd, NULL, &buf, &len);
	close(fd);
	if (rc != J2S_OK) {
		free(cache_file);
		j2s_tls_set_error(rc, NULL);
		return rc;
	}

	/*
	 * Zero non-present scalar fields like the legacy j2s_json_file_to_struct while
	 * keeping existing tracked pointers intact so j2s_apply_str_ex retires
	 * them cleanly without leaking on repeated file_to_struct calls.
	 */
	rc = j2s_apply_str_internal(ctx, struct_name, buf, len, struct_ptr, true, err);
	free(buf);

	if (rc == J2S_OK && cache_file) {
		(void)j2s_cache_save(ctx, struct_name, cache_file, struct_ptr,
				     &auth, sizeof(auth));
	}
	free(cache_file);
	return rc;
}

/* =========================================================================
 * 7. Exact Legacy String & Cache Compatibility Wrappers
 * ========================================================================= */

int j2s_load_struct_cache(j2s_ctx *ctx, const char *cache_file, void *ptr,
			  void *auth_data, int auth_size)
{
	const void *eff_auth = (auth_data && auth_size > 0) ? auth_data : NULL;
	size_t eff_len = (auth_data && auth_size > 0) ? (size_t)auth_size : 0u;

	if (!cache_file || auth_size < 0)
		return -1;
	return j2s_cache_load(ctx, NULL, cache_file, ptr, eff_auth, eff_len) ==
		       J2S_OK
		       ? 0
		       : -1;
}

void j2s_save_struct_cache(j2s_ctx *ctx, const char *cache_file, void *ptr,
			   void *auth_data, int auth_size)
{
	const void *eff_auth = (auth_data && auth_size > 0) ? auth_data : NULL;
	size_t eff_len = (auth_data && auth_size > 0) ? (size_t)auth_size : 0u;

	if (!cache_file || auth_size < 0)
		return;
	(void)j2s_cache_save(ctx, NULL, cache_file, ptr, eff_auth, eff_len);
}

int j2s_json_file_to_struct(j2s_ctx *ctx, const char *file, void *ptr)
{
	DASSERT_MSG(file != NULL, return -1, "no such file: '<null>'\n");
	return j2s_apply_file(ctx, NULL, file, ptr, NULL) == J2S_OK ? 0 : -1;
}

char *j2s_dump_struct(j2s_ctx *ctx, const char *name, void *ptr)
{
	if (!ctx || j2s_ensure_ready(ctx) != J2S_OK)
		return NULL;
	return j2s_dump_ex(ctx, name, ptr, NULL, NULL);
}

char *j2s_dump_template_struct(j2s_ctx *ctx, const char *name)
{
	if (!ctx || j2s_ensure_ready(ctx) != J2S_OK)
		return NULL;
	return j2s_template_dump(ctx, name, NULL, NULL);
}

int j2s_modify_struct(j2s_ctx *ctx, const char *str, void *ptr)
{
	if (!ctx || !str || !ptr)
		return -1;
	return j2s_apply_str_ex(ctx, NULL, str, strlen(str), ptr, NULL) ==
		       J2S_OK
		       ? 0
		       : -1;
}

char *j2s_query_struct(j2s_ctx *ctx, const char *str, void *ptr)
{
	char *out = NULL;

	if (!ctx || !str || !ptr || j2s_ensure_ready(ctx) != J2S_OK)
		return NULL;
	if (j2s_query_str(ctx, NULL, str, strlen(str), ptr, &out, NULL, NULL) !=
	    J2S_OK)
		return NULL;
	return out;
}
