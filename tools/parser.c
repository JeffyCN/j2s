/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */

#include "common.h"

#include <ctype.h>
#include <stdarg.h>

/* Intrusive doubly-linked list for parser AST nodes */
typedef struct j2s_list {
	void *data;
	struct j2s_list *next;
	struct j2s_list *prev;
} j2s_list;

static void j2s_list_init(j2s_list *head)
{
	head->prev = head;
	head->next = head;
	head->data = NULL;
}

static void j2s_list_add(j2s_list *head, void *data)
{
	j2s_list *entry = (j2s_list *)malloc(sizeof(*entry));
	DASSERT(entry != NULL, exit(1));

	entry->data = data;
	entry->prev = head->prev;
	entry->next = head;
	head->prev->next = entry;
	head->prev = entry;
}

static void j2s_list_free_all(j2s_list *head, bool free_data)
{
	j2s_list *cur = head->next;

	while (cur != head) {
		j2s_list *next = cur->next;
		if (free_data)
			free(cur->data);
		free(cur);
		cur = next;
	}
	j2s_list_init(head);
}

#define J2S_MAX_NESTED_ANON 64

enum {
	J2S_ANON_STRUCT = 1,
	J2S_ANON_UNION = 2,
};

enum {
	PARSER_LONG_NONE = 0,
	PARSER_LONG_SIGNED = 1,
	PARSER_LONG_UNSIGNED = 2,
};

typedef struct {
	char name[J2S_MAX_NAME];
	char base_type[J2S_MAX_NAME];
	char array_dims[J2S_MAX_NAME];
	uint32_t flags;
} parser_typedef_t;

typedef struct {
	int id;
	char name[J2S_MAX_NAME];
	char expr[J2S_MAX_NAME];
	int line;
} parser_enum_val_t;

typedef struct {
	int id;
	char name[J2S_MAX_NAME];
	j2s_list values;
	int value_id;
	int num_value;
	int line;
} parser_enum_t;

typedef struct {
	int id;
	char name[J2S_MAX_NAME];
	j2s_list child;
	int child_id;
	int line;
} parser_struct_t;

typedef struct parser_obj {
	int id;
	char name[J2S_MAX_NAME];
	char type_name[J2S_MAX_NAME];
	char array_dims[J2S_MAX_NAME];
	j2s_type type;
	uint8_t long_kind;
	uint32_t flags;
	char *desc;

	struct parser_obj *next;
	parser_struct_t *parent;
	parser_struct_t *struct_obj;
	parser_enum_t *enum_obj;
	struct parser_obj *len_obj;

	int line;
	int col;
} parser_obj_t;

typedef struct {
	j2s_list structs;
	j2s_list enums;
	j2s_list objs;
	j2s_list typedefs;

	int num_enum_value;
	int num_struct;
	int num_enum;
	int num_obj;

	int depth;
	int extern_c_depth;
	int nested_depth;
	uint8_t nested_kind[J2S_MAX_NESTED_ANON];

	int comment_start_line;
	int block_start_line;

	bool pending_bool;
	bool pending_enum;
	bool pending_struct;
	bool pending_comment;

	parser_struct_t *struct_obj;
	parser_enum_t *enum_obj;
	parser_struct_t *root_struct;
	char *desc;

	const char *filename;
	FILE *fp;
	int line;
} parser_ctx_t;

static const char *const g_type_macro_names[] = {
	[J2S_TYPE_INT_8]   = "J2S_TYPE_INT_8",
	[J2S_TYPE_UINT_8]  = "J2S_TYPE_UINT_8",
	[J2S_TYPE_INT_16]  = "J2S_TYPE_INT_16",
	[J2S_TYPE_UINT_16] = "J2S_TYPE_UINT_16",
	[J2S_TYPE_INT_32]  = "J2S_TYPE_INT_32",
	[J2S_TYPE_UINT_32] = "J2S_TYPE_UINT_32",
	[J2S_TYPE_INT_64]  = "J2S_TYPE_INT_64",
	[J2S_TYPE_UINT_64] = "J2S_TYPE_UINT_64",
	[J2S_TYPE_FLOAT]   = "J2S_TYPE_FLOAT",
	[J2S_TYPE_DOUBLE]  = "J2S_TYPE_DOUBLE",
	[J2S_TYPE_STRING]  = "J2S_TYPE_STRING",
	[J2S_TYPE_STRUCT]  = "J2S_TYPE_STRUCT",
	[J2S_TYPE_BOOL]    = "J2S_TYPE_BOOL",
};

static void parser_die(const parser_ctx_t *ctx, int line, int col,
		       const char *fmt, ...)
{
	va_list ap;
	const char *fn = (ctx && ctx->filename) ? ctx->filename : "<input>";

	fprintf(stderr, "%s:%d:%d: error: ", fn, line > 0 ? line : 1,
		col > 0 ? col : 1);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	exit(1);
}

static inline bool is_c_ident_start(unsigned char c)
{
	return isalpha(c) != 0 || c == '_';
}

static inline bool is_c_ident_char(unsigned char c)
{
	return isalnum(c) != 0 || c == '_';
}

