#include "wi_state.h"

#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../include/wi_conf.h"
#include "wi_box.h"
#include "wi_buf.h"
#include "wi_compiler.h"
#include "wi_gc.h"
#include "wi_table.h"
#include "wi_util.h"
#include "wi_value.h"

WI_INLINE void
_state_close_upvalues(struct wi_state* state, wi_value* last) {
    while (WI_UNLIKELY(state->open_upvalues && state->open_upvalues->location >= last)) {
        struct wi_upvalue* upvalue = state->open_upvalues;

        upvalue->closed   = *upvalue->location;
        upvalue->location = &upvalue->closed;
        WI_GC_WRITE_BARRIER(state->gc, upvalue, upvalue->closed);

        state->open_upvalues = upvalue->next;
    }
}

static void
_state_default_out(struct wi_state* state, const char* text) {
    WI_UNUSED(state);
    fputs(text, stdout);
}

static void
_state_default_error(struct wi_state* state, const char* text) {
    WI_UNUSED(state);
    fputs(text, stderr);
}

static void
_state_default_on_compile(struct wi_state* state) {
    WI_UNUSED(state);
    /* do nothing */
}

static char*
_state_default_import_load(struct wi_state* state, const char* path) {
    char* buf = wi_read_file(path);

    if (!buf) {
        wi_state_error(state, "failed to read file %s: %s", path, strerror(errno));
    }

    return buf;
}

static bool
_state_default_import_exists(struct wi_state* state, const char* path) {
    WI_UNUSED(state);
    return wi_file_exists(path);
}

static void
_state_init(struct wi_state* state, void* data) {
    WI_UNUSED(data);
    state->main_module          = wi_new_module(state->gc, "<main>");
    state->main_module->is_main = true;
    wi_state_seed_rand(state, (uint64_t)time(NULL) ^ (uint64_t)(uintptr_t)state);
}

struct wi_state*
wi_new_state(wi_conf* conf) {
    struct wi_state* state = (struct wi_state*)malloc(sizeof(struct wi_state));

    if (!state) {
        return NULL;
    }

    state->conf = conf;
    state->gc   = wi_new_gc(state->conf);

    if (!state->gc) {
        free(state);
        return NULL;
    }

    state->gc->state = state;

    state->was_eof_error = false;
    state->exit_code     = 0;

    state->out   = _state_default_out;
    state->error = _state_default_error;

    state->on_compile    = _state_default_on_compile;
    state->import_load   = _state_default_import_load;
    state->import_exists = _state_default_import_exists;

    state->extra = NULL;

    state->script_argc = 0;
    state->script_argv = NULL;

    state->interrupted = 0;

    state->recoveries = NULL;

    state->cleanups         = NULL;
    state->cleanup_capacity = 0;
    state->cleanup_count    = 0;

    state->frames         = NULL;
    state->frame_capacity = 0;

    state->stack          = (wi_value*)malloc(sizeof(wi_value) * WI_STACK_MIN);
    state->stack_capacity = WI_STACK_MIN;

    if (!state->stack) {
        wi_delete_gc(state->gc);
        free(state);
        return NULL;
    }

    state->open_upvalues = NULL;
    state->stack_end     = state->stack + state->stack_capacity;
    state->stack_top     = state->stack;
    state->ffi_stack     = NULL;
    state->frame_count   = 0;
    state->c_depth       = 0;

    wi_table_init(&state->foreign, state->gc);
    wi_table_init(&state->imported, state->gc);

    state->libs = NULL;

    wi_table_init(&state->stm_string, state->gc);
    wi_table_init(&state->stm_array, state->gc);
    wi_table_init(&state->stm_map, state->gc);

    wi_table_init(&state->refs, state->gc);
    state->ref_next = 0;

    /* last here so every table above is initialized before first allocation can trigger a gc */
    state->main_module = NULL;

    /* allocations in _state_init can fail, catch them */
    if (wi_state_pcall(state, _state_init, NULL) != WI_RUN_OK) {
        wi_delete_state(state);
        return NULL;
    }

    return state;
}

void
wi_delete_state(struct wi_state* state) {
    free(state->frames);
    free(state->cleanups);
    free(state->stack);

    wi_table_free(&state->foreign);
    wi_table_free(&state->imported);

    wi_table_free(&state->stm_string);
    wi_table_free(&state->stm_array);
    wi_table_free(&state->stm_map);

    wi_table_free(&state->refs);
    wi_delete_gc(state->gc);

    wi_state_close_libs(state);
    free(state);
}

void
wi_state_tune_gc(struct wi_state* state, size_t min_heap, size_t heap_grow_factor, size_t young_max) {
    struct wi_gc* gc     = state->gc;
    gc->min_heap         = min_heap;
    gc->heap_grow_factor = heap_grow_factor < 1 ? 1 : heap_grow_factor;
    gc->young_max        = young_max;
    gc->next_major       = min_heap;
}

size_t
wi_state_memory_used(struct wi_state* state) {
    return state->gc->bytes_allocated;
}

void
wi_state_collect_garbage(struct wi_state* state) {
    wi_gc_collect_major(state->gc);
}

bool
wi_state_was_eof_error(struct wi_state* state) {
    return state->was_eof_error;
}

int
wi_state_exit_code(struct wi_state* state) {
    return state->exit_code;
}

void
wi_state_set_callbacks(struct wi_state* state, wi_print_fn out_fn, wi_print_fn error_fn,
                       wi_on_compile_fn on_compile_fn, wi_import_load_fn import_load_fn,
                       wi_import_exists_fn import_exists_fn) {
    if (out_fn) {
        state->out = out_fn;
    }

    if (error_fn) {
        state->error = error_fn;
    }

    if (on_compile_fn) {
        state->on_compile = on_compile_fn;
    }

    if (import_load_fn) {
        state->import_load = import_load_fn;
    }

    if (import_exists_fn) {
        state->import_exists = import_exists_fn;
    }
}

void
wi_state_set_args(struct wi_state* state, int argc, const char** argv) {
    state->script_argc = argc;
    state->script_argv = argv;
}

void
wi_state_set_extra(struct wi_state* state, void* extra) {
    state->extra = extra;
}

void*
wi_state_extra(struct wi_state* state) {
    return state->extra;
}

struct wi_lib_node*
wi_state_add_lib(struct wi_state* state, wi_lib_handle handle) {
    struct wi_lib_node* lib = state->libs;

    while (lib) {
        if (lib->handle == handle) {
            /*
                we expect a handle to be opened by the point of calling this function
                so we use wi_lib_close if we are trying to load it again
                safe because both FreeLibrary and dlclose just decrement the reference count
                of the handle
            */
            wi_lib_close(handle);
            return lib;
        }

        lib = lib->next;
    }

    struct wi_lib_node* new_lib = (struct wi_lib_node*)malloc(sizeof(struct wi_lib_node));

    if (!new_lib) {
        wi_lib_close(handle);
        wi_state_oom(state, "failed to allocate a library node (wi_state_add_lib)");
    }

    new_lib->next   = state->libs;
    new_lib->handle = handle;
    new_lib->module = NULL;
    state->libs     = new_lib;

    return new_lib;
}

void
wi_state_close_libs(struct wi_state* state) {
    struct wi_lib_node* lib = state->libs;

    while (lib) {
        struct wi_lib_node* next = lib->next;
        wi_lib_close(lib->handle);
        free(lib);
        lib = next;
    }

    state->libs = NULL;
}

