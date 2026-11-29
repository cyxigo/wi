#ifndef _WIN32
    #define _POSIX_C_SOURCE 200809L
#endif

#include "wi_compiler.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <windows.h>
#else
    #include <dlfcn.h>
#endif

#include "../../include/wi_conf.h"
#include "wi_box.h"
#include "wi_buf.h"
#include "wi_code.h"
#include "wi_disasm.h"
#include "wi_gc.h"
#include "wi_lexer.h"
#include "wi_parser.h"
#include "wi_state.h"
#include "wi_table.h"
#include "wi_util.h"
#include "wi_value.h"

static struct wi_local*
_compiler_add_local(struct wi_compiler* compiler, struct wi_token name, wi_vardata attrs, bool init) {
    if (compiler->local_count > WI_LOCAL_MAX) {
        wi_parser_error_at(compiler->parser, name, "too many local variables (limit is %i)", WI_LOCAL_MAX);
    }

    if (WI_UNLIKELY(compiler->local_count + 1 > compiler->local_capacity)) {
        int capacity = wi_grow_capacity(compiler->local_capacity);

        if (capacity > WI_LOCAL_MAX + 1) {
            capacity = WI_LOCAL_MAX + 1;
        }

        struct wi_local* locals =
            (struct wi_local*)realloc(compiler->locals, sizeof(struct wi_local) * (size_t)capacity);

        if (!locals) {
            wi_parser_oom(compiler->parser, "failed to allocate the compiler locals (_compiler_add_local)");
        }

        compiler->locals         = locals;
        compiler->local_capacity = capacity;
    }

    struct wi_local* local = &compiler->locals[compiler->local_count++];
    local->name            = name;
    local->depth           = init ? compiler->scope_depth : -1;
    local->is_captured     = false;
    local->is_used         = init;
    local->vardata         = attrs;

    return local;
}

struct wi_compiler*
wi_new_compiler(struct wi_compiler* outer, struct wi_state* state, struct wi_parser* parser,
                struct wi_module* module) {
    struct wi_compiler* compiler = (struct wi_compiler*)malloc(sizeof(struct wi_compiler));

    if (!compiler) {
        return NULL;
    }

    compiler->outer    = outer;
    compiler->state    = state;
    compiler->gc       = state->gc;
    compiler->parser   = parser;
    compiler->var_name = WI_BLANK_TOKEN;

    compiler->module     = module;
    compiler->prototype  = NULL;
    compiler->constants  = NULL;
    compiler->slot_count = 0;

    compiler->locals           = NULL;
    compiler->local_count      = 0;
    compiler->local_capacity   = 0;
    compiler->scope_depth      = 0;
    compiler->upvalues         = NULL;
    compiler->upvalue_capacity = 0;

    compiler->loop    = NULL;
    compiler->switch_ = NULL;

    compiler->last_call   = -1;
    compiler->global_decl = -1;
    compiler->global_base = module->globals.count;

    compiler->uninit_use = WI_BLANK_TOKEN;

    /* everything is initialized by now, so an allocation failure below can safely delete this compiler */
    compiler->gc->compiler       = compiler;
    compiler->prototype          = wi_new_prototype(compiler->gc, compiler->module->path);
    compiler->prototype->is_main = compiler->outer == NULL;
    compiler->code               = &compiler->prototype->code;
    compiler->constants          = wi_new_map(compiler->gc);

    _compiler_add_local(compiler, WI_BLANK_TOKEN, WI_DEFAULT_VARDATA, true);
    return compiler;
}

void
wi_delete_compiler(struct wi_compiler* compiler) {
    struct wi_loop* loop = compiler->loop;

    while (loop) {
        struct wi_loop* enclosing = loop->enclosing;
        wi_delete_loop(loop);
        loop = enclosing;
    }

    struct wi_switch* switch_ = compiler->switch_;

    while (switch_) {
        struct wi_switch* enclosing = switch_->enclosing;
        wi_delete_switch(switch_);
        switch_ = enclosing;
    }

    free(compiler->locals);
    free(compiler->upvalues);
    free(compiler);
}

/*
    undefine globals that were defined in this compiler's wi_compile
    will skip if a compiler is a function compiler
*/
static void
_compiler_undef_globals(struct wi_compiler* compiler) {
    if (!compiler || compiler->outer) {
        return;
    }

    struct wi_module* module = compiler->module;

    for (int i = 0; i < module->vars.capacity; i++) {
        struct wi_entry* entry = &module->vars.entries[i];

        if (wi_value_is_empty(entry->key)) {
            continue;
        }

        uint16_t index = wi_value_as_vardata_index(entry->value);

        if (index < compiler->global_base) {
            continue;
        }

        wi_table_delete(&module->exports, entry->key);
        wi_table_delete(&module->vars, entry->key);
    }

    module->globals.count = compiler->global_base;
}

/*
    we walk from the innermost compiler to the outermost, because not all compilers are always freed

    _compiler_function_expr is another place where we allocate a compiler, and it can leak if we do not
    reach the end of _compiler_function_expr where we delete it

    the outermost one also undefines the globals it has defined
*/
void
wi_delete_compilers(struct wi_gc* gc) {
    struct wi_compiler* curr = gc->compiler;

    while (curr) {
        struct wi_compiler* outer = curr->outer;
        _compiler_undef_globals(curr);
        wi_delete_compiler(curr);
        curr = outer;
    }

    gc->compiler = NULL;
}

static const int _g_opcode_effects[] = {
#define WI_OPCODE(_, __, effect) effect,
#include "wi_opcode.h"
#undef WI_OPCODE
};

static void
_compiler_emit_byte(struct wi_compiler* compiler, uint8_t byte) {
    wi_code_add(compiler->code, byte, compiler->parser->prev.line);
}

static void
_compiler_emit_opcode(struct wi_compiler* compiler, uint8_t opcode) {
    _compiler_emit_byte(compiler, opcode);
    compiler->slot_count += _g_opcode_effects[opcode];

    if (compiler->slot_count > compiler->prototype->max_slot_count) {
        compiler->prototype->max_slot_count = compiler->slot_count;
    }
}

static void
_compiler_emit_opcode_byte(struct wi_compiler* compiler, uint8_t opcode, uint8_t byte) {
    _compiler_emit_opcode(compiler, opcode);
    _compiler_emit_byte(compiler, byte);
}

static void
_compiler_emit_bytes(struct wi_compiler* compiler, uint8_t byte1, uint8_t byte2) {
    _compiler_emit_byte(compiler, byte1);
    _compiler_emit_byte(compiler, byte2);
}

static void
_compiler_emit_short(struct wi_compiler* compiler, uint16_t sh) {
    _compiler_emit_bytes(compiler, (uint8_t)(sh >> 8), (uint8_t)(sh & 0xff));
}

static void
_compiler_emit_opcode_short(struct wi_compiler* compiler, uint8_t opcode, uint16_t sh) {
    _compiler_emit_opcode(compiler, opcode);
    _compiler_emit_short(compiler, sh);
}

static int
_compiler_emit_jump(struct wi_compiler* compiler, uint8_t opcode) {
    _compiler_emit_opcode(compiler, opcode);
    _compiler_emit_bytes(compiler, 0xff, 0xff);
    return compiler->code->bytes.count - 2;
}

static void
_compiler_set_jump(struct wi_compiler* compiler, int offset, int jump) {
    if (jump > WI_JUMP_MAX) {
        wi_parser_error_at_curr(compiler->parser, "too much code to jump over (limit is %i)", WI_JUMP_MAX);
    }

    wi_code_set_short(compiler->code, offset, (uint16_t)jump);
}

static void
_compiler_patch_jump(struct wi_compiler* compiler, int offset) {
    _compiler_set_jump(compiler, offset, compiler->code->bytes.count - offset - 2);
    /*
        check if we just emitted CALL
        why? because things like x && f() should NOT be turned into TAIL_CALL
        the && jump lands on the RETURN after f() - if we removed that RETURN
        for a tail call, the jump would land on... weeeeird things
        so we invalidate this tco candidate
    */
    if (compiler->code->bytes.count == compiler->last_call + 2) {
        compiler->last_call = -1;
    }
}

static void
_compiler_emit_loop(struct wi_compiler* compiler, int loop_start) {
    _compiler_emit_opcode(compiler, WI_OP_LOOP);
    int jump = compiler->code->bytes.count - loop_start + 2;

    if (jump > WI_LOOP_MAX) {
        wi_parser_error_at_curr(compiler->parser, "too much code to loop (limit is %i)", WI_LOOP_MAX);
    }

    _compiler_emit_short(compiler, (uint16_t)jump);
}

static void
_compiler_start_loop(struct wi_compiler* compiler) {
    struct wi_loop* loop = (struct wi_loop*)malloc(sizeof(struct wi_loop));

    if (!loop) {
        wi_parser_oom(compiler->parser, "failed to allocate a loop state (_compiler_start_loop)");
    }

    loop->enclosing      = compiler->loop;
    loop->start          = compiler->code->bytes.count;
    loop->continue_start = -1;
    loop->scope_depth    = compiler->scope_depth;
    wi_code_init(&loop->incr, compiler->gc);
    compiler->loop = loop;
}

static void
_compiler_end_loop(struct wi_compiler* compiler) {
    struct wi_loop* loop   = compiler->loop;
    int             offset = loop->start;
    uint8_t*        bytes  = compiler->code->bytes.data;

    while (offset < compiler->code->bytes.count) {
        if (bytes[offset] == WI_OP_BREAK) {
            bytes[offset] = WI_OP_JUMP;
            _compiler_patch_jump(compiler, offset + 1);
            offset += 3;
        } else if (bytes[offset] == WI_OP_CONTINUE) {
            bytes[offset] = WI_OP_JUMP;
            _compiler_set_jump(compiler, offset + 1, loop->continue_start - (offset + 3));
            offset += 3;
        } else {
            offset += wi_prototype_instr_size(compiler->prototype, offset);
        }
    }

    compiler->loop = loop->enclosing;
    wi_delete_loop(loop);
}

