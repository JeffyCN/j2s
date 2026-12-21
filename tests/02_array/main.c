/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

int compare(void *ptr_a, void *ptr_b) {
	return memcmp(ptr_a, ptr_b, sizeof(struct_b));
}

static const char *template_json = "{\"b_i\":[0,0],\"b_is\":[[0,0,0],[0,0,0]],\"b_a\":[{\"a_i\":0},{\"a_i\":0}],\"b_as\":[[{\"a_i\":0},{\"a_i\":0}]]}";

static const char *init_json = "{\"b_i\":[1,2],\"b_is\":[[3,4,5],[6,7,8]],\"b_a\":[{\"a_i\":1},{\"a_i\":2}],\"b_as\":[[{\"a_i\":3},{\"a_i\":4}]]}";

int main(int argc, char** argv) {
	(void)argc;
	j2s_ctx ctx;
	char *buf;
	char cache[128] = "";
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;
	ctx.dump_desc = false;

	static struct_b init_struct = {
		.b_i = {1, 2},
		.b_is = {{3, 4, 5}, {6, 7, 8}},
		.b_a = {
			{ .a_i = 1 },
			{ .a_i = 2 },
		},
		.b_as = {{
			{ .a_i = 3 },
			{ .a_i = 4 },
		}},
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

	snprintf(cache, sizeof(cache), "/tmp/.j2s-cache-02-%d", (int)getpid());
	j2s_cache_save(&ctx, NULL, cache, &test_struct, NULL, 0);
	memset(&test_struct, 0, sizeof(test_struct));
	DASSERT(!j2s_cache_load(&ctx, NULL, cache, &test_struct, NULL, 0), goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);
	unlink(cache);
	cache[0] = '\0';

	/* Test apply JSON to struct */
	buf = "{\"b_i\":[2,1],\"b_is\":[[],[8,7,6]],\"b_as\":[[{},{\"a_i\":6}]]}";
	init_struct.b_i[0] = 2;
	init_struct.b_i[1] = 1;
	init_struct.b_is[1][0] = 8;
	init_struct.b_is[1][1] = 7;
	init_struct.b_is[1][2] = 6;
	init_struct.b_as[0][1].a_i = 6;
	DASSERT(!j2s_apply_str(&ctx,buf, 0, &test_struct, NULL), goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);

	/* Test query JSON from struct */
	const char *sub_json = "{\"b_i\":[2,1],\"b_is\":[[],[8,7,6]],\"b_as\":[[{},{\"a_i\":6}]]}";
	buf = "{\"b_i\":[0,0],\"b_is\":[[],[0,0,0]],\"b_as\":[[{},{\"a_i\":0}]]}";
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
