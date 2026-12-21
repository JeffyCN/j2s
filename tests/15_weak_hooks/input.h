/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#ifndef J2S_TEST_15_WEAK_HOOKS_H
#define J2S_TEST_15_WEAK_HOOKS_H

#include <stdint.h>

typedef struct {
	int32_t id;
	char *name;
	int32_t *vals;
	uint32_t vals_len;
	char **tags;
	uint32_t tags_len;
} weak_cfg_t;

#endif /* J2S_TEST_15_WEAK_HOOKS_H */
