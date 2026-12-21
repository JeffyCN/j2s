/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "j2s_json.h"
#include "j2s_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>

static inline void json_set_tls_err(j2s_err_t code, const j2s_parse_err_t *perr)
{
	j2s_tls_set_error(code, perr);
}

/* =========================================================================
 * 1. Arena Allocator (contiguous 8-byte aligned blocks, O(1) teardown)
 * ========================================================================= */

#define J2S_ARENA_MIN_CAP 1024u
#define J2S_ARENA_MAX_BLK_CAP 16384u

typedef struct j2s_arena_blk {
	struct j2s_arena_blk *next;
	size_t used;
	size_t cap;
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
	_Alignas(8) uint8_t data[];
#elif defined(__GNUC__) || defined(__clang__)
	uint8_t data[] __attribute__((aligned(8)));
#else
	uint64_t _align_pad;
	uint8_t data[];
#endif
} j2s_arena_blk_t;

struct j2s_arena {
	j2s_arena_blk_t *head;
	j2s_arena_blk_t *cur;
	size_t next_cap;
};

struct j2s_json_slot {
	uint32_t hash;
	j2s_json_t *node;
};

struct j2s_json_doc {
	j2s_arena_t *arena;
	j2s_json_t *root;
	uint32_t node_count;
};

static size_t align8(size_t n)
{
	if (n > SIZE_MAX - 7u)
		return 0;
	return (n + 7u) & ~(size_t)7u;
}

static j2s_arena_blk_t *arena_new_blk(size_t payload_cap)
{
	j2s_arena_blk_t *blk;

	if (payload_cap > SIZE_MAX - sizeof(j2s_arena_blk_t))
		return NULL;
	blk = (j2s_arena_blk_t *)malloc(sizeof(j2s_arena_blk_t) + payload_cap);
	if (!blk)
		return NULL;
	blk->next = NULL;
	blk->used = 0;
	blk->cap = payload_cap;
	return blk;
}

static j2s_arena_t *j2s_arena_create(size_t initial_cap)
{
	j2s_arena_t *a;
	size_t cap = initial_cap < J2S_ARENA_MIN_CAP ? J2S_ARENA_MIN_CAP
						     : initial_cap;

	cap = align8(cap);
	if (!cap)
		return NULL;

	a = (j2s_arena_t *)malloc(sizeof(*a));
	if (!a)
		return NULL;

	a->head = arena_new_blk(cap);
	if (!a->head) {
		free(a);
		return NULL;
	}
	a->cur = a->head;
	if (cap < J2S_ARENA_MAX_BLK_CAP / 2u)
		a->next_cap = cap * 2u;
	else
		a->next_cap = J2S_ARENA_MAX_BLK_CAP;
	return a;
}

static void j2s_arena_destroy(j2s_arena_t *a)
{
	j2s_arena_blk_t *blk, *next;

	if (!a)
		return;
	for (blk = a->head; blk; blk = next) {
		next = blk->next;
		free(blk);
	}
	free(a);
}

static void *j2s_arena_alloc(j2s_arena_t *a, size_t size, bool zero_init)
{
	size_t need;
	void *ptr;

	if (!a)
		return NULL;
	if (size == 0)
		size = 1;
	need = align8(size);
	if (!need)
		return NULL;

	if (a->cur->cap - a->cur->used < need) {
		size_t blk_cap = a->next_cap;
		j2s_arena_blk_t *blk;

		if (need > blk_cap)
			blk_cap = need;
		blk = arena_new_blk(blk_cap);
		if (!blk)
			return NULL;
		a->cur->next = blk;
		a->cur = blk;
		if (a->next_cap < J2S_ARENA_MAX_BLK_CAP) {
			a->next_cap *= 2u;
			if (a->next_cap > J2S_ARENA_MAX_BLK_CAP)
				a->next_cap = J2S_ARENA_MAX_BLK_CAP;
		}
	}

	ptr = a->cur->data + a->cur->used;
	a->cur->used += need;
	if (zero_init)
		memset(ptr, 0, size);
	return ptr;
}

/* =========================================================================
 * 2. C-Locale Float Conversion (immune to non-C LC_NUMERIC)
 * ========================================================================= */

static pthread_once_t g_cloc_once = PTHREAD_ONCE_INIT;
static locale_t g_cloc = (locale_t)0;

static void init_c_locale(void)
{
	g_cloc = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
}

static locale_t get_c_locale(void)
{
	pthread_once(&g_cloc_once, init_c_locale);
	return g_cloc;
}

/* Exact IEEE-754 powers of 10 (10^0 .. 10^22 are exact in binary64) */
static const double j2s_pow10_d[23] = {
	1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
	1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
	1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

static const uint64_t j2s_pow10_u64[18] = {
	1ULL,
	10ULL,
	100ULL,
	1000ULL,
	10000ULL,
	100000ULL,
	1000000ULL,
	10000000ULL,
	100000000ULL,
	1000000000ULL,
	10000000000ULL,
	100000000000ULL,
	1000000000000ULL,
	10000000000000ULL,
	100000000000000ULL,
	1000000000000000ULL,
	10000000000000000ULL,
	100000000000000000ULL
};

static bool fast_parse_double_c(const char *s, size_t len, double *out)
{
	size_t i = 0;
	bool neg = false;
	uint64_t mant = 0;
	int sig = 0;
	int exp_adj = 0;
	int exp_val = 0;
	bool exp_neg = false;
	int net_exp;
	double val;

	if (i < len && s[i] == '-') {
		neg = true;
		i++;
	}
	if (i >= len || s[i] < '0' || s[i] > '9')
		return false;

	while (i < len && s[i] >= '0' && s[i] <= '9') {
		uint64_t d = (uint64_t)(s[i] - '0');
		if (sig < 15) {
			mant = mant * 10u + d;
			if (mant != 0u)
				sig++;
		} else {
			return false;
		}
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		if (i >= len || s[i] < '0' || s[i] > '9')
			return false;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			uint64_t d = (uint64_t)(s[i] - '0');
			if (sig < 15) {
				mant = mant * 10u + d;
				exp_adj--;
				if (mant != 0u)
					sig++;
			} else {
				return false;
			}
			i++;
		}
	}
	if (i < len && (s[i] == 'e' || s[i] == 'E')) {
		i++;
		if (i < len && (s[i] == '+' || s[i] == '-')) {
			exp_neg = (s[i] == '-');
			i++;
		}
		if (i >= len || s[i] < '0' || s[i] > '9')
			return false;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (exp_val < 10000)
				exp_val = exp_val * 10 + (s[i] - '0');
			i++;
		}
		if (exp_neg)
			exp_val = -exp_val;
	}
	if (i != len)
		return false;

	if (mant == 0u) {
		*out = neg ? -0.0 : 0.0;
		return true;
	}
	if (exp_val > 1000 || exp_val < -1000)
		return false;

	net_exp = exp_val + exp_adj;
	if (net_exp < -22 || net_exp > 22)
		return false;

	/* Exact by Clinger's theorem: mant <= 10^15 - 1 < 2^53 and |net_exp| <= 22 */
	val = (double)mant;
	if (net_exp > 0)
		val *= j2s_pow10_d[net_exp];
	else if (net_exp < 0)
		val /= j2s_pow10_d[-net_exp];

	*out = neg ? -val : val;
	return true;
}

/* Clean-room exact arbitrary-precision decimal-to-double fallback */
#define J2S_BIG_LIMBS 128u

typedef struct {
	uint32_t d[J2S_BIG_LIMBS];
	uint32_t n; /* Active limbs; 0 represents zero */
} j2s_big_t;

static void big_trim(j2s_big_t *b)
{
	while (b->n > 0u && b->d[b->n - 1u] == 0u)
		b->n--;
}

static bool big_mul_add_u32(j2s_big_t *b, uint32_t mul, uint32_t add)
{
	uint64_t carry = add;

	for (uint32_t i = 0u; i < b->n; i++) {
		uint64_t v = (uint64_t)b->d[i] * mul + carry;
		b->d[i] = (uint32_t)v;
		carry = v >> 32;
	}
	if (carry > 0u) {
		if (b->n >= J2S_BIG_LIMBS)
			return false;
		b->d[b->n++] = (uint32_t)carry;
	}
	return true;
}

static bool big_mul_pow10(j2s_big_t *b, unsigned int p)
{
	static const uint32_t p10[9] = {
		1u, 10u, 100u, 1000u, 10000u,
		100000u, 1000000u, 10000000u, 100000000u
	};

	while (p >= 9u) {
		if (!big_mul_add_u32(b, 1000000000u, 0u))
			return false;
		p -= 9u;
	}
	if (p > 0u && !big_mul_add_u32(b, p10[p], 0u))
		return false;
	return true;
}

static bool big_from_digits(j2s_big_t *b, const uint8_t *digits, size_t ndig)
{
	size_t idx = 0u;

	b->n = 0u;
	while (idx < ndig) {
		uint32_t chunk = 0u;
		uint32_t mul = 1u;
		for (size_t k = 0u; k < 9u && idx < ndig; k++, idx++) {
			chunk = chunk * 10u + digits[idx];
			mul *= 10u;
		}
		if (!big_mul_add_u32(b, mul, chunk))
			return false;
	}
	big_trim(b);
	return true;
}

static bool big_shl_bits(j2s_big_t *b, unsigned int shift)
{
	unsigned int wshift, bshift;
	uint32_t old_n;

	if (b->n == 0u || shift == 0u)
		return true;
	wshift = shift / 32u;
	bshift = shift % 32u;
	old_n = b->n;

	if (wshift >= J2S_BIG_LIMBS || old_n > J2S_BIG_LIMBS - wshift)
		return false;
	if (bshift == 0u) {
		for (uint32_t i = old_n; i > 0u; i--)
			b->d[i - 1u + wshift] = b->d[i - 1u];
		for (uint32_t i = 0u; i < wshift; i++)
			b->d[i] = 0u;
		b->n = old_n + wshift;
		return true;
	}

	uint32_t top = b->d[old_n - 1u] >> (32u - bshift);
	if (top != 0u && old_n + wshift >= J2S_BIG_LIMBS)
		return false;
	if (top != 0u)
		b->d[old_n + wshift] = top;
	for (uint32_t i = old_n - 1u; i > 0u; i--) {
		b->d[i + wshift] = (b->d[i] << bshift) |
				   (b->d[i - 1u] >> (32u - bshift));
	}
	b->d[wshift] = b->d[0] << bshift;
	for (uint32_t i = 0u; i < wshift; i++)
		b->d[i] = 0u;
	b->n = old_n + wshift + (top != 0u ? 1u : 0u);
	return true;
}

static int big_bitlen(const j2s_big_t *b)
{
	uint32_t hi;
	int bits = 0;

	if (b->n == 0u)
		return 0;
	hi = b->d[b->n - 1u];
	while (hi != 0u) {
		bits++;
		hi >>= 1;
	}
	return (int)((b->n - 1u) * 32u) + bits;
}

static int big_cmp(const j2s_big_t *a, const j2s_big_t *b)
{
	if (a->n != b->n)
		return a->n < b->n ? -1 : 1;
	for (uint32_t i = a->n; i > 0u; i--) {
		uint32_t ai = a->d[i - 1u];
		uint32_t bi = b->d[i - 1u];
		if (ai != bi)
			return ai < bi ? -1 : 1;
	}
	return 0;
}

static void big_sub(j2s_big_t *a, const j2s_big_t *b)
{
	uint64_t borrow = 0u;

	for (uint32_t i = 0u; i < a->n; i++) {
		uint64_t bi = (i < b->n) ? (uint64_t)b->d[i] : 0u;
		uint64_t diff = (uint64_t)a->d[i] - bi - borrow;
		a->d[i] = (uint32_t)diff;
		borrow = (diff >> 63) & 1u;
	}
	big_trim(a);
}

static bool fallback_parse_double_c(const char *s, size_t len, double *out)
{
	enum { MAX_SIG_DIGITS = 768 };
	uint8_t digits[MAX_SIG_DIGITS];
	size_t ndig = 0u;
	bool sticky = false;
	bool neg = false;
	bool seen_dot = false;
	bool seen_any_digit = false;
	bool seen_exp_digit = false;
	int64_t exp_adj = 0;
	int64_t exp_val = 0;
	bool exp_neg = false;
	int64_t exp10;
	int64_t sci_exp;
	size_t i = 0u;
	j2s_big_t num, den;
	int e, target_e, shift, cmp;
	uint64_t q = 0u;
	uint64_t bits;

	if (i < len && s[i] == '-') {
		neg = true;
		i++;
	}
	while (i < len) {
		char ch = s[i];
		if (ch >= '0' && ch <= '9') {
			uint8_t d = (uint8_t)(ch - '0');
			seen_any_digit = true;
			if (ndig == 0u && d == 0u) {
				if (seen_dot && exp_adj > -1000000000LL)
					exp_adj--;
			} else if (ndig < MAX_SIG_DIGITS) {
				digits[ndig++] = d;
				if (seen_dot && exp_adj > -1000000000LL)
					exp_adj--;
			} else {
				if (!seen_dot && exp_adj < 1000000000LL)
					exp_adj++;
				if (d != 0u)
					sticky = true;
			}
			i++;
		} else if (ch == '.' && !seen_dot) {
			seen_dot = true;
			i++;
		} else {
			break;
		}
	}
	if (!seen_any_digit)
		return false;

	if (i < len && (s[i] == 'e' || s[i] == 'E')) {
		i++;
		if (i < len && (s[i] == '+' || s[i] == '-')) {
			exp_neg = (s[i] == '-');
			i++;
		}
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			seen_exp_digit = true;
			if (exp_val < 100000000LL)
				exp_val = exp_val * 10 + (int64_t)(s[i] - '0');
			i++;
		}
		if (!seen_exp_digit)
			return false;
		if (exp_neg)
			exp_val = -exp_val;
	}
	if (i != len)
		return false;

	while (ndig > 0u && digits[ndig - 1u] == 0u) {
		ndig--;
		exp_adj++;
	}
	if (ndig == 0u) {
		*out = neg ? -0.0 : 0.0;
		return true;
	}

	exp10 = exp_val + exp_adj;
	sci_exp = exp10 + (int64_t)(ndig - 1u);
	if (sci_exp > 309)
		return false;
	if (sci_exp < -325) {
		*out = neg ? -0.0 : 0.0;
		return true;
	}

	/* Exact Clinger fast path when significand < 2^53 and |exp10| <= 22 */
	if (ndig <= 15u && exp10 >= -22 && exp10 <= 22) {
		uint64_t mant = 0u;
		double val;
		for (size_t k = 0u; k < ndig; k++)
			mant = mant * 10u + digits[k];
		if (!sticky) {
			val = (double)mant;
			if (exp10 > 0)
				val *= j2s_pow10_d[exp10];
			else if (exp10 < 0)
				val /= j2s_pow10_d[-exp10];
			*out = neg ? -val : val;
			return true;
		}
	}

	/* Exact multiprecision decimal-to-binary64 rounding (0 ULP) */
	if (!big_from_digits(&num, digits, ndig))
		return false;
	den.d[0] = 1u;
	den.n = 1u;

	if (exp10 > 0) {
		if (!big_mul_pow10(&num, (unsigned int)exp10))
			return false;
	} else if (exp10 < 0) {
		if (!big_mul_pow10(&den, (unsigned int)(-exp10)))
			return false;
	}

	/* Exact binary exponent e such that 2^e <= num/den < 2^(e+1) */
	e = big_bitlen(&num) - big_bitlen(&den);
	if (e >= 0) {
		j2s_big_t tmp = den;
		if (!big_shl_bits(&tmp, (unsigned int)e))
			return false;
		if (big_cmp(&num, &tmp) < 0)
			e--;
	} else {
		j2s_big_t tmp = num;
		if (!big_shl_bits(&tmp, (unsigned int)(-e)))
			return false;
		if (big_cmp(&tmp, &den) < 0)
			e--;
	}

	if (e > 1023)
		return false;
	if (e < -1075) {
		*out = neg ? -0.0 : 0.0;
		return true;
	}

	target_e = e - 52;
	if (target_e < -1074)
		target_e = -1074;
	shift = target_e + 52;

	if (shift > 0) {
		if (!big_shl_bits(&den, (unsigned int)shift))
			return false;
	} else if (shift < 0) {
		if (!big_shl_bits(&num, (unsigned int)(-shift)))
			return false;
	}

	/* Extract exact 53-bit significand q = floor((num/den) * 2^(-target_e)) */
	for (int b = 52; b >= 0; b--) {
		q <<= 1;
		if (big_cmp(&num, &den) >= 0) {
			big_sub(&num, &den);
			q |= 1u;
		}
		if (b > 0 && !big_shl_bits(&num, 1u))
			return false;
	}

	/* Exact round-to-nearest-even using remainder and sticky flag */
	if (!big_shl_bits(&num, 1u))
		return false;
	cmp = big_cmp(&num, &den);
	if (cmp > 0 || (cmp == 0 && (sticky || (q & 1u) != 0u)))
		q++;

	if (q == (1ULL << 53)) {
		q >>= 1;
		target_e++;
	}
	if (target_e > 971)
		return false;

	if (q == 0u) {
		bits = 0u;
	} else if (q < (1ULL << 52)) {
		bits = q; /* Subnormal (target_e == -1074) */
	} else {
		uint64_t ieee_exp = (uint64_t)(target_e + 52 + 1023);
		bits = (ieee_exp << 52) | (q & ((1ULL << 52) - 1u));
	}
	if (neg)
		bits |= (1ULL << 63);
	memcpy(out, &bits, sizeof(bits));
	return true;
}

