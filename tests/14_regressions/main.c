/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "j2s.h"
#include "j2s_compat.h"
#include "common.h" /* DASSERT (test helper) */
#include "../../src/j2s_internal.h"
#include "input.h"

/* 1. Deep (300-level) and cyclic standalone DOM print -> J2S_ERR_DEPTH */
static void test_deep_and_cyclic_dom_print(void)
{
	j2s_json_t *root = j2s_json_create_standalone(J2S_JSON_ARR);
	DASSERT(root != NULL, exit(1));
	j2s_arena_t *arena = root->owned_arena;
	DASSERT(arena != NULL, exit(1));

	j2s_json_t *cur = root;
	for (int i = 0; i < 300; i++) {
		j2s_json_t *child = j2s_json_new_node(arena, J2S_JSON_ARR);
		DASSERT(child != NULL, exit(1));
		DASSERT(j2s_json_arr_append(cur, child), exit(1));
		cur = child;
	}

	DASSERT(j2s_json_print(root, false, J2S_FLOAT_LEGACY, NULL) == NULL,
		exit(1));
	DASSERT(j2s_last_error(NULL) == J2S_ERR_DEPTH, exit(1));

	j2s_buf_t b;
	j2s_buf_init(&b);
	DASSERT(j2s_json_print_to_buf(root, false, J2S_FLOAT_LEGACY, &b) ==
			J2S_ERR_DEPTH,
		exit(1));
	j2s_buf_free(&b);
	j2s_json_node_free(root);

	/* Cyclic DOM: node -> node */
	j2s_json_t *cyc = j2s_json_create_standalone(J2S_JSON_ARR);
	DASSERT(cyc != NULL, exit(1));
	DASSERT(j2s_json_arr_append(cyc, cyc), exit(1));
	DASSERT(j2s_json_print(cyc, false, J2S_FLOAT_LEGACY, NULL) == NULL,
		exit(1));
	DASSERT(j2s_last_error(NULL) == J2S_ERR_DEPTH, exit(1));
	j2s_json_node_free(cyc);
}

/* 2. Invalid UTF-8, UTF-8 BOM column tracking, trailing comma message */
static void test_utf8_bom_and_trailing_comma(void)
{
	static const char *const bad_utf8[] = {
		"{\"s\":\"\xC0\xAF\"}",		/* overlong */
		"{\"s\":\"\xED\xA0\x80\"}",	/* surrogate */
		"{\"s\":\"\x80\"}",		/* lone continuation */
		"{\"s\":\"\xE2\x82\"}",		/* truncated 3-byte */
		"{\"s\":\"\xFF\"}",		/* invalid byte */
	};
	j2s_json_doc_t *doc = NULL;
	j2s_parse_err_t err;

	for (size_t i = 0; i < sizeof(bad_utf8) / sizeof(bad_utf8[0]); i++) {
		doc = NULL;
		DASSERT(j2s_json_parse(bad_utf8[i], strlen(bad_utf8[i]), 16,
				       &doc, &err) == J2S_ERR_PARSE,
			exit(1));
		DASSERT(doc == NULL, exit(1));
	}

	/* UTF-8 BOM skip gives col == 4 for the error right after the BOM */
	const char *bom_bad = "\xEF\xBB\xBF" "x";
	doc = NULL;
	memset(&err, 0, sizeof(err));
	DASSERT(j2s_json_parse(bom_bad, strlen(bom_bad), 16, &doc, &err) ==
			J2S_ERR_PARSE,
		exit(1));
	DASSERT(doc == NULL && err.col == 4u, exit(1));

	/* Trailing comma in object reports "trailing comma" */
	const char *tc = "{\"a\":1,}";
	doc = NULL;
	memset(&err, 0, sizeof(err));
	DASSERT(j2s_json_parse(tc, strlen(tc), 16, &doc, &err) ==
			J2S_ERR_PARSE,
		exit(1));
	DASSERT(doc == NULL && strstr(err.msg, "trailing comma") != NULL,
		exit(1));
}

/* 3. SIZE_MAX / UINT32_MAX overflow guards */
static void test_overflow_guards(void)
{
	j2s_json_t *obj = j2s_json_create_standalone(J2S_JSON_OBJ);
	DASSERT(obj != NULL, exit(1));
	j2s_arena_t *arena = obj->owned_arena;
	j2s_json_t *val = j2s_json_new_i64(arena, 1);
	j2s_json_t *snode = j2s_json_new_str(arena, "ok", 2);
	DASSERT(val != NULL && snode != NULL, exit(1));

	DASSERT(!j2s_json_obj_add(arena, obj, "k", (size_t)UINT32_MAX, val),
		exit(1));
	DASSERT(!j2s_json_obj_add(arena, obj, "k", SIZE_MAX, val), exit(1));
	DASSERT(!j2s_json_set_str(arena, snode, "x", SIZE_MAX), exit(1));
	DASSERT(j2s_json_obj_get_hashed(arena, obj, "k", UINT32_MAX, 0u) ==
			NULL,
		exit(1));
	DASSERT(j2s_json_obj_get(arena, obj, NULL) == NULL, exit(1));

	j2s_buf_t b;
	j2s_buf_init(&b);
	DASSERT(!j2s_buf_append_escaped(&b, "x", SIZE_MAX), exit(1));
	DASSERT(!j2s_buf_append_escaped(&b, "x", SIZE_MAX - 1u), exit(1));
	j2s_buf_free(&b);

	j2s_json_node_free(obj);
}

/* 4. j2s_buf_init_fixed and j2s_buf_init_cap exact sizing */
static void test_fixed_and_cap_buf(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	char storage[512];
	char small[8];
	j2s_buf_t fb;

	memset(&cfg, 0, sizeof(cfg));
	cfg.count = 42;
	cfg.mode = REG_MODE_ON;

	j2s_init(&ctx);
	j2s_set_format_json(&ctx, false);

	/* Normal zero-heap dump into fixed buffer */
	j2s_buf_init_fixed(&fb, storage, sizeof(storage));
	DASSERT(fb.fixed && fb.cap == sizeof(storage) && !fb.failed, exit(1));
	DASSERT(j2s_dump_to_buf(&ctx, NULL, &cfg, NULL, &fb) == J2S_OK,
		exit(1));
	DASSERT(fb.len > 0 && strstr(fb.data, "\"count\":42") != NULL, exit(1));
	DASSERT(j2s_buf_steal(&fb, NULL) == NULL, exit(1));
	j2s_buf_free(&fb);

	/* Overflow returns J2S_ERR_NOMEM and restores checkpoint */
	j2s_buf_init_fixed(&fb, small, sizeof(small));
	DASSERT(j2s_dump_to_buf(&ctx, NULL, &cfg, NULL, &fb) == J2S_ERR_NOMEM,
		exit(1));
	DASSERT(fb.len == 0u && !fb.failed && fb.data[0] == '\0', exit(1));
	DASSERT(j2s_buf_steal(&fb, NULL) == NULL, exit(1));
	j2s_buf_free(&fb);

	/* Exact initial capacity (no off-by-one doubling) */
	j2s_buf_t cb;
	j2s_buf_init_cap(&cb, 256u);
	DASSERT(cb.cap == 256u && !cb.failed && cb.data != NULL, exit(1));
	j2s_buf_free(&cb);

	j2s_deinit(&ctx);
}

