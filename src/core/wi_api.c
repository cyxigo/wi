#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../std/wi_base.h"
#include "../std/wi_io.h"
#include "../std/wi_math.h"
#include "../std/wi_os.h"
#include "../stm/wi_array.h"
#include "../stm/wi_map.h"
#include "../stm/wi_string.h"
#include "wi_box.h"
#include "wi_gc.h"
#include "wi_state.h"
#include "wi_table.h"
#include "wi_util.h"
#include "wi_value.h"

int
wi_abi_version(void) {
    return WI_VERSION_MAJOR;
}

void
wi_check_version(struct wi_state* state, int major, int minor, const char* name) {
    if (WI_LIKELY(major == WI_VERSION_MAJOR && minor <= WI_VERSION_MINOR)) {
        return;
    }

    const char*         who      = name ? name : "foreign code";
    struct wi_compiler* compiler = state->gc->compiler;

    if (!compiler) {
        wi_state_error(state, "%s needs Wi version %i.%i but running Wi %i.%i", who, major, minor,
                       WI_VERSION_MAJOR, WI_VERSION_MINOR);
    }

    wi_parser_error_at_prev(compiler->parser, "%s needs Wi version %i.%i but running Wi %i.%i", who, major, minor,
                            WI_VERSION_MAJOR, WI_VERSION_MINOR);
}

struct _load_args {
    const char*        path;
    const char*        src;
    enum wi_run_result result;
};

static void
_load(struct wi_state* state, void* data) {
    struct _load_args* args   = data;
    struct wi_module*  module = wi_new_module(state->gc, args->path);
    WI_GC_PUSH_ROOT(state->gc, module);

    struct wi_closure* closure = wi_state_compile(state, args->src, module);
    wi_gc_pop_root(state->gc);

    if (!closure) {
        args->result = WI_RUN_ERROR;
        return;
    }

    wi_state_ppush(state, WI_MAKE_BOX_VALUE(closure));
}

enum wi_run_result
wi_load(struct wi_state* state, const char* path, const char* src) {
    struct _load_args args    = {path, src, WI_RUN_OK};
    state->was_eof_error      = false;
    enum wi_run_result result = wi_state_pcall(state, _load, &args);
    return result == WI_RUN_OK ? args.result : result;
}

wi_ref
wi_ref_create(struct wi_state* state) {
    wi_value value = wi_state_top(state);
    wi_table_set(&state->refs, wi_make_real_value(state->ref_next), value);
    wi_state_drop(state);
    return state->ref_next++;
}

bool
wi_ref_push(struct wi_state* state, wi_ref ref) {
    wi_value value;

    if (!wi_table_get(&state->refs, wi_make_real_value(ref), &value)) {
        return false;
    }

    wi_state_ppush(state, value);
    return true;
}

void
wi_ref_delete(struct wi_state* state, wi_ref ref) {
    wi_table_delete(&state->refs, wi_make_real_value(ref));
}

static const struct {
    wi_builtin bit;
    void (*def)(struct wi_state* state);
} _g_builtins[] = {
    {WI_BUILTIN_BASE,   wi_state_def_std_base  },
    {WI_BUILTIN_OS,     wi_state_def_std_os    },
    {WI_BUILTIN_IO,     wi_state_def_std_io    },
    {WI_BUILTIN_MATH,   wi_state_def_std_math  },
    {WI_BUILTIN_STRING, wi_state_def_stm_string},
    {WI_BUILTIN_ARRAY,  wi_state_def_stm_array },
    {WI_BUILTIN_MAP,    wi_state_def_stm_map   },
};

static void
_def_builtin(struct wi_state* state, void* data) {
    wi_builtin* builtins = data;

    for (size_t i = 0; i < sizeof(_g_builtins) / sizeof(_g_builtins[0]); i++) {
        if (*builtins & _g_builtins[i].bit) {
            _g_builtins[i].def(state);
        }
    }
}

