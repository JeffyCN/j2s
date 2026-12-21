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
	"        \"name\": \"school_a\",\n"
	"        \"classes\":      [{\n"
	"                        \"name\": \"class_a\",\n"
	"                        \"groups\":       [{\n"
	"                                        \"name\": \"group_a\",\n"
	"                                        \"students\":     [{\n"
	"                                                        \"name\": \"s_a\"\n"
	"                                                }, {\n"
	"                                                        \"name\": \"s_b\"\n"
	"                                                }]\n"
	"                                }, {\n"
	"                                        \"name\": \"group_b\",\n"
	"                                        \"students\":     [{\n"
	"                                                        \"name\": \"s_c\"\n"
	"                                                }, {\n"
	"                                                        \"name\": \"s_d\"\n"
	"                                                }]\n"
	"                                }]\n"
	"                }, {\n"
	"                        \"name\": \"class_b\",\n"
	"                        \"groups\":       [{\n"
	"                                        \"name\": \"group_c\",\n"
	"                                        \"students\":     [{\n"
	"                                                        \"name\": \"s_e\"\n"
	"                                                }, {\n"
	"                                                        \"name\": \"s_f\"\n"
	"                                                }]\n"
	"                                }, {\n"
	"                                        \"name\": \"group_d\",\n"
	"                                        \"students\":     [{\n"
	"                                                        \"name\": \"s_g\"\n"
	"                                                }, {\n"
	"                                                        \"name\": \"s_h\"\n"
	"                                                }]\n"
	"                                }]\n"
	"                }]\n"
	"}\n"
	"	";
	school_t school = {0};

	printf("Apply JSON:\n%s\n", json);
	DASSERT(!j2s_apply_str(&ctx,json, 0, &school, NULL), goto err);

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
