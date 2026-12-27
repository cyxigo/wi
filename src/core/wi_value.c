#include "wi_value.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "wi_box.h"
#include "wi_lexer.h"
#include "wi_state.h"
#include "wi_table.h"
#include "wi_util.h"

static void
_print_bytes(struct wi_state* state, char* buf, int count) {
    char* ptr = buf;
    char* end = buf + count;

    while (ptr < end) {
        char* nul = memchr(ptr, '\0', (size_t)(end - ptr));

        if (!nul) {
            /* if we don't have a random NUL byte we can just pass the buffer directly */
            state->out(state, ptr);
            return;
        }

        if (nul > ptr) {
            wi_printf(state, state->out, "%.*s", (int)(nul - ptr), ptr);
        }

        state->out(state, " ");
        ptr = nul + 1;
    }
}

void
wi_value_print(struct wi_state* state, wi_value value) {
    if (wi_value_is_string(value)) {
        struct wi_string* string = wi_value_as_string(value);
        _print_bytes(state, string->buf, string->count);
        return;
    }

    char* text = wi_value_to_string(value);

    if (!text) {
        return;
    }

    state->out(state, text);
    free(text);
}

/* folded like, into 32 bits, yk, get it? */
static uint32_t
_folded_hash(uint64_t bits) {
    bits = wi_mix64(bits);
    return (uint32_t)bits ^ (uint32_t)(bits >> 32);
}

static uint32_t
_real_hash(wi_real real) {
    uint64_t bits;
    memcpy(&bits, &real, sizeof(bits));

    /* -0.0 -> 0.0 */
    if (bits == 0x8000000000000000ull) {
        bits = 0;
    }

    return _folded_hash(bits);
}

uint32_t
wi_value_hash(wi_value value) {
    if (wi_value_is_real(value)) {
        return _real_hash(wi_value_as_real(value));
    }

    if (wi_value_is_box(value)) {
        struct wi_box* box = wi_value_as_box(value);

        if (WI_LIKELY(box->kind == WI_BOX_STRING)) {
            return ((struct wi_string*)box)->hash;
        }

        return _folded_hash((uint64_t)(uintptr_t)box);
    }

    if (WI_UNLIKELY(wi_value_is_null(value))) {
        return WI_NULL_HASH;
    }

    if (WI_UNLIKELY(wi_value_is_bool(value))) {
        return wi_value_as_bool(value) ? WI_TRUE_HASH : WI_FALSE_HASH;
    }

    return 0;
}

const char*
wi_value_type(wi_value value) {
    if (wi_value_is_real(value)) {
        return "real";
    }

    if (wi_value_is_null(value)) {
        return "null";
    }

    if (wi_value_is_bool(value)) {
        return "bool";
    }

    if (wi_value_is_string(value)) {
        return "string";
    }

    if (wi_value_is_array(value)) {
        return "array";
    }

    if (wi_value_is_map(value)) {
        return "map";
    }

    if (wi_value_is_prototype(value) || wi_value_is_closure(value)) {
        return "function";
    }

    if (wi_value_is_foreign(value)) {
        return "foreign";
    }

    if (wi_value_is_upvalue(value)) {
        return "upvalue";
    }

    if (wi_value_is_object(value)) {
        return "object";
    }

    if (wi_value_is_userdata(value)) {
        return wi_value_as_userdata(value)->name->buf;
    }

    if (wi_value_is_module(value)) {
        return "module";
    }

    return "unknown";
}

static char*
_function_to_string(struct wi_prototype* prototype) {
    if (prototype->is_main) {
        return wi_sprintf("<main function %p (%s)>", (void*)prototype, prototype->path->buf);
    }

    return wi_sprintf("<function %p>", (void*)prototype);
}

char*
wi_value_to_string(wi_value value) {
    if (wi_value_is_real(value)) {
        return wi_sprintf(WI_REAL_FORMAT, wi_value_as_real(value));
    }

    if (wi_value_is_null(value)) {
        return wi_strdup("null");
    }

    if (wi_value_is_bool(value)) {
        return wi_strdup(wi_value_as_bool(value) ? "true" : "false");
    }

    if (wi_value_is_string(value)) {
        return wi_strdup(wi_value_as_cstring(value));
    }

    if (wi_value_is_array(value)) {
        return wi_sprintf("<array %p>", (void*)wi_value_as_array(value));
    }

    if (wi_value_is_map(value)) {
        return wi_sprintf("<map %p>", (void*)wi_value_as_map(value));
    }

    if (wi_value_is_prototype(value)) {
        return _function_to_string(wi_value_as_prototype(value));
    }

    if (wi_value_is_foreign(value)) {
        return wi_sprintf("<foreign %p>", (void*)wi_value_as_foreign(value));
    }

    if (wi_value_is_closure(value)) {
        return _function_to_string(wi_value_as_closure(value)->prototype);
    }

    if (wi_value_is_upvalue(value)) {
        return wi_sprintf("<upvalue %p>", (void*)wi_value_as_upvalue(value));
    }

    if (wi_value_is_object(value)) {
        return wi_sprintf("<object %p>", (void*)wi_value_as_object(value));
    }

    if (wi_value_is_userdata(value)) {
        struct wi_userdata* userdata = wi_value_as_userdata(value);
        return wi_sprintf("<%s %p>", userdata->name->buf, (void*)userdata);
    }

    if (wi_value_is_module(value)) {
        struct wi_module* module = wi_value_as_module(value);
        return wi_sprintf("<module %p (%s)>", (void*)module, module->path->buf);
    }

    return wi_strdup("<unknown>");
}

/*
    convert a value into a char* buffer
    different from wi_value_to_string because this one borrows wi strings (owned = false)
    everything else still goes through wi_value_to_string (owned = true)
*/
char*
wi_value_to_buf(wi_value value, int* count, bool* owned) {
    if (wi_value_is_string(value)) {
        struct wi_string* string = wi_value_as_string(value);
        *count                   = string->count;
        *owned                   = false;
        return string->buf;
    }

    char* buf = wi_value_to_string(value);
    *count    = buf ? (int)strlen(buf) : 0;
    *owned    = buf != NULL;
    return buf;
}

wi_real
wi_string_to_real(const char* string, int count, char** end_ptr, bool* overflow) {
    if (overflow) {
        *overflow = false;
    }

    /*
        we need to check for the sign explicitly because otherwise
        -0b101 or -0x101 or -0o101 would fall to strtod, which does not support that
    */
    int         sign   = count > 0 && (string[0] == '-' || string[0] == '+');
    const char* digits = string + sign;

    if (count - sign > 2 && digits[0] == '0' && wi_is_alnum(digits[2])) {
        char c    = digits[1];
        int  base = c == 'x' || c == 'X' ? 16 : c == 'o' || c == 'O' ? 8 : c == 'b' || c == 'B' ? 2 : 0;

        if (base) {
            errno          = 0;
            uint64_t value = strtoull(digits + 2, end_ptr, base);

            if (overflow && errno == ERANGE) {
                *overflow = true;
            }

            /* apply the sign manually here, strtoull does not do that for us, sadly */
            return string[0] == '-' ? -(wi_real)value : (wi_real)value;
        }
    }

    return wi_canon_real(strtod(string, end_ptr));
}