/* 5. Schema validator edge cases */
static void test_schema_validator_regressions(void)
{
	/* Accepts empty struct {} and dumps "{}" */
	static const j2s_struct empty_st[1] = {
		{ .name = "empty_cfg", .child_index = -1, .struct_size = 0 },
	};
	j2s_schema_t empty_sc = {
		.magic = 0x101u,
		.root_index = 0,
		.num_obj = 0,
		.num_struct = 1,
		.structs = empty_st,
	};
	j2s_ctx ectx;
	uint8_t dummy = 0;
	DASSERT(j2s_validate_schema(&empty_sc) == J2S_OK, exit(1));
	DASSERT(j2s_ctx_init(&ectx, &empty_sc, 0) == J2S_OK, exit(1));
	j2s_set_format_json(&ectx, false);
	char *edump = j2s_dump(&ectx, &dummy, NULL);
	DASSERT(edump != NULL && strcmp(edump, "{}") == 0, exit(1));
	j2s_free_str(edump);
	j2s_ctx_deinit(&ectx);

	/* Rejects cross-struct len_index */
	static const j2s_obj xlen_objs[2] = {
		{ .name = "arr", .type = J2S_TYPE_INT_32,
		  .flags = J2S_FLAG_POINTER, .offset = 0,
		  .elem_size = 4, .num_elem = 1, .base_elem_size = 4,
		  .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = 1 },
		{ .name = "other_len", .type = J2S_TYPE_UINT_32, .flags = 0,
		  .offset = 0, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 },
	};
	static const j2s_struct xlen_st[2] = {
		{ .name = "s_a", .child_index = 0, .struct_size = 8 },
		{ .name = "s_b", .child_index = 1, .struct_size = 4 },
	};
	j2s_schema_t xlen_sc = {
		.magic = 0x102u, .root_index = 0, .num_obj = 2, .num_struct = 2,
		.objs = xlen_objs, .structs = xlen_st,
	};
	DASSERT(j2s_validate_schema(&xlen_sc) == J2S_ERR_SCHEMA, exit(1));

	/* Rejects non-int32_t enum */
	static const j2s_enum_value evs[1] = { { .name = "EV_A", .value = 0 } };
	static const j2s_enum ens[1] = {
		{ .name = "en_a", .value_index = 0, .num_value = 1 },
	};
	static const j2s_obj bad_en_obj[1] = {
		{ .name = "f", .type = J2S_TYPE_INT_16, .flags = 0,
		  .offset = 0, .elem_size = 2, .num_elem = 1,
		  .base_elem_size = 2, .next_index = -1, .struct_index = -1,
		  .enum_index = 0, .len_index = -1 },
	};
	static const j2s_struct one_st[1] = {
		{ .name = "st_one", .child_index = 0, .struct_size = 4 },
	};
	j2s_schema_t bad_en_sc = {
		.magic = 0x103u, .root_index = 0, .num_obj = 1, .num_struct = 1,
		.num_enum = 1, .num_enum_value = 1,
		.objs = bad_en_obj, .structs = one_st,
		.enums = ens, .enum_values = evs,
	};
	DASSERT(j2s_validate_schema(&bad_en_sc) == J2S_ERR_SCHEMA, exit(1));

	/* Rejects duplicate struct name */
	static const j2s_struct dup_st[2] = {
		{ .name = "dup_s", .child_index = -1, .struct_size = 0 },
		{ .name = "dup_s", .child_index = -1, .struct_size = 0 },
	};
	j2s_schema_t dup_st_sc = {
		.magic = 0x104u, .root_index = 0, .num_obj = 0, .num_struct = 2,
		.structs = dup_st,
	};
	DASSERT(j2s_validate_schema(&dup_st_sc) == J2S_ERR_SCHEMA, exit(1));

	/* Rejects duplicate field name */
	static const j2s_obj dup_f_objs[2] = {
		{ .name = "same", .type = J2S_TYPE_INT_32, .flags = 0,
		  .offset = 0, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = 1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 },
		{ .name = "same", .type = J2S_TYPE_INT_32, .flags = 0,
		  .offset = 4, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 },
	};
	static const j2s_struct dup_f_st[1] = {
		{ .name = "st_df", .child_index = 0, .struct_size = 8 },
	};
	j2s_schema_t dup_f_sc = {
		.magic = 0x105u, .root_index = 0, .num_obj = 2, .num_struct = 1,
		.objs = dup_f_objs, .structs = dup_f_st,
	};
	DASSERT(j2s_validate_schema(&dup_f_sc) == J2S_ERR_SCHEMA, exit(1));

	/* Rejects enum value_index + num_value overflow */
	static const j2s_enum ovf_en[1] = {
		{ .name = "en_ovf", .value_index = INT32_MAX, .num_value = 2 },
	};
	j2s_schema_t ovf_en_sc = {
		.magic = 0x106u, .root_index = 0, .num_obj = 0, .num_struct = 1,
		.num_enum = 1, .num_enum_value = 1,
		.structs = empty_st, .enums = ovf_en, .enum_values = evs,
	};
	DASSERT(j2s_validate_schema(&ovf_en_sc) == J2S_ERR_SCHEMA, exit(1));

	/* Rejects struct_index != -1 on non-struct */
	static const j2s_obj bad_si_obj[1] = {
		{ .name = "n", .type = J2S_TYPE_INT_32, .flags = 0,
		  .offset = 0, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = 0,
		  .enum_index = -1, .len_index = -1 },
	};
	j2s_schema_t bad_si_sc = {
		.magic = 0x107u, .root_index = 0, .num_obj = 1, .num_struct = 1,
		.objs = bad_si_obj, .structs = one_st,
	};
	DASSERT(j2s_validate_schema(&bad_si_sc) == J2S_ERR_SCHEMA, exit(1));
}

