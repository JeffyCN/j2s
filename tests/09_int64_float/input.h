/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <stdint.h>

typedef struct {
	int64_t s_min;
	int64_t s_max;
	int64_t s_above53;
	uint64_t u_max;
	uint64_t u_highbit;
	float f32;
	double f64;
} num_box_t;