static void
_compiler_pop_loop_locals(struct wi_compiler* compiler) {
    for (int i = compiler->local_count - 1; i >= 0 && compiler->locals[i].depth > compiler->loop->scope_depth;
         i--) {
        /*
            emit byte directly instead of emit opcode because we don't need to account the stack effect here
            so break/continue inside a branch won't undercount the prototype->max_slot_count
        */
        _compiler_emit_byte(compiler, compiler->locals[i].is_captured ? WI_OP_CLOSE_UPVALUE : WI_OP_POP);
    }
}

static void
_compiler_emit_call(struct wi_compiler* compiler, uint8_t arg_count) {
    _compiler_emit_opcode_byte(compiler, WI_OP_CALL, arg_count);
    compiler->last_call = compiler->code->bytes.count - 2;
    compiler->slot_count -= arg_count;
}

static void
_compiler_emit_return(struct wi_compiler* compiler) {
    _compiler_emit_opcode(compiler, WI_OP_PUSH_NULL);
    _compiler_emit_opcode(compiler, WI_OP_RETURN);
}

static void
_compiler_return_value(struct wi_compiler* compiler) {
    int      end    = compiler->code->bytes.count;
    uint8_t* bytes  = compiler->code->bytes.data;
    int      offset = compiler->last_call;

    if (offset != -1 && offset == end - 2 && bytes[offset] == WI_OP_CALL) {
        bytes[offset] = WI_OP_TAIL_CALL;
        compiler->slot_count--;
        return;
    }

    _compiler_emit_opcode(compiler, WI_OP_RETURN);
}

static uint16_t
_compiler_make_constant(struct wi_compiler* compiler, wi_value value) {
    bool is_box = wi_value_is_box(value);

    if (is_box) {
        WI_GC_PUSH_ROOT(compiler->gc, wi_value_as_box(value));
    }

    wi_value existing;
    uint16_t result;

    if (wi_table_get(&compiler->constants->items, value, &existing)) {
        result = (uint16_t)wi_value_as_real(existing);
    } else {
        wi_value_buf_add(&compiler->prototype->constants, value);
        int index = compiler->prototype->constants.count - 1;
        WI_GC_WRITE_BARRIER(compiler->gc, compiler->prototype, value);

        if (index >= WI_CONSTANT_MAX) {
            wi_parser_error_limit(compiler->parser, "constants in a function", WI_CONSTANT_MAX);
        }

        wi_table_set(&compiler->constants->items, value, wi_make_real_value(index));
        result = (uint16_t)index;
    }

    if (is_box) {
        wi_gc_pop_root(compiler->gc);
    }

    return result;
}

static uint16_t
_compiler_name_constant(struct wi_compiler* compiler, struct wi_token name) {
    wi_value value = WI_MAKE_BOX_VALUE(wi_copy_cstring(compiler->gc, name.start, name.count));
    return _compiler_make_constant(compiler, value);
}

static void
_compiler_emit_push(struct wi_compiler* compiler, wi_value value) {
    _compiler_emit_opcode_short(compiler, WI_OP_PUSH, _compiler_make_constant(compiler, value));
}

static struct wi_prototype*
_compiler_end(struct wi_compiler* compiler) {
    _compiler_emit_return(compiler);
    struct wi_prototype* prototype = compiler->prototype;

    if (wi_conf_is_set(compiler->gc->conf, WI_CONF_PRINT_CODE)) {
        wi_prototype_disasm(compiler->state, prototype);
    }

    compiler->gc->compiler = compiler->outer;
    return prototype;
}

static void
_compiler_decl_global(struct wi_compiler* compiler, struct wi_token name, wi_vardata vardata) {
    struct wi_string* name_box = wi_copy_cstring(compiler->gc, name.start, name.count);
    WI_GC_PUSH_ROOT(compiler->gc, name_box);
    wi_value name_value = WI_MAKE_BOX_VALUE(name_box);

    if (wi_table_get(&compiler->state->foreign, name_value, NULL) ||
        wi_table_get(&compiler->module->vars, name_value, NULL)) {
        wi_parser_error_at(compiler->parser, name, "variable %s is already defined", name_box->buf);
    }

    int index = compiler->module->globals.count;

    if (index >= WI_GLOBAL_MAX) {
        wi_parser_error_at(compiler->parser, name, "too many globals in a module (limit is %i)", WI_GLOBAL_MAX);
    }

    wi_vardata_set_index(&vardata, (uint16_t)index);
    wi_table_set(&compiler->module->vars, name_value, wi_make_real_value(vardata));
    /* the module can already be old (e.g. REPL) while name_box is young */
    WI_GC_WRITE_BARRIER(compiler->gc, compiler->module, name_value);
    /*
        real global value gets written by DEF_GLOBAL, but there can be rare cases (e.g. again REPL) where
        it just doesn't execute and compiler will think "yeah this is defined" while it's actually not
        and if we try to check the value of that variable we will, obviously, get garbage
        so instead we explicitly set value to null here, and instead of garbage we get expected null!
    */
    wi_value_buf_add(&compiler->module->globals, wi_make_null_value());
    wi_gc_pop_root(compiler->gc);
    compiler->global_decl = index;
}

static void
_compiler_decl_local(struct wi_compiler* compiler, struct wi_token name, wi_vardata vardata) {
    for (int i = compiler->local_count - 1; i >= 0; i--) {
        struct wi_local* local = &compiler->locals[i];

        if (local->depth != -1 && local->depth < compiler->scope_depth) {
            break;
        }

        if (wi_token_lexemes_equal(name, local->name)) {
            wi_parser_error_at(compiler->parser, name, "variable %.*s is already defined", name.count, name.start);
        }
    }

    _compiler_add_local(compiler, name, vardata, false);
}

static void
_compiler_decl_var(struct wi_compiler* compiler, struct wi_token name, wi_vardata vardata) {
    if (compiler->scope_depth == 0) {
        _compiler_decl_global(compiler, name, vardata);
        return;
    }

    _compiler_decl_local(compiler, name, vardata);
}

static void
_compiler_def_var(struct wi_compiler* compiler) {
    if (compiler->scope_depth > 0) {
        compiler->locals[compiler->local_count - 1].depth = compiler->scope_depth;
        return;
    }

    _compiler_emit_opcode_short(compiler, WI_OP_DEF_GLOBAL, (uint16_t)compiler->global_decl);
    compiler->global_decl = -1;
}

static void
_compiler_begin_scope(struct wi_compiler* compiler) {
    compiler->scope_depth++;
}

static void
_compiler_warn_unused(struct wi_compiler* compiler, struct wi_local* local) {
    if (!local->is_used && !wi_attr_is_set(local->vardata, WI_ATTR_UNUSED)) {
        wi_parser_warning_at(compiler->parser, local->name, "local variable %.*s was defined but not used",
                             local->name.count, local->name.start);
    }
}

static void
_compiler_end_scope(struct wi_compiler* compiler) {
    compiler->scope_depth--;
    struct wi_local* local;

    while (compiler->local_count > 0 &&
           ((local = &compiler->locals[compiler->local_count - 1]))->depth > compiler->scope_depth) {
        _compiler_warn_unused(compiler, local);
        _compiler_emit_opcode(compiler, local->is_captured ? WI_OP_CLOSE_UPVALUE : WI_OP_POP);
        compiler->local_count--;
    }
}

static bool
_compiler_is_top_level(struct wi_compiler* compiler) {
    return !compiler->outer && compiler->scope_depth == 0;
}

static void
_compiler_expr(struct wi_compiler* compiler);
static void
_compiler_stmt(struct wi_compiler* compiler);
static void
_compiler_decl(struct wi_compiler* compiler);
static void
_compiler_name_decl(struct wi_compiler* compiler);

static void
_compiler_block(struct wi_compiler* compiler) {
    while (!wi_parser_is_at_block_end(compiler->parser)) {
        _compiler_decl(compiler);
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACE);
}

static int
_compiler_resolve_local(struct wi_compiler* compiler, struct wi_token name, wi_vardata* vardata) {
    for (int i = compiler->local_count - 1; i >= 0; i--) {
        struct wi_local* local = &compiler->locals[i];

        if (wi_token_lexemes_equal(name, local->name)) {
            local->is_used = true;

            if (vardata) {
                *vardata = local->vardata;
            }

            return i;
        }
    }

    return -1;
}

static int
_compiler_add_upvalue(struct wi_compiler* compiler, uint8_t index, bool is_local) {
    int upvalue_count = compiler->prototype->upvalue_count;

    for (int i = 0; i < upvalue_count; i++) {
        struct wi_cupvalue* upvalue = &compiler->upvalues[i];

        if (upvalue->index == index && upvalue->is_local == is_local) {
            return i;
        }
    }

    if (upvalue_count >= WI_UPVALUE_MAX) {
        wi_parser_error_limit(compiler->parser, "upvalues in a closure", WI_UPVALUE_MAX);
    }

    if (WI_UNLIKELY(compiler->prototype->upvalue_count + 1 > compiler->upvalue_capacity)) {
        int capacity = wi_grow_capacity(compiler->upvalue_capacity);

        if (capacity > WI_UPVALUE_MAX) {
            capacity = WI_UPVALUE_MAX;
        }

        struct wi_cupvalue* upvalues =
            (struct wi_cupvalue*)realloc(compiler->upvalues, sizeof(struct wi_cupvalue) * (size_t)capacity);

        if (!upvalues) {
            wi_parser_oom(compiler->parser, "failed to allocate the compiler upvalues (_compiler_add_upvalue)");
        }

        compiler->upvalues         = upvalues;
        compiler->upvalue_capacity = capacity;
    }

    struct wi_cupvalue* upvalue = &compiler->upvalues[upvalue_count];
    upvalue->index              = index;
    upvalue->is_local           = is_local;

    return compiler->prototype->upvalue_count++;
}

