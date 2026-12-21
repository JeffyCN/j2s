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

	school_t school = {
		.name = strdup("school_a"),
		.classes = {
			{
				.name = strdup("class_a"),
				.groups = {
					{
						.name = strdup("group_a"),
						.students = {
							{
								.name = strdup("s_a"),
							},
							{
								.name = strdup("s_b"),
							},
						}
					},
					{
						.name = strdup("group_b"),
						.students = {
							{
								.name = strdup("s_c"),
							},
							{
								.name = strdup("s_d"),
							},
						}
					},
				}
			},
			{
				.name = strdup("class_b"),
				.groups = {
					{
						.name = strdup("group_c"),
						.students = {
							{
								.name = strdup("s_e"),
							},
							{
								.name = strdup("s_f"),
							},
						}
					},
					{
						.name = strdup("group_d"),
						.students = {
							{
								.name = strdup("s_g"),
							},
							{
								.name = strdup("s_h"),
							},
						}
					},
				}
			},
		},
	};

	/* Register fixture-owned strings: j2s_deinit() releases them. */
	j2s_add_data(&ctx, (void *)school.name, true);
	j2s_add_data(&ctx, (void *)school.classes[0].name, true);
	j2s_add_data(&ctx, (void *)school.classes[0].groups[0].name, true);
	j2s_add_data(&ctx, (void *)school.classes[0].groups[0].students[0].name, true);
	j2s_add_data(&ctx, (void *)school.classes[0].groups[0].students[1].name, true);
	j2s_add_data(&ctx, (void *)school.classes[0].groups[1].name, true);
	j2s_add_data(&ctx, (void *)school.classes[0].groups[1].students[0].name, true);
	j2s_add_data(&ctx, (void *)school.classes[0].groups[1].students[1].name, true);
	j2s_add_data(&ctx, (void *)school.classes[1].name, true);
	j2s_add_data(&ctx, (void *)school.classes[1].groups[0].name, true);
	j2s_add_data(&ctx, (void *)school.classes[1].groups[0].students[0].name, true);
	j2s_add_data(&ctx, (void *)school.classes[1].groups[0].students[1].name, true);
	j2s_add_data(&ctx, (void *)school.classes[1].groups[1].name, true);
	j2s_add_data(&ctx, (void *)school.classes[1].groups[1].students[0].name, true);
	j2s_add_data(&ctx, (void *)school.classes[1].groups[1].students[1].name, true);

	const char *json = 	"\n"
	"{\n"
	"        \"name\": \"\",\n"
	"	\"@classes_index\": [1],\n"
	"        \"classes\":      []\n"
	"}\n"
	"	";

	printf("Query JSON from struct:\n%s\n", json);
	j2s_query_str(&ctx, NULL, json, 0, &school, &buf, NULL, NULL);
	DASSERT(buf, goto err);
	printf("Result:\n%s\n", buf);
	free(buf);

	json = 	"\n"
	"{\n"
	"	\"@classes_index\": [1],\n"
	"        \"classes\":      [{\n"
	"                        \"name\": \"class_mod_b\",\n"
	"			\"@groups_index\": [0],\n"
	"                        \"groups\":       [{\n"
	"					\"@students_index\": [1],\n"
	"                                        \"students\":     [{\n"
	"                                                        \"name\": \"s_mod_f\"\n"
	"                                                }]\n"
	"                                }]\n"
	"                }]\n"
	"}\n"
	"	";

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
