/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

int compare(void *ptr_a, void *ptr_b) {
	struct_b *a = ptr_a;
	struct_b *b = ptr_b;

	if (a->b_ip_len != b->b_ip_len)
		return -1;

	for (int i = 0; i < a->b_ip_len; i++) {
		if (memcmp(a->b_ip[i], b->b_ip[i], sizeof(a->b_ip[i])) != 0)
			return -1;
	}

	if (a->b_ap_len != b->b_ap_len)
		return -1;

	for (int i = 0; i < a->b_ap_len; i++) {
		if (memcmp(a->b_ap[i], b->b_ap[i], sizeof(a->b_ap[i])) != 0)
			return -1;
	}

	return 0;
}

static const char *template_json = "{\"b_ip\":[[0,0]],\"b_ip_len\":1,\"b_ap\":[[{\"a_i\":0},{\"a_i\":0}]],\"b_ap_len\":1}";

static const char *init_json = "{\"b_ip\":[[1,2],[3,4]],\"b_ip_len\":2,\"b_ap\":[[{\"a_i\":5},{\"a_i\":6}],[{\"a_i\":7},{\"a_i\":8}]],\"b_ap_len\":2}";

int main(int argc, char** argv) {
	(void)argc;
	j2s_ctx ctx;
	char *buf;
	char cache[128] = "";
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;
	ctx.dump_desc = false;

	array_ptr_int b_ip = malloc(2 * sizeof(*b_ip));
	b_ip[0][0] = 1;
	b_ip[0][1] = 2;
	b_ip[1][0] = 3;
	b_ip[1][1] = 4;
	array_ptr_struct_a b_ap = malloc(2 * sizeof(*b_ap));
	b_ap[0][0].a_i = 5;
	b_ap[0][1].a_i = 6;
	b_ap[1][0].a_i = 7;
	b_ap[1][1].a_i = 8;
	struct_b init_struct = {
		.b_ip = b_ip,
		.b_ip_len = 2,
		.b_ap = b_ap,
		.b_ap_len = 2,
	};


	struct_b test_struct = {0};

	/* Test template JSON */
	buf = j2s_template_dump(&ctx, NULL, NULL, NULL);
	DASSERT(buf && !strcmp(buf, template_json), goto err);
	free(buf);

	/* Test struct to JSON */
	buf = j2s_dump(&ctx, &init_struct, NULL);
	DASSERT(buf && !strcmp(buf, init_json), goto err);
	free(buf);

	/* Test JSON file to struct */
	DASSERT(!j2s_apply_file(&ctx, NULL, argv[1], &test_struct, NULL),
		goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);

	/* Test struct cache */
	DASSERT(!j2s_apply_file(&ctx, NULL, argv[1], &test_struct, NULL),
		goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);

	snprintf(cache, sizeof(cache), "/tmp/.j2s-cache-04-%d", (int)getpid());
	j2s_cache_save(&ctx, NULL, cache, &test_struct, NULL, 0);
	memset(&test_struct, 0, sizeof(test_struct));
	DASSERT(!j2s_cache_load(&ctx, NULL, cache, &test_struct, NULL, 0), goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);
	unlink(cache);
	cache[0] = '\0';

	/* Test apply JSON to struct */
	buf = "{\"b_ip\":[[5,6],[7,8],[9,10]],\"b_ap\":[[{\"a_i\":1},{\"a_i\":2}]]}";
	free(b_ip);
	b_ip = malloc(3 * sizeof(*b_ip));
	b_ip[0][0] = 5;
	b_ip[0][1] = 6;
	b_ip[1][0] = 7;
	b_ip[1][1] = 8;
	b_ip[2][0] = 9;
	b_ip[2][1] = 10;
	init_struct.b_ip = b_ip;
	init_struct.b_ip_len = 3;
	b_ap[0][0].a_i = 1;
	b_ap[0][1].a_i = 2;
	init_struct.b_ap_len = 1;
	DASSERT(!j2s_apply_str(&ctx,buf, 0, &test_struct, NULL), goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);

	/* Test query JSON from struct */
	const char *sub_json = "{\"b_ip_len\":3,\"b_ip\":[[5,6],[7,8],[9,10]],\"b_ap_len\":1,\"b_ap\":[[{\"a_i\":1},{\"a_i\":2}]]}";
	buf = "{\"b_ip\":[],\"b_ap\":[]}";
	{ const char *q_in = buf;
	  j2s_query_str(&ctx, NULL, q_in, 0, &test_struct, &buf, NULL, NULL);
	}
	DASSERT(buf && !strcmp(buf, sub_json), goto err);
	free(buf);

	ret = 0;
err:
	if (cache[0])
		unlink(cache);
	/* Fixture-owned buffers not released elsewhere */
	free(init_struct.b_ip);
	free(b_ap);
	j2s_deinit(&ctx);
	return ret;
}