/* 6. uint8_t len truncation & strict_mode <name>_len mismatch */
static void test_len_truncation_and_strict_mismatch(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	j2s_buf_t b;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);

	/* Build JSON array with 256 elements (overflows uint8_t tiny_arr_len) */
	j2s_buf_init(&b);
	DASSERT(j2s_buf_append_cstr(&b, "{\"count\":123,\"tiny_arr\":["),
		exit(1));
	for (int i = 0; i < 256; i++) {
		if (i > 0)
			DASSERT(j2s_buf_putc(&b, ','), exit(1));
		DASSERT(j2s_buf_append_i64(&b, i & 0x7f), exit(1));
	}
	DASSERT(j2s_buf_append_cstr(&b, "]}"), exit(1));

	DASSERT(j2s_apply_str(&ctx, b.data, b.len, &cfg, NULL) == J2S_ERR_RANGE,
		exit(1));
	DASSERT(cfg.tiny_arr == NULL && cfg.tiny_arr_len == 0 && cfg.count == 0,
		exit(1));
	j2s_buf_free(&b);

	/* strict_mode <name>_len mismatch rejected with J2S_ERR_RANGE */
	j2s_set_strict_mode(&ctx, true);
	const char *bad_len = "{\"dyn_vals_len\":5,\"dyn_vals\":[1,2]}";
	DASSERT(j2s_apply_str(&ctx, bad_len, strlen(bad_len), &cfg, NULL) ==
			J2S_ERR_RANGE,
		exit(1));
	DASSERT(cfg.dyn_vals == NULL && cfg.dyn_vals_len == 0, exit(1));
	j2s_set_strict_mode(&ctx, false);

	j2s_deinit(&ctx);
}

/* 7. Binary cache schema_magic mismatch & cross-dir J2S_CACHE isolation */
static void test_cache_magic_and_cross_dir_isolation(void)
{
	char cpath[128], dir1[128], dir2[128], f1[192], f2[192], pfx[128];
	pid_t pid = getpid();
	j2s_ctx ctx, ctx2;
	reg_cfg_t src, dst;

	snprintf(cpath, sizeof(cpath), "/tmp/.j2s-t14-%d.cache", (int)pid);
	snprintf(dir1, sizeof(dir1), "/tmp/.j2s-t14-d1-%d", (int)pid);
	snprintf(dir2, sizeof(dir2), "/tmp/.j2s-t14-d2-%d", (int)pid);
	snprintf(f1, sizeof(f1), "%s/cfg.json", dir1);
	snprintf(f2, sizeof(f2), "%s/cfg.json", dir2);
	snprintf(pfx, sizeof(pfx), "/tmp/.j2s-t14-pfx-%d", (int)pid);
	unlink(cpath);

	j2s_init(&ctx);
	memset(&src, 0, sizeof(src));
	memset(&dst, 0, sizeof(dst));
	src.count = 55;
	src.name = (char *)"magic-ok";
	DASSERT(j2s_cache_save(&ctx, NULL, cpath, &src, NULL, 0) == J2S_OK,
		exit(1));

	/* Second context with identical layout but different schema magic */
	j2s_schema_t sc2 = {
		.magic = (uint32_t)ctx.magic ^ 0x12345678u,
		.root_index = ctx.root_index,
		.num_obj = ctx.num_obj,
		.num_struct = ctx.num_struct,
		.num_enum = ctx.num_enum,
		.num_enum_value = ctx.num_enum_value,
		.num_desc = ctx.num_desc,
		.objs = ctx.objs,
		.structs = ctx.structs,
		.enums = ctx.enums,
		.enum_values = ctx.enum_values,
		.descs = ctx.descs,
	};
	DASSERT(j2s_ctx_init(&ctx2, &sc2, ctx.root_index) == J2S_OK, exit(1));
	DASSERT(j2s_cache_load(&ctx2, NULL, cpath, &dst, NULL, 0) ==
			J2S_ERR_CACHE,
		exit(1));
	DASSERT(dst.count == 0 && dst.name == NULL, exit(1));
	j2s_ctx_deinit(&ctx2);
	unlink(cpath);

	/* Cross-dir J2S_CACHE produces distinct files with no collision */
	uint32_t h1 = j2s_fnv1a32(f1, strlen(f1));
	uint32_t h2 = j2s_fnv1a32(f2, strlen(f2));
	DASSERT(h1 != h2, exit(1));

	char cache1[256], cache2[256];
	snprintf(cache1, sizeof(cache1), "%s-%08x-cfg-json", pfx, h1);
	snprintf(cache2, sizeof(cache2), "%s-%08x-cfg-json", pfx, h2);
	unlink(cache1);
	unlink(cache2);
	unlink(f1);
	unlink(f2);
	rmdir(dir1);
	rmdir(dir2);
	DASSERT(mkdir(dir1, 0700) == 0 && mkdir(dir2, 0700) == 0, exit(1));

	FILE *fp1 = fopen(f1, "wb");
	FILE *fp2 = fopen(f2, "wb");
	DASSERT(fp1 != NULL && fp2 != NULL, exit(1));
	fputs("{\"count\":11,\"name\":\"from_d1\"}", fp1);
	fputs("{\"count\":22,\"name\":\"from_d2\"}", fp2);
	fclose(fp1);
	fclose(fp2);

	setenv("J2S_CACHE", pfx, 1);
	unsetenv("J2S_NO_CACHE");

	DASSERT(j2s_apply_file(&ctx, NULL, f1, &dst, NULL) == J2S_OK, exit(1));
	DASSERT(dst.count == 11 && strcmp(dst.name, "from_d1") == 0, exit(1));
	DASSERT(j2s_apply_file(&ctx, NULL, f2, &dst, NULL) == J2S_OK, exit(1));
	DASSERT(dst.count == 22 && strcmp(dst.name, "from_d2") == 0, exit(1));
	DASSERT(access(cache1, F_OK) == 0 && access(cache2, F_OK) == 0,
		exit(1));

	unsetenv("J2S_CACHE");
	unlink(cache1);
	unlink(cache2);
	unlink(f1);
	unlink(f2);
	rmdir(dir1);
	rmdir(dir2);
	j2s_deinit(&ctx);
}

