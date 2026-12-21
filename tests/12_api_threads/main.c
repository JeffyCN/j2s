/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "j2s_compat.h" /* JSON-DOM compat surface under threads */
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

#define NUM_THREADS 8
#define READ_ITERS  250
#define RW_ITERS    200

typedef struct {
	const j2s_ctx *ro_ctx;
	const worker_cfg_t *shared_ro_cfg;
	int tid;
} ro_arg_t;

typedef struct {
	j2s_ctx *shared_ctx;
	int tid;
} rw_arg_t;

/*
 * Phase A: 8 threads share ONE const j2s_ctx* and ONE read-only
 * struct concurrently executing dump_ex, valid query_str, AND malformed
 * query_str to prove zero shared writes on error paths under TSan.
 */
static void *ro_worker(void *arg)
{
	const ro_arg_t *a = (const ro_arg_t *)arg;

	for (int i = 0; i < READ_ITERS; i++) {
		size_t dlen = 0;
		char *dumped = j2s_dump(a->ro_ctx, a->shared_ro_cfg, &dlen);
		DASSERT(dumped != NULL && dlen == strlen(dumped), exit(1));
		DASSERT(strstr(dumped, "\"token\":9007199254740999") != NULL,
			exit(1));
		j2s_free_str(dumped);

		const char *q = "{\"tid\":0,\"state\":\"\",\"vals\":[]}";
		char *qout = NULL;
		j2s_parse_err_t perr;
		DASSERT(j2s_query_str(a->ro_ctx, NULL, q, strlen(q),
				      a->shared_ro_cfg, &qout, NULL,
				      &perr) == J2S_OK,
			exit(1));
		DASSERT(qout && strstr(qout, "\"state\":\"WORKER_BUSY\""),
			exit(1));
		j2s_free_str(qout);

		/* Deliberately malformed JSON on shared const j2s_ctx* */
		const char *bad_q = "{\"tid\": broken}";
		DASSERT(j2s_query_str(a->ro_ctx, NULL, bad_q, strlen(bad_q),
				      a->shared_ro_cfg, &qout, NULL,
				      &perr) == J2S_ERR_PARSE,
			exit(1));
		DASSERT(qout == NULL && perr.code == J2S_ERR_PARSE, exit(1));
		DASSERT(j2s_last_error(a->ro_ctx) == J2S_ERR_PARSE, exit(1));
	}
	return NULL;
}

/*
 * Phase B: 8 threads share ONE j2s_ctx*, each mutating its own
 * independent worker_cfg_t instance (exercising concurrent alloc_track
 * insertions, replacements, resizes, dump, and query).
 */
static void *rw_worker(void *arg)
{
	rw_arg_t *a = (rw_arg_t *)arg;
	worker_cfg_t local_cfg;

	memset(&local_cfg, 0, sizeof(local_cfg));

	for (int i = 0; i < RW_ITERS; i++) {
		char in_json[256];
		int v0 = a->tid * 1000 + i;
		int v1 = v0 + 1;
		int v2 = v0 + 2;
		int64_t tok = 9007199254740993LL + (int64_t)(a->tid * 100 + i);

		snprintf(in_json, sizeof(in_json),
			 "{\"tid\":%d,\"iter\":%d,\"token\":%" PRId64 ","
			 "\"state\":\"WORKER_DONE\",\"label\":\"thr_%d_%d\","
			 "\"vals\":[%d,%d,%d],\"vals_len\":3,\"matrix\":[[%d,1],[2,%d]]}",
			 a->tid, i, tok, a->tid, i, v0, v1, v2, a->tid, i);

		DASSERT(j2s_apply_str(a->shared_ctx, in_json, strlen(in_json),
				      &local_cfg, NULL) == J2S_OK,
			exit(1));
		DASSERT(local_cfg.tid == a->tid && local_cfg.iter == i &&
				local_cfg.token == tok &&
				local_cfg.vals_len == 3 &&
				local_cfg.vals[2] == v2,
			exit(1));

		char *dumped = j2s_dump(a->shared_ctx, &local_cfg, NULL);
		DASSERT(dumped != NULL, exit(1));
		j2s_free_str(dumped);
	}

	/* Explicitly release per-thread dynamic fields via j2s_release_data */
	j2s_release_data(a->shared_ctx, local_cfg.label);
	j2s_release_data(a->shared_ctx, local_cfg.vals);
	return NULL;
}

