#ifndef WI_GC_H
#define WI_GC_H

#include <stdbool.h>
#include <stddef.h>

#include "../../include/wi_conf.h"
#include "wi_box.h"
#include "wi_compiler.h"
#include "wi_table.h"

struct wi_gc {
    wi_conf* conf;

    size_t min_heap;
    size_t heap_grow_factor;
    size_t young_max;

    struct wi_state*    state;
    struct wi_compiler* compiler;

    /*
        generational garbage collector!
        two generations, boxes start out young
        the first time one survives a collection (minor or major), it's promoted to old
        a minor collection walks young and the remembered old boxes (see below)
        a major collection walks both
    */
    struct wi_box* young;
    struct wi_box* old;
    size_t         bytes_since_gc;  /* how many bytes were allocated since the last collection */
    size_t         bytes_allocated; /* how many bytes are allocated right now, garbage included */
    size_t         next_major;      /* when to do major collection, checking both young and old */
    bool           minor;           /* is the collection currently in progress a minor one? */

    struct wi_box** gray_stack;
    int             gray_capacity;
    int             gray_count;

    /*
        what if the only thing keeping young box alive is a reference to it from old box?
        we absolutely can't afford to scan old boxes in minor collections
        so we have this: list of "remembered parents", old boxes that have references to young boxes
    */
    struct wi_box** remembered;
    int             remembered_capacity;
    int             remembered_count;

    struct wi_box** temp_roots;
    int             temp_root_capacity;
    int             temp_root_count;

    struct wi_table strings;
};

struct wi_gc*
wi_new_gc(wi_conf* conf);
void
wi_delete_gc(struct wi_gc* gc);

WI_NORETURN void
wi_state_oom(struct wi_state* state, const char* what);

struct wi_box**
wi_gc_grow_boxes(struct wi_gc* gc, struct wi_box** boxes, int* capacity, const char* oom_msg);

WI_INLINE void
wi_gc_push_root(struct wi_gc* gc, struct wi_box* root) {
    if (WI_UNLIKELY(gc->temp_root_count + 1 > gc->temp_root_capacity)) {
        gc->temp_roots = wi_gc_grow_boxes(gc, gc->temp_roots, &gc->temp_root_capacity,
                                          "failed to allocate the temp roots (wi_gc_push_root)");
    }

    gc->temp_roots[gc->temp_root_count++] = root;
}

#define WI_GC_PUSH_ROOT(gc, root) wi_gc_push_root(gc, (struct wi_box*)(root))

WI_INLINE void
wi_gc_pop_root(struct wi_gc* gc) {
    gc->temp_root_count--;
}

/* wi_conf_is_set isn't always inlined and this runs on every allocation */
#define WI_GC_FLAG(gc, flag) ((*(gc)->conf & ((wi_conf)1 << (flag))) != 0)

WI_INLINE bool
wi_log_gc(struct wi_gc* gc) {
    return WI_GC_FLAG(gc, WI_CONF_LOG_GC);
}

void*
wi_gc_realloc(struct wi_gc* gc, void* ptr, size_t old_size, size_t new_size);
void
wi_gc_remember(struct wi_gc* gc, struct wi_box* parent);

/*
    needs to be called after an existing box's field is set to a value that MIGHT be another box
    if the parent is old and the value is young, the parent gets remembered and the next minor collection traces it
    without that, the minor collection would skip the old parent and free the young value it points to
    not needed when a collection can't separate the two: a bulk copy (e.g. _array_copy) keeps its source
    and destination on the stack for the whole call, so a collection in the middle simply promotes them together
*/
WI_INLINE void
wi_gc_write_barrier(struct wi_gc* gc, struct wi_box* parent, wi_value value) {
    if (WI_LIKELY(!parent->is_old || parent->is_remembered || !wi_value_is_box(value) ||
                  wi_value_as_box(value)->is_old)) {
        return;
    }

    wi_gc_remember(gc, parent);
}

#define WI_GC_WRITE_BARRIER(gc, parent, value) wi_gc_write_barrier(gc, (struct wi_box*)(parent), value)

/* move inline items to their own buffer so they can grow, [array] *must* be rooted */
WI_INLINE void
wi_gc_array_detach(struct wi_gc* gc, struct wi_array* array) {
    int       capacity = wi_grow_capacity(array->items.capacity);
    wi_value* data     = (wi_value*)wi_gc_realloc(gc, NULL, 0, sizeof(wi_value) * (size_t)capacity);
    memcpy(data, array->items.data, sizeof(wi_value) * (size_t)array->items.count);
    array->items.data     = data;
    array->items.capacity = capacity;
}

WI_INLINE void
wi_gc_array_set(struct wi_gc* gc, struct wi_array* array, int index, wi_value value) {
    array->items.data[index] = value;
    wi_gc_write_barrier(gc, (struct wi_box*)array, value);
}

WI_INLINE void
wi_gc_array_add(struct wi_gc* gc, struct wi_array* array, wi_value value) {
    if (WI_UNLIKELY(array->items.count == array->items.capacity && wi_array_is_inline(array))) {
        wi_gc_array_detach(gc, array);
    }

    wi_value_buf_add(&array->items, value);
    wi_gc_write_barrier(gc, (struct wi_box*)array, value);
}

WI_INLINE void
wi_gc_table_set(struct wi_gc* gc, struct wi_box* parent, struct wi_table* table, wi_value key, wi_value value) {
    wi_gc_write_barrier(gc, parent, key);
    wi_gc_write_barrier(gc, parent, value);
    wi_table_set(table, key, value);
}

#define WI_GC_TABLE_SET(gc, parent, table, key, value) \
    wi_gc_table_set(gc, (struct wi_box*)(parent), table, key, value)

void
wi_gc_collect_minor(struct wi_gc* gc);
void
wi_gc_collect_major(struct wi_gc* gc);

#define WI_GC_ALLOC(gc, type, count) (type*)wi_gc_realloc(gc, NULL, 0, sizeof(type) * (size_t)(count))
#define WI_GC_FREE_BUF(gc, type, ptr, count) wi_gc_realloc(gc, ptr, sizeof(type) * (size_t)(count), 0)
#define WI_GC_FREE(gc, type, ptr) wi_gc_realloc(gc, ptr, sizeof(type), 0)

#endif
