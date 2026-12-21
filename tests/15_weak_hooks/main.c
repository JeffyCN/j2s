/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 *
 * Standalone regression binary for C-02: strong link-time overrides of
 * j2s_alloc_data() / j2s_release_data() backed by a non-libc static slab pool.
 * If j2s ever routed a weak-allocated or j2s_add_data()-registered pointer to
 * libc free(), ASan/glibc would immediately abort.
 */
#include <stdalign.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "common.h" /* DASSERT (test helper) */
#include "input.h"

#define POOL_SLOTS     64u
#define POOL_SLOT_SIZE 256u

static _Alignas(16) uint8_t g_pool[POOL_SLOTS][POOL_SLOT_SIZE];
static bool g_pool_used[POOL_SLOTS];
static bool g_register_in_alloc = true;
static size_t g_weak_allocs = 0;
static size_t g_weak_releases = 0;
static size_t g_weak_live = 0;

static void *pool_alloc_raw(size_t size)
{
	if (size > POOL_SLOT_SIZE)
		return NULL;
	for (size_t i = 0; i < POOL_SLOTS; i++) {
		if (!g_pool_used[i]) {
			g_pool_used[i] = true;
			memset(g_pool[i], 0, size ? size : 1u);
			g_weak_allocs++;
			g_weak_live++;
			return g_pool[i];
		}
	}
	return NULL;
}

static bool pool_free_raw(void *ptr)
{
	uintptr_t base = (uintptr_t)g_pool;
	uintptr_t p = (uintptr_t)ptr;
	uintptr_t end = base + sizeof(g_pool);

	if (p < base || p >= end)
		return false;
	size_t off = (size_t)(p - base);
	DASSERT((off % POOL_SLOT_SIZE) == 0u, exit(1));
	size_t idx = off / POOL_SLOT_SIZE;
	DASSERT(idx < POOL_SLOTS && g_pool_used[idx], exit(1));
	g_pool_used[idx] = false;
	g_weak_releases++;
	DASSERT(g_weak_live > 0u, exit(1));
	g_weak_live--;
	return true;
}

/* Strong link-time overrides replacing libj2s weak defaults */
void *j2s_alloc_data(j2s_ctx *ctx, size_t size)
{
	void *p = pool_alloc_raw(size);

	if (!p)
		return NULL;
	if (g_register_in_alloc && ctx) {
		if (j2s_add_data(ctx, p, true) < 0) {
			pool_free_raw(p);
			return NULL;
		}
	}
	return p;
}

void j2s_release_data(j2s_ctx *ctx, void *ptr)
{
	(void)ctx;
	if (!ptr)
		return;
	DASSERT(pool_free_raw(ptr), exit(1));
}

/* Tier-1 HOOK allocator (must take precedence over WEAK overrides) */
typedef struct {
	size_t allocs;
	size_t frees;
	size_t live;
} hook_stats_t;

static void *hook_alloc_fn(void *user, size_t size)
{
	hook_stats_t *st = (hook_stats_t *)user;
	void *p = malloc(size ? size : 1u);
	if (p) {
		st->allocs++;
		st->live++;
	}
	return p;
}

static void hook_free_fn(void *user, void *ptr)
{
	hook_stats_t *st = (hook_stats_t *)user;
	if (!ptr)
		return;
	DASSERT(st->live > 0u, exit(1));
	st->frees++;
	st->live--;
	free(ptr);
}

