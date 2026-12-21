/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 *
 * legacy-j2s source-compatibility regression suite.
 *
 * Exercises the opt-in "j2s_compat.h" surface end-to-end: template and
 * dump via the root-struct helpers, JSON file/modify/query wrappers,
 * file cache macros, struct_size, and the JSON-DOM entry points.  The
 * library itself is the unchanged 1.0 engine.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "j2s_compat.h" /* legacy source compatibility surface */
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

static int compare(const compat_cfg_t *a, const compat_cfg_t *b)
{
	if (strcmp(a->name, b->name) || a->mode != b->mode)
		return -1;
	if (memcmp(a->channels, b->channels, sizeof(a->channels)))
		return -1;
	if (fabs(a->gain - b->gain) >= 0.000001)
		return -1;
	return 0;
}

static compat_cfg_t init_cfg = {
	.name = "dev0",
	.mode = DEV_MANUAL,
	.channels = {1, 2},
	.gain = 1.5,
};

int main(int argc, char **argv)
{
	(void)argc;
	j2s_ctx ctx;
	compat_cfg_t cfg = {0};
	compat_cfg_t cfg2 = {0};
	j2s_json_t *dom = NULL;
	char *buf;
	int ret = -1;

	j2s_init(&ctx);
	ctx.format_json = false;
	ctx.dump_desc = false;

	/* legacy struct_size helper stays index-based */
	DASSERT(j2s_struct_size(&ctx, 0) > 0, goto err);

	/* Template JSON via the legacy root-struct helper */
	buf = j2s_dump_template_root_struct(&ctx);
	DASSERT(buf && strstr(buf, "\"gain\""), goto err);
	free(buf);

	/* Struct to JSON via the legacy root-struct helper */
	buf = j2s_dump_root_struct(&ctx, &init_cfg);
	DASSERT(buf && strstr(buf, "\"DEV_MANUAL\""), goto err);
	free(buf);

	/* JSON file to struct */
	DASSERT(!j2s_json_file_to_struct(&ctx, argv[1], &cfg), goto err);
	DASSERT(!compare(&cfg, &init_cfg), goto err);

	/* Partial modify via the legacy wrapper */
	DASSERT(!j2s_modify_struct(&ctx, "{\"gain\":2.5}", &cfg), goto err);
	DASSERT(fabs(cfg.gain - 2.5) < 0.000001, goto err);

	/* Query projection via the legacy wrapper */
	buf = j2s_query_struct(&ctx, "{\"gain\":0}", &cfg);
	DASSERT(buf && strstr(buf, "\"gain\":2.5"), goto err);
	free(buf);

	/* File cache macros (legacy unauthenticated pair) */
	char cache[128];
	snprintf(cache, sizeof(cache), "/tmp/.j2s-compat-cache-%d",
		 (int)getpid());
	j2s_save_cache(&ctx, cache, &cfg);
	memset(&cfg2, 0, sizeof(cfg2));
	DASSERT(!j2s_load_cache(&ctx, cache, &cfg2), goto err);
	DASSERT(!compare(&cfg2, &cfg), goto err);
	unlink(cache);

	/* JSON DOM roundtrip through the legacy helpers */
	dom = j2s_root_struct_to_json(&ctx, &cfg);
	DASSERT(dom, goto err);
	memset(&cfg2, 0, sizeof(cfg2));
	DASSERT(!j2s_json_to_root_struct(&ctx, dom, &cfg2), goto err);
	DASSERT(!compare(&cfg2, &cfg), goto err);
	j2s_json_node_free(dom);
	dom = NULL;

	/* Template DOM helper */
	dom = j2s_root_struct_to_template_json(&ctx);
	DASSERT(dom, goto err);
	j2s_json_node_free(dom);
	dom = NULL;

	ret = 0;
err:
	j2s_deinit(&ctx);
	if (dom)
		j2s_json_node_free(dom);
	return ret;
}
