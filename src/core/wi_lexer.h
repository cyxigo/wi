#ifndef WI_LEXER_H
#define WI_LEXER_H

#include <stdbool.h>
#include <string.h>

#include "../../include/wi_conf.h"
#include "wi_util.h"

WI_INLINE bool
wi_is_space(char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

WI_INLINE bool
wi_is_digit(char c) {
    return c >= '0' && c <= '9';
}

WI_INLINE bool
wi_is_bin_digit(char c) {
    return c == '0' || c == '1';
}

WI_INLINE bool
wi_is_oct_digit(char c) {
    return c >= '0' && c <= '7';
}

WI_INLINE bool
wi_is_hex_digit(char c) {
    return wi_is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

WI_INLINE bool
wi_is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

WI_INLINE bool
wi_is_alnum(char c) {
    return wi_is_digit(c) || wi_is_alpha(c);
}

WI_INLINE bool
wi_is_name_start(char c) {
    return wi_is_alpha(c) || c == '_';
}

WI_INLINE bool
wi_is_name_char(char c) {
    return wi_is_name_start(c) || wi_is_digit(c);
}

enum wi_token_kind {
    WI_TOKEN_BLANK,
    WI_TOKEN_NAME,

    WI_TOKEN_REAL,
    WI_TOKEN_STRING,
    WI_TOKEN_RAW_STRING,
    /*
        there is not a SINGLE sane, completely normal and adequate way to implement string interpolation.
        how Wi does it?
        "x is ${x} and y is ${y}!" gets lexed into:
        WI_TOKEN_INTERP "x is "
        WI_TOKEN_NAME x
        WI_TOKEN_INTERP " and y is "
        WI_TOKEN_NAME y
        WI_TOKEN_STRING "!"
        so WI_TOKEN_STRING means both:
        - a good old string
        - the last section of an interpolated string
    */
    WI_TOKEN_INTERP,

    WI_TOKEN_OPEN_PAREN,
    WI_TOKEN_CLOSE_PAREN,
    WI_TOKEN_OPEN_BRACKET,
    WI_TOKEN_CLOSE_BRACKET,
    WI_TOKEN_OPEN_BRACE,
    WI_TOKEN_CLOSE_BRACE,

    WI_TOKEN_SEMICOLON,
    WI_TOKEN_COMMA,
    WI_TOKEN_DOT,
    WI_TOKEN_DOT_DOT,
    WI_TOKEN_DOT_DOT_DOT,
    WI_TOKEN_HASH,
    WI_TOKEN_AT,
    WI_TOKEN_ARROW,     /* -> */
    WI_TOKEN_FAT_ARROW, /* => */
    WI_TOKEN_PERCENT,

    WI_TOKEN_PLUS,
    WI_TOKEN_MINUS,
    WI_TOKEN_STAR,
    WI_TOKEN_STAR_STAR,
    WI_TOKEN_SLASH,
    WI_TOKEN_SLASH_SLASH,

    WI_TOKEN_AMPER,
    WI_TOKEN_AMPER_AMPER,
    WI_TOKEN_PIPE,
    WI_TOKEN_PIPE_PIPE,
    WI_TOKEN_CARET,
    WI_TOKEN_TILDE,
    WI_TOKEN_EQUAL,
    WI_TOKEN_EQUAL_EQUAL,
    WI_TOKEN_BANG,
    WI_TOKEN_BANG_EQUAL,
    WI_TOKEN_COLON,
    WI_TOKEN_COLON_COLON,
    WI_TOKEN_COLON_EQUAL,
    WI_TOKEN_GREATER,
    WI_TOKEN_GREATER_GREATER,
    WI_TOKEN_GREATER_EQUAL,
    WI_TOKEN_LESS,
    WI_TOKEN_LESS_LESS,
    WI_TOKEN_LESS_EQUAL,

    WI_TOKEN_OBJ_OPEN,  /* <| */
    WI_TOKEN_OBJ_CLOSE, /* |> */

    WI_TOKEN_IF,
    WI_TOKEN_ELSE,
    WI_TOKEN_NULL,
    WI_TOKEN_TRUE,
    WI_TOKEN_FALSE,
    WI_TOKEN_WHILE,
    WI_TOKEN_FOR,
    WI_TOKEN_BREAK,
    WI_TOKEN_CONTINUE,
    WI_TOKEN_SWITCH,
    WI_TOKEN_CASE,
    WI_TOKEN_DEFAULT,
    WI_TOKEN_RETURN,
    WI_TOKEN_EXPORT,
    WI_TOKEN_IMPORT,

    WI_TOKEN_EOF,
    WI_TOKEN_ERROR,
};

struct wi_token {
    enum wi_token_kind kind;
    const char*        start;
    int                count;
    int                line;
    int                col;
};

extern const struct wi_token WI_BLANK_TOKEN;

WI_INLINE bool
wi_token_lexemes_equal(struct wi_token a, struct wi_token b) {
    return a.count == b.count && memcmp(a.start, b.start, (size_t)a.count) == 0;
}

WI_INLINE struct wi_token
wi_token_make_error(const char* msg, int line, int col) {
    struct wi_token token = {
        WI_TOKEN_ERROR, msg, 1, line, col,
    };
    return token;
}

const char*
wi_token_kind_to_string(enum wi_token_kind kind);

struct wi_lexer {
    const char* path;
    const char* src;
    const char* start;
    const char* curr;
    int         line;
    int         start_col;
    int         curr_col;

    /*
        this array tracks how many } are left to end the { in string interpolation, but why?
        because interpolation can include something like { "x": 10 } - suddenly, a map!
        and so we can check "does this } end string interpolation OR something else?"
    */
    int interp_braces[WI_INTERP_MAX];
    int interp_depth;
};

void
wi_lexer_init(struct wi_lexer* lexer, const char* path, const char* src);
struct wi_token
wi_lexer_next(struct wi_lexer* lexer);

#endif