static int
_compiler_resolve_upvalue(struct wi_compiler* compiler, struct wi_token name, wi_vardata* vardata) {
    if (!compiler->outer) {
        return -1;
    }

    int local = _compiler_resolve_local(compiler->outer, name, vardata);

    if (local != -1) {
        struct wi_local* outer_local = &compiler->outer->locals[local];
        outer_local->is_captured     = true;

        /* depth -1 means this local is still being initialized, _compiler_parse_prec checks if it's "fine" */
        if (outer_local->depth == -1) {
            compiler->outer->uninit_use = name;
        }

        return _compiler_add_upvalue(compiler, (uint8_t)local, true);
    }

    int upvalue = _compiler_resolve_upvalue(compiler->outer, name, vardata);

    if (upvalue != -1) {
        return _compiler_add_upvalue(compiler, (uint8_t)upvalue, false);
    }

    return -1;
}

enum _var_kind {
    _VAR_LOCAL,
    _VAR_UPVALUE,
    _VAR_GLOBAL,
};

static void
_compiler_emit_var(struct wi_compiler* compiler, enum _var_kind kind, int arg, bool store) {
    uint8_t opcode;

    switch (kind) {
        case _VAR_LOCAL:
            if (arg <= 8) {
                opcode = (uint8_t)((store ? WI_OP_STORE_LOCAL_0 : WI_OP_LOAD_LOCAL_0) + arg);
                _compiler_emit_opcode(compiler, opcode);
            } else {
                opcode = store ? WI_OP_STORE_LOCAL : WI_OP_LOAD_LOCAL;
                _compiler_emit_opcode_byte(compiler, opcode, (uint8_t)arg);
            }

            break;
        case _VAR_UPVALUE:
            opcode = store ? WI_OP_STORE_UPVALUE : WI_OP_LOAD_UPVALUE;
            _compiler_emit_opcode_byte(compiler, opcode, (uint8_t)arg);
            break;
        case _VAR_GLOBAL:
            opcode = store ? WI_OP_SET_GLOBAL : WI_OP_GET_GLOBAL;
            _compiler_emit_opcode_short(compiler, opcode, (uint16_t)arg);
            break;
    }
}

static void
_compiler_var(struct wi_compiler* compiler, struct wi_token name, bool can_assign) {
    wi_vardata     vardata = WI_DEFAULT_VARDATA;
    enum _var_kind kind    = _VAR_LOCAL;
    int            arg     = _compiler_resolve_local(compiler, name, &vardata);
    bool           in_init = false;

    if (arg != -1) {
        in_init = compiler->locals[arg].depth == -1;
    } else if ((arg = _compiler_resolve_upvalue(compiler, name, &vardata)) != -1) {
        kind = _VAR_UPVALUE;
    } else {
        kind = _VAR_GLOBAL;

        struct wi_string* global_name = wi_copy_cstring(compiler->gc, name.start, name.count);
        wi_value          name_value  = WI_MAKE_BOX_VALUE(global_name);
        wi_value          vardata_value;
        wi_value          foreign = wi_make_empty_value();

        if (!wi_table_get(&compiler->module->vars, name_value, &vardata_value) &&
            !wi_table_get(&compiler->state->foreign, name_value, &foreign)) {
            wi_parser_error_at(compiler->parser, name, "variable %s is used but not defined", global_name->buf);
        }

        if (!wi_value_is_empty(foreign)) {
            if (can_assign && wi_parser_match(compiler->parser, WI_TOKEN_EQUAL)) {
                wi_parser_error_at_prev(compiler->parser, "cannot reassign variable %s", global_name->buf);
            }

            _compiler_emit_push(compiler, foreign);
            return;
        }

        vardata = wi_value_as_vardata(vardata_value);
        arg     = wi_vardata_index(vardata);

        struct wi_compiler* root = compiler;

        while (root->outer) {
            root = root->outer;
        }

        /*
            this global is being initialized right now at this very moment!!
            it exists (as null) sure, but its initializer isn't done yet
            directly inside the initializer that's an error, inside a function it *might* be "fine"
            so we only remember it in the root compiler and let _compiler_parse_prec decide
        */
        if (arg == root->global_decl) {
            root->uninit_use = name;
            in_init          = root == compiler;
        }
    }

    if (in_init) {
        wi_parser_error_at(compiler->parser, name, "variable %.*s is used but not initialized", name.count,
                           name.start);
    }

    if (wi_attr_is_set(vardata, WI_ATTR_DEPRECATED)) {
        wi_parser_warning_at(compiler->parser, name, "use of deprecated variable %.*s", name.count, name.start);
    }

    if (can_assign && wi_parser_match(compiler->parser, WI_TOKEN_EQUAL)) {
        if (wi_attr_is_set(vardata, WI_ATTR_CONST)) {
            wi_parser_error_at_prev(compiler->parser, "cannot reassign variable %.*s", name.count, name.start);
        }

        compiler->var_name = name;
        _compiler_expr(compiler);
        compiler->var_name = WI_BLANK_TOKEN;

        _compiler_emit_var(compiler, kind, arg, true);
        return;
    }

    _compiler_emit_var(compiler, kind, arg, false);
}

static bool
_token_is(struct wi_token token, const char* lexeme) {
    size_t len = strlen(lexeme);
    return token.count == (int)len && memcmp(token.start, lexeme, len) == 0;
}

static wi_vardata
_compiler_parse_attrs(struct wi_compiler* compiler) {
    wi_vardata vardata = WI_DEFAULT_VARDATA;

    while (wi_parser_match(compiler->parser, WI_TOKEN_AT)) {
        struct wi_token token = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);

        if (_token_is(token, "const")) {
            wi_attr_set(&vardata, WI_ATTR_CONST);
        } else if (_token_is(token, "unused")) {
            wi_attr_set(&vardata, WI_ATTR_UNUSED);
        } else if (_token_is(token, "deprecated")) {
            wi_attr_set(&vardata, WI_ATTR_DEPRECATED);
        } else {
            wi_parser_error_at(compiler->parser, token, "unknown attribute %.*s", token.count, token.start);
        }
    }

    return vardata;
}

enum _prec {
    _PREC_NONE,
    _PREC_ASSIGNMENT, /* = */
    _PREC_OR,         /* || */
    _PREC_AND,        /* && */
    _PREC_EQUALITY,   /* == != */
    _PREC_COMPARISON, /* > >= < <= */
    _PREC_BIT_OR,     /* | */
    _PREC_BIT_XOR,    /* ^ */
    _PREC_BIT_AND,    /* & */
    _PREC_SHIFT,      /* >> << */
    _PREC_TERM,       /* + - */
    _PREC_FACTOR,     /* % * / // */
    _PREC_POWER,      /* ** */
    _PREC_UNARY,      /* # - ~ ! */
    _PREC_CALL,       /* () [] . -> */
};

typedef void (*_parse_fn)(struct wi_compiler* compiler, bool can_assign);

struct _parse_rule {
    _parse_fn  pref;
    _parse_fn  inf;
    enum _prec prec;
};

static struct _parse_rule*
_compiler_get_rule(enum wi_token_kind kind);

static void
_compiler_parse_prec(struct wi_compiler* compiler, enum _prec min_prec) {
    wi_parser_enter(compiler->parser);
    wi_parser_advance(compiler->parser);

    _parse_fn pref = _compiler_get_rule(compiler->parser->prev.kind)->pref;

    if (!pref) {
        wi_parser_error_at_prev(compiler->parser, "unexpected symbol");
    }

    bool can_assign = min_prec <= _PREC_ASSIGNMENT;
    /*
        what does var_name clearing have to do with pratt parsing why is it here?
        why not in _compiler_expr?
        because if we did it in _compiler_expr (naively), something like
        f := (|| => {})
        would lose its name, it will be "anonymous" even though it's clearly not
        the solution would be to insert the check for |, ||, and ( so we can confidently
        say "yeah that has a function in it", exact same as below but... how?
        yeah that's the reason it's HERE and not in _compiler_expr

        _compiler_parse_prec is the only spot that gets called for literally EVERY
        piece of an expression, so it's the only place we CAN ask
        "hey is that a |, a ||, or a (" before parsing and parsing and so on

        and the same reason is why the "used before initialized" check is here too
        now lets finally talk about what is a "fine" use of an uninitialized variable!
        f := || => f();         is fine, the function runs later, f exists by then
        f := (|| => f())();     is NOT! the function runs right now, f doesn't exist yet
        f := g(|| => f);        is NOT! g can call it right now and we can't know

        so how do we know a function captured something? when it captures a variable that is still being
        initialized we can't tell yet if it will run before the initializer ends, so we just note it:
        compiler->uninit_use = the captured name
        that token does two jobs: the error points at it, and its .start tells us a capture happened
        so "uninit_use.start changed" means "something in between captured such a variable"

        every call of this function remembers .start on the way in (old_use) and compares on the way out
        so every level asks "did something INSIDE ME capture?"
        the capture is written to the compiler that OWNS the variable, not to the compiler of the function
        that captured it, so the levels inside the function body never see it, only the levels around it do

        changed alone isn't enough though, capturing is fine if the part only STORES the function
        runs_now asks "could this part RUN what it captured?": a name or any infix operator (call, subscript,
        a binary operator, etc.) can, a plain function/array/map/object just stores it
        (|| => f)() is the example: the "||" level has no infix so it's safe, the "(" level has the call, so
        it errors

        confusing? sure. but hey, this is syntax based machinery, who said it will be simple?
        also naming yeah probably not as clear but like man i have no idea what to name these little
        freaks of variables
    */
    struct wi_token    var_name  = compiler->var_name;
    enum wi_token_kind pref_kind = compiler->parser->prev.kind;
    const char*        old_use   = compiler->uninit_use.start;

    if (pref_kind != WI_TOKEN_PIPE && pref_kind != WI_TOKEN_PIPE_PIPE && pref_kind != WI_TOKEN_OPEN_PAREN) {
        compiler->var_name = WI_BLANK_TOKEN;
    }

    pref(compiler, can_assign);
    compiler->var_name = WI_BLANK_TOKEN; /* the name belongs to the prefix only, infix shall not see it!!! */
    bool runs_now      = pref_kind == WI_TOKEN_NAME;

    while (_compiler_get_rule(compiler->parser->curr.kind)->prec >= min_prec) {
        runs_now = true;
        wi_parser_advance(compiler->parser);
        _compiler_get_rule(compiler->parser->prev.kind)->inf(compiler, can_assign);
    }

    if (runs_now && compiler->uninit_use.start != old_use) {
        wi_parser_error_at(compiler->parser, compiler->uninit_use, "variable %.*s is used but not initialized",
                           compiler->uninit_use.count, compiler->uninit_use.start);
    }

    compiler->var_name = var_name;
    wi_parser_leave(compiler->parser);

    if (can_assign && wi_parser_match(compiler->parser, WI_TOKEN_EQUAL)) {
        wi_parser_error_at_prev(compiler->parser, "unexpected symbol");
    }
}

