/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

typedef struct {
	int a_i;
} struct_a;

typedef struct {
	int b_i[2];
	int b_is[2][3];
	struct_a b_a[2];
	struct_a b_as[1][2];
} struct_b;