enum wi_run_result
wi_def_builtin(struct wi_state* state, wi_builtin builtins) {
    return wi_state_pcall(state, _def_builtin, &builtins);
}

enum wi_run_result
wi_def_std(struct wi_state* state) {
    return wi_def_builtin(state, WI_BUILTIN_STD);
}

enum wi_run_result
wi_def_stm(struct wi_state* state) {
    return wi_def_builtin(state, WI_BUILTIN_STM);
}

void
wi_def(struct wi_state* state, const char* name) {
    wi_value          value    = wi_state_top(state);
    struct wi_string* name_box = wi_make_string(state->gc, name);
    WI_GC_PUSH_ROOT(state->gc, name_box);

    wi_table_set(&state->foreign, WI_MAKE_BOX_VALUE(name_box), value);
    wi_gc_pop_root(state->gc);
    wi_state_drop(state);
}

static bool
_find_in_table(struct wi_state* state, struct wi_table* table, const char* name) {
    struct wi_string* name_box = wi_make_string(state->gc, name);
    wi_value          value;

    if (!wi_table_get(table, WI_MAKE_BOX_VALUE(name_box), &value)) {
        return false;
    }

    wi_state_ppush(state, value);
    return true;
}

bool
wi_find(struct wi_state* state, const char* name) {
    if (_find_in_table(state, &state->foreign, name)) {
        return true;
    }

    return wi_module_get(state, state->main_module, name);
}

void
wi_call(struct wi_state* state, uint8_t arg_count, bool drop) {
    wi_value value = wi_state_peek(state, arg_count);

    if (WI_UNLIKELY(!wi_value_is_callable(value))) {
        wi_state_error(state, "cannot use operator '()' on a value of type %s", wi_value_type(value));
    }

    wi_state_call(state, value, arg_count, drop);
}

bool
wi_pcall(struct wi_state* state, uint8_t arg_count, bool drop, char** error) {
    struct wi_recovery* recovery = wi_state_push_recovery(state);
    /* the callee and its arguments belong to the call, so an error has to close their upvalues too */
    recovery->stack_top -= arg_count + 1;
    bool ok = setjmp(recovery->jmp) == WI_RUN_OK;

    if (ok) {
        wi_call(state, arg_count, drop);
    }

    /* strdup because after we pop the recovery, GC will free its error */
    char* message = !ok && error ? wi_strdup(recovery->error->buf) : NULL;
    wi_state_pop_recovery(state);

    if (error) {
        if (!ok && !message) {
            wi_state_oom(state, "failed to allocate an error message (wi_pcall)");
        }

        *error = message;
    }

    return ok;
}

const char*
wi_type(struct wi_state* state) {
    return wi_value_type(wi_state_top(state));
}

bool
wi_is_real(struct wi_state* state) {
    return wi_value_is_real(wi_state_top(state));
}

bool
wi_is_null(struct wi_state* state) {
    return wi_value_is_null(wi_state_top(state));
}

bool
wi_is_bool(struct wi_state* state) {
    return wi_value_is_bool(wi_state_top(state));
}

bool
wi_is_string(struct wi_state* state) {
    return wi_value_is_string(wi_state_top(state));
}

bool
wi_is_function(struct wi_state* state) {
    return wi_value_is_callable(wi_state_top(state));
}

bool
wi_is_array(struct wi_state* state) {
    return wi_value_is_array(wi_state_top(state));
}

bool
wi_is_map(struct wi_state* state) {
    return wi_value_is_map(wi_state_top(state));
}

bool
wi_is_object(struct wi_state* state) {
    return wi_value_is_object(wi_state_top(state));
}

static bool
_is_userdata(wi_value value, const char* name) {
    return wi_value_is_userdata(value) && strcmp(wi_value_as_userdata(value)->name->buf, name) == 0;
}

