#include "wi_parser.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>

#include "wi_buf.h"
#include "wi_gc.h"
#include "wi_lexer.h"
#include "wi_state.h"
#include "wi_util.h"

struct wi_parser*
wi_new_parser(struct wi_lexer* lexer, struct wi_gc* gc) {
    struct wi_parser* parser = (struct wi_parser*)malloc(sizeof(struct wi_parser));

    if (!parser) {
        return NULL;
    }

    parser->lexer = lexer;
    parser->gc    = gc;

    parser->prev = WI_BLANK_TOKEN;
    parser->curr = WI_BLANK_TOKEN;
    parser->next = wi_lexer_next(parser->lexer); /* first token, wi_compile advances onto it */
    parser->last = WI_BLANK_TOKEN;

    parser->c_depth       = 0;
    parser->cleanup_count = gc->state->cleanup_count;

    return parser;
}

void
wi_delete_parser(struct wi_parser* parser) {
    free(parser);
}

static int
_digit_count(int n) {
    if (n <= 0) {
        return 1;
    }

    int count = 0;

    while (n > 0) {
        count++;
        n /= 10;
    }

    return count;
}

static void
_parser_print_token_line(struct wi_parser* parser, wi_print_fn fn, struct wi_token token) {
    if (token.kind == WI_TOKEN_BLANK) {
        return;
    }

    struct wi_state* state      = parser->gc->state;
    const char*      src        = parser->lexer->src;
    const char*      line_start = src;
    int              line       = 1;
    const char*      ptr        = src;

    while (*ptr && line < token.line) {
        if (*ptr == '\n') {
            line++;
            line_start = ptr + 1;
        }

        ptr++;
    }

    const char* line_end = line_start;

    while (*line_end && *line_end != '\n') {
        line_end++;
    }

    /* with CRLF line endings the \r belongs to the line ending, not to the line */
    if (line_end > line_start && line_end[-1] == '\r') {
        line_end--;
    }

    int line_width = _digit_count(token.line);

    wi_printf(state, fn, " %*s | \n", line_width, "");
    wi_printf(state, fn, " %*i | %.*s\n", line_width, token.line, (int)(line_end - line_start), line_start);
    wi_printf(state, fn, " %*s | ", line_width, "");

    const char* pad = line_start;

    for (int i = 1; i < token.col; i++) {
        /* tabs stay tabs */
        fn(state, pad < line_end && *pad == '\t' ? "\t" : " ");

        if (pad < line_end) {
            pad += wi_utf8_cp_len(*pad);
        }
    }

    /*
        a token can span multiple lines (raw strings!) and only the first line got printed above
        so point to that first line and not somewhere else
    */
    int count = 0;

    while (count < token.count && token.start[count] != '\n') {
        count++;
    }

    /* don't count the \r before the \n as a caret */
    if (count > 0 && count < token.count && token.start[count - 1] == '\r') {
        count--;
    }

    int caret_count = wi_utf8_len(token.start, count);

    for (int i = 0; i < caret_count; i++) {
        fn(state, "^");
    }

    fn(state, "\n");
}

static void
_parser_error_va(struct wi_parser* parser, struct wi_token token, const char* format, va_list args) {
    struct wi_state* state = parser->gc->state;

    /*
        state->frame_count == 0 so if we import something that has e.g. a missing semicolon
        we won't consider it as "error at eof"
    */
    if (token.kind == WI_TOKEN_EOF && state->frame_count == 0) {
        state->was_eof_error = true;

        if (wi_conf_is_set(state->conf, WI_CONF_REPL)) {
            return; /* skip printing */
        }
    }

    state->error(state, "compile error: ");

    if (token.kind == WI_TOKEN_ERROR) {
        wi_printf(state, state->error, "%s\n", token.start);
    } else {
        wi_vprintf(state, state->error, format, args);
        state->error(state, "\n");
    }

    _parser_print_token_line(parser, state->error, token.kind == WI_TOKEN_EOF ? parser->last : token);
    wi_printf(state, state->error, "   --> %s:%i:%i\n", parser->lexer->path, token.line, token.col);
}

static WI_NORETURN void
_parser_jmp(struct wi_parser* parser, enum wi_run_result result) {
    struct wi_state* state = parser->gc->state;

    while (state->cleanup_count > parser->cleanup_count) {
        wi_state_pop_cleanup(state);
    }

    longjmp(parser->error_jmp, (int)result);
}

