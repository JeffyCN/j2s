/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

typedef struct {
	size_t live_blocks;
	size_t total_allocs;
	size_t fail_at; /* 0 = disabled; N = fail on Nth allocation */
	const j2s_ctx *reentrant_ctx;
} hook_tracker_t;

static void *tracked_alloc(void *user, size_t size)
{
	hook_tracker_t *tr = (hook_tracker_t *)user;

	/* Re-entrancy check: safe to query diagnostics inside hook */
	if (tr->reentrant_ctx)
		(void)j2s_last_error(tr->reentrant_ctx);

	tr->total_allocs++;
	if (tr->fail_at > 0 && tr->total_allocs == tr->fail_at)
		return NULL;
	void *p = malloc(size);
	if (p)
		tr->live_blocks++;
	return p;
}

static void tracked_free(void *user, void *ptr)
{
	hook_tracker_t *tr = (hook_tracker_t *)user;

	if (!ptr)
		return;
	if (tr->reentrant_ctx)
		(void)j2s_last_error(tr->reentrant_ctx);
	DASSERT(tr->live_blocks > 0, exit(1));
	tr->live_blocks--;
	free(ptr);
}

static void test_fixed_string_and_indexed_bounds(void)
{
	j2s_ctx ctx;
	safety_cfg_t cfg;
	const char *in =
		"{\"fixed_tag\":\"0123456789ABCDEF\","
		"\"scores\":[10,20,30,40,50],"
		"\"f00\":11,\"f50\":55,\"f99\":99}";

	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);
	ctx.format_json = false;

	DASSERT(j2s_apply_str(&ctx, in, strlen(in), &cfg, NULL) == J2S_OK,
		exit(1));
	DASSERT(cfg.fixed_tag[7] == '\0', exit(1));
	DASSERT(strcmp(cfg.fixed_tag, "0123456") == 0, exit(1));
	DASSERT(cfg.f00 == 11 && cfg.f50 == 55 && cfg.f99 == 99, exit(1));

	/* Negative and upper-OOB @scores_index safely skipped in compat mode */
	const char *idx_mod =
		"{\"@scores_index\":[-5, 99, 2, -1, 4],"
		"\"scores\":[111, 222, 333, 444, 555]}";
	DASSERT(j2s_apply_str(&ctx, idx_mod, strlen(idx_mod), &cfg, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(cfg.scores[0] == 10 && cfg.scores[1] == 20 &&
			cfg.scores[2] == 333 && cfg.scores[3] == 40 &&
			cfg.scores[4] == 555,
		exit(1));

	/* Strict mode rejects negative @scores_index with atomic rollback */
	j2s_set_strict_mode(&ctx, true);
	const char *strict_bad =
		"{\"@scores_index\":[0, -2],\"scores\":[777, 888]}";
	DASSERT(j2s_apply_str(&ctx, strict_bad, strlen(strict_bad), &cfg,
			      NULL) == J2S_ERR_RANGE,
		exit(1));
	DASSERT(cfg.scores[0] == 10, exit(1)); /* Rolled back! */
	j2s_set_strict_mode(&ctx, false);

	/* Heterogeneous query template overwrites number/string/null nodes */
	const char *q_hetero =
		"{\"fixed_tag\":999,\"f99\":\"not_a_num\",\"@scores_index\":[-1,2,9],\"scores\":[]}";
	char *qout = NULL;
	DASSERT(j2s_query_str(&ctx, NULL, q_hetero, strlen(q_hetero), &cfg,
			      &qout, NULL, NULL) == J2S_OK,
		exit(1));
	DASSERT(qout != NULL, exit(1));
	DASSERT(strstr(qout, "\"fixed_tag\":\"0123456\"") != NULL, exit(1));
	DASSERT(strstr(qout, "\"f99\":99") != NULL, exit(1));
	DASSERT(strstr(qout, "\"scores\":[{},333,{}]") != NULL, exit(1));
	free(qout);

	j2s_deinit(&ctx);
}

static void test_hooks_oom_rollback_and_buf_ownership(void)
{
	hook_tracker_t tr;
	j2s_alloc_hooks_t hooks;
	j2s_ctx ctx;
	safety_cfg_t cfg;

	memset(&tr, 0, sizeof(tr));
	memset(&cfg, 0, sizeof(cfg));
	j2s_init(&ctx);
	ctx.format_json = false;
	tr.reentrant_ctx = &ctx;

	hooks.alloc_fn = tracked_alloc;
	hooks.free_fn = tracked_free;
	hooks.user = &tr;
	DASSERT(j2s_set_alloc_hooks(&ctx, &hooks) == J2S_OK, exit(1));

	const char *initial =
		"{\"dyn_str\":\"alpha\","
		"\"tags\":[\"t0\",\"t1\"],"
		"\"items\":[{\"v\":1,\"label\":\"L1\"},{\"v\":2,\"label\":\"L2\"}]}";
	DASSERT(j2s_apply_str(&ctx, initial, strlen(initial), &cfg, NULL) ==
			J2S_OK,
		exit(1));
	size_t baseline_blocks = tr.live_blocks;
	DASSERT(baseline_blocks == 7u, exit(1));

	/* Cannot swap hooks while tracked allocations are active */
	DASSERT(j2s_set_alloc_hooks(&ctx, NULL) == J2S_ERR_PARAM, exit(1));

	/* Return string from j2s_dump_ex is malloc-backed, NOT custom hook */
	char *s = j2s_dump(&ctx, &cfg, NULL);
	DASSERT(s != NULL && tr.live_blocks == baseline_blocks, exit(1));
	free(s);

	/* j2s_dump_to_buf append & error checkpoint preservation */
	j2s_buf_t out_buf;
	j2s_buf_init(&out_buf);
	DASSERT(j2s_buf_append_cstr(&out_buf, "PREFIX:"), exit(1));
	DASSERT(j2s_dump_to_buf(&ctx, "no_such_struct", &cfg, NULL, &out_buf) ==
			J2S_ERR_PARSE,
		exit(1));
	DASSERT(out_buf.len == 7u && strcmp(out_buf.data, "PREFIX:") == 0,
		exit(1));
	DASSERT(j2s_dump_to_buf(&ctx, NULL, &cfg, NULL, &out_buf) == J2S_OK,
		exit(1));
	DASSERT(strncmp(out_buf.data, "PREFIX:{", 8u) == 0, exit(1));
	j2s_buf_free(&out_buf);

	/* Step-by-step OOM injection during nested replacement */
	const char *replacement =
		"{\"dyn_str\":\"beta\","
		"\"tags\":[\"n0\",\"n1\",\"n2\"],"
		"\"items\":[{\"v\":10,\"label\":\"X1\"},{\"v\":20,\"label\":\"X2\"},{\"v\":30,\"label\":\"X3\"}]}";

	for (size_t step = 1; step <= 8; step++) {
		tr.total_allocs = 0;
		tr.fail_at = step;
		j2s_err_t rc = j2s_apply_str(&ctx, replacement,
					     strlen(replacement), &cfg, NULL);
		DASSERT(rc == J2S_ERR_NOMEM, exit(1));
		/* Zero leaked blocks and original struct 100% preserved! */
		DASSERT(tr.live_blocks == baseline_blocks, exit(1));
		DASSERT(strcmp(cfg.dyn_str, "alpha") == 0, exit(1));
		DASSERT(cfg.tags_len == 2 && strcmp(cfg.tags[1], "t1") == 0,
			exit(1));
		DASSERT(cfg.items_len == 2 && cfg.items[0].v == 1 &&
				strcmp(cfg.items[1].label, "L2") == 0,
			exit(1));
	}

	/* Disable fault injection: full replacement succeeds and retires old 7 blocks */
	tr.fail_at = 0;
	DASSERT(j2s_apply_str(&ctx, replacement, strlen(replacement), &cfg,
			      NULL) == J2S_OK,
		exit(1));
	DASSERT(tr.live_blocks == 9u, exit(1)); /* 1 + (1+3) + (1+3) = 9 */
	DASSERT(strcmp(cfg.dyn_str, "beta") == 0 && cfg.tags_len == 3 &&
			cfg.items_len == 3 &&
			strcmp(cfg.items[2].label, "X3") == 0,
		exit(1));

	/* Duplicate pointer alias registration rejected */
	DASSERT(j2s_add_data(&ctx, cfg.dyn_str, true) == -1, exit(1));
	DASSERT(j2s_last_error(&ctx) == J2S_ERR_ALIAS, exit(1));

	j2s_deinit(&ctx);
	DASSERT(tr.live_blocks == 0u, exit(1));
}

static void test_schema_validator_and_depth_bounds(void)
{
	j2s_ctx ctx;

	j2s_init(&ctx);
	DASSERT(j2s_set_max_depth(&ctx, 0) == J2S_ERR_PARAM, exit(1));
	DASSERT(j2s_set_max_depth(&ctx, 257) == J2S_ERR_PARAM, exit(1));
	DASSERT(j2s_set_max_depth(&ctx, 2) == J2S_OK, exit(1));

	/* Nested items[] requires depth > 2 -> rejected with J2S_ERR_DEPTH */
	safety_cfg_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	const char *deep_in = "{\"items\":[{\"v\":1,\"label\":\"hi\"}]}";
	DASSERT(j2s_apply_str(&ctx, deep_in, strlen(deep_in), &cfg, NULL) ==
			J2S_ERR_DEPTH,
		exit(1));
	j2s_deinit(&ctx);

	/* Hand-crafted cyclic schema A -> B -> A must return J2S_ERR_SCHEMA */
	static const j2s_obj cyc_objs[2] = {
		{ .name = "b", .type = J2S_TYPE_STRUCT, .flags = 0,
		  .offset = 0, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = 1,
		  .enum_index = -1, .len_index = -1 },
		{ .name = "a", .type = J2S_TYPE_STRUCT, .flags = 0,
		  .offset = 0, .elem_size = 4, .num_elem = 1,
		  .base_elem_size = 4, .next_index = -1, .struct_index = 0,
		  .enum_index = -1, .len_index = -1 },
	};
	static const j2s_struct cyc_structs[2] = {
		{ .name = "st_a", .child_index = 0, .struct_size = 4 },
		{ .name = "st_b", .child_index = 1, .struct_size = 4 },
	};
	j2s_schema_t bad_sc = {
		.magic = 1, .root_index = 0, .num_obj = 2, .num_struct = 2,
		.objs = cyc_objs, .structs = cyc_structs
	};
	DASSERT(j2s_validate_schema(&bad_sc) == J2S_ERR_SCHEMA, exit(1));
	DASSERT(j2s_ctx_init(&ctx, &bad_sc, -1) == J2S_ERR_SCHEMA, exit(1));

	/* Illegal flag combination (ARRAY | DEP_POINTER) rejected */
	static const j2s_obj bad_flag_obj[1] = {
		{ .name = "x", .type = J2S_TYPE_STRING,
		  .flags = J2S_FLAG_ARRAY | J2S_FLAG_DEP_POINTER,
		  .offset = 0, .elem_size = 8, .num_elem = 2,
		  .base_elem_size = 1, .next_index = -1, .struct_index = -1,
		  .enum_index = -1, .len_index = -1 }
	};
	static const j2s_struct one_st[1] = {
		{ .name = "st_one", .child_index = 0, .struct_size = 16 }
	};
	j2s_schema_t bad_flag_sc = {
		.magic = 2, .root_index = 0, .num_obj = 1, .num_struct = 1,
		.objs = bad_flag_obj, .structs = one_st
	};
	DASSERT(j2s_validate_schema(&bad_flag_sc) == J2S_ERR_SCHEMA, exit(1));
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	test_fixed_string_and_indexed_bounds();
	test_hooks_oom_rollback_and_buf_ownership();
	test_schema_validator_and_depth_bounds();
	return 0;
}
