/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

/* j2s benchmark: measures struct<->JSON conversion throughput and peak RSS. */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "j2s.h"
#include "input.h"

#define ITERATIONS 500

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static long peak_rss_kb(void) {
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	return ru.ru_maxrss;
}

static void fill_cfg(bench_cfg *cfg) {
	memset(cfg, 0, sizeof(*cfg));
	strcpy(cfg->title, "bench_cfg_v1");
	cfg->version = 1.234567;
	for (int g = 0; g < 6; g++) {
		bench_group *grp = &cfg->groups[g];
		snprintf(grp->name, sizeof(grp->name), "group_%d", g);
		grp->mode = (bench_mode)(g % 3);
		for (int i = 0; i < 8; i++)
			grp->gains[i] = g * 100 + i;
		for (int i = 0; i < 4; i++) {
			grp->leaves[i].s_i16 = (int16_t)(i * -3);
			grp->leaves[i].s_u8 = (uint8_t)(i * 7);
			grp->leaves[i].s_f32 = 0.5f * i + g;
		}
		for (int r = 0; r < 2; r++)
			for (int c = 0; c < 4; c++)
				grp->coeffs[r][c] = 1.0 / (r * 4 + c + 1);
		grp->dyn_table_len = 64;
		grp->dyn_table = malloc(64 * sizeof(int));
		for (int i = 0; i < 64; i++)
			grp->dyn_table[i] = i * g;
		grp->desc = strdup("dynamic desc string");
		grp->counter = 0x1234567890UL + g;
		grp->offset64 = -0x5432109876L - g;
		grp->enable = (g % 2) == 0;
	}
}

static void free_cfg(j2s_ctx *ctx, bench_cfg *cfg) {
	for (int g = 0; g < 6; g++) {
		j2s_release_data(ctx, cfg->groups[g].dyn_table);
		j2s_release_data(ctx, cfg->groups[g].desc);
	}
}

int main(int argc, char **argv) {
	j2s_ctx ctx;
	bench_cfg cfg, cfg2;
	char *buf = NULL, *buf2 = NULL;
	double t0, t1, t_dump, t_modify, t_query;
	const char *sub_json =
		"{\"groups\":[{},{\"gains\":[3],\"leaves\":[{\"s_f32\":9.9}]}],"
		"\"version\":0}";
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;
	ctx.dump_desc = false;

	fill_cfg(&cfg);
	memset(&cfg2, 0, sizeof(cfg2));

	/* Correctness gate: dump -> parse roundtrip must keep the dump equal */
	buf = j2s_dump(&ctx, &cfg, NULL);
	if (!buf)
		goto out;

	if (j2s_apply_str(&ctx,buf, 0, &cfg2, NULL) < 0)
		goto out;
	buf2 = j2s_dump(&ctx, &cfg2, NULL);
	if (!buf2 || strcmp(buf, buf2))
		goto out;
	free(buf2);
	buf2 = NULL;
	free_cfg(&ctx, &cfg2);
	memset(&cfg2, 0, sizeof(cfg2));

	/* Bench dump: struct -> JSON string */
	t0 = now_ms();
	for (int i = 0; i < ITERATIONS; i++) {
		free(buf);
		buf = j2s_dump(&ctx, &cfg, NULL);
		if (!buf)
			goto out;
	}
	t1 = now_ms();
	t_dump = (t1 - t0) * 1000.0 / ITERATIONS;

	/* Bench modify: JSON string -> struct */
	t0 = now_ms();
	for (int i = 0; i < ITERATIONS; i++) {
		if (j2s_apply_str(&ctx,buf, 0, &cfg2, NULL) < 0)
			goto out;
		free_cfg(&ctx, &cfg2);
		memset(&cfg2, 0, sizeof(cfg2));
	}
	t1 = now_ms();
	t_modify = (t1 - t0) * 1000.0 / ITERATIONS;

	/* Bench query: read back a subset */
	t0 = now_ms();
	for (int i = 0; i < ITERATIONS; i++) {
		char *qbuf = NULL;
		if (j2s_query_str(&ctx, NULL, sub_json, 0, &cfg, &qbuf,
				  NULL, NULL) != J2S_OK || !qbuf)
			goto out;
		free(qbuf);
	}
	t1 = now_ms();
	t_query = (t1 - t0) * 1000.0 / ITERATIONS;

	printf("json_size=%zu bytes\n", strlen(buf));
	printf("dump_us_per_op=%.1f\n", t_dump);
	printf("modify_us_per_op=%.1f\n", t_modify);
	printf("query_us_per_op=%.1f\n", t_query);
	printf("peak_rss_kb=%ld\n", peak_rss_kb());

	ret = 0;
out:
	free(buf);
	free(buf2);
	free_cfg(&ctx, &cfg);
	free_cfg(&ctx, &cfg2);
	j2s_deinit(&ctx);
	(void)argc;
	(void)argv;
	return ret;
}