/* 8. New API setters, j2s_query_ex, and const j2s_enums_to_json */
static void test_new_api_surface(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.count = 9;
	cfg.mode = REG_MODE_ON;
	cfg.name = (char *)"api";

	j2s_init(&ctx);
	j2s_set_format_json(&ctx, false);
	DASSERT(!ctx.format_json, exit(1));
	j2s_set_dump_desc(&ctx, true);
	DASSERT(ctx.dump_desc, exit(1));
	j2s_set_dump_desc(&ctx, false);
	j2s_set_dump_enums(&ctx, true);
	DASSERT(ctx.dump_enums, exit(1));
	j2s_set_dump_enums(&ctx, false);
	j2s_set_manage_data(&ctx, false);
	DASSERT(!ctx.manage_data, exit(1));
	j2s_set_manage_data(&ctx, true);

	const j2s_ctx *cctx = &ctx;
	j2s_dump_opts_t opts = {
		.pretty = false,
		.dump_desc = false,
		.dump_enums = false,
		.float_mode = J2S_FLOAT_SHORTEST,
	};
	const char *q = "{\"count\":0,\"mode\":\"\",\"name\":\"\"}";
	char *qout = j2s_query_ex(cctx, q, strlen(q), &cfg, &opts, NULL);
	DASSERT(qout != NULL, exit(1));
	DASSERT(strstr(qout, "\"count\":9") != NULL &&
			strstr(qout, "\"mode\":\"REG_MODE_ON\"") != NULL &&
			strstr(qout, "\"name\":\"api\"") != NULL,
		exit(1));
	j2s_free_str(qout);

	j2s_json_t *edom = j2s_enums_to_json(cctx);
	DASSERT(edom != NULL && edom->type == J2S_JSON_OBJ, exit(1));
	j2s_json_node_free(edom);

	j2s_deinit(&ctx);
}