bool j2s_parse_double_c_locale(const char *slice, size_t len, double *out)
{
	char stack_buf[64];
	char *buf = stack_buf;
	char *end = NULL;
	locale_t cloc;
	double val;
	bool ok = false;

	if (fast_parse_double_c(slice, len, out))
		return true;

	cloc = get_c_locale();
	if (!cloc)
		return fallback_parse_double_c(slice, len, out);

	if (len >= sizeof(stack_buf)) {
		buf = (char *)malloc(len + 1u);
		if (!buf)
			return false;
	}
	memcpy(buf, slice, len);
	buf[len] = '\0';

	errno = 0;
	val = strtod_l(buf, &end, cloc);
	if (end == buf + len && isfinite(val) &&
	    !(errno == ERANGE && fabs(val) > 1.0)) {
		*out = val;
		ok = true;
	}

	if (buf != stack_buf)
		free(buf);
	return ok;
}

/* =========================================================================
 * 3. Streaming Byte Buffer & Primitive Serializers
 * ========================================================================= */

static const char j2s_digits2[201] =
	"0001020304050607080910111213141516171819"
	"2021222324252627282930313233343536373839"
	"4041424344454647484950515253545556575859"
	"6061626364656667686970717273747576777879"
	"8081828384858687888990919293949596979899";

/* 1 for bytes that require JSON string escaping (0x00..0x1F, '"', '\\') */
static const uint8_t j2s_needs_esc[256] = {
	1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
	1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
	0,0,1,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,1,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0
};

static inline char *fmt_u64_back(uint64_t val, char *end)
{
	while (val >= 100u) {
		size_t idx = (size_t)(val % 100u) * 2u;
		val /= 100u;
		end -= 2;
		memcpy(end, j2s_digits2 + idx, 2u);
	}
	if (val >= 10u) {
		size_t idx = (size_t)val * 2u;
		end -= 2;
		memcpy(end, j2s_digits2 + idx, 2u);
	} else {
		*--end = (char)('0' + val);
	}
	return end;
}

#define buf_ensure      j2s_buf_ensure_inline
#define buf_raw_putc    j2s_buf_raw_putc
#define buf_raw_append  j2s_buf_raw_append
#define buf_raw_indent  j2s_buf_raw_indent

uint32_t j2s_fnv1a32(const char *s, size_t len)
{
	uint32_t h = 2166136261u;

	for (size_t i = 0; i < len; i++) {
		h ^= (uint8_t)s[i];
		h *= 16777619u;
	}
	return h ? h : 1u;
}

void j2s_buf_init(j2s_buf_t *buf)
{
	if (!buf)
		return;
	buf->data = NULL;
	buf->len = 0;
	buf->cap = 0;
	buf->failed = false;
	buf->fixed = false;
}

void j2s_buf_init_cap(j2s_buf_t *buf, size_t initial_cap)
{
	j2s_buf_init(buf);
	if (!buf || initial_cap == 0)
		return;
	buf->data = (char *)malloc(initial_cap);
	if (!buf->data) {
		buf->failed = true;
		return;
	}
	buf->data[0] = '\0';
	buf->cap = initial_cap;
}

void j2s_buf_init_fixed(j2s_buf_t *buf, char *storage, size_t cap)
{
	if (!buf)
		return;
	buf->data = storage;
	buf->len = 0;
	buf->cap = storage ? cap : 0u;
	buf->failed = (!storage || cap == 0u);
	buf->fixed = true;
	if (storage && cap > 0u)
		storage[0] = '\0';
}

void j2s_buf_reset(j2s_buf_t *buf)
{
	if (!buf)
		return;
	buf->len = 0;
	buf->failed = (buf->fixed && (!buf->data || buf->cap == 0u));
	if (buf->data && buf->cap > 0u)
		buf->data[0] = '\0';
}

void j2s_buf_free(j2s_buf_t *buf)
{
	if (!buf)
		return;
	if (!buf->fixed)
		free(buf->data);
	buf->data = NULL;
	buf->len = 0;
	buf->cap = 0;
	buf->failed = false;
	buf->fixed = false;
}

char *j2s_buf_steal(j2s_buf_t *buf, size_t *out_len)
{
	char *res;

	if (!buf || buf->failed || buf->fixed) {
		if (buf && !buf->fixed)
			j2s_buf_free(buf);
		if (out_len)
			*out_len = 0;
		return NULL;
	}
	if (!buf->data) {
		buf->data = (char *)malloc(1u);
		if (!buf->data) {
			if (out_len)
				*out_len = 0;
			return NULL;
		}
		buf->data[0] = '\0';
		buf->len = 0;
		buf->cap = 1u;
	}
	res = buf->data;
	if (out_len)
		*out_len = buf->len;
	buf->data = NULL;
	buf->len = 0;
	buf->cap = 0;
	buf->failed = false;
	buf->fixed = false;
	return res;
}

bool j2s_buf_reserve(j2s_buf_t *buf, size_t extra)
{
	size_t need, new_cap;
	char *new_data;

	if (!buf || buf->failed)
		return false;
	if (extra > SIZE_MAX - buf->len - 1u) {
		buf->failed = true;
		return false;
	}
	need = buf->len + extra + 1u;
	if (need <= buf->cap)
		return true;
	if (buf->fixed) {
		buf->failed = true;
		return false;
	}

	new_cap = buf->cap ? buf->cap : 256u;
	while (new_cap < need) {
		if (new_cap > SIZE_MAX / 2u) {
			new_cap = need;
			break;
		}
		new_cap *= 2u;
	}
	new_data = (char *)realloc(buf->data, new_cap);
	if (!new_data) {
		buf->failed = true;
		return false;
	}
	if (!buf->data)
		new_data[0] = '\0';
	buf->data = new_data;
	buf->cap = new_cap;
	return true;
}

bool j2s_buf_putc(j2s_buf_t *buf, char ch)
{
	if (!buf_ensure(buf, 1u))
		return false;
	buf->data[buf->len++] = ch;
	buf->data[buf->len] = '\0';
	return true;
}

bool j2s_buf_append(j2s_buf_t *buf, const char *s, size_t len)
{
	if (!len)
		return buf && !buf->failed;
	if (!buf_ensure(buf, len))
		return false;
	memcpy(buf->data + buf->len, s, len);
	buf->len += len;
	buf->data[buf->len] = '\0';
	return true;
}

bool j2s_buf_append_cstr(j2s_buf_t *buf, const char *s)
{
	return j2s_buf_append(buf, s, s ? strlen(s) : 0u);
}

bool j2s_buf_append_indent(j2s_buf_t *buf, uint32_t depth)
{
	if (!depth)
		return buf && !buf->failed;
	if (!buf_ensure(buf, depth))
		return false;
	memset(buf->data + buf->len, '\t', depth);
	buf->len += depth;
	buf->data[buf->len] = '\0';
	return true;
}

static inline uint64_t swar_needs_esc_raw(uint64_t w)
{
	const uint64_t lo = 0x0101010101010101ULL;
	uint64_t ctrl = (w - 0x2020202020202020ULL) & ~w;
	uint64_t q = w ^ 0x2222222222222222ULL;
	uint64_t bs = w ^ 0x5c5c5c5c5c5c5c5cULL;

	return ctrl | ((q - lo) & ~q) | ((bs - lo) & ~bs);
}

static inline size_t swar_scan_clean(const char *s, size_t start, size_t len)
{
	const uint64_t hi = 0x8080808080808080ULL;
	size_t i = start;

	while (len - i >= 32u) {
		uint64_t w0, w1, w2, w3;
		uint64_t hit;
		memcpy(&w0, s + i, 8u);
		memcpy(&w1, s + i + 8u, 8u);
		memcpy(&w2, s + i + 16u, 8u);
		memcpy(&w3, s + i + 24u, 8u);
		hit = swar_needs_esc_raw(w0) | swar_needs_esc_raw(w1) |
		      swar_needs_esc_raw(w2) | swar_needs_esc_raw(w3);
		if ((hit & hi) != 0u)
			break;
		i += 32u;
	}
	while (len - i >= 8u) {
		uint64_t w;
		memcpy(&w, s + i, 8u);
		if ((swar_needs_esc_raw(w) & hi) != 0u)
			break;
		i += 8u;
	}
	while (i < len && !j2s_needs_esc[(uint8_t)s[i]])
		i++;
	return i;
}

bool j2s_buf_raw_append_escaped(j2s_buf_t *buf, const char *s, size_t len)
{
	static const char hex[] = "0123456789abcdef";
	size_t i;
	size_t run_start;

	if (!buf || buf->failed)
		return false;
	if (!s) {
		s = "";
		len = 0u;
	}
	if (len >= SIZE_MAX - 1u) {
		buf->failed = true;
		return false;
	}
	if (!buf_ensure(buf, len + 2u))
		return false;

	buf->data[buf->len++] = '"';
	i = swar_scan_clean(s, 0u, len);
	if (i == len) {
		if (len) {
			memcpy(buf->data + buf->len, s, len);
			buf->len += len;
		}
		buf->data[buf->len++] = '"';
		return true;
	}

	if (i > 0u) {
		memcpy(buf->data + buf->len, s, i);
		buf->len += i;
	}
	run_start = i;

	while (i < len) {
		uint8_t c = (uint8_t)s[i];
		const char *esc;
		char uesc[6];
		size_t esc_len = 2u;

		if (c == '"') {
			esc = "\\\"";
		} else if (c == '\\') {
			esc = "\\\\";
		} else if (c == '\b') {
			esc = "\\b";
		} else if (c == '\f') {
			esc = "\\f";
		} else if (c == '\n') {
			esc = "\\n";
		} else if (c == '\r') {
			esc = "\\r";
		} else if (c == '\t') {
			esc = "\\t";
		} else {
			uesc[0] = '\\';
			uesc[1] = 'u';
			uesc[2] = '0';
			uesc[3] = '0';
			uesc[4] = hex[(c >> 4) & 0x0Fu];
			uesc[5] = hex[c & 0x0Fu];
			esc = uesc;
			esc_len = 6u;
		}

		if (i > run_start &&
		    !buf_raw_append(buf, s + run_start, i - run_start))
			return false;
		if (!buf_raw_append(buf, esc, esc_len))
			return false;
		run_start = i + 1u;
		i = swar_scan_clean(s, run_start, len);
	}

	if (len > run_start &&
	    !buf_raw_append(buf, s + run_start, len - run_start))
		return false;
	return buf_raw_putc(buf, '"');
}

bool j2s_buf_append_escaped(j2s_buf_t *buf, const char *s, size_t len)
{
	if (!j2s_buf_raw_append_escaped(buf, s ? s : "", len))
		return false;
	buf->data[buf->len] = '\0';
	return true;
}

bool j2s_buf_raw_append_u64(j2s_buf_t *buf, uint64_t val)
{
	char tmp[24];
	char *p;
	size_t n;

	if (val < 10u) {
		if (!buf_ensure(buf, 1u))
			return false;
		buf->data[buf->len++] = (char)('0' + val);
		return true;
	}
	if (!buf_ensure(buf, 20u))
		return false;
	p = fmt_u64_back(val, tmp + sizeof(tmp));
	n = (size_t)((tmp + sizeof(tmp)) - p);
	memcpy(buf->data + buf->len, p, n);
	buf->len += n;
	return true;
}

bool j2s_buf_append_u64(j2s_buf_t *buf, uint64_t val)
{
	if (!j2s_buf_raw_append_u64(buf, val))
		return false;
	buf->data[buf->len] = '\0';
	return true;
}

bool j2s_buf_raw_append_i64(j2s_buf_t *buf, int64_t val)
{
	char tmp[24];
	char *p;
	size_t n;
	uint64_t mag;

	if (val >= 0 && val < 10) {
		if (!buf_ensure(buf, 1u))
			return false;
		buf->data[buf->len++] = (char)('0' + val);
		return true;
	}
	if (!buf_ensure(buf, 21u))
		return false;
	if (val < 0) {
		mag = (uint64_t)(-(val + 1)) + 1u;
		p = fmt_u64_back(mag, tmp + sizeof(tmp));
		*--p = '-';
	} else {
		p = fmt_u64_back((uint64_t)val, tmp + sizeof(tmp));
	}
	n = (size_t)((tmp + sizeof(tmp)) - p);
	memcpy(buf->data + buf->len, p, n);
	buf->len += n;
	return true;
}

bool j2s_buf_append_i64(j2s_buf_t *buf, int64_t val)
{
	if (!j2s_buf_raw_append_i64(buf, val))
		return false;
	buf->data[buf->len] = '\0';
	return true;
}

/*
 * Clean-room Schubfach shortest exact round-trip binary-to-decimal formatter
 * for IEEE-754 binary32 and binary64.
 * Table stores g = ceil(10^(-k) * 2^(126 - floor_log2_pow10(-k))) in [2^126, 2^127)
 * for k in [-324, 292] (617 entries, covering all binary64 & binary32 exponents).
 */
typedef struct {
	uint64_t hi;
	uint64_t lo;
} j2s_u128_pair_t;

#define J2S_SF_K_MIN (-324)

