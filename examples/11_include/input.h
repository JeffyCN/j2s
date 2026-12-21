/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "branch.h"

typedef branch_t array_branch_t[2];
typedef struct {
	array_branch_t branches;
} tree_t;