bool
wi_is_userdata(struct wi_state* state, const char* name) {
    return _is_userdata(wi_state_top(state), name);
}

bool
wi_is_module(struct wi_state* state) {
    return wi_value_is_module(wi_state_top(state));
}

void
wi_push_real(struct wi_state* state, wi_real real) {
    wi_state_ppush(state, wi_make_real_value(wi_canon_real(real)));
}

void
wi_push_null(struct wi_state* state) {
    wi_state_ppush(state, wi_make_null_value());
}

void
wi_push_bool(struct wi_state* state, bool bool_) {
    wi_state_ppush(state, wi_make_bool_value(bool_));
}

void
wi_push_string(struct wi_state* state, const char* string) {
    wi_push_lstring(state, string, (int)strlen(string));
}

void
wi_push_lstring(struct wi_state* state, const char* string, int count) {
    struct wi_string* box = wi_copy_cstring(state->gc, string, count);
    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));
}

struct wi_array*
wi_push_array(struct wi_state* state) {
    struct wi_array* box = wi_new_array(state->gc);
    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));
    return box;
}

struct wi_map*
wi_push_map(struct wi_state* state) {
    struct wi_map* box = wi_new_map(state->gc);
    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));
    return box;
}

struct wi_module*
wi_push_module(struct wi_state* state, const char* path) {
    struct wi_module* box = wi_new_module(state->gc, path);
    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));
    return box;
}

void
wi_push_foreign(struct wi_state* state, wi_foreign_fn fn, uint8_t arity, bool is_variadic) {
    struct wi_foreign* box = wi_new_foreign(state->gc, fn, arity, is_variadic);
    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));
}

struct wi_object*
wi_push_object(struct wi_state* state) {
    struct wi_object* box = wi_new_object(state->gc);
    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));
    return box;
}

void
wi_push_userdata(struct wi_state* state, const char* name, void* userdata, wi_userdata_finalizer_fn finalizer) {
    bool owned = userdata && finalizer;

    if (owned) {
        wi_state_push_cleanup(state, userdata, finalizer);
    }

    struct wi_string* name_box = wi_make_string(state->gc, name);
    WI_GC_PUSH_ROOT(state->gc, name_box);

    /*
        no data yet, so if anything below fails the box has nothing to finalize
        otherwise the cleanup and the GC would both run the finalizer on it
    */
    struct wi_userdata* box = wi_new_userdata(state->gc, name_box, NULL, finalizer);
    wi_gc_pop_root(state->gc);
    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));

    box->data = userdata;

    if (owned) {
        wi_state_drop_cleanup(state);
    }
}

void
wi_drop(struct wi_state* state) {
    wi_state_drop(state);
}

static WI_NORETURN void
_pop_error(struct wi_state* state, const char* expected, wi_value value) {
    wi_state_error(state, "expected a value of type %s but got %s", expected, wi_value_type(value));
}

static WI_NORETURN void
_arg_error(struct wi_state* state, const char* expected, uint8_t arg) {
    wi_state_error(state, "bad argument %hhu - expected a value of type %s but got %s", arg, expected,
                   wi_value_type(state->ffi_stack[arg]));
}

wi_real
wi_pop_real(struct wi_state* state) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_real(value))) {
        _pop_error(state, "real", value);
    }

    return wi_value_as_real(value);
}

void
wi_pop_null(struct wi_state* state) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_null(value))) {
        _pop_error(state, "null", value);
    }
}

bool
wi_pop_bool(struct wi_state* state) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_bool(value))) {
        _pop_error(state, "bool", value);
    }

    return wi_value_as_bool(value);
}

static char*
_string_data(struct wi_string* string, int* count, int* len) {
    if (count) {
        *count = string->count;
    }

    if (len) {
        *len = string->len;
    }

    return string->buf;
}

char*
wi_pop_string(struct wi_state* state, int* count, int* len) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_string(value))) {
        _pop_error(state, "string", value);
    }

    return _string_data(wi_value_as_string(value), count, len);
}

