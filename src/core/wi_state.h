#ifndef WI_STATE_H
#define WI_STATE_H

#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include "wi_util.h"

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <windows.h>
typedef HMODULE wi_lib_handle;
#else
    #include <dlfcn.h>
typedef void* wi_lib_handle;
#endif /* _WIN32 */

#include "../../include/wi_conf.h"
#include "wi_box.h"
#include "wi_gc.h"
#include "wi_table.h"
#include "wi_value.h"

WI_INLINE void
wi_lib_close(wi_lib_handle handle) {
#ifdef _WIN32
    FreeLibrary(handle);
#else
    dlclose(handle);
#endif
}

enum {
#define WI_OPCODE(name, _, __) WI_OP_##name,
#include "wi_opcode.h"
#undef WI_OPCODE
};

struct wi_lib_node {
    struct wi_lib_node* next;
    wi_lib_handle       handle;
    struct wi_module*   module;
};

struct wi_call_frame {
    struct wi_closure* closure;
    uint8_t*           ip;
    wi_value*          slots;
};

/*
    a recovery is a place the state jumps back to after something went wrong
    catch_all recoveries (wi_state_pcall) catch everything: runtime errors, OOM and abort
    the host's wi_run_result comes from here
    the other ones (wi_pcall, std::try) catch runtime errors only
    OOM and abort jump over them to the closest catch_all recovery
*/
struct wi_recovery {
    struct wi_recovery* next;
    jmp_buf             jmp;
    bool                catch_all; /* is this wi_state_pcall's recovery? */
    struct wi_compiler* compiler;  /* compile in progress when this was pushed */
    int                 frame_count;
    uint8_t             c_depth;
    wi_value*           stack_top;
    wi_value*           ffi_stack;
    int                 temp_root_count;
    int                 cleanup_count;
    struct wi_string*   error; /* runtime error this recovery caught, never set on catch_all ones */
};

typedef void (*wi_cleanup_fn)(void* data);

struct wi_cleanup {
    void*         data;
    wi_cleanup_fn fn;
};

struct wi_state {
    wi_conf*      conf;
    struct wi_gc* gc;

    bool was_eof_error;
    int  exit_code;

    wi_print_fn out;
    wi_print_fn error;

    wi_on_compile_fn    on_compile;
    wi_import_load_fn   import_load;
    wi_import_exists_fn import_exists;

    void* extra;

    int          script_argc;
    const char** script_argv;

    volatile sig_atomic_t interrupted;

    /*
        recoveries are implemented as a linked list because using a dynamic
        array with realloc on a structure with jmp_buf is undefined behavior™
    */
    struct wi_recovery*   recoveries;
    struct wi_call_frame* frames;
    int                   frame_capacity;
    int                   frame_count;
    uint8_t               c_depth;

    /*
        C resources (buffers, handles) owned by code that is in the middle of running
        (foreign functions, the compiler), if an error jumps over it,
        _state_jmp or _parser_jmp runs whatever it left here
    */
    struct wi_cleanup* cleanups;
    int                cleanup_capacity;
    int                cleanup_count;

    wi_value* stack;
    int       stack_capacity;
    wi_value* stack_end;
    wi_value* stack_top;
    wi_value* ffi_stack;

    struct wi_module*  main_module;
    struct wi_table    foreign;
    struct wi_table    imported;
    struct wi_upvalue* open_upvalues;

    /*
        these are a linked list because:
        1. we won't have THAT many opened handles that a linked list would be an overhead compared
           to a dynamic array with realloc
        2. i love linked lists
    */
    struct wi_lib_node* libs;

    /*
        stm - standard method library
        methods for builtin types
    */
    struct wi_table stm_string;
    struct wi_table stm_array;
    struct wi_table stm_map;

    struct wi_table refs;
    int             ref_next;

    /* wi uses xoshiro256** for random */
    uint64_t rand_state[4];
};

WI_INLINE void
wi_state_push(struct wi_state* state, wi_value value) {
    *state->stack_top++ = value;
}

WI_INLINE void
wi_state_drop(struct wi_state* state) {
    state->stack_top--;
}

WI_INLINE wi_value
wi_state_pop(struct wi_state* state) {
    return *--state->stack_top;
}

WI_INLINE wi_value
wi_state_peek(struct wi_state* state, int distance) {
    return state->stack_top[-distance - 1];
}

WI_INLINE wi_value
wi_state_top(struct wi_state* state) {
    return wi_state_peek(state, 0);
}

WI_INLINE struct wi_call_frame*
wi_state_frame(struct wi_state* state) {
    return &state->frames[state->frame_count - 1];
}

struct wi_state*
wi_new_state(wi_conf* conf);
void
wi_delete_state(struct wi_state* state);

void
wi_state_tune_gc(struct wi_state* state, size_t min_heap, size_t heap_grow_factor, size_t young_max);
size_t
wi_state_memory_used(struct wi_state* state);
void
wi_state_collect_garbage(struct wi_state* state);

bool
wi_state_was_eof_error(struct wi_state* state);
int
wi_state_exit_code(struct wi_state* state);

void
wi_state_set_callbacks(struct wi_state* state, wi_print_fn out_fn, wi_print_fn error_fn,
                       wi_on_compile_fn on_compile_fn, wi_import_load_fn import_load_fn,
                       wi_import_exists_fn import_exists_fn);