static const j2s_u128_pair_t j2s_sf_pow10[617] = {
	{ 0x4f0cedc95a718dd4ULL, 0xb603d1613541a369ULL }, { 0x7e7b160ef71c1621ULL, 0x23394f01eecf6bdbULL },
	{ 0x652f44d8c5b011b4ULL, 0x1c2dd8ce58a5efe3ULL }, { 0x50f29d7a37c00e29ULL, 0xb024ad71e084bfe9ULL },
	{ 0x40c21794f96671baULL, 0xf3508ac1806a3321ULL }, { 0x679cf287f570b5f7ULL, 0xebb411359a438501ULL },
	{ 0x52e3f5399126f7f9ULL, 0x895cda9148360401ULL }, { 0x424ff76140ebf994ULL, 0x6de3e20dd35e699aULL },
	{ 0x6a198bcece465c20ULL, 0xafd303495230a8f6ULL }, { 0x54e13ca571d1e34dULL, 0x59759c3aa826ed92ULL },
	{ 0x43e763b78e4182a4ULL, 0x479149c886858adbULL }, { 0x6ca56c58e39c043aULL, 0x0c1ba940d73c115fULL },
	{ 0x56eabd13e9499cfbULL, 0x3ce2edcd78fcdab2ULL }, { 0x458897432107b0c8ULL, 0xfd8257d793fd7bc2ULL },
	{ 0x6f40f20501a5e7a7ULL, 0xfc03bfbf532f2c69ULL }, { 0x5900c19d9aeb1fb9ULL, 0x96696632a8f289eeULL },
	{ 0x4733ce17af227fc7ULL, 0xab8784f553f53b25ULL }, { 0x71ec7cf2b1d0cc72ULL, 0xac0c07eeecbb91d4ULL },
	{ 0x5b2397288e40a38eULL, 0xf0099ff256fc74aaULL }, { 0x48e945ba0b66e93fULL, 0x266e198eabfd2a21ULL },
	{ 0x74a86f90123e41feULL, 0xa3e35c1779951035ULL }, { 0x5d538c7341cb67feULL, 0xe982b012c7aa735eULL },
	{ 0x4aa93d29016f8665ULL, 0x879bc00f0621f5e5ULL }, { 0x77752ea8024c0a3cULL, 0x0c2c667e7036563bULL },
	{ 0x5f90f22001d66e96ULL, 0x70238531f35eab62ULL }, { 0x4c73f4e667debedeULL, 0xc01c6a8e5c4bbc4fULL },
	{ 0x7a532170a6313164ULL, 0x6693ddb093ac607eULL }, { 0x61dc1ac084f42783ULL, 0x854317c076238065ULL },
	{ 0x4e49af006a5cec69ULL, 0x3768dfcd2b4f99eaULL }, { 0x7d42b19a43c7e0a8ULL, 0x58a7cc7b787f5ca9ULL },
	{ 0x64355ae1cfd31a20ULL, 0x46eca395f9ff7d54ULL }, { 0x502aaf1b0ca8e1b3ULL, 0x6bf082de61993110ULL },
	{ 0x402225af3d53e7c2ULL, 0xbcc068b1e7adc0daULL }, { 0x669d0918621fd937ULL, 0x94670de972af9af6ULL },
	{ 0x52173a79e8197a92ULL, 0xdd1f3e545bbfaf2bULL }, { 0x41ac2ec7ece12edbULL, 0xe418fea9e2ffbf56ULL },
	{ 0x69137e0cae3517c6ULL, 0x39c1977637ff9889ULL }, { 0x540f980a24f74638ULL, 0x2e34792b5fffad3bULL },
	{ 0x433facd4ea5f6b60ULL, 0x24f6c755e666242fULL }, { 0x6b991487dd657899ULL, 0xd4be0bbca3d6a04bULL },
	{ 0x5614106cb11dfa14ULL, 0xaa31a2fd4fdee6a3ULL }, { 0x44dcd9f08db194ddULL, 0x54f482643fe5854fULL },
	{ 0x6e2e2980e2b5bafbULL, 0xbb20d0a0663c087eULL }, { 0x5824ee00b55e2f2fULL, 0xc8e70d4d1e966d32ULL },
	{ 0x4683f19a2ab1bf59ULL, 0x6d85a43db211f0f5ULL }, { 0x70d31c29dde93228ULL, 0xaf3c39fc501cb4baULL },
	{ 0x5a427cee4b20f4edULL, 0x58fcfb304016f6fcULL }, { 0x483530bea280c3f1ULL, 0x13fd95c033459263ULL },
	{ 0x73884dfdd0ce064eULL, 0x86628933853c1d6bULL }, { 0x5c6d0b3173d8050bULL, 0x9eb53a8f9dc9b122ULL },
	{ 0x49f0d5c129799da2ULL, 0xe55dc872e4a15a82ULL }, { 0x764e22cea8c295d1ULL, 0x6efc73eb076890d0ULL },
	{ 0x5ea4e8a553cede41ULL, 0x2596c3226c53a70dULL }, { 0x4bb72084430be500ULL, 0xeadf0281f042ec0aULL },
	{ 0x792500d39e796e67ULL, 0xde319d9cb39e4677ULL }, { 0x60ea670fb1fabeb9ULL, 0x7e8e17b08fb1d1f9ULL },
	{ 0x4d885272f4c89894ULL, 0x653e795a0c8e4194ULL }, { 0x7c0d50b7ee0dc0edULL, 0x6eca5bc3474a0286ULL },
	{ 0x633dda2cbe716724ULL, 0x58a1e3029f6e686bULL }, { 0x4f64ae8a31f45283ULL, 0x7a1b1c0219252056ULL },
	{ 0x7f077da9e986ea6bULL, 0xf691c669c1d50089ULL }, { 0x659f97bb2138bb89ULL, 0x920e38549b10cd3aULL },
	{ 0x514c796280fa2fa1ULL, 0x41a4f9dd48da3dc8ULL }, { 0x4109fab533fb594dULL, 0xce1d94b10714fe3aULL },
	{ 0x680ff788532bc216ULL, 0x1695bab4d82196c3ULL }, { 0x533ff939dc2301abULL, 0x4544955d79b4789cULL },
	{ 0x4299942e49b59aefULL, 0x6a9d444ac7c393b0ULL }, { 0x6a8f537d42bc2b18ULL, 0xaa953a113f9f52b3ULL },
	{ 0x553f75fdcefcef46ULL, 0xeeddc80dcc7f755cULL }, { 0x4432c4cb0bfd8c38ULL, 0xbf17d33e3d32c44aULL },
	{ 0x6d1e07ab466279f4ULL, 0x64f2eb96c8513a10ULL }, { 0x574b3955d1e86190ULL, 0x50c2561239da94d9ULL },
	{ 0x45d5c777db204e0dULL, 0x0d6844db617baa48ULL }, { 0x6fbc72595e9a167bULL, 0x48a6d4923592aa0cULL },
	{ 0x59638eade54811fcULL, 0x3a1f1074f7a8880aULL }, { 0x4782d88b1dd34196ULL, 0x94e5a6c3f953a008ULL },
	{ 0x726af411c952028aULL, 0x87d5d79ff55299a6ULL }, { 0x5b88c3416ddb353bULL, 0x9fde4619910ee151ULL },
	{ 0x493a35cdf17c2a96ULL, 0x197e9e7ada724ddbULL }, { 0x7529efafe8c6aa89ULL, 0xc26430c490b6e2f7ULL },
	{ 0x5dbb262653d22207ULL, 0xceb68d6a0d5f1bf9ULL }, { 0x4afc1e850fdb4e6cULL, 0xa55ed7880ab27cc8ULL },
	{ 0x77f9ca6e7fc54a47ULL, 0x6efe25a67783fad9ULL }, { 0x5ffb085866376e9fULL, 0x8bfe84852c69957aULL },
	{ 0x4cc8d379eb5f8bb2ULL, 0xd66536d0f0547795ULL }, { 0x7adaebf64565ac51ULL, 0x570857b4b3ba58eeULL },
	{ 0x6248bcc5045156a7ULL, 0x78d3795d5c9513f2ULL }, { 0x4ea0970403744552ULL, 0xc70f944ab0774328ULL },
	{ 0x7dcdbe6cd253a21eULL, 0x0b4c207780bed1d9ULL }, { 0x64a498570ea94e7eULL, 0x6f7019f933cbdb14ULL },
	{ 0x5083ad1272210b98ULL, 0x59267b2dc3097c10ULL }, { 0x40695741f4e73c79ULL, 0xe0eb95be35a1300dULL },
	{ 0x670ef2032171fa5cULL, 0x9b12893055ceb348ULL }, { 0x52725b35b45b2eb0ULL, 0x7c0ed426ab0bc2a0ULL },
	{ 0x41f515c49048f226ULL, 0xc9a5768555a3021aULL }, { 0x698822d41a0e503eULL, 0x0f6f24088904d029ULL },
	{ 0x546ce8a9ae71d9cbULL, 0x3f8c1cd3a0d0a687ULL }, { 0x438a53baf1f4ae3cULL, 0x32d67d761a408539ULL },
	{ 0x6c1085f7e9877d2dULL, 0x1e23fbf02a00d528ULL }, { 0x56739e5fee05fdbdULL, 0xb1b663268800aa86ULL },
	{ 0x45294b7ff19e6497ULL, 0xc15eb5b86ccd5538ULL }, { 0x6ea878ccb5ca3a8cULL, 0x68978927147bbb8dULL },
	{ 0x5886c70a2b082ed6ULL, 0xba12d41f43962fa4ULL }, { 0x46d238d4ef39bf12ULL, 0x2e75767f6944f2eaULL },
	{ 0x71505aee4b8f981dULL, 0x172257324207eb0fULL }, { 0x5aa6af25093face4ULL, 0x1281df5b680655a6ULL },
	{ 0x488558ea6dcc8a50ULL, 0x0ece4c4920051152ULL }, { 0x74088e43e2e0dd4cULL, 0xe47d46db666e821cULL },
	{ 0x5cd3a5031be71770ULL, 0xb6ca9f15eb8b9b4aULL }, { 0x4a42ea68e31f45f3ULL, 0xc56ee5ab22d615d5ULL },
	{ 0x76d1770e38320986ULL, 0x08b16f7837bcefbaULL }, { 0x5f0df8d82cf4d46bULL, 0x3a278c602c97262fULL },
	{ 0x4c0b2d79bd90a9efULL, 0x61b93d19bd45b826ULL }, { 0x79ab7bf5fc1aa97fULL, 0x02c1fb5c620926a2ULL },
	{ 0x6155fcc4c9aeedffULL, 0x3567fc49e807521bULL }, { 0x4dde63d0a158be65ULL, 0xc453303b2005db49ULL },
	{ 0x7c97061a9bc130a2ULL, 0xd3b84d2b666fc542ULL }, { 0x63ac04e2163426e8ULL, 0xa9603dbc51f30435ULL },
	{ 0x4fbcd0b4de901f20ULL, 0x8780316374c269c4ULL }, { 0x7f9481216419cb67ULL, 0x3f338238bad0a939ULL },
	{ 0x6610674de9ae3c52ULL, 0x98f601c6fbda20fbULL }, { 0x51a6b90b21583042ULL, 0x13f8016bfcae80c9ULL },
	{ 0x41522da2811359ceULL, 0x76600123308b9a3aULL }, { 0x68837c3734ebc2e3ULL, 0xf0999b6b80df5d2aULL },
	{ 0x539c635f5d8968b6ULL, 0x5a147c5600b2b0eeULL }, { 0x42e382b2b13aba2bULL, 0x7b4396ab33c22725ULL },
	{ 0x6b059deab52ac378ULL, 0xc538f111ec69d83bULL }, { 0x559e17eef755692dULL, 0x6a93f40e56bb1362ULL },
	{ 0x447e798bf91120f1ULL, 0x220ff671defc0f82ULL }, { 0x6d9728dff4e834b5ULL, 0x034cbd82fe6018d0ULL },
	{ 0x57ac20b32a535d5dULL, 0x9c3d6468cb8013daULL }, { 0x46234d5c21dc4ab1ULL, 0x49cab6ba3c667648ULL },
	{ 0x70387bc69c93aab5ULL, 0x42ddf129fa3d8a0cULL }, { 0x59c6c96bb076222aULL, 0x9be4c0ee61cad4d7ULL },
	{ 0x47d23abc8d2b4e88ULL, 0x7cb700beb4a243dfULL }, { 0x72e9f79415121740ULL, 0xc78b34645436d2feULL },
	{ 0x5bee5fa9aa74df67ULL, 0x0608f6b6a9c57598ULL }, { 0x498b7fbaeec3e5ecULL, 0x04d3f892216ac47aULL },
	{ 0x75abff917e063cacULL, 0xd4865a8368aad3f6ULL }, { 0x5e2332dacb38308aULL, 0x439eaecf86ef0ff8ULL },
	{ 0x4b4f5be23c2cf3a1ULL, 0xcfb22572d258d993ULL }, { 0x787ef969f9e185cfULL, 0xb2b6a251508e28ebULL },
	{ 0x60659454c7e79e3fULL, 0xc22bb50dda0b53efULL }, { 0x4d1e1043d31fb1ccULL, 0x9b562a717b3c4326ULL },
	{ 0x7b634d3951cc4fadULL, 0xc556aa4f2b939ea3ULL }, { 0x62b5d7610e3d0c8bULL, 0x0445550c22dc7ee9ULL },
	{ 0x4ef7df80d830d6d5ULL, 0x9d044409b57d3254ULL }, { 0x7e59659af38157bcULL, 0x2e6d39a92261ea20ULL },
	{ 0x65145148c2cddfc9ULL, 0xbebdc7ba81e7ee80ULL }, { 0x50dd0dd3cf0b196eULL, 0x32316c9534b98b9aULL },
	{ 0x40b0d7dca5a27abeULL, 0x8e8df0775d613c7bULL }, { 0x678159610903f797ULL, 0x4a7cb3f22f01fa5eULL },
	{ 0x52cde11a6d9cc612ULL, 0xa1fd5cc1bf34c84bULL }, { 0x423e4daebe1704dbULL, 0xb4cab09aff5d6d09ULL },
	{ 0x69fd4917968b3af9ULL, 0x21444dc4cbc8ae75ULL }, { 0x54caa0dfaba29594ULL, 0x1a9d0b03d63a252aULL },
	{ 0x43d54d7fbc821143ULL, 0x487da269782e8422ULL }, { 0x6c887bff94034ed2ULL, 0x0d95d0a8c04a6d03ULL },
	{ 0x56d396661002a574ULL, 0xd7ab0d53cd085736ULL }, { 0x457611eb40021df7ULL, 0x12ef3ddca406ac2bULL },
	{ 0x6f234fdeccd02ff1ULL, 0xb7e52fc76cd779deULL }, { 0x58e90cb23d73598eULL, 0x2cb7596c5712c7e5ULL },
	{ 0x4720d6f4fdf5e13eULL, 0x8a2c4789df423984ULL }, { 0x71ce24bb2fefcecaULL, 0x76ad3f42fed05c06ULL },
	{ 0x5b0b5095bff30bd5ULL, 0x2bbdcc3598a6b005ULL }, { 0x48d5da11665c0977ULL, 0x5631702ae085599eULL },
	{ 0x74895ce8a3c6758bULL, 0xbd1be6ab00d55c2fULL }, { 0x5d3ab0ba1c9ec46fULL, 0xca7cb888cd777cf3ULL },
	{ 0x4a955a2e7d4bd059ULL, 0x6eca2d3a3df930c2ULL }, { 0x77555d172edfb3c2ULL, 0x4add1529fcc1e79dULL },
	{ 0x5f777dac257fc301ULL, 0xd57daa87fd67ec7eULL }, { 0x4c5f97bceacc9c01ULL, 0x7797bb9ffdecbd31ULL },
	{ 0x7a328c6177adc668ULL, 0xbf592c332fe12eb5ULL }, { 0x61c209e792f16b86ULL, 0xff7a89c28cb4255eULL },
	{ 0x4e34d4b9425abc6bULL, 0xff953b020a29b77eULL }, { 0x7d21545b9d5dfa46ULL, 0x65bb919cdd0f8bfdULL },
	{ 0x641aa9e2e44b2e9eULL, 0xb7c9414a4a72d664ULL }, { 0x501554b5836f587eULL, 0xf96dcdd5085bdeb7ULL },
	{ 0x4011109135f2ad32ULL, 0x6124a4aa6d164bc5ULL }, { 0x6681b41b89844850ULL, 0x9b6dd443e1bd4608ULL },
	{ 0x52015ce2d469d373ULL, 0xaf8b10364e3104d4ULL }, { 0x419ab0b576bb0f8fULL, 0xbfa2735ea4f403ddULL },
	{ 0x68f781225791b27fULL, 0x9903ebcaa1866c94ULL }, { 0x53f9341b79415b99ULL, 0x4736563bb46b8a10ULL },
	{ 0x432dc3492dcde2e1ULL, 0x05c511c95d22d4daULL }, { 0x6b7c6ba849496b01ULL, 0xa2d4e9422e9e215cULL },
	{ 0x55fd22ed076def34ULL, 0x8243edce8bb1b44aULL }, { 0x44ca82573924bf5dULL, 0x350324a53c8e29d5ULL },
	{ 0x6e10d08b8ea1322eULL, 0xbb383aa1fa7d0fbaULL }, { 0x580d73a2d880f4f2ULL, 0x2f602ee7fb973fc8ULL },
	{ 0x4671294f139a5d8eULL, 0x8c4cf2532fac3307ULL }, { 0x70b50ee4ec2a2f4aULL, 0x7a14b6eb7f79eb3eULL },
	{ 0x5a2a7250bcee8c3bULL, 0x94dd5f22cc6188feULL }, { 0x4821f50d63f209c9ULL, 0x43e44c1bd6b46d98ULL },
	{ 0x736988156cb6760eULL, 0xd306e02c8aba48f3ULL }, { 0x5c546cddf091f80bULL, 0xdc058023a22ea0c3ULL },
	{ 0x49dd23e4c074c66fULL, 0xe33799b61b58809cULL }, { 0x762e9fd467213d7fULL, 0xd1f28f89c55a6760ULL },
	{ 0x5e8bb3105280fdffULL, 0xdb2872d49de1ec4dULL }, { 0x4ba2f5a6a8673199ULL, 0x7c205bdd4b1b2371ULL },
	{ 0x7904bc3dda3eb5c2ULL, 0x6033c62ede91d24eULL }, { 0x60d09697e1cbc49bULL, 0x80296b58b20e41d8ULL },
	{ 0x4d73abacb4a303afULL, 0x99babc46f4d834adULL }, { 0x7bec45e12104d2b2ULL, 0x8f912d3e548d2114ULL },
	{ 0x63236b1a80d0a88eULL, 0xd940f0feaa0a80ddULL }, { 0x4f4f88e200a6ed3fULL, 0x1433f3feee6ecd7eULL },
	{ 0x7ee5a7d0010b1531ULL, 0xb9ecb997e3e47bfcULL }, { 0x6584864000d5aa8eULL, 0x2e56fadfe9839663ULL },
	{ 0x5136d1cccd77bba4ULL, 0xf1df2f19879c784fULL }, { 0x40f8a7d70ac62fb7ULL, 0x27e5bf479fb06040ULL },
	{ 0x67f43fbe77a37f8bULL, 0x7309320c32b3cd32ULL }, { 0x5329cc985fb5ffa2ULL, 0xc26dc1a35bc30a8fULL },
	{ 0x4287d6e04c91994fULL, 0x01f167b5e3026ed9ULL }, { 0x6a72f166e0e8f54bULL, 0x364f0c563803e48eULL },
	{ 0x5528c11f1a53f76fULL, 0x5ea5a3782ccfea0bULL }, { 0x44209a7f48432c59ULL, 0x188482c68a3fee6fULL },
	{ 0x6d00f7320d3846f4ULL, 0xf40737a410664a4bULL }, { 0x5733f8f4d76038c3ULL, 0xf66c2c834051d509ULL },
	{ 0x45c32d90ac4cfa36ULL, 0x5ebcf0690041773bULL }, { 0x6f9eaf4de07b29f0ULL, 0x9794b3db339bf1f7ULL },
	{ 0x594bbf71806287f3ULL, 0xac76f648f6165b2cULL }, { 0x476fcc5acd1b9ff6ULL, 0x23925ea0c4deaf57ULL },
	{ 0x724c7a2ae1c5ccbdULL, 0x05b6fdce07cab224ULL }, { 0x5b7061bbe7d17097ULL, 0x37c597d8063bc1b7ULL },
	{ 0x4926b496530df3acULL, 0x2c9e1313382fce2cULL }, { 0x750aba8a1e7cb913ULL, 0x7a9684eb8d1949dfULL },
	{ 0x5da22ed4e530940fULL, 0x95453722d7476e4cULL }, { 0x4ae825771dc07672ULL, 0xddd0f8e8ac39250aULL },
	{ 0x77d9d58b62cd8a51ULL, 0x62e7f4a779f50810ULL }, { 0x5fe177a2b5713b74ULL, 0x4f1ff6ec6190d340ULL },
	{ 0x4cb45fb55df42f90ULL, 0x3f4cc589e7a70f66ULL }, { 0x7aba32bbc986b280ULL, 0x6547a2763f71b23dULL },
	{ 0x622e8efca1388ecdULL, 0x1dd2e85e9927c1cbULL }, { 0x4e8ba596e760723dULL, 0xb17586b2141fce3cULL },
	{ 0x7dac3c24a5671d2fULL, 0x8255a4502032e392ULL }, { 0x6489c9b6eab8e426ULL, 0x01de1d0ce68f1c75ULL },
	{ 0x506e3af8bbc71cebULL, 0x34b1b0d71ed8e391ULL }, { 0x40582f2d6305b0bcULL, 0x2a27c0ac18ad82dbULL },
	{ 0x66f37eaf04d5e793ULL, 0x76a601135aaf37c4ULL }, { 0x525c6558d0ab1fa9ULL, 0x2bb800dc488c2c9dULL },
	{ 0x41e384470d55b2edULL, 0xbc9333e36d3cf07eULL }, { 0x696c06d81555eb15ULL, 0xfa851fd2486180c9ULL },
	{ 0x54566be0111188deULL, 0x6204197506b46707ULL }, { 0x4378564cda746d7eULL, 0xb4d0145d9ef6b8d2ULL },
	{ 0x6bf3bd47c3ed7bfdULL, 0xee19ba2f64bdf484ULL }, { 0x565c976c9cbdfccbULL, 0x24e161bf83cb2a03ULL },
	{ 0x4516df8a16fe63d5ULL, 0xb71ab499363c219cULL }, { 0x6e8aff4357fd6c89ULL, 0x24f7875b89f9cf60ULL },
	{ 0x586f329c466456d4ULL, 0x1d92d2afa194a5e6ULL }, { 0x46bf5bb038504576ULL, 0x7e0f0ef2e7aa1e52ULL },
	{ 0x71322c4d26e6d58aULL, 0x634b4b1e3f7696e9ULL }, { 0x5a8e89d75252446eULL, 0xb5d5d5b1cc5edf21ULL },
	{ 0x487207df750e9d25ULL, 0x5e44aaf4a37f18e7ULL }, { 0x73e9a63254e42ea2ULL, 0x306dde5438cb5b0cULL },
	{ 0x5cbaeb5b771cf21bULL, 0x59f17ea9c70915a3ULL }, { 0x4a2f22af927d8e7cULL, 0x47f465549f3a77b6ULL },
	{ 0x76b1d118ea627d93ULL, 0xa653d55431f725efULL }, { 0x5ef4a74721e86476ULL, 0x1ea977768e5f518cULL },
	{ 0x4bf6ec38e7ed1d2bULL, 0x4bbac5f871e5dad7ULL }, { 0x798b138e3fe1c845ULL, 0x45f7a3271ca2f7beULL },
	{ 0x613c0fa4ffe7d36aULL, 0x9e5fb5b8e3b592feULL }, { 0x4dc9a61d998642bbULL, 0xb1e62afa4fc47598ULL },
	{ 0x7c75d695c2706ac5ULL, 0xe97044c3b2d3ef5aULL }, { 0x63917877cec0556bULL, 0x21269d695bdcbf7bULL },
	{ 0x4fa793930bcd1122ULL, 0x80ebb121164a32c9ULL }, { 0x7f7285b812e1b504ULL, 0x01791b6823a9eadbULL },
	{ 0x65f537c675815d9cULL, 0xcdfa7c534fbb2249ULL }, { 0x5190f96b91344ae3ULL, 0xd7fb96a90c95b507ULL },
	{ 0x4140c78940f6a24fULL, 0xdffc78873d4490d3ULL }, { 0x6867a5a867f103b2ULL, 0xfffa5a71fba0e7b7ULL },
	{ 0x53861e2053273628ULL, 0xccc8485b2fb3ec92ULL }, { 0x42d1b1b375b8f820ULL, 0xa3d36d15bfc323a8ULL },
	{ 0x6ae91c5255f4c034ULL, 0x39524822cc6b6c40ULL }, { 0x558749db77f70029ULL, 0xc77506823d22bd00ULL },
	{ 0x446c3b15f9926687ULL, 0xd2c40534fdb56400ULL }, { 0x6d79f82328ea3da6ULL, 0x1e066ebb2f88a000ULL },
	{ 0x5794c6828721caebULL, 0x4b385895bfa08000ULL }, { 0x46109eced2816f22ULL, 0xa2937a11661a0000ULL },
	{ 0x701a97b150cf1837ULL, 0x6a85901bd6900000ULL }, { 0x59aedfc10d7279c5ULL, 0xeed1401645400000ULL },
	{ 0x47bf19673df52e37ULL, 0xf2410011d1000000ULL }, { 0x72cb5bd86321e38cULL, 0xb6ce6682e8000000ULL },
	{ 0x5bd5e313828182d6ULL, 0xf8a51ecf20000000ULL }, { 0x4977e8dc68679bdfULL, 0x2d50e57280000000ULL },
	{ 0x758ca7c70d7292feULL, 0xaee7d58400000000ULL }, { 0x5e0a1fd271287598ULL, 0x8becaad000000000ULL },
	{ 0x4b3b4ca85a86c47aULL, 0x098a224000000000ULL }, { 0x785ee10d5da46d90ULL, 0x0f436a0000000000ULL },
	{ 0x604be73de4838ad9ULL, 0xa5cf880000000000ULL }, { 0x4d0985cb1d3608aeULL, 0x1e3fa00000000000ULL },
	{ 0x7b426fab61f00de3ULL, 0x6399000000000000ULL }, { 0x629b8c891b267182ULL, 0xb614000000000000ULL },
	{ 0x4ee2d6d415b85aceULL, 0xf810000000000000ULL }, { 0x7e37be2022c0914bULL, 0x2680000000000000ULL },
	{ 0x64f964e68233a76fULL, 0x5200000000000000ULL }, { 0x50c783eb9b5c85f2ULL, 0xa800000000000000ULL },
	{ 0x409f9cbc7c4a04c2ULL, 0x2000000000000000ULL }, { 0x6765c793fa10079dULL, 0x0000000000000000ULL },
	{ 0x52b7d2dcc80cd2e4ULL, 0x0000000000000000ULL }, { 0x422ca8b0a00a4250ULL, 0x0000000000000000ULL },
	{ 0x69e10de76676d080ULL, 0x0000000000000000ULL }, { 0x54b40b1f852bda00ULL, 0x0000000000000000ULL },
	{ 0x43c33c1937564800ULL, 0x0000000000000000ULL }, { 0x6c6b935b8bbd4000ULL, 0x0000000000000000ULL },
	{ 0x56bc75e2d6310000ULL, 0x0000000000000000ULL }, { 0x4563918244f40000ULL, 0x0000000000000000ULL },
	{ 0x6f05b59d3b200000ULL, 0x0000000000000000ULL }, { 0x58d15e1762800000ULL, 0x0000000000000000ULL },
	{ 0x470de4df82000000ULL, 0x0000000000000000ULL }, { 0x71afd498d0000000ULL, 0x0000000000000000ULL },
	{ 0x5af3107a40000000ULL, 0x0000000000000000ULL }, { 0x48c2739500000000ULL, 0x0000000000000000ULL },
	{ 0x746a528800000000ULL, 0x0000000000000000ULL }, { 0x5d21dba000000000ULL, 0x0000000000000000ULL },
	{ 0x4a817c8000000000ULL, 0x0000000000000000ULL }, { 0x7735940000000000ULL, 0x0000000000000000ULL },
	{ 0x5f5e100000000000ULL, 0x0000000000000000ULL }, { 0x4c4b400000000000ULL, 0x0000000000000000ULL },
	{ 0x7a12000000000000ULL, 0x0000000000000000ULL }, { 0x61a8000000000000ULL, 0x0000000000000000ULL },
	{ 0x4e20000000000000ULL, 0x0000000000000000ULL }, { 0x7d00000000000000ULL, 0x0000000000000000ULL },
	{ 0x6400000000000000ULL, 0x0000000000000000ULL }, { 0x5000000000000000ULL, 0x0000000000000000ULL },
	{ 0x4000000000000000ULL, 0x0000000000000000ULL }, { 0x6666666666666666ULL, 0x6666666666666667ULL },
	{ 0x51eb851eb851eb85ULL, 0x1eb851eb851eb852ULL }, { 0x4189374bc6a7ef9dULL, 0xb22d0e5604189375ULL },
	{ 0x68db8bac710cb295ULL, 0xe9e1b089a0275255ULL }, { 0x53e2d6238da3c211ULL, 0x87e7c06e19b90eaaULL },
	{ 0x431bde82d7b634daULL, 0xd31fcd24e160d888ULL }, { 0x6b5fca6af2bd215eULL, 0x1e99483b02348da7ULL },
	{ 0x55e63b88c230e77eULL, 0x7ee106959b5d3e1fULL }, { 0x44b82fa09b5a52cbULL, 0x98b405447c4a9819ULL },
	{ 0x6df37f675ef6eadfULL, 0x5ab9a2072d44268eULL }, { 0x57f5ff85e592557fULL, 0x7bc7b4d28a9ceba5ULL },
	{ 0x465e6604b7a84465ULL, 0xfc9fc3dba21722eaULL }, { 0x709709a125da0709ULL, 0x9432d2f9035837ddULL },
	{ 0x5a126e1a84ae6c07ULL, 0xa9c24260cf79c64bULL }, { 0x480ebe7b9d58566cULL, 0x87ce9b80a5fb0509ULL },
	{ 0x734aca5f6226f0adULL, 0xa6175f343cc4d4daULL }, { 0x5c3bd5191b525a24ULL, 0x84df7f5cfd6a43e2ULL },
	{ 0x49c97747490eae83ULL, 0x9d7f99173121cfe8ULL }, { 0x760f253edb4ab0d2ULL, 0x9598f4f1e8361973ULL },
	{ 0x5e72843249088d75ULL, 0x447a5d8e535e7ac3ULL }, { 0x4b8ed0283a6d3df7ULL, 0x69fb7e0b75e52f02ULL },
	{ 0x78e480405d7b9658ULL, 0xa9926345896eb19dULL }, { 0x60b6cd004ac94513ULL, 0xbadb829e078bc14aULL },
	{ 0x4d5f0a66a23a9da9ULL, 0x6249354b393c9aa2ULL }, { 0x7bcb43d769f762a8ULL, 0x9d41eedec1fa9103ULL },
	{ 0x63090312bb2c4eedULL, 0x4a9b257f019540cfULL }, { 0x4f3a68dbc8f03f24ULL, 0x3baf513267aa9a3fULL },
	{ 0x7ec3daf941806506ULL, 0xc5e54eb70c4429ffULL }, { 0x65697bfa9acd1d9fULL, 0x04b7722c09d02199ULL },
	{ 0x51212ffbaf0a7e18ULL, 0xd092c1bcd4a68147ULL }, { 0x40e7599625a1fe7aULL, 0x407567ca43b8676cULL },
	{ 0x67d88f56a29cca5dULL, 0x33ef0c76d2c0a57aULL }, { 0x5313a5dee87d6eb0ULL, 0xf658d6c57566eac8ULL },
	{ 0x42761e4bed31255aULL, 0x5ead789df78588a0ULL }, { 0x6a5696dfe1e83bc3ULL, 0xcaaf276325a27433ULL },
	{ 0x5512124cb4b9c969ULL, 0x6ef285e8eae85cf5ULL }, { 0x440e750a2a2e3abaULL, 0xbf286b20bbed172bULL },
	{ 0x6ce3ee76a9e3912aULL, 0xcb73de9ac6482511ULL }, { 0x571cbec554b60dbbULL, 0xd5f64baf0506840eULL },
	{ 0x45b0989ddd5e7163ULL, 0x1191d6259d9ed00bULL }, { 0x6f80f42fc8971bd1ULL, 0xb5b6236f6297b345ULL },
	{ 0x5933f68ca078e30eULL, 0x2af81c591bac8f6aULL }, { 0x475cc53d4d2d8271ULL, 0xbbf9b0474956d922ULL },
	{ 0x722e086215159d82ULL, 0xc65c4d3edbbe2836ULL }, { 0x5b5806b4ddaae468ULL, 0x9eb03dcbe2fe8692ULL },
	{ 0x49133890b1558386ULL, 0xe559cb0982653875ULL }, { 0x74eb8db44eef38d7ULL, 0xd55c780f37085a54ULL },
	{ 0x5d893e29d8bf60acULL, 0xaab0600c2c06aeaaULL }, { 0x4ad431bb13cc4d56ULL, 0xeef38009bcd22555ULL },
	{ 0x77b9e92b52e07bbeULL, 0x4b1f3342c7b6a221ULL }, { 0x5fc7edbc424d2fcbULL, 0x6f4c2902395ee81aULL },
	{ 0x4c9ff163683dbfd5ULL, 0xf2a35401c77f2015ULL }, { 0x7a998238a6c932efULL, 0xea9eeccfa5983355ULL },
	{ 0x6214682d523a8f26ULL, 0x554bf0a61e135c44ULL }, { 0x4e76b9bddb620c1eULL, 0xaaa326eb4b42b036ULL },
	{ 0x7d8ac2c95f034697ULL, 0x776b7178786ab38aULL }, { 0x646f023ab2690545ULL, 0xf922c12d2d22293bULL },
	{ 0x5058ce955b87376bULL, 0x2db56757574e8763ULL }, { 0x40470baaaf9f5f88ULL, 0xf15dec45df7205e9ULL },
	{ 0x66d812aab29898dbULL, 0x1bc97a0965833ca7ULL }, { 0x524675555bad4715ULL, 0xafd461a11e0296ecULL },
	{ 0x41d1f7777c8a9f44ULL, 0x8ca9e7b418021257ULL }, { 0x694ff258c7443207ULL, 0x47763f868cd01d57ULL },
	{ 0x543ff513d29cf4d2ULL, 0x9f91cc6ba3d9b113ULL }, { 0x43665da9754a5d75ULL, 0x4c74a3894fe15a75ULL },
	{ 0x6bd6fc425543c8bbULL, 0xad876c0ee6355d88ULL }, { 0x5645969b77696d62ULL, 0xf139233f1e9117a0ULL },
	{ 0x4504787c5f878ab5ULL, 0x8dc74f65b20dac80ULL }, { 0x6e6d8d93cc0c1122ULL, 0x7c7218a2b67c4733ULL },
	{ 0x5857a4763cd6741bULL, 0x96c1ad4ef8636c29ULL }, { 0x46ac8391ca4529afULL, 0xabce243f2d1c5688ULL },
	{ 0x711405b6106ea919ULL, 0x12e36d31e1c6f0d9ULL }, { 0x5a766af80d255414ULL, 0x0f1c575b1b058d7aULL },
	{ 0x485ebbf9a41ddcdcULL, 0xd8e37915af37a462ULL }, { 0x73cac65c39c96161ULL, 0x5b058e8918590703ULL },
	{ 0x5ca23849c7d44de7ULL, 0x7c04720746ad9f35ULL }, { 0x4a1b603b06437185ULL, 0xfcd05b390557b291ULL },
	{ 0x76923391a39f1c09ULL, 0x948091f4d5591db5ULL }, { 0x5edb5c7482e5b007ULL, 0xaa0074c3dde0e491ULL },
	{ 0x4be2b05d35848cd2ULL, 0xee66c3cfe4b3ea0eULL }, { 0x796ab3c855a0e151ULL, 0x7d71394ca11fdce2ULL },
	{ 0x6122296d114d810dULL, 0xfdf42dd6e74cb0b5ULL }, { 0x4db4edf0daa4673eULL, 0x64c357df1f708d5eULL },
	{ 0x7c54afe7c43a3ecaULL, 0x3ad22631cbe74896ULL }, { 0x6376f31fd02e98a1ULL, 0xc8a81e8e3cb906deULL },
	{ 0x4f925c1973587a1bULL, 0x06ece53e96fa6be5ULL }, { 0x7f50935bebc0c35eULL, 0x717b086424c3dfd5ULL },
	{ 0x65da0f7cbc9a35e5ULL, 0x2795a0501d697fddULL }, { 0x517b3f96fd482b1dULL, 0xb94480401787997eULL },
	{ 0x412f66126439bc17ULL, 0xc76a003346061465ULL }, { 0x684bd683d38f9359ULL, 0x3f10005209a353d4ULL },
	{ 0x536fdecfdc72dc47ULL, 0x65a666a807b5dcaaULL }, { 0x42bfe57316c249d2ULL, 0xb7b85220062b16eeULL },
	{ 0x6acca251be03a951ULL, 0x25f3b699a37824b0ULL }, { 0x557081dafe695440ULL, 0xeb295ee14f93508dULL },
	{ 0x445a017bfebaa9cdULL, 0x88ede5810c75da0bULL }, { 0x6d5ccf2ccac442e2ULL, 0x74afd59b4722f677ULL },
	{ 0x577d728a3bd03581ULL, 0xf6f3114905b591f9ULL }, { 0x45fdf53b630cf79bULL, 0x2bf5a76d9e2adb2eULL },
	{ 0x6ffcbb923814bf5eULL, 0xacbc3f15c9de2b7cULL }, { 0x5996fc74f9aa32b2ULL, 0x23c9cc116e4b55fdULL },
	{ 0x47abfd2a6154f55bULL, 0x4fd4a34125091197ULL }, { 0x72acc843ceee555eULL, 0xe6210535080e828bULL },
	{ 0x5bbd6d030bf1dde5ULL, 0x84e7375da00b9ba3ULL }, { 0x49645735a327e4b7ULL, 0x9d85c5e48009494fULL },
	{ 0x756d5855d1d96df2ULL, 0x95a2d63a66754218ULL }, { 0x5df11377db1457f5ULL, 0x448244fb852a9b46ULL },
	{ 0x4b2742c648dd132aULL, 0x9d3503fc6a887c38ULL }, { 0x783ed13d4161b844ULL, 0x2ebb3993dda72d27ULL },
	{ 0x603240fdcde7c69cULL, 0xf22f614317b8f0ecULL }, { 0x4cf500cb0b1fd217ULL, 0x2825e768dfc72723ULL },
	{ 0x7b219ade7832e9beULL, 0xa6a30bdaffa50b6bULL }, { 0x628148b1f9c25498ULL, 0x854f3caf32ea6f89ULL },
	{ 0x4ecdd3c1949b76e0ULL, 0x6aa5ca25c2552607ULL }, { 0x7e161f9c20f8be33ULL, 0xddd6103c6a21d672ULL },
	{ 0x64de7fb01a609829ULL, 0x7e44d9c9ee81785bULL }, { 0x50b1ffc0151a1354ULL, 0x6503e16e5867937cULL },
	{ 0x408e66334414dc43ULL, 0x84031abead1fa930ULL }, { 0x674a3d1ed354939fULL, 0x399e913114ff751aULL },
	{ 0x52a1ca7f0f76dc7fULL, 0x614ba75a7732c415ULL }, { 0x421b0865a5f8b065ULL, 0xe76fb9152c289cdeULL },
	{ 0x69c4da3c3cc11a3cULL, 0xa57f8e8846a76162ULL }, { 0x549d7b6363cdae96ULL, 0xeacc72069eec4de8ULL },
	{ 0x43b12f82b63e2545ULL, 0x88a38e6bb256a4baULL }, { 0x6c4eb26abd303ba2ULL, 0x7438e3df83bdd45cULL },
	{ 0x56a55b889759c94eULL, 0xc360b64c6964a9e4ULL }, { 0x45511606df7b0772ULL, 0x35e6f83d211d54b6ULL },
	{ 0x6ee8233e325e7250ULL, 0x563e59fb682eedf0ULL }, { 0x58b9b5cb5b7ec1d9ULL, 0xde9847fc5358be5aULL },
	{ 0x46faf7d5e2cbce47ULL, 0xe5469ffd0f7a31e1ULL }, { 0x71918c896adfb073ULL, 0x0870fffb4bf6b635ULL },
	{ 0x5adad6d4557fc05cULL, 0x06c0ccc909922b5eULL }, { 0x48af1243779966b0ULL, 0x05670a3a6e0e8918ULL },
	{ 0x744b506bf28f0ab3ULL, 0x3bd8105d7ce40e8cULL }, { 0x5d090d2328726ef5ULL, 0xc979a6b130b6720aULL },
	{ 0x4a6da41c205b8bf7ULL, 0xd46152275a2b8e6fULL }, { 0x7715d36033c5acbfULL, 0xba35503ef6ac1717ULL },
	{ 0x5f44a919c3048a32ULL, 0xfb5dd9cbf889ac12ULL }, { 0x4c36edae359d3b5bULL, 0xfc4b14a32d3af00fULL },
	{ 0x79f17c49ef61f893ULL, 0x2d44edd1e1f7e67eULL }, { 0x618dfd07f2b4c6dcULL, 0x243724a7e7f98532ULL },
	{ 0x4e0b30d328909f16ULL, 0x835f5086532e0428ULL }, { 0x7cdeb4850db431bdULL, 0x9efee73d51e339d9ULL },
	{ 0x63e55d373e29c164ULL, 0x7f32529774b5c7e1ULL }, { 0x4feab0f8fe87cde9ULL, 0xff5b7545f6f7d31aULL },
	{ 0x7fdde7f4ca72e30fULL, 0xfef8bba324bfb82aULL }, { 0x664b1ff7085be8d9ULL, 0x98c6fc8283cc9355ULL },
	{ 0x51d5b32c06afed7aULL, 0xe09f3068697075deULL }, { 0x4177c2899ef32462ULL, 0x4d4c26b9edf3917eULL },
	{ 0x68bf9da8fe51d3d0ULL, 0x7bad0ac316528263ULL }, { 0x53cc7e20cb74a973ULL, 0x9624089c11db9b83ULL },
	{ 0x4309fe80a2c3bac2ULL, 0xde833a1674afaf9cULL }, { 0x6b4330cdd1392ad1ULL, 0x640529bd877f7f5fULL },
	{ 0x55cf5a3e40fa88a7ULL, 0x833754979f9932b3ULL }, { 0x44a5e1cb672ed3b9ULL, 0x35c5dd4619475bc2ULL },
	{ 0x6dd636123eb152c1ULL, 0xefa2fba35ba55f9dULL }, { 0x57de91a832277567ULL, 0xf2e8c94f7c844c7eULL },
	{ 0x464ba7b9c1b92ab9ULL, 0x8f20a10c639d09feULL }, { 0x70790c5c6928445cULL, 0x183434e09f61a997ULL },
	{ 0x59fa7049edb9d049ULL, 0xacf690b3b2b487acULL }, { 0x47fb8d07f161736eULL, 0x23f873c2f55d3956ULL },
	{ 0x732c14d98235857dULL, 0x065a52d18895288aULL }, { 0x5c2343e134f79dfdULL, 0x9eaea8a7a07753a2ULL },
	{ 0x49b5cfe75d92e4caULL, 0xe55886ec805f761bULL }, { 0x75efb30bc8eb07abULL, 0x088da4ad9a325691ULL },
	{ 0x5e595c096d88d2efULL, 0x3a0aea247b5b7874ULL }, { 0x4b7ab0078ad3dbf2ULL, 0x94d5881d2f7c605dULL },
	{ 0x78c44cd8de1fc650ULL, 0xee227361e593cd61ULL }, { 0x609d0a4718196b73ULL, 0xf1b5291b1e0fd781ULL },
	{ 0x4d4a6e9f467abc5cULL, 0xc15dba7c180cac68ULL }, { 0x7baa4a9870c46094ULL, 0x6895f72cf3477a3fULL },
	{ 0x62eea2138d69e6ddULL, 0x2077f8f0c29f94ffULL }, { 0x4f254e760abb1f17ULL, 0x4d2cc72702194400ULL },
	{ 0x7ea21723445e9825ULL, 0x4847a50b368ed332ULL }, { 0x654e78e9037ee01dULL, 0xd36c8408f872428fULL },
	{ 0x510b93ed9c658017ULL, 0xdc56d0072d28353fULL }, { 0x40d60ff149eaccdfULL, 0xe378a66c24202a99ULL },
	{ 0x67bce64edcaae166ULL, 0x38c10a46a033775bULL }, { 0x52fd850be3bbe784ULL, 0xfa34083880292c49ULL },
	{ 0x42646a6fe9631f9dULL, 0x94f66cfa0020f03aULL }, { 0x6a3a43e642383295ULL, 0xbb23e1900034b390ULL },
	{ 0x54fb698501c68edeULL, 0x2f4fe7a666908fa7ULL }, { 0x43fc546a67d20be4ULL, 0xf2a652eb854072ecULL },
	{ 0x6cc6ed770c83463bULL, 0x1dd6eb126ecd84acULL }, { 0x57058ac5a39c382fULL, 0x4b1255a858a46a23ULL },
	{ 0x459e089e1c7cf9bfULL, 0x6f41de2046e9ee83ULL }, { 0x6f6340fcfa618f98ULL, 0xb202fd0071764a6bULL },
	{ 0x591c33fd951ad946ULL, 0xf4cf30cd2791d522ULL }, { 0x4749c33144157a9fULL, 0x2a3f5a3db941774fULL },
	{ 0x720f9eb539bbf765ULL, 0x10655d2f8ecf254aULL }, { 0x5b3fb22a94965f84ULL, 0x0d1de4260bd8eaa2ULL },
	{ 0x48ffc1bbaa11e603ULL, 0x3db18351a313eee8ULL }, { 0x74cc692c434fd66bULL, 0x95e8d21c381fe4a6ULL },
	{ 0x5d705423690cab89ULL, 0x44ba41b02ce65085ULL }, { 0x4ac0434f873d5607ULL, 0x6a2e9af3571ea6d1ULL },
	{ 0x779a054c0b955672ULL, 0x437dc4b88b643e1bULL }, { 0x5fae6aa33c77785bULL, 0x69316a2d3c5031afULL },
	{ 0x4c8b888296c5f9e2ULL, 0xba8dee8a96a68e26ULL }, { 0x7a78da6a8ad65c9dULL, 0xf7497daa8aa416a3ULL },
	{ 0x61fa48553bdeb07eULL, 0x5f6dfe220883454fULL }, { 0x4e61d37763188d31ULL, 0xe5f1981b3a029dd9ULL },
	{ 0x7d6952589e8daeb6ULL, 0x3cb5c02b90042fc1ULL }, { 0x645441e07ed7bef8ULL, 0x3091668940035967ULL },
	{ 0x504367e6cbdfcbf9ULL, 0xc074520766691453ULL }, { 0x4035ecb8a3196ffbULL, 0x005d0e6c51eda9dcULL },
	{ 0x66bcadf43828b32bULL, 0x33c81713b6490fc6ULL }, { 0x52308b29c686f5bcULL, 0x296cdf42f83a7305ULL },
	{ 0x41c06f549ed25e30ULL, 0x2123e5cf2cfb8f37ULL }, { 0x6933e554315096b3ULL, 0x68396fb1e1927ebeULL },
	{ 0x542984435aa6def5ULL, 0xecfabfc18141feffULL }, { 0x435469cf7bb8b25eULL, 0x572effce010198ccULL },
	{ 0x6bba42e592c11d63ULL, 0xbeb199499b35c146ULL }, { 0x562e9beadbcdb11cULL, 0x988e143ae291676bULL },
	{ 0x44f216557ca48db0ULL, 0x7a0b43624edab923ULL }, { 0x6e5023bbfaa0e2b3ULL, 0xf6786bd07e2ac1d1ULL },
	{ 0x58401c96621a4ef6ULL, 0x5ec6bca6cb5567daULL }, { 0x4699b0784e7b725eULL, 0xb23896ebd5ddecafULL },
	{ 0x70f5e726e3f8b6fdULL, 0xe9f424ac8963144bULL }, { 0x5a5e5285832d5f31ULL, 0x87f683bd3ab5a9d5ULL },
	{ 0x484b75379c244c27ULL, 0x9ff869642ef7bb11ULL }, { 0x73abeebf603a1372ULL, 0x998d756d17f2c4e8ULL },
	{ 0x5c898bcc4cfb42c2ULL, 0x14712abdacc23720ULL }, { 0x4a07a309d72f689bULL, 0x438dbbcaf09b5f4dULL },
	{ 0x76729e762518a75eULL, 0xd27c5fab1a923215ULL }, { 0x5ec2185e8413b918ULL, 0xa8637fbc1541c1aaULL },
	{ 0x4bce79e536762dadULL, 0x5382cc967767ce22ULL }, { 0x794a5ca1f0bd15e2ULL, 0x1f37adbd8bd949cfULL },
	{ 0x61084a1b26fdab1bULL, 0x4c2c8afe097aa173ULL }, { 0x4da03b48ebfe227cULL, 0x3cf06f31a12ee78fULL },
	{ 0x7c33920e46636a60ULL, 0x6180b1e901e4a5b2ULL }, { 0x635c74d8384f884dULL, 0x1acd5b20ce50848eULL },
	{ 0x4f7d2a469372d370ULL, 0xe23de280a50d36d8ULL }, { 0x7f2eaa0a85848581ULL, 0x69fc9d9aa1aebe27ULL },
	{ 0x65beee6ed136d134ULL, 0x54ca17aee7befe85ULL }, { 0x51658b8bda9240f6ULL, 0xaa3b462586326538ULL },
	{ 0x411e093caedb672bULL, 0xbb629e846b5b842dULL }, { 0x68300ec77e2bd845ULL, 0xf89dca6d78926d14ULL },
	{ 0x5359a56c64efe037ULL, 0xfa17d52460752410ULL }, { 0x42ae1df050bfe693ULL, 0x2e7977504d2a8340ULL },
	{ 0x6ab02fe6e79970ebULL, 0x7d8f254d48440533ULL }, { 0x5559bfebec7ac0bcULL, 0x6472843dd3699dc2ULL },
	{ 0x4447ccbcbd2f0096ULL, 0xb6c20364a9214b02ULL }, { 0x6d3fadfac84b3424ULL, 0x579cd23aa83544d0ULL },
	{ 0x576624c8a03c29b6ULL, 0xac7d74fbb9c4370dULL }, { 0x45eb50a08030215eULL, 0xf0645d962e369271ULL },
	{ 0x6fdee76733803564ULL, 0xb3d3c8f049f0ea4eULL }, { 0x597f1f85c2ccf783ULL, 0xc30fd3f36e5a550bULL },
	{ 0x4798e6049bd72c69ULL, 0x68d9765c58484409ULL }, { 0x728e3cd42c8b7a42ULL, 0x415bf093c073a00eULL },
	{ 0x5ba4fd768a092e9bULL, 0x677cc076338fb33eULL }, { 0x4950cac53b3a8bafULL, 0x85fd66c4f60c8f65ULL },
	{ 0x754e113b91f745e5ULL, 0xa32f0ad4bce0e56fULL }, { 0x5dd80dc941929e51ULL, 0x4f58d576fd80b78cULL },
	{ 0x4b133e3a9adbb1daULL, 0xa5e0aac5979a2c70ULL }, { 0x781ec9f75e2c4fc4ULL, 0x3c9aaad5bf5d13e6ULL },
	{ 0x6018a192b1bd0c9cULL, 0xfd4888aaff7da985ULL }, { 0x4ce0814227ca707dULL, 0x976d3a2265fe2137ULL },
	{ 0x7b00ced03faa4d95ULL, 0xbf1529d0a3303525ULL }, { 0x62670bd9cc883e11ULL, 0x65aa87da1c2690eaULL },
	{ 0x4eb8d647d6d364daULL, 0xb7bb9fe1b01eda55ULL }, { 0x7df48a0c8aebd491ULL, 0x25f8ffcf80315d55ULL },
	{ 0x64c3a1a3a25643a7ULL, 0x5193ffd9335ab111ULL }, { 0x509c814fb511cfb9ULL, 0x0e0fffe0f5e22741ULL },
	{ 0x407d343fc40e3fc7ULL, 0x3e73331a5e4e85cdULL }, { 0x672eb9ffa016cc71ULL, 0xfd851e9096e40948ULL },
	{ 0x528bc7ffb345705bULL, 0x31374ba6df1cd43aULL }, { 0x42096ccc8f6ac048ULL, 0xf42c3c857f4a4362ULL },
	{ 0x69a8ae1418aacd41ULL, 0x86ad2da265439f02ULL }, { 0x5486f1a9ad557101ULL, 0x388a8ae85102e59cULL },
	{ 0x439f27baf1112734ULL, 0x2d3ba25374025149ULL }, { 0x6c31d92b1b4ea520ULL, 0x485f6a1f2003b542ULL },
	{ 0x568e4755af721db3ULL, 0x6d1921b28002f768ULL }, { 0x453e9f77bf8e7e29ULL, 0x24141af5333592baULL },
	{ 0x6eca98bf98e3fd0eULL, 0xa0202b21eb88eac2ULL }, { 0x58a213cc7a4ffda5ULL, 0x4ce688e7efa0bbcfULL },
	{ 0x46e80fd6c83ffe1dULL, 0xd71ed3ecbfb3c972ULL }, { 0x71734c8ad9fffcfcULL, 0x8b648647991fa8b7ULL },
	{ 0x5ac2a3a247fffd96ULL, 0xd5ea0506141953c6ULL }, { 0x489bb61b6ccccadfULL, 0x11880404dce10fd1ULL },
	{ 0x742c569247ae1164ULL, 0xe8d9a007c7ce7fb5ULL }, { 0x5cf04541d2f1a783ULL, 0xed7ae66c9fd8662aULL },
	{ 0x4a59d101758e1f9cULL, 0xbdfbeb8a1979eb55ULL }, { 0x76f61b3588e365c7ULL, 0x965fdf435bf64555ULL },
	{ 0x5f2b48f7a0b5eb06ULL, 0x11e64c35e32b6aaaULL }, { 0x4c22a0c61a2b226bULL, 0x418509c4b5bc5555ULL },
	{ 0x79d1013cf6ab6a45ULL, 0x35a1a93abc608888ULL }, { 0x617400fd9222bb6aULL, 0x914e20fbc9e6d3a0ULL },
	{ 0x4df6673141b562bbULL, 0xa771b3fca185761aULL }, { 0x7cbd71e869223792ULL, 0xa582b99435a2568fULL },
	{ 0x63cac186ba81c60eULL, 0xeacefadcf7b5120cULL }, { 0x4fd5679efb9b04d8ULL, 0xbbd8c8b0c62a74d7ULL },
	{ 0x7fbbd8fe5f5e6e27ULL, 0x92f4744e09dd87beULL }
};

