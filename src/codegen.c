#include "codegen.h"

#include <string.h>
#include <assert.h>
#include <inttypes.h>

#include "ui.h"

#ifdef _WIN32
void *LoadLibraryA(const char *);
void *GetProcAddress(void *, const char *);
int FreeLibrary(void *);
#else
#include <dlfcn.h>
#endif

typedef struct {
	WyrtRvalue expr;
	Type type;
} Expr;

typedef struct {
	WyrtLvalue lvalue;
	Type type;
	bool mut;
	bool read;
} Lvalue;

void codegen_init(
	CodeGen *cg,
	GenOptions options,
	const AstNode *nodes,
	size_t node_count,
	char *const *identifiers,
	char *const *strings,
	size_t string_count,
	char const *dlpath,
	Error *err
)
{
#ifdef _WIN32
	void *dl = LoadLibraryA(dlpath);
	if(!dl) {
		fprintf(stderr, "Could not load '%s' as a backend\n", dlpath);
		*err = ERROR_IO;
		goto RET;
	}

	WyrtBackend *be = GetProcAddress(dl, "wyrtBackend");
	if(!be) {
		fprintf(stderr, "Could not load Backend\n");
		*err = ERROR_IO;
		goto RET;
	}
#else
	void *dl = dlopen(dlpath, RTLD_NOW);
	if(!dl) {
		fprintf(stderr, "Could not load '%s' as a backend\n", dlpath);
		*err = ERROR_IO;
		goto RET;
	}

	WyrtBackend *be = dlsym(dl, "wyrtBackend");
	if(!be) {
		fprintf(stderr, "Could not load Backend\n");
		*err = ERROR_IO;
		goto RET;
	}
#endif

	WyrtContext ctx = be->get_ctx(options, err);
	if(*err) goto RET;

	*cg = (CodeGen) {
		.nodes = nodes,
		.node_count = node_count,
		.identifiers = identifiers,
		.strings = strings,
		.string_count = string_count,
		.fn_count = 0,
		.fn_sigs = NULL,
		.fns = NULL,
		.dl = dl,
		.be = *be,
		.ctx = ctx,
	};
RET:
	if(*err) *cg = (CodeGen) { 0 };
	return;
}

void codegen_clean(const CodeGen *cg)
{
	for(size_t i = 0; i < cg->fn_count; i++) {
		free(cg->fn_sigs[i].args);
		free(cg->fn_sigs[i].arg_ids);
	}
	free(cg->fn_sigs);
	free(cg->fns);
	if(cg->be.release_ctx) cg->be.release_ctx(cg->ctx);

#ifdef _WIN32
	if(cg->dl) FreeLibrary(cg->dl);
#else
	if(cg->dl) dlclose(cg->dl);
#endif
}

static WyrtFunction *gen_fnsig(
	CodeGen *cg,
	FnSig *sig,
	Scope *scope,
	size_t i,
	Error *err
)
{
	WyrtFunction fn = NULL;
	DynArr args;
	DynArr arg_ids;
	DynArr arg_bes;
	dynarr_init(&args, sizeof(Type));	
	dynarr_init(&arg_ids, sizeof(size_t));
	dynarr_init(&arg_bes, sizeof(WyrtParam));

	assert(cg->nodes[i].type == AST_FN_DEF);
	Id id = cg->nodes[i].fn_def.id;

	AstNode const *block = &cg->nodes[i + cg->nodes[i].fn_def.block];
	bool imported;
	size_t linkage_name;
	
	if(block->type == AST_EXTERN) {
		AstNode const *name = block + block->extrn.name;
		assert(name->type == AST_STRING_LIT);
		linkage_name = name->string_lit.id;
		imported = true;
	} else {
		linkage_name = id;
		imported = false;
	}

	size_t type_index = i + cg->nodes[i].fn_def.fn_type;
	AstNode type = cg->nodes[type_index];
	assert(type.type == AST_FN_TYPE);

	Type ret = type_from_ast(
		&scope->tc,
		cg->nodes,
		type.fn_type.ret_type + type_index,
		err
	);
	if(*err) goto RET;

	size_t additional = 0;
	AstNode const *arg = &cg->nodes[type_index + type.fn_type.args];
	for(size_t i = 0; i < type.fn_type.arg_count; i++) {
		assert(arg->type == AST_IDENT);
		size_t arg_id = arg->ident.id;

		arg += arg->com.next;
		Type arg_type = type_from_ast(
			&scope->tc,
			cg->nodes,
			arg - cg->nodes,
			err
		);
		if(*err) goto RET;

		dynarr_push(&args, &arg_type, err);
		if(*err) goto RET;
		dynarr_push(&arg_ids, &arg_id, err);
		if(*err) goto RET;

		arg += arg->com.next;
		if(arg_type.type == TYPE_SLICE_CONST
			|| arg_type.type == TYPE_SLICE_ABYSS
			|| arg_type.type == TYPE_SLICE_VAR
		) {
			char ptr_name[2+8+1];
			char len_name[2+8+1];

			snprintf(ptr_name, 2+8+1, ".p%08zi", additional);
			snprintf(len_name, 2+8+1, ".l%08zi", additional);

			Type ptr = arg_type;
			ptr.type -= TYPE_SLICE_CONST - TYPE_POINTER_CONST;

			WyrtParam arg_ptr_be = cg->be.new_param(
				cg->ctx,
				&arg->com.debug,
				ptr,
				&scope->tc,
				ptr_name,
				err
			);
			if(*err) goto RET;

			WyrtParam arg_len_be = cg->be.new_param(
				cg->ctx,
				&arg->com.debug,
				(Type) {.type = TYPE_PRIMITIVE_U64},
				&scope->tc,
				len_name,
				err
			);
			if(*err) goto RET;

			dynarr_push(&arg_bes, &arg_ptr_be, err);
			if(*err) goto RET;
			dynarr_push(&arg_bes, &arg_len_be, err);
			if(*err) goto RET;

			additional += 1;
		} else {
			WyrtParam arg_be = cg->be.new_param(
				cg->ctx,
				&arg->com.debug,
				arg_type,
				&scope->tc,
				id_get(cg->identifiers, arg_id),
				err
			);
			if(*err) goto RET;

			dynarr_push(&arg_bes, &arg_be, err);
			if(*err) goto RET;
		}
	}

	*sig = (FnSig) {
		.id = id,
		.linkage_name = linkage_name,
		.ret = ret,
		.arg_count = args.count,
		.args = args.data,
		.arg_ids = arg_ids.data,
	};

	fn = cg->be.new_function(
		cg->ctx,
		&cg->nodes[i].com.debug,
		ret,
		&scope->tc,
		(WyrtParam*)arg_bes.data,
		arg_bes.count,
		imported,
		imported ? cg->strings[linkage_name] : id_get(cg->identifiers, id),
		err
	);
	if(*err) goto RET;
		
RET:
	if(*err) {
		dynarr_clean(&args);
		dynarr_clean(&arg_ids);
	}
	dynarr_clean(&arg_bes);

	return fn;
}

static Lvalue gen_lvalue(CodeGen *cg, size_t index, Scope *scope, Error *err);
static Expr gen_fn_call(CodeGen *cg, size_t index, Scope *scope, Error *err);

static WyrtRvalue gen_cast(
	CodeGen *cg,
	Expr expr,
	Type type,
	TypeContext *tc,
	const DebugInfo *loc,
	Error *err
)
{
	WyrtRvalue *new = NULL;

	switch(expr.type.type) {
	case TYPE_PRIMITIVE_U8:
	case TYPE_PRIMITIVE_U16:
	case TYPE_PRIMITIVE_U32:
	case TYPE_PRIMITIVE_U64:
	case TYPE_PRIMITIVE_S8:
	case TYPE_PRIMITIVE_S16:
	case TYPE_PRIMITIVE_S32:
	case TYPE_PRIMITIVE_S64:
		new = cg->be.new_cast(
			cg->ctx,
			loc,
			expr.expr,
			type,
			tc,
			err
		);
		if(*err) goto RET;
		break;

	case TYPE_POINTER_CONST:
	case TYPE_POINTER_ABYSS:
	case TYPE_POINTER_VAR:
		if(!types_are_compatible(tc, expr.type, type)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, tc,
				"Cannot Cast Pointer of Type '%t' to Type '%t' at %l\n",
				expr.type,
				type,
				loc
			);
			*err =  ERROR_UNEXPECTED_DATA;
			goto RET;
		}
		if(tc->types[expr.type.pointer.base].type == TYPE_ARRAY) {
			Type slice = (Type) {
				.slice =  {
					.type = TYPE_SLICE_CONST + (expr.type.type - TYPE_POINTER_CONST),
					.base = tc->types[expr.type.pointer.base].array.base,
				},
			};

			Type ptr_to_elem = types_get_ptr(
				tc,
				tc->types[slice.slice.base],
				expr.type.type
			);

			WyrtRvalue rvalues[2];
			rvalues[0] = cg->be.new_cast(
				cg->ctx,
				loc,
				expr.expr,
				ptr_to_elem,
				tc,
				err
			);
			if(*err) goto RET;

			rvalues[1] = cg->be.rvalue_int_lit(
				cg->ctx,
				tc->types[expr.type.pointer.base].array.len,
				TYPE_PRIMITIVE_U64,
				err
			);
			if(*err) goto RET;

			new = cg->be.rvalue_struct_lit(
				cg->ctx,
				loc,
				slice,
				tc,
				rvalues,
				2,
				err
			);
			if(*err) goto RET;
			goto RET;
		}
		new = expr.expr;
		break;
	case TYPE_PAUL_CONST:
	case TYPE_PAUL_ABYSS:
	case TYPE_PAUL_VAR:
		if(!types_are_compatible(tc, expr.type, type)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, tc,
				"Cannot cast Pointer to Array of Unknown Length '%t' to pointer of type '%t' at %l\n",
				expr.type,
				type,
				loc
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}
		new = expr.expr;
		break;
	default:
		wyrt_diag(
			stderr, cg->identifiers, cg->strings, tc,
			"Cannot Cast Value of Type '%t' to Type '%t' at %l\n",
			expr.type,
			type,
			loc
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;
	}

RET:
	return new;
}	

