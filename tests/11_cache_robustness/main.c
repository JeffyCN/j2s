/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

int main(int argc, char **argv)
{
	char cpath[128], spath[128], jpath[128];
	pid_t pid = getpid();
	j2s_ctx ctx;
	cache_root_t src, dst;
	const char auth[] = "auth-token-A";

	(void)argc;
	(void)argv;

	snprintf(cpath, sizeof(cpath), "/tmp/.j2s-test11-%d.cache", (int)pid);
	snprintf(spath, sizeof(spath), "/tmp/.j2s-test11-%d.sym", (int)pid);
	snprintf(jpath, sizeof(jpath), "/tmp/.j2s-test11-%d.json", (int)pid);
	unlink(cpath);
	unlink(spath);
	unlink(jpath);

	j2s_init(&ctx);

	/* NULL cache_path is rejected per 1.0 contract */
	memset(&dst, 0, sizeof(dst));
	DASSERT(j2s_cache_load(&ctx, NULL, NULL, &dst, NULL, 0) != J2S_OK,
		exit(1));

	/* 1. NULL pointer vs empty "" string roundtrip */
	memset(&src, 0, sizeof(src));
	src.version = 42;
	src.null_str = NULL;
	src.empty_str = (char *)"";
	src.text_str = (char *)"hello-cache";
	src.empty_arr = NULL;
	src.empty_arr_len = 0;
	cache_node_t local_nodes[2] = {
		{ .id = 7, .note = (char *)"first" },
		{ .id = 8, .note = NULL },
	};
	src.nodes = local_nodes;
	src.nodes_len = 2;
	strcpy(src.fixed_name, "fixed_ok");

	DASSERT(j2s_cache_save(&ctx, NULL, cpath, &src, auth, sizeof(auth)) ==
			J2S_OK,
		exit(1));

	/* Load twice into SAME dst to verify old pointers retire leak-free */
	DASSERT(j2s_cache_load(&ctx, NULL, cpath, &dst, auth, sizeof(auth)) ==
			J2S_OK,
		exit(1));
	DASSERT(j2s_cache_load(&ctx, NULL, cpath, &dst, auth, sizeof(auth)) ==
			J2S_OK,
		exit(1));

	DASSERT(dst.version == 42, exit(1));
	DASSERT(dst.null_str == NULL, exit(1));
	DASSERT(dst.empty_str != NULL && dst.empty_str[0] == '\0', exit(1));
	DASSERT(dst.text_str && strcmp(dst.text_str, "hello-cache") == 0,
		exit(1));
	DASSERT(dst.empty_arr == NULL && dst.empty_arr_len == 0, exit(1));
	DASSERT(dst.nodes_len == 2 && dst.nodes != NULL, exit(1));
	DASSERT(dst.nodes[0].id == 7 &&
			strcmp(dst.nodes[0].note, "first") == 0,
		exit(1));
	DASSERT(dst.nodes[1].id == 8 && dst.nodes[1].note == NULL, exit(1));
	DASSERT(strcmp(dst.fixed_name, "fixed_ok") == 0, exit(1));

	/* 2. Auth size / content mismatch rejected without corrupting dst */
	DASSERT(j2s_cache_load(&ctx, NULL, cpath, &dst, "wrong", 5) ==
			J2S_ERR_CACHE,
		exit(1));
	DASSERT(j2s_cache_load(&ctx, NULL, cpath, &dst, NULL, 0) ==
			J2S_ERR_CACHE,
		exit(1));
	DASSERT(dst.version == 42 && strcmp(dst.text_str, "hello-cache") == 0,
		exit(1));

	/* 3. Symlink rejected via O_NOFOLLOW */
	DASSERT(symlink(cpath, spath) == 0, exit(1));
	DASSERT(j2s_cache_load(&ctx, NULL, spath, &dst, auth, sizeof(auth)) !=
			J2S_OK,
		exit(1));
	unlink(spath);

	/* 4. Exact member name tampering (P4 strncmp != 0) & truncation rollback */
	size_t raw_sz = 0;
	uint8_t *raw = (uint8_t *)j2s_read_file(cpath, &raw_sz);
	DASSERT(raw != NULL && raw_sz > 120u, exit(1));

	/* Locate "text_str" inside cache records and mutate to "text_sts" (> "text_str") */
	bool mutated = false;
	for (size_t i = 0; i + 8u < raw_sz; i++) {
		if (memcmp(raw + i, "text_str", 8u) == 0) {
			raw[i + 7u] = 's'; /* strncmp("text_str","text_sts") < 0! */
			mutated = true;
			break;
		}
	}
	DASSERT(mutated, exit(1));
	FILE *fp = fopen(cpath, "wb");
	DASSERT(fp != NULL, exit(1));
	DASSERT(fwrite(raw, 1u, raw_sz, fp) == raw_sz, exit(1));
	fclose(fp);

	DASSERT(j2s_cache_load(&ctx, NULL, cpath, &dst, auth, sizeof(auth)) ==
			J2S_ERR_CACHE,
		exit(1));
	/* dst remains completely intact after rejected load! */
	DASSERT(dst.version == 42 && strcmp(dst.text_str, "hello-cache") == 0,
		exit(1));

	/* Truncate at multiple offsets and assert clean rejection + rollback */
	raw[0] = 'J';
	for (size_t cut = 10u; cut < raw_sz; cut += 37u) {
		fp = fopen(cpath, "wb");
		DASSERT(fp != NULL, exit(1));
		DASSERT(fwrite(raw, 1u, cut, fp) == cut, exit(1));
		fclose(fp);
		DASSERT(j2s_cache_load(&ctx, NULL, cpath, &dst, auth,
				       sizeof(auth)) != J2S_OK,
			exit(1));
		DASSERT(dst.version == 42 &&
				strcmp(dst.text_str, "hello-cache") == 0,
			exit(1));
	}
	free(raw);

	/* 5. Long J2S_CACHE env var (>600 bytes) handled without buffer overflow */
	fp = fopen(jpath, "wb");
	DASSERT(fp != NULL, exit(1));
	fputs("{\"version\":99,\"text_str\":\"from_file\"}", fp);
	fclose(fp);

	char long_env[700];
	memset(long_env, 'a', sizeof(long_env) - 1u);
	memcpy(long_env, "/tmp/no_such_dir_", 17u);
	long_env[sizeof(long_env) - 1u] = '\0';
	setenv("J2S_CACHE", long_env, 1);
	unsetenv("J2S_NO_CACHE");
	DASSERT(j2s_apply_file(&ctx, NULL, jpath, &dst, NULL) == 0, exit(1));
	DASSERT(dst.version == 99 && dst.null_str == NULL &&
			strcmp(dst.text_str, "from_file") == 0,
		exit(1));
	unsetenv("J2S_CACHE");

	unlink(cpath);
	unlink(jpath);
	j2s_deinit(&ctx);
	return 0;
}