void
wi_state_set_args(struct wi_state* state, int argc, const char** argv);
void
wi_state_set_extra(struct wi_state* state, void* extra);
void*
wi_state_extra(struct wi_state* state);

struct wi_lib_node*
wi_state_add_lib(struct wi_state* state, wi_lib_handle handle);
void
wi_state_close_libs(struct wi_state* state);

struct wi_recovery*
wi_state_push_recovery(struct wi_state* state);
void
wi_state_pop_recovery(struct wi_state* state);

void
wi_state_grow_cleanups(struct wi_state* state, void* data, wi_cleanup_fn fn);

WI_INLINE void
wi_state_push_cleanup(struct wi_state* state, void* data, wi_cleanup_fn fn) {
    if (WI_UNLIKELY(state->cleanup_count + 1 > state->cleanup_capacity)) {
        wi_state_grow_cleanups(state, data, fn);
    }

    struct wi_cleanup* cleanup = &state->cleanups[state->cleanup_count++];
    cleanup->data              = data;
    cleanup->fn                = fn;
}

/* runs the last cleanup and removes it */
WI_INLINE void
wi_state_pop_cleanup(struct wi_state* state) {
    struct wi_cleanup* cleanup = &state->cleanups[--state->cleanup_count];
    cleanup->fn(cleanup->data);
}

/* removes the last cleanup without running it, for when something else took ownership */
WI_INLINE void
wi_state_drop_cleanup(struct wi_state* state) {
    state->cleanup_count--;
}

WI_NORETURN void
wi_state_fatal_jmp(struct wi_state* state, enum wi_run_result result);
WI_NORETURN void
wi_state_error(struct wi_state* state, const char* format, ...);

/*
    check if a real can even be an integer
    e.g. if we need a valid index or a valid integer in a bitwise operation, etc.
*/
WI_INLINE int64_t
wi_state_real_to_int(struct wi_state* state, wi_real real) {
    if (real != trunc(real) || real < -9223372036854775808.0 || real >= 9223372036854775808.0) {
        wi_state_error(state, "real " WI_REAL_FORMAT " has no integer representation", real);
    }

    return (int64_t)real;
}

WI_NORETURN void
wi_state_oom(struct wi_state* state, const char* what);
void
wi_state_report_oom(struct wi_state* state, const char* what);

WI_NORETURN void
wi_state_abort(struct wi_state* state);
void
wi_state_interrupt(struct wi_state* state);

void
wi_state_reserve_stack(struct wi_state* state, int count);
/* ppush means protected push, calls _state_reserve_stack */
void
wi_state_ppush(struct wi_state* state, wi_value value);

/* push AND validate a C allocated string (uses wi_make_malloc_string) */
WI_INLINE void
wi_state_ppush_utf8(struct wi_state* state, char* buf, const char* what) {
    /* boxed first so the error below doesn't leak buf, gc will free it */
    struct wi_string* box = wi_make_malloc_string(state->gc, buf);

    if (!wi_utf8_validate(box->buf, box->count)) {
        wi_state_error(state, "invalid utf-8 sequence in %s", what);
    }

    wi_state_ppush(state, WI_MAKE_BOX_VALUE(box));
}

WI_NORETURN void
wi_state_arity_error(struct wi_state* state, uint8_t arity, uint8_t arg_count, bool is_variadic, bool takes_self);

WI_INLINE void
wi_state_check_arity(struct wi_state* state, uint8_t arity, uint8_t arg_count, bool is_variadic, bool takes_self) {
    if (WI_UNLIKELY(is_variadic)) {
        if (WI_UNLIKELY(arg_count < arity)) {
            wi_state_arity_error(state, arity, arg_count, true, takes_self);
        }
    } else if (WI_UNLIKELY(arg_count != arity)) {
        wi_state_arity_error(state, arity, arg_count, false, takes_self);
    }
}

WI_INLINE void
wi_state_check_arity_either(struct wi_state* state, uint8_t a, uint8_t b, uint8_t arg_count) {
    if (WI_UNLIKELY(arg_count != a && arg_count != b)) {
        wi_state_error(state, "expected %hhu or %hhu arguments but got %hhu", a, b, arg_count);
    }
}

WI_INLINE void
wi_state_check_mod_count(struct wi_state* state, const char* type, int actual, int expected) {
    if (WI_UNLIKELY(actual != expected)) {
        wi_state_error(state, "%s modified during iteration", type);
    }
}

WI_INLINE void
wi_state_check_map_key(struct wi_state* state, wi_value key) {
    if (WI_UNLIKELY(wi_value_is_nan(key))) {
        wi_state_error(state, "cannot use NaN as a map key");
    }
}

void
wi_state_call_foreign(struct wi_state* state, struct wi_foreign* foreign, uint8_t arg_count);
enum wi_run_result
wi_state_call(struct wi_state* state, wi_value callable, uint8_t arg_count, bool drop_result);

struct wi_closure*
wi_state_compile(struct wi_state* state, const char* src, struct wi_module* module);
enum wi_run_result
wi_state_run(struct wi_state* state, const char* path, const char* src);

uint64_t
wi_state_rand_next(struct wi_state* state);
void
wi_state_seed_rand(struct wi_state* state, uint64_t seed);

#endif