static void test_weak_override_with_and_without_add_data(bool register_in_alloc)
{
	j2s_ctx ctx;
	weak_cfg_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	g_register_in_alloc = register_in_alloc;
	g_weak_allocs = 0;
	g_weak_releases = 0;
	g_weak_live = 0;

	j2s_init(&ctx);
	j2s_set_format_json(&ctx, false);

	/* 1. Initial apply allocates name, vals, tags[], tags[0], tags[1] (5 blocks) */
	const char *in1 =
		"{\"id\":1,\"name\":\"alpha\","
		"\"vals\":[10,20,30],\"vals_len\":3,"
		"\"tags\":[\"t0\",\"t1\"],\"tags_len\":2}";
	DASSERT(j2s_apply_str(&ctx, in1, strlen(in1), &cfg, NULL) == J2S_OK,
		exit(1));
	DASSERT(g_weak_live == 5u, exit(1));
	DASSERT(strcmp(cfg.name, "alpha") == 0 && cfg.vals_len == 3 &&
			cfg.tags_len == 2 && strcmp(cfg.tags[1], "t1") == 0,
		exit(1));

	/* 2. Replacement retires old 5 pool blocks via j2s_release_data (NOT libc free!) */
	const char *in2 =
		"{\"id\":2,\"name\":\"beta\","
		"\"vals\":[40,50],\"vals_len\":2,"
		"\"tags\":[\"x0\",\"x1\",\"x2\"],\"tags_len\":3}";
	DASSERT(j2s_apply_str(&ctx, in2, strlen(in2), &cfg, NULL) == J2S_OK,
		exit(1));
	DASSERT(g_weak_live == 6u && g_weak_releases == 5u, exit(1));
	DASSERT(strcmp(cfg.name, "beta") == 0 && cfg.vals_len == 2 &&
			cfg.tags_len == 3 && strcmp(cfg.tags[2], "x2") == 0,
		exit(1));

	/* 3. Failed apply rolls back new pool allocations via j2s_release_data */
	const char *bad =
		"{\"id\":99,\"name\":\"rolled\",\"vals_len\":50}";
	DASSERT(j2s_apply_str(&ctx, bad, strlen(bad), &cfg, NULL) ==
			J2S_ERR_RANGE,
		exit(1));
	DASSERT(g_weak_live == 6u && cfg.id == 2 &&
			strcmp(cfg.name, "beta") == 0,
		exit(1));

	/* 4. Teardown releases all remaining pool blocks via j2s_release_data */
	j2s_deinit(&ctx);
	DASSERT(g_weak_live == 0u && g_weak_allocs == g_weak_releases, exit(1));
}

static void test_manual_add_data_uses_weak_release(void)
{
	j2s_ctx ctx;
	weak_cfg_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	g_weak_allocs = 0;
	g_weak_releases = 0;
	g_weak_live = 0;

	j2s_init(&ctx);

	char *manual = (char *)pool_alloc_raw(32u);
	DASSERT(manual != NULL, exit(1));
	strcpy(manual, "manual_pool");
	DASSERT(j2s_add_data(&ctx, manual, true) == 0, exit(1));
	cfg.name = manual;

	/* Replace manual block -> must retire via j2s_release_data, NOT libc free */
	const char *patch = "{\"name\":\"replaced\"}";
	DASSERT(j2s_apply_str(&ctx, patch, strlen(patch), &cfg, NULL) == J2S_OK,
		exit(1));
	DASSERT(strcmp(cfg.name, "replaced") == 0 && g_weak_releases == 1u &&
			g_weak_live == 1u,
		exit(1));

	j2s_deinit(&ctx);
	DASSERT(g_weak_live == 0u && g_weak_allocs == g_weak_releases, exit(1));
}

static void test_hook_tier_overrides_weak_tier(void)
{
	j2s_ctx ctx;
	weak_cfg_t cfg;
	hook_stats_t hs;
	j2s_alloc_hooks_t hooks;

	memset(&cfg, 0, sizeof(cfg));
	memset(&hs, 0, sizeof(hs));
	g_weak_allocs = 0;
	g_weak_releases = 0;
	g_weak_live = 0;

	j2s_init(&ctx);
	hooks.alloc_fn = hook_alloc_fn;
	hooks.free_fn = hook_free_fn;
	hooks.user = &hs;
	DASSERT(j2s_set_alloc_hooks(&ctx, &hooks) == J2S_OK, exit(1));

	/* Explicit j2s_add_data on HOOK-configured ctx must free via hook_free_fn */
	char *hbuf = (char *)hook_alloc_fn(&hs, 16u);
	DASSERT(hbuf != NULL, exit(1));
	strcpy(hbuf, "hook_init");
	DASSERT(j2s_add_data(&ctx, hbuf, true) == 0, exit(1));
	cfg.name = hbuf;

	const char *patch = "{\"name\":\"hook_new\",\"vals\":[1,2],\"vals_len\":2}";
	DASSERT(j2s_apply_str(&ctx, patch, strlen(patch), &cfg, NULL) == J2S_OK,
		exit(1));
	DASSERT(g_weak_allocs == 0u && g_weak_releases == 0u, exit(1));
	DASSERT(hs.live == 2u && hs.frees == 1u, exit(1));

	j2s_deinit(&ctx);
	DASSERT(hs.live == 0u && hs.allocs == hs.frees, exit(1));
	DASSERT(g_weak_allocs == 0u && g_weak_releases == 0u, exit(1));
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	test_weak_override_with_and_without_add_data(true);
	test_weak_override_with_and_without_add_data(false);
	test_manual_add_data_uses_weak_release();
	test_hook_tier_overrides_weak_tier();
	return 0;
}
