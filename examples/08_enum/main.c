/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

int main(int argc, char** argv) {
	(void)argc; (void)argv;
	j2s_ctx ctx;
	char *buf;
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;

	leaf_t leaf = {
		.color = RED,
	};

	printf("template JSON with enum\n");
	buf = j2s_template_dump(&ctx, NULL, NULL, NULL);
	DASSERT(buf, goto err);
	printf("Result:\n%s\n", buf);
	free(buf);

	const char *json = 	"\n"
	"{\n"
	"        \"color\": \"YELLOW\"\n"
	"}\n"
	"	";

	printf("Apply JSON:\n%s\n", json);
	DASSERT(!j2s_apply_str(&ctx,json, 0, &leaf, NULL), goto err);

	/* Verify */
	buf = j2s_dump(&ctx, &leaf, NULL);
	DASSERT(buf, goto err);
	printf("Result:\n%s\n", buf);
	free(buf);

	ret = 0;
err:
	j2s_deinit(&ctx);
	return ret;
}