struct wi_array*
wi_pop_array(struct wi_state* state) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_array(value))) {
        _pop_error(state, "array", value);
    }

    return wi_value_as_array(value);
}

struct wi_map*
wi_pop_map(struct wi_state* state) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_map(value))) {
        _pop_error(state, "map", value);
    }

    return wi_value_as_map(value);
}

struct wi_object*
wi_pop_object(struct wi_state* state) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_object(value))) {
        _pop_error(state, "object", value);
    }

    return wi_value_as_object(value);
}

void*
wi_pop_userdata(struct wi_state* state, const char* name) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!_is_userdata(value, name))) {
        _pop_error(state, name, value);
    }

    return wi_value_as_userdata(value)->data;
}

struct wi_module*
wi_pop_module(struct wi_state* state) {
    wi_value value = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_module(value))) {
        _pop_error(state, "module", value);
    }

    return wi_value_as_module(value);
}

const char*
wi_arg_type(struct wi_state* state, uint8_t arg) {
    return wi_value_type(state->ffi_stack[arg]);
}

bool
wi_arg_is_real(struct wi_state* state, uint8_t arg) {
    return wi_value_is_real(state->ffi_stack[arg]);
}

bool
wi_arg_is_null(struct wi_state* state, uint8_t arg) {
    return wi_value_is_null(state->ffi_stack[arg]);
}

bool
wi_arg_is_bool(struct wi_state* state, uint8_t arg) {
    return wi_value_is_bool(state->ffi_stack[arg]);
}

bool
wi_arg_is_string(struct wi_state* state, uint8_t arg) {
    return wi_value_is_string(state->ffi_stack[arg]);
}

bool
wi_arg_is_function(struct wi_state* state, uint8_t arg) {
    return wi_value_is_callable(state->ffi_stack[arg]);
}

bool
wi_arg_is_array(struct wi_state* state, uint8_t arg) {
    return wi_value_is_array(state->ffi_stack[arg]);
}

bool
wi_arg_is_map(struct wi_state* state, uint8_t arg) {
    return wi_value_is_map(state->ffi_stack[arg]);
}

bool
wi_arg_is_object(struct wi_state* state, uint8_t arg) {
    return wi_value_is_object(state->ffi_stack[arg]);
}

bool
wi_arg_is_userdata(struct wi_state* state, uint8_t arg, const char* name) {
    return _is_userdata(state->ffi_stack[arg], name);
}

bool
wi_arg_is_module(struct wi_state* state, uint8_t arg) {
    return wi_value_is_module(state->ffi_stack[arg]);
}

void
wi_push_arg(struct wi_state* state, uint8_t arg) {
    wi_state_ppush(state, state->ffi_stack[arg]);
}

wi_real
wi_arg_real(struct wi_state* state, uint8_t arg) {
    if (WI_UNLIKELY(!wi_arg_is_real(state, arg))) {
        _arg_error(state, "real", arg);
    }

    return wi_value_as_real(state->ffi_stack[arg]);
}

void
wi_arg_null(struct wi_state* state, uint8_t arg) {
    if (WI_UNLIKELY(!wi_arg_is_null(state, arg))) {
        _arg_error(state, "null", arg);
    }
}

bool
wi_arg_bool(struct wi_state* state, uint8_t arg) {
    if (WI_UNLIKELY(!wi_arg_is_bool(state, arg))) {
        _arg_error(state, "bool", arg);
    }

    return wi_value_as_bool(state->ffi_stack[arg]);
}

char*
wi_arg_string(struct wi_state* state, uint8_t arg, int* count, int* len) {
    if (WI_UNLIKELY(!wi_arg_is_string(state, arg))) {
        _arg_error(state, "string", arg);
    }

    return _string_data(wi_value_as_string(state->ffi_stack[arg]), count, len);
}

