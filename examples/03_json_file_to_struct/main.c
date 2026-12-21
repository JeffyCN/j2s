/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

int main(int argc, char** argv) {
	j2s_ctx ctx;
	char *buf;
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;

	DASSERT_MSG(argc > 1, exit(-1), "usage: %s <JSON file>\n", argv[0]);

	school_t school = {0};

	printf("Apply JSON file:\n%s\n", argv[1]);
	DASSERT(!j2s_apply_file(&ctx, NULL, argv[1], &school, NULL), goto err);

	/* Verify */
	buf = j2s_dump(&ctx, &school, NULL);
	DASSERT(buf, goto err);
	printf("Result:\n%s\n", buf);
	free(buf);

	ret = 0;
err:
	j2s_deinit(&ctx);
	return ret;
}