static void test_v1_dom_and_error_codes(j2s_ctx *ctx)
{
	/* Verify strerror covers all error codes */
	for (int e = 0; e >= -10; e--)
		DASSERT(j2s_strerror((j2s_err_t)e)[0] != '\0', exit(1));

	DASSERT(j2s_apply_str(NULL, "{}", 2, NULL, NULL) == J2S_ERR_PARAM,
		exit(1));
	DASSERT(j2s_apply_str_ex(ctx, "missing_struct", "{}", 2, ctx, NULL) ==
			J2S_ERR_PARSE,
		exit(1));

	/* Legacy DOM compatibility helpers */
	j2s_json_t *tdom = j2s_root_struct_to_template_json(ctx);
	DASSERT(tdom != NULL, exit(1));
	j2s_json_node_free(tdom);

	j2s_json_t *edom = j2s_enums_to_json(ctx);
	DASSERT(edom != NULL, exit(1));
	j2s_json_node_free(edom);

	worker_cfg_t w;
	memset(&w, 0, sizeof(w));
	w.tid = 5;
	w.state = WORKER_BUSY;
	j2s_json_t *sdom = j2s_root_struct_to_json(ctx, &w);
	DASSERT(sdom != NULL, exit(1));

	worker_cfg_t w2;
	memset(&w2, 0, sizeof(w2));
	DASSERT(j2s_json_to_root_struct(ctx, sdom, &w2) == 0, exit(1));
	DASSERT(w2.tid == 5 && w2.state == WORKER_BUSY, exit(1));
	DASSERT(j2s_json_from_root_struct(ctx, sdom, &w2) == 0, exit(1));
	j2s_json_node_free(sdom);
}

int main(int argc, char **argv)
{
	j2s_ctx ctx;
	pthread_t th[NUM_THREADS];
	ro_arg_t ro_args[NUM_THREADS];
	rw_arg_t rw_args[NUM_THREADS];
	int ro_vals[2] = { 10, 20 };
	worker_cfg_t ro_cfg = {
		.tid = 99,
		.iter = 1,
		.token = 9007199254740999LL,
		.state = WORKER_BUSY,
		.label = (char *)"shared_ro",
		.vals = ro_vals,
		.vals_len = 2,
		.matrix = { { 1, 2 }, { 3, 4 } },
	};

	(void)argc;
	(void)argv;

	j2s_init(&ctx);
	ctx.format_json = false;

	test_v1_dom_and_error_codes(&ctx);

	for (int t = 0; t < NUM_THREADS; t++) {
		ro_args[t].ro_ctx = &ctx;
		ro_args[t].shared_ro_cfg = &ro_cfg;
		ro_args[t].tid = t;
		DASSERT(pthread_create(&th[t], NULL, ro_worker, &ro_args[t]) ==
				0,
			exit(1));
	}
	for (int t = 0; t < NUM_THREADS; t++)
		DASSERT(pthread_join(th[t], NULL) == 0, exit(1));

	for (int t = 0; t < NUM_THREADS; t++) {
		rw_args[t].shared_ctx = &ctx;
		rw_args[t].tid = t;
		DASSERT(pthread_create(&th[t], NULL, rw_worker, &rw_args[t]) ==
				0,
			exit(1));
	}
	for (int t = 0; t < NUM_THREADS; t++)
		DASSERT(pthread_join(th[t], NULL) == 0, exit(1));

	j2s_deinit(&ctx);
	return 0;
}