static struct wi_recovery*
_state_new_recovery(struct wi_state* state, bool catch_all) {
    struct wi_recovery* recovery = (struct wi_recovery*)malloc(sizeof(struct wi_recovery));

    if (!recovery) {
        return NULL;
    }

    recovery->next            = state->recoveries;
    recovery->catch_all       = catch_all;
    recovery->compiler        = state->gc->compiler;
    recovery->frame_count     = state->frame_count;
    recovery->c_depth         = state->c_depth;
    recovery->stack_top       = state->stack_top;
    recovery->ffi_stack       = state->ffi_stack;
    recovery->temp_root_count = state->gc->temp_root_count;
    recovery->cleanup_count   = state->cleanup_count;
    recovery->error           = NULL;
    state->recoveries         = recovery;

    return recovery;
}

struct wi_recovery*
wi_state_push_recovery(struct wi_state* state) {
    struct wi_recovery* recovery = _state_new_recovery(state, false);

    if (!recovery) {
        wi_state_oom(state, "failed to allocate a recovery (wi_state_push_recovery)");
    }

    return recovery;
}

void
wi_state_pop_recovery(struct wi_state* state) {
    struct wi_recovery* recovery = state->recoveries;

    if (WI_UNLIKELY(!recovery)) {
        return;
    }

    state->recoveries = recovery->next;
    free(recovery);
}

void
wi_state_grow_cleanups(struct wi_state* state, void* data, wi_cleanup_fn fn) {
    int                capacity = wi_grow_capacity(state->cleanup_capacity);
    struct wi_cleanup* cleanups =
        (struct wi_cleanup*)realloc(state->cleanups, sizeof(struct wi_cleanup) * (size_t)capacity);

    if (WI_UNLIKELY(!cleanups)) {
        fn(data);
        wi_state_oom(state, "failed to allocate a cleanup (wi_state_grow_cleanups)");
    }

    state->cleanups         = cleanups;
    state->cleanup_capacity = capacity;
}

static WI_NORETURN void
_state_jmp(struct wi_state* state, struct wi_recovery* recovery, enum wi_run_result result) {
    /*
        a compile that started after this recovery was pushed is about to be skipped
        (e.g. an error in a foreign library's wi_module_init), so whatever it was holding is ours to free
        if the recovery was pushed during the compile, the compile survives and must stay intact
    */
    if (!recovery->compiler && state->gc->compiler) {
        wi_delete_parser(state->gc->compiler->parser);
        wi_delete_compilers(state->gc);
    }

    while (state->cleanup_count > recovery->cleanup_count) {
        wi_state_pop_cleanup(state);
    }

    _state_close_upvalues(state, recovery->stack_top);
    state->frame_count         = recovery->frame_count;
    state->c_depth             = recovery->c_depth;
    state->stack_top           = recovery->stack_top;
    state->ffi_stack           = recovery->ffi_stack;
    state->gc->temp_root_count = recovery->temp_root_count;
    longjmp(recovery->jmp, (int)result);
}

/*
    jump to the closest catch_all recovery, popping every other one above it
    so fatal here means "no local recovery can recover this"
*/
WI_NORETURN void
wi_state_fatal_jmp(struct wi_state* state, enum wi_run_result result) {
    struct wi_recovery* target = state->recoveries;

    while (target && !target->catch_all) {
        target = target->next;
    }

    /*
        an api function was used outside of wi_state_run, wi_state_pcall and foreign code, nowhere to jump to
        sorry host
    */
    if (!target) {
        abort();
    }

    while (state->recoveries != target) {
        wi_state_pop_recovery(state);
    }

    _state_jmp(state, target, result);
}

enum wi_run_result
wi_state_pcall(struct wi_state* state, wi_pcall_fn fn, void* data) {
    struct wi_recovery* recovery = _state_new_recovery(state, true);

    if (!recovery) {
        wi_state_report_oom(state, "failed to allocate a recovery (wi_state_pcall)");
        return WI_RUN_OOM;
    }

    int result = setjmp(recovery->jmp);

    if (result == WI_RUN_OK) {
        fn(state, data);
    }

    /* on failure wi_state_fatal_jmp already popped everything above us */
    wi_state_pop_recovery(state);
    return (enum wi_run_result)result;
}

WI_NORETURN void
wi_state_error(struct wi_state* state, const char* format, ...) {
    va_list args;
    va_start(args, format);
    struct wi_recovery* recovery = state->recoveries;

    if (recovery && !recovery->catch_all) {
        char* error = wi_vasprintf(format, args);
        va_end(args);

        if (WI_UNLIKELY(!error)) {
            wi_state_oom(state, "failed to allocate an error message (wi_state_error)");
        }

        recovery->error = wi_make_malloc_string(state->gc, error);
        _state_jmp(state, recovery, WI_RUN_ERROR);
    }

    state->error(state, "runtime error: ");
    wi_vprintf(state, state->error, format, args);
    va_end(args);
    state->error(state, "\n");

    for (int i = state->frame_count - 1; i >= 0; i--) {
        struct wi_call_frame* frame     = &state->frames[i];
        struct wi_prototype*  prototype = frame->closure->prototype;
        int                   line      = prototype->code.lines.data[frame->ip - prototype->code.bytes.data - 1];
        wi_printf(state, state->error, "   --> %s:%i", prototype->path->buf, line);

        if (prototype->is_main) {
            state->error(state, " in main function\n");
        } else if (prototype->name) {
            wi_printf(state, state->error, " in %s()\n", prototype->name->buf);
        } else {
            state->error(state, " in anonymous function\n");
        }
    }

    wi_state_fatal_jmp(state, WI_RUN_ERROR);
}

WI_NORETURN void
wi_state_arity_error(struct wi_state* state, uint8_t arity, uint8_t arg_count, bool is_variadic, bool takes_self) {
    const char* hint = "";

    /*
        one argument short on a function that takes self, either '.' was used instead of '->'
        or an argument is missing
    */
    if (takes_self && arg_count + 1 == arity) {
        hint = " ('->' passes self)";
    }

    wi_state_error(state, "expected %s%hhu arguments but got %hhu%s", is_variadic ? "at least " : "", arity,
                   arg_count, hint);
}

void
wi_state_report_oom(struct wi_state* state, const char* what) {
    /* directly because wi_printf allocates via wi_vprintf */
    state->error(state, "out of memory: ");
    state->error(state, what);
    state->error(state, "\n");
}

WI_NORETURN void
wi_state_oom(struct wi_state* state, const char* what) {
    wi_state_report_oom(state, what);
    wi_state_fatal_jmp(state, WI_RUN_OOM);
}

WI_NORETURN void
wi_state_abort(struct wi_state* state) {
    wi_state_fatal_jmp(state, WI_RUN_ABORT);
}

void
wi_state_interrupt(struct wi_state* state) {
    state->interrupted = 1;
}

WI_INLINE wi_value
_state_make_arith_value(wi_real real) {
    return wi_make_real_value(wi_canon_real(real));
}

WI_INLINE void
_state_bit_shift(struct wi_state* state, bool right) {
    wi_value b = wi_state_pop(state);
    wi_value a = wi_state_pop(state);

    if (WI_UNLIKELY(!wi_value_is_real(a) || !wi_value_is_real(b))) {
        wi_state_error(state, "cannot use operator '%s' on values of type %s and %s", right ? ">>" : "<<",
                       wi_value_type(a), wi_value_type(b));
    }

    int64_t a_int = wi_state_real_to_int(state, wi_value_as_real(a));
    int64_t b_int = wi_state_real_to_int(state, wi_value_as_real(b));

    if (WI_UNLIKELY(b_int < 0 || b_int >= 64)) {
        wi_state_error(state, "shift amount out of range: %lld", b_int);
    }

    int64_t result = right ? a_int >> b_int : (int64_t)((uint64_t)a_int << (uint64_t)b_int);
    wi_state_push(state, wi_make_real_value((wi_real)result));
}

