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

	const char *json = 	"\n"
	"{\n"
	"	\"branches\":	[{\n"
	"			\"leaves\":	[[{\n"
	"						\"color\":	\"YELLOW\"\n"
	"					}, {\n"
	"						\"color\":	\"YELLOW\"\n"
	"					}, {\n"
	"						\"color\":	\"YELLOW\"\n"
	"					}], [{\n"
	"						\"color\":	\"RED\"\n"
	"					}, {\n"
	"						\"color\":	\"GREEN\"\n"
	"					}, {\n"
	"						\"color\":	\"YELLOW\"\n"
	"					}]]\n"
	"		}, {\n"
	"			\"leaves\":	[[{\n"
	"						\"color\":	\"GREEN\"\n"
	"					}, {\n"
	"						\"color\":	\"GREEN\"\n"
	"					}, {\n"
	"						\"color\":	\"GREEN\"\n"
	"					}], [{\n"
	"						\"color\":	\"GREEN\"\n"
	"					}, {\n"
	"						\"color\":	\"RED\"\n"
	"					}, {\n"
	"						\"color\":	\"YELLOW\"\n"
	"					}], [{\n"
	"						\"color\":	\"YELLOW\"\n"
	"					}, {\n"
	"						\"color\":	\"RED\"\n"
	"					}, {\n"
	"						\"color\":	\"GREEN\"\n"
	"					}]]\n"
	"		}]\n"
	"}\n"
	"	";
	tree_t tree = {0};

	printf("Apply JSON:\n%s\n", json);
	DASSERT(!j2s_apply_str(&ctx,json, 0, &tree, NULL), goto err);

	/* Verify */
	buf = j2s_dump(&ctx, &tree, NULL);
	DASSERT(buf, goto err);
	printf("Result:\n%s\n", buf);
	free(buf);

	ret = 0;
err:
	j2s_deinit(&ctx);
	return ret;
}