static inline bool is_ws_char(unsigned char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline bool is_trim_char(unsigned char c)
{
	return c == '\t' || c == ' ' || c == ',' || c == ';' || c == '\n' ||
	       c == '\r';
}

static void strip_ws(char **buf, bool strip_tails)
{
	size_t len;

	if (!buf || !*buf)
		return;
	while (**buf != '\0' && is_ws_char((unsigned char)**buf))
		(*buf)++;
	if (!strip_tails)
		return;

	len = strlen(*buf);
	while (len > 0 && is_ws_char((unsigned char)(*buf)[len - 1u]))
		(*buf)[--len] = '\0';
}

static void strip_spaces(char **buf, bool strip_tails)
{
	size_t len;

	if (!buf || !*buf)
		return;
	while (**buf != '\0' && is_trim_char((unsigned char)**buf))
		(*buf)++;
	if (!strip_tails)
		return;

	len = strlen(*buf);
	while (len > 0 && is_trim_char((unsigned char)(*buf)[len - 1u]))
		(*buf)[--len] = '\0';
}

static void copy_ident(const parser_ctx_t *ctx, int line, int col, char *dst,
		       size_t cap, const char *src, const char *kind)
{
	size_t len = strlen(src);

	if (len == 0)
		parser_die(ctx, line, col, "empty %s identifier", kind);
	if (len >= cap)
		parser_die(ctx, line, col,
			   "%s identifier '%s' exceeds %zu bytes", kind, src,
			   cap - 1u);
	if (!is_c_ident_start((unsigned char)src[0]))
		parser_die(ctx, line, col, "invalid %s identifier '%s'", kind,
			   src);
	for (size_t i = 1u; i < len; i++) {
		if (!is_c_ident_char((unsigned char)src[i]))
			parser_die(ctx, line, col, "invalid %s identifier '%s'",
				   kind, src);
	}
	memcpy(dst, src, len + 1u);
}

static void copy_type_name(const parser_ctx_t *ctx, int line, int col,
			   char *dst, size_t cap, const char *src)
{
	size_t len = strlen(src);

	if (len == 0)
		parser_die(ctx, line, col, "empty member type identifier");
	if (len >= cap)
		parser_die(ctx, line, col,
			   "member type identifier '%s' exceeds %zu bytes",
			   src, cap - 1u);
	memcpy(dst, src, len + 1u);
}

/* Collapse whitespace runs and drop standalone const/volatile qualifiers */
static void normalize_type_spec(const parser_ctx_t *ctx, int line, int col,
				char *dst, size_t cap, const char *src)
{
	const char *p = src;
	size_t out = 0;

	while (*p != '\0') {
		const char *tok;
		size_t tlen;

		while (*p != '\0' && is_ws_char((unsigned char)*p))
			p++;
		if (*p == '\0')
			break;
		tok = p;
		while (*p != '\0' && !is_ws_char((unsigned char)*p))
			p++;
		tlen = (size_t)(p - tok);

		if ((tlen == 5u && strncmp(tok, "const", 5u) == 0) ||
		    (tlen == 8u && strncmp(tok, "volatile", 8u) == 0))
			continue;

		if (out > 0) {
			if (out + 1u >= cap)
				parser_die(ctx, line, col,
					   "member type '%s' exceeds %zu bytes",
					   src, cap - 1u);
			dst[out++] = ' ';
		}
		if (out + tlen >= cap)
			parser_die(ctx, line, col,
				   "member type '%s' exceeds %zu bytes", src,
				   cap - 1u);
		memcpy(dst + out, tok, tlen);
		out += tlen;
	}
	dst[out] = '\0';
}

/* Strip any balanced __attribute__((...)) clauses from s in place */
static void strip_gcc_attributes(char *s)
{
	char *p;

	while ((p = strstr(s, "__attribute__")) != NULL) {
		char *q = p + strlen("__attribute__");
		char *before = p;
		int pdepth = 0;

		if (p != s && is_c_ident_char((unsigned char)p[-1]))
			break;
		while (*q != '\0' && is_ws_char((unsigned char)*q))
			q++;
		if (*q != '(')
			break;
		while (*q != '\0') {
			if (*q == '(')
				pdepth++;
			else if (*q == ')') {
				pdepth--;
				if (pdepth == 0) {
					q++;
					break;
				}
			}
			q++;
		}
		if (pdepth != 0)
			break;

		/* Replace clause with a single space to keep neighbors distinct */
		if (before > s && is_ws_char((unsigned char)before[-1])) {
			while (*q != '\0' && is_ws_char((unsigned char)*q))
				q++;
			memmove(before, q, strlen(q) + 1u);
		} else {
			*before = ' ';
			memmove(before + 1, q, strlen(q) + 1u);
		}
	}
}

static uint32_t fnv1a_update(uint32_t h, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;

	for (size_t i = 0; i < len; i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

static uint8_t classify_long_kind(const char *type)
{
	if (!strcmp(type, "long") || !strcmp(type, "long int") ||
	    !strcmp(type, "signed long") || !strcmp(type, "signed long int"))
		return PARSER_LONG_SIGNED;
	if (!strcmp(type, "unsigned long") ||
	    !strcmp(type, "unsigned long int"))
		return PARSER_LONG_UNSIGNED;
	return PARSER_LONG_NONE;
}

static j2s_type classify_c_type(const char *type, uint32_t flags)
{
	if (!strcmp(type, "char") &&
	    (flags & (J2S_FLAG_ARRAY | J2S_FLAG_POINTER)))
		return J2S_TYPE_STRING;
	if (!strcmp(type, "bool") || !strcmp(type, "_Bool"))
		return J2S_TYPE_BOOL;
	if (!strcmp(type, "char") || !strcmp(type, "signed char") ||
	    !strcmp(type, "int8_t"))
		return J2S_TYPE_INT_8;
	if (!strcmp(type, "unsigned char") || !strcmp(type, "uint8_t"))
		return J2S_TYPE_UINT_8;
	if (!strcmp(type, "short") || !strcmp(type, "short int") ||
	    !strcmp(type, "signed short") ||
	    !strcmp(type, "signed short int") || !strcmp(type, "int16_t"))
		return J2S_TYPE_INT_16;
	if (!strcmp(type, "unsigned short") ||
	    !strcmp(type, "unsigned short int") || !strcmp(type, "uint16_t"))
		return J2S_TYPE_UINT_16;
	if (!strcmp(type, "int") || !strcmp(type, "signed") ||
	    !strcmp(type, "signed int") || !strcmp(type, "int32_t"))
		return J2S_TYPE_INT_32;
	if (!strcmp(type, "unsigned") || !strcmp(type, "unsigned int") ||
	    !strcmp(type, "uint32_t"))
		return J2S_TYPE_UINT_32;
	if (!strcmp(type, "long") || !strcmp(type, "long int") ||
	    !strcmp(type, "signed long") || !strcmp(type, "signed long int") ||
	    !strcmp(type, "long long") || !strcmp(type, "long long int") ||
	    !strcmp(type, "signed long long") ||
	    !strcmp(type, "signed long long int") || !strcmp(type, "int64_t"))
		return J2S_TYPE_INT_64;
	if (!strcmp(type, "unsigned long") ||
	    !strcmp(type, "unsigned long int") ||
	    !strcmp(type, "unsigned long long") ||
	    !strcmp(type, "unsigned long long int") ||
	    !strcmp(type, "uint64_t"))
		return J2S_TYPE_UINT_64;
	if (!strcmp(type, "float"))
		return J2S_TYPE_FLOAT;
	if (!strcmp(type, "double"))
		return J2S_TYPE_DOUBLE;

	return J2S_TYPE_STRUCT;
}

static int parse_desc_prefix(char **buf, const char *pattern)
{
	size_t plen;

	if (!buf || !*buf || !pattern)
		return -1;
	strip_ws(buf, false);
	plen = strlen(pattern);
	if (strncmp(*buf, pattern, plen) == 0) {
		*buf += plen;
		strip_ws(buf, false);
		return 0;
	}
	return -1;
}

/* Match two whitespace-separated keywords with word boundary check */
static int match_keyword_pair(char **buf, const char *kw1, const char *kw2)
{
	char *p;
	size_t l1 = strlen(kw1);
	size_t l2 = strlen(kw2);

	if (!buf || !*buf)
		return -1;
	p = *buf;
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (strncmp(p, kw1, l1) != 0)
		return -1;
	p += l1;
	if (!is_ws_char((unsigned char)*p))
		return -1;
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (strncmp(p, kw2, l2) != 0)
		return -1;
	p += l2;
	if (*p != '\0' && is_c_ident_char((unsigned char)*p))
		return -1;
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	*buf = p;
	return 0;
}

/* Match keyword followed by optional whitespace and '{' (or optional tag + '{') */
static bool match_scoped_agg(const char *s, const char *kw, char *tag_out,
			     size_t tag_cap)
{
	size_t kwlen = strlen(kw);
	const char *p = s;
	const char *tag_start;
	size_t tlen;

	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (strncmp(p, kw, kwlen) != 0)
		return false;
	p += kwlen;
	if (*p != '{' && !is_ws_char((unsigned char)*p))
		return false;
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (*p == '{') {
		if (tag_out && tag_cap > 0)
			tag_out[0] = '\0';
		return true;
	}
	tag_start = p;
	while (*p != '\0' && !is_ws_char((unsigned char)*p) && *p != '{')
		p++;
	tlen = (size_t)(p - tag_start);
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (*p != '{' || tlen == 0)
		return false;
	if (tag_out && tag_cap > 0) {
		size_t n = tlen < tag_cap - 1u ? tlen : tag_cap - 1u;
		memcpy(tag_out, tag_start, n);
		tag_out[n] = '\0';
	}
	return true;
}

static bool match_extern_c_open(const char *s)
{
	const char *p = s;

	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (strncmp(p, "extern", 6u) != 0)
		return false;
	p += 6u;
	if (!is_ws_char((unsigned char)*p))
		return false;
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (strncmp(p, "\"C\"", 3u) != 0)
		return false;
	p += 3u;
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	if (*p != '{')
		return false;
	p++;
	while (*p != '\0' && is_ws_char((unsigned char)*p))
		p++;
	return *p == '\0';
}

static parser_struct_t *find_struct_by_name(j2s_list *head, const char *name)
{
	for (j2s_list *e = head->next; e != head; e = e->next) {
		parser_struct_t *st = (parser_struct_t *)e->data;
		if (strcmp(st->name, name) == 0)
			return st;
	}
	return NULL;
}

static parser_enum_t *find_enum_by_name(j2s_list *head, const char *name)
{
	for (j2s_list *e = head->next; e != head; e = e->next) {
		parser_enum_t *en = (parser_enum_t *)e->data;
		if (strcmp(en->name, name) == 0)
			return en;
	}
	return NULL;
}

static parser_obj_t *find_child_by_name(j2s_list *head, const char *name)
{
	for (j2s_list *e = head->next; e != head; e = e->next) {
		parser_obj_t *o = (parser_obj_t *)e->data;
		if (strcmp(o->name, name) == 0)
			return o;
	}
	return NULL;
}

static parser_enum_val_t *find_enum_val_by_name(j2s_list *head,
						const char *name)
{
	for (j2s_list *e = head->next; e != head; e = e->next) {
		parser_enum_val_t *ev = (parser_enum_val_t *)e->data;
		if (strcmp(ev->name, name) == 0)
			return ev;
	}
	return NULL;
}

static parser_typedef_t *find_typedef_by_name(j2s_list *head, const char *name)
{
	for (j2s_list *e = head->next; e != head; e = e->next) {
		parser_typedef_t *td = (parser_typedef_t *)e->data;
		if (strcmp(td->name, name) == 0)
			return td;
	}
	return NULL;
}

static bool is_valid_c_ident(const char *s)
{
	size_t len = strlen(s);

	if (len == 0 || len >= J2S_MAX_NAME)
		return false;
	if (!is_c_ident_start((unsigned char)s[0]))
		return false;
	for (size_t i = 1u; i < len; i++) {
		if (!is_c_ident_char((unsigned char)s[i]))
			return false;
	}
	return true;
}

/*
 * Parse file-scope non-struct/enum typedefs such as:
 *   typedef int my_int_t;
 *   typedef int row4_t[4];
 *   typedef int (*array_ptr_int)[2];
 *   typedef char *str_t;
 * Unrecognized forms (e.g. function-pointer typedefs) are ignored safely.
 */
static void parse_file_typedef(parser_ctx_t *ctx, char *body, int col)
{
	char work[MAX_LINE];
	char norm_base[J2S_MAX_NAME];
	char array_dims[J2S_MAX_NAME];
	uint32_t flags = 0;
	char *p, *lp;
	char alias[J2S_MAX_NAME];
	size_t blen;
	parser_typedef_t *td;

	array_dims[0] = '\0';
	alias[0] = '\0';
	blen = strlen(body);
	if (blen >= sizeof(work))
		return;
	memcpy(work, body, blen + 1u);
	strip_gcc_attributes(work);
	p = work;
	strip_ws(&p, true);
	blen = strlen(p);
	while (blen > 0 && p[blen - 1u] == ';')
		p[--blen] = '\0';
	strip_ws(&p, true);
	if (p[0] == '\0')
		return;
	if (strncmp(p, "union", 5u) == 0 && is_ws_char((unsigned char)p[5]))
		return;

	/* Row-pointer typedef: <base_type> (* <alias>)[<dim>] */
	lp = strchr(p, '(');
	if (lp) {
		char *rp = strchr(lp + 1, ')');
		char *inner, *after, *lb, *rb, *dtext;
		size_t dlen;

		if (!rp)
			return;
		*lp = '\0';
		*rp = '\0';
		inner = lp + 1;
		after = rp + 1;
		strip_ws(&inner, true);
		if (inner[0] != '*')
			return;
		inner++;
		strip_ws(&inner, true);
		if (!is_valid_c_ident(inner))
			return;
		memcpy(alias, inner, strlen(inner) + 1u);

		strip_ws(&after, true);
		if (after[0] != '[')
			return;
		lb = after;
		rb = strchr(lb + 1, ']');
		if (!rb)
			return;
		/* Only 1D row-pointer typedefs (no second '[' or '(') */
		{
			char *rest = rb + 1;
			strip_ws(&rest, true);
			if (rest[0] != '\0')
				return;
		}
		*rb = '\0';
		dtext = lb + 1;
		strip_ws(&dtext, true);
		if (dtext[0] == '\0')
			return;
		dlen = strlen(dtext);
		if (dlen + 2u >= sizeof(array_dims))
			return;
		array_dims[0] = '[';
		memcpy(array_dims + 1u, dtext, dlen);
		array_dims[dlen + 1u] = ']';
		array_dims[dlen + 2u] = '\0';

		strip_ws(&p, true);
		if (p[0] == '\0')
			return;
		normalize_type_spec(ctx, ctx->line, col, norm_base,
				    sizeof(norm_base), p);
		if (norm_base[0] == '\0')
			return;
		flags = J2S_FLAG_ARRAY_POINTER;
	} else {
		char *ptr, *type_s, *name_s;

		if (strchr(p, ')') != NULL || strchr(p, ',') != NULL)
			return;

		for (int dim = 0; dim < 3; dim++) {
			char *lb = strrchr(p, '[');
			char *rb, *dtext;
			size_t dlen, cur_len;

			if (!lb)
				break;
			if (dim >= 2)
				return;
			rb = strchr(lb + 1, ']');
			if (!rb)
				return;
			*rb = '\0';
			dtext = lb + 1;
			strip_ws(&dtext, true);
			if (dtext[0] == '\0')
				return;
			dlen = strlen(dtext);
			cur_len = strlen(array_dims);
			if (cur_len + dlen + 2u < sizeof(array_dims)) {
				memmove(array_dims + dlen + 2u, array_dims,
					cur_len + 1u);
				array_dims[0] = '[';
				memcpy(array_dims + 1u, dtext, dlen);
				array_dims[dlen + 1u] = ']';
			}
			*lb = '\0';
			if (dim == 0)
				flags |= J2S_FLAG_ARRAY;
			else
				flags |= J2S_FLAG_DEP_ARRAY;
		}

		ptr = strrchr(p, '*');
		if (ptr) {
			*ptr = ' ';
			flags |= J2S_FLAG_POINTER;
			ptr = strrchr(p, '*');
			if (ptr) {
				*ptr = ' ';
				flags |= J2S_FLAG_DEP_POINTER;
				if (strrchr(p, '*') != NULL)
					return;
			}
		}

		if ((flags & J2S_FLAG_DEP_ARRAY) && (flags & J2S_FLAG_POINTER))
			parser_die(ctx, ctx->line, col,
				   "2D array of pointers is unsupported");
		if ((flags & J2S_FLAG_DEP_POINTER) && (flags & J2S_FLAG_ARRAY))
			parser_die(ctx, ctx->line, col,
				   "array of double pointers is unsupported");

		strip_ws(&p, true);
		ptr = strrchr(p, ' ');
		if (!ptr)
			ptr = strrchr(p, '\t');
		if (!ptr)
			return;
		*ptr = '\0';
		type_s = p;
		name_s = ptr + 1;
		strip_ws(&type_s, true);
		strip_ws(&name_s, true);
		if (!is_valid_c_ident(name_s))
			return;
		memcpy(alias, name_s, strlen(name_s) + 1u);
		normalize_type_spec(ctx, ctx->line, col, norm_base,
				    sizeof(norm_base), type_s);
		if (norm_base[0] == '\0')
			return;
	}

	td = find_typedef_by_name(&ctx->typedefs, alias);
	if (!td) {
		td = (parser_typedef_t *)calloc(1u, sizeof(*td));
		DASSERT(td != NULL, exit(1));
		memcpy(td->name, alias, strlen(alias) + 1u);
		j2s_list_add(&ctx->typedefs, td);
	}
	memcpy(td->base_type, norm_base, strlen(norm_base) + 1u);
	memcpy(td->array_dims, array_dims, strlen(array_dims) + 1u);
	td->flags = flags;
}

static void handle_comment(parser_ctx_t *ctx, char *buf, bool strip_stars)
{
	size_t old_len, add_len, total;
	char *nbuf;

	if (strip_stars) {
		strip_ws(&buf, true);
		while (*buf == '*')
			buf++;
	}
	strip_ws(&buf, true);
	DBG("comment: %s\n", buf);

	if (!ctx->struct_obj)
		return;
	if (parse_desc_prefix(&buf, J2S_DESC_MAGIC) < 0)
		return;

	old_len = ctx->desc ? strlen(ctx->desc) : 0u;
	add_len = strlen(buf);
	total = old_len + (old_len ? 2u : 0u) + add_len + 1u;

	nbuf = (char *)realloc(ctx->desc, total);
	if (!nbuf)
		parser_die(ctx, ctx->line, 1, "out of memory for @desc");
	if (old_len == 0) {
		memcpy(nbuf, buf, add_len + 1u);
	} else {
		nbuf[old_len] = ',';
		nbuf[old_len + 1u] = ' ';
		memcpy(nbuf + old_len + 2u, buf, add_len + 1u);
	}
	ctx->desc = nbuf;
	DBG("new desc: %s\n", ctx->desc);
}

static void update_ignored_brace_depth(parser_ctx_t *ctx, const char *s)
{
	bool in_squote = false;
	bool in_dquote = false;

	for (const char *bp = s; *bp != '\0'; bp++) {
		if ((in_squote || in_dquote) && *bp == '\\' && bp[1] != '\0') {
			bp++;
			continue;
		}
		if (!in_dquote && *bp == '\'') {
			in_squote = !in_squote;
			continue;
		}
		if (!in_squote && *bp == '"') {
			in_dquote = !in_dquote;
			continue;
		}
		if (in_squote || in_dquote)
			continue;
		if (*bp == '{')
			ctx->depth++;
		else if (*bp == '}' && ctx->depth > 0)
			ctx->depth--;
	}
}

/* Return true if s contains any non-comment, non-whitespace token */
static bool has_code_after(const char *s)
{
	const char *p = s;

	while (*p != '\0') {
		if (is_ws_char((unsigned char)*p)) {
			p++;
			continue;
		}
		if (p[0] == '/' && p[1] == '/')
			return false;
		if (p[0] == '/' && p[1] == '*') {
			const char *end = strstr(p + 2, "*/");
			if (!end)
				return false;
			p = end + 2;
			continue;
		}
		return true;
	}
	return false;
}

/*
 * Find statement boundary outside comments.
 * Returns pointer to split position in s (start of next statement), or NULL.
 * When in_enum is true, splits right BEFORE '}' if non-whitespace precedes it.
 */
static char *find_stmt_split(char *s, bool in_enum)
{
	char *p = s;
	bool saw_code = false;

	while (*p != '\0') {
		if (p[0] == '/' && p[1] == '/')
			return NULL;
		if (p[0] == '/' && p[1] == '*') {
			char *end = strstr(p + 2, "*/");
			if (!end)
				return NULL;
			p = end + 2;
			continue;
		}
		if (in_enum && *p == '}' && saw_code)
			return p;
		if (*p == ';' || *p == '{') {
			char *after = p + 1;
			if (has_code_after(after))
				return after;
			return NULL;
		}
		if (!is_ws_char((unsigned char)*p))
			saw_code = true;
		p++;
	}
	return NULL;
}

/* Strip all comments from buf in place, invoking handle_comment() */
static bool strip_line_comments(parser_ctx_t *ctx, char *buf)
{
	char *scan = buf;

	for (;;) {
		char *blk = strstr(scan, "/*");
		char *line = strstr(scan, "//");

		if (line && (!blk || line < blk)) {
			*line = '\0';
			handle_comment(ctx, line + 2, false);
			break;
		}
		if (!blk)
			break;

		{
			char *start = blk + 2;
			char *end = strstr(start, "*/");

			if (end) {
				size_t rest_len;
				bool is_doxygen = (*start == '*');

				*end = '\0';
				handle_comment(ctx, start, is_doxygen);
				end += 2;
				rest_len = strlen(end);
				/* Phase 3 translation: replace block comment with single space */
				*blk = ' ';
				memmove(blk + 1, end, rest_len + 1u);
				scan = blk + 1;
			} else {
				bool is_doxygen = (*start == '*');

				*blk = '\0';
				ctx->pending_comment = true;
				ctx->comment_start_line = ctx->line;
				handle_comment(ctx, start, is_doxygen);
				break;
			}
		}
	}
	return true;
}

static void parse_enum_values(parser_ctx_t *ctx, char *buf, int col)
{
	char *cur = buf;

	while (*cur != '\0') {
		char *comma = NULL;
		int pdepth = 0;
		char *eq;
		char *name;
		char *expr = NULL;
		parser_enum_val_t *ev;

		for (char *p = cur; *p != '\0'; p++) {
			if (*p == '(')
				pdepth++;
			else if (*p == ')' && pdepth > 0)
				pdepth--;
			else if (*p == ',' && pdepth == 0) {
				comma = p;
				break;
			}
		}
		if (comma)
			*comma = '\0';

		strip_ws(&cur, true);
		if (cur[0] == '\0') {
			if (!comma)
				break;
			cur = comma + 1;
			continue;
		}

		name = cur;
		eq = strchr(name, '=');
		if (eq) {
			*eq = '\0';
			expr = eq + 1;
			strip_ws(&expr, true);
		}
		strip_ws(&name, true);
		if (name[0] == '\0') {
			if (!comma)
				break;
			cur = comma + 1;
			continue;
		}

		ev = (parser_enum_val_t *)calloc(1u, sizeof(*ev));
		DASSERT(ev != NULL, exit(1));
		ev->id = ctx->num_enum_value++;
		ev->line = ctx->line;
		copy_ident(ctx, ctx->line, col, ev->name, sizeof(ev->name),
			   name, "enum value");
		if (expr && expr[0] != '\0') {
			size_t elen = strlen(expr);
			if (elen >= sizeof(ev->expr))
				elen = sizeof(ev->expr) - 1u;
			memcpy(ev->expr, expr, elen);
			ev->expr[elen] = '\0';
		}
		j2s_list_add(&ctx->enum_obj->values, ev);
		ctx->enum_obj->num_value++;
		if (ctx->enum_obj->value_id < 0)
			ctx->enum_obj->value_id = ev->id;

		if (!comma)
			break;
		cur = comma + 1;
	}
}

static void parse_line(parser_ctx_t *ctx, char *line_buf)
{
	char pending[MAX_LINE];
	char *buf = line_buf;
	int col_base = 0;

	/* 1. Active multiline block comment */
	if (ctx->pending_comment) {
		char *end = strstr(buf, "*/");
		if (end) {
			*end = '\0';
			handle_comment(ctx, buf, true);
			buf = end + 2;
			col_base = (int)(buf - line_buf);
			ctx->pending_comment = false;
		} else {
			handle_comment(ctx, buf, true);
			return;
		}
	}

	/* 2. Iteratively process statements separated by ';', '{', or enum '}' */
	while (buf[0] != '\0') {
		char *split;
		char *raw_end;
		bool had_semi = false;
		bool had_lbrace = false;
		int col = col_base + 1;
		int next_col_base = col_base;
		bool has_pending = false;
		uint32_t flags = 0;
		char norm_type[J2S_MAX_NAME];
		char array_dims[J2S_MAX_NAME];
		char *ptr, *type, *name;
		parser_obj_t *obj;

		array_dims[0] = '\0';
		pending[0] = '\0';

		strip_ws(&buf, true);
		if (buf[0] == '\0')
			break;

		/* Skip preprocessor directives */
		if (buf[0] == '#')
			break;

		split = find_stmt_split(buf, ctx->enum_obj != NULL);
		if (split) {
			size_t plen = strlen(split);
			if (plen >= sizeof(pending))
				parser_die(ctx, ctx->line, col,
					   "statement exceeds %d bytes",
					   MAX_LINE - 1);
			memcpy(pending, split, plen + 1u);
			next_col_base = col_base + (int)(split - buf);
			*split = '\0';
			has_pending = true;
		}

		strip_line_comments(ctx, buf);
		strip_ws(&buf, true);
		if (buf[0] == '\0')
			goto next_stmt;

		raw_end = buf + strlen(buf) - 1u;
		if (*raw_end == ';')
			had_semi = true;
		if (strchr(buf, '{') != NULL)
			had_lbrace = true;

		/* Skip preprocessor directives exposed after comment strip */
		if (buf[0] == '#')
			goto next_stmt;

		/* 3. Enum definitions */
		if (match_keyword_pair(&buf, "typedef", "enum") == 0) {
			if (ctx->struct_obj || ctx->enum_obj ||
			    ctx->pending_enum || ctx->pending_struct ||
			    ctx->depth != 0)
				parser_die(ctx, ctx->line, col,
					   "unexpected nested 'typedef enum'");
			ctx->pending_enum = true;
		}

		if (ctx->pending_enum) {
			if (!had_lbrace) {
				if (had_semi)
					ctx->pending_enum = false;
				goto next_stmt;
			}
			ctx->depth++;
			ctx->block_start_line = ctx->line;
			ctx->pending_enum = false;
			ctx->enum_obj = (parser_enum_t *)calloc(
				1u, sizeof(*ctx->enum_obj));
			DASSERT(ctx->enum_obj != NULL, exit(1));
			j2s_list_init(&ctx->enum_obj->values);
			ctx->enum_obj->value_id = -1;
			ctx->enum_obj->line = ctx->line;
			goto next_stmt;
		}

		if (ctx->enum_obj) {
			if (buf[0] == '}') {
				char *ename = buf + 1;

				ctx->depth--;
				strip_gcc_attributes(ename);
				strip_spaces(&ename, true);
				copy_ident(ctx, ctx->line, col,
					   ctx->enum_obj->name,
					   sizeof(ctx->enum_obj->name), ename,
					   "enum");
				INFO("adding enum %s\n", ctx->enum_obj->name);
				ctx->enum_obj->id = ctx->num_enum++;
				j2s_list_add(&ctx->enums, ctx->enum_obj);
				ctx->enum_obj = NULL;
				goto next_stmt;
			}

			parse_enum_values(ctx, buf, col);
			goto next_stmt;
		}

		/* 4. Handle extern "C" { ... } wrapper at file scope */
		if (ctx->depth == 0 && !ctx->struct_obj && !ctx->enum_obj &&
		    !ctx->pending_struct && !ctx->pending_enum) {
			if (match_extern_c_open(buf)) {
				ctx->extern_c_depth++;
				goto next_stmt;
			}
			if (buf[0] == '}' && ctx->extern_c_depth > 0) {
				char *tail = buf + 1;
				strip_spaces(&tail, true);
				if (tail[0] == '\0') {
					ctx->extern_c_depth--;
					goto next_stmt;
				}
			}
		}

		/* 5. Struct definitions */
		if (match_keyword_pair(&buf, "typedef", "struct") == 0) {
			if (ctx->depth != 0 || ctx->struct_obj)
				parser_die(ctx, ctx->line, col,
					   "unexpected nested 'typedef struct'");
			ctx->pending_struct = true;
		}

		/* File-scope non-struct/enum typedefs (e.g. array / row-pointer aliases) */
		if (ctx->depth == 0 && !ctx->struct_obj && !ctx->enum_obj &&
		    !ctx->pending_struct && !ctx->pending_enum &&
		    had_semi && !had_lbrace &&
		    strncmp(buf, "typedef", 7u) == 0 &&
		    is_ws_char((unsigned char)buf[7])) {
			parse_file_typedef(ctx, buf + 7, col);
			goto next_stmt;
		}

		if (ctx->depth > 0) {
			if (!ctx->struct_obj) {
				update_ignored_brace_depth(ctx, buf);
				goto next_stmt;
			}
		} else {
			if (!had_lbrace) {
				if (had_semi)
					ctx->pending_struct = false;
				else if (buf[0] == '}')
					parser_die(ctx, ctx->line, col,
						   "unmatched '}'");
				goto next_stmt;
			}
			if (!ctx->pending_struct) {
				ctx->block_start_line = ctx->line;
				update_ignored_brace_depth(ctx, buf);
				goto next_stmt;
			}
			ctx->depth++;
			ctx->block_start_line = ctx->line;
			ctx->pending_struct = false;
			ctx->struct_obj = (parser_struct_t *)calloc(
				1u, sizeof(*ctx->struct_obj));
			DASSERT(ctx->struct_obj != NULL, exit(1));
			j2s_list_init(&ctx->struct_obj->child);
			ctx->struct_obj->child_id = -1;
			ctx->struct_obj->line = ctx->line;
			goto next_stmt;
		}

		/* Anonymous union or nested anonymous struct inside struct */
		{
			char tag[J2S_MAX_NAME];

			if (match_scoped_agg(buf, "union", tag, sizeof(tag))) {
				if (tag[0] != '\0')
					parser_die(ctx, ctx->line, col,
						   "named union '%s' is unsupported",
						   tag);
				if (ctx->nested_depth >= J2S_MAX_NESTED_ANON)
					parser_die(ctx, ctx->line, col,
						   "anonymous nesting too deep");
				ctx->nested_kind[ctx->nested_depth++] =
					J2S_ANON_UNION;
				ctx->depth++;
				goto next_stmt;
			}

			if (match_scoped_agg(buf, "struct", tag, sizeof(tag))) {
				if (tag[0] != '\0')
					parser_die(ctx, ctx->line, col,
						   "nested named struct '%s' is unsupported",
						   tag);
				if (ctx->nested_depth >= J2S_MAX_NESTED_ANON)
					parser_die(ctx, ctx->line, col,
						   "anonymous nesting too deep");
				ctx->nested_kind[ctx->nested_depth++] =
					J2S_ANON_STRUCT;
				ctx->depth++;
				goto next_stmt;
			}
		}

		if (buf[0] == '}') {
			char *tail = buf + 1;

			if (ctx->depth <= 0)
				parser_die(ctx, ctx->line, col,
					   "unmatched '}'");
			ctx->depth--;

			if (ctx->nested_depth > 0) {
				uint8_t kind =
					ctx->nested_kind[--ctx->nested_depth];
				strip_spaces(&tail, true);
				if (tail[0] != '\0')
					parser_die(
						ctx, ctx->line, col,
						"%s member '%s' is unsupported",
						kind == J2S_ANON_UNION
							? "named union"
							: "nested named struct",
						tail);
				goto next_stmt;
			}

			if (ctx->depth == 0 && ctx->struct_obj) {
				strip_gcc_attributes(tail);
				strip_spaces(&tail, true);
				name = tail;
				ptr = strrchr(name, ' ');
				if (ptr)
					name = ptr + 1;

				copy_ident(ctx, ctx->line, col,
					   ctx->struct_obj->name,
					   sizeof(ctx->struct_obj->name), name,
					   "struct");
				INFO("adding struct %s\n",
				     ctx->struct_obj->name);
				ctx->struct_obj->id = ctx->num_struct++;
				j2s_list_add(&ctx->structs, ctx->struct_obj);
				ctx->root_struct = ctx->struct_obj;
				ctx->struct_obj = NULL;

				if (ctx->desc) {
					WARN("dangling @desc at end of struct: '%s'\n",
					     ctx->desc);
					free(ctx->desc);
					ctx->desc = NULL;
				}
			}
			goto next_stmt;
		}

		/* 6. Struct member declarations */
		strip_spaces(&buf, true);
		if (buf[0] == '\0')
			goto next_stmt;

		if (!strcmp(buf, "_Bool")) {
			if (ctx->pending_bool)
				parser_die(ctx, ctx->line, col,
					   "duplicate '_Bool' token");
			ctx->pending_bool = true;
			goto next_stmt;
		}

		if (strchr(buf, ':') != NULL)
			parser_die(ctx, ctx->line, col,
				   "bitfield member '%s' is unsupported", buf);
		if (strchr(buf, '(') != NULL || strchr(buf, ')') != NULL)
			parser_die(
				ctx, ctx->line, col,
				"function pointer or parenthesized declarator '%s' is unsupported",
				buf);

		/* Strip up to 2 array dimensions and validate non-empty bounds */
		for (int dim = 0; dim < 3; dim++) {
			char *lb = strrchr(buf, '[');
			char *rb;
			char *dtext;
			size_t dlen;
			size_t cur_len;

			if (!lb)
				break;
			if (dim >= 2)
				parser_die(ctx, ctx->line, col,
					   "arrays deeper than 2D are unsupported");
			rb = strchr(lb + 1, ']');
			if (!rb)
				parser_die(ctx, ctx->line, col,
					   "unterminated '[' in member declaration");
			*rb = '\0';
			dtext = lb + 1;
			strip_ws(&dtext, true);
			if (dtext[0] == '\0')
				parser_die(ctx, ctx->line, col,
					   "flexible array member is unsupported");

			dlen = strlen(dtext);
			cur_len = strlen(array_dims);
			if (cur_len + dlen + 2u < sizeof(array_dims)) {
				memmove(array_dims + dlen + 2u, array_dims,
					cur_len + 1u);
				array_dims[0] = '[';
				memcpy(array_dims + 1u, dtext, dlen);
				array_dims[dlen + 1u] = ']';
			}

			*lb = '\0';
			if (dim == 0)
				flags |= J2S_FLAG_ARRAY;
			else
				flags |= J2S_FLAG_DEP_ARRAY;
		}

		ptr = strrchr(buf, '*');
		if (ptr) {
			*ptr = ' ';
			flags |= J2S_FLAG_POINTER;

			ptr = strrchr(buf, '*');
			if (ptr) {
				*ptr = ' ';
				flags |= J2S_FLAG_DEP_POINTER;
				if (strrchr(buf, '*'))
					parser_die(
						ctx, ctx->line, col,
						"pointers deeper than 2 levels are unsupported");
			}
		}

		strip_ws(&buf, true);
		ptr = strrchr(buf, ' ');
		if (!ptr)
			ptr = strrchr(buf, '\t');
		if (ctx->pending_bool) {
			if (ptr)
				parser_die(ctx, ctx->line, col,
					   "malformed '_Bool' member '%s'",
					   buf);
			ctx->pending_bool = false;
			type = (char *)"bool";
			name = buf;
		} else {
			if (!ptr)
				parser_die(ctx, ctx->line, col,
					   "cannot parse member declaration '%s'",
					   buf);
			*ptr = '\0';
			type = buf;
			name = ptr + 1;
		}

		strip_ws(&type, true);
		strip_ws(&name, true);
		normalize_type_spec(ctx, ctx->line, col, norm_type,
				    sizeof(norm_type), type);
		type = norm_type;

		/* Resolve explicit file-scope typedefs (no name-prefix heuristics) */
		for (int td_hop = 0; td_hop < 8; td_hop++) {
			const parser_typedef_t *td =
				find_typedef_by_name(&ctx->typedefs, type);
			if (!td)
				break;
			if (td->flags & J2S_FLAG_ARRAY_POINTER) {
				if (flags != 0)
					parser_die(
						ctx, ctx->line, col,
						"array_ptr cannot add extra array/pointer indirection");
				flags |= J2S_FLAG_ARRAY_POINTER;
			} else if (td->flags ==
				   (J2S_FLAG_ARRAY | J2S_FLAG_POINTER)) {
				if (flags != 0)
					parser_die(
						ctx, ctx->line, col,
						"pointer array typedef cannot add extra array/pointer indirection");
				flags |= J2S_FLAG_ARRAY | J2S_FLAG_POINTER;
			} else if ((td->flags & J2S_FLAG_ARRAY) &&
				   (td->flags & J2S_FLAG_POINTER)) {
				parser_die(
					ctx, ctx->line, col,
					"unsupported typedef pointer/array combination");
			} else if (td->flags & J2S_FLAG_ARRAY) {
				if (td->flags & J2S_FLAG_DEP_ARRAY) {
					if (flags != 0)
						parser_die(
							ctx, ctx->line, col,
							"typedef array exceeds 2D limit");
					flags |= J2S_FLAG_ARRAY |
						 J2S_FLAG_DEP_ARRAY;
				} else {
					if (flags & J2S_FLAG_DEP_ARRAY)
						parser_die(
							ctx, ctx->line, col,
							"typedef array exceeds 2D limit");
					if (flags & J2S_FLAG_DEP_POINTER)
						parser_die(
							ctx, ctx->line, col,
							"typedef array combined with double pointer is unsupported");
					if (flags & J2S_FLAG_ARRAY) {
						flags |= J2S_FLAG_DEP_ARRAY;
					} else if (flags & J2S_FLAG_POINTER) {
						flags |= J2S_FLAG_ARRAY_POINTER;
						flags &= ~(uint32_t)
							J2S_FLAG_POINTER;
					} else {
						flags |= J2S_FLAG_ARRAY;
					}
				}
			} else if (td->flags & J2S_FLAG_POINTER) {
				if (td->flags & J2S_FLAG_DEP_POINTER) {
					if (flags & (J2S_FLAG_POINTER |
						     J2S_FLAG_DEP_POINTER |
						     J2S_FLAG_ARRAY_POINTER))
						parser_die(
							ctx, ctx->line, col,
							"pointers deeper than 2 levels are unsupported");
					flags |= J2S_FLAG_POINTER |
						 J2S_FLAG_DEP_POINTER;
				} else {
					if (flags & J2S_FLAG_DEP_POINTER)
						parser_die(
							ctx, ctx->line, col,
							"pointers deeper than 2 levels are unsupported");
					if (flags & J2S_FLAG_POINTER)
						flags |= J2S_FLAG_DEP_POINTER;
					else
						flags |= J2S_FLAG_POINTER;
				}
			}
			if (td->array_dims[0] != '\0') {
				size_t cur_len = strlen(array_dims);
				size_t add_len = strlen(td->array_dims);
				if (cur_len + add_len < sizeof(array_dims)) {
					memcpy(array_dims + cur_len,
					       td->array_dims, add_len + 1u);
				}
			}
			copy_type_name(ctx, ctx->line, col, norm_type,
				       sizeof(norm_type), td->base_type);
			type = norm_type;
		}

		if (flags & J2S_FLAG_ARRAY_POINTER) {
			if (flags & (J2S_FLAG_ARRAY | J2S_FLAG_POINTER |
				     J2S_FLAG_DEP_ARRAY |
				     J2S_FLAG_DEP_POINTER))
				parser_die(
					ctx, ctx->line, col,
					"array_ptr cannot add extra array/pointer indirection");
			flags |= J2S_FLAG_ARRAY | J2S_FLAG_POINTER;
		} else if ((flags & J2S_FLAG_DEP_ARRAY) &&
			   (flags & J2S_FLAG_POINTER)) {
			parser_die(ctx, ctx->line, col,
				   "2D array of pointers is unsupported");
		} else if ((flags & J2S_FLAG_DEP_POINTER) &&
			   (flags & J2S_FLAG_ARRAY)) {
			parser_die(ctx, ctx->line, col,
				   "array of double pointers is unsupported");
		}

		obj = (parser_obj_t *)calloc(1u, sizeof(*obj));
		DASSERT(obj != NULL, exit(1));
		obj->id = ctx->num_obj++;
		obj->line = ctx->line;
		obj->col = col;
		copy_type_name(ctx, ctx->line, col, obj->type_name,
			       sizeof(obj->type_name), type);
		copy_ident(ctx, ctx->line, col, obj->name, sizeof(obj->name),
			   name, "member");
		if (array_dims[0] != '\0')
			memcpy(obj->array_dims, array_dims,
			       strlen(array_dims) + 1u);
		obj->flags = flags;
		obj->desc = ctx->desc;
		ctx->desc = NULL;
		obj->type = classify_c_type(type, flags);
		obj->long_kind = classify_long_kind(type);

		if (obj->type != J2S_TYPE_STRING) {
			if (flags & J2S_FLAG_DEP_POINTER)
				parser_die(
					ctx, ctx->line, col,
					"double pointer '%s' is only supported for char **",
					obj->name);
			if ((flags & J2S_FLAG_ARRAY) &&
			    (flags & J2S_FLAG_POINTER) &&
			    !(flags & J2S_FLAG_ARRAY_POINTER))
				parser_die(
					ctx, ctx->line, col,
					"pointer array '%s' is only supported for char *[]",
					obj->name);
		}

		obj->parent = ctx->struct_obj;
		j2s_list_add(&ctx->objs, obj);

		if (ctx->struct_obj->child_id < 0) {
			ctx->struct_obj->child_id = obj->id;
		} else {
			parser_obj_t *prev_child =
				(parser_obj_t *)ctx->struct_obj->child.prev->data;
			prev_child->next = obj;
		}
		j2s_list_add(&ctx->struct_obj->child, obj);

next_stmt:
		if (!has_pending)
			break;
		memcpy(line_buf, pending, strlen(pending) + 1u);
		buf = line_buf;
		col_base = next_col_base;
	}
}

static uint32_t compute_schema_magic(const parser_ctx_t *ctx)
{
	static const uint8_t sep = 0;
	uint32_t h = 2166136261u;

	for (j2s_list *e = ctx->objs.next; e != &ctx->objs; e = e->next) {
		const parser_obj_t *o = (const parser_obj_t *)e->data;
		uint8_t t = (uint8_t)o->type;
		uint32_t f = o->flags;

		h = fnv1a_update(h, o->parent->name, strlen(o->parent->name));
		h = fnv1a_update(h, &sep, 1u);
		h = fnv1a_update(h, o->name, strlen(o->name));
		h = fnv1a_update(h, &sep, 1u);
		h = fnv1a_update(h, o->type_name, strlen(o->type_name));
		h = fnv1a_update(h, &sep, 1u);
		h = fnv1a_update(h, o->array_dims, strlen(o->array_dims));
		h = fnv1a_update(h, &sep, 1u);
		h = fnv1a_update(h, &t, 1u);
		h = fnv1a_update(h, &o->long_kind, 1u);
		h = fnv1a_update(h, &f, sizeof(f));
		if (o->enum_obj) {
			const parser_enum_t *en = o->enum_obj;
			h = fnv1a_update(h, en->name, strlen(en->name));
			h = fnv1a_update(h, &sep, 1u);
			for (j2s_list *ve = en->values.next;
			     ve != &en->values; ve = ve->next) {
				const parser_enum_val_t *ev =
					(const parser_enum_val_t *)ve->data;
				h = fnv1a_update(h, ev->name, strlen(ev->name));
				h = fnv1a_update(h, &sep, 1u);
				h = fnv1a_update(h, ev->expr, strlen(ev->expr));
				h = fnv1a_update(h, &sep, 1u);
			}
		}
	}
	h &= 0x7FFFFFFFu;
	return h ? h : 0x4A325332u;
}

static void emit_escaped_c_string(const char *s)
{
	putchar('"');
	for (const char *p = s; *p != '\0'; p++) {
		unsigned char c = (unsigned char)*p;
		switch (c) {
		case '\\':
			fputs("\\\\", stdout);
			break;
		case '"':
			fputs("\\\"", stdout);
			break;
		case '\n':
			fputs("\\n", stdout);
			break;
		case '\r':
			fputs("\\r", stdout);
			break;
		case '\t':
			fputs("\\t", stdout);
			break;
		case '\b':
			fputs("\\b", stdout);
			break;
		case '\f':
			fputs("\\f", stdout);
			break;
		default:
			if (c < 0x20u || c == 0x7fu) {
				printf("\\x%02x", (unsigned int)c);
				if (isxdigit((unsigned char)p[1]) != 0)
					fputs("\"\"", stdout);
			} else {
				putchar((int)c);
			}
			break;
		}
	}
	putchar('"');
}

static void validate_desc_enum_default(const parser_ctx_t *ctx,
				       const parser_obj_t *o)
{
	const char *p = o->desc;

	while ((p = strstr(p, "default=")) != NULL) {
		const char *val;
		const char *end;
		char dname[J2S_MAX_NAME];
		size_t vlen;

		if (p != o->desc && is_c_ident_char((unsigned char)p[-1])) {
			p += 8;
			continue;
		}
		val = p + 8;
		while (*val != '\0' && is_ws_char((unsigned char)*val))
			val++;
		if (*val == '"' || *val == '\'') {
			char quote = *val++;
			end = val;
			while (*end != '\0' && *end != quote)
				end++;
		} else {
			end = val;
			while (*end != '\0' && !is_ws_char((unsigned char)*end) &&
			       *end != ',' && *end != ';')
				end++;
		}
		vlen = (size_t)(end - val);
		if (vlen == 0 || vlen >= sizeof(dname))
			parser_die(ctx, o->line, o->col,
				   "invalid default enum value '%.*s' for '%s'",
				   (int)vlen, val, o->name);
		memcpy(dname, val, vlen);
		dname[vlen] = '\0';
		if (!find_enum_val_by_name(&o->enum_obj->values, dname))
			parser_die(ctx, o->line, o->col,
				   "invalid default enum value '%s' for '%s'",
				   dname, o->name);
		p = end;
	}
}

static void emit_generated_header(parser_ctx_t *ctx)
{
	uint32_t magic;

	/* Resolve <name>_len dynamic-array siblings & @desc enum defaults */
	for (j2s_list *e = ctx->objs.next; e != &ctx->objs; e = e->next) {
		parser_obj_t *o = (parser_obj_t *)e->data;

		if ((o->type != J2S_TYPE_STRING &&
		     (o->flags & J2S_FLAG_POINTER)) ||
		    (o->type == J2S_TYPE_STRING &&
		     (o->flags & (J2S_FLAG_DEP_POINTER |
				  J2S_FLAG_ARRAY_POINTER)))) {
			char len_name[J2S_MAX_NAME + 8];
			parser_obj_t *lo;

			snprintf(len_name, sizeof(len_name), "%s_len", o->name);
			lo = find_child_by_name(&o->parent->child, len_name);
			if (!lo)
				parser_die(ctx, o->line, o->col,
					   "dynamic array '%s' in struct '%s' requires sibling '%s'",
					   o->name, o->parent->name, len_name);
			if (lo->type > J2S_TYPE_UINT_64 || lo->flags != 0)
				parser_die(ctx, lo->line, lo->col,
					   "length member '%s' must be a scalar integer",
					   len_name);
			o->len_obj = lo;
		}

		if (o->desc && o->enum_obj)
			validate_desc_enum_default(ctx, o);
	}

	magic = compute_schema_magic(ctx);
	INFO("root struct: %s\n", ctx->root_struct->name);

	printf("/* Auto-generated by j2s-parser 1.0 - DO NOT EDIT */\n");
	printf("#include <stddef.h>\n");
	printf("#include <stdint.h>\n");
	printf("#include <string.h>\n");
	printf("#include \"j2s.h\"\n\n");
	printf("#ifdef __cplusplus\n");
	printf("static_assert(sizeof(long) == 4 || sizeof(long) == 8,\n");
	printf("              \"j2s requires 32-bit or 64-bit long\");\n");
	printf("#else\n");
	printf("_Static_assert(sizeof(long) == 4 || sizeof(long) == 8,\n");
	printf("               \"j2s requires 32-bit or 64-bit long\");\n");
	printf("#endif\n\n");

	printf("#undef J2S_MAGIC\n");
	printf("#undef J2S_NUM_OBJ\n");
	printf("#undef J2S_NUM_STRUCT\n");
	printf("#undef J2S_NUM_ENUM\n");
	printf("#undef J2S_NUM_ENUM_VALUE\n");
	printf("#define J2S_MAGIC %uu\n", magic);
	printf("#define J2S_NUM_OBJ %d\n", ctx->num_obj);
	printf("#define J2S_NUM_STRUCT %d\n", ctx->num_struct);
	printf("#define J2S_NUM_ENUM %d\n", ctx->num_enum);
	printf("#define J2S_NUM_ENUM_VALUE %d\n\n", ctx->num_enum_value);

	/* Namespace internal static symbols when J2S_SCHEMA_FN is specified */
	printf("#ifndef J2S_SCHEMA_FN\n");
	printf("#define _J2S_GEN_SYM(base) base\n");
	printf("#define _J2S_GEN_FN j2s_generated_schema\n");
	printf("#else\n");
	printf("#define _J2S_GEN_CAT2(a, b) a##_##b\n");
	printf("#define _J2S_GEN_CAT(a, b) _J2S_GEN_CAT2(a, b)\n");
	printf("#define _J2S_GEN_SYM(base) _J2S_GEN_CAT(base, J2S_SCHEMA_FN)\n");
	printf("#define _J2S_GEN_FN J2S_SCHEMA_FN\n");
	printf("#endif\n\n");

	/* 1. Static const member descriptor table */
	printf("static const j2s_obj _J2S_GEN_SYM(_j2s_gen_objs)[%d] = {\n",
	       ctx->num_obj > 0 ? ctx->num_obj : 1);
	if (ctx->num_obj == 0) {
		printf("\t{ NULL, 0, 0, 0, 0, 0, 0, 0, -1, -1, -1, -1 },\n");
	}
	for (j2s_list *e = ctx->objs.next; e != &ctx->objs; e = e->next) {
		const parser_obj_t *o = (const parser_obj_t *)e->data;
		const char *p = o->parent->name;
		const char *m = o->name;
		bool has_elem1 =
			(o->flags & (J2S_FLAG_ARRAY | J2S_FLAG_POINTER)) != 0;
		bool has_elem2 =
			((o->flags & J2S_FLAG_ARRAY) &&
			 (o->flags & J2S_FLAG_POINTER)) ||
			(o->flags & (J2S_FLAG_DEP_ARRAY | J2S_FLAG_DEP_POINTER));
		bool is_arr = J2S_IS_ARRAY(o);

		printf("\t{\n");
		printf("\t\t.name = \"%s\",\n", m);
		if (o->long_kind == PARSER_LONG_SIGNED) {
			printf("\t\t.type = (sizeof(long) == 8 ? J2S_TYPE_INT_64 : J2S_TYPE_INT_32),\n");
		} else if (o->long_kind == PARSER_LONG_UNSIGNED) {
			printf("\t\t.type = (sizeof(long) == 8 ? J2S_TYPE_UINT_64 : J2S_TYPE_UINT_32),\n");
		} else {
			printf("\t\t.type = %s,\n",
			       g_type_macro_names[o->type]);
		}
		printf("\t\t.flags = 0");
		if (o->flags & J2S_FLAG_ARRAY)
			printf(" | J2S_FLAG_ARRAY");
		if (o->flags & J2S_FLAG_POINTER)
			printf(" | J2S_FLAG_POINTER");
		if (o->flags & J2S_FLAG_DEP_ARRAY)
			printf(" | J2S_FLAG_DEP_ARRAY");
		if (o->flags & J2S_FLAG_DEP_POINTER)
			printf(" | J2S_FLAG_DEP_POINTER");
		if (o->flags & J2S_FLAG_ARRAY_POINTER)
			printf(" | J2S_FLAG_ARRAY_POINTER");
		printf(",\n");
		printf("\t\t._pad0 = 0,\n");

		printf("\t\t.offset = (uint32_t)offsetof(%s, %s),\n", p, m);
		if (has_elem1) {
			printf("\t\t.elem_size = (uint32_t)sizeof(((%s *)0)->%s[0]),\n",
			       p, m);
		} else {
			printf("\t\t.elem_size = (uint32_t)sizeof(((%s *)0)->%s),\n",
			       p, m);
		}
		if (is_arr) {
			printf("\t\t.num_elem = (uint32_t)(sizeof(((%s *)0)->%s) / sizeof(((%s *)0)->%s[0])),\n",
			       p, m, p, m);
		} else {
			printf("\t\t.num_elem = 1u,\n");
		}
		if (has_elem2) {
			printf("\t\t.base_elem_size = (uint32_t)sizeof(((%s *)0)->%s[0][0]),\n",
			       p, m);
		} else if (has_elem1) {
			printf("\t\t.base_elem_size = (uint32_t)sizeof(((%s *)0)->%s[0]),\n",
			       p, m);
		} else {
			printf("\t\t.base_elem_size = (uint32_t)sizeof(((%s *)0)->%s),\n",
			       p, m);
		}
		printf("\t\t.next_index = %d,\n", o->next ? o->next->id : -1);
		printf("\t\t.struct_index = %d,\n",
		       o->struct_obj ? o->struct_obj->id : -1);
		printf("\t\t.enum_index = %d,\n",
		       o->enum_obj ? o->enum_obj->id : -1);
		printf("\t\t.len_index = %d,\n",
		       o->len_obj ? o->len_obj->id : -1);
		printf("\t},\n");
	}
	printf("};\n\n");

	/* 2. Static const struct table */
	printf("static const j2s_struct _J2S_GEN_SYM(_j2s_gen_structs)[%d] = {\n",
	       ctx->num_struct > 0 ? ctx->num_struct : 1);
	for (j2s_list *e = ctx->structs.next; e != &ctx->structs; e = e->next) {
		const parser_struct_t *st = (const parser_struct_t *)e->data;
		printf("\t{ .name = \"%s\", .child_index = %d, .struct_size = (uint32_t)sizeof(%s) },\n",
		       st->name, st->child_id, st->name);
	}
	printf("};\n\n");

	/* 3. Static const enum & enum_value tables */
	printf("static const j2s_enum _J2S_GEN_SYM(_j2s_gen_enums)[%d] = {\n",
	       ctx->num_enum > 0 ? ctx->num_enum : 1);
	if (ctx->num_enum == 0) {
		printf("\t{ NULL, -1, 0 },\n");
	} else {
		for (j2s_list *e = ctx->enums.next; e != &ctx->enums;
		     e = e->next) {
			const parser_enum_t *en =
				(const parser_enum_t *)e->data;
			printf("\t{ .name = \"%s\", .value_index = %d, .num_value = %d },\n",
			       en->name, en->value_id, en->num_value);
		}
	}
	printf("};\n\n");

	printf("static const j2s_enum_value _J2S_GEN_SYM(_j2s_gen_enum_values)[%d] = {\n",
	       ctx->num_enum_value > 0 ? ctx->num_enum_value : 1);
	if (ctx->num_enum_value == 0) {
		printf("\t{ NULL, 0 },\n");
	} else {
		for (j2s_list *e = ctx->enums.next; e != &ctx->enums;
		     e = e->next) {
			const parser_enum_t *en =
				(const parser_enum_t *)e->data;
			for (j2s_list *ve = en->values.next;
			     ve != &en->values; ve = ve->next) {
				const parser_enum_val_t *ev =
					(const parser_enum_val_t *)ve->data;
				printf("\t{ .name = \"%s\", .value = (int32_t)(%s) },\n",
				       ev->name, ev->name);
			}
		}
	}
	printf("};\n\n");

	/* 4. Optional @desc table */
	printf("#ifdef J2S_ENABLE_DESC\n");
	printf("static const char *const _J2S_GEN_SYM(_j2s_gen_descs)[%d] = {\n",
	       ctx->num_obj > 0 ? ctx->num_obj : 1);
	if (ctx->num_obj == 0) {
		printf("\tNULL,\n");
	} else {
		for (j2s_list *e = ctx->objs.next; e != &ctx->objs;
		     e = e->next) {
			const parser_obj_t *o = (const parser_obj_t *)e->data;
			if (o->desc) {
				printf("\t");
				emit_escaped_c_string(o->desc);
				printf(",\n");
			} else {
				printf("\tNULL,\n");
			}
		}
	}
	printf("};\n");
	printf("#endif\n\n");

	/* 5. Schema bundle & linkage-safe accessors (C++ field order) */
	printf("static const j2s_schema_t _J2S_GEN_SYM(_j2s_gen_schema) = {\n");
	printf("\t.magic = %uu,\n", magic);
	printf("\t.root_index = %d,\n", ctx->root_struct->id);
	printf("\t.num_obj = %d,\n", ctx->num_obj);
	printf("\t.num_struct = %d,\n", ctx->num_struct);
	printf("\t.num_enum = %d,\n", ctx->num_enum);
	printf("\t.num_enum_value = %d,\n", ctx->num_enum_value);
	printf("#ifdef J2S_ENABLE_DESC\n");
	printf("\t.num_desc = %d,\n", ctx->num_obj);
	printf("#else\n");
	printf("\t.num_desc = 0,\n");
	printf("#endif\n");
	if (ctx->num_obj > 0)
		printf("\t.objs = _J2S_GEN_SYM(_j2s_gen_objs),\n");
	else
		printf("\t.objs = NULL,\n");
	printf("\t.structs = _J2S_GEN_SYM(_j2s_gen_structs),\n");
	if (ctx->num_enum > 0)
		printf("\t.enums = _J2S_GEN_SYM(_j2s_gen_enums),\n");
	else
		printf("\t.enums = NULL,\n");
	if (ctx->num_enum_value > 0)
		printf("\t.enum_values = _J2S_GEN_SYM(_j2s_gen_enum_values),\n");
	else
		printf("\t.enum_values = NULL,\n");
	printf("#ifdef J2S_ENABLE_DESC\n");
	if (ctx->num_obj > 0)
		printf("\t.descs = _J2S_GEN_SYM(_j2s_gen_descs),\n");
	else
		printf("\t.descs = NULL,\n");
	printf("#else\n");
	printf("\t.descs = NULL,\n");
	printf("#endif\n");
	printf("};\n\n");

	printf("#ifdef __cplusplus\n");
	printf("extern \"C\" {\n");
	printf("#endif\n\n");

	printf("/* Define J2S_SCHEMA_API before including this header to export the\n");
	printf(" * named accessor across translation units (multi-schema binaries). */\n");
	printf("#ifdef J2S_SCHEMA_API\n");
	printf("const j2s_schema_t *_J2S_GEN_FN(void)\n");
	printf("#else\n");
	printf("static inline const j2s_schema_t *_J2S_GEN_FN(void)\n");
	printf("#endif\n");
	printf("{\n");
	printf("\treturn &_J2S_GEN_SYM(_j2s_gen_schema);\n");
	printf("}\n\n");

	printf("#ifndef J2S_NO_DEFAULT_SCHEMA\n");
	printf("/* Weak schema provider: lets j2s_init() inside libj2s.a resolve this\n");
	printf(" * schema when the application and the library are linked separately.\n");
	printf(" * Define J2S_NO_DEFAULT_SCHEMA before including this header to suppress\n");
	printf(" * it (multi-schema binaries keep exactly one provider). */\n");
	printf("#if defined(__GNUC__)\n");
	printf("__attribute__((weak))\n");
	printf("#endif\n");
	printf("const j2s_schema_t *_j2s_default_schema(void)\n");
	printf("{\n");
	printf("\treturn &_J2S_GEN_SYM(_j2s_gen_schema);\n");
	printf("}\n");
	printf("#endif /* J2S_NO_DEFAULT_SCHEMA */\n\n");

	printf("#ifdef __cplusplus\n");
	printf("}\n");
	printf("#endif\n\n");

	printf("static inline void _J2S_GEN_SYM(_j2s_init)(j2s_ctx *ctx)\n");
	printf("{\n");
	printf("\tconst j2s_schema_t *sc = _J2S_GEN_FN();\n");
	printf("\tmemset(ctx, 0, sizeof(*ctx));\n");
	printf("\tctx->magic = (int)sc->magic;\n");
	printf("\tctx->num_obj = sc->num_obj;\n");
	printf("\tctx->objs = sc->objs;\n");
	printf("\tctx->num_struct = sc->num_struct;\n");
	printf("\tctx->structs = sc->structs;\n");
	printf("\tctx->num_enum = sc->num_enum;\n");
	printf("\tctx->enums = sc->enums;\n");
	printf("\tctx->num_enum_value = sc->num_enum_value;\n");
	printf("\tctx->enum_values = sc->enum_values;\n");
	printf("\tctx->num_desc = sc->num_desc;\n");
	printf("\tctx->descs = sc->descs;\n");
	printf("\tctx->root_index = sc->root_index;\n");
	printf("}\n\n");

	printf("#undef _J2S_GEN_FN\n");
	printf("#undef _J2S_GEN_SYM\n");
	printf("#ifdef _J2S_GEN_CAT\n");
	printf("#undef _J2S_GEN_CAT\n");
	printf("#undef _J2S_GEN_CAT2\n");
	printf("#endif\n");
}

int main(int argc, char **argv)
{
	parser_ctx_t ctx;
	char buf[MAX_LINE];

	memset(&ctx, 0, sizeof(ctx));
	j2s_list_init(&ctx.objs);
	j2s_list_init(&ctx.structs);
	j2s_list_init(&ctx.enums);
	j2s_list_init(&ctx.typedefs);

	if (argc <= 1) {
		ERR("usage: %s <input header> [root struct]\n", argv[0]);
		return 1;
	}

	ctx.filename = argv[1];
	INFO("start parsing %s\n", ctx.filename);
	ctx.fp = fopen(ctx.filename, "r");
	if (!ctx.fp) {
		ERR("failed to open %s\n", ctx.filename);
		return 1;
	}

	while (fgets(buf, (int)sizeof(buf), ctx.fp)) {
		size_t blen = strlen(buf);
		ctx.line++;
		if (blen == sizeof(buf) - 1u && buf[blen - 1u] != '\n')
			parser_die(&ctx, ctx.line, (int)blen,
				   "input line exceeds %d bytes", MAX_LINE - 1);
		parse_line(&ctx, buf);
	}
	if (ferror(ctx.fp)) {
		int saved_line = ctx.line;
		fclose(ctx.fp);
		ctx.fp = NULL;
		parser_die(&ctx, saved_line, 1, "read error on input file");
	}
	fclose(ctx.fp);
	ctx.fp = NULL;

	if (ctx.pending_comment)
		parser_die(&ctx, ctx.comment_start_line, 1,
			   "unterminated '/*' block comment");
	if (ctx.depth != 0 || ctx.struct_obj || ctx.enum_obj)
		parser_die(&ctx, ctx.block_start_line, 1,
			   "unclosed struct or enum definition");
	if (ctx.extern_c_depth != 0)
		parser_die(&ctx, ctx.line, 1, "unclosed 'extern \"C\"' block");

	INFO("finished parsing %s\n", ctx.filename);

	/* Resolve struct/enum member references */
	for (j2s_list *e = ctx.objs.next; e != &ctx.objs; e = e->next) {
		parser_obj_t *o = (parser_obj_t *)e->data;
		parser_struct_t *st;
		parser_enum_t *en;

		if (o->type != J2S_TYPE_STRUCT)
			continue;
		st = find_struct_by_name(&ctx.structs, o->type_name);
		if (st) {
			o->struct_obj = st;
			continue;
		}
		en = find_enum_by_name(&ctx.enums, o->type_name);
		if (!en)
			parser_die(&ctx, o->line, o->col,
				   "unknown member type '%s' for '%s'",
				   o->type_name, o->name);
		o->type = J2S_TYPE_INT_32;
		o->enum_obj = en;
	}

	if (argc > 2) {
		INFO("specified root struct: %s\n", argv[2]);
		ctx.root_struct = find_struct_by_name(&ctx.structs, argv[2]);
		if (!ctx.root_struct)
			parser_die(&ctx, ctx.line, 1,
				   "specified root struct '%s' not found",
				   argv[2]);
	}
	if (!ctx.root_struct)
		parser_die(&ctx, ctx.line, 1, "no typedef struct found");

	emit_generated_header(&ctx);

	/* Clean up all allocations */
	for (j2s_list *e = ctx.structs.next; e != &ctx.structs; e = e->next) {
		parser_struct_t *st = (parser_struct_t *)e->data;
		j2s_list_free_all(&st->child, false);
	}
	j2s_list_free_all(&ctx.structs, true);

	for (j2s_list *e = ctx.objs.next; e != &ctx.objs; e = e->next) {
		parser_obj_t *o = (parser_obj_t *)e->data;
		free(o->desc);
	}
	j2s_list_free_all(&ctx.objs, true);

	for (j2s_list *e = ctx.enums.next; e != &ctx.enums; e = e->next) {
		parser_enum_t *en = (parser_enum_t *)e->data;
		j2s_list_free_all(&en->values, true);
	}
	j2s_list_free_all(&ctx.enums, true);
	j2s_list_free_all(&ctx.typedefs, true);
	free(ctx.desc);
	return 0;
}