void
wi_arg_check_function(struct wi_state* state, uint8_t arg, uint8_t arity) {
    wi_value value = state->ffi_stack[arg];

    if (WI_UNLIKELY(!wi_value_is_callable(value))) {
        _arg_error(state, "function", arg);
    }

    uint8_t fn_arity;
    bool    is_variadic;

    if (wi_value_is_closure(value)) {
        struct wi_prototype* prototype = wi_value_as_closure(value)->prototype;
        fn_arity                       = prototype->arity;
        is_variadic                    = prototype->is_variadic;
    } else {
        struct wi_foreign* foreign = wi_value_as_foreign(value);
        fn_arity                   = foreign->arity;
        is_variadic                = foreign->is_variadic;
    }

    if (is_variadic ? arity < fn_arity : arity != fn_arity) {
        wi_state_error(state, "bad argument %hhu - expected a function that takes %hhu arguments but got %s%hhu",
                       arg, arity, is_variadic ? "at least " : "", fn_arity);
    }
}

void
wi_arg_function(struct wi_state* state, uint8_t arg, uint8_t arity) {
    wi_arg_check_function(state, arg, arity);
    wi_state_ppush(state, state->ffi_stack[arg]);
}

struct wi_array*
wi_arg_array(struct wi_state* state, uint8_t arg) {
    if (WI_UNLIKELY(!wi_arg_is_array(state, arg))) {
        _arg_error(state, "array", arg);
    }

    return wi_value_as_array(state->ffi_stack[arg]);
}

struct wi_map*
wi_arg_map(struct wi_state* state, uint8_t arg) {
    if (WI_UNLIKELY(!wi_arg_is_map(state, arg))) {
        _arg_error(state, "map", arg);
    }

    return wi_value_as_map(state->ffi_stack[arg]);
}

struct wi_object*
wi_arg_object(struct wi_state* state, uint8_t arg) {
    if (WI_UNLIKELY(!wi_arg_is_object(state, arg))) {
        _arg_error(state, "object", arg);
    }

    return wi_value_as_object(state->ffi_stack[arg]);
}

void*
wi_arg_userdata(struct wi_state* state, uint8_t arg, const char* name) {
    if (WI_UNLIKELY(!wi_arg_is_userdata(state, arg, name))) {
        _arg_error(state, name, arg);
    }

    return wi_value_as_userdata(state->ffi_stack[arg])->data;
}

struct wi_module*
wi_arg_module(struct wi_state* state, uint8_t arg) {
    if (WI_UNLIKELY(!wi_arg_is_module(state, arg))) {
        _arg_error(state, "module", arg);
    }

    return wi_value_as_module(state->ffi_stack[arg]);
}

int
wi_array_count(struct wi_array* array) {
    return array->items.count;
}

void
wi_array_add(struct wi_state* state, struct wi_array* array) {
    wi_gc_array_add(state->gc, array, wi_state_top(state));
    wi_state_drop(state);
}

bool
wi_array_set(struct wi_state* state, struct wi_array* array, int index) {
    wi_value value = wi_state_pop(state);

    if (index < 0 || index >= array->items.count) {
        return false;
    }

    wi_gc_array_set(state->gc, array, index, value);
    return true;
}

bool
wi_array_get(struct wi_state* state, struct wi_array* array, int index) {
    if (index < 0 || index >= array->items.count) {
        return false;
    }

    wi_state_ppush(state, array->items.data[index]);
    return true;
}

int
wi_map_count(struct wi_map* map) {
    return map->items.live_count;
}

void
wi_map_set(struct wi_state* state, struct wi_map* map) {
    wi_value value = wi_state_top(state);
    wi_value key   = wi_state_peek(state, 1);
    wi_state_check_map_key(state, key);
    WI_GC_TABLE_SET(state->gc, map, &map->items, key, value);
    wi_state_drop(state);
    wi_state_drop(state);
}