static void
_compiler_var_expr(struct wi_compiler* compiler, bool can_assign) {
    _compiler_var(compiler, compiler->parser->prev, can_assign);
}

static void
_compiler_add_esc_char(struct wi_compiler* compiler, struct wi_char_buf* buf, const char* esc) {
    switch (*esc) {
        case 'r':
            wi_char_buf_add(buf, '\r');
            break;
        case 'n':
            wi_char_buf_add(buf, '\n');
            break;
        case 't':
            wi_char_buf_add(buf, '\t');
            break;
        case 'v':
            wi_char_buf_add(buf, '\v');
            break;
        case 'b':
            wi_char_buf_add(buf, '\b');
            break;
        case 'a':
            wi_char_buf_add(buf, '\a');
            break;
        case 'f':
            wi_char_buf_add(buf, '\f');
            break;
        case '\\':
            wi_char_buf_add(buf, '\\');
            break;
        case '"':
            wi_char_buf_add(buf, '"');
            break;
        case '0':
            wi_char_buf_add(buf, '\0');
            break;
        case '$':
            wi_char_buf_add(buf, '$');
            break;
        default:
            wi_parser_error_at_prev(compiler->parser, "invalid escape sequence \\%.*s", (int)wi_utf8_cp_len(*esc),
                                    esc);
    }
}

static void
_compiler_push_string(struct wi_compiler* compiler, struct wi_token token) {
    struct wi_char_buf buf;
    wi_char_buf_init(&buf, compiler->gc);
    wi_state_push_cleanup(compiler->state, &buf, wi_char_buf_cleanup);
    wi_char_buf_reserve(&buf, token.count);

    for (int i = 0; i < token.count; i++) {
        if (token.start[i] == '\\' && i + 1 < token.count) {
            _compiler_add_esc_char(compiler, &buf, &token.start[++i]);
        } else {
            wi_char_buf_add(&buf, token.start[i]);
        }
    }

    struct wi_string* string = wi_copy_cstring(compiler->gc, buf.data, buf.count);
    wi_state_pop_cleanup(compiler->state);
    _compiler_emit_push(compiler, WI_MAKE_BOX_VALUE(string));
}

static void
_compiler_lit_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    struct wi_token literal = compiler->parser->prev;

    switch (literal.kind) {
        case WI_TOKEN_REAL: {
            bool    overflow;
            wi_real real = wi_string_to_real(literal.start, literal.count, NULL, &overflow);

            if (overflow) {
                wi_parser_error_at_prev(compiler->parser, "real literal too large");
            }

            _compiler_emit_push(compiler, wi_make_real_value(real));
            break;
        }
        case WI_TOKEN_STRING:
            _compiler_push_string(compiler, literal);
            break;
        case WI_TOKEN_RAW_STRING: {
            wi_value value = WI_MAKE_BOX_VALUE(wi_copy_cstring(compiler->gc, literal.start, literal.count));
            _compiler_emit_push(compiler, value);
            break;
        }
        case WI_TOKEN_NULL:
            _compiler_emit_opcode(compiler, WI_OP_PUSH_NULL);
            break;
        case WI_TOKEN_TRUE:
            _compiler_emit_opcode(compiler, WI_OP_PUSH_TRUE);
            break;
        case WI_TOKEN_FALSE:
            _compiler_emit_opcode(compiler, WI_OP_PUSH_FALSE);
            break;
        default:
            WI_UNREACHABLE();
            break;
    }
}

static void
_compiler_interp_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    /* compile first part of the string, i.e. everything that comes before ${...} */
    _compiler_push_string(compiler, compiler->parser->prev);

    for (;;) {
        /* compile whatever is between ${ and } */
        _compiler_expr(compiler);
        _compiler_emit_opcode(compiler, WI_OP_CONCAT); /* glue it onto result */

        /* did we hit that last WI_TOKEN_STRING? no? then it's just another part */
        if (!wi_parser_match(compiler->parser, WI_TOKEN_INTERP)) {
            break;
        }

        /* compile another part of the string */
        _compiler_push_string(compiler, compiler->parser->prev);
        _compiler_emit_opcode(compiler, WI_OP_CONCAT);
    }

    /* at long last, the last part of the string! a regular WI_TOKEN_STRING */
    wi_parser_expect(compiler->parser, WI_TOKEN_STRING);
    _compiler_push_string(compiler, compiler->parser->prev);
    _compiler_emit_opcode(compiler, WI_OP_CONCAT);
}

static void
_compiler_group_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    _compiler_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_PAREN);
}

static uint8_t
_compiler_arg_list(struct wi_compiler* compiler, uint8_t start) {
    uint8_t arg_count = start;

    if (!wi_parser_check(compiler->parser, WI_TOKEN_CLOSE_PAREN)) {
        do {
            _compiler_expr(compiler);

            if (arg_count == WI_PARAMETER_MAX) {
                wi_parser_error_limit(compiler->parser, "arguments in a call", WI_PARAMETER_MAX);
            }

            arg_count++;
        } while (wi_parser_match(compiler->parser, WI_TOKEN_COMMA));
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_PAREN);
    return arg_count;
}

static void
_compiler_call_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    uint8_t arg_count = _compiler_arg_list(compiler, 0);
    _compiler_emit_call(compiler, arg_count);
}

static void
_compiler_array_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    uint16_t count = 0;

    if (!wi_parser_check(compiler->parser, WI_TOKEN_CLOSE_BRACKET)) {
        do {
            _compiler_expr(compiler);

            if (count == UINT16_MAX) {
                wi_parser_error_limit(compiler->parser, "items in an array expression", UINT16_MAX);
            }

            count++;
        } while (wi_parser_match(compiler->parser, WI_TOKEN_COMMA) &&
                 !wi_parser_check(compiler->parser, WI_TOKEN_CLOSE_BRACKET));
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACKET);
    _compiler_emit_opcode_short(compiler, WI_OP_PUSH_ARRAY, count);
    compiler->slot_count -= count;
}

static void
_compiler_subscript_expr(struct wi_compiler* compiler, bool can_assign) {
    _compiler_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACKET);

    if (!can_assign || !wi_parser_match(compiler->parser, WI_TOKEN_EQUAL)) {
        _compiler_emit_opcode(compiler, WI_OP_SUBSCRIPT_GET);
        return;
    }

    _compiler_expr(compiler);
    _compiler_emit_opcode(compiler, WI_OP_SUBSCRIPT_SET);
}

static void
_compiler_map_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    uint16_t count = 0;

    if (!wi_parser_check(compiler->parser, WI_TOKEN_CLOSE_BRACE)) {
        do {
            _compiler_expr(compiler);
            wi_parser_expect(compiler->parser, WI_TOKEN_COLON);
            _compiler_expr(compiler);

            if (count == UINT16_MAX) {
                wi_parser_error_limit(compiler->parser, "entries in a map expression", UINT16_MAX);
            }

            count++;
        } while (wi_parser_match(compiler->parser, WI_TOKEN_COMMA) &&
                 !wi_parser_check(compiler->parser, WI_TOKEN_CLOSE_BRACE));
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACE);
    _compiler_emit_opcode_short(compiler, WI_OP_PUSH_MAP, count);
    compiler->slot_count -= count * 2;
}

static void
_compiler_field_expr(struct wi_compiler* compiler, bool can_assign) {
    struct wi_token name          = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
    uint16_t        name_constant = _compiler_name_constant(compiler, name);

    if (!can_assign || !wi_parser_match(compiler->parser, WI_TOKEN_EQUAL)) {
        _compiler_emit_opcode_short(compiler, WI_OP_GET_FIELD, name_constant);
        return;
    }

    _compiler_expr(compiler);
    _compiler_emit_opcode_short(compiler, WI_OP_SET_FIELD, name_constant);
}

static void
_compiler_invoke_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    struct wi_token name          = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
    uint16_t        name_constant = _compiler_name_constant(compiler, name);
    _compiler_emit_opcode_short(compiler, WI_OP_LOAD_METHOD, name_constant);

    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_PAREN);
    uint8_t arg_count = _compiler_arg_list(compiler, 1);
    _compiler_emit_call(compiler, arg_count);
}