static void
_state_concat(struct wi_state* state) {
    int   a_count;
    int   b_count = 0;
    bool  a_owned;
    bool  b_owned = false;
    char* a_buf   = wi_value_to_buf(wi_state_peek(state, 1), &a_count, &a_owned);
    char* b_buf   = a_buf ? wi_value_to_buf(wi_state_top(state), &b_count, &b_owned) : NULL;
    int   count   = a_count + b_count;
    char* buf     = b_buf ? (char*)malloc((size_t)count + 1) : NULL;

    if (buf) {
        memcpy(buf, a_buf, (size_t)a_count);
        memcpy(buf + a_count, b_buf, (size_t)b_count);
        buf[count] = '\0';
    }

    if (a_owned) {
        free(a_buf);
    }

    if (b_owned) {
        free(b_buf);
    }

    if (!buf) {
        wi_state_oom(state, "failed to allocate a string for concatenation (_state_concat)");
    }

    struct wi_string* result = wi_take_malloc_string(state->gc, buf, count);

    wi_state_drop(state);
    wi_state_drop(state);
    wi_state_push(state, WI_MAKE_BOX_VALUE(result));
}

static void
_state_push_array(struct wi_state* state, int item_count) {
    bool             is_inline = item_count > 0 && item_count <= WI_ARRAY_INLINE_MAX;
    struct wi_array* array;

    if (is_inline) {
        array = wi_new_inline_array(state->gc, item_count);
    } else {
        array = wi_new_array(state->gc);
        WI_GC_PUSH_ROOT(state->gc, array);
        wi_value_buf_reserve(&array->items, item_count);
        wi_gc_pop_root(state->gc);
        array->items.count = item_count;
    }

    wi_value* item_start = state->stack_top - item_count;

    if (item_count > 0) {
        memcpy(array->items.data, item_start, sizeof(wi_value) * (size_t)item_count);
    }

    state->stack_top = item_start;
    wi_state_push(state, WI_MAKE_BOX_VALUE(array));
}

WI_INLINE int
_state_validate_index(struct wi_state* state, const char* target, wi_value value, int count) {
    if (WI_UNLIKELY(!wi_value_is_real(value))) {
        wi_state_error(state, "%s index must be a real but got %s", target, wi_value_type(value));
    }

    int64_t index = wi_state_real_to_int(state, wi_value_as_real(value));

    if (WI_UNLIKELY(index < 0 || index >= count)) {
        wi_state_error(state, "%s index out of range: %lld", target, index);
    }

    return (int)index;
}

static void
_state_subscript_set(struct wi_state* state, wi_value target, wi_value index, wi_value value) {
    if (wi_value_is_array(target)) {
        struct wi_array* array = wi_value_as_array(target);
        int              i     = _state_validate_index(state, "array", index, array->items.count);
        wi_gc_array_set(state->gc, array, i, value);
        return;
    }

    if (wi_value_is_map(target)) {
        struct wi_map* map = wi_value_as_map(target);
        wi_state_check_map_key(state, index);
        WI_GC_TABLE_SET(state->gc, map, &map->items, index, value);
        return;
    }

    wi_state_error(state, "cannot use operator '[]' on a value of type %s", wi_value_type(target));
}

static wi_value
_state_subscript_get(struct wi_state* state, wi_value target, wi_value index) {
    if (WI_UNLIKELY(wi_value_is_string(target))) {
        struct wi_string* string = wi_value_as_string(target);
        int               i      = _state_validate_index(state, "string", index, string->len);
        i                        = wi_utf8_cp_offset(string->buf, string->count, i);
        size_t cp_len            = wi_utf8_cp_len(string->buf[i]);

        char cp_buf[5] = {0};
        memcpy(cp_buf, string->buf + i, cp_len);

        return WI_MAKE_BOX_VALUE(wi_copy_cstring(state->gc, cp_buf, (int)cp_len));
    }

    if (wi_value_is_array(target)) {
        struct wi_array* array = wi_value_as_array(target);
        int              i     = _state_validate_index(state, "array", index, array->items.count);
        return array->items.data[i];
    }

    if (wi_value_is_map(target)) {
        struct wi_map* map = wi_value_as_map(target);
        wi_value       value;

        if (WI_LIKELY(wi_table_get(&map->items, index, &value))) {
            return value;
        }

        char* key;

        if (wi_value_is_string(index)) {
            key = wi_value_as_cstring(index);
        } else {
            key = wi_value_to_string(index);

            if (WI_UNLIKELY(!key)) {
                wi_state_oom(state, "failed to allocate a key string for an error message (_state_subscript_get)");
            }

            /*
                same trick as in _state_import: use gc boxing for cleanup, since wi_state_error longjmps
                why assign to "->buf" you may ask? because wi_take_cstring frees passed to it buffer if it's
                interned
            */
            key = wi_make_malloc_string(state->gc, key)->buf;
        }

        wi_state_error(state, "map has no key %s", key);
    }

    wi_state_error(state, "cannot use operator '[]' on a value of type %s", wi_value_type(target));
}

static struct wi_upvalue*
_state_capture_upvalue(struct wi_state* state, wi_value* local) {
    struct wi_upvalue* prev    = NULL;
    struct wi_upvalue* upvalue = state->open_upvalues;

    while (upvalue && upvalue->location > local) {
        prev    = upvalue;
        upvalue = upvalue->next;
    }

    if (upvalue && upvalue->location == local) {
        return upvalue;
    }

    struct wi_upvalue* new_upvalue = wi_new_upvalue(state->gc, local);
    new_upvalue->next              = upvalue;

    if (!prev) {
        state->open_upvalues = new_upvalue;
    } else {
        prev->next = new_upvalue;
    }

    return new_upvalue;
}

static void
_state_correct_stack(struct wi_state* state, ptrdiff_t diff, wi_value* new_stack) {
    state->stack = new_stack;

    state->stack_top += diff;
    state->stack_end = new_stack + state->stack_capacity;

    /* correct all the recoveries */
    struct wi_recovery* recovery = state->recoveries;

    while (recovery) {
        recovery->stack_top += diff;

        if (recovery->ffi_stack) {
            recovery->ffi_stack += diff;
        }

        recovery = recovery->next;
    }

    /* correct all the call frames */
    for (int i = 0; i < state->frame_count; i++) {
        state->frames[i].slots += diff;
    }

    /* correct even the ffi stack */
    if (state->ffi_stack) {
        state->ffi_stack += diff;
    }

    /* correct all the open upvalues */
    for (struct wi_upvalue* upvalue = state->open_upvalues; upvalue; upvalue = upvalue->next) {
        upvalue->location += diff;
    }
}

static void
_state_capture_overflow_ctx(struct wi_state* state) {
    struct wi_recovery* recovery = state->recoveries;

    /*
        this is useful considering that without this call stack overflow will show you
        exactly WI_STACK_MAX amount of functions in the backtrace
        now that's NOT very useful isn't it?
    */
    if (recovery && recovery->catch_all && recovery->frame_count == 0 && state->frame_count > 0) {
        state->frames[0]   = state->frames[state->frame_count - 1];
        state->frame_count = 1;
    }
}

