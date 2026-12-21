/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <stdint.h>

typedef struct {
	int id;
	char *note;
} cache_node_t;

typedef struct {
	int version;
	char *null_str;
	char *empty_str;
	char *text_str;
	int *empty_arr;
	int empty_arr_len;
	cache_node_t *nodes;
	int nodes_len;
	char fixed_name[16];
} cache_root_t;