static inline int32_t j2s_asr(int32_t x, unsigned int s)
{
	return x >= 0 ? (int32_t)((uint32_t)x >> s)
		      : -1 - (int32_t)(((uint32_t)(-1 - x)) >> s);
}

static inline int32_t j2s_sf_floor_log10_pow2(int32_t q)
{
	return j2s_asr(q * 1262611, 22u);
}

static inline int32_t j2s_sf_floor_log10_pow2_43(int32_t q)
{
	return j2s_asr(q * 1262611 - 524031, 22u);
}

static inline int32_t j2s_sf_floor_log2_pow10(int32_t p)
{
	return j2s_asr(p * 1741647, 19u);
}

static inline void j2s_mul64_64(uint64_t a, uint64_t b, uint64_t *hi,
				uint64_t *lo)
{
#if defined(__SIZEOF_INT128__)
	__extension__ typedef unsigned __int128 j2s_u128_t;
	j2s_u128_t p = (j2s_u128_t)a * b;
	*hi = (uint64_t)(p >> 64);
	*lo = (uint64_t)p;
#else
	uint64_t a0 = a & 0xffffffffULL;
	uint64_t a1 = a >> 32;
	uint64_t b0 = b & 0xffffffffULL;
	uint64_t b1 = b >> 32;
	uint64_t p00 = a0 * b0;
	uint64_t p01 = a0 * b1;
	uint64_t p10 = a1 * b0;
	uint64_t p11 = a1 * b1;
	uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffULL) +
		       (p10 & 0xffffffffULL);
	*lo = (mid << 32) | (p00 & 0xffffffffULL);
	*hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
}