/*
    ensures [needed] more slots fit past stack top, growing (and correcting) the stack
*/
static void
_state_grow_stack(struct wi_state* state, int needed) {
    int required = (int)(state->stack_top - state->stack) + needed;

    if (required > WI_STACK_MAX) {
        _state_capture_overflow_ctx(state);
        wi_state_error(state, "stack overflow (limit is %i)", WI_STACK_MAX);
    }

    int capacity = state->stack_capacity;

    while (capacity < required) {
        capacity = wi_grow_capacity(capacity);
    }

    if (capacity > WI_STACK_MAX) {
        capacity = WI_STACK_MAX;
    }

    uintptr_t old_addr  = (uintptr_t)state->stack;
    wi_value* new_stack = realloc(state->stack, sizeof(wi_value) * (size_t)capacity);

    if (WI_UNLIKELY(!new_stack)) {
        wi_state_oom(state, "failed to allocate the value stack (_state_grow_stack)");
    }

    state->stack_capacity = capacity;
    /* reallocating memory usually means breaking many many things... */
    ptrdiff_t stack_diff = (ptrdiff_t)((uintptr_t)new_stack - old_addr) / (ptrdiff_t)sizeof(wi_value);
    _state_correct_stack(state, stack_diff, new_stack);
}

WI_INLINE void
_state_reserve_stack(struct wi_state* state, int needed) {
    if (WI_UNLIKELY(state->stack_top + needed > state->stack_end)) {
        _state_grow_stack(state, needed);
    }
}

void
wi_state_reserve_stack(struct wi_state* state, int count) {
    _state_reserve_stack(state, count);
}

void
wi_state_ppush(struct wi_state* state, wi_value value) {
    _state_reserve_stack(state, 1);
    wi_state_push(state, value);
}

WI_INLINE void
_state_call(struct wi_state* state, struct wi_closure* closure, uint8_t arg_count) {
    struct wi_prototype* prototype = closure->prototype;
    wi_state_check_arity(state, prototype->arity, arg_count, prototype->is_variadic, prototype->takes_self);

    /* grow the frames if needed */
    if (WI_UNLIKELY(state->frame_count == state->frame_capacity)) {
        int                   capacity = wi_grow_capacity(state->frame_capacity);
        struct wi_call_frame* frames =
            (struct wi_call_frame*)realloc(state->frames, sizeof(struct wi_call_frame) * (size_t)capacity);

        if (WI_UNLIKELY(!frames)) {
            wi_state_oom(state, "failed to allocate the call frames (_state_call)");
        }

        state->frames         = frames;
        state->frame_capacity = capacity;
    }

    /* calculate and, if needed, grow the slots starting from the stack top */
    _state_reserve_stack(state, prototype->max_slot_count + prototype->is_variadic);
    struct wi_call_frame* frame = &state->frames[state->frame_count++];
    frame->closure              = closure;
    frame->ip                   = prototype->code.bytes.data;

    /*
        for variadic functions, stack looks like:
        [function] [fixed_args] [var_args array]
        here, [fixed_args] is prototype->arity, and -2 is var_args array and the function itself
        for simple functions, stack is:
        [function] [fixed_args]
        so [fixed_args] is simply arg_count and -1 is the function

        we set frame->slots to point to the start of the arguments so function can access them
        as locals! (first slot, which is a function, is a local too - so recursive functions can use it)
    */
    if (WI_UNLIKELY(prototype->is_variadic)) {
        _state_push_array(state, arg_count - prototype->arity);
        frame->slots = state->stack_top - prototype->arity - 2;
    } else {
        frame->slots = state->stack_top - arg_count - 1;
    }
}

WI_INLINE void
_state_tail_call(struct wi_state* state, struct wi_call_frame* frame, struct wi_closure* closure,
                 uint8_t arg_count) {
    struct wi_prototype* prototype = closure->prototype;
    wi_state_check_arity(state, prototype->arity, arg_count, prototype->is_variadic, prototype->takes_self);
    /* calculate and, if needed, grow the slots starting from the reused frame slots */
    _state_reserve_stack(state, prototype->max_slot_count + prototype->is_variadic);
    _state_close_upvalues(state, frame->slots);

    /*
        move new arguments in the place of the old ones
    */
    if (WI_UNLIKELY(prototype->is_variadic)) {
        _state_push_array(state, arg_count - prototype->arity);
        wi_value* callee_slots = state->stack_top - prototype->arity - 2;
        memmove(frame->slots, callee_slots, sizeof(wi_value) * (size_t)(prototype->arity + 2));
        state->stack_top = frame->slots + prototype->arity + 2;
    } else {
        wi_value* callee_slots = state->stack_top - arg_count - 1;
        memmove(frame->slots, callee_slots, sizeof(wi_value) * (size_t)(arg_count + 1));
        state->stack_top = frame->slots + arg_count + 1;
    }

    frame->closure = closure;
    frame->ip      = prototype->code.bytes.data;
}

/*
    basically _find_entry but we assume every key *is* a string box
    which it is, and we can just compare the pointers!
    this trims a bit of overhead
*/
WI_INLINE struct wi_entry*
_state_find_name(struct wi_table* table, wi_value name) {
    if (WI_UNLIKELY(table->capacity == 0)) {
        return NULL;
    }

    struct wi_box* key   = wi_value_as_box(name);
    uint32_t       mask  = (uint32_t)(table->capacity - 1);
    uint32_t       index = wi_value_as_string(name)->hash & mask;

    for (;;) {
        struct wi_entry* entry = &table->entries[index];

        if (WI_LIKELY(wi_value_is_box(entry->key) && wi_value_as_box(entry->key) == key)) {
            return entry;
        }

        /* empty (not a tombstone) slot? */
        if (wi_value_is_empty(entry->key) && wi_value_is_null(entry->value)) {
            return NULL;
        }

        index = (index + 1) & mask;
    }
}

WI_INLINE wi_value
_state_resolve_field(struct wi_state* state, struct wi_object* object, wi_value name) {
    struct wi_entry* entry = _state_find_name(&object->fields, name);

    if (WI_LIKELY(entry)) {
        return entry->value;
    }

    wi_state_error(state, "object has no field %s", wi_value_as_cstring(name));
}

WI_INLINE bool
_state_has_methods(wi_value value) {
    return wi_value_is_string(value) || wi_value_is_array(value) || wi_value_is_map(value);
}

WI_INLINE wi_value
_state_resolve_method(struct wi_state* state, wi_value receiver, wi_value name) {
    struct wi_table* methods = NULL;

    if (WI_LIKELY(wi_value_is_box(receiver))) {
        struct wi_box* box = wi_value_as_box(receiver);

        switch (box->kind) {
            case WI_BOX_OBJECT:
                return _state_resolve_field(state, (struct wi_object*)box, name);
            case WI_BOX_STRING:
                methods = &state->stm_string;
                break;
            case WI_BOX_ARRAY:
                methods = &state->stm_array;
                break;
            case WI_BOX_MAP:
                methods = &state->stm_map;
                break;
            default:
                break;
        }
    }

    if (WI_UNLIKELY(!methods)) {
        wi_state_error(state, "cannot use operator '->' on a value of type %s", wi_value_type(receiver));
    }

    struct wi_entry* entry = _state_find_name(methods, name);

    if (WI_UNLIKELY(!entry)) {
        wi_state_error(state, "%s has no method %s", wi_value_type(receiver), wi_value_as_cstring(name));
    }

    return entry->value;
}