static const uint8_t _g_binary_opcodes[] = {
    [WI_TOKEN_PERCENT]         = WI_OP_MODULO,
    [WI_TOKEN_PLUS]            = WI_OP_ADD,
    [WI_TOKEN_MINUS]           = WI_OP_SUBTRACT,
    [WI_TOKEN_STAR]            = WI_OP_MULTIPLY,
    [WI_TOKEN_STAR_STAR]       = WI_OP_POWER,
    [WI_TOKEN_SLASH]           = WI_OP_DIVIDE,
    [WI_TOKEN_SLASH_SLASH]     = WI_OP_INT_DIVIDE,
    [WI_TOKEN_AMPER]           = WI_OP_BIT_AND,
    [WI_TOKEN_PIPE]            = WI_OP_BIT_OR,
    [WI_TOKEN_CARET]           = WI_OP_BIT_XOR,
    [WI_TOKEN_EQUAL_EQUAL]     = WI_OP_EQUAL,
    [WI_TOKEN_BANG_EQUAL]      = WI_OP_NOT_EQUAL,
    [WI_TOKEN_GREATER]         = WI_OP_GREATER,
    [WI_TOKEN_GREATER_GREATER] = WI_OP_BIT_SHR,
    [WI_TOKEN_GREATER_EQUAL]   = WI_OP_GREATER_EQUAL,
    [WI_TOKEN_LESS]            = WI_OP_LESS,
    [WI_TOKEN_LESS_LESS]       = WI_OP_BIT_SHL,
    [WI_TOKEN_LESS_EQUAL]      = WI_OP_LESS_EQUAL,
};

static void
_compiler_binary_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    enum wi_token_kind  op   = compiler->parser->prev.kind;
    struct _parse_rule* rule = _compiler_get_rule(op);
    /* ** is right associative, every other binary operator isn't */
    _compiler_parse_prec(compiler, rule->prec + (rule->prec != _PREC_POWER));
    _compiler_emit_opcode(compiler, _g_binary_opcodes[op]);
}

static const uint8_t _g_unary_opcodes[] = {
    [WI_TOKEN_HASH]  = WI_OP_LEN,
    [WI_TOKEN_MINUS] = WI_OP_NEGATE,
    [WI_TOKEN_TILDE] = WI_OP_BIT_NOT,
    [WI_TOKEN_BANG]  = WI_OP_LOG_NOT,
};

static void
_compiler_unary_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    enum wi_token_kind op = compiler->parser->prev.kind;
    _compiler_parse_prec(compiler, _PREC_UNARY);
    _compiler_emit_opcode(compiler, _g_unary_opcodes[op]);
}

static void
_compiler_logic_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    enum wi_token_kind  op   = compiler->parser->prev.kind;
    struct _parse_rule* rule = _compiler_get_rule(op);
    int                 jump = _compiler_emit_jump(compiler, op == WI_TOKEN_AMPER_AMPER ? WI_OP_AND : WI_OP_OR);
    _compiler_parse_prec(compiler, rule->prec + 1);
    _compiler_patch_jump(compiler, jump);
}

static void
_compiler_param(struct wi_compiler* compiler) {
    struct wi_token name    = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
    wi_vardata      vardata = _compiler_parse_attrs(compiler);
    _compiler_decl_var(compiler, name, vardata);
    _compiler_def_var(compiler);
}

static void
_compiler_function_expr(struct wi_compiler* outer, bool can_assign) {
    WI_UNUSED(can_assign);
    struct wi_compiler* compiler = wi_new_compiler(outer, outer->state, outer->parser, outer->module);

    if (!compiler) {
        wi_parser_oom(outer->parser, "failed to allocate the compiler (_compiler_function_expr)");
    }

    /* check if previous token is truly a | and not || (pipe pipe, empty function) */
    bool            has_params = compiler->parser->prev.kind == WI_TOKEN_PIPE;
    struct wi_token var_name   = outer->var_name;

    if (var_name.kind != WI_TOKEN_BLANK) {
        compiler->prototype->name = wi_copy_cstring(compiler->gc, var_name.start, var_name.count);
        WI_GC_WRITE_BARRIER(compiler->gc, compiler->prototype, WI_MAKE_BOX_VALUE(compiler->prototype->name));
    }

    _compiler_begin_scope(compiler);

    if (has_params && !wi_parser_check(compiler->parser, WI_TOKEN_PIPE)) {
        do {
            if (wi_parser_match(compiler->parser, WI_TOKEN_DOT_DOT_DOT)) {
                compiler->prototype->is_variadic = true;
                _compiler_param(compiler);
                break;
            }

            if (compiler->prototype->arity == WI_PARAMETER_MAX) {
                wi_parser_error_limit(compiler->parser, "parameters", WI_PARAMETER_MAX);
            }

            compiler->prototype->arity++;
            _compiler_param(compiler);
        } while (wi_parser_match(compiler->parser, WI_TOKEN_COMMA));
    }

    /* local 0 is the function itself, local 1 is the first parameter */
    if (compiler->prototype->arity > 0) {
        compiler->prototype->takes_self = _token_is(compiler->locals[1].name, "self");
    }

    if (has_params) {
        wi_parser_expect(compiler->parser, WI_TOKEN_PIPE);
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_FAT_ARROW);

    if (wi_parser_match(compiler->parser, WI_TOKEN_OPEN_BRACE)) {
        _compiler_block(compiler);
    } else {
        _compiler_expr(compiler);
        _compiler_return_value(compiler);
    }

    for (int i = 1; i < compiler->local_count; i++) {
        _compiler_warn_unused(compiler, &compiler->locals[i]);
    }

    /*
        the compiler is freed only in three places: at the end of this amazing function, in the error
        recovery path of wi_compile, and in _state_jmp when an error jumps over a compile in progress
        (e.g. an error in a foreign library's wi_module_init), the last two find it through the compiler chain
        _compiler_end removes it from that chain, so everything that can fail (making the constant, emitting
        into outer, which can run out of memory too) must come BEFORE it
        and wi_delete_compiler must come right after, or a longjmp in between would leak the compiler
    */
    uint16_t constant = _compiler_make_constant(outer, WI_MAKE_BOX_VALUE(compiler->prototype));
    _compiler_emit_opcode_short(outer, WI_OP_PUSH_CLOSURE, constant);

    for (int i = 0; i < compiler->prototype->upvalue_count; i++) {
        struct wi_cupvalue* upvalue = &compiler->upvalues[i];
        _compiler_emit_bytes(outer, upvalue->index, upvalue->is_local ? 1 : 0);
    }

    _compiler_end(compiler);
    wi_delete_compiler(compiler);
}

static void
_compiler_get_module_var_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    struct wi_token name          = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
    uint16_t        name_constant = _compiler_name_constant(compiler, name);
    _compiler_emit_opcode_short(compiler, WI_OP_GET_MODULE_VAR, name_constant);
}

static void
_compiler_field_value(struct wi_compiler* compiler, struct wi_token name) {
    struct wi_token var_name = compiler->var_name;
    compiler->var_name       = name;
    wi_parser_expect(compiler->parser, WI_TOKEN_EQUAL);
    _compiler_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_SEMICOLON);
    compiler->var_name = var_name;
}

static void
_compiler_object_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    uint16_t field_count = 0;
    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_BRACE);

    while (!wi_parser_is_at_block_end(compiler->parser)) {
        if (field_count == UINT16_MAX) {
            wi_parser_error_limit(compiler->parser, "fields in an object", UINT16_MAX);
        }

        wi_parser_expect(compiler->parser, WI_TOKEN_DOT);
        struct wi_token name     = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
        uint16_t        constant = _compiler_name_constant(compiler, name);
        _compiler_emit_opcode_short(compiler, WI_OP_PUSH, constant);
        _compiler_field_value(compiler, name);
        field_count++;
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACE);
    _compiler_emit_opcode_short(compiler, WI_OP_PUSH_OBJECT, field_count);
    compiler->slot_count -= field_count * 2;
}

static void
_compiler_clone_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_PAREN);
    uint16_t count = 0;

    do {
        _compiler_expr(compiler);

        if (count == UINT16_MAX) {
            wi_parser_error_limit(compiler->parser, "objects merged in a '..' expression", UINT16_MAX);
        }

        count++;
    } while (wi_parser_match(compiler->parser, WI_TOKEN_COMMA));

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_PAREN);
    _compiler_emit_opcode_short(compiler, WI_OP_CLONE, count);

    if (!wi_parser_match(compiler->parser, WI_TOKEN_OPEN_BRACE)) {
        compiler->slot_count -= count;
        return;
    }

    while (!wi_parser_is_at_block_end(compiler->parser)) {
        wi_parser_expect(compiler->parser, WI_TOKEN_DOT);
        struct wi_token name     = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
        uint16_t        constant = _compiler_name_constant(compiler, name);
        _compiler_field_value(compiler, name);
        _compiler_emit_opcode_short(compiler, WI_OP_INIT_FIELD, constant);
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACE);
    compiler->slot_count -= count;
}

/*
    below is the most horrifying, frightening, spine chilling thing i ever made
    the import expression implementation
    i tried my best to make it at least readable, even commented most of the functions
    but no amount of my pain will ever make platform-specific library loading actually readable
    it includes such things as string manipulation and... and that's enough to make you horrified
*/
#ifdef _WIN32
    #define _LIB_EXT ".dll"
    #define _DIR_SEP "\\"
#else
    #define _LIB_EXT ".so"
    #define _DIR_SEP "/"
#endif /* _WIN32 */

#define _CURR_DIR "." _DIR_SEP
#define _LIB_DIR _DIR_SEP "lib" _DIR_SEP "wi" _DIR_SEP
#define _INIT_FILE _DIR_SEP "init.wi"