static Expr gen_expr(CodeGen *cg, Type expected, size_t index, Scope *scope, Error *err)
{
	AstNode expr = cg->nodes[index];
	Expr ret;

	Type maybe_typedef = expected;
	expected = type_resolve(&scope->tc, expected);

	switch(expr.type) {
	case AST_INT_LIT:
		if(expr.int_lit.val <= UINT8_MAX) {
			ret.type.type = TYPE_PRIMITIVE_U8;
		} else if(expr.int_lit.val <= UINT16_MAX) {
			ret.type.type = TYPE_PRIMITIVE_U16;
		} else if(expr.int_lit.val <= UINT32_MAX) {
			ret.type.type = TYPE_PRIMITIVE_U32;
		} else {
			ret.type.type = TYPE_PRIMITIVE_U64;
		}

		ret.expr = cg->be.rvalue_int_lit(cg->ctx, expr.int_lit.val, ret.type.type, err);
		if(*err) goto RET;
		break;

	case AST_IDENT: {
		for(size_t i = 0; i < scope->var_count; i++) {
			if(scope->vars[i].id == expr.ident.id) {
				if(!scope->vars[i].declared) {
					wyrt_diag(
						stderr, cg->identifiers, cg->strings, &scope->tc,
					   "Cannot use variable '%i' before it is declared at %l\n",
				   		expr.ident.id,
				 		&expr.com.debug
					);		
					*err = ERROR_UNEXPECTED_DATA;
					goto RET;
				}
				ret.expr = cg->be.rvalue_from_lvalue(scope->be_vars[i]);
				ret.type = scope->vars[i].type;
				goto RET;
			}
		}
		for(size_t i = 0; i < scope->param_count; i++) {
			if(scope->params[i].id == expr.ident.id) {
				ret.expr = scope->be_params[i];
				ret.type = scope->params[i].type;
				goto RET;
			}	
		}
		wyrt_diag(
			stderr, cg->identifiers, cg->strings, &scope->tc,
			"Undeclared variable '%i' at %l\n",
			expr.ident.id,
			&expr.com.debug
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;
	} break;

	case AST_COMP_EQ:
	case AST_COMP_GE:
	case AST_COMP_LE:
	case AST_COMP_NE:
	case AST_COMP_GT:
	case AST_COMP_LT:
	case AST_LOGIC_AND:
	case AST_LOGIC_OR:
	case AST_MUL:
	case AST_DIV:
	case AST_ADD:
	case AST_SUB: {
		Expr lhs, rhs;
		if(expr.type == AST_COMP_EQ
			|| expr.type == AST_COMP_GE
			|| expr.type == AST_COMP_LE
			|| expr.type == AST_COMP_NE
			|| expr.type == AST_COMP_GT
			|| expr.type == AST_COMP_LT
			|| (
				expected.type == TYPE_PAUL_CONST
				|| expected.type == TYPE_PAUL_ABYSS
				|| expected.type == TYPE_PAUL_VAR	
				|| expected.type == TYPE_POINTER_CONST
				|| expected.type == TYPE_POINTER_ABYSS
				|| expected.type == TYPE_POINTER_VAR
			)
		) {
			lhs = gen_expr(
				cg,
				(Type) {.type = TYPE_NONE},
				index + expr.binop.lhs,
				scope,
				err
			);
			if(*err) goto RET;

			rhs = gen_expr(
				cg,
				(Type) {.type = TYPE_NONE},
				index + expr.binop.rhs,
				scope,
				err
			);
			if(*err) goto RET;
		} else {
			lhs = gen_expr(cg, expected, index + expr.binop.lhs, scope, err);
			if(*err) goto RET;

			rhs = gen_expr(cg, expected, index + expr.binop.rhs, scope, err);
			if(*err) goto RET;
		}

		bool rhs_compatible = types_are_compatible(&scope->tc, rhs.type, lhs.type);
		bool lhs_compatible = types_are_compatible(&scope->tc, lhs.type, rhs.type);

		if(expected.type != TYPE_PAUL_CONST
			&& expected.type != TYPE_PAUL_ABYSS
			&& expected.type != TYPE_PAUL_VAR
			&& expected.type != TYPE_POINTER_CONST
			&& expected.type != TYPE_POINTER_ABYSS
			&& expected.type != TYPE_POINTER_VAR
		) {
			if(!lhs_compatible && !rhs_compatible) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot Perform Arithmetic on Incompatible Types '%t' and '%t' at %l\n",
					lhs.type,
					rhs.type,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}
		}

		if(!type_is_arithmetic(lhs.type)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Perform Arithmetic on non-arithmetic Type '%t' at %l\n",
				lhs.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		if(!type_is_arithmetic(rhs.type)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Perform Arithmetic on non-arithmetic Type '%t' at %l\n",
				rhs.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		if(rhs_compatible) {
			if(expr.type == AST_COMP_EQ
				|| expr.type == AST_COMP_GE
				|| expr.type == AST_COMP_LE
				|| expr.type == AST_COMP_NE
				|| expr.type == AST_COMP_GT
				|| expr.type == AST_COMP_LT
			) {
				ret.type = (Type) {.type = TYPE_PRIMITIVE_BOOL};
			} else {
				ret.type = lhs.type;
			}
			rhs.expr = cg->be.new_cast(
				cg->ctx,
				&expr.com.debug,
				rhs.expr,
				lhs.type,
				&scope->tc,
				err
			);
			if(*err) goto RET;

			ret.expr = cg->be.rvalue_binary_op(
				cg->ctx,
				&expr.com.debug,
				expr.type,
				ret.type,
				&scope->tc,
				lhs.expr,
				rhs.expr,
				err
			);
			if(*err) goto RET;
		} else if(expected.type == TYPE_PAUL_CONST
			|| expected.type == TYPE_PAUL_ABYSS
			|| expected.type == TYPE_PAUL_VAR
			|| expected.type == TYPE_POINTER_CONST
			|| expected.type == TYPE_POINTER_ABYSS
			|| expected.type == TYPE_POINTER_VAR
		) {	
			
			WyrtRvalue ptr;
			WyrtRvalue offset;
			Type sign;
			if(lhs.type.type == TYPE_PAUL_CONST
				|| lhs.type.type == TYPE_PAUL_ABYSS
				|| lhs.type.type == TYPE_PAUL_VAR
			) {
				if(rhs.type.type < TYPE_PRIMITIVE_U8 || rhs.type.type > TYPE_PRIMITIVE_S64) {
					wyrt_diag(
						stderr, cg->identifiers, cg->strings, &scope->tc,
						"Cannot add two pointers '%t' and '%t' together at %l\n",
						lhs.type,
						rhs.type,
						&expr.com.debug
					);
					*err = ERROR_UNEXPECTED_DATA;
					goto RET;
				}

				ptr = lhs.expr;
				ret.type = lhs.type;
				offset = rhs.expr;
				if(rhs.type.type >= TYPE_PRIMITIVE_U8 && rhs.type.type <= TYPE_PRIMITIVE_U64) {
					sign = rhs.type;
					sign.type += TYPE_PRIMITIVE_S8 - TYPE_PRIMITIVE_U8;
					offset = cg->be.new_cast(
						cg->ctx,
						&expr.com.debug,
						offset,
						sign,
						&scope->tc,
						err
					);
					if(*err) goto RET;
				}
			} else if(rhs.type.type == TYPE_PAUL_CONST
				|| rhs.type.type == TYPE_PAUL_ABYSS
				|| rhs.type.type == TYPE_PAUL_VAR
			) {
				ptr = rhs.expr;
				ret.type = rhs.type;
				offset = lhs.expr;	
				if(lhs.type.type >= TYPE_PRIMITIVE_U8 && lhs.type.type <= TYPE_PRIMITIVE_U64) {
					sign = lhs.type;
					sign.type += TYPE_PRIMITIVE_S8 - TYPE_PRIMITIVE_U8;
					offset = cg->be.new_cast(
						cg->ctx,
						&expr.com.debug,
						offset,
						sign,
						&scope->tc,
						err
					);
					if(*err) goto RET;
				}
			} else {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot get pointer from arithmetic between non-pointer types '%t' and '%t' at %l\n",
					lhs.type,
					rhs.type,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			switch(expr.type) {
			case AST_ADD:
				break;
			case AST_SUB: {
				WyrtRvalue neg = cg->be.rvalue_int_lit(cg->ctx, -1, sign.type, err);
				if(*err) goto RET;

				offset = cg->be.rvalue_binary_op(
					cg->ctx,
					&expr.com.debug,
					AST_MUL,
					sign,
					&scope->tc,
					offset,
					neg,
					err
				);
				if(*err) goto RET;
			} break;
			default:
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Illegal operation between pointer type '%t' and integer type '%t' at %l\n",
					lhs.type,
					rhs.type,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			WyrtLvalue elem = cg->be.lvalue_subscript(
				cg->ctx,
				&expr.com.debug,
				ptr,
				offset,
				err
			);
			if(*err) goto RET;

			ret.expr = cg->be.rvalue_address(cg->ctx, &expr.com.debug, elem, err);
			if(*err) goto RET;
		} else {
			if(expr.type == AST_COMP_EQ
				|| expr.type == AST_COMP_GE
				|| expr.type == AST_COMP_LE
				|| expr.type == AST_COMP_NE
				|| expr.type == AST_COMP_GT
				|| expr.type == AST_COMP_LT
			) {
				ret.type = (Type) {.type = TYPE_PRIMITIVE_BOOL};
			} else {
				ret.type = rhs.type;
			}
			lhs.expr = cg->be.new_cast(
				cg->ctx,
				&expr.com.debug,
				lhs.expr,
				rhs.type,
				&scope->tc,
				err
			);
			if(*err) goto RET;

			ret.expr = cg->be.rvalue_binary_op(
				cg->ctx,
				&expr.com.debug,
				expr.type,
				ret.type,
				&scope->tc,
				lhs.expr,
				rhs.expr,
				err
			);
			if(*err) goto RET;
		}
	} break;

	case AST_LOGIC_NOT: {
		Expr val = gen_expr(cg, expected, index + expr.unary_op.val, scope, err);
		if(*err) goto RET;

		if(!type_is_arithmetic(val.type)
			&& !(
				val.type.type == TYPE_POINTER_CONST
				|| val.type.type == TYPE_POINTER_ABYSS
				|| val.type.type == TYPE_POINTER_VAR
		)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Perform Arithmetic on non-arithmetic Type '%t' at %l\n",
				val.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		ret.expr = cg->be.rvalue_unary_op(
			cg->ctx,
			&expr.com.debug,
			expr.type,
			TYPE_PRIMITIVE_BOOL,
			val.expr,
			err
		);
		if(*err) goto RET;

		ret.type = (Type) {TYPE_PRIMITIVE_BOOL};
	} break;

	case AST_FN_CALL:
		ret = gen_fn_call(cg, index, scope, err);
		if(*err) goto RET;
		break;

	case AST_DEREF: {
		Type ptr_type = types_get_ptr(&scope->tc, expected, TYPE_POINTER_CONST);
		Expr ptr = gen_expr(cg, ptr_type, index + expr.unary_op.val, scope, err);
		if(*err) goto RET;

		if(ptr.type.type != TYPE_POINTER_CONST
			&& ptr.type.type != TYPE_POINTER_VAR
			&& ptr.type.type != TYPE_PAUL_CONST
			&& ptr.type.type != TYPE_PAUL_VAR
		) {
			if(ptr.type.type == TYPE_POINTER_ABYSS
				|| ptr.type.type == TYPE_PAUL_ABYSS
			) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot read data from Abyssal Pointer at %l\n",
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Dereference non-Pointer Type '%t' at %l\n",
				ptr.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}
		
		WyrtLvalue *lval = cg->be.lvalue_deref(cg->ctx, &expr.com.debug, ptr.expr, err);
		if(*err) goto RET;
		ret.expr = cg->be.rvalue_from_lvalue(lval);
		ret.type = scope->tc.types[ptr.type.pointer.base];
	} break;
	
	case AST_ADDR: {
		Lvalue val = gen_lvalue(cg, index + expr.unary_op.val, scope, err);
		if(*err) goto RET;

		ret.expr = cg->be.rvalue_address(cg->ctx, &expr.com.debug, val.lvalue, err);
		if(*err) goto RET;

		ret.type = types_get_ptr(
			&scope->tc,
			val.type,
			val.read ? (val.mut ? TYPE_POINTER_VAR : TYPE_POINTER_CONST) : TYPE_POINTER_ABYSS
		);
	} break;

	case AST_CHAR_LIT: {
		ret.expr = cg->be.rvalue_int_lit(cg->ctx, expr.char_lit.val, TYPE_PRIMITIVE_U8, err);
		if(*err) goto RET;
		ret.type.type = TYPE_PRIMITIVE_U8;
	} break;

	case AST_ARRAY_LIT: {
		if(expected.type != TYPE_ARRAY) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Coerce Array Literal to non-Array Type '%t' at %l\n",
				expected,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		if(expected.array.len && expected.array.len != expr.array_lit.elem_count) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Coerce Array Literal of Length %z to Array of Length %z at %l\n",
				expr.array_lit.elem_count,
				expected.array.len,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		Type elem_type = scope->tc.types[expected.array.base];

		WyrtRvalue *elems = malloc(sizeof(*elems) * expr.array_lit.elem_count);
		CHECK_MALLOC(elems);

		size_t elem_index = index + expr.array_lit.elems;
		for(size_t i = 0; i < expr.array_lit.elem_count; i++) {
			elems[i] = gen_expr(
				cg,
				elem_type,
				elem_index,
				scope,
				err
			).expr;
			if(*err) goto ARRAY_LIT_CLEAN;
			elem_index += cg->nodes[elem_index].com.next;
		}

		ret.expr = cg->be.rvalue_array_lit(
			cg->ctx,
			&expr.com.debug,
			expected,
			&scope->tc,
			elems,
			expr.array_lit.elem_count,
			err
		);
		if(*err) goto RET;

		ret.type = (Type) {
			.array = {
				.type = TYPE_ARRAY,
				.base = expected.array.base,
			   	.len = expr.array_lit.elem_count	
			},
		};

ARRAY_LIT_CLEAN:
		free(elems);
		goto RET;
	} break;

	case AST_SUBSCRIPT: {
		Expr arr = gen_expr(
			cg,
			(Type) {.type = TYPE_NONE},
			index + expr.subscript.arr,
			scope,
			err
		);
		if(*err) goto RET;
		if(!type_is_subscriptable(&scope->tc, arr.type)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Subscript non-Subscriptable Type '%t' at %l\n",
				arr.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}
		if(arr.type.type == TYPE_SLICE_ABYSS
			|| arr.type.type == TYPE_POINTER_ABYSS
		) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Read Data from abyssal Pointer at %l\n",
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		Expr arr_index = gen_expr(
			cg,
			(Type) {.type = TYPE_PRIMITIVE_U64},
			index + expr.subscript.index,
			scope,
			err
		);
		if(*err) goto RET;

		if(arr.type.type == TYPE_SLICE_CONST
			|| arr.type.type == TYPE_SLICE_VAR
		) {
			arr.expr = cg->be.rvalue_field(
				cg->ctx,
				&expr.com.debug,
				arr.expr,
				arr.type,
				&scope->tc,
				0,
				err
			);
			if(*err) goto RET;
			arr.type.type -= TYPE_SLICE_CONST - TYPE_POINTER_CONST;
		}

		WyrtLvalue subs = cg->be.lvalue_subscript(
			cg->ctx,
			&expr.com.debug,
			arr.expr,
			arr_index.expr,
			err
		);
		if(*err) goto RET;

		ret.expr = cg->be.rvalue_from_lvalue(subs);
		ret.type = scope->tc.types[arr.type.pointer.base];
	} break;

	case AST_STRUCT_LIT: {
		if(expected.type != TYPE_STRUCT) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Coerce Struct-Literal to non-struct Type '%t' at %l\n",
				expected,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}
		
		if(!expr.struct_lit.parent_id) {
			if(!expected.type) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot Instantiate Anonymous Struct Literal without any Destination Type "
					"at %l\n",
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}


			if(expr.struct_lit.member_count > expected.struct_type.member_count) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot Coerce Struct-Literal with %z members to struct Type '%t' "
					"with %z members at %l\n",
					expr.struct_lit.member_count,
					expected,
					expected.struct_type.member_count,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}
		} else {
			size_t named = type_lookup_id(&scope->tc, expr.struct_lit.parent_id);
			if(named == SIZE_MAX) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Could not find a type called '%i' at %l\n",
					expr.struct_lit.parent_id,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			if(scope->tc.types[named].type != TYPE_STRUCT) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot create Struct Literal of non-Struct Type '%t' at %l\n",
					named,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			if(maybe_typedef.type == TYPE_TYPEDEF) {
				size_t name = maybe_typedef.typdef.id;
				while(expr.struct_lit.parent_id != maybe_typedef.typdef.id) {
					maybe_typedef = scope->tc.types[maybe_typedef.typdef.backing];
					if(maybe_typedef.type != TYPE_TYPEDEF) break;
				}	
				if(maybe_typedef.type != TYPE_TYPEDEF) {
					wyrt_diag(
						stderr, cg->identifiers, cg->strings, &scope->tc,
						"Cannot Coerce Named Struct Literal ('%i') into "
						"different name ('%i') at %l\n",
						expr.struct_lit.parent_id,
						name,
						&expr.com.debug
					);
					*err = ERROR_UNEXPECTED_DATA;
					goto RET;
				}
			}

			if(!types_are_compatible(&scope->tc, maybe_typedef, scope->tc.types[named])) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Struct Literal of type '%t' cannot be coerced into Struct Type '%t' at %l\n",
					scope->tc.types[named],
					maybe_typedef,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}
		}

		WyrtRvalue *members = malloc(sizeof(*members) * expected.struct_type.member_count);
		CHECK_MALLOC(members);

		AstNode const *member_name = &cg->nodes[index + expr.struct_lit.member_names];
		size_t member_value_index = index + expr.struct_lit.member_values;
		for(size_t i = 0; i < expr.struct_lit.member_count; i++) {
			bool found = false;
			assert(member_name->type == AST_IDENT);
			size_t id = member_name->ident.id;

			for(size_t j = 0; j < expected.struct_type.member_count; j++) {
				if(expected.struct_type.member_name_ids[j] == id) {
					members[j] = gen_expr(
						cg,
						scope->tc.types[expected.struct_type.member_types[i]],
						member_value_index,
						scope,
						err
					).expr;
					if(*err) {
						free(members);
						goto RET;
					}
					found = true;
					break;
				}
			}

			if(!found) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"No member '%i' in Struct-Type '%t' at %l\n",
					id,
					expected
				);
				*err = ERROR_UNEXPECTED_DATA;
				free(members);
				goto RET;
			}

			member_value_index += cg->nodes[member_value_index].com.next;
			member_name += member_name->com.next;
		}

		for(size_t i = 0; i < expected.struct_type.member_count; i++) {
			if(!members[i]) {
				members[i] = cg->be.rvalue_null(
					cg->ctx,
					scope->tc.types[expected.struct_type.member_types[i]],
					&scope->tc,
					err
				);

				if(*err) {
					free(members);
					goto RET;
				}
			}
		}

		ret.expr = cg->be.rvalue_struct_lit(
			cg->ctx,
			&expr.com.debug,
			expected,
			&scope->tc,
			members,
			expected.struct_type.member_count,
			err
		);
		if(*err) goto RET;
		ret.type = expected;

		free(members);
	} break;

	case AST_STRUCT_ACCESS: {
		Expr parent = gen_expr(
			cg,
			(Type) {.type = TYPE_NONE},
			index + expr.struct_access.parent,
			scope,
			err
		);
		if(*err) goto RET;

		ret.expr = NULL;
		switch(parent.type.type) {
		case TYPE_STRUCT: {
			for(size_t i = 0; i < parent.type.struct_type.member_count; i++) {
				if(parent.type.struct_type.member_name_ids[i] == expr.struct_access.member_id) {
					ret.expr = cg->be.rvalue_field(
						cg->ctx,
						&expr.com.debug,
						parent.expr,
						parent.type,
						&scope->tc,
						i,
						err
					);
					if(*err) goto RET;
					ret.type = scope->tc.types[parent.type.struct_type.member_types[i]];
					break;
				}
			}

			if(!ret.expr) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"No Member '%i' in struct '%t' at %l\n",
					expr.struct_access.member_id,
					parent.type,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}
		} break;

		case TYPE_SLICE_CONST:
		case TYPE_SLICE_ABYSS:
		case TYPE_SLICE_VAR:
			if(expr.struct_access.member_id == ID_BUILTIN_PTR) {
				ret.expr = cg->be.rvalue_field(
					cg->ctx,
					&expr.com.debug,
					parent.expr,
					parent.type,
					&scope->tc,
					0,
					err
				);
				if(*err) goto RET;
				ret.type = parent.type;
				ret.type.type += TYPE_PAUL_CONST - TYPE_SLICE_CONST;
			} else if(expr.struct_access.member_id == ID_BUILTIN_LEN) {
				ret.expr = cg->be.rvalue_field(
					cg->ctx,
					&expr.com.debug,
					parent.expr,
					parent.type,
					&scope->tc,
					0,
					err
				);
				if(*err) goto RET;
				ret.type.type = TYPE_PRIMITIVE_U64;
			} else {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"No Member '%i' in slice at %l\n",
					expr.struct_access.member_id,
					&expr.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}
			break;

		default:
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Access Member of non-struct and non-slice Type %t at %l\n",
				parent.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

	} break;

	case AST_STRING_LIT:
	case AST_ZSTRING_LIT: {
		ret.type = types_get_ptr(&scope->tc, (Type) {.type = TYPE_PRIMITIVE_U8}, TYPE_SLICE_CONST);

		WyrtRvalue vals[2];
		vals[0] = cg->be.rvalue_cstring_lit(
			cg->ctx,
			&expr.com.debug,
			cg->strings[expr.string_lit.id],
			err
		);
		if(*err) goto RET;

		vals[1] = cg->be.rvalue_int_lit(
			cg->ctx,
			strlen(cg->strings[expr.string_lit.id]),
			TYPE_PRIMITIVE_U64,
			err
		);
		if(*err) goto RET;

		ret.expr = cg->be.rvalue_struct_lit(
			cg->ctx,
			&expr.com.debug,
			ret.type,
			&scope->tc,
			vals,
			2,
			err
		);
		if(*err) goto RET;
	} break;

	case AST_CSTRING_LIT: {
		ret.type = types_get_ptr(&scope->tc, (Type) {.type = TYPE_PRIMITIVE_U8}, TYPE_PAUL_CONST);

		ret.expr = cg->be.rvalue_cstring_lit(
			cg->ctx,
			&expr.com.debug,
			cg->strings[expr.string_lit.id],
			err
		);
		if(*err) goto RET;	
	} break;

	case AST_ARROW: {
		Expr parent = gen_expr(
			cg,
			(Type) {.type = TYPE_NONE},
			index + expr.struct_access.parent,
			scope,
			err
		);
		if(*err) goto RET;
		if(parent.type.type != TYPE_POINTER_CONST
			&& parent.type.type != TYPE_POINTER_ABYSS
			&& parent.type.type != TYPE_POINTER_VAR
		) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Dereference non-pointer Type '%t' at %l\n",
				parent.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		Type parent_struct = scope->tc.types[parent.type.pointer.base];
		parent_struct = type_resolve(&scope->tc, parent_struct);

		if(parent_struct.type != TYPE_STRUCT) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Access Member of non-struct Type '%t' at %l\n",
				parent_struct,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		ret.expr = NULL;
		for(size_t i = 0; i < parent_struct.struct_type.member_count; i++) {
			if(parent_struct.struct_type.member_name_ids[i] == expr.struct_access.member_id) {
				WyrtLvalue *lval = cg->be.lvalue_deref_field(
					cg->ctx,
					&expr.com.debug,
					parent.expr,
					parent_struct,
					&scope->tc,
					i,
					err
				);
				if(*err) goto RET;
				ret.expr = cg->be.rvalue_from_lvalue(lval);
				ret.type = scope->tc.types[parent_struct.struct_type.member_types[i]];
			}
		}
		if(!ret.expr) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"No Members '%i' in struct '%t' at %l\n",
				expr.struct_access.member_id,
				parent.type,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}
	} break;

	default:
		wyrt_diag(
			stderr, cg->identifiers, cg->strings, &scope->tc,
			"Expected Expression at %l\n",
			&expr.com.debug
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;
	}


