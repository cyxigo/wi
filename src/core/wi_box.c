#include "wi_box.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wi_buf.h"
#include "wi_code.h"
#include "wi_gc.h"
#include "wi_state.h"
#include "wi_table.h"
#include "wi_util.h"
#include "wi_value.h"

const char*
wi_box_kind_to_string(enum wi_box_kind kind) {
    switch (kind) {
        case WI_BOX_STRING:
            return "string";
        case WI_BOX_ARRAY:
            return "array";
        case WI_BOX_MAP:
            return "map";
        case WI_BOX_PROTOTYPE:
            return "prototype";
        case WI_BOX_FOREIGN:
            return "foreign";
        case WI_BOX_CLOSURE:
            return "closure";
        case WI_BOX_UPVALUE:
            return "upvalue";
        case WI_BOX_OBJECT:
            return "object";
        case WI_BOX_USERDATA:
            return "userdata";
        case WI_BOX_MODULE:
            return "module";
    }

    return "unknown";
}

struct wi_box*
wi_new_box(struct wi_gc* gc, size_t size, enum wi_box_kind kind) {
    struct wi_box* box = (struct wi_box*)wi_gc_realloc(gc, NULL, 0, size);

    box->kind          = kind;
    box->next          = gc->young;
    box->is_marked     = false;
    box->is_old        = false;
    box->is_remembered = false;
    gc->young          = box;

    if (WI_UNLIKELY(wi_log_gc(gc))) {
        wi_printf(gc->state, gc->state->out, "allocate %s box at %p (%zu bytes)\n", wi_box_kind_to_string(kind),
                  (void*)box, size, kind);
    }

    return box;
}

struct wi_string*
wi_new_string(struct wi_gc* gc, char* buf, int count, uint32_t hash) {
    /* the box can run out of memory before it owns buf */
    wi_state_push_cleanup(gc->state, buf, free);
    struct wi_string* string = WI_NEW_BOX(gc, struct wi_string, WI_BOX_STRING);
    wi_state_drop_cleanup(gc->state);

    string->buf   = buf;
    string->count = count;
    string->len   = wi_utf8_len(buf, count);
    string->hash  = hash;

    WI_GC_PUSH_ROOT(gc, string);
    wi_table_set(&gc->strings, WI_MAKE_BOX_VALUE(string), wi_make_null_value());
    wi_gc_pop_root(gc);

    return string;
}

struct wi_string*
wi_copy_cstring(struct wi_gc* gc, const char* buf, int count) {
    if (count == 0) { /* is buf NULL? ohno, undefined behavior™!!! */
        buf = "";
    }

    uint32_t          hash     = wi_string_hash(buf, count);
    struct wi_string* interned = wi_table_find_string(&gc->strings, buf, count, hash);

    if (interned) {
        return interned;
    }

    char* heap_buf = WI_GC_ALLOC(gc, char, count + 1);
    memcpy(heap_buf, buf, (size_t)count);
    heap_buf[count] = '\0';

    return wi_new_string(gc, heap_buf, count, hash);
}

struct wi_string*
wi_take_cstring(struct wi_gc* gc, char* buf, int count) {
    uint32_t          hash     = wi_string_hash(buf, count);
    struct wi_string* interned = wi_table_find_string(&gc->strings, buf, count, hash);

    if (interned) {
        WI_GC_FREE_BUF(gc, char, buf, count + 1);
        return interned;
    }

    return wi_new_string(gc, buf, count, hash);
}

struct wi_string*
wi_take_malloc_string(struct wi_gc* gc, char* buf, int count) {
    size_t add = (size_t)count + 1;
    gc->bytes_allocated += add;
    gc->bytes_since_gc += add;
    return wi_take_cstring(gc, buf, count);
}

struct wi_array*
wi_new_array(struct wi_gc* gc) {
    struct wi_array* array = WI_NEW_BOX(gc, struct wi_array, WI_BOX_ARRAY);
    wi_value_buf_init(&array->items, gc);
    array->inline_capacity = 0;
    return array;
}

struct wi_array*
wi_new_inline_array(struct wi_gc* gc, int count) {
    size_t           size  = sizeof(struct wi_array) + sizeof(wi_value) * (size_t)count;
    struct wi_array* array = (struct wi_array*)wi_new_box(gc, size, WI_BOX_ARRAY);

    wi_value_buf_init(&array->items, gc);
    array->inline_capacity = count;
    array->items.data      = array->inline_items;
    array->items.capacity  = count;
    array->items.count     = count;

    return array;
}