static bool
_import_is_absolute(const char* path) {
#ifdef _WIN32
    /* \ or X: or / */
    return path[0] == '\\' || path[0] == '/' || (wi_is_alpha(path[0]) && path[1] == ':');
#else
    /* every other os is actually sane (right, Windows?) */
    return path[0] == '/';
#endif /* _WIN32 */
}

/* length of the directory part of [path], including the trailing separator */
static int
_import_dir_len(const char* path) {
    int len = (int)strlen(path);

    while (len > 0 && path[len - 1] != '/'
#ifdef _WIN32
           && path[len - 1] != '\\'
#endif
    ) {
        len--;
    }

    return len;
}

/* path relative to the current script, or [name] if it's absolute */
static char*
_import_script_path(struct wi_compiler* compiler, struct wi_token name, const char* ext, bool is_lib) {
    const char* base     = compiler->module->path->buf;
    bool        absolute = _import_is_absolute(name.start);
    int         dir_len  = absolute ? 0 : _import_dir_len(base);
    /* dlopen searches the system directories unless the path has a slash in it */
    const char* prefix = is_lib && !absolute && dir_len == 0 ? _CURR_DIR : "";
    char*       path   = wi_sprintf("%s%.*s%.*s%s", prefix, dir_len, base, name.count, name.start, ext);

    if (!path) {
        wi_parser_oom(compiler->parser, "failed to allocate the import path (_import_script_path)");
    }

    return path;
}

/*
    path in the "lib/wi" directory next to the "bin" directory of the wi executable
    or NULL if that can't be located
*/
static char*
_import_lib_path(struct wi_compiler* compiler, struct wi_token name, const char* ext) {
    char* dir = wi_install_dir();

    if (!dir) {
        return NULL;
    }

    char* path = wi_sprintf("%s" _LIB_DIR "%.*s%s", dir, name.count, name.start, ext);
    free(dir);

    if (!path) {
        wi_parser_oom(compiler->parser, "failed to allocate the import path (_import_lib_path)");
    }

    return path;
}

/* note one failed attempt with a specific format, appending to [*atts] */
static void
_import_note_attempt(struct wi_compiler* compiler, char** atts, const char* format, ...) {
    va_list args;
    va_start(args, format);
    char* att = wi_vasprintf(format, args);
    va_end(args);

    char* added = att ? wi_sprintf("%s\n   %s", *atts ? *atts : "", att) : NULL;
    free(att);

    if (!added) {
        wi_parser_oom(compiler->parser, "failed to allocate an error message (_import_note_attempt)");
    }

    free(*atts);
    *atts = added;
}

static void
_import_delete_attempts(void* data) {
    char** atts = data;
    free(*atts);
    *atts = NULL;
}

static bool
_compiler_import_script(struct wi_compiler* compiler, char* path, char** atts) {
    if (!path) {
        return false;
    }

    /* boxed first so an error below doesn't leak path, gc will free it */
    struct wi_state*  state = compiler->state;
    struct wi_string* box   = wi_make_malloc_string(compiler->gc, path);

    if (state->import_exists(state, box->buf)) {
        uint16_t constant = _compiler_make_constant(compiler, WI_MAKE_BOX_VALUE(box));
        _compiler_emit_opcode_short(compiler, WI_OP_IMPORT, constant);
        return true;
    }

    _import_note_attempt(compiler, atts, "no script %s", box->buf);
    return false;
}

#if defined(_WIN32) || defined(__linux__)
static bool
_compiler_import_foreign(struct wi_compiler* compiler, char* lib_path, char** atts) {
    if (!lib_path) {
        return false;
    }

    struct wi_state*  state      = compiler->state;
    struct wi_string* path       = wi_make_malloc_string(compiler->gc, lib_path);
    wi_value          path_value = WI_MAKE_BOX_VALUE(path);
    wi_value          cached;

    if (wi_table_get(&state->imported, path_value, &cached)) {
        _compiler_emit_push(compiler, cached);
        return true;
    }

    typedef struct wi_module* (*_module_init_fn)(struct wi_state* state);
    /* prepare for seeing horrifying things... platform-specific code!!! */
    #ifdef _WIN32
    wchar_t* wpath = wi_utf8_to_wide(path->buf);
    HMODULE  lib   = wpath ? LoadLibraryW(wpath) : NULL;
    DWORD    error = GetLastError();
    free(wpath);

    if (!lib) {
        _import_note_attempt(compiler, atts, "failed to load library %s (error %lu)", path->buf, error);
        return false;
    }

    union {
        FARPROC         proc;
        _module_init_fn fn;
    } proc_conv;

    proc_conv.proc       = GetProcAddress(lib, "wi_module_init");
    _module_init_fn init = proc_conv.fn;
    #else  /* !_WIN32 */
    dlerror(); /* reset dlerror */
    void* lib = dlopen(path->buf, RTLD_NOW | RTLD_GLOBAL);

    if (!lib) {
        /* dlerror will append the library name for us, including : */
        _import_note_attempt(compiler, atts, "failed to load library %s", dlerror());
        return false;
    }

    union {
        void*           ptr;
        _module_init_fn fn;
    } sym_conv;

    sym_conv.ptr         = dlsym(lib, "wi_module_init");
    _module_init_fn init = sym_conv.fn;
    #endif /* _WIN32 */

    if (!init) {
        wi_lib_close(lib);
        wi_parser_error_at_prev(compiler->parser, "library %s did not export wi_module_init", path->buf);
    }

    WI_GC_PUSH_ROOT(compiler->gc, path);
    struct wi_lib_node* node   = wi_state_add_lib(state, lib);
    bool                is_new = !node->module;

    if (is_new) {
        node->module = init(state);

        if (!node->module) {
            wi_gc_pop_root(compiler->gc);
            wi_parser_error_at_prev(compiler->parser,
                                    "library %s did not return a valid module from wi_module_init", path->buf);
        }
    }

    wi_value module = WI_MAKE_BOX_VALUE(node->module);
    wi_table_set(&state->imported, path_value, module);
    _compiler_emit_push(compiler, module);

    if (is_new) {
        wi_state_drop(state); /* init pushed module to the stack */
    }

    wi_gc_pop_root(compiler->gc);
    return true;
}
#endif /* _WIN32 || __linux__ */

static void
_compiler_import_expr(struct wi_compiler* compiler, bool can_assign) {
    WI_UNUSED(can_assign);
    struct wi_token name = wi_parser_expect(compiler->parser, WI_TOKEN_STRING);
    char*           atts = NULL;
    wi_state_push_cleanup(compiler->state, &atts, _import_delete_attempts);

    /*
        ./file.wi
        ./file/init.wi
        <exe>/../lib/wi/file.wi
        <exe>/../lib/wi/file/init.wi
    */
    if (_compiler_import_script(compiler, _import_script_path(compiler, name, ".wi", false), &atts) ||
        _compiler_import_script(compiler, _import_script_path(compiler, name, _INIT_FILE, false), &atts) ||
        _compiler_import_script(compiler, _import_lib_path(compiler, name, ".wi"), &atts) ||
        _compiler_import_script(compiler, _import_lib_path(compiler, name, _INIT_FILE), &atts)) {
        wi_state_pop_cleanup(compiler->state);
        return;
    }

    /*
        ./lib.so
        <exe>/../lib/wi/lib.so
    */
#if defined(_WIN32) || defined(__linux__)
    if (_compiler_import_foreign(compiler, _import_script_path(compiler, name, _LIB_EXT, true), &atts) ||
        _compiler_import_foreign(compiler, _import_lib_path(compiler, name, _LIB_EXT), &atts)) {
        wi_state_pop_cleanup(compiler->state);
        return;
    }
#else
    _import_note_attempt(compiler, &atts, "foreign libraries are not supported on this platform");
#endif

    char* error = wi_sprintf("failed to import module %.*s%s", name.count, name.start, atts);
    wi_state_pop_cleanup(compiler->state);

    if (!error) {
        wi_parser_oom(compiler->parser, "failed to allocate an error message (_compiler_import_expr)");
    }

    /* boxed so the error longjmp doesn't leak it, gc will free it */
    struct wi_string* box = wi_make_malloc_string(compiler->gc, error);
    wi_parser_error_at_prev(compiler->parser, "%s", box->buf);
}