static inline uint64_t j2s_sf_rop(uint64_t g_hi, uint64_t g_lo, uint64_t cp)
{
	uint64_t p0_hi, p0_lo, p1_hi, p1_lo;
	uint64_t y1, y0;

	j2s_mul64_64(g_lo, cp, &p0_hi, &p0_lo);
	j2s_mul64_64(g_hi, cp, &p1_hi, &p1_lo);
	y1 = p1_lo + p0_hi;
	y0 = p1_hi + (uint64_t)(y1 < p1_lo);
	return y0 | (uint64_t)(y1 != 0u);
}

/* Format finite non-zero val using exact shortest round-trip Schubfach. */
static int buf_raw_append_schubfach(j2s_buf_t *buf, double val, bool is_f32)
{
	bool neg;
	uint64_t c;
	int32_t q, q_min, k, e2, h, exp10;
	int prec;
	bool irreg;
	uint64_t out_flag, cb, cbl, cbr;
	const j2s_u128_pair_t *g;
	uint64_t vb, vbl, vbr, s, m;
	char dtmp[24];
	char *dp;
	int dlen;
	char out[40];
	size_t n = 0u;

	if (is_f32) {
		float f = (float)val;
		uint32_t u32, ieee_exp, ieee_sig;
		if (!isfinite(f))
			return 0;
		if (f == 0.0f)
			return buf_raw_putc(buf, '0') ? 1 : -1;
		memcpy(&u32, &f, 4u);
		neg = (u32 >> 31) != 0u;
		ieee_exp = (u32 >> 23) & 0xffu;
		ieee_sig = u32 & ((1u << 23) - 1u);
		q_min = -149;
		prec = 9;
		if (ieee_exp != 0u) {
			c = (uint64_t)((1u << 23) | ieee_sig);
			q = (int32_t)ieee_exp - 127 - 23;
		} else {
			c = (uint64_t)ieee_sig;
			q = q_min;
		}
		irreg = (c == (1ULL << 23)) && (q > q_min);
	} else {
		uint64_t u64, ieee_exp, ieee_sig;
		memcpy(&u64, &val, 8u);
		neg = (u64 >> 63) != 0u;
		ieee_exp = (u64 >> 52) & 0x7ffu;
		ieee_sig = u64 & ((1ULL << 52) - 1u);
		q_min = -1074;
		prec = 17;
		if (ieee_exp != 0u) {
			c = (1ULL << 52) | ieee_sig;
			q = (int32_t)ieee_exp - 1023 - 52;
		} else {
			c = ieee_sig;
			q = q_min;
		}
		irreg = (c == (1ULL << 52)) && (q > q_min);
	}

	out_flag = c & 1u;
	cb = c << 2;
	cbl = cb - (irreg ? 1u : 2u);
	cbr = cb + 2u;

	k = irreg ? j2s_sf_floor_log10_pow2_43(q) : j2s_sf_floor_log10_pow2(q);
	e2 = j2s_sf_floor_log2_pow10(-k);
	h = q + e2 + 2;
	g = &j2s_sf_pow10[k - J2S_SF_K_MIN];

	vb = j2s_sf_rop(g->hi, g->lo, cb << (unsigned int)h);
	vbl = j2s_sf_rop(g->hi, g->lo, cbl << (unsigned int)h);
	vbr = j2s_sf_rop(g->hi, g->lo, cbr << (unsigned int)h);

	s = vb >> 2;
	if (s >= 10u) {
		uint64_t sp10 = 10u * (s / 10u);
		uint64_t tp10 = sp10 + 10u;
		bool upin = (vbl + out_flag) <= (sp10 << 2);
		bool wpin = (tp10 << 2) + out_flag <= vbr;
		if (upin != wpin) {
			m = upin ? sp10 : tp10;
			goto emit;
		}
	}
	{
		uint64_t t = s + 1u;
		bool uin = (vbl + out_flag) <= (s << 2);
		bool win = (t << 2) + out_flag <= vbr;
		if (uin != win) {
			m = uin ? s : t;
		} else {
			int64_t cmp = (int64_t)vb - (int64_t)((s + t) << 1);
			m = (cmp < 0 || (cmp == 0 && (s & 1u) == 0u)) ? s : t;
		}
	}

emit:
	while (m >= 100u && m % 100u == 0u) {
		m /= 100u;
		k += 2;
	}
	if (m >= 10u && m % 10u == 0u) {
		m /= 10u;
		k += 1;
	}

	dp = fmt_u64_back(m, dtmp + sizeof(dtmp));
	dlen = (int)((dtmp + sizeof(dtmp)) - dp);
	exp10 = k + dlen - 1;

	if (neg)
		out[n++] = '-';

	if (exp10 >= -4 && exp10 < prec) {
		if (exp10 < 0) {
			out[n++] = '0';
			out[n++] = '.';
			for (int z = 0; z < -exp10 - 1; z++)
				out[n++] = '0';
			memcpy(out + n, dp, (size_t)dlen);
			n += (size_t)dlen;
		} else if (exp10 + 1 >= dlen) {
			memcpy(out + n, dp, (size_t)dlen);
			n += (size_t)dlen;
			for (int z = dlen; z < exp10 + 1; z++)
				out[n++] = '0';
		} else {
			size_t ipart = (size_t)(exp10 + 1);
			size_t fpart = (size_t)dlen - ipart;
			memcpy(out + n, dp, ipart);
			n += ipart;
			out[n++] = '.';
			memcpy(out + n, dp + ipart, fpart);
			n += fpart;
		}
	} else {
		int32_t eabs;
		out[n++] = dp[0];
		if (dlen > 1) {
			out[n++] = '.';
			memcpy(out + n, dp + 1, (size_t)(dlen - 1));
			n += (size_t)(dlen - 1);
		}
		out[n++] = 'e';
		if (exp10 < 0) {
			out[n++] = '-';
			eabs = -exp10;
		} else {
			out[n++] = '+';
			eabs = exp10;
		}
		if (eabs >= 100) {
			out[n++] = (char)('0' + eabs / 100);
			eabs %= 100;
		}
		memcpy(out + n, j2s_digits2 + (size_t)eabs * 2u, 2u);
		n += 2u;
	}

	if (!buf_ensure(buf, n))
		return -1;
	memcpy(buf->data + buf->len, out, n);
	buf->len += n;
	return 1;
}

