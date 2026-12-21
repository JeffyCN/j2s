/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

int compare(void *ptr_a, void *ptr_b) {
	struct_a *a = ptr_a;
	struct_a *b = ptr_b;

	if (a->a_ip_len != b->a_ip_len)
		return -1;

	if (a->a_ip_len > 0 &&
	    memcmp(a->a_ip, b->a_ip, (size_t)a->a_ip_len * sizeof(int)) != 0)
		return -1;

	if (memcmp(a->a_ia, b->a_ia, sizeof(a->a_ia)))
		return -1;

	return 0;
}

static const char *template_json = "{\"a_ip\":[0],\"a_ip_len\":1,\"a_ia\":[0,0,0,0,0,0,0,0,0,0]}";

static const char *init_json = "{\"a_ip\":[0,1,2,3,4],\"a_ip_len\":5,\"a_ia\":[9,8,7,6,5,4,3,2,1,0]}";

int main(int argc, char** argv) {
	(void)argc;
	j2s_ctx ctx;
	char *buf;
	char cache[128] = "";
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;
	ctx.dump_desc = false;

	int *a_ip = malloc(5 * sizeof(int));
	a_ip[0] = 0;
	a_ip[1] = 1;
	a_ip[2] = 2;
	a_ip[3] = 3;
	a_ip[4] = 4;
	struct_a init_struct = {
		.a_ip = a_ip,
		.a_ip_len = 5,
		.a_ia = { 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 },
	};

	/* Register fixture-owned buffer: j2s_deinit() releases it. */
	j2s_add_data(&ctx, a_ip, true);
	struct_a test_struct = {0};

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

	snprintf(cache, sizeof(cache), "/tmp/.j2s-cache-05-%d", (int)getpid());
	j2s_cache_save(&ctx, NULL, cache, &test_struct, NULL, 0);
	memset(&test_struct, 0, sizeof(test_struct));
	DASSERT(!j2s_cache_load(&ctx, NULL, cache, &test_struct, NULL, 0), goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);
	unlink(cache);
	cache[0] = '\0';

	/* Test apply JSON to struct */
	buf = "{\"@a_ip_index\":[2,3],\"a_ip\":[3,2],\"@a_ia_index\":[5,4,3,2,1],\"a_ia\":[1,2,3,4,5]}";
	init_struct.a_ip[2] = 3;
	init_struct.a_ip[3] = 2;
	init_struct.a_ia[5] = 1;
	init_struct.a_ia[4] = 2;
	init_struct.a_ia[3] = 3;
	init_struct.a_ia[2] = 4;
	init_struct.a_ia[1] = 5;
	DASSERT(!j2s_apply_str(&ctx,buf, 0, &test_struct, NULL), goto err);
	buf = j2s_dump(&ctx, &init_struct, NULL);
	free(buf); /* first dump result is only a leak check */
	buf = j2s_dump(&ctx, &test_struct, NULL);
	DASSERT(!compare(&test_struct, &init_struct), goto err);
	free(buf);
	buf = NULL;

	/* Test query JSON from struct */
	const char *sub_json = "{\"@a_ip_index\":[2,3],\"a_ip\":[3,2],\"@a_ia_index\":[5,4,3,2,1],\"a_ia\":[1,2,3,4,5]}";
	buf = "{\"@a_ip_index\":[2,3],\"a_ip\":[],\"@a_ia_index\":[5,4,3,2,1],\"a_ia\":[]}";
	{ const char *q_in = buf;
	  j2s_query_str(&ctx, NULL, q_in, 0, &test_struct, &buf, NULL, NULL);
	}
	DASSERT(buf && !strcmp(buf, sub_json), goto err);
	free(buf);

	ret = 0;
err:
	if (cache[0])
		unlink(cache);
	j2s_deinit(&ctx);
	return ret;
}
