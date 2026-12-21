/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "common.h"

static inline void dump_indent(int depth)
{
	for (int i = 0; i < depth; i++)
		printf("\t");
}

static void dump_struct(const j2s_ctx *ctx, int struct_index, bool expand,
			int depth);

static void dump_obj(const j2s_ctx *ctx, int obj_index, bool expand, int depth)
{
	const j2s_obj *obj;
	const char *type;

	while (obj_index >= 0 && obj_index < ctx->num_obj) {
		obj = &ctx->objs[obj_index];
		if (obj->type == J2S_TYPE_STRUCT && expand) {
			const j2s_struct *struct_obj;

			if (obj->struct_index < 0 ||
			    obj->struct_index >= ctx->num_struct)
				return;
			struct_obj = &ctx->structs[obj->struct_index];

			dump_indent(depth);
			printf("// %s %s; // id: %d|off: %u|", struct_obj->name,
			       obj->name, obj_index, obj->offset);

			if (J2S_IS_POINTER(obj))
				printf("size: %zu", sizeof(void *));
			else if (J2S_IS_ARRAY(obj))
				printf("size: %u*%u", obj->elem_size,
				       obj->num_elem);
			else
				printf("size: %u", obj->elem_size);

			if (obj->len_index >= 0 && obj->len_index < ctx->num_obj)
				printf("|len: @%s",
				       ctx->objs[obj->len_index].name);
			printf("\n");

			dump_struct(ctx, obj->struct_index, expand, depth);
			obj_index = obj->next_index;
			continue;
		}

		if (obj->type == J2S_TYPE_STRUCT) {
			if (obj->struct_index < 0 ||
			    obj->struct_index >= ctx->num_struct)
				return;
			type = ctx->structs[obj->struct_index].name;
		} else if (obj->enum_index >= 0 &&
			   obj->enum_index < ctx->num_enum) {
			type = ctx->enums[obj->enum_index].name;
		} else {
			type = j2s_type_name((j2s_type)obj->type);
		}

		dump_indent(depth);
		if (obj->flags & J2S_FLAG_ARRAY_POINTER) {
			uint32_t dim = obj->base_elem_size > 0
					       ? obj->elem_size /
							 obj->base_elem_size
					       : 0u;
			printf("array_ptr_%u_", dim);
		}

		printf("%s ", type);
		if (!(obj->flags & J2S_FLAG_ARRAY_POINTER) &&
		    (obj->flags & J2S_FLAG_POINTER)) {
			printf("*");
			if (obj->flags & J2S_FLAG_DEP_POINTER)
				printf("*");
		}

		printf("%s", obj->name);
		if (J2S_IS_ARRAY(obj)) {
			printf("[%u]", obj->num_elem);
			if (obj->flags & J2S_FLAG_DEP_ARRAY) {
				uint32_t dim =
					obj->base_elem_size > 0
						? obj->elem_size /
							  obj->base_elem_size
						: 0u;
				printf("[%u]", dim);
			}
		}

		printf("; // id: %d|off: %u|", obj_index, obj->offset);
		if (J2S_IS_POINTER(obj))
			printf("size: %zu", sizeof(void *));
		else if (J2S_IS_ARRAY(obj))
			printf("size: %u*%u", obj->elem_size, obj->num_elem);
		else
			printf("size: %u", obj->elem_size);

		if (obj->len_index >= 0 && obj->len_index < ctx->num_obj)
			printf("|len: @%s", ctx->objs[obj->len_index].name);
		printf("\n");

		obj_index = obj->next_index;
	}
}

static void dump_struct(const j2s_ctx *ctx, int struct_index, bool expand,
			int depth)
{
	const j2s_struct *struct_obj;

	if (struct_index < 0 || struct_index >= ctx->num_struct)
		return;
	struct_obj = &ctx->structs[struct_index];

	dump_indent(depth);
	if (!expand)
		printf("typedef struct {\n");
	else
		printf("{ // %s\n", struct_obj->name);

	dump_obj(ctx, struct_obj->child_index, expand, depth + 1);

	dump_indent(depth);
	if (!expand)
		printf("} %s;\n", struct_obj->name);
	else
		printf("}\n");
}

static void dump_enum(const j2s_ctx *ctx, int enum_index)
{
	const j2s_enum *enum_obj;

	if (enum_index < 0 || enum_index >= ctx->num_enum)
		return;
	enum_obj = &ctx->enums[enum_index];

	printf("typedef enum {\n");
	for (int i = 0; i < enum_obj->num_value; i++) {
		int idx = enum_obj->value_index + i;
		const j2s_enum_value *ev;

		if (idx < 0 || idx >= ctx->num_enum_value)
			break;
		ev = &ctx->enum_values[idx];
		printf("\t%s = %d,\n", ev->name, ev->value);
	}
	printf("} %s;\n", enum_obj->name);
}

int main(int argc, char **argv)
{
	const j2s_struct *root_struct;
	j2s_ctx ctx;
	char *buf;
	bool is_template = false;
	bool dump_desc = true;
	bool format = true;

	memset(&ctx, 0, sizeof(ctx));
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--template")) {
			is_template = true;
		} else if (!strcmp(argv[i], "--nodesc")) {
			dump_desc = false;
		} else if (!strcmp(argv[i], "--unformat")) {
			format = false;
		} else {
			ERR("unknown arg: %s\n", argv[i]);
			return 1;
		}
	}

	j2s_init(&ctx);
	if (j2s_last_error(&ctx) != J2S_OK || !ctx.structs ||
	    ctx.root_index < 0) {
		ERR("schema not initialized\n");
		return 1;
	}

	ctx.format_json = format;
	ctx.dump_desc = dump_desc;

	if (is_template) {
		INFO("Dump template JSON\n");
		ctx.dump_enums = true;
		buf = j2s_template_dump(&ctx, NULL, NULL, NULL);
		DASSERT(buf != NULL, j2s_deinit(&ctx); return 1);
		printf("%s\n", buf);
		free(buf);
		j2s_deinit(&ctx);
		return 0;
	}

	INFO("\nDumping structs:\n");
	for (int i = 0; i < ctx.num_struct; i++) {
		dump_struct(&ctx, i, false, 0);
		printf("\n");
	}

	INFO("\nDumping enums:\n");
	for (int i = 0; i < ctx.num_enum; i++) {
		dump_enum(&ctx, i);
		printf("\n");
	}

	root_struct = &ctx.structs[ctx.root_index];
	INFO("\nDumping root_struct: %s\n", root_struct->name);
	dump_struct(&ctx, ctx.root_index, true, 0);

	j2s_deinit(&ctx);
	return 0;
}