/*
 * Fast exact formatter matching C-locale snprintf ("%1.6g" / "%.9g" / "%.17g").
 * Returns: 1 = formatted, 0 = fallback to snprintf, -1 = buffer error.
 */
static int buf_raw_append_f64_fast(j2s_buf_t *buf, double val,
				   j2s_float_mode_t mode, bool is_f32)
{
	bool neg = (val < 0.0);
	double a = neg ? -val : val;
	int prec = (mode == J2S_FLOAT_SHORTEST) ? (is_f32 ? 9 : 17) : 6;
	int exp10;
	int shift;
	double s, frac, eps;
	uint64_t r, q;
	char dtmp[24];
	char *dp;
	int dlen;
	char out[40];
	size_t n = 0;

	/* Exact integer fast path (covers all integers < 10^prec up to 2^53) */
	if ((!is_f32 || mode != J2S_FLOAT_SHORTEST) &&
	    a >= 1.0 && a <= 9007199254740992.0) {
		uint64_t u = (uint64_t)a;
		if ((double)u == a && u < j2s_pow10_u64[prec]) {
			if (!buf_ensure(buf, 21u))
				return -1;
			dp = fmt_u64_back(u, dtmp + sizeof(dtmp));
			if (neg)
				*--dp = '-';
			n = (size_t)((dtmp + sizeof(dtmp)) - dp);
			memcpy(buf->data + buf->len, dp, n);
			buf->len += n;
			return 1;
		}
	}

	/* Exact shortest round-trip Schubfach path for J2S_FLOAT_SHORTEST */
	if (mode == J2S_FLOAT_SHORTEST)
		return buf_raw_append_schubfach(buf, val, is_f32);

	/* Guard-checked exact rounding path for legacy %1.6g */
	if (prec > 9 || a < 1e-22 || a >= 1e22)
		return 0;

	if (a >= 1.0) {
		if (a < 1e6) {
			if (a >= 1e3)
				exp10 = (a >= 1e5) ? 5 : (a >= 1e4) ? 4 : 3;
			else
				exp10 = (a >= 1e2) ? 2 : (a >= 1e1) ? 1 : 0;
		} else {
			int lo = 6, hi = 21;
			while (lo < hi) {
				int mid = (lo + hi + 1) / 2;
				if (a >= j2s_pow10_d[mid])
					lo = mid;
				else
					hi = mid - 1;
			}
			exp10 = lo;
		}
	} else if (a >= 1e-4) {
		if (a >= 1e-2)
			exp10 = (a >= 1e-1) ? -1 : -2;
		else
			exp10 = (a >= 1e-3) ? -3 : -4;
	} else {
		int lo = 5, hi = 22;
		while (lo < hi) {
			int mid = (lo + hi) / 2;
			if (a >= 1.0 / j2s_pow10_d[mid])
				hi = mid;
			else
				lo = mid + 1;
		}
		exp10 = -lo;
	}

	shift = (prec - 1) - exp10;
	if (shift > 22 || shift < -22)
		return 0;

	if (shift > 0)
		s = a * j2s_pow10_d[shift];
	else if (shift < 0)
		s = a / j2s_pow10_d[-shift];
	else
		s = a;

	if (!(s >= (double)j2s_pow10_u64[prec - 1] &&
	      s < (double)j2s_pow10_u64[prec]))
		return 0;

	r = (uint64_t)s;
	frac = s - (double)r;
	eps = (prec <= 6) ? 1e-6 : 1e-4;
	if (fabs(frac - 0.5) <= eps)
		return 0; /* Near tie: defer to snprintf for exact round-half-even */

	q = r + (frac > 0.5 ? 1u : 0u);
	if (q == j2s_pow10_u64[prec]) {
		q = j2s_pow10_u64[prec - 1];
		exp10++;
	}

	dp = fmt_u64_back(q, dtmp + sizeof(dtmp));
	dlen = (int)((dtmp + sizeof(dtmp)) - dp);
	while (dlen > 1 && dp[dlen - 1] == '0')
		dlen--;

	if (neg)
		out[n++] = '-';

	if (exp10 >= -4 && exp10 < prec) {
		if (exp10 < 0) {
			out[n++] = '0';
			out[n++] = '.';
			for (int z = 0; z < -exp10 - 1; z++)
				out[n++] = '0';
			memcpy(out + n, dp, (size_t)dlen);
			n += (size_t)dlen;
		} else if (exp10 + 1 >= dlen) {
			memcpy(out + n, dp, (size_t)dlen);
			n += (size_t)dlen;
			for (int z = dlen; z < exp10 + 1; z++)
				out[n++] = '0';
		} else {
			size_t ipart = (size_t)(exp10 + 1);
			size_t fpart = (size_t)dlen - ipart;
			memcpy(out + n, dp, ipart);
			n += ipart;
			out[n++] = '.';
			memcpy(out + n, dp + ipart, fpart);
			n += fpart;
		}
	} else {
		int eabs;
		out[n++] = dp[0];
		if (dlen > 1) {
			out[n++] = '.';
			memcpy(out + n, dp + 1, (size_t)(dlen - 1));
			n += (size_t)(dlen - 1);
		}
		out[n++] = 'e';
		if (exp10 < 0) {
			out[n++] = '-';
			eabs = -exp10;
		} else {
			out[n++] = '+';
			eabs = exp10;
		}
		memcpy(out + n, j2s_digits2 + (size_t)eabs * 2u, 2u);
		n += 2u;
	}

	if (!buf_ensure(buf, n))
		return -1;
	memcpy(buf->data + buf->len, out, n);
	buf->len += n;
	return 1;
}

/*
 * Format floating-point number with locale-radix normalization to '.'.
 * Non-finite NaN/Inf safely serialize as JSON null per RFC 8259.
 */
bool j2s_buf_raw_append_f64(j2s_buf_t *buf, double val,
			    j2s_float_mode_t mode, bool is_f32)
{
	char num[64];
	int n, fast_rc;
	size_t out_idx = 0;

	if (!buf || buf->failed)
		return false;

	if (!isfinite(val))
		return buf_raw_append(buf, "null", 4u);

	if (val == 0.0)
		return buf_raw_putc(buf, '0'); /* Normalize -0.0 -> 0 */

	fast_rc = buf_raw_append_f64_fast(buf, val, mode, is_f32);
	if (fast_rc != 0)
		return fast_rc > 0;

	if (mode == J2S_FLOAT_SHORTEST) {
		n = snprintf(num, sizeof(num), is_f32 ? "%.9g" : "%.17g", val);
	} else {
		n = snprintf(num, sizeof(num), "%1.6g", val);
	}
	if (n <= 0 || (size_t)n >= sizeof(num)) {
		buf->failed = true;
		return false;
	}

	/*
	 * Normalize any locale-specific radix character (e.g. ',' or multi-byte
	 * LC_NUMERIC decimal_point) back to ASCII '.' so output is always valid
	 * RFC 8259 JSON regardless of active process locale.
	 */
	if (!buf_ensure(buf, (size_t)n))
		return false;
	for (int i = 0; i < n; ) {
		unsigned char ch = (unsigned char)num[i];
		if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' ||
		    ch == 'e' || ch == 'E' || ch == '.') {
			buf->data[buf->len + out_idx++] = (char)ch;
			i++;
		} else {
			/* Non-digit/sign/exp radix sequence -> single '.' */
			buf->data[buf->len + out_idx++] = '.';
			i++;
			while (i < n) {
				unsigned char nx = (unsigned char)num[i];
				if ((nx >= '0' && nx <= '9') || nx == '-' ||
				    nx == '+' || nx == 'e' || nx == 'E')
					break;
				i++;
			}
		}
	}
	buf->len += out_idx;
	return true;
}

bool j2s_buf_append_f64(j2s_buf_t *buf, double val, j2s_float_mode_t mode,
			bool is_f32)
{
	if (!j2s_buf_raw_append_f64(buf, val, mode, is_f32))
		return false;
	buf->data[buf->len] = '\0';
	return true;
}

/* =========================================================================
 * 4. Clean-Room Recursive-Descent JSON Parser (RFC 8259 + UTF-16 Surrogates)
 * ========================================================================= */

typedef struct {
	const char *src;
	size_t len;
	size_t pos;
	uint32_t line;
	uint32_t col;
	uint16_t max_depth;
	j2s_arena_t *arena;
	uint32_t node_count;
	j2s_parse_err_t *err;
} j2s_parser_t;

static j2s_err_t parse_fail(j2s_parser_t *p, j2s_err_t code,
			    const char *fmt, ...)
{
	if (p->err) {
		va_list ap;
		p->err->code = code;
		p->err->offset = p->pos;
		p->err->line = p->line;
		p->err->col = p->col;
		va_start(ap, fmt);
		vsnprintf(p->err->msg, sizeof(p->err->msg), fmt, ap);
		va_end(ap);
	}
	return code;
}

static void skip_ws(j2s_parser_t *p)
{
	while (p->pos < p->len) {
		char c = p->src[p->pos];
		if (c == ' ' || c == '\t' || c == '\r') {
			p->pos++;
			p->col++;
		} else if (c == '\n') {
			p->pos++;
			p->line++;
			p->col = 1u;
		} else {
			break;
		}
	}
}

static j2s_err_t parse_raw_string(j2s_parser_t *p, const char **out_str,
				  size_t *out_len)
{
	size_t start, scan, raw_len, w = 0;
	bool has_escape = false;
	char *dst;

	/* Consume opening '"' */
	p->pos++;
	p->col++;
	start = p->pos;
	scan = start;

	while (scan < p->len) {
		uint8_t c = (uint8_t)p->src[scan];
		if (c == '"')
			break;
		if (c < 0x20u) {
			p->col += (uint32_t)(scan - start);
			p->pos = scan;
			return parse_fail(p, J2S_ERR_PARSE,
					  "unescaped control character 0x%02x",
					  (unsigned)c);
		}
		if (c >= 0x80u) {
			/* RFC 8259 sec. 8.1: validate raw UTF-8 byte sequence */
			size_t seq = j2s_utf8_validate_seq(
				(const uint8_t *)(p->src + scan),
				p->len - scan);
			if (seq == 0u) {
				p->col += (uint32_t)(scan - start);
				p->pos = scan;
				return parse_fail(p, J2S_ERR_PARSE,
						  "invalid UTF-8 byte sequence");
			}
			scan += seq;
			continue;
		}
		if (c == '\\') {
			has_escape = true;
			scan++;
			if (scan >= p->len) {
				p->col += (uint32_t)(scan - start);
				p->pos = scan;
				return parse_fail(p, J2S_ERR_PARSE,
						  "unterminated escape");
			}
		}
		scan++;
	}

	if (scan >= p->len) {
		p->col += (uint32_t)(scan - start);
		p->pos = scan;
		return parse_fail(p, J2S_ERR_PARSE, "unterminated string");
	}

	raw_len = scan - start;
	dst = (char *)j2s_arena_alloc(p->arena, raw_len + 1u, false);
	if (!dst)
		return parse_fail(p, J2S_ERR_NOMEM, "out of memory");

	if (!has_escape) {
		memcpy(dst, p->src + start, raw_len);
		dst[raw_len] = '\0';
		p->pos = scan + 1u;
		p->col += (uint32_t)(raw_len + 1u);
		*out_str = dst;
		*out_len = raw_len;
		return J2S_OK;
	}

	for (size_t i = start; i < scan; ) {
		char c = p->src[i];
		if (c != '\\') {
			dst[w++] = c;
			i++;
			continue;
		}
		i++;
		char esc = p->src[i++];
		switch (esc) {
		case '"':  dst[w++] = '"';  break;
		case '\\': dst[w++] = '\\'; break;
		case '/':  dst[w++] = '/';  break;
		case 'b':  dst[w++] = '\b'; break;
		case 'f':  dst[w++] = '\f'; break;
		case 'n':  dst[w++] = '\n'; break;
		case 'r':  dst[w++] = '\r'; break;
		case 't':  dst[w++] = '\t'; break;
		case 'u': {
			uint32_t u1, cp;
			if (scan - i < 4u || !j2s_parse_hex4(p->src + i, &u1)) {
				p->col += (uint32_t)(i - 2u - start);
				p->pos = i - 2u;
				return parse_fail(p, J2S_ERR_PARSE,
						  "invalid \\uXXXX escape");
			}
			i += 4u;
			if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
				p->col += (uint32_t)(i - 6u - start);
				p->pos = i - 6u;
				return parse_fail(p, J2S_ERR_PARSE,
						  "lone UTF-16 low surrogate");
			}
			if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
				uint32_t u2;
				if (scan - i < 6u || p->src[i] != '\\' ||
				    p->src[i + 1u] != 'u' ||
				    !j2s_parse_hex4(p->src + i + 2u, &u2) ||
				    u2 < 0xDC00u || u2 > 0xDFFFu) {
					p->col += (uint32_t)(i - 6u - start);
					p->pos = i - 6u;
					return parse_fail(p, J2S_ERR_PARSE,
							  "unpaired UTF-16 high surrogate");
				}
				i += 6u;
				cp = 0x10000u + (((u1 - 0xD800u) << 10) |
						 (u2 - 0xDC00u));
			} else {
				cp = u1;
			}
			w += j2s_encode_utf8(cp, dst + w);
			break;
		}
		default:
			p->col += (uint32_t)(i - 2u - start);
			p->pos = i - 2u;
			return parse_fail(p, J2S_ERR_PARSE,
					  "invalid escape '\\%c'", esc);
		}
	}

	dst[w] = '\0';
	p->pos = scan + 1u;
	p->col += (uint32_t)(raw_len + 1u);
	*out_str = dst;
	*out_len = w;
	return J2S_OK;
}

