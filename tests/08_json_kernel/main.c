/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

static void test_escapes_and_surrogates(void)
{
	const char *src =
		"{\"esc\":\"\\\"\\\\\\/\\b\\f\\n\\r\\tA\\u0042\","
		"\"cjk\":\"\\u4e2d\\u6587\","
		"\"emoji\":\"\\uD83D\\uDE80\"}";
	j2s_json_doc_t *doc = NULL;
	j2s_parse_err_t err;
	j2s_json_t *root, *n;
	j2s_arena_t *arena;
	char *printed;

	DASSERT(j2s_json_parse(src, strlen(src), 32, &doc, &err) == J2S_OK,
		exit(1));
	root = j2s_json_doc_root(doc);
	arena = j2s_json_doc_arena(doc);
	DASSERT(root && root->type == J2S_JSON_OBJ, exit(1));

	n = j2s_json_obj_get(arena, root, "esc");
	DASSERT(n && n->type == J2S_JSON_STR, exit(1));
	DASSERT(strcmp(n->v.s.ptr, "\"\\/\b\f\n\r\tAB") == 0, exit(1));

	n = j2s_json_obj_get(arena, root, "cjk");
	DASSERT(n && n->v.s.len == 6u, exit(1));
	DASSERT(memcmp(n->v.s.ptr, "\xE4\xB8\xAD\xE6\x96\x87", 6u) == 0,
		exit(1));

	n = j2s_json_obj_get(arena, root, "emoji");
	DASSERT(n && n->v.s.len == 4u, exit(1));
	DASSERT(memcmp(n->v.s.ptr, "\xF0\x9F\x9A\x80", 4u) == 0, exit(1));

	printed = j2s_json_print(root, false, J2S_FLOAT_SHORTEST, NULL);
	DASSERT(printed != NULL, exit(1));
	j2s_json_free(doc);

	doc = NULL;
	DASSERT(j2s_json_parse(printed, strlen(printed), 32, &doc, &err) ==
			J2S_OK,
		exit(1));
	free(printed);
	j2s_json_free(doc);
}

static void test_malformed_and_locations(void)
{
	j2s_json_doc_t *doc = NULL;
	j2s_parse_err_t err;

	/* Line/column tracking on syntax error */
	const char *bad_loc = "{\n  \"ok\": 1,\n  \"bad\": truX\n}";
	DASSERT(j2s_json_parse(bad_loc, strlen(bad_loc), 32, &doc, &err) ==
			J2S_ERR_PARSE,
		exit(1));
	DASSERT(doc == NULL && err.line == 3u && err.col == 10u, exit(1));

	/* Unpaired UTF-16 high surrogate and lone low surrogate */
	const char *lone_hi = "{\"s\":\"\\uD83Dabc\"}";
	const char *lone_lo = "{\"s\":\"\\uDE80\"}";
	DASSERT(j2s_json_parse(lone_hi, strlen(lone_hi), 32, &doc, &err) ==
			J2S_ERR_PARSE,
		exit(1));
	DASSERT(j2s_json_parse(lone_lo, strlen(lone_lo), 32, &doc, &err) ==
			J2S_ERR_PARSE,
		exit(1));

	/* Unescaped control char, leading zero, trailing comma, trailing text */
	const char *bad_cases[] = {
		"{\"s\":\"a\x01z\"}",
		"{\"n\":01}",
		"{\"n\":1.}",
		"{\"n\":1e+}",
		"[1, 2,]",
		"{\"a\":1,}",
		"{\"a\":1} trailing",
		"",
	};
	for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
		DASSERT(j2s_json_parse(bad_cases[i], strlen(bad_cases[i]), 32,
				       &doc, &err) == J2S_ERR_PARSE,
			exit(1));
		DASSERT(doc == NULL, exit(1));
	}

	/* Input size overflow guard */
	DASSERT(j2s_json_parse("{}", J2S_MAX_INPUT_SIZE + 1u, 32, &doc, &err) ==
			J2S_ERR_PARAM,
		exit(1));
	DASSERT(j2s_json_parse("{}", SIZE_MAX, 32, &doc, &err) == J2S_ERR_PARAM,
		exit(1));
}