/* 9. j2s_apply_str parity & rollback */
static void test_apply_parity_and_rollback(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);

	/* Duplicate keys (last-key-wins) + extremes */
	const char *dup_and_ext =
		"{\"count\":1,\"count\":2,"
		"\"s64\":-9223372036854775808,"
		"\"u64\":18446744073709551615,"
		"\"name\":\"init\","
		"\"dyn_vals_len\":2,\"dyn_vals\":[10,20],"
		"\"fixed_arr\":[1,2,3,4]}";
	DASSERT(j2s_apply_str(&ctx, dup_and_ext, strlen(dup_and_ext), &cfg,
			      NULL) == J2S_OK,
		exit(1));
	DASSERT(cfg.count == 2 && cfg.s64 == INT64_MIN &&
			cfg.u64 == UINT64_MAX &&
			strcmp(cfg.name, "init") == 0 &&
			cfg.dyn_vals_len == 2 && cfg.dyn_vals[0] == 10 &&
			cfg.dyn_vals[1] == 20,
		exit(1));

	/* <name>_len after <name> */
	const char *len_after = "{\"dyn_vals\":[30,40,50],\"dyn_vals_len\":3}";
	DASSERT(j2s_apply_str(&ctx, len_after, strlen(len_after), &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(cfg.dyn_vals_len == 3 && cfg.dyn_vals[0] == 30 &&
			cfg.dyn_vals[2] == 50,
		exit(1));

	/* INT64_MAX */
	const char *s64_max = "{\"s64\":9223372036854775807}";
	DASSERT(j2s_apply_str(&ctx, s64_max, strlen(s64_max), &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(cfg.s64 == INT64_MAX, exit(1));

	/* Escaped \u0040 key for @fixed_arr_index */
	const char *esc_idx =
		"{\"\\u0040fixed_arr_index\":[1,3],\"fixed_arr\":[111,333]}";
	DASSERT(j2s_apply_str(&ctx, esc_idx, strlen(esc_idx), &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(cfg.fixed_arr[0] == 1 && cfg.fixed_arr[1] == 111 &&
			cfg.fixed_arr[2] == 3 && cfg.fixed_arr[3] == 333,
		exit(1));

	/* Late syntax error leaves prior scalar & dynamic state untouched */
	const char *late_syntax =
		"{\"count\":999,\"name\":\"boom\",\"dyn_vals\":[7,8],BROKEN}";
	DASSERT(j2s_apply_str(&ctx, late_syntax, strlen(late_syntax), &cfg,
			      NULL) == J2S_ERR_PARSE,
		exit(1));
	DASSERT(cfg.count == 2 && strcmp(cfg.name, "init") == 0 &&
			cfg.dyn_vals_len == 3 && cfg.dyn_vals[0] == 30 &&
			cfg.dyn_vals[2] == 50,
		exit(1));

	/* Mid-apply error after scalar & dynamic mutations rolls back cleanly */
	j2s_buf_t b;
	j2s_buf_init(&b);
	DASSERT(j2s_buf_append_cstr(
			&b, "{\"count\":777,\"name\":\"mid\","
			    "\"dyn_vals\":[9],\"tiny_arr\":["),
		exit(1));
	for (int i = 0; i < 256; i++) {
		if (i > 0)
			DASSERT(j2s_buf_putc(&b, ','), exit(1));
		DASSERT(j2s_buf_append_i64(&b, 1), exit(1));
	}
	DASSERT(j2s_buf_append_cstr(&b, "]}"), exit(1));
	DASSERT(j2s_apply_str(&ctx, b.data, b.len, &cfg, NULL) == J2S_ERR_RANGE,
		exit(1));
	DASSERT(cfg.count == 2 && strcmp(cfg.name, "init") == 0 &&
			cfg.dyn_vals_len == 3 && cfg.dyn_vals[0] == 30 &&
			cfg.tiny_arr == NULL,
		exit(1));
	j2s_buf_free(&b);

	j2s_deinit(&ctx);
}

/* 10. Double parsing edge cases via j2s_json_parse */
static void test_double_parse_edges(void)
{
	j2s_json_doc_t *doc = NULL;
	j2s_json_t *n;

	DASSERT(j2s_json_parse("{\"x\":0e9999}", 12, 8, &doc, NULL) == J2S_OK,
		exit(1));
	n = j2s_json_obj_get(j2s_json_doc_arena(doc), j2s_json_doc_root(doc),
			     "x");
	DASSERT(n && n->v.f64 == 0.0 && !signbit(n->v.f64), exit(1));
	j2s_json_free(doc);

	doc = NULL;
	DASSERT(j2s_json_parse("{\"x\":-0e9999}", 13, 8, &doc, NULL) == J2S_OK,
		exit(1));
	n = j2s_json_obj_get(j2s_json_doc_arena(doc), j2s_json_doc_root(doc),
			     "x");
	DASSERT(n && n->v.f64 == 0.0 && signbit(n->v.f64), exit(1));
	j2s_json_free(doc);

	doc = NULL;
	DASSERT(j2s_json_parse("{\"x\":1e-323}", 12, 8, &doc, NULL) == J2S_OK,
		exit(1));
	n = j2s_json_obj_get(j2s_json_doc_arena(doc), j2s_json_doc_root(doc),
			     "x");
	DASSERT(n && n->num_kind == J2S_NUM_F64 && n->v.f64 > 0.0 &&
			n->v.f64 < 1e-322,
		exit(1));
	j2s_json_free(doc);

	const char *d2 = "{\"x\":1.234567890123456789e-300}";
	doc = NULL;
	DASSERT(j2s_json_parse(d2, strlen(d2), 8, &doc, NULL) == J2S_OK,
		exit(1));
	n = j2s_json_obj_get(j2s_json_doc_arena(doc), j2s_json_doc_root(doc),
			     "x");
	DASSERT(n && n->num_kind == J2S_NUM_F64 &&
			fabs(n->v.f64 - 1.234567890123456789e-300) < 1e-314,
		exit(1));
	j2s_json_free(doc);

	doc = NULL;
	DASSERT(j2s_json_parse("{\"x\":1e309}", 11, 8, &doc, NULL) ==
			J2S_ERR_PARSE,
		exit(1));
	DASSERT(doc == NULL, exit(1));
}

/* 11. Default weak-override fast path & j2s_init failure clearing ctx */
static void test_uncommitted_txn_and_init_fail_clear(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	j2s_txn_t txn;
	j2s_err_t rc = J2S_OK;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);
	DASSERT(!j2s_track_has_active(&ctx), exit(1));

	DASSERT(j2s_txn_init(&txn, &ctx, &cfg, sizeof(cfg)) == J2S_OK, exit(1));
	void *p = j2s_txn_alloc(&txn, 64u, &rc);
	DASSERT(p != NULL && rc == J2S_OK, exit(1));
	/* Uncommitted j2s_txn_alloc does not pollute j2s_track_has_active */
	DASSERT(!j2s_track_has_active(&ctx), exit(1));
	j2s_txn_abort(&txn);
	DASSERT(!j2s_track_has_active(&ctx), exit(1));
	j2s_deinit(&ctx);

	/* j2s_ctx_init failure clears ctx cleanly */
	j2s_ctx bad_ctx;
	j2s_schema_t bad_sc;
	memset(&bad_ctx, 0xA5, sizeof(bad_ctx));
	memset(&bad_sc, 0, sizeof(bad_sc));
	DASSERT(j2s_ctx_init(&bad_ctx, NULL, 0) == J2S_ERR_PARAM, exit(1));
	DASSERT(j2s_ctx_init(&bad_ctx, &bad_sc, 0) == J2S_ERR_SCHEMA, exit(1));
	DASSERT(bad_ctx.objs == NULL && bad_ctx.structs == NULL &&
			bad_ctx.priv == NULL,
		exit(1));
}

/* 12. C-01: Orphan <name>_len rejection & non-array <name> + <name>_len */
static void test_c01_orphan_len(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	j2s_parse_err_t perr;
	char *dumped = NULL;
	char *qout = NULL;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);
	j2s_set_format_json(&ctx, false);

	/* Seed valid 3-element dynamic array */
	const char *init = "{\"count\":7,\"dyn_vals\":[10,20,30],\"dyn_vals_len\":3}";
	DASSERT(j2s_apply_str(&ctx, init, strlen(init), &cfg, &perr) == J2S_OK,
		exit(1));
	DASSERT(cfg.dyn_vals_len == 3 && cfg.dyn_vals != NULL, exit(1));

	/* Orphan <name>_len rejected in BOTH non-strict and strict (streaming + DOM) */
	const char *orphans[] = {
		"{\"count\":99,\"dyn_vals_len\":100}",
		"{\"@_x\":0,\"count\":99,\"dyn_vals_len\":100}",
		"{\"count\":88,\"count\":99,\"dyn_vals_len\":100}",
	};
	for (int s = 0; s < 2; s++) {
		j2s_set_strict_mode(&ctx, s != 0);
		for (size_t i = 0; i < sizeof(orphans) / sizeof(orphans[0]);
		     i++) {
			memset(&perr, 0, sizeof(perr));
			DASSERT(j2s_apply_str(&ctx, orphans[i],
					      strlen(orphans[i]), &cfg,
					      &perr) == J2S_ERR_RANGE,
				exit(1));
			DASSERT(perr.code == J2S_ERR_RANGE && perr.line > 0u &&
					perr.col > 0u && perr.msg[0] != '\0',
				exit(1));
			/* Transaction rolled back: count, pointer, len intact */
			DASSERT(cfg.count == 7 && cfg.dyn_vals_len == 3 &&
					cfg.dyn_vals[0] == 10 &&
					cfg.dyn_vals[2] == 30,
				exit(1));
		}
	}

	/* Dump must still read exactly 3 elements with no heap OOB under ASan */
	dumped = j2s_dump(&ctx, &cfg, NULL);
	DASSERT(dumped != NULL &&
			strstr(dumped, "\"dyn_vals\":[10,20,30]") != NULL,
		exit(1));
	j2s_free_str(dumped);

	/* Query path MUST still allow standalone {"dyn_vals_len":0} */
	j2s_set_strict_mode(&ctx, false);
	const char *qlen = "{\"dyn_vals_len\":0}";
	DASSERT(j2s_query_str(&ctx, NULL, qlen, strlen(qlen), &cfg, &qout, NULL,
			      &perr) == J2S_OK,
		exit(1));
	DASSERT(qout != NULL && strcmp(qout, "{\"dyn_vals_len\":3}") == 0,
		exit(1));
	j2s_free_str(qout);

	/* Non-array <name> paired with <name>_len (both key orders, streaming + DOM) */
	const char *nonarr[] = {
		"{\"dyn_vals\":123,\"dyn_vals_len\":100}",
		"{\"dyn_vals_len\":100,\"dyn_vals\":123}",
		"{\"@_x\":0,\"dyn_vals\":123,\"dyn_vals_len\":100}",
		"{\"@_x\":0,\"dyn_vals_len\":100,\"dyn_vals\":123}",
	};
	for (size_t i = 0; i < sizeof(nonarr) / sizeof(nonarr[0]); i++) {
		/* Non-strict ignores both without mutating dyn_vals_len */
		j2s_set_strict_mode(&ctx, false);
		DASSERT(j2s_apply_str(&ctx, nonarr[i], strlen(nonarr[i]), &cfg,
				      &perr) == J2S_OK,
			exit(1));
		DASSERT(cfg.dyn_vals_len == 3 && cfg.dyn_vals[2] == 30,
			exit(1));

		/* Strict returns J2S_ERR_TYPE and rolls back */
		j2s_set_strict_mode(&ctx, true);
		memset(&perr, 0, sizeof(perr));
		DASSERT(j2s_apply_str(&ctx, nonarr[i], strlen(nonarr[i]), &cfg,
				      &perr) == J2S_ERR_TYPE,
			exit(1));
		DASSERT(perr.code == J2S_ERR_TYPE && perr.line > 0u &&
				perr.msg[0] != '\0',
			exit(1));
		DASSERT(cfg.dyn_vals_len == 3 && cfg.dyn_vals[2] == 30,
			exit(1));
	}

	j2s_deinit(&ctx);
}

/* 13. C-03 & N-02 & G-01: long compile-time width & schema validation */
static void test_c03_long_and_schema_hardening(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	bool saw_slong = false, saw_ulong = false;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);
	j2s_set_format_json(&ctx, false);

	/* Generated long/unsigned long types match target sizeof(long) */
	for (int i = 0; i < ctx.num_obj; i++) {
		if (strcmp(ctx.objs[i].name, "slong") == 0) {
			uint8_t exp = (sizeof(long) == 8u) ? J2S_TYPE_INT_64
							   : J2S_TYPE_INT_32;
			DASSERT(ctx.objs[i].type == exp &&
					ctx.objs[i].elem_size == sizeof(long),
				exit(1));
			saw_slong = true;
		} else if (strcmp(ctx.objs[i].name, "ulong") == 0) {
			uint8_t exp = (sizeof(long) == 8u) ? J2S_TYPE_UINT_64
							   : J2S_TYPE_UINT_32;
			DASSERT(ctx.objs[i].type == exp &&
					ctx.objs[i].elem_size ==
						sizeof(unsigned long),
				exit(1));
			saw_ulong = true;
		}
	}
	DASSERT(saw_slong && saw_ulong, exit(1));

	/* Roundtrip LONG_MIN / ULONG_MAX */
	cfg.slong = LONG_MIN;
	cfg.ulong = ULONG_MAX;
	char *d = j2s_dump(&ctx, &cfg, NULL);
	DASSERT(d != NULL, exit(1));
	reg_cfg_t cfg2;
	memset(&cfg2, 0, sizeof(cfg2));
	DASSERT(j2s_apply_str(&ctx, d, strlen(d), &cfg2, NULL) == J2S_OK,
		exit(1));
	DASSERT(cfg2.slong == LONG_MIN && cfg2.ulong == ULONG_MAX, exit(1));
	j2s_free_str(d);
	j2s_deinit(&ctx);

	/* C-03: validator rejects mismatched scalar elem_size (ILP32/LLP64 guard) */
	static const j2s_obj bad_sz_obj[1] = {
		{ .name = "x", .type = J2S_TYPE_INT_64, .flags = 0,
		  .offset = 0, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 },
	};
	static const j2s_struct st_8[1] = {
		{ .name = "s8", .child_index = 0, .struct_size = 8 },
	};
	j2s_schema_t bad_sz_sc = {
		.magic = 0x201u, .root_index = 0, .num_obj = 1, .num_struct = 1,
		.objs = bad_sz_obj, .structs = st_8,
	};
	DASSERT(j2s_validate_schema(&bad_sz_sc) == J2S_ERR_SCHEMA, exit(1));
	DASSERT(j2s_last_error(NULL) == J2S_ERR_SCHEMA, exit(1));

	/* N-02: validator rejects scalar with non-negative len_index */
	static const j2s_obj bad_slen_objs[2] = {
		{ .name = "a", .type = J2S_TYPE_INT_32, .flags = 0,
		  .offset = 0, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = 1, .struct_index = -1,
		  .enum_index = -1, .len_index = 1 },
		{ .name = "b", .type = J2S_TYPE_INT_32, .flags = 0,
		  .offset = 4, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 },
	};
	j2s_schema_t bad_slen_sc = {
		.magic = 0x202u, .root_index = 0, .num_obj = 2, .num_struct = 1,
		.objs = bad_slen_objs, .structs = st_8,
	};
	DASSERT(j2s_validate_schema(&bad_slen_sc) == J2S_ERR_SCHEMA, exit(1));

	/* N-02: validator rejects two dynamic arrays sharing one len_index */
	static const j2s_obj dup_len_objs[3] = {
		{ .name = "p1", .type = J2S_TYPE_INT_32,
		  .flags = J2S_FLAG_POINTER, .offset = 0,
		  .elem_size = 4, .num_elem = 1, .base_elem_size = 4,
		  .next_index = 1, .struct_index = -1,
		  .enum_index = -1, .len_index = 2 },
		{ .name = "p2", .type = J2S_TYPE_INT_32,
		  .flags = J2S_FLAG_POINTER, .offset = 8,
		  .elem_size = 4, .num_elem = 1, .base_elem_size = 4,
		  .next_index = 2, .struct_index = -1,
		  .enum_index = -1, .len_index = 2 },
		{ .name = "shared_len", .type = J2S_TYPE_UINT_32, .flags = 0,
		  .offset = 16, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 },
	};
	static const j2s_struct st_24[1] = {
		{ .name = "s24", .child_index = 0, .struct_size = 24 },
	};
	j2s_schema_t dup_len_sc = {
		.magic = 0x203u, .root_index = 0, .num_obj = 3, .num_struct = 1,
		.objs = dup_len_objs, .structs = st_24,
	};
	DASSERT(j2s_validate_schema(&dup_len_sc) == J2S_ERR_SCHEMA, exit(1));

	/* G-01: validator rejects unpadded_size > struct_size */
	static const j2s_obj oversize_obj[1] = {
		{ .name = "v", .type = J2S_TYPE_INT_64, .flags = 0,
		  .offset = 0, .elem_size = 8, .num_elem = 1,
		  .base_elem_size = 8, .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 },
	};
	static const j2s_struct st_too_small[1] = {
		{ .name = "s_small", .child_index = 0, .struct_size = 4 },
	};
	j2s_schema_t small_sc = {
		.magic = 0x204u, .root_index = 0, .num_obj = 1, .num_struct = 1,
		.objs = oversize_obj, .structs = st_too_small,
	};
	DASSERT(j2s_validate_schema(&small_sc) == J2S_ERR_SCHEMA, exit(1));
}

/* 14. M-01: Native J2S_TYPE_BOOL normalization & strict true/false */
static void test_m01_bool_type(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	uint8_t raw_byte = 0;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);
	j2s_set_format_json(&ctx, false);

	/* Template outputs false */
	char *tmpl = j2s_template_dump(&ctx, NULL, NULL, NULL);
	DASSERT(tmpl != NULL && strstr(tmpl, "\"flag\":false") != NULL,
		exit(1));
	j2s_free_str(tmpl);

	/* Non-strict integer 2 normalizes to byte 1 (no _Bool trap UB!) */
	const char *n2 = "{\"flag\":2}";
	DASSERT(j2s_apply_str(&ctx, n2, strlen(n2), &cfg, NULL) == J2S_OK,
		exit(1));
	memcpy(&raw_byte, &cfg.flag, 1u);
	DASSERT(raw_byte == 1u && cfg.flag == true, exit(1));

	/* DOM path (via @_x) also normalizes 2 -> 1 */
	cfg.flag = false;
	const char *n2_dom = "{\"@_x\":0,\"flag\":2}";
	DASSERT(j2s_apply_str(&ctx, n2_dom, strlen(n2_dom), &cfg, NULL) ==
			J2S_OK,
		exit(1));
	memcpy(&raw_byte, &cfg.flag, 1u);
	DASSERT(raw_byte == 1u && cfg.flag == true, exit(1));

	/* Strict accepts JSON true/false, rejects integers 1 and 2 */
	j2s_set_strict_mode(&ctx, true);
	DASSERT(j2s_apply_str(&ctx, "{\"flag\":false}", 14, &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(cfg.flag == false, exit(1));
	DASSERT(j2s_apply_str(&ctx, "{\"flag\":true}", 13, &cfg, NULL) == J2S_OK,
		exit(1));
	DASSERT(cfg.flag == true, exit(1));
	DASSERT(j2s_apply_str(&ctx, "{\"flag\":1}", 10, &cfg, NULL) ==
			J2S_ERR_TYPE,
		exit(1));
	DASSERT(j2s_apply_str(&ctx, "{\"flag\":2}", 10, &cfg, NULL) ==
			J2S_ERR_TYPE,
		exit(1));
	j2s_set_strict_mode(&ctx, false);

	/* Reading/dumping/querying a non-0/1 byte normalizes safely without UB */
	raw_byte = 0x5Au;
	memcpy(&cfg.flag, &raw_byte, 1u);
	char *dumped = j2s_dump(&ctx, &cfg, NULL);
	DASSERT(dumped != NULL && strstr(dumped, "\"flag\":true") != NULL,
		exit(1));
	j2s_free_str(dumped);

	char *qout = NULL;
	DASSERT(j2s_query_str(&ctx, NULL, "{\"flag\":false}", 14, &cfg, &qout,
			      NULL, NULL) == J2S_OK,
		exit(1));
	DASSERT(qout != NULL && strcmp(qout, "{\"flag\":true}") == 0, exit(1));
	j2s_free_str(qout);

	j2s_deinit(&ctx);
}

/* 15. M-02: Safe double -> int64/uint64/float bounds (zero float-cast-overflow) */
static void test_m02_float_cast_overflow(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	j2s_parse_err_t perr;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);

	const char *oob_cases[] = {
		"{\"s64\":1e30}",
		"{\"s64\":-1e30}",
		"{\"s64\":9223372036854775808.0}",
		"{\"s64\":18446744073709551616}",
		"{\"s64\":18446744073709551615}",
		"{\"u64\":-1.5}",
		"{\"u64\":1e30}",
		"{\"u64\":18446744073709551616}",
		"{\"count\":1e30}",
		"{\"f32\":1e100}",
		"{\"f32\":-1e100}",
		/* Same via DOM path */
		"{\"@_x\":0,\"s64\":1e30}",
		"{\"@_x\":0,\"u64\":-1.5}",
		"{\"@_x\":0,\"u64\":18446744073709551616}",
		"{\"@_x\":0,\"f32\":1e100}",
	};

	for (int s = 0; s < 2; s++) {
		j2s_set_strict_mode(&ctx, s != 0);
		for (size_t i = 0; i < sizeof(oob_cases) / sizeof(oob_cases[0]);
		     i++) {
			memset(&perr, 0, sizeof(perr));
			j2s_err_t rc = j2s_apply_str(&ctx, oob_cases[i],
						     strlen(oob_cases[i]), &cfg,
						     &perr);
			DASSERT(rc == J2S_ERR_RANGE, exit(1));
			DASSERT(perr.code == J2S_ERR_RANGE && perr.line > 0u &&
					perr.msg[0] != '\0',
				exit(1));
		}
	}

	/* In-range float to int in strict mode still returns J2S_ERR_TYPE */
	j2s_set_strict_mode(&ctx, true);
	DASSERT(j2s_apply_str(&ctx, "{\"s64\":1.5}", 11, &cfg, NULL) ==
			J2S_ERR_TYPE,
		exit(1));
	DASSERT(j2s_apply_str(&ctx, "{\"u64\":1.5}", 11, &cfg, NULL) ==
			J2S_ERR_TYPE,
		exit(1));

	/* Valid exact boundaries succeed in non-strict mode */
	j2s_set_strict_mode(&ctx, false);
	const char *ok_bounds =
		"{\"s64\":-9223372036854775808.0,\"u64\":0.0,\"f32\":3.4e38}";
	DASSERT(j2s_apply_str(&ctx, ok_bounds, strlen(ok_bounds), &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(cfg.s64 == INT64_MIN && cfg.u64 == 0u && cfg.f32 > 3.0e38f,
		exit(1));

	j2s_deinit(&ctx);
}

/* 16. M-04 & M-05: String-slot skip depth & located streaming strict errors */
static void test_m04_m05_depth_and_diag(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;
	j2s_parse_err_t perr;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);

	/* M-04: max_depth=2 rejects {"name":[[1]]} on BOTH streaming and DOM */
	DASSERT(j2s_set_max_depth(&ctx, 2) == J2S_OK, exit(1));
	const char *deep_str = "{\"name\":[[1]]}";
	const char *deep_dom = "{\"@_x\":0,\"name\":[[1]]}";
	DASSERT(j2s_apply_str(&ctx, deep_str, strlen(deep_str), &cfg, &perr) ==
			J2S_ERR_DEPTH,
		exit(1));
	DASSERT(j2s_apply_str(&ctx, deep_dom, strlen(deep_dom), &cfg, &perr) ==
			J2S_ERR_DEPTH,
		exit(1));
	DASSERT(j2s_set_max_depth(&ctx, 64) == J2S_OK, exit(1));

	/* M-05: Streaming returns immediately on strict type error with line/col */
	j2s_set_strict_mode(&ctx, true);
	const char *strict_early = "{\n  \"count\": \"bad\",\n  BROKEN\n}";
	memset(&perr, 0, sizeof(perr));
	DASSERT(j2s_apply_str(&ctx, strict_early, strlen(strict_early), &cfg,
			      &perr) == J2S_ERR_TYPE,
		exit(1));
	DASSERT(perr.code == J2S_ERR_TYPE && perr.line == 2u &&
			perr.col == 12u && perr.offset > 0u &&
			perr.msg[0] != '\0',
		exit(1));

	/* Pure syntax error still reports J2S_ERR_PARSE via DOM fallback */
	const char *syntax_bad = "{\n  \"count\": 1,\n  BROKEN\n}";
	memset(&perr, 0, sizeof(perr));
	DASSERT(j2s_apply_str(&ctx, syntax_bad, strlen(syntax_bad), &cfg,
			      &perr) == J2S_ERR_PARSE,
		exit(1));
	DASSERT(perr.code == J2S_ERR_PARSE && perr.line == 3u &&
			perr.msg[0] != '\0',
		exit(1));

	j2s_deinit(&ctx);
}

static int g_test_log_hits = 0;

static void capture_log_cb(void *user, j2s_log_level_t level, const char *file,
			   int line, const char *func, const char *msg)
{
	(void)user;
	(void)level;
	(void)file;
	(void)line;
	(void)func;
	if (msg && msg[0] != '\0')
		g_test_log_hits++;
}

/* 17. N-02 typedefs, N-03 owns_arena/sub-node, N-04 obj_replace, N-05 logger/TLS */
static void test_n02_n03_n04_n05_misc(void)
{
	j2s_ctx ctx;
	reg_cfg_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);
	j2s_set_format_json(&ctx, false);

	/* N-02: array_item_t (struct starting with "array_") + non-prefix typedefs */
	const char *td_in =
		"{\"arr_item\":{\"x\":42},"
		"\"vec4\":[1,2,3,4],"
		"\"rows\":[[10,20],[30,40]],\"rows_len\":2}";
	DASSERT(j2s_apply_str(&ctx, td_in, strlen(td_in), &cfg, NULL) == J2S_OK,
		exit(1));
	DASSERT(cfg.arr_item.x == 42 && cfg.vec4[0] == 1 && cfg.vec4[3] == 4 &&
			cfg.rows_len == 2 && cfg.rows[0][0] == 10 &&
			cfg.rows[1][1] == 40,
		exit(1));

	/* N-03: doc root node_free is a safe no-op; sub-node j2s_json_from_struct works */
	const char *doc_src = "{\"arr_item\":{\"x\":0}}";
	j2s_json_doc_t *doc = NULL;
	DASSERT(j2s_json_parse(doc_src, strlen(doc_src), 16, &doc, NULL) ==
			J2S_OK,
		exit(1));
	j2s_json_t *root = j2s_json_doc_root(doc);
	DASSERT(root != NULL && !root->owns_arena && root->owned_arena != NULL,
		exit(1));
	/* Must NOT double-free! */
	j2s_json_node_free(root);
	j2s_json_t *sub =
		j2s_json_obj_get(j2s_json_doc_arena(doc), root, "arr_item");
	DASSERT(sub != NULL && sub->owned_arena == j2s_json_doc_arena(doc),
		exit(1));
	DASSERT(j2s_json_from_struct(&ctx, sub, "array_item_t",
				     &cfg.arr_item) == 0,
		exit(1));
	j2s_json_t *xnode =
		j2s_json_obj_get(j2s_json_doc_arena(doc), sub, "x");
	DASSERT(xnode != NULL && xnode->v.i64 == 42, exit(1));
	j2s_json_free(doc);

	/* N-04: j2s_json_obj_replace updates obj_slots in place without invalidation */
	j2s_buf_t jb;
	j2s_buf_init(&jb);
	DASSERT(j2s_buf_putc(&jb, '{'), exit(1));
	for (int i = 0; i < 16; i++) {
		char kv[32];
		if (i > 0)
			DASSERT(j2s_buf_putc(&jb, ','), exit(1));
		snprintf(kv, sizeof(kv), "\"k%d\":%d", i, i);
		DASSERT(j2s_buf_append_cstr(&jb, kv), exit(1));
	}
	DASSERT(j2s_buf_putc(&jb, '}'), exit(1));
	doc = NULL;
	DASSERT(j2s_json_parse(jb.data, jb.len, 16, &doc, NULL) == J2S_OK,
		exit(1));
	j2s_buf_free(&jb);
	root = j2s_json_doc_root(doc);
	j2s_arena_t *ar = j2s_json_doc_arena(doc);
	/* Trigger lazy hash index build */
	DASSERT(j2s_json_obj_get(ar, root, "k5") != NULL, exit(1));
	j2s_json_slot_t *saved_slots = root->v.c.obj_slots;
	DASSERT(saved_slots != NULL, exit(1));
	j2s_json_t *rep = j2s_json_new_i64(ar, 555);
	DASSERT(j2s_json_obj_replace(ar, root, "k5", rep), exit(1));
	DASSERT(root->v.c.obj_slots == saved_slots, exit(1));
	j2s_json_t *got = j2s_json_obj_get(ar, root, "k5");
	DASSERT(got == rep && got->v.i64 == 555, exit(1));
	j2s_json_free(doc);

	/* N-05 & M-05: Log handler capture, single-WARN in strict mode, silence, TLS */
	g_test_log_hits = 0;
	j2s_set_log_handler(capture_log_cb, NULL);
	j2s_set_log_level(J2S_LOG_WARN);
	DASSERT(j2s_apply_str(&ctx, "{\"mode\":\"NO_SUCH\"}", 18, &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(g_test_log_hits == 1, exit(1));
	{
		j2s_parse_err_t perr;
		memset(&perr, 0, sizeof(perr));
		j2s_set_strict_mode(&ctx, true);
		DASSERT(j2s_apply_str(&ctx, "{\"mode\":\"NO_SUCH\"}", 18, &cfg,
				      &perr) == J2S_ERR_RANGE,
			exit(1));
		DASSERT(perr.code == J2S_ERR_RANGE && perr.line == 1u &&
				perr.col > 0u && perr.msg[0] != '\0',
			exit(1));
		/* M-05: exactly one WARN (no duplicate DOM-fallback WARN) */
		DASSERT(g_test_log_hits == 2, exit(1));
		j2s_set_strict_mode(&ctx, false);
	}
	j2s_set_log_level(J2S_LOG_NONE);
	DASSERT(j2s_apply_str(&ctx, "{\"mode\":\"NO_SUCH\"}", 18, &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(g_test_log_hits == 2, exit(1));
	j2s_set_log_handler(NULL, NULL);
	j2s_set_log_level(J2S_LOG_WARN);

	DASSERT(j2s_set_max_depth(&ctx, 0) == J2S_ERR_PARAM &&
			j2s_last_error(&ctx) == J2S_ERR_PARAM,
		exit(1));
	DASSERT(j2s_set_float_mode(&ctx, (j2s_float_mode_t)99) ==
				J2S_ERR_PARAM &&
			j2s_last_error(&ctx) == J2S_ERR_PARAM,
		exit(1));

	j2s_deinit(&ctx);
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	test_deep_and_cyclic_dom_print();
	test_utf8_bom_and_trailing_comma();
	test_overflow_guards();
	test_fixed_and_cap_buf();
	test_schema_validator_regressions();
	test_len_truncation_and_strict_mismatch();
	test_cache_magic_and_cross_dir_isolation();
	test_new_api_surface();
	test_apply_parity_and_rollback();
	test_double_parse_edges();
	test_uncommitted_txn_and_init_fail_clear();
	test_c01_orphan_len();
	test_c03_long_and_schema_hardening();
	test_m01_bool_type();
	test_m02_float_cast_overflow();
	test_m04_m05_depth_and_diag();
	test_n02_n03_n04_n05_misc();
	return 0;
}
