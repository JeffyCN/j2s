/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

static void verify_roundtrip_under_current_locale(j2s_ctx *ctx)
{
	num_box_t src = {
		.s_min = INT64_MIN,
		.s_max = INT64_MAX,
		.s_above53 = 9007199254740993LL, /* 2^53 + 1 */
		.u_max = UINT64_MAX,
		.u_highbit = 13835058055282163713ULL,
		.f32 = 3.1415927f,
		.f64 = 1.2345678901234567,
	};
	num_box_t dst;
	char *dumped = NULL, *queried = NULL;

	/* 1. Default legacy-compatible %1.6g float mode still preserves 64-bit ints */
	DASSERT(j2s_set_float_mode(ctx, J2S_FLOAT_LEGACY) == J2S_OK,
		exit(1));
	dumped = j2s_dump(ctx, &src, NULL);
	DASSERT(dumped != NULL, exit(1));
	DASSERT(strstr(dumped, "\"f64\":1.23457") != NULL, exit(1));
	DASSERT(strstr(dumped, "-9223372036854775808") != NULL, exit(1));
	DASSERT(strstr(dumped, "18446744073709551615") != NULL, exit(1));
	/* Verify no locale comma leaked into JSON number output */
	DASSERT(strstr(dumped, "1,23457") == NULL, exit(1));

	memset(&dst, 0, sizeof(dst));
	DASSERT(j2s_apply_str(ctx, dumped, strlen(dumped), &dst, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(dst.s_min == INT64_MIN, exit(1));
	DASSERT(dst.s_max == INT64_MAX, exit(1));
	DASSERT(dst.s_above53 == 9007199254740993LL, exit(1));
	DASSERT(dst.u_max == UINT64_MAX, exit(1));
	DASSERT(dst.u_highbit == 13835058055282163713ULL, exit(1));
	free(dumped);

	/* 2. Full IEEE-754 roundtrip mode (J2S_FLOAT_SHORTEST) */
	DASSERT(j2s_set_float_mode(ctx, J2S_FLOAT_SHORTEST) == J2S_OK, exit(1));
	dumped = j2s_dump(ctx, &src, NULL);
	DASSERT(dumped != NULL, exit(1));

	memset(&dst, 0, sizeof(dst));
	DASSERT(j2s_apply_str(ctx, dumped, strlen(dumped), &dst, NULL) ==
			J2S_OK,
		exit(1));
	DASSERT(dst.f32 == src.f32, exit(1));
	DASSERT(dst.f64 == src.f64, exit(1));
	DASSERT(dst.s_min == src.s_min && dst.u_max == src.u_max, exit(1));
	free(dumped);

	/* 3. Query path preserves exact 64-bit integer channels without double */
	const char *qtmpl =
		"{\"s_min\":0,\"s_above53\":0,\"u_max\":0,\"f64\":0}";
	DASSERT(j2s_query_str(ctx, NULL, qtmpl, strlen(qtmpl), &src, &queried,
			      NULL, NULL) == J2S_OK,
		exit(1));
	DASSERT(queried != NULL, exit(1));
	DASSERT(strstr(queried, "-9223372036854775808") != NULL, exit(1));
	DASSERT(strstr(queried, "9007199254740993") != NULL, exit(1));
	DASSERT(strstr(queried, "18446744073709551615") != NULL, exit(1));
	free(queried);

	/* 4. Non-finite NaN / Inf serialize safely as JSON null */
	src.f64 = NAN;
	src.f32 = INFINITY;
	dumped = j2s_dump(ctx, &src, NULL);
	DASSERT(dumped != NULL, exit(1));
	DASSERT(strstr(dumped, "\"f32\":null") != NULL, exit(1));
	DASSERT(strstr(dumped, "\"f64\":null") != NULL, exit(1));
	free(dumped);
}

int main(int argc, char **argv)
{
	static const char *const comma_locales[] = {
		"de_DE.UTF-8", "fr_FR.UTF-8", "es_ES.UTF-8",
		"de_DE",       "fr_FR",       ""
	};
	j2s_ctx ctx;

	(void)argc;
	(void)argv;

	j2s_init(&ctx);
	ctx.format_json = false;
	verify_roundtrip_under_current_locale(&ctx);

	/* Exercise under any installed comma-decimal locale on host */
	for (size_t i = 0; i < sizeof(comma_locales) / sizeof(comma_locales[0]);
	     i++) {
		if (setlocale(LC_NUMERIC, comma_locales[i]) != NULL)
			verify_roundtrip_under_current_locale(&ctx);
	}
	setlocale(LC_NUMERIC, "C");

	/* Direct unit check on j2s_buf_append_f64 radix normalization */
	j2s_buf_t b;
	j2s_buf_init(&b);
	DASSERT(j2s_buf_append_f64(&b, -0.0, J2S_FLOAT_LEGACY, false),
		exit(1));
	DASSERT(strcmp(b.data, "0") == 0, exit(1));
	j2s_buf_free(&b);

	j2s_deinit(&ctx);
	return 0;
}