bool
wi_map_get(struct wi_state* state, struct wi_map* map) {
    wi_value key = wi_state_pop(state);
    wi_value value;

    if (!wi_table_get(&map->items, key, &value)) {
        return false;
    }

    wi_state_ppush(state, value);
    return true;
}

static bool
_table_next(struct wi_state* state, struct wi_table* table, int* iter) {
    while (*iter < table->capacity) {
        struct wi_entry* entry = &table->entries[(*iter)++];

        if (wi_value_is_empty(entry->key)) {
            continue;
        }

        wi_state_ppush(state, entry->key);
        wi_state_ppush(state, entry->value);
        return true;
    }

    return false;
}

bool
wi_map_next(struct wi_state* state, struct wi_map* map, int* iter) {
    return _table_next(state, &map->items, iter);
}

void
wi_object_set(struct wi_state* state, struct wi_object* object, const char* name) {
    wi_value          value      = wi_state_top(state);
    struct wi_string* name_box   = wi_make_string(state->gc, name);
    wi_value          name_value = WI_MAKE_BOX_VALUE(name_box);
    WI_GC_PUSH_ROOT(state->gc, name_box);
    WI_GC_TABLE_SET(state->gc, object, &object->fields, name_value, value);
    wi_gc_pop_root(state->gc);
    wi_state_drop(state);
}

bool
wi_object_get(struct wi_state* state, struct wi_object* object, const char* name) {
    return _find_in_table(state, &object->fields, name);
}

bool
wi_object_next(struct wi_state* state, struct wi_object* object, int* iter) {
    return _table_next(state, &object->fields, iter);
}

void
wi_module_set(struct wi_state* state, struct wi_module* module, const char* name) {
    wi_value value = wi_state_top(state);

    struct wi_string* name_box   = wi_make_string(state->gc, name);
    wi_value          name_value = WI_MAKE_BOX_VALUE(name_box);
    WI_GC_PUSH_ROOT(state->gc, name_box);

    wi_value existing;

    if (wi_table_get(&module->vars, name_value, &existing)) {
        int index                   = wi_value_as_vardata_index(existing);
        module->globals.data[index] = value;
    } else {
        int index = module->globals.count;

        if (index >= WI_GLOBAL_MAX) {
            wi_state_error(state, "too many globals in a module (limit is %i)", WI_GLOBAL_MAX);
        }

        wi_vardata vardata = WI_DEFAULT_VARDATA;
        wi_vardata_set_index(&vardata, (uint16_t)index);

        wi_table_set(&module->vars, name_value, wi_make_real_value(vardata));
        WI_GC_WRITE_BARRIER(state->gc, module, name_value);
        wi_value_buf_add(&module->globals, value);
    }

    WI_GC_WRITE_BARRIER(state->gc, module, value);
    wi_table_set(&module->exports, name_value, wi_make_true_value());

    wi_gc_pop_root(state->gc);
    wi_state_drop(state);
}

bool
wi_module_get(struct wi_state* state, struct wi_module* module, const char* name) {
    struct wi_string* name_box = wi_make_string(state->gc, name);
    wi_value          vardata_value;

    if (!wi_table_get(&module->vars, WI_MAKE_BOX_VALUE(name_box), &vardata_value)) {
        return false;
    }

    int index = wi_value_as_vardata_index(vardata_value);
    wi_state_ppush(state, module->globals.data[index]);
    return true;
}

bool
wi_module_next(struct wi_state* state, struct wi_module* module, int* iter) {
    struct wi_table* table = &module->vars;

    while (*iter < table->capacity) {
        struct wi_entry* entry = &table->entries[(*iter)++];

        if (wi_value_is_empty(entry->key)) {
            continue;
        }

        int index = wi_value_as_vardata_index(entry->value);
        wi_state_ppush(state, entry->key);
        wi_state_ppush(state, module->globals.data[index]);
        return true;
    }

    return false;
}