static void test_numbers_and_long_token(void)
{
	/* >64 byte decimal number token + full 64-bit integer channels */
	const char *src =
		"{\"i64_min\":-9223372036854775808,"
		"\"i64_max\":9223372036854775807,"
		"\"u64_max\":18446744073709551615,"
		"\"big_f\":18446744073709551616,"
		"\"long_tok\":0.00000000000000000000000000000000000000000000000000000000000000000000125}";
	j2s_json_doc_t *doc = NULL;
	j2s_json_t *root, *n;
	j2s_arena_t *arena;

	DASSERT(j2s_json_parse(src, strlen(src), 32, &doc, NULL) == J2S_OK,
		exit(1));
	root = j2s_json_doc_root(doc);
	arena = j2s_json_doc_arena(doc);

	n = j2s_json_obj_get(arena, root, "i64_min");
	DASSERT(n && n->num_kind == J2S_NUM_I64 && n->v.i64 == INT64_MIN,
		exit(1));

	n = j2s_json_obj_get(arena, root, "i64_max");
	DASSERT(n && n->num_kind == J2S_NUM_I64 && n->v.i64 == INT64_MAX,
		exit(1));

	n = j2s_json_obj_get(arena, root, "u64_max");
	DASSERT(n && n->num_kind == J2S_NUM_U64 && n->v.u64 == UINT64_MAX,
		exit(1));

	n = j2s_json_obj_get(arena, root, "big_f");
	DASSERT(n && n->num_kind == J2S_NUM_F64 && n->v.f64 > 1.8e19, exit(1));

	n = j2s_json_obj_get(arena, root, "long_tok");
	DASSERT(n && n->num_kind == J2S_NUM_F64 &&
			fabs(n->v.f64 - 1.25e-69) < 1e-80,
		exit(1));

	j2s_json_free(doc);
}

static void test_depth_duplicate_keys_and_hash_collisions(void)
{
	j2s_json_doc_t *doc = NULL;
	j2s_parse_err_t err;

	/* Depth 4 passes under max_depth=4; depth 5 fails with J2S_ERR_DEPTH */
	DASSERT(j2s_json_parse("[[[[]]]]", 8, 4, &doc, &err) == J2S_OK,
		exit(1));
	j2s_json_free(doc);
	doc = NULL;

	DASSERT(j2s_json_parse("[[[[[]]]]]", 10, 4, &doc, &err) ==
			J2S_ERR_DEPTH,
		exit(1));

	/* Duplicate keys (last-key-wins) + hash bucket collisions on >16 keys */
	j2s_buf_t b;
	j2s_buf_init(&b);
	j2s_buf_putc(&b, '{');
	for (int i = 0; i < 40; i++) {
		char entry[64];
		if (i > 0)
			j2s_buf_putc(&b, ',');
		snprintf(entry, sizeof(entry), "\"k_%d\":%d", i, i * 10);
		j2s_buf_append_cstr(&b, entry);
	}
	/* Append duplicate keys at end to verify last-key-wins */
	j2s_buf_append_cstr(&b, ",\"k_3\":999,\"dup\":1,\"dup\":2}");

	DASSERT(j2s_json_parse(b.data, b.len, 16, &doc, &err) == J2S_OK,
		exit(1));
	j2s_buf_free(&b);

	j2s_json_t *root = j2s_json_doc_root(doc);
	j2s_arena_t *arena = j2s_json_doc_arena(doc);
	for (int i = 0; i < 40; i++) {
		char kname[32];
		snprintf(kname, sizeof(kname), "k_%d", i);
		j2s_json_t *n = j2s_json_obj_get(arena, root, kname);
		int64_t expected = (i == 3) ? 999 : (i * 10);
		DASSERT(n && n->v.i64 == expected, exit(1));
	}
	j2s_json_t *dup = j2s_json_obj_get(arena, root, "dup");
	DASSERT(dup && dup->v.i64 == 2, exit(1));
	j2s_json_free(doc);
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	test_escapes_and_surrogates();
	test_malformed_and_locations();
	test_numbers_and_long_token();
	test_depth_duplicate_keys_and_hash_collisions();
	return 0;
}
