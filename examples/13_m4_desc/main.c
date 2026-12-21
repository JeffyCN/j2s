/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include <stdio.h>
#include "j2s_generated_template_json.h"

int main(int argc, char** argv) {
	(void)argc; (void)argv;
	printf("Dump template JSON:\n%.*s\n", (int)_j2s_template_json_len, (const char *)_j2s_template_json);
	return 0;
}