WI_INLINE void
_state_set_field(struct wi_state* state, wi_value name, wi_value target, bool init) {
    if (WI_UNLIKELY(!wi_value_is_object(target))) {
        wi_state_error(state, "cannot use operator '.' on a value of type %s", wi_value_type(target));
    }

    struct wi_object* object     = wi_value_as_object(target);
    wi_value          value      = wi_state_top(state);
    bool              is_new_key = false;

    if (init) {
        is_new_key = wi_table_set(&object->fields, name, value);
    } else {
        struct wi_entry* entry = _state_find_name(&object->fields, name);

        if (WI_UNLIKELY(!entry)) {
            wi_state_error(state, "object has no field %s", wi_value_as_cstring(name));
        }

        entry->value = value;
    }

    if (WI_LIKELY(!object->box.is_old)) {
        return;
    }

    if (is_new_key) {
        WI_GC_WRITE_BARRIER(state->gc, object, name);
    }

    WI_GC_WRITE_BARRIER(state->gc, object, value);
}

static struct wi_closure*
_state_import(struct wi_state* state, wi_value path_value) {
    char* path = wi_value_as_cstring(path_value);
    char* src  = state->import_load(state, path);

    if (!src) {
        wi_state_error(state, "failed to load module %s", path);
    }

    /*
        we wrap src in a box first because anything below can jump out of here
        (oom, or the error after a failed compile)
    */
    struct wi_string* src_box = wi_make_malloc_string(state->gc, src);
    WI_GC_PUSH_ROOT(state->gc, src_box);

    struct wi_module* module = wi_new_module(state->gc, path);
    WI_GC_PUSH_ROOT(state->gc, module);

    struct wi_closure* closure = wi_state_compile(state, src_box->buf, module);
    wi_gc_pop_root(state->gc); /* module */
    wi_gc_pop_root(state->gc); /* src_box */

    if (!closure) {
        wi_state_error(state, "failed to compile module %s", path);
    }

    return closure;
}