static struct _parse_rule _g_rules[] = {
    [WI_TOKEN_BLANK]           = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_NAME]            = {_compiler_var_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_REAL]            = {_compiler_lit_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_STRING]          = {_compiler_lit_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_RAW_STRING]      = {_compiler_lit_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_INTERP]          = {_compiler_interp_expr,   NULL,                          _PREC_NONE      },
    [WI_TOKEN_OPEN_PAREN]      = {_compiler_group_expr,    _compiler_call_expr,           _PREC_CALL      },
    [WI_TOKEN_CLOSE_PAREN]     = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_OPEN_BRACKET]    = {_compiler_array_expr,    _compiler_subscript_expr,      _PREC_CALL      },
    [WI_TOKEN_CLOSE_BRACKET]   = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_OPEN_BRACE]      = {_compiler_map_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_CLOSE_BRACE]     = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_SEMICOLON]       = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_COMMA]           = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_DOT]             = {_compiler_object_expr,   _compiler_field_expr,          _PREC_CALL      },
    [WI_TOKEN_DOT_DOT]         = {_compiler_clone_expr,    NULL,                          _PREC_NONE      },
    [WI_TOKEN_DOT_DOT_DOT]     = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_HASH]            = {_compiler_unary_expr,    NULL,                          _PREC_NONE      },
    [WI_TOKEN_AT]              = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_ARROW]           = {NULL,                    _compiler_invoke_expr,         _PREC_CALL      },
    [WI_TOKEN_FAT_ARROW]       = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_PERCENT]         = {NULL,                    _compiler_binary_expr,         _PREC_FACTOR    },
    [WI_TOKEN_PLUS]            = {NULL,                    _compiler_binary_expr,         _PREC_TERM      },
    [WI_TOKEN_MINUS]           = {_compiler_unary_expr,    _compiler_binary_expr,         _PREC_TERM      },
    [WI_TOKEN_STAR]            = {NULL,                    _compiler_binary_expr,         _PREC_FACTOR    },
    [WI_TOKEN_STAR_STAR]       = {NULL,                    _compiler_binary_expr,         _PREC_POWER     },
    [WI_TOKEN_SLASH]           = {NULL,                    _compiler_binary_expr,         _PREC_FACTOR    },
    [WI_TOKEN_SLASH_SLASH]     = {NULL,                    _compiler_binary_expr,         _PREC_FACTOR    },
    [WI_TOKEN_AMPER]           = {NULL,                    _compiler_binary_expr,         _PREC_BIT_AND   },
    [WI_TOKEN_AMPER_AMPER]     = {NULL,                    _compiler_logic_expr,          _PREC_AND       },
    [WI_TOKEN_PIPE]            = {_compiler_function_expr, _compiler_binary_expr,         _PREC_BIT_OR    },
    [WI_TOKEN_PIPE_PIPE]       = {_compiler_function_expr, _compiler_logic_expr,          _PREC_OR        },
    [WI_TOKEN_CARET]           = {NULL,                    _compiler_binary_expr,         _PREC_BIT_XOR   },
    [WI_TOKEN_TILDE]           = {_compiler_unary_expr,    NULL,                          _PREC_NONE      },
    [WI_TOKEN_EQUAL]           = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_EQUAL_EQUAL]     = {NULL,                    _compiler_binary_expr,         _PREC_EQUALITY  },
    [WI_TOKEN_BANG]            = {_compiler_unary_expr,    NULL,                          _PREC_NONE      },
    [WI_TOKEN_BANG_EQUAL]      = {NULL,                    _compiler_binary_expr,         _PREC_EQUALITY  },
    [WI_TOKEN_COLON]           = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_COLON_COLON]     = {NULL,                    _compiler_get_module_var_expr, _PREC_CALL      },
    [WI_TOKEN_COLON_EQUAL]     = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_GREATER]         = {NULL,                    _compiler_binary_expr,         _PREC_COMPARISON},
    [WI_TOKEN_GREATER_GREATER] = {NULL,                    _compiler_binary_expr,         _PREC_SHIFT     },
    [WI_TOKEN_GREATER_EQUAL]   = {NULL,                    _compiler_binary_expr,         _PREC_COMPARISON},
    [WI_TOKEN_LESS]            = {NULL,                    _compiler_binary_expr,         _PREC_COMPARISON},
    [WI_TOKEN_LESS_LESS]       = {NULL,                    _compiler_binary_expr,         _PREC_SHIFT     },
    [WI_TOKEN_LESS_EQUAL]      = {NULL,                    _compiler_binary_expr,         _PREC_COMPARISON},
    [WI_TOKEN_IF]              = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_ELSE]            = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_NULL]            = {_compiler_lit_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_TRUE]            = {_compiler_lit_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_FALSE]           = {_compiler_lit_expr,      NULL,                          _PREC_NONE      },
    [WI_TOKEN_WHILE]           = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_FOR]             = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_BREAK]           = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_CONTINUE]        = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_SWITCH]          = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_CASE]            = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_DEFAULT]         = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_RETURN]          = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_EXPORT]          = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_IMPORT]          = {_compiler_import_expr,   NULL,                          _PREC_NONE      },
    [WI_TOKEN_EOF]             = {NULL,                    NULL,                          _PREC_NONE      },
    [WI_TOKEN_ERROR]           = {NULL,                    NULL,                          _PREC_NONE      },
};

static struct _parse_rule*
_compiler_get_rule(enum wi_token_kind kind) {
    return &_g_rules[kind];
}

static void
_compiler_expr(struct wi_compiler* compiler) {
    wi_parser_enter(compiler->parser);
    _compiler_parse_prec(compiler, _PREC_ASSIGNMENT);
    wi_parser_leave(compiler->parser);
}

static void
_compiler_paren_expr(struct wi_compiler* compiler) {
    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_PAREN);
    _compiler_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_PAREN);
}

static void
_compiler_expr_stmt(struct wi_compiler* compiler) {
    _compiler_expr(compiler);
    _compiler_emit_opcode(compiler, WI_OP_POP);
    wi_parser_expect(compiler->parser, WI_TOKEN_SEMICOLON);
}

static void
_compiler_block_stmt(struct wi_compiler* compiler) {
    _compiler_begin_scope(compiler);
    _compiler_block(compiler);
    _compiler_end_scope(compiler);
}

static void
_compiler_if_stmt(struct wi_compiler* compiler) {
    _compiler_paren_expr(compiler);
    int then_jump = _compiler_emit_jump(compiler, WI_OP_JUMP_IF_FALSE);
    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_BRACE);
    _compiler_block_stmt(compiler);

    if (!wi_parser_check(compiler->parser, WI_TOKEN_ELSE)) {
        _compiler_patch_jump(compiler, then_jump);
        return;
    }

    int else_jump = _compiler_emit_jump(compiler, WI_OP_JUMP);
    _compiler_patch_jump(compiler, then_jump);
    wi_parser_advance(compiler->parser); /* else */

    if (wi_parser_check(compiler->parser, WI_TOKEN_IF)) {
        wi_parser_advance(compiler->parser);
        wi_parser_enter(compiler->parser);
        _compiler_if_stmt(compiler);
        wi_parser_leave(compiler->parser);
    } else {
        wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_BRACE);
        _compiler_block_stmt(compiler);
    }

    _compiler_patch_jump(compiler, else_jump);
}

static void
_compiler_while_stmt(struct wi_compiler* compiler) {
    _compiler_start_loop(compiler);
    _compiler_paren_expr(compiler);

    int exit_jump = _compiler_emit_jump(compiler, WI_OP_JUMP_IF_FALSE);
    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_BRACE);
    _compiler_block_stmt(compiler);
    compiler->loop->continue_start = compiler->code->bytes.count;
    _compiler_emit_loop(compiler, compiler->loop->start);

    _compiler_patch_jump(compiler, exit_jump);
    _compiler_end_loop(compiler);
}

static void
_compiler_for_init(struct wi_compiler* compiler) {
    if (wi_parser_match(compiler->parser, WI_TOKEN_SEMICOLON)) {
        return;
    }

    if (wi_parser_check_decl(compiler->parser)) {
        _compiler_name_decl(compiler);
    } else {
        _compiler_expr_stmt(compiler);
    }
}

static int
_compiler_for_cond(struct wi_compiler* compiler) {
    if (wi_parser_match(compiler->parser, WI_TOKEN_SEMICOLON)) {
        return -1;
    }

    _compiler_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_SEMICOLON);

    return _compiler_emit_jump(compiler, WI_OP_JUMP_IF_FALSE);
}

static void
_compiler_for_incr(struct wi_compiler* compiler) {
    if (wi_parser_match(compiler->parser, WI_TOKEN_CLOSE_PAREN)) {
        return;
    }

    /*
        we swap current prototype bytes for our loop state bytes
        which we emit when we enter a new loop iteration (end of the for body)
    */
    struct wi_loop* loop = compiler->loop;
    struct wi_code* code = compiler->code;

    /*
        reset/capture tco while we compile increment expression
        if increment expression does a call, our compiler, after swapped back to original buffer,
        will think "ohhh last call where is it" but offset can be wrong for the original buffer
        this is incredibly hard to trigger, but it costs us nothing to be correct
    */
    int last_call       = compiler->last_call;
    compiler->last_call = -1;
    compiler->code      = &loop->incr;

    _compiler_expr(compiler);
    _compiler_emit_opcode(compiler, WI_OP_POP);
    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_PAREN);

    compiler->code      = code;
    compiler->last_call = last_call;
}

static void
_compiler_for_stmt(struct wi_compiler* compiler) {
    _compiler_begin_scope(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_PAREN);

    _compiler_for_init(compiler);
    _compiler_start_loop(compiler);

    int exit_jump = _compiler_for_cond(compiler);
    _compiler_for_incr(compiler);

    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_BRACE);
    _compiler_block_stmt(compiler);

    compiler->loop->continue_start = compiler->code->bytes.count;

    wi_code_append(&compiler->loop->incr, compiler->code);
    _compiler_emit_loop(compiler, compiler->loop->start);

    if (exit_jump != -1) {
        _compiler_patch_jump(compiler, exit_jump);
    }

    _compiler_end_loop(compiler);
    _compiler_end_scope(compiler);
}

static void
_compiler_loop_jump_stmt(struct wi_compiler* compiler, uint8_t opcode, const char* kw) {
    if (!compiler->loop) {
        wi_parser_error_at_prev(compiler->parser, "cannot use '%s' outside of a loop", kw);
    }

    _compiler_pop_loop_locals(compiler);
    _compiler_emit_jump(compiler, opcode);
    wi_parser_expect(compiler->parser, WI_TOKEN_SEMICOLON);
}

static void
_compiler_case_value(struct wi_compiler* compiler) {
    _compiler_emit_opcode(compiler, WI_OP_DUP);   /* [switch, switch] */
    _compiler_expr(compiler);                     /* [switch, switch, case] */
    _compiler_emit_opcode(compiler, WI_OP_EQUAL); /* [switch, is_equal] */
}

