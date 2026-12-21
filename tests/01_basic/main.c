/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include <math.h>

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

int compare(void *ptr_a, void *ptr_b) {
	struct_c *a = ptr_a;
	struct_c *b = ptr_b;

	if (memcmp(ptr_a, ptr_b, (uintptr_t)&((struct_c *)0)->c_d))
		return -1;

	if (fabs(a->c_d - b->c_d) >= 0.000001)
		return -1;

	if (fabs(a->c_f - b->c_f) >= 0.000001)
		return -1;

	return 0;
}

static const char *template_json = "{\"c_b\":{\"a_i32\":0,\"a_i64\":0,\"b_a\":{\"a_i8\":0,\"a_i16\":0}},\"u_b\":false,\"u_c\":0,\"c_d\":0,\"c_f\":0}";

static const char *init_json = "{\"c_b\":{\"a_i32\":32,\"a_i64\":64,\"b_a\":{\"a_i8\":8,\"a_i16\":16}},\"u_b\":true,\"u_c\":1,\"c_d\":2.2,\"c_f\":3.3}";

int main(int argc, char** argv) {
	(void)argc;
	j2s_ctx ctx;
	char *buf;
	char cache[128] = "";
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;
	ctx.dump_desc = false;

	static struct_c init_struct = {
		.c_b = {
			.a_i32 = 32,
			.a_i64 = 64,
			.b_a = {
				.a_i8 = 8,
				.a_i16 = 16,
			},
		},
		.u_b = 1,
		.c_d = 2.2,
		.c_f = 3.3,
	};

	struct_c test_struct = {0};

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

	snprintf(cache, sizeof(cache), "/tmp/.j2s-cache-01-%d", (int)getpid());
	j2s_cache_save(&ctx, NULL, cache, &test_struct, NULL, 0);
	memset(&test_struct, 0, sizeof(test_struct));
	DASSERT(!j2s_cache_load(&ctx, NULL, cache, &test_struct, NULL, 0), goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);
	unlink(cache);
	cache[0] = '\0';

	/* Test apply JSON to struct */
	buf = "{\"c_b\":{\"a_i32\":23,\"b_a\":{\"a_i16\":61}},\"u_b\":0,\"c_d\":4.4,\"c_f\":5.5}";
	init_struct.u_b = 0;
	init_struct.c_b.a_i32 = 23;
	init_struct.c_b.b_a.a_i16 = 61;
	init_struct.c_d = 4.4;
	init_struct.c_f = 5.5;
	DASSERT(!j2s_apply_str(&ctx,buf, 0, &test_struct, NULL), goto err);
	DASSERT(!compare(&test_struct, &init_struct), goto err);

	/* Test query JSON from struct */
	const char *sub_json = "{\"c_b\":{\"a_i32\":23,\"b_a\":{\"a_i16\":61}},\"u_b\":false,\"c_d\":4.4,\"c_f\":5.5}";
	buf = "{\"c_b\":{\"a_i32\":0,\"b_a\":{\"a_i16\":0}},\"u_b\":0,\"c_d\":0,\"c_f\":0}";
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
