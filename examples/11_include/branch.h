/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "leaf.h"

typedef leaf_t (*array_ptr_leaf_t)[3];
typedef struct {
	array_ptr_leaf_t leaves;
	int leaves_len;
} branch_t;
