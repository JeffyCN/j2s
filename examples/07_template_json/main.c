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
	ctx.format_json = true;
	ctx.dump_desc = true;

	printf("Dump template JSON\n");
	buf = j2s_template_dump(&ctx, NULL, NULL, NULL);
	DASSERT(buf, goto err);
	printf("Result:\n%s\n", buf);
	free(buf);

	ret = 0;
err:
	j2s_deinit(&ctx);
	return ret;
}