WI_NORETURN void
wi_parser_error_at(struct wi_parser* parser, struct wi_token token, const char* format, ...) {
    va_list args;
    va_start(args, format);
    _parser_error_va(parser, token, format, args);
    va_end(args);
    _parser_jmp(parser, WI_RUN_ERROR);
}

WI_NORETURN void
wi_parser_error_at_prev(struct wi_parser* parser, const char* format, ...) {
    va_list args;
    va_start(args, format);
    _parser_error_va(parser, parser->prev, format, args);
    va_end(args);
    _parser_jmp(parser, WI_RUN_ERROR);
}

WI_NORETURN void
wi_parser_error_at_curr(struct wi_parser* parser, const char* format, ...) {
    va_list args;
    va_start(args, format);
    _parser_error_va(parser, parser->curr, format, args);
    va_end(args);
    _parser_jmp(parser, WI_RUN_ERROR);
}

WI_NORETURN void
wi_parser_error_limit(struct wi_parser* parser, const char* what, int limit) {
    wi_parser_error_at_curr(parser, "too many %s (limit is %i)", what, limit);
}

WI_NORETURN void
wi_parser_oom(struct wi_parser* parser, const char* what) {
    wi_state_report_oom(parser->gc->state, what);
    _parser_jmp(parser, WI_RUN_OOM);
}

void
wi_parser_warning_at(struct wi_parser* parser, struct wi_token token, const char* format, ...) {
    struct wi_state* state = parser->gc->state;

    if (wi_conf_is_set(state->conf, WI_CONF_NO_WARNINGS)) {
        return;
    }

    state->error(state, "compile warning: ");

    va_list args;
    va_start(args, format);
    wi_vprintf(state, state->error, format, args);
    va_end(args);

    state->error(state, "\n");
    _parser_print_token_line(parser, state->error, token);
    wi_printf(state, state->error, "   --> %s:%i:%i\n", parser->lexer->path, token.line, token.col);
}

void
wi_parser_advance(struct wi_parser* parser) {
    if (parser->curr.kind != WI_TOKEN_EOF && parser->curr.kind != WI_TOKEN_ERROR) {
        parser->last = parser->curr;
    }

    parser->prev = parser->curr;
    parser->curr = parser->next;
    parser->next = wi_lexer_next(parser->lexer);

    if (parser->curr.kind != WI_TOKEN_ERROR) {
        return;
    }

    wi_parser_error_at(parser, parser->curr, "%s", parser->curr.start);
}

bool
wi_parser_check(struct wi_parser* parser, enum wi_token_kind kind) {
    return parser->curr.kind == kind;
}

bool
wi_parser_match(struct wi_parser* parser, enum wi_token_kind kind) {
    if (!wi_parser_check(parser, kind)) {
        return false;
    }

    wi_parser_advance(parser);
    return true;
}

struct wi_token
wi_parser_expect(struct wi_parser* parser, enum wi_token_kind kind) {
    if (wi_parser_match(parser, kind)) {
        return parser->prev;
    }

    if (wi_parser_is_at_end(parser)) {
        wi_parser_error_at_curr(parser, "expected %s", wi_token_kind_to_string(kind));
        return WI_BLANK_TOKEN;
    }

    /*
        some heavy machinery here so i will explain!
        we blame everything on the previous token, we take it and point just past its end
        for a normal sane-single-line token that's simply its column + its count
        BUT for the raw strings, which can span multiple lines, the situation is quite different
        "just past its end" might land somewhere completely unrelated!
        so we walk previous token's text, count the newlines, remember where the last line starts
        and if we found one, measure the column from there instead of from prev->start
    */
    struct wi_token* prev      = &parser->prev;
    const char*      last_line = prev->start;

    for (int i = 0; i < prev->count; i++) {
        if (prev->start[i] == '\n') {
            prev->line++;
            last_line = prev->start + i + 1;
        }
    }

    /* string lexemes don't include their closing quote, so step over it too */
    int quote = prev->kind == WI_TOKEN_STRING || prev->kind == WI_TOKEN_RAW_STRING;
    /* magic calculations that i really am uncertain about but they somehow work */
    prev->col =
        (last_line == prev->start ? prev->col + wi_utf8_len(prev->start, prev->count)
                                  : wi_utf8_len(last_line, (int)(prev->start + prev->count - last_line)) + 1) +
        quote;
    prev->count = 1;
    wi_parser_error_at_prev(parser, "expected %s", wi_token_kind_to_string(kind));

    return WI_BLANK_TOKEN;
}