RET:
	if(!*err) {
		types_register_nexist(&scope->tc, ret.type, err);
		if(*err) goto RET_FAIL;
		ret.type = type_resolve(&scope->tc, ret.type);
		if(expected.type && !types_are_compatible(&scope->tc, ret.type, expected)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Coerce between Expression Type '%t' and Expected '%t' at %l\n",
				ret.type,
				expected,
				&expr.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET_FAIL;
		} else if(expected.type && !types_are_equal(ret.type, expected)) {
			ret.expr = gen_cast(cg, ret, expected, &scope->tc, &expr.com.debug, err);
			ret.type = expected;
		}
	}
RET_FAIL:
	return ret;
}

static Expr gen_fn_call(CodeGen *cg, size_t index, Scope *scope, Error *err)
{
	Expr ret;
	DynArr args;
	dynarr_init(&args, sizeof(WyrtRvalue));

	AstNode expr = cg->nodes[index];
	bool found = false;
	FnSig sig;
	WyrtFunction fn;
	for(size_t i = 0; i < cg->fn_count; i++) {
		if(cg->fn_sigs[i].id == expr.fn_call.fn_id) {
			found = true;
			sig = cg->fn_sigs[i];
			fn = cg->fns[i]; 
			break;
		}
	}
	if(!found) {
		wyrt_diag(
			stderr, cg->identifiers, NULL, NULL,
			"No Function '%i' at %l\n",
			expr.fn_call.fn_id,
			&expr.com.debug
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;
	}
	
	ret.type = sig.ret;

	if(expr.fn_call.arg_count != sig.arg_count) {
		wyrt_diag(
			stderr, cg->identifiers, cg->strings, &scope->tc,
			"Expected %z arguments to function call, found %z at %l\n",
			sig.arg_count,
			expr.fn_call.arg_count,
			&expr.com.debug
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;	
	}

	size_t arg_idx = index + expr.fn_call.args;
	for(size_t i = 0; i < sig.arg_count; i++) {
		Expr arg = gen_expr(cg, sig.args[i], arg_idx, scope, err);
		if(*err) goto RET;

		if(arg.type.type == TYPE_SLICE_CONST
			|| arg.type.type == TYPE_SLICE_ABYSS
			|| arg.type.type == TYPE_SLICE_VAR
		) {
			WyrtRvalue ptr = cg->be.rvalue_field(
				cg->ctx,
				&expr.com.debug,
				arg.expr,
				arg.type,
				&scope->tc,
				0,
				err
			);
			if(*err) goto RET;

			WyrtRvalue len = cg->be.rvalue_field(
				cg->ctx,
				&expr.com.debug,
				arg.expr,
				arg.type,
				&scope->tc,
				1,
				err
			);
			if(*err) goto RET;
			
			dynarr_push(&args, &ptr, err);
			if(*err) goto RET;

			dynarr_push(&args, &len, err);
			if(*err) goto RET;
		} else {
			dynarr_push(&args, &arg.expr, err);
			if(*err) goto RET;
		}

		arg_idx += cg->nodes[arg_idx].com.next;
	}

	ret.expr = cg->be.rvalue_fn_call(
		cg->ctx,
		&expr.com.debug,
		fn,
		args.data,
		args.count,
		err
	);
	if(*err) goto RET;

RET:
	dynarr_clean(&args);
	return ret;
}

static WyrtLvalue gen_var_decl(
	CodeGen *cg,
	size_t index,
	WyrtBlock *block,
	Var *var,
	Scope *scope,
	Error *err
)
{
	WyrtLvalue be_var = NULL;

	AstNode statement = cg->nodes[index];

	Type type = type_from_ast(
		&scope->tc,
		cg->nodes,
		index + statement.var_decl.data_type,
		err
	);
	if(*err) goto RET;

	if(type.type == TYPE_ARRAY) {
		if(type.array.len == 0) {
			if(!statement.var_decl.initial) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot Infer Length of Array '%i' when no Initializer is present at %l\n",
					statement.var_decl.id,
					&statement.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			if(cg->nodes[index + statement.var_decl.initial].type != AST_ARRAY_LIT) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope->tc,
					"Cannot Initialize Array '%i' with Value that is not an array literal at %l\n",
					statement.var_decl.id,
					&statement.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			type.array.len = cg->nodes[index + statement.var_decl.initial].array_lit.elem_count;
		}
	}

	*var = (Var) {
		.id = statement.var_decl.id,
		.type = type,
		.mut = statement.var_decl.mut,
		.declared = false,
	};

	be_var = cg->be.block_new_variable(
		cg->ctx,
		&statement.com.debug,
		block,
		type,
		&scope->tc,
		id_get(cg->identifiers, statement.var_decl.id),
		err
	);
	if(*err) goto RET;

RET:
	return be_var;
}

static Lvalue gen_lvalue(CodeGen *cg, size_t index, Scope *scope, Error *err)
{
	Lvalue ret = { 0 };
	AstNode var = cg->nodes[index];

	switch(var.type) {
	case AST_IDENT: {
		for(size_t i = 0; i < scope->var_count; i++) {
			if(scope->vars[i].id == var.ident.id) {
				if(!scope->vars[i].declared) {
					wyrt_diag(
						stderr, cg->identifiers, cg->strings, &scope->tc,
						"Cannot Assign to Variable '%i' at %l before it is Declared!\n",
						var.ident.id,
						&var.com.debug
					);
					*err = ERROR_UNEXPECTED_DATA;
					goto RET;
				}

				ret.type = scope->vars[i].type;
				ret.lvalue = scope->be_vars[i];
				ret.mut = scope->vars[i].mut;
				ret.read = true;
				goto RET;
			}
		}

		wyrt_diag(
			stderr, cg->identifiers, cg->strings, &scope->tc,
			"Cannot Assign to Undeclared Variable '%i' at %l\n",
			var.ident.id,
			&var.com.debug
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;
	} break;	

	case AST_DEREF: {
		Expr ptr = gen_expr(cg, (Type) {.type = TYPE_NONE}, index + var.unary_op.val, scope, err);
		if(*err) goto RET;

		if(ptr.type.type != TYPE_POINTER_ABYSS
			&& ptr.type.type != TYPE_POINTER_VAR
		) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Dereference non-Pointer Type '%t' at %l\n",
				ptr.type,
				&var.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		ret.lvalue = cg->be.lvalue_deref(
			cg->ctx,
			&var.com.debug,
			ptr.expr,
			err
		);
		if(*err) goto RET;
		ret.type = scope->tc.types[ptr.type.pointer.base];
		ret.mut = !(ptr.type.type == TYPE_POINTER_CONST);
		ret.read = !(ptr.type.type == TYPE_POINTER_ABYSS);
	} break;

	case AST_STRUCT_ACCESS: {
		Lvalue parent = gen_lvalue(
			cg,
			index + var.struct_access.parent,
			scope,
			err
		);
		if(*err) goto RET;	

		if(parent.type.type != TYPE_STRUCT) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Access Member in non-struct Type '%t' at %l\n",
				parent.type,
				&var.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		size_t field = SIZE_MAX;
		for(size_t i = 0; i < parent.type.struct_type.member_count; i++) {
			if(parent.type.struct_type.member_name_ids[i] == var.struct_access.member_id) {
				field = i;
				ret.type = scope->tc.types[parent.type.struct_type.member_types[i]];
				break;
			}
		}

		if(field == SIZE_MAX) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"No Member '%i' in struct '%t' at %l\n",
				var.struct_access.member_id,
				parent.type,
				&var.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		ret.lvalue = cg->be.lvalue_field(
			cg->ctx,
			&var.com.debug,
			parent.lvalue,
			parent.type,
			&scope->tc,
			field,
			err
		);
		if(*err) goto RET;
		ret.mut = parent.mut;
		ret.read = parent.read;
	} break;

	case AST_SUBSCRIPT: {
		Expr arr = gen_expr(
			cg,
			(Type) {.type = TYPE_NONE},
			index + var.subscript.arr,
			scope,
			err
		);
		if(*err) goto RET;

		if(!type_is_subscriptable(&scope->tc, arr.type)) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot subscript non-Subscriptable Type '%t' at %l\n",
				arr.type,
				&var.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		Expr arr_index = gen_expr(
			cg,
			(Type) {.type = TYPE_PRIMITIVE_U64},
			index + var.subscript.index,
			scope,
			err
		);
		if(*err) goto RET;

		ret.lvalue = cg->be.lvalue_subscript(
			cg->ctx,
			&var.com.debug,
			arr.expr,
			arr_index.expr,
			err
		);
		if(*err) goto RET;

		switch(arr.type.type) {
		case TYPE_POINTER_CONST:
		case TYPE_SLICE_CONST:
			ret.mut = false;
			ret.read = true;
			break;
		case TYPE_POINTER_ABYSS:
		case TYPE_SLICE_ABYSS:
			ret.mut = true;
			ret.read = false;
			break;
		case TYPE_POINTER_VAR:
		case TYPE_SLICE_VAR:
			ret.mut = true;
			ret.read = true;
			break;
		case TYPE_ARRAY: {
			Lvalue lval = gen_lvalue(cg, var.subscript.arr, scope, err);
			if(*err) goto RET;
			ret.mut = lval.mut;
			ret.read = lval.read;
		} break;
		default: assert(0);
		}
		ret.type = scope->tc.types[arr.type.pointer.base];
	} break;

	case AST_ARROW: {
		Expr parent = gen_expr(
			cg,
			(Type) {.type = TYPE_NONE},
			index + var.struct_access.parent,
			scope,
			err
		);
		if(*err) goto RET;	

		if(parent.type.type != TYPE_POINTER_CONST
			&& parent.type.type != TYPE_POINTER_ABYSS
			&& parent.type.type != TYPE_POINTER_VAR
		) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Dereference non-pointer Type '%t' at %l\n",
				parent.type,
				&var.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		Type parent_struct = scope->tc.types[parent.type.pointer.base];

		parent_struct = type_resolve(&scope->tc, parent_struct);

		if(parent_struct.type != TYPE_STRUCT) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"Cannot Access Member in non-struct Type '%t' at %l\n",
				parent_struct,
				&var.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		size_t field = SIZE_MAX;
		for(size_t i = 0; i < parent_struct.struct_type.member_count; i++) {
			if(parent_struct.struct_type.member_name_ids[i] == var.struct_access.member_id) {
				field = i;
				ret.type = scope->tc.types[parent_struct.struct_type.member_types[i]];
				break;
			}
		}

		if(field == SIZE_MAX) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope->tc,
				"No Member '%i' in struct '%t' at %l\n",
				var.struct_access.member_id,
				parent_struct,
				&var.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		ret.lvalue = cg->be.lvalue_deref_field(
			cg->ctx,
			&var.com.debug,
			parent.expr,
			parent_struct,
			&scope->tc,
			field,
			err
		);
		if(*err) goto RET;
		ret.mut = !(parent.type.type == TYPE_POINTER_CONST);
		ret.read = !(parent.type.type == TYPE_POINTER_ABYSS);
	} break;
	
	default:
		wyrt_diag(
			stderr, cg->identifiers, cg->strings, &scope->tc,
			"Expected Lvalue at %l\n",
			&var.com.debug
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;
		break;	
	}

RET:
	if(!*err) {
		types_register_nexist(&scope->tc, ret.type, err);
		if(*err) goto RET_FAIL;
	}
RET_FAIL:
	return ret;
}

static void gen_block(
	CodeGen *cg,
	size_t index,
	WyrtBlock *be_block,
	WyrtFunction fn,
	Type ret_type,
	bool *returned,
	WyrtLvalue ret_val,
	WyrtBlock final_block,
	const Scope *parent,
	Error *err
);

static void gen_if(
	CodeGen *cg,
	size_t index,
	WyrtBlock *be_block,
	WyrtFunction fn,
	Type ret_type,
	bool *returned,
	WyrtLvalue ret_val,
	WyrtBlock final_block,
	Scope *parent,
	Error *err
)
{
	Scope new;
	scope_init(&new, parent, err);
	if(*err) goto RET;

	AstNode statement = cg->nodes[index];

	Expr cond;
	if(statement.if_statement.decl) {
		new.var_count += 1;
		new.vars = realloc(new.vars, sizeof(Var) * sizeof(new.var_count));
		CHECK_MALLOC(new.vars);
		new.be_vars = realloc(new.be_vars, sizeof(WyrtLvalue) * sizeof(new.var_count));
		CHECK_MALLOC(new.be_vars);

		size_t decl_index = index + statement.if_statement.decl;
		AstNode decl = cg->nodes[decl_index];
		assert(decl.type == AST_VAR_DECL);
		new.vars[new.var_count - 1] = (Var) {
			.id = decl.var_decl.id,
			.type = type_from_ast(
				&parent->tc,
				cg->nodes,
				decl_index + decl.var_decl.data_type,
				err
			),
			.mut = decl.var_decl.mut,
			.declared = true,
		};
		if(*err) goto RET;

		new.be_vars[new.var_count - 1] = cg->be.block_new_variable(
			cg->ctx,
			&decl.com.debug,
			*be_block,
			new.vars[new.var_count - 1].type,
			&parent->tc,
			id_get(cg->identifiers, decl.var_decl.id),
			err
		);
		if(*err) goto RET;

		if(!decl.var_decl.initial) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &parent->tc,
				"Declaration in if-statement not initialized at %l\n",
				&decl.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		Expr init = gen_expr(
			cg,
			new.vars[new.var_count - 1].type,
			index + statement.if_statement.decl + decl.var_decl.initial,
			parent,
			err
		);
		if(*err) goto RET;

		cg->be.block_add_assign(
			cg->ctx,
			&decl.com.debug,
			*be_block,
			new.be_vars[new.var_count - 1],
			init.expr,
			err
		);
		if(*err) goto RET;
	
		if(!statement.if_statement.condition) {
			cond.expr = cg->be.rvalue_from_lvalue(new.be_vars[new.var_count - 1]);
			cond.type = new.vars[new.var_count - 1].type;
		} else {
			cond = gen_expr(
				cg,
				(Type) {TYPE_NONE},
				index + statement.if_statement.condition,
				&new,
				err
			);
			if(*err) goto RET;
		}
	} else {
		cond = gen_expr(
			cg,
			(Type) {TYPE_NONE},
			index + statement.if_statement.condition,
			&new,
			err
		);
		if(*err) goto RET;
	}
	if(!types_are_compatible(&parent->tc, cond.type, (Type) { TYPE_PRIMITIVE_BOOL })) {
		wyrt_diag(
			stderr, cg->identifiers, cg->strings, &parent->tc,
			"Cannot coerce value of type '%t' into 'bool' at %l\n",
			cond.type,
			&statement.com.debug
		);
		*err = ERROR_UNEXPECTED_DATA;
		goto RET;
	}

	WyrtBlock true_block = cg->be.new_block(cg->ctx, fn, err);
	if(*err) goto RET;

	WyrtBlock after = cg->be.new_block(cg->ctx, fn, err);
	if(*err) goto RET;

	if(statement.if_statement.else_block) {
		WyrtBlock else_block = cg->be.new_block(cg->ctx, fn, err);
		if(*err) goto RET;

		cg->be.block_end_with_cond(
			cg->ctx,
			&statement.com.debug,
			*be_block,
			cond.expr,
			true_block,
			else_block,
			err
		);
		if(*err) goto RET;
		
		bool true_returns = false;
		gen_block(
			cg,
			index + statement.if_statement.block,
			&true_block,
			fn,
			ret_type,
			&true_returns,
			ret_val,
			final_block,
			&new,
			err
		);
		if(*err) goto RET;

		bool false_returns = false;
		gen_block(
			cg,
			index + statement.if_statement.else_block,
			&else_block,
			fn,
			ret_type,
			&false_returns,
			ret_val,
			final_block,
			&new,
			err
		);
		if(*err) goto RET;

		if(!true_returns) {
			cg->be.block_end_with_jump(
				cg->ctx,
				&statement.com.debug,
				true_block,
				after,
				err
			);
			if(*err) goto RET;
		}

		if(!false_returns) {
			cg->be.block_end_with_jump(
				cg->ctx,
				&statement.com.debug,
				else_block,
				after,
				err
			);
			if(*err) goto RET;
		}

		*returned = true_returns && false_returns;
	} else {
		cg->be.block_end_with_cond(
			cg->ctx,
			&statement.com.debug,
			*be_block,
			cond.expr,
			true_block,
			after,
			err
		);
		if(*err) goto RET;

		gen_block(
			cg,
			index + statement.if_statement.block,
			&true_block,
			fn,
			ret_type,
			returned,
			&new,
			ret_val,
			final_block,
			err
		);
		if(*err) goto RET;

		cg->be.block_end_with_jump(
			cg->ctx,
			&statement.com.debug,
			true_block,
			after,
			err
		);
		if(*err) goto RET;
	}

	*be_block = after;

RET:
	scope_clean(&new);
	return;
}

static void gen_block(
	CodeGen *cg,
	size_t index,
	WyrtBlock *be_block,
	WyrtFunction fn,
	Type ret_type,
	bool *returned,
	WyrtLvalue ret_val,
	WyrtBlock final_block,
	const Scope *parent,
	Error *err
)
{
	Scope scope;
	DynArr be_vars;
	dynarr_init(&be_vars, sizeof(WyrtLvalue));
	DynArr vars;
	dynarr_init(&vars, sizeof(Var));

	AstNode block = cg->nodes[index];

	scope_init(&scope, parent, err);
	if(*err) goto RET;

	size_t statement_index = index + block.block.statements;
	bool has_next;
	do {
		AstNode statement = cg->nodes[statement_index];

		if(statement.type == AST_VAR_DECL) {
			Var var;
			WyrtLvalue be_var = gen_var_decl(cg, statement_index, *be_block, &var, &scope, err);
			if(*err) {
				dynarr_clean(&vars);
				dynarr_clean(&be_vars);
				goto RET;
			}

			dynarr_push(&be_vars, &be_var, err);
			if(*err) {
				dynarr_clean(&vars);
				dynarr_clean(&be_vars);
				goto RET;
			}

			dynarr_push(&vars, &var, err);
			if(*err) {
				dynarr_clean(&vars);
				dynarr_clean(&be_vars);
				goto RET;
			}
		}

		has_next = cg->nodes[statement_index].com.next != 0;
		statement_index += statement.com.next;
	} while(has_next);

	if(vars.count > 0) {
		scope.be_vars = realloc(
			scope.be_vars,
			sizeof(WyrtLvalue) * (scope.var_count + be_vars.count)
		);
		CHECK_MALLOC(scope.be_vars);
		scope.vars = realloc(scope.vars, sizeof(Var) * (scope.var_count + vars.count));
		CHECK_MALLOC(scope.vars);
		memcpy(
			scope.be_vars + scope.var_count * sizeof(WyrtLvalue),
			be_vars.data,
			sizeof(WyrtLvalue) * be_vars.count
		);
		memcpy(
			scope.vars + scope.var_count * sizeof(Var),
			vars.data,
			sizeof(Var) * vars.count
		);
		scope.var_count = scope.var_count + vars.count;
	}

	size_t varnum = 0;
	statement_index = index + block.block.statements;
	has_next = !!block.block.statements;
	while (has_next) {
		AstNode statement = cg->nodes[statement_index];

		switch(statement.type) {
		case AST_IF: {
			gen_if(cg, statement_index, be_block, fn, ret_type, returned, ret_val, final_block, &scope, err);
			if(*err) goto RET;
		} break;

		case AST_DISCARD: {
			Expr expr = gen_expr(
				cg,
				(Type) {.type = TYPE_NONE},
				statement_index + statement.discard.value,
				&scope,
				err
			);
			if(*err) goto RET;
						
			cg->be.block_add_eval(
				cg->ctx,
				&statement.com.debug,
				*be_block,
				expr.expr,
				err
			);
			if(*err) goto RET;
		} break;

		case AST_FN_CALL: {
			bool found = false;
			for(size_t i = 0; i < cg->fn_count; i++) {
				if(cg->fn_sigs[i].id == statement.fn_call.fn_id) {
					if(cg->fn_sigs[i].ret.type != TYPE_PRIMITIVE_VOID) {
						wyrt_diag(
							stderr, cg->identifiers, cg->strings, &scope.tc,
							"Cannot implicitly discard return value of function '%i' at %l, "
							"Consider using the 'discard' keyword\n",
							statement.fn_call.fn_id,
							&statement.com.debug
						);
						*err = ERROR_UNEXPECTED_DATA;
						goto RET;
					}
					Expr val = gen_fn_call(cg, statement_index, &scope, err);
					if(*err) goto RET;
					cg->be.block_add_eval(
						cg->ctx,
						&statement.com.debug,
						*be_block,
						val.expr,
						err
					);
					if(*err) goto RET;
					found = true;
					break;
				}
			}

			if(found) break;

			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope.tc,
				"Undeclared Function '%i' at %l\n",
				statement.fn_call.fn_id,
				&statement.com.debug
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		} break;

		case AST_VAR_DECL: {
			if(statement.var_decl.initial) {
				Expr expr = gen_expr(
					cg,
					scope.vars[varnum].type,
					statement_index + statement.var_decl.initial,
					&scope,
					err
				);
				if(*err) goto RET;

				cg->be.block_add_assign(
					cg->ctx,
					&statement.com.debug,
					*be_block,
					scope.be_vars[varnum],
					expr.expr,
					err
				);
				if(*err) goto RET;
			} else {
				if(!scope.vars[varnum].mut) {
					fprintf(stderr, "Error: const Variable uninitialized at ");
					lexer_print_debug_to_file(stderr, &statement.com.debug);
					fprintf(stderr, "\n");
					*err = ERROR_UNDEFINED; // Prevent malformed program
					goto RET;
				}
			}
			scope.vars[varnum].declared = true;
			varnum += 1;
		} break;

		case AST_ASSIGN: {
			Lvalue lhs = gen_lvalue(
				cg,
				statement_index + statement.assign.var,
				&scope,
				err
			);
			if(*err) goto RET;

			if(!lhs.mut) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope.tc,
					"Cannot assign to const value at %l\n",
					&statement.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			Expr rhs = gen_expr(
				cg,
				lhs.type,
				statement_index + statement.assign.expr,
				&scope,
				err
			);
			if(*err) goto RET;

			cg->be.block_add_assign(
				cg->ctx,
				&statement.com.debug,
				*be_block,
				lhs.lvalue,
				rhs.expr,
				err
			);
			if(*err) goto RET;
		} break;

		case AST_ADD_ASSIGN:
		case AST_SUB_ASSIGN:
		case AST_MUL_ASSIGN:
		case AST_DIV_ASSIGN: {
			Lvalue lhs = gen_lvalue(
				cg,
				statement_index + statement.assign.var,
				&scope,
				err
			);
			if(*err) goto RET;

			if(!lhs.mut || !lhs.read) {
				wyrt_diag(
					stderr, cg->identifiers, cg->strings, &scope.tc,
					"Cannot Perform Compound Assignment on non-'var' Value at %l\n",
					&statement.com.debug
				);
				*err = ERROR_UNEXPECTED_DATA;
				goto RET;
			}

			Expr rhs = gen_expr(
				cg,
				lhs.type,
				statement_index + statement.assign.expr,
				&scope,
				err
			);
			if(*err) goto RET;

			cg->be.block_add_compound_assign(
				cg->ctx,
				&statement.com.debug,
				*be_block,
				lhs.lvalue,
				rhs.expr,
				statement.type,
				err
			);
			if(*err) goto RET;
		} break;
		
		case AST_RET:
			*returned = true;
			if(ret_type.type == TYPE_PRIMITIVE_VOID) {
				if(statement.ret.return_val) {
					fprintf(stderr, "Cannot Return a Value from a void function at ");
					lexer_print_debug_to_file(stderr, &statement.com.debug);
					fprintf(stderr, "\n");
					*err = ERROR_UNEXPECTED_DATA;
					goto RET;
				}

				cg->be.block_end_with_jump(
					cg->ctx,
					&statement.com.debug,
					*be_block,
					final_block,
					err
				);
				if(*err) goto RET;
			} else {
				Expr val = gen_expr(
					cg,
					ret_type,
					statement_index + statement.ret.return_val,
					&scope,
					err
				);
				if(*err) goto RET;

				cg->be.block_add_assign(
					cg->ctx,
					&statement.com.debug,
					*be_block,
					ret_val,
					val.expr,
					err
				);
				if(*err) goto RET;

				cg->be.block_end_with_jump(
					cg->ctx,
					&statement.com.debug,
					*be_block,
					final_block,
					err
				);
				if(*err) goto RET;
			}
			break;

		default:
			fprintf(stderr, "Invalid Statement at ");
			lexer_print_debug_to_file(stderr, &statement.com.debug);
			fprintf(stderr, "\n");
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}
		has_next = cg->nodes[statement_index].com.next != 0;
		statement_index += cg->nodes[statement_index].com.next;
	}

RET:
	dynarr_clean(&be_vars);
	dynarr_clean(&vars);
	scope_clean(&scope);
	return;
}

static void gen_fn(
	CodeGen *cg,
	FnSig sig,
	size_t index,
	WyrtFunction fn,
	const Scope *global,
	Error *err
)
{
	const AstNode def = cg->nodes[index];
	assert(def.type == AST_FN_DEF);
	
	size_t block_index = index + def.fn_def.block;
	if(cg->nodes[block_index].type == AST_EXTERN) return;
	
	DynArr be_fn_params;
	dynarr_init(&be_fn_params, sizeof(WyrtParam));

	char *inner_name = NULL;

	Scope scope;
	scope_init(&scope, global, err);
	if(*err) goto RET;

	scope.be_params = malloc(sig.arg_count * sizeof(WyrtRvalue));	
	CHECK_MALLOC(scope.be_params);
	scope.params = malloc(sig.arg_count * sizeof(Var));
	CHECK_MALLOC(scope.params);
	scope.param_count = sig.arg_count;

	assert(cg->nodes[block_index].type == AST_BLOCK);

	size_t additional = 0;
	for(size_t i = 0; i < sig.arg_count; i++) {
		scope.params[i] = (Var) {
			.id = sig.arg_ids[i],
			.type = sig.args[i],
			.mut = false,
			.declared = true,
		};

		if(sig.args[i].type == TYPE_SLICE_CONST
			|| sig.args[i].type == TYPE_SLICE_ABYSS
			|| sig.args[i].type == TYPE_SLICE_VAR
		) {
			WyrtParam ptr = cg->be.function_get_param(
				cg->ctx,
				fn,
				i + additional,
				err
			);
			if(*err) goto RET;

			dynarr_push(&be_fn_params, &ptr, err);
			if(*err) goto RET;

			WyrtParam len = cg->be.function_get_param(
				cg->ctx,
				fn,
				i + additional + 1,
				err
			);
			if(*err) goto RET;

			dynarr_push(&be_fn_params, &len, err);
			if(*err) goto RET;

			WyrtRvalue vals[2];
			vals[0] = cg->be.rvalue_from_param(ptr);
			vals[1] = cg->be.rvalue_from_param(len);

			size_t type_refs[2];
			Type ptr_type = (Type) {
				.pointer = {
					.type = TYPE_POINTER_CONST + (sig.args[i].type - TYPE_SLICE_CONST),
					.base = sig.args[i].slice.base,
				},
			};
			type_refs[0] = types_register_nexist(&scope.tc, ptr_type, err);
			if(*err) goto RET;

			Type len_type = (Type) {.type = TYPE_PRIMITIVE_U64};
			type_refs[1] = types_register_nexist(&scope.tc, len_type, err);
			if(*err) goto RET;

			size_t ids[2] = {0, 1};
			Type s = (Type) {
				.struct_type = {
					.type = TYPE_STRUCT,
					.member_types = type_refs,
					.member_name_ids = ids,
					.member_count = 2,
				},
			};

			scope.be_params[i] = cg->be.rvalue_struct_lit(
				cg->ctx,
				NULL,
				s,
				&scope.tc,
				vals,
				2,
				err
			);
			if(*err) goto RET;

			additional += 1;
		} else {
			WyrtParam param = cg->be.function_get_param(
				cg->ctx,
				fn,
				i + additional,
				err
			);
			if(*err) goto RET;
			scope.be_params[i] = cg->be.rvalue_from_param(param);

			dynarr_push(&be_fn_params, &param, err);
			if(*err) goto RET;
		}
	}

	WyrtBlock be_block = cg->be.new_block(
		cg->ctx,
		fn,
		err
	);
	if(*err) goto RET;

	char *msg = NULL;
	size_t contract_index = (index + def.fn_def.fn_type) + cg->nodes[index + def.fn_def.fn_type].fn_type.contracts;
	while(contract_index) {
		if(cg->nodes[contract_index].type == AST_CONTRACT_PRE) {
			Expr expr = gen_expr(
				cg,
				(Type) {TYPE_PRIMITIVE_BOOL},
				contract_index + cg->nodes[contract_index].contract_cond.expr,
				&scope,
				err
			);
			if(*err) {
				free(msg);
				goto RET;
			}

			int msg_len = snprintf(
				NULL,
				0,
				"[CONTRACT] Pre-condition failed at %s:%"PRIu32":%"PRIu32"\n",
				cg->nodes[contract_index].com.debug.file,
				cg->nodes[contract_index].com.debug.line,
				cg->nodes[contract_index].com.debug.col
			);
			msg = malloc(msg_len + 1);
			CHECK_MALLOC(msg);
			
			snprintf(
				msg,
				msg_len + 1,
				"[CONTRACT] Pre-condition failed at %s:%"PRIu32":%"PRIu32"\n",
				cg->nodes[contract_index].com.debug.file,
				cg->nodes[contract_index].com.debug.line,
				cg->nodes[contract_index].com.debug.col
			);

			cg->be.block_add_assert(
				cg->ctx,
				&cg->nodes[contract_index].com.debug,
				&be_block,
				expr.expr,
				msg,
				err
			);
			if(*err) {
				free(msg);
				goto RET;
			}
		}
		
		size_t next = cg->nodes[contract_index].com.next;
		contract_index = next ? contract_index + next : 0;
	}

	const AstNode *fn_type = &cg->nodes[index + def.fn_def.fn_type];

	Type ret_type = type_from_ast(
		&scope.tc,
		cg->nodes,
		(fn_type + fn_type->fn_type.ret_type) - cg->nodes,
		err
	);
	if(*err) goto RET;


	WyrtLvalue ret_var = NULL;
	WyrtRvalue ret_val = NULL;
	if(ret_type.type != TYPE_PRIMITIVE_VOID) {
		ret_var = cg->be.block_new_variable(
			cg->ctx,
			&def.com.debug,
			be_block,
			ret_type,
			&scope.tc,
			".ret",
			err
		);
		if(*err) goto RET;
		ret_val = cg->be.rvalue_from_lvalue(ret_var);
	}
	WyrtBlock final_block = cg->be.new_block(
		cg->ctx,
		fn,
		err
	);
	if(*err) goto RET;

	bool returned = false;
	gen_block(cg, block_index, &be_block, fn, sig.ret, &returned, ret_val, final_block, &scope, err);
	if(*err) goto RET;

	if(!returned) {
		if(sig.ret.type != TYPE_PRIMITIVE_VOID) {
			wyrt_diag(
				stderr, cg->identifiers, cg->strings, &scope.tc,
				"Non-Void Function '%i' does not return a value!\n",
				sig.id
			);
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}

		cg->be.block_end_with_jump(
			cg->ctx,
			NULL,
			be_block,
			final_block,
			err
		);
		if(*err) goto RET;
	}

	if(ret_type.type != TYPE_PRIMITIVE_VOID) {
		scope.var_count += 1;

		Var *new_vars = realloc(scope.vars, scope.var_count * sizeof(Var));
		CHECK_MALLOC(new_vars); // prevent leak on OOM
		scope.vars = new_vars;
		scope.vars[scope.var_count - 1] = (Var) {
			.id = ID_BUILTIN_HASH_RETURN,
			.type = ret_type,
			.mut = false,
			.declared = true,
		};

		WyrtLvalue *new_bevars = realloc(scope.be_vars, scope.var_count * sizeof(WyrtLvalue));
		CHECK_MALLOC(new_bevars);
		scope.be_vars = new_bevars;
		scope.be_vars[scope.var_count - 1] = ret_var;
	}

	contract_index = (index + def.fn_def.fn_type) + cg->nodes[index + def.fn_def.fn_type].fn_type.contracts;
	while(contract_index) {
		if(cg->nodes[contract_index].type == AST_CONTRACT_POST) {
			Expr expr = gen_expr(
				cg,
				(Type) {TYPE_PRIMITIVE_BOOL},
				contract_index + cg->nodes[contract_index].contract_cond.expr,
				&scope,
				err
			);
			if(*err) {
				free(msg);
				goto RET;
			}

			int msg_len = snprintf(
				NULL,
				0,
				"[CONTRACT] Post-condition failed at %s:%"PRIu32":%"PRIu32"\n",
				cg->nodes[contract_index].com.debug.file,
				cg->nodes[contract_index].com.debug.line,
				cg->nodes[contract_index].com.debug.col
			);
			msg = malloc(msg_len + 1);
			CHECK_MALLOC(msg);
			
			snprintf(
				msg,
				msg_len + 1,
				"[CONTRACT] Post-condition failed at %s:%"PRIu32":%"PRIu32"\n",
				cg->nodes[contract_index].com.debug.file,
				cg->nodes[contract_index].com.debug.line,
				cg->nodes[contract_index].com.debug.col
			);

			cg->be.block_add_assert(
				cg->ctx,
				&cg->nodes[contract_index].com.debug,
				&final_block,
				expr.expr,
				msg,
				err
			);
			if(*err) {
				free(msg);
				goto RET;
			}
		}
		
		size_t next = cg->nodes[contract_index].com.next;
		contract_index = next ? contract_index + next : 0;
	}
	cg->be.block_end_with_return(
		cg->ctx,
		&def.com.debug,
		final_block,
		ret_val,
		err
	);
	if(*err) goto RET;

RET:
	dynarr_clean(&be_fn_params);
	scope_clean(&scope);
	free(inner_name);
	return;
}

void codegen_gen(CodeGen *cg, const char *path, const char *ir_path, Error *err)
{
	assert(cg->nodes[0].type == AST_MODULE);
	DynArr sigs;
	dynarr_init(&sigs, sizeof(FnSig));
	DynArr fns;
	dynarr_init(&fns, sizeof(WyrtFunction));

	Scope global;
	scope_init(&global, NULL, err);
	if(*err) goto RET;
	
	const AstNode module = cg->nodes[0];

	size_t index = module.module.statements;
	bool has_next;
	do {
		if(cg->nodes[index].type == AST_TYPEDEF) {
			Type backing = type_from_ast(
				&global.tc,
				cg->nodes,
				index + cg->nodes[index].typdef.backing,
				err
			);
			if(*err) goto RET;

			size_t type_index = SIZE_MAX;
			for(size_t j = 0; j < global.tc.count; j++) {
				if(types_are_equal(backing, global.tc.types[j])) {
					type_index = j;
					break;
				}
			}
			for(size_t j = 0; j < global.tc.count; j++) {
				if(global.tc.types[j].type == TYPE_TYPEDEF) {
					if(global.tc.types[j].typdef.id == cg->nodes[index].typdef.id) {
						wyrt_diag(
							stderr, cg->identifiers, cg->strings, &global.tc,
							"Cannot create Duplicate Typedef at %l\n",
							&cg->nodes[index].com.debug
						);
						*err = ERROR_UNEXPECTED_DATA;
						goto RET;
					}
				}	
			}

			assert(type_index != SIZE_MAX);

			Type t = (Type) {
				.typdef = {
					.type = TYPE_TYPEDEF,
					.id = cg->nodes[index].typdef.id,
					.backing = type_index,
				},
			};

			types_register(&global.tc, t, err);
			if(*err) goto RET;
		}
		has_next = cg->nodes[index].com.next != 0;
		index += cg->nodes[index].com.next;
	} while(has_next);

	index = module.module.statements;
	do {
		if(cg->nodes[index].type == AST_FN_DEF) {
			dynarr_alloc(&sigs, 1, err);
			if(*err) {
				dynarr_clean(&sigs);
				dynarr_clean(&fns);
				goto RET;
			}
			dynarr_alloc(&fns, 1, err);
			if(*err) {
				dynarr_clean(&sigs);
				dynarr_clean(&fns);
				goto RET;
			}
			
			FnSig *sig = dynarr_from_back(&sigs, 0);
			*(WyrtFunction*)dynarr_from_back(&fns, 0) = gen_fnsig(cg, sig, &global, index, err);
			
			if(*err) {
				dynarr_clean(&sigs);
				dynarr_clean(&fns);
				goto RET;
			}
		}	
		has_next = cg->nodes[index].com.next != 0;
		index += cg->nodes[index].com.next;
	} while(has_next);
	cg->fn_sigs = sigs.data;
	cg->fns = fns.data;
	cg->fn_count = sigs.count;

	size_t fnnum = 0;
	index = module.module.statements;
	do {
		switch(cg->nodes[index].type) {
		case AST_FN_DEF:
			gen_fn(cg, cg->fn_sigs[fnnum], index, cg->fns[fnnum], &global, err);
			if(*err) goto RET;
			fnnum += 1;
			break;

		case AST_TYPEDEF:
			break;

		default:
			fprintf(stderr, "Illegal File-Scope Statement at ");
			lexer_print_debug_to_file(stderr, &cg->nodes[index].com.debug);
			fprintf(stderr, "\n");
			*err = ERROR_UNEXPECTED_DATA;
			goto RET;
		}
		has_next = cg->nodes[index].com.next != 0;
		index += cg->nodes[index].com.next;
	} while(has_next);

	cg->be.compile(cg->ctx, path, err);
	if(*err) goto RET;
	if(ir_path) {
		cg->be.dump_ir(cg->ctx, ir_path, err);
		if(*err) goto RET;
	}

RET:
	scope_clean(&global);
	return;
}

void scope_init(Scope *scope, const Scope *parent, Error *err)
{
	*scope = (Scope) { 0 };
	if(parent) {
		if(parent->param_count) {
			scope->param_count = parent->param_count;

			scope->params = malloc(parent->param_count * sizeof(Var));
			CHECK_MALLOC(scope->params);
			memcpy(scope->params, parent->params, parent->param_count * sizeof(Var));

			scope->be_params = malloc(parent->param_count * sizeof(WyrtRvalue));
			CHECK_MALLOC(scope->be_params);
			memcpy(scope->be_params, parent->be_params, parent->param_count * sizeof(WyrtRvalue));
		}
		if(parent->var_count) {
			scope->var_count = parent->var_count;

			scope->vars = malloc(parent->var_count * sizeof(Var));
			CHECK_MALLOC(scope->vars);
			memcpy(scope->vars, parent->vars, parent->var_count * sizeof(Var));

			scope->be_vars = malloc(parent->var_count * sizeof(WyrtRvalue));
			CHECK_MALLOC(scope->be_vars);
			memcpy(scope->be_vars, parent->be_vars, parent->var_count * sizeof(WyrtRvalue));
		}

		types_copy(&scope->tc, &parent->tc, err);
		if(*err) goto RET;
	} else {
		types_init(&scope->tc, err);
		if(*err) goto RET;
	}

RET:
	return;
}

void scope_clean(const Scope *scope)
{
	if(scope->params) free(scope->params);
	if(scope->be_params) free(scope->be_params);
	if(scope->vars) free(scope->vars);
	if(scope->be_vars) free(scope->be_vars);
	if(scope->tc.types) free(scope->tc.types);
}