/*
    here's where the MAGIC happens..
*/
static enum wi_run_result
_state_interpreter_loop(struct wi_state* state, int base_frame_count, bool drop_result) {
    struct wi_call_frame* frame = wi_state_frame(state);
    uint8_t               opcode;

    register wi_value* constants = frame->closure->prototype->constants.data;
    register uint8_t*  ip        = frame->ip;

#define _UPDATE_FRAME()                                    \
    frame     = wi_state_frame(state);                     \
    constants = frame->closure->prototype->constants.data; \
    ip        = frame->ip

#define _ERROR(...)                         \
    do {                                    \
        frame->ip = ip;                     \
        wi_state_error(state, __VA_ARGS__); \
    } while (false)

#if defined(__GNUC__) || defined(__clang__)
    static void* dispatch_table[] = {
    #define WI_OPCODE(name, _, __) __extension__ &&LABEL_##name,
    #include "wi_opcode.h"
    #undef WI_OPCODE
    };

    #define _INTERPRET _DISPATCH();
    #define _DISPATCH() __extension__({ goto* dispatch_table[(opcode = _READ_BYTE())]; })
    #define _OPCODE_LABEL(name) LABEL_##name
#else
    #define _INTERPRET \
    loop:              \
        switch (opcode = _READ_BYTE())
    #define _DISPATCH() goto loop
    #define _OPCODE_LABEL(name) case WI_OP_##name
#endif /* __GNUC__ || __clang__ || else */

#define _CHECK_INTERRUPT()                 \
    if (WI_UNLIKELY(state->interrupted)) { \
        state->interrupted = 0;            \
        frame->ip          = ip;           \
        wi_state_abort(state);             \
    }

#define _READ_BYTE() *ip++
#define _READ_SHORT() (ip += 2, (uint16_t)(ip[-2] << 8 | ip[-1]))
#define _READ_CONSTANT() constants[_READ_SHORT()]

#define _BINARY_EXPR(op, maker, expr)                                                            \
    do {                                                                                         \
        wi_value b = wi_state_pop(state);                                                        \
        wi_value a = wi_state_pop(state);                                                        \
                                                                                                 \
        if (WI_UNLIKELY(!wi_value_is_real(a) || !wi_value_is_real(b))) {                         \
            _ERROR("cannot use operator '" op "' on values of type %s and %s", wi_value_type(a), \
                   wi_value_type(b));                                                            \
        }                                                                                        \
                                                                                                 \
        wi_real a_real = wi_value_as_real(a);                                                    \
        wi_real b_real = wi_value_as_real(b);                                                    \
                                                                                                 \
        wi_state_push(state, maker(expr));                                                       \
    } while (false)
#define _BINARY_OP(op, maker) _BINARY_EXPR(#op, maker, a_real op b_real)
#define _BIT_OP(op)                                                                                              \
    do {                                                                                                         \
        wi_value b = wi_state_pop(state);                                                                        \
        wi_value a = wi_state_pop(state);                                                                        \
        frame->ip  = ip;                                                                                         \
                                                                                                                 \
        if (WI_UNLIKELY(!wi_value_is_real(a) || !wi_value_is_real(b))) {                                         \
            wi_state_error(state, "cannot use operator '" #op "' on values of type %s and %s", wi_value_type(a), \
                           wi_value_type(b));                                                                    \
        }                                                                                                        \
                                                                                                                 \
        int64_t a_int = wi_state_real_to_int(state, wi_value_as_real(a));                                        \
        int64_t b_int = wi_state_real_to_int(state, wi_value_as_real(b));                                        \
                                                                                                                 \
        wi_state_push(state, wi_make_real_value((wi_real)(a_int op b_int)));                                     \
    } while (false)

    _INTERPRET {
        _OPCODE_LABEL(PUSH) : {
            wi_state_push(state, _READ_CONSTANT());
            _DISPATCH();
        }
        _OPCODE_LABEL(PUSH_NULL) : {
            wi_state_push(state, wi_make_null_value());
            _DISPATCH();
        }
        _OPCODE_LABEL(PUSH_TRUE) : {
            wi_state_push(state, wi_make_true_value());
            _DISPATCH();
        }
        _OPCODE_LABEL(PUSH_FALSE) : {
            wi_state_push(state, wi_make_false_value());
            _DISPATCH();
        }
        _OPCODE_LABEL(POP) : {
            wi_state_drop(state);
            _DISPATCH();
        }
        _OPCODE_LABEL(DUP) : {
            wi_state_push(state, wi_state_top(state));
            _DISPATCH();
        }
        _OPCODE_LABEL(DEF_GLOBAL) : {
            uint16_t          index     = _READ_SHORT();
            struct wi_module* module    = frame->closure->module;
            wi_value          value     = wi_state_top(state);
            module->globals.data[index] = value;
            WI_GC_WRITE_BARRIER(state->gc, module, value);
            wi_state_drop(state);
            _DISPATCH();
        }
        _OPCODE_LABEL(SET_GLOBAL) : {
            uint16_t          index     = _READ_SHORT();
            struct wi_module* module    = frame->closure->module;
            wi_value          value     = wi_state_top(state);
            module->globals.data[index] = value;
            WI_GC_WRITE_BARRIER(state->gc, module, value);
            _DISPATCH();
        }
        _OPCODE_LABEL(GET_GLOBAL) : {
            uint16_t index = _READ_SHORT();
            wi_state_push(state, frame->closure->module->globals.data[index]);
            _DISPATCH();
        }
        _OPCODE_LABEL(STORE_LOCAL) : {
            frame->slots[_READ_BYTE()] = wi_state_top(state);
            _DISPATCH();
        }
        /* clang-format off */
        _OPCODE_LABEL(STORE_LOCAL_0) :
        _OPCODE_LABEL(STORE_LOCAL_1) :
        _OPCODE_LABEL(STORE_LOCAL_2) :
        _OPCODE_LABEL(STORE_LOCAL_3) :
        _OPCODE_LABEL(STORE_LOCAL_4) :
        _OPCODE_LABEL(STORE_LOCAL_5) :
        _OPCODE_LABEL(STORE_LOCAL_6) :
        _OPCODE_LABEL(STORE_LOCAL_7) :
        _OPCODE_LABEL(STORE_LOCAL_8) : {
            frame->slots[opcode - WI_OP_STORE_LOCAL_0] = wi_state_top(state);
            _DISPATCH();
        }
        /* clang-format on */
        _OPCODE_LABEL(LOAD_LOCAL) : {
            wi_state_push(state, frame->slots[_READ_BYTE()]);
            _DISPATCH();
        }
        /* clang-format off */
        _OPCODE_LABEL(LOAD_LOCAL_0) :
        _OPCODE_LABEL(LOAD_LOCAL_1) :
        _OPCODE_LABEL(LOAD_LOCAL_2) :
        _OPCODE_LABEL(LOAD_LOCAL_3) :
        _OPCODE_LABEL(LOAD_LOCAL_4) :
        _OPCODE_LABEL(LOAD_LOCAL_5) :
        _OPCODE_LABEL(LOAD_LOCAL_6) :
        _OPCODE_LABEL(LOAD_LOCAL_7) :
        _OPCODE_LABEL(LOAD_LOCAL_8) : {
            wi_state_push(state, frame->slots[opcode - WI_OP_LOAD_LOCAL_0]);
            _DISPATCH();
        }
        /* clang-format on */
        _OPCODE_LABEL(ADD) : {
            _BINARY_OP(+, _state_make_arith_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(SUBTRACT) : {
            _BINARY_OP(-, _state_make_arith_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(MULTIPLY) : {
            _BINARY_OP(*, _state_make_arith_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(DIVIDE) : {
            _BINARY_OP(/, _state_make_arith_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(INT_DIVIDE) : {
            _BINARY_EXPR("//", _state_make_arith_value, trunc(a_real / b_real));
            _DISPATCH();
        }
        _OPCODE_LABEL(NEGATE) : {
            wi_value a = wi_state_pop(state);

            if (WI_UNLIKELY(!wi_value_is_real(a))) {
                _ERROR("cannot use operator '-' on a value of type %s", wi_value_type(a));
            }

            wi_state_push(state, wi_make_real_value(-wi_value_as_real(a)));
            _DISPATCH();
        }
        _OPCODE_LABEL(POWER) : {
            _BINARY_EXPR("**", _state_make_arith_value, pow(a_real, b_real));
            _DISPATCH();
        }
        _OPCODE_LABEL(MODULO) : {
            _BINARY_EXPR("%%", _state_make_arith_value, fmod(a_real, b_real));
            _DISPATCH();
        }
        _OPCODE_LABEL(GREATER) : {
            _BINARY_OP(>, wi_make_bool_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(GREATER_EQUAL) : {
            _BINARY_OP(>=, wi_make_bool_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(LESS) : {
            _BINARY_OP(<, wi_make_bool_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(LESS_EQUAL) : {
            _BINARY_OP(<=, wi_make_bool_value);
            _DISPATCH();
        }
        _OPCODE_LABEL(EQUAL) : {
            wi_value b = wi_state_pop(state);
            wi_value a = wi_state_pop(state);
            wi_state_push(state, wi_make_bool_value(wi_values_equal(a, b)));
            _DISPATCH();
        }
        _OPCODE_LABEL(NOT_EQUAL) : {
            wi_value b = wi_state_pop(state);
            wi_value a = wi_state_pop(state);
            wi_state_push(state, wi_make_bool_value(!wi_values_equal(a, b)));
            _DISPATCH();
        }
        _OPCODE_LABEL(LOG_NOT) : {
            wi_value value = wi_state_pop(state);
            wi_state_push(state, wi_make_bool_value(wi_value_is_falsy(value)));
            _DISPATCH();
        }
        _OPCODE_LABEL(BIT_AND) : {
            _BIT_OP(&);
            _DISPATCH();
        }
        _OPCODE_LABEL(BIT_OR) : {
            _BIT_OP(|);
            _DISPATCH();
        }
        _OPCODE_LABEL(BIT_XOR) : {
            _BIT_OP(^);
            _DISPATCH();
        }
        _OPCODE_LABEL(BIT_NOT) : {
            wi_value a = wi_state_pop(state);

            if (WI_UNLIKELY(!wi_value_is_real(a))) {
                _ERROR("cannot use operator '~' on a value of type %s", wi_value_type(a));
            }

            frame->ip     = ip;
            int64_t a_int = wi_state_real_to_int(state, wi_value_as_real(a));

            wi_state_push(state, wi_make_real_value((wi_real)~a_int));
            _DISPATCH();
        }
        _OPCODE_LABEL(BIT_SHL) : {
            frame->ip = ip;
            _state_bit_shift(state, false);
            _DISPATCH();
        }
        _OPCODE_LABEL(BIT_SHR) : {
            frame->ip = ip;
            _state_bit_shift(state, true);
            _DISPATCH();
        }
        _OPCODE_LABEL(LEN) : {
            wi_value a = wi_state_pop(state);

            if (wi_value_is_string(a)) {
                wi_state_push(state, wi_make_real_value(wi_value_as_string(a)->len));
                _DISPATCH();
            }

            if (wi_value_is_array(a)) {
                wi_state_push(state, wi_make_real_value(wi_value_as_array(a)->items.count));
                _DISPATCH();
            }

            if (wi_value_is_map(a)) {
                struct wi_table* table = &wi_value_as_map(a)->items;
                wi_state_push(state, wi_make_real_value(table->live_count));
                _DISPATCH();
            }

            _ERROR("cannot use operator '#' on a value of type %s", wi_value_type(a));
        }
        _OPCODE_LABEL(CONCAT) : {
            _state_concat(state);
            _DISPATCH();
        }
        _OPCODE_LABEL(JUMP) : {
            uint16_t offset = _READ_SHORT();
            ip += offset;
            _DISPATCH();
        }
        _OPCODE_LABEL(JUMP_IF_FALSE) : {
            uint16_t offset = _READ_SHORT();
            wi_value cond   = wi_state_pop(state);

            if (wi_value_is_falsy(cond)) {
                ip += offset;
            }

            _DISPATCH();
        }
        _OPCODE_LABEL(AND) : {
            uint16_t offset = _READ_SHORT();
            wi_value cond   = wi_state_top(state);

            if (wi_value_is_falsy(cond)) {
                ip += offset;
            } else {
                wi_state_drop(state);
            }

            _DISPATCH();
        }
        _OPCODE_LABEL(OR) : {
            uint16_t offset = _READ_SHORT();
            wi_value cond   = wi_state_top(state);

            if (wi_value_is_falsy(cond)) {
                wi_state_drop(state);
            } else {
                ip += offset;
            }

            _DISPATCH();
        }
        _OPCODE_LABEL(LOOP) : {
            uint16_t offset = _READ_SHORT();
            ip -= offset;
            _CHECK_INTERRUPT();
            _DISPATCH();
        }
        /* clang-format off */
        /* both of these are unreachable and patched before execution or disassembly */
        _OPCODE_LABEL(BREAK) :
        _OPCODE_LABEL(CONTINUE) : {
            _ERROR("invalid opcode");
        }
        /* clang-format on */
        _OPCODE_LABEL(PUSH_ARRAY) : {
            uint16_t count = _READ_SHORT();
            _state_push_array(state, (int)count);
            _DISPATCH();
        }
        _OPCODE_LABEL(PUSH_MAP) : {
            uint16_t       count = _READ_SHORT();
            struct wi_map* map   = wi_new_map(state->gc);
            frame->ip            = ip;
            WI_GC_PUSH_ROOT(state->gc, map);
            wi_table_reserve(&map->items, count);

            wi_value* item_start = state->stack_top - count * 2;

            for (int i = 0; i < count; i++) {
                wi_value key   = item_start[i * 2];
                wi_value value = item_start[i * 2 + 1];
                wi_state_check_map_key(state, key);
                wi_table_set(&map->items, key, value);
            }

            state->stack_top = item_start;
            wi_state_push(state, WI_MAKE_BOX_VALUE(map));
            wi_gc_pop_root(state->gc);
            _DISPATCH();
        }
        _OPCODE_LABEL(SUBSCRIPT_SET) : {
            wi_value value  = wi_state_top(state);
            wi_value index  = wi_state_peek(state, 1);
            wi_value target = wi_state_peek(state, 2);
            frame->ip       = ip;

            _state_subscript_set(state, target, index, value);

            wi_state_drop(state);
            wi_state_drop(state);
            wi_state_drop(state);
            wi_state_push(state, value);

            _DISPATCH();
        }
        _OPCODE_LABEL(SUBSCRIPT_GET) : {
            wi_value index  = wi_state_pop(state);
            wi_value target = wi_state_pop(state);
            frame->ip       = ip;

            wi_value result = _state_subscript_get(state, target, index);
            wi_state_push(state, result);
            _DISPATCH();
        }
        _OPCODE_LABEL(PUSH_CLOSURE) : {
            struct wi_prototype* prototype = wi_value_as_prototype(_READ_CONSTANT());
            struct wi_closure*   closure   = wi_new_closure(state->gc, prototype, frame->closure->module);
            wi_state_push(state, WI_MAKE_BOX_VALUE(closure));

            for (int i = 0; i < closure->upvalue_count; i++) {
                uint8_t index    = _READ_BYTE();
                uint8_t is_local = _READ_BYTE();

                if (is_local) {
                    closure->upvalues[i] = _state_capture_upvalue(state, frame->slots + index);
                } else {
                    closure->upvalues[i] = frame->closure->upvalues[index];
                }

                WI_GC_WRITE_BARRIER(state->gc, closure, WI_MAKE_BOX_VALUE(closure->upvalues[i]));
            }

            _DISPATCH();
        }
        _OPCODE_LABEL(STORE_UPVALUE) : {
            struct wi_upvalue* upvalue = frame->closure->upvalues[_READ_BYTE()];
            wi_value           value   = wi_state_top(state);
            *upvalue->location         = value;
            WI_GC_WRITE_BARRIER(state->gc, upvalue, value);
            _DISPATCH();
        }
        _OPCODE_LABEL(LOAD_UPVALUE) : {
            wi_state_push(state, *frame->closure->upvalues[_READ_BYTE()]->location);
            _DISPATCH();
        }
        _OPCODE_LABEL(CLOSE_UPVALUE) : {
            _state_close_upvalues(state, state->stack_top - 1);
            wi_state_drop(state);
            _DISPATCH();
        }
        _OPCODE_LABEL(CALL) : {
            uint8_t  arg_count = _READ_BYTE();
            wi_value value     = wi_state_peek(state, arg_count);
            frame->ip          = ip;

            if (wi_value_is_foreign(value)) {
                wi_state_call_foreign(state, wi_value_as_foreign(value), arg_count);
                _UPDATE_FRAME();
                _CHECK_INTERRUPT();
                _DISPATCH();
            }

            if (WI_UNLIKELY(!wi_value_is_closure(value))) {
                _ERROR("cannot use operator '()' on a value of type %s", wi_value_type(value));
            }

            _state_call(state, wi_value_as_closure(value), arg_count);
            _UPDATE_FRAME();
            _CHECK_INTERRUPT();
            _DISPATCH();
        }
        _OPCODE_LABEL(TAIL_CALL) : {
            uint8_t  arg_count = _READ_BYTE();
            wi_value value     = wi_state_peek(state, arg_count);
            frame->ip          = ip;

            if (wi_value_is_foreign(value)) {
                wi_state_call_foreign(state, wi_value_as_foreign(value), arg_count);
                _UPDATE_FRAME();
                _CHECK_INTERRUPT();
                /*
                    we can't reuse the call frame because well... it does not exist to begin with
                    so we use WI_OP_RETURN, which, removes the frame!
                */
                goto _op_return;
            }

            if (WI_UNLIKELY(!wi_value_is_closure(value))) {
                _ERROR("cannot use operator '()' on a value of type %s", wi_value_type(value));
            }

            _state_tail_call(state, frame, wi_value_as_closure(value), arg_count);
            _UPDATE_FRAME();
            _CHECK_INTERRUPT();
            _DISPATCH();
        }
    _op_return:
        _OPCODE_LABEL(RETURN) : {
            wi_value result = wi_state_pop(state);
            state->frame_count--;
            _state_close_upvalues(state, frame->slots);

            state->stack_top = frame->slots;

            if (WI_UNLIKELY(frame->closure->prototype->is_main && !frame->closure->module->is_main)) {
                wi_state_push(state, WI_MAKE_BOX_VALUE(frame->closure->module));
            } else {
                wi_state_push(state, result);
            }

            if (state->frame_count == base_frame_count) {
                if (drop_result) {
                    wi_state_drop(state);
                }

                return WI_RUN_OK;
            }

            _UPDATE_FRAME();
            _DISPATCH();
        }
        _OPCODE_LABEL(PUSH_OBJECT) : {
            uint16_t          count  = _READ_SHORT();
            struct wi_object* object = wi_new_object(state->gc);
            wi_state_push(state, WI_MAKE_BOX_VALUE(object));
            wi_table_reserve(&object->fields, count);
            _DISPATCH();
        }
        _OPCODE_LABEL(INIT_FIELD) : {
            wi_value name   = _READ_CONSTANT();
            wi_value target = wi_state_peek(state, 1);
            frame->ip       = ip;
            _state_set_field(state, name, target, true);

            wi_state_drop(state);
            _DISPATCH();
        }
        _OPCODE_LABEL(SET_FIELD) : {
            wi_value name   = _READ_CONSTANT();
            wi_value target = wi_state_peek(state, 1);
            frame->ip       = ip;
            _state_set_field(state, name, target, false);

            wi_value value = wi_state_pop(state);
            wi_state_drop(state);
            wi_state_push(state, value);
            _DISPATCH();
        }
        _OPCODE_LABEL(GET_FIELD) : {
            wi_value name   = _READ_CONSTANT();
            wi_value target = wi_state_top(state);

            if (WI_UNLIKELY(!wi_value_is_object(target))) {
                _ERROR("cannot use operator '.' on a value of type %s%s", wi_value_type(target),
                       _state_has_methods(target) ? " (did you mean '->'?)" : "");
            }

            struct wi_object* object = wi_value_as_object(target);
            frame->ip                = ip;
            wi_value value           = _state_resolve_field(state, object, name);

            wi_state_drop(state);
            wi_state_push(state, value);
            _DISPATCH();
        }
        _OPCODE_LABEL(LOAD_METHOD) : {
            wi_value name     = _READ_CONSTANT();
            wi_value receiver = wi_state_top(state);
            frame->ip         = ip;
            wi_value method   = _state_resolve_method(state, receiver, name);

            state->stack_top[-1] = method;
            wi_state_push(state, receiver);
            _DISPATCH();
        }
        _OPCODE_LABEL(MERGE) : {
            wi_value source = wi_state_top(state);

            if (WI_UNLIKELY(!wi_value_is_object(source))) {
                _ERROR("cannot use operator '..' on a value of type %s", wi_value_type(source));
            }

            struct wi_object* target = wi_value_as_object(wi_state_peek(state, 1));
            struct wi_table*  fields = &wi_value_as_object(source)->fields;

            /* nothing in the target yet (the usual ..base; first line) gets fast copying */
            if (target->fields.count == 0) {
                wi_table_copy(fields, &target->fields);

                if (target->box.is_old && !target->box.is_remembered) {
                    wi_gc_remember(state->gc, &target->box);
                }
            } else {
                wi_table_reserve(&target->fields, fields->live_count);

                for (int i = 0; i < fields->capacity; i++) {
                    struct wi_entry* entry = &fields->entries[i];

                    if (!wi_value_is_empty(entry->key)) {
                        WI_GC_TABLE_SET(state->gc, target, &target->fields, entry->key, entry->value);
                    }
                }
            }

            wi_state_drop(state);
            _DISPATCH();
        }
        _OPCODE_LABEL(IMPORT) : {
            wi_value path_value = _READ_CONSTANT();
            wi_value loaded;

            if (wi_table_get(&state->imported, path_value, &loaded)) {
                wi_state_push(state, loaded);
                _DISPATCH();
            }

            frame->ip                  = ip;
            struct wi_closure* closure = _state_import(state, path_value);

            wi_state_push(state, WI_MAKE_BOX_VALUE(closure));
            wi_state_call(state, WI_MAKE_BOX_VALUE(closure), 0, false);
            wi_table_set(&state->imported, path_value, wi_state_top(state));

            _UPDATE_FRAME();
            _CHECK_INTERRUPT();
            _DISPATCH();
        }
        _OPCODE_LABEL(GET_MODULE_VAR) : {
            wi_value name   = _READ_CONSTANT();
            wi_value target = wi_state_top(state);

            if (WI_UNLIKELY(!wi_value_is_module(target))) {
                _ERROR("cannot use operator '::' on a value of type %s", wi_value_type(target));
            }

            struct wi_module* module = wi_value_as_module(target);

            if (WI_UNLIKELY(!wi_table_get(&module->exports, name, NULL))) {
                _ERROR("variable %s was not exported from module %s", wi_value_as_cstring(name),
                       module->path->buf);
            }

            wi_value vardata_value;

            if (WI_UNLIKELY(!wi_table_get(&module->vars, name, &vardata_value))) {
                _ERROR("variable %s is used but not defined", wi_value_as_cstring(name));
            }

            int index = wi_value_as_vardata_index(vardata_value);

            wi_state_drop(state);
            wi_state_push(state, module->globals.data[index]);

            _DISPATCH();
        }
    }

#undef _UPDATE_FRAME

#undef _ERROR

#undef _INTERPRET
#undef _DISPATCH
#undef _OPCODE_LABEL
#undef _CHECK_INTERRUPT

#undef _READ_BYTE
#undef _READ_SHORT
#undef _READ_CONSTANT

#undef _BINARY_EXPR
#undef _BINARY_OP
#undef _BIT_OP

    return WI_RUN_OK;
}

void
wi_state_call_foreign(struct wi_state* state, struct wi_foreign* foreign, uint8_t arg_count) {
    wi_state_check_arity(state, foreign->arity, arg_count, foreign->is_variadic, false);
    _state_reserve_stack(state, WI_FFI_STACK_MIN);
    ptrdiff_t ffi_stack_offset = state->ffi_stack ? state->ffi_stack - state->stack : -1;

    state->ffi_stack = state->stack_top - arg_count - 1;
    foreign->fn(state, arg_count);

    wi_value result  = wi_state_pop(state);
    state->stack_top = state->ffi_stack;
    wi_state_push(state, result);

    state->ffi_stack = ffi_stack_offset == -1 ? NULL : state->stack + ffi_stack_offset;
}

enum wi_run_result
wi_state_call(struct wi_state* state, wi_value callable, uint8_t arg_count, bool drop_result) {
    if (state->c_depth == WI_CSTACK_MAX) {
        _state_capture_overflow_ctx(state);
        wi_state_error(state, "C stack overflow (limit is %i)", WI_CSTACK_MAX);
    }

    if (wi_value_is_foreign(callable)) {
        state->c_depth++;
        wi_state_call_foreign(state, wi_value_as_foreign(callable), arg_count);
        state->c_depth--;

        if (drop_result) {
            wi_state_drop(state);
        }

        return WI_RUN_OK;
    }

    struct wi_closure* closure = wi_value_as_closure(callable);

    int base_frame_count = state->frame_count;
    _state_call(state, closure, arg_count);

    state->c_depth++;
    enum wi_run_result result = _state_interpreter_loop(state, base_frame_count, drop_result);
    state->c_depth--;

    return result;
}

struct wi_closure*
wi_state_compile(struct wi_state* state, const char* src, struct wi_module* module) {
    struct wi_prototype* prototype = wi_compile(state, src, module);

    if (!prototype) {
        return NULL;
    }

    WI_GC_PUSH_ROOT(state->gc, prototype);
    state->on_compile(state);

    struct wi_closure* closure = wi_new_closure(state->gc, prototype, module);
    wi_gc_pop_root(state->gc);

    return closure;
}

struct _run_args {
    const char*        path;
    const char*        src;
    enum wi_run_result result;
};

static void
_state_run(struct wi_state* state, void* data) {
    struct _run_args* args   = data;
    struct wi_module* module = state->main_module;
    module->path             = wi_make_string(state->gc, args->path);
    WI_GC_WRITE_BARRIER(state->gc, module, WI_MAKE_BOX_VALUE(module->path));
    struct wi_closure* closure = wi_state_compile(state, args->src, module);

    if (!closure) {
        args->result = WI_RUN_ERROR;
        return;
    }

    wi_state_ppush(state, WI_MAKE_BOX_VALUE(closure));
    args->result = wi_state_call(state, WI_MAKE_BOX_VALUE(closure), 0, true);
}

enum wi_run_result
wi_state_run(struct wi_state* state, const char* path, const char* src) {
    struct _run_args args = {path, src, WI_RUN_OK};

    state->was_eof_error = false;
    state->interrupted   = 0;

    enum wi_run_result result = wi_state_pcall(state, _state_run, &args);
    return result == WI_RUN_OK ? args.result : result;
}

/* xoshiro256** */
static uint64_t
_state_rotl(uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
}

uint64_t
wi_state_rand_next(struct wi_state* state) {
    uint64_t* s      = state->rand_state;
    uint64_t  result = _state_rotl(s[1] * 5, 7) * 9;
    uint64_t  t      = s[1] << 17;

    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = _state_rotl(s[3], 45);

    return result;
}

/* splitmix64 */
void
wi_state_seed_rand(struct wi_state* state, uint64_t seed) {
    for (int i = 0; i < 4; i++) {
        seed += 0x9e3779b97f4a7c15ull;
        state->rand_state[i] = wi_mix64(seed);
    }
}
