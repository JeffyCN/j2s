/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <stdint.h>

typedef enum {
	WORKER_IDLE = 0,
	WORKER_BUSY = 1,
	WORKER_DONE = 2,
} worker_state_t;

typedef struct {
	int tid;
	int iter;
	int64_t token;
	worker_state_t state;
	char *label;
	int *vals;
	int vals_len;
	int matrix[2][2];
} worker_cfg_t;
