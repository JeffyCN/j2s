/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <stdbool.h>

typedef enum {
	DEV_AUTO = 0,
	DEV_MANUAL = 1,
} dev_mode_t;

typedef struct {
	/* @desc: device identifier */
	char name[16];
	dev_mode_t mode;
	int channels[4];
	double gain;
} compat_cfg_t;