static j2s_json_t *alloc_parser_node(j2s_parser_t *p, j2s_json_type_t type,
				     j2s_err_t *err_out)
{
	j2s_json_t *n;

	if (p->node_count >= J2S_MAX_JSON_NODES) {
		*err_out = parse_fail(p, J2S_ERR_NOMEM,
				      "JSON node count exceeds limit");
		return NULL;
	}
	n = j2s_json_new_node(p->arena, type);
	if (!n) {
		*err_out = parse_fail(p, J2S_ERR_NOMEM, "out of memory");
		return NULL;
	}
	p->node_count++;
	return n;
}

static j2s_err_t parse_number(j2s_parser_t *p, j2s_json_t **out_node)
{
	size_t start = p->pos;
	size_t i = start;
	bool neg = false;
	bool is_float = false;
	j2s_err_t err = J2S_OK;
	j2s_json_t *node;

	if (i < p->len && p->src[i] == '-') {
		neg = true;
		i++;
	}
	if (i >= p->len || p->src[i] < '0' || p->src[i] > '9')
		return parse_fail(p, J2S_ERR_PARSE, "invalid number");

	if (p->src[i] == '0') {
		i++;
		if (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			return parse_fail(p, J2S_ERR_PARSE,
					  "leading zero in number");
	} else {
		while (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			i++;
	}

	if (i < p->len && p->src[i] == '.') {
		is_float = true;
		i++;
		if (i >= p->len || p->src[i] < '0' || p->src[i] > '9')
			return parse_fail(p, J2S_ERR_PARSE,
					  "missing fraction digits");
		while (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			i++;
	}

	if (i < p->len && (p->src[i] == 'e' || p->src[i] == 'E')) {
		is_float = true;
		i++;
		if (i < p->len && (p->src[i] == '+' || p->src[i] == '-'))
			i++;
		if (i >= p->len || p->src[i] < '0' || p->src[i] > '9')
			return parse_fail(p, J2S_ERR_PARSE,
					  "missing exponent digits");
		while (i < p->len && p->src[i] >= '0' && p->src[i] <= '9')
			i++;
	}

	node = alloc_parser_node(p, J2S_JSON_NUM, &err);
	if (!node)
		return err;

	if (!is_float) {
		size_t dpos = neg ? start + 1u : start;
		uint64_t acc = 0;
		bool ovf = false;

		for (; dpos < i; dpos++) {
			uint64_t d = (uint64_t)(p->src[dpos] - '0');
			if (acc > (UINT64_MAX - d) / 10u) {
				ovf = true;
				break;
			}
			acc = acc * 10u + d;
		}

		if (!ovf) {
			if (neg) {
				uint64_t lim = (uint64_t)INT64_MAX + 1u;
				if (acc < lim) {
					node->num_kind = J2S_NUM_I64;
					node->v.i64 = -(int64_t)acc;
					goto done;
				} else if (acc == lim) {
					node->num_kind = J2S_NUM_I64;
					node->v.i64 = INT64_MIN;
					goto done;
				}
			} else if (acc <= (uint64_t)INT64_MAX) {
				node->num_kind = J2S_NUM_I64;
				node->v.i64 = (int64_t)acc;
				goto done;
			} else {
				node->num_kind = J2S_NUM_U64;
				node->v.u64 = acc;
				goto done;
			}
		}
	}

	{
		double fval = 0.0;
		if (!j2s_parse_double_c_locale(p->src + start, i - start, &fval))
			return parse_fail(p, J2S_ERR_PARSE,
					  "numeric overflow or invalid float");
		node->num_kind = J2S_NUM_F64;
		node->v.f64 = fval;
	}

done:
	node->offset = start;
	node->line = p->line;
	node->col = p->col;
	p->col += (uint32_t)(i - start);
	p->pos = i;
	*out_node = node;
	return J2S_OK;
}

static j2s_err_t parse_value(j2s_parser_t *p, uint16_t depth,
			     j2s_json_t **out_node);

static j2s_err_t parse_array(j2s_parser_t *p, uint16_t depth,
			     j2s_json_t **out_node)
{
	j2s_err_t err = J2S_OK;
	j2s_json_t *arr;
	size_t start_pos = p->pos;
	uint32_t start_line = p->line;
	uint32_t start_col = p->col;

	if (depth > p->max_depth)
		return parse_fail(p, J2S_ERR_DEPTH,
				  "maximum nesting depth %u exceeded",
				  (unsigned)p->max_depth);

	p->pos++;
	p->col++;
	arr = alloc_parser_node(p, J2S_JSON_ARR, &err);
	if (!arr)
		return err;
	arr->offset = start_pos;
	arr->line = start_line;
	arr->col = start_col;

	skip_ws(p);
	if (p->pos < p->len && p->src[p->pos] == ']') {
		p->pos++;
		p->col++;
		*out_node = arr;
		return J2S_OK;
	}

	for (;;) {
		j2s_json_t *elem = NULL;
		err = parse_value(p, (uint16_t)(depth + 1u), &elem);
		if (err != J2S_OK)
			return err;
		j2s_json_arr_append(arr, elem);

		skip_ws(p);
		if (p->pos >= p->len)
			return parse_fail(p, J2S_ERR_PARSE,
					  "unterminated array");
		if (p->src[p->pos] == ']') {
			p->pos++;
			p->col++;
			break;
		}
		if (p->src[p->pos] != ',')
			return parse_fail(p, J2S_ERR_PARSE,
					  "expected ',' or ']' in array");
		p->pos++;
		p->col++;
		skip_ws(p);
		if (p->pos < p->len && p->src[p->pos] == ']')
			return parse_fail(p, J2S_ERR_PARSE,
					  "trailing comma in array");
	}

	*out_node = arr;
	return J2S_OK;
}

static j2s_err_t parse_object(j2s_parser_t *p, uint16_t depth,
			      j2s_json_t **out_node)
{
	j2s_err_t err = J2S_OK;
	j2s_json_t *obj;
	size_t start_pos = p->pos;
	uint32_t start_line = p->line;
	uint32_t start_col = p->col;

	if (depth > p->max_depth)
		return parse_fail(p, J2S_ERR_DEPTH,
				  "maximum nesting depth %u exceeded",
				  (unsigned)p->max_depth);

	p->pos++;
	p->col++;
	obj = alloc_parser_node(p, J2S_JSON_OBJ, &err);
	if (!obj)
		return err;
	obj->offset = start_pos;
	obj->line = start_line;
	obj->col = start_col;

	skip_ws(p);
	if (p->pos < p->len && p->src[p->pos] == '}') {
		p->pos++;
		p->col++;
		*out_node = obj;
		return J2S_OK;
	}

	for (;;) {
		const char *key = NULL;
		size_t key_len = 0;
		j2s_json_t *val = NULL;

		if (p->pos >= p->len || p->src[p->pos] != '"')
			return parse_fail(p, J2S_ERR_PARSE,
					  "expected string key in object");
		err = parse_raw_string(p, &key, &key_len);
		if (err != J2S_OK)
			return err;
		if (key_len >= UINT32_MAX)
			return parse_fail(p, J2S_ERR_PARAM,
					  "object key length exceeds limit");

		skip_ws(p);
		if (p->pos >= p->len || p->src[p->pos] != ':')
			return parse_fail(p, J2S_ERR_PARSE,
					  "expected ':' after object key");
		p->pos++;
		p->col++;

		err = parse_value(p, (uint16_t)(depth + 1u), &val);
		if (err != J2S_OK)
			return err;

		val->key = key;
		val->key_len = (uint32_t)key_len;
		val->key_hash = j2s_fnv1a32(key, key_len);
		if (key_len > 0u && key[0] == '@')
			obj->has_at_key = true;
		if (obj->v.c.tail)
			obj->v.c.tail->next = val;
		else
			obj->v.c.head = val;
		obj->v.c.tail = val;
		obj->v.c.count++;

		skip_ws(p);
		if (p->pos >= p->len)
			return parse_fail(p, J2S_ERR_PARSE,
					  "unterminated object");
		if (p->src[p->pos] == '}') {
			p->pos++;
			p->col++;
			break;
		}
		if (p->src[p->pos] != ',')
			return parse_fail(p, J2S_ERR_PARSE,
					  "expected ',' or '}' in object");
		p->pos++;
		p->col++;
		skip_ws(p);
		if (p->pos < p->len && p->src[p->pos] == '}')
			return parse_fail(p, J2S_ERR_PARSE,
					  "trailing comma in object");
	}

	*out_node = obj;
	return J2S_OK;
}

static j2s_err_t parse_value(j2s_parser_t *p, uint16_t depth,
			     j2s_json_t **out_node)
{
	j2s_err_t err = J2S_OK;
	j2s_json_t *node;
	char c;

	skip_ws(p);
	if (p->pos >= p->len)
		return parse_fail(p, J2S_ERR_PARSE, "unexpected end of JSON");

	c = p->src[p->pos];
	if (c == '{')
		return parse_object(p, depth, out_node);
	if (c == '[')
		return parse_array(p, depth, out_node);
	if (c == '"') {
		const char *s = NULL;
		size_t slen = 0;
		size_t spos = p->pos;
		uint32_t sline = p->line;
		uint32_t scol = p->col;
		err = parse_raw_string(p, &s, &slen);
		if (err != J2S_OK)
			return err;
		node = alloc_parser_node(p, J2S_JSON_STR, &err);
		if (!node)
			return err;
		node->offset = spos;
		node->line = sline;
		node->col = scol;
		node->v.s.ptr = s;
		node->v.s.len = slen;
		*out_node = node;
		return J2S_OK;
	}
	if (c == '-' || (c >= '0' && c <= '9'))
		return parse_number(p, out_node);
	if (c == 't' && p->len - p->pos >= 4u &&
	    memcmp(p->src + p->pos, "true", 4u) == 0) {
		node = alloc_parser_node(p, J2S_JSON_BOOL, &err);
		if (!node)
			return err;
		node->offset = p->pos;
		node->line = p->line;
		node->col = p->col;
		node->v.b = true;
		p->pos += 4u;
		p->col += 4u;
		*out_node = node;
		return J2S_OK;
	}
	if (c == 'f' && p->len - p->pos >= 5u &&
	    memcmp(p->src + p->pos, "false", 5u) == 0) {
		node = alloc_parser_node(p, J2S_JSON_BOOL, &err);
		if (!node)
			return err;
		node->offset = p->pos;
		node->line = p->line;
		node->col = p->col;
		node->v.b = false;
		p->pos += 5u;
		p->col += 5u;
		*out_node = node;
		return J2S_OK;
	}
	if (c == 'n' && p->len - p->pos >= 4u &&
	    memcmp(p->src + p->pos, "null", 4u) == 0) {
		node = alloc_parser_node(p, J2S_JSON_NULL, &err);
		if (!node)
			return err;
		node->offset = p->pos;
		node->line = p->line;
		node->col = p->col;
		p->pos += 4u;
		p->col += 4u;
		*out_node = node;
		return J2S_OK;
	}

	return parse_fail(p, J2S_ERR_PARSE, "unexpected token '%c'", c);
}

j2s_err_t j2s_json_parse(const char *input, size_t len, uint16_t max_depth,
			 j2s_json_doc_t **out_doc, j2s_parse_err_t *err)
{
	j2s_parser_t p;
	j2s_json_doc_t *doc;
	j2s_arena_t *arena;
	j2s_json_t *root = NULL;
	size_t init_cap;
	j2s_err_t rc;

	j2s_parse_err_t local_err;
	j2s_parse_err_t *ep = err ? err : &local_err;

	memset(ep, 0, sizeof(*ep));
	j2s_tls_clear_error();
	if (out_doc)
		*out_doc = NULL;

	if (!input || !out_doc) {
		ep->code = J2S_ERR_PARAM;
		snprintf(ep->msg, sizeof(ep->msg), "NULL input or out_doc");
		json_set_tls_err(J2S_ERR_PARAM, ep);
		return J2S_ERR_PARAM;
	}

	/* Guard against SIZE_MAX overflow and input DoS */
	if (len > J2S_MAX_INPUT_SIZE) {
		ep->code = J2S_ERR_PARAM;
		snprintf(ep->msg, sizeof(ep->msg),
			 "JSON input exceeds %u bytes", J2S_MAX_INPUT_SIZE);
		json_set_tls_err(J2S_ERR_PARAM, ep);
		return J2S_ERR_PARAM;
	}

	if (max_depth == 0)
		max_depth = J2S_DEFAULT_MAX_DEPTH;
	if (max_depth > J2S_MAX_MAX_DEPTH)
		max_depth = J2S_MAX_MAX_DEPTH;

	if (len < J2S_ARENA_MIN_CAP)
		init_cap = J2S_ARENA_MIN_CAP;
	else if (len > 4096u)
		init_cap = 4096u;
	else
		init_cap = len;

	arena = j2s_arena_create(init_cap);
	if (!arena) {
		ep->code = J2S_ERR_NOMEM;
		snprintf(ep->msg, sizeof(ep->msg), "out of memory");
		json_set_tls_err(J2S_ERR_NOMEM, ep);
		return J2S_ERR_NOMEM;
	}

	doc = (j2s_json_doc_t *)malloc(sizeof(*doc));
	if (!doc) {
		j2s_arena_destroy(arena);
		ep->code = J2S_ERR_NOMEM;
		snprintf(ep->msg, sizeof(ep->msg), "out of memory");
		json_set_tls_err(J2S_ERR_NOMEM, ep);
		return J2S_ERR_NOMEM;
	}

	memset(&p, 0, sizeof(p));
	p.src = input;
	p.len = len;
	p.pos = 0;
	p.line = 1u;
	p.col = 1u;
	p.max_depth = max_depth;
	p.arena = arena;
	p.err = ep;

	/* Optional UTF-8 BOM */
	if (len >= 3u && (uint8_t)input[0] == 0xEFu &&
	    (uint8_t)input[1] == 0xBBu && (uint8_t)input[2] == 0xBFu) {
		p.pos = 3u;
		p.col = 4u;
	}

	rc = parse_value(&p, 1u, &root);
	if (rc == J2S_OK) {
		skip_ws(&p);
		if (p.pos != p.len)
			rc = parse_fail(&p, J2S_ERR_PARSE,
					"unexpected trailing content");
	}

	if (rc != J2S_OK) {
		free(doc);
		j2s_arena_destroy(arena);
		json_set_tls_err(rc, ep);
		return rc;
	}

	/* Document owns the arena; root->owns_arena stays false to prevent double-free */
	root->owned_arena = arena;
	root->owns_arena = false;
	doc->arena = arena;
	doc->root = root;
	doc->node_count = p.node_count;
	*out_doc = doc;
	return J2S_OK;
}

j2s_json_t *j2s_json_doc_root(const j2s_json_doc_t *doc)
{
	return doc ? doc->root : NULL;
}

j2s_arena_t *j2s_json_doc_arena(j2s_json_doc_t *doc)
{
	return doc ? doc->arena : NULL;
}

void j2s_json_free(j2s_json_doc_t *doc)
{
	if (!doc)
		return;
	j2s_arena_destroy(doc->arena);
	free(doc);
}

void j2s_json_node_free(j2s_json_t *root)
{
	if (!root || !root->owns_arena || !root->owned_arena)
		return;
	j2s_arena_destroy(root->owned_arena);
}

/* =========================================================================
 * 5. DOM Printing, Collision-Safe O(1) Lookup & Arena Mutation Helpers
 * ========================================================================= */

static bool print_node_rec(const j2s_json_t *node, bool pretty,
			   j2s_float_mode_t fmode, uint32_t depth,
			   j2s_buf_t *buf, j2s_err_t *err_out)
{
	if (depth > J2S_MAX_MAX_DEPTH) {
		*err_out = J2S_ERR_DEPTH;
		return false;
	}
	if (!node) {
		if (!buf_raw_append(buf, "null", 4u)) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		return true;
	}

	switch (node->type) {
	case J2S_JSON_NULL:
		if (!buf_raw_append(buf, "null", 4u)) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		return true;
	case J2S_JSON_BOOL:
		if (!(node->v.b ? buf_raw_append(buf, "true", 4u)
				: buf_raw_append(buf, "false", 5u))) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		return true;
	case J2S_JSON_NUM:
		if (node->num_kind == J2S_NUM_I64) {
			if (!j2s_buf_raw_append_i64(buf, node->v.i64)) {
				*err_out = J2S_ERR_NOMEM;
				return false;
			}
			return true;
		}
		if (node->num_kind == J2S_NUM_U64) {
			if (!j2s_buf_raw_append_u64(buf, node->v.u64)) {
				*err_out = J2S_ERR_NOMEM;
				return false;
			}
			return true;
		}
		if (!j2s_buf_raw_append_f64(buf, node->v.f64, fmode, false)) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		return true;
	case J2S_JSON_STR:
		if (!j2s_buf_raw_append_escaped(buf, node->v.s.ptr ? node->v.s.ptr : "",
						node->v.s.len)) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		return true;
	case J2S_JSON_ARR: {
		if (!buf_raw_putc(buf, '[')) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		for (const j2s_json_t *ch = node->v.c.head; ch; ch = ch->next) {
			if (ch != node->v.c.head) {
				if (pretty) {
					if (!buf_raw_append(buf, ", ", 2u)) {
						*err_out = J2S_ERR_NOMEM;
						return false;
					}
				} else if (!buf_raw_putc(buf, ',')) {
					*err_out = J2S_ERR_NOMEM;
					return false;
				}
			}
			if (!print_node_rec(ch, pretty, fmode, depth + 1u,
					    buf, err_out))
				return false;
		}
		if (!buf_raw_putc(buf, ']')) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		return true;
	}
	case J2S_JSON_OBJ: {
		if (!buf_raw_putc(buf, '{')) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		if (!node->v.c.head) {
			if (!buf_raw_putc(buf, '}')) {
				*err_out = J2S_ERR_NOMEM;
				return false;
			}
			return true;
		}
		for (const j2s_json_t *ch = node->v.c.head; ch; ch = ch->next) {
			if (ch != node->v.c.head && !buf_raw_putc(buf, ',')) {
				*err_out = J2S_ERR_NOMEM;
				return false;
			}
			if (pretty) {
				if (!buf_raw_putc(buf, '\n') ||
				    !buf_raw_indent(buf, depth + 1u)) {
					*err_out = J2S_ERR_NOMEM;
					return false;
				}
			}
			if (!j2s_buf_raw_append_escaped(buf, ch->key ? ch->key : "",
							ch->key_len)) {
				*err_out = J2S_ERR_NOMEM;
				return false;
			}
			if (pretty) {
				if (!buf_raw_append(buf, ":\t", 2u)) {
					*err_out = J2S_ERR_NOMEM;
					return false;
				}
			} else if (!buf_raw_putc(buf, ':')) {
				*err_out = J2S_ERR_NOMEM;
				return false;
			}
			if (!print_node_rec(ch, pretty, fmode, depth + 1u,
					    buf, err_out))
				return false;
		}
		if (pretty) {
			if (!buf_raw_putc(buf, '\n') ||
			    !buf_raw_indent(buf, depth)) {
				*err_out = J2S_ERR_NOMEM;
				return false;
			}
		}
		if (!buf_raw_putc(buf, '}')) {
			*err_out = J2S_ERR_NOMEM;
			return false;
		}
		return true;
	}
	default:
		*err_out = J2S_ERR_PARAM;
		return false;
	}
}

j2s_err_t j2s_json_print_to_buf(const j2s_json_t *node, bool pretty,
				j2s_float_mode_t fmode, j2s_buf_t *out_buf)
{
	size_t saved_len;
	j2s_err_t err = J2S_ERR_NOMEM;

	j2s_tls_clear_error();
	if (!node || !out_buf) {
		json_set_tls_err(J2S_ERR_PARAM, NULL);
		return J2S_ERR_PARAM;
	}
	if (out_buf->failed) {
		json_set_tls_err(J2S_ERR_NOMEM, NULL);
		return J2S_ERR_NOMEM;
	}
	saved_len = out_buf->len;
	if (!print_node_rec(node, pretty, fmode, 0u, out_buf, &err)) {
		out_buf->len = saved_len;
		if (out_buf->data)
			out_buf->data[saved_len] = '\0';
		json_set_tls_err(err, NULL);
		return err;
	}
	out_buf->data[out_buf->len] = '\0';
	return J2S_OK;
}

char *j2s_json_print(const j2s_json_t *node, bool pretty,
		     j2s_float_mode_t fmode, size_t *out_len)
{
	j2s_buf_t buf;
	j2s_err_t rc;
	char *res;

	if (!node) {
		if (out_len)
			*out_len = 0;
		json_set_tls_err(J2S_ERR_PARAM, NULL);
		return NULL;
	}
	j2s_buf_init_cap(&buf, 256u);
	rc = j2s_json_print_to_buf(node, pretty, fmode, &buf);
	if (rc != J2S_OK) {
		j2s_buf_free(&buf);
		if (out_len)
			*out_len = 0;
		json_set_tls_err(rc, NULL);
		return NULL;
	}
	res = j2s_buf_steal(&buf, out_len);
	if (!res)
		json_set_tls_err(J2S_ERR_NOMEM, NULL);
	return res;
}

/*
 * Build an open-addressed hash index on JSON objects with > 8 members.
 * Duplicate keys obey deterministic RFC 8259 last-key-wins semantics, and
 * collisions are resolved via linear probing with full key_len + memcmp check.
 */
static void obj_ensure_hash_index(j2s_arena_t *arena, j2s_json_t *obj)
{
	uint32_t cap = 16u;
	uint32_t mask;
	j2s_json_slot_t *slots;

	if (!arena || !obj || obj->type != J2S_JSON_OBJ ||
	    obj->v.c.obj_slots || obj->v.c.count <= 8u)
		return;

	while (cap < obj->v.c.count * 2u) {
		if (cap > (1u << 28))
			return;
		cap <<= 1;
	}
	slots = (j2s_json_slot_t *)j2s_arena_alloc(
		arena, (size_t)cap * sizeof(*slots), true);
	if (!slots)
		return;

	mask = cap - 1u;
	for (j2s_json_t *ch = obj->v.c.head; ch; ch = ch->next) {
		uint32_t idx = ch->key_hash & mask;
		for (;;) {
			if (!slots[idx].node) {
				slots[idx].hash = ch->key_hash;
				slots[idx].node = ch;
				break;
			}
			if (slots[idx].hash == ch->key_hash &&
			    slots[idx].node->key_len == ch->key_len &&
			    memcmp(slots[idx].node->key, ch->key,
				   ch->key_len) == 0) {
				/* Duplicate key: last key wins */
				slots[idx].node = ch;
				break;
			}
			idx = (idx + 1u) & mask;
		}
	}
	obj->v.c.index_cap = cap;
	obj->v.c.obj_slots = slots;
}

static void obj_invalidate_index(j2s_json_t *obj)
{
	if (obj && obj->type == J2S_JSON_OBJ) {
		obj->v.c.obj_slots = NULL;
		obj->v.c.index_cap = 0;
	}
}

j2s_json_t *j2s_json_obj_get_hashed(j2s_arena_t *arena, j2s_json_t *obj,
				    const char *key, uint32_t key_len,
				    uint32_t key_hash)
{
	j2s_json_t *found = NULL;

	if (!obj || obj->type != J2S_JSON_OBJ || !key)
		return NULL;

	if (obj->v.c.count > 8u && !obj->v.c.obj_slots && arena)
		obj_ensure_hash_index(arena, obj);

	if (obj->v.c.obj_slots) {
		uint32_t mask = obj->v.c.index_cap - 1u;
		uint32_t idx = key_hash & mask;
		for (;;) {
			j2s_json_slot_t *s = &obj->v.c.obj_slots[idx];
			if (!s->node)
				return NULL;
			if (s->hash == key_hash &&
			    s->node->key_len == key_len &&
			    memcmp(s->node->key, key, key_len) == 0)
				return s->node;
			idx = (idx + 1u) & mask;
		}
	}

	/* Small object (<= 8 children): scan once, last duplicate key wins */
	for (j2s_json_t *ch = obj->v.c.head; ch; ch = ch->next) {
		if (ch->key_hash == key_hash && ch->key_len == key_len &&
		    memcmp(ch->key, key, key_len) == 0)
			found = ch;
	}
	return found;
}

j2s_json_t *j2s_json_obj_get(j2s_arena_t *arena, j2s_json_t *obj,
			     const char *key)
{
	size_t len;

	if (!key)
		return NULL;
	len = strlen(key);
	if (len >= UINT32_MAX)
		return NULL;
	return j2s_json_obj_get_hashed(arena, obj, key, (uint32_t)len,
				       j2s_fnv1a32(key, len));
}

j2s_json_t *j2s_json_arr_get(j2s_arena_t *arena, j2s_json_t *arr, uint32_t idx)
{
	if (!arr || arr->type != J2S_JSON_ARR || idx >= arr->v.c.count)
		return NULL;

	if (arr->v.c.count > 8u && !arr->v.c.arr_items && arena) {
		j2s_json_t **items = (j2s_json_t **)j2s_arena_alloc(
			arena, (size_t)arr->v.c.count * sizeof(*items), false);
		if (items) {
			uint32_t k = 0;
			for (j2s_json_t *ch = arr->v.c.head; ch; ch = ch->next)
				items[k++] = ch;
			arr->v.c.arr_items = items;
		}
	}
	if (arr->v.c.arr_items)
		return arr->v.c.arr_items[idx];

	j2s_json_t *ch = arr->v.c.head;
	for (uint32_t i = 0; i < idx && ch; i++)
		ch = ch->next;
	return ch;
}

j2s_json_t *j2s_json_create_standalone(j2s_json_type_t type)
{
	j2s_arena_t *arena = j2s_arena_create(1024u);
	j2s_json_t *root;

	if (!arena)
		return NULL;
	root = j2s_json_new_node(arena, type);
	if (!root) {
		j2s_arena_destroy(arena);
		return NULL;
	}
	root->owned_arena = arena;
	root->owns_arena = true;
	return root;
}

j2s_json_t *j2s_json_new_node(j2s_arena_t *arena, j2s_json_type_t type)
{
	j2s_json_t *n = (j2s_json_t *)j2s_arena_alloc(arena, sizeof(*n), true);

	if (n) {
		n->type = type;
		n->owned_arena = arena;
		n->owns_arena = false;
	}
	return n;
}

j2s_json_t *j2s_json_new_str(j2s_arena_t *arena, const char *s, size_t len)
{
	j2s_json_t *n = j2s_json_new_node(arena, J2S_JSON_STR);

	if (!n)
		return NULL;
	if (!j2s_json_set_str(arena, n, s, len))
		return NULL;
	return n;
}

j2s_json_t *j2s_json_new_bool(j2s_arena_t *arena, bool val)
{
	j2s_json_t *n = j2s_json_new_node(arena, J2S_JSON_BOOL);

	if (n)
		n->v.b = val;
	return n;
}

j2s_json_t *j2s_json_new_i64(j2s_arena_t *arena, int64_t val)
{
	j2s_json_t *n = j2s_json_new_node(arena, J2S_JSON_NUM);

	if (n)
		j2s_json_set_i64(n, val);
	return n;
}

j2s_json_t *j2s_json_new_u64(j2s_arena_t *arena, uint64_t val)
{
	j2s_json_t *n = j2s_json_new_node(arena, J2S_JSON_NUM);

	if (n)
		j2s_json_set_u64(n, val);
	return n;
}

j2s_json_t *j2s_json_new_f64(j2s_arena_t *arena, double val)
{
	j2s_json_t *n = j2s_json_new_node(arena, J2S_JSON_NUM);

	if (n)
		j2s_json_set_f64(n, val);
	return n;
}

bool j2s_json_arr_append(j2s_json_t *arr, j2s_json_t *item)
{
	if (!arr || arr->type != J2S_JSON_ARR || !item)
		return false;
	item->next = NULL;
	if (arr->v.c.tail)
		arr->v.c.tail->next = item;
	else
		arr->v.c.head = item;
	arr->v.c.tail = item;
	arr->v.c.count++;
	arr->v.c.arr_items = NULL;
	return true;
}

bool j2s_json_obj_add(j2s_arena_t *arena, j2s_json_t *obj, const char *key,
		      size_t key_len, j2s_json_t *item)
{
	char *kcopy;

	if (!arena || !obj || obj->type != J2S_JSON_OBJ || !key || !item)
		return false;
	if (key_len >= UINT32_MAX)
		return false;
	kcopy = (char *)j2s_arena_alloc(arena, key_len + 1u, false);
	if (!kcopy)
		return false;
	memcpy(kcopy, key, key_len);
	kcopy[key_len] = '\0';

	item->key = kcopy;
	item->key_len = (uint32_t)key_len;
	item->key_hash = j2s_fnv1a32(kcopy, key_len);
	item->next = NULL;

	if (key_len > 0u && kcopy[0] == '@')
		obj->has_at_key = true;

	if (obj->v.c.tail)
		obj->v.c.tail->next = item;
	else
		obj->v.c.head = item;
	obj->v.c.tail = item;
	obj->v.c.count++;
	obj_invalidate_index(obj);
	return true;
}

bool j2s_json_obj_detach(j2s_json_t *obj, j2s_json_t *target)
{
	j2s_json_t *prev = NULL;

	if (!obj || obj->type != J2S_JSON_OBJ || !target)
		return false;

	for (j2s_json_t *cur = obj->v.c.head; cur; prev = cur, cur = cur->next) {
		if (cur != target)
			continue;
		if (prev)
			prev->next = cur->next;
		else
			obj->v.c.head = cur->next;
		if (obj->v.c.tail == cur)
			obj->v.c.tail = prev;
		cur->next = NULL;
		if (obj->v.c.count > 0)
			obj->v.c.count--;
		obj_invalidate_index(obj);
		return true;
	}
	return false;
}

bool j2s_json_obj_replace(j2s_arena_t *arena, j2s_json_t *obj, const char *key,
			  j2s_json_t *replacement)
{
	size_t key_len;
	uint32_t key_hash;
	j2s_json_t *prev = NULL;
	j2s_json_t *target = NULL, *target_prev = NULL;

	if (!arena || !obj || obj->type != J2S_JSON_OBJ || !key || !replacement)
		return false;

	key_len = strlen(key);
	if (key_len >= UINT32_MAX)
		return false;
	key_hash = j2s_fnv1a32(key, key_len);

	for (j2s_json_t *cur = obj->v.c.head; cur; prev = cur, cur = cur->next) {
		if (cur->key_hash == key_hash && cur->key_len == key_len &&
		    memcmp(cur->key, key, key_len) == 0) {
			target = cur;
			target_prev = prev;
		}
	}
	if (!target)
		return j2s_json_obj_add(arena, obj, key, key_len, replacement);

	replacement->key = target->key;
	replacement->key_len = target->key_len;
	replacement->key_hash = target->key_hash;
	replacement->next = target->next;

	if (target_prev)
		target_prev->next = replacement;
	else
		obj->v.c.head = replacement;
	if (obj->v.c.tail == target)
		obj->v.c.tail = replacement;
	target->next = NULL;

	/* Update hash index slot in place instead of invalidating the table */
	if (obj->v.c.obj_slots && obj->v.c.index_cap > 0u) {
		uint32_t mask = obj->v.c.index_cap - 1u;
		uint32_t idx = key_hash & mask;
		bool updated = false;
		for (;;) {
			j2s_json_slot_t *s = &obj->v.c.obj_slots[idx];
			if (!s->node)
				break;
			if (s->hash == key_hash &&
			    s->node->key_len == key_len &&
			    memcmp(s->node->key, key, key_len) == 0) {
				s->node = replacement;
				updated = true;
				break;
			}
			idx = (idx + 1u) & mask;
		}
		if (!updated)
			obj_invalidate_index(obj);
	}
	return true;
}

bool j2s_json_set_str(j2s_arena_t *arena, j2s_json_t *node, const char *s,
		      size_t len)
{
	char *copy;

	if (!arena || !node)
		return false;
	if (!s) {
		s = "";
		len = 0;
	}
	if (len == SIZE_MAX)
		return false;
	copy = (char *)j2s_arena_alloc(arena, len + 1u, false);
	if (!copy)
		return false;
	if (len)
		memcpy(copy, s, len);
	copy[len] = '\0';

	node->type = J2S_JSON_STR;
	node->v.s.ptr = copy;
	node->v.s.len = len;
	return true;
}

void j2s_json_set_bool(j2s_json_t *node, bool val)
{
	if (!node)
		return;
	node->type = J2S_JSON_BOOL;
	node->v.b = val;
}

void j2s_json_set_i64(j2s_json_t *node, int64_t val)
{
	if (!node)
		return;
	node->type = J2S_JSON_NUM;
	node->num_kind = J2S_NUM_I64;
	node->v.i64 = val;
}

void j2s_json_set_u64(j2s_json_t *node, uint64_t val)
{
	if (!node)
		return;
	node->type = J2S_JSON_NUM;
	node->num_kind = J2S_NUM_U64;
	node->v.u64 = val;
}

void j2s_json_set_f64(j2s_json_t *node, double val)
{
	if (!node)
		return;
	node->type = J2S_JSON_NUM;
	node->num_kind = J2S_NUM_F64;
	node->v.f64 = val;
}