static void
_compiler_case_clause(struct wi_compiler* compiler, struct wi_switch* switch_) {
    _compiler_case_value(compiler);

    /* parse multiple values, i.e. just emit OR for each is_equal */
    while (wi_parser_match(compiler->parser, WI_TOKEN_COMMA)) {
        int or_jump = _compiler_emit_jump(compiler, WI_OP_OR);
        _compiler_case_value(compiler);
        _compiler_patch_jump(compiler, or_jump); /* patch OR */
        /* stack is back to [switch, is_equal] */
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_COLON); /* ...a colon */

    /*
        is_equal -> don't jump, let end_jump execute
        !is_equal -> skip this case AND end_jump (i.e. go to the next case)
    */
    int skip_jump = _compiler_emit_jump(compiler, WI_OP_JUMP_IF_FALSE);
    _compiler_stmt(compiler);

    /* jump over the rest of the switch */
    int end_jump = _compiler_emit_jump(compiler, WI_OP_JUMP);
    wi_int_buf_add(&switch_->end_jumps, end_jump);
    _compiler_patch_jump(compiler, skip_jump);
}

static void
_compiler_switch_stmt(struct wi_compiler* compiler) {
    _compiler_paren_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_BRACE);

    _compiler_begin_scope(compiler);
    /*
        huh?! what is this mysterious local doing here? why did we even begin a scope?
        because switch value can be... leaked! but how?
        if we simply emitted a naive POP opcode at the end of a switch
        and that switch was in a loop
        and then one of the cases had break statement in it
        we would break out of the loop yes, but we also would have a situation like this:
        0017   | jump_if_false    0017 -> 0026
        0020   | jump             0020 -> 0037 -> O:037 <------ break
        0023   | jump             0023 -> 0026 <------ jump that is SUPPOSED TO jump to our naive POP
        see that? we completely, and naively, skipped that one POP, and the switch value is now on the stack!
        so this local is a small trick - we leave the job of popping the switch value to the compiler
        (normally - via _compiler_end_scope, in a situation like this, via - _compiler_pop_loop_locals)
    */
    _compiler_add_local(compiler, WI_BLANK_TOKEN, WI_DEFAULT_VARDATA, true);
    struct wi_switch* switch_ = (struct wi_switch*)malloc(sizeof(struct wi_switch));

    if (!switch_) {
        wi_parser_oom(compiler->parser, "failed to allocate a switch state (_compiler_switch_stmt)");
    }

    switch_->enclosing = compiler->switch_;
    wi_int_buf_init(&switch_->end_jumps, compiler->gc);
    switch_->has_default = false;

    compiler->switch_ = switch_;

    while (!wi_parser_is_at_block_end(compiler->parser)) {
        if (!wi_parser_match(compiler->parser, WI_TOKEN_CASE) &&
            !wi_parser_match(compiler->parser, WI_TOKEN_DEFAULT)) {
            wi_parser_error_at_curr(compiler->parser, "unexpected symbol");
        }

        if (switch_->has_default) {
            wi_parser_error_at_prev(compiler->parser, "cannot have another 'case' or 'default' after 'default'");
        }

        enum wi_token_kind kind = compiler->parser->prev.kind;

        if (kind == WI_TOKEN_CASE) {
            _compiler_case_clause(compiler, switch_);
        }

        if (kind == WI_TOKEN_DEFAULT) {
            switch_->has_default = true;
            wi_parser_expect(compiler->parser, WI_TOKEN_COLON);
            _compiler_stmt(compiler);
        }
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACE);

    for (int i = 0; i < switch_->end_jumps.count; i++) {
        _compiler_patch_jump(compiler, switch_->end_jumps.data[i]);
    }

    _compiler_end_scope(compiler); /* the trickery... */
    compiler->switch_ = switch_->enclosing;
    wi_delete_switch(switch_);
}

static void
_compiler_return_stmt(struct wi_compiler* compiler) {
    if (!compiler->outer) {
        wi_parser_error_at_prev(compiler->parser, "cannot use 'return' outside of a function");
    }

    if (wi_parser_match(compiler->parser, WI_TOKEN_SEMICOLON)) {
        _compiler_emit_return(compiler);
        return;
    }

    _compiler_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_SEMICOLON);
    _compiler_return_value(compiler);
}

static void
_compiler_export_stmt(struct wi_compiler* compiler) {
    if (!_compiler_is_top_level(compiler)) {
        wi_parser_error_at_prev(compiler->parser, "cannot use 'export' outside of top-level code");
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_OPEN_BRACE);

    if (!wi_parser_check(compiler->parser, WI_TOKEN_CLOSE_BRACE)) {
        do {
            struct wi_token   name     = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
            struct wi_string* name_box = wi_copy_cstring(compiler->gc, name.start, name.count);
            WI_GC_PUSH_ROOT(compiler->gc, name_box);
            wi_value name_value = WI_MAKE_BOX_VALUE(name_box);

            if (!wi_table_get(&compiler->module->vars, name_value, NULL)) {
                wi_parser_error_at(compiler->parser, name, "variable %.*s is used but not defined", name.count,
                                   name.start);
            }

            wi_table_set(&compiler->module->exports, name_value, wi_make_true_value());
            wi_gc_pop_root(compiler->gc);
        } while (wi_parser_match(compiler->parser, WI_TOKEN_COMMA) &&
                 !wi_parser_check(compiler->parser, WI_TOKEN_CLOSE_BRACE));
    }

    wi_parser_expect(compiler->parser, WI_TOKEN_CLOSE_BRACE);
    wi_parser_expect(compiler->parser, WI_TOKEN_SEMICOLON);
}

static void
_compiler_stmt(struct wi_compiler* compiler) {
    wi_parser_enter(compiler->parser);

    switch (compiler->parser->curr.kind) {
        case WI_TOKEN_OPEN_BRACE:
            wi_parser_advance(compiler->parser);
            _compiler_block_stmt(compiler);
            break;
        case WI_TOKEN_IF:
            wi_parser_advance(compiler->parser);
            _compiler_if_stmt(compiler);
            break;
        case WI_TOKEN_WHILE:
            wi_parser_advance(compiler->parser);
            _compiler_while_stmt(compiler);
            break;
        case WI_TOKEN_FOR:
            wi_parser_advance(compiler->parser);
            _compiler_for_stmt(compiler);
            break;
        case WI_TOKEN_BREAK:
            wi_parser_advance(compiler->parser);
            _compiler_loop_jump_stmt(compiler, WI_OP_BREAK, "break");
            break;
        case WI_TOKEN_CONTINUE:
            wi_parser_advance(compiler->parser);
            _compiler_loop_jump_stmt(compiler, WI_OP_CONTINUE, "continue");
            break;
        case WI_TOKEN_SWITCH:
            wi_parser_advance(compiler->parser);
            _compiler_switch_stmt(compiler);
            break;
        case WI_TOKEN_RETURN:
            wi_parser_advance(compiler->parser);
            _compiler_return_stmt(compiler);
            break;
        case WI_TOKEN_EXPORT:
            wi_parser_advance(compiler->parser);
            _compiler_export_stmt(compiler);
            break;
        default:
            _compiler_expr_stmt(compiler);
            break;
    }

    wi_parser_leave(compiler->parser);
}

static void
_compiler_name_decl(struct wi_compiler* compiler) {
    struct wi_token name    = wi_parser_expect(compiler->parser, WI_TOKEN_NAME);
    wi_vardata      vardata = _compiler_parse_attrs(compiler);
    compiler->var_name      = name;
    _compiler_decl_var(compiler, name, vardata);

    wi_parser_expect(compiler->parser, WI_TOKEN_COLON_EQUAL);
    _compiler_expr(compiler);
    wi_parser_expect(compiler->parser, WI_TOKEN_SEMICOLON);

    _compiler_def_var(compiler);
    compiler->var_name = WI_BLANK_TOKEN;
}

static void
_compiler_decl(struct wi_compiler* compiler) {
    if (wi_parser_check_decl(compiler->parser)) {
        _compiler_name_decl(compiler);
    } else {
        _compiler_stmt(compiler);
    }
}

struct wi_prototype*
wi_compile(struct wi_state* state, const char* src, struct wi_module* module) {
    if (!wi_utf8_validate(src, (int)strlen(src))) {
        /* we can't use amazing wi_parser_X functions so... we do it the barbaric way... */
        state->error(state, "compile error: invalid utf-8 sequence in script\n");
        wi_printf(state, state->error, "   --> %s\n", module->path->buf);
        return NULL;
    }

    struct wi_lexer lexer;
    wi_lexer_init(&lexer, module->path->buf, src);

    struct wi_parser* parser = wi_new_parser(&lexer, state->gc);

    if (!parser) {
        wi_state_oom(state, "failed to allocate the parser (wi_compile)");
    }

    int       roots      = state->gc->temp_root_count;
    ptrdiff_t top        = state->stack_top - state->stack;
    int       jmp_result = setjmp(parser->error_jmp);

    if (jmp_result == WI_RUN_OK) {
        struct wi_compiler* compiler = wi_new_compiler(NULL, state, parser, module);

        if (!compiler) {
            wi_parser_oom(parser, "failed to allocate the compiler (wi_compile)");
        }

        /* first token must go through advance too, or its lexer error never gets raised */
        wi_parser_advance(parser);

        while (!wi_parser_is_at_end(compiler->parser)) {
            _compiler_decl(compiler);
        }

        struct wi_prototype* prototype = _compiler_end(compiler);

        wi_delete_parser(parser);
        wi_delete_compiler(compiler);

        return prototype;
    }

    wi_delete_compilers(state->gc);
    wi_delete_parser(parser);
    state->stack_top           = state->stack + top;
    state->gc->temp_root_count = roots;

    if (jmp_result == WI_RUN_OOM) {
        wi_state_fatal_jmp(state, WI_RUN_OOM);
    }

    return NULL;
}
