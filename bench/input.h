/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include <stdbool.h>
#include <stdint.h>

typedef enum {
	MODE_A,
	MODE_B,
	MODE_C,
} bench_mode;

typedef struct {
	int16_t s_i16;
	uint8_t s_u8;
	float s_f32;
} bench_leaf;

typedef struct {
	char name[32];
	bench_mode mode;
	int32_t gains[8];
	bench_leaf leaves[4];
	double coeffs[2][4];
	int *dyn_table;
	int dyn_table_len;
	char *desc;
	uint64_t counter;
	int64_t offset64;
	bool enable;
} bench_group;

typedef struct {
	bench_group groups[6];
	char title[64];
	double version;
} bench_cfg;