struct wi_map*
wi_new_map(struct wi_gc* gc) {
    struct wi_map* map = WI_NEW_BOX(gc, struct wi_map, WI_BOX_MAP);
    wi_table_init(&map->items, gc);
    return map;
}

struct wi_prototype*
wi_new_prototype(struct wi_gc* gc, struct wi_string* path) {
    struct wi_prototype* prototype = WI_NEW_BOX(gc, struct wi_prototype, WI_BOX_PROTOTYPE);

    prototype->path = path;
    prototype->name = NULL;
    wi_code_init(&prototype->code, gc);
    wi_value_buf_init(&prototype->constants, gc);
    prototype->is_main        = false;
    prototype->is_variadic    = false;
    prototype->takes_self     = false;
    prototype->arity          = 0;
    prototype->upvalue_count  = 0;
    prototype->max_slot_count = 0;

    return prototype;
}

int
wi_prototype_instr_size(struct wi_prototype* prototype, int offset) {
    static const int opcode_sizes[] = {
#define WI_OPCODE(name, size, __) size,
#include "wi_opcode.h"
#undef WI_OPCODE
    };

    uint8_t* bytes  = prototype->code.bytes.data;
    uint8_t  opcode = bytes[offset];
    int      size   = opcode_sizes[opcode];

    if (size != -1) {
        return size;
    }

    /* WI_OP_PUSH_CLOSURE */
    uint16_t             constant          = wi_code_short(&prototype->code, offset + 1);
    struct wi_prototype* closure_prototype = wi_value_as_prototype(prototype->constants.data[constant]);
    return 3 + closure_prototype->upvalue_count * 2;
}

struct wi_foreign*
wi_new_foreign(struct wi_gc* gc, wi_foreign_fn fn, uint8_t arity, bool is_variadic) {
    struct wi_foreign* foreign = WI_NEW_BOX(gc, struct wi_foreign, WI_BOX_FOREIGN);

    foreign->fn          = fn;
    foreign->arity       = arity;
    foreign->is_variadic = is_variadic;

    return foreign;
}

struct wi_closure*
wi_new_closure(struct wi_gc* gc, struct wi_prototype* prototype, struct wi_module* module) {
    struct wi_upvalue** upvalues = WI_GC_ALLOC(gc, struct wi_upvalue*, prototype->upvalue_count);

    for (uint8_t i = 0; i < prototype->upvalue_count; i++) {
        upvalues[i] = NULL;
    }

    /* the box can run out of memory before it owns upvalues */
    wi_state_push_cleanup(gc->state, upvalues, free);
    struct wi_closure* closure = WI_NEW_BOX(gc, struct wi_closure, WI_BOX_CLOSURE);
    wi_state_drop_cleanup(gc->state);

    closure->prototype     = prototype;
    closure->upvalues      = upvalues;
    closure->upvalue_count = prototype->upvalue_count;
    closure->module        = module;

    return closure;
}

struct wi_upvalue*
wi_new_upvalue(struct wi_gc* gc, wi_value* slot) {
    struct wi_upvalue* upvalue = WI_NEW_BOX(gc, struct wi_upvalue, WI_BOX_UPVALUE);

    upvalue->next     = NULL;
    upvalue->location = slot;
    upvalue->closed   = wi_make_null_value();

    return upvalue;
}

struct wi_object*
wi_new_object(struct wi_gc* gc) {
    struct wi_object* object = WI_NEW_BOX(gc, struct wi_object, WI_BOX_OBJECT);
    wi_table_init(&object->fields, gc);
    return object;
}

struct wi_userdata*
wi_new_userdata(struct wi_gc* gc, struct wi_string* name, void* data, wi_userdata_finalizer_fn finalizer) {
    struct wi_userdata* userdata = WI_NEW_BOX(gc, struct wi_userdata, WI_BOX_USERDATA);

    userdata->name      = name;
    userdata->data      = data;
    userdata->finalizer = finalizer;

    return userdata;
}

struct wi_module*
wi_new_module(struct wi_gc* gc, const char* path) {
    struct wi_string* path_box = wi_make_string(gc, path);
    WI_GC_PUSH_ROOT(gc, path_box);

    struct wi_module* module = WI_NEW_BOX(gc, struct wi_module, WI_BOX_MODULE);
    wi_gc_pop_root(gc);

    module->path    = path_box;
    module->is_main = false;
    wi_table_init(&module->vars, gc);
    wi_table_init(&module->exports, gc);
    wi_value_buf_init(&module->globals, gc);

    return module;
}
