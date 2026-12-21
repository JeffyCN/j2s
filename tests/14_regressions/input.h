/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#ifndef J2S_TEST_14_REGRESSIONS_H
#define J2S_TEST_14_REGRESSIONS_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
	REG_MODE_OFF = 0,
	REG_MODE_ON = 1,
} reg_mode_t;

typedef struct {
	int32_t x;
} array_item_t;

typedef int32_t custom_vec4_t[4];
typedef int32_t (*custom_row2_t)[2];

typedef struct {
	int32_t id;
	char *tag;
} reg_item_t;

typedef struct {
	int32_t count;
	int64_t s64;
	uint64_t u64;
	double dbl;
	reg_mode_t mode;
	bool flag;
	float f32;
	long slong;
	unsigned long ulong;
	array_item_t arr_item;
	custom_vec4_t vec4;
	custom_row2_t rows;
	uint32_t rows_len;

	uint8_t *tiny_arr;
	uint8_t tiny_arr_len;

	int32_t *dyn_vals;
	uint32_t dyn_vals_len;

	int32_t fixed_arr[4];

	char *name;
	reg_item_t *items;
	uint32_t items_len;
} reg_cfg_t;

#endif /* J2S_TEST_14_REGRESSIONS_H */
