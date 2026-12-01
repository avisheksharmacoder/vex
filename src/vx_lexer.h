#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vx_arena.h"

typedef enum vx_tok_kind : uint8_t {
    VX_TOK_EOF = 0,
    VX_TOK_ERR,
    VX_TOK_NEWLINE,

    VX_TOK_IDENT,
    VX_TOK_INT,
    VX_TOK_FLOAT,
    VX_TOK_STR,
    VX_TOK_PARAM,

    /* Punctuation & Delimiters */
    VX_TOK_LBRACK,
    VX_TOK_RBRACK,
    VX_TOK_LBRACE,
    VX_TOK_RBRACE,
    VX_TOK_LPAREN,
    VX_TOK_RPAREN,
    VX_TOK_COMMA,
    VX_TOK_COLON,
    VX_TOK_SEMI,
    VX_TOK_DOT,
    VX_TOK_QMARK,

    /* Operators */
    VX_TOK_PLUS,
    VX_TOK_PLUS_PLUS,
    VX_TOK_PLUS_EQ,
    VX_TOK_MINUS,
    VX_TOK_MINUS_EQ,
    VX_TOK_STAR,
    VX_TOK_SLASH,
    VX_TOK_PERCENT,
    VX_TOK_ARROW,
    VX_TOK_EQ,
    VX_TOK_EQ_EQ,
    VX_TOK_BANG,
    VX_TOK_BANG_EQ,
    VX_TOK_LT,
    VX_TOK_LE,
    VX_TOK_GT,
    VX_TOK_GE,
    VX_TOK_AMP,
    VX_TOK_AMP_AMP,
    VX_TOK_PIPE,
    VX_TOK_PIPE_EQ,
    VX_TOK_PIPE_PIPE,

    /* Core VQL Keywords */
    VX_TOK_KW_TABLE,
    VX_TOK_KW_DEL,
    VX_TOK_KW_SORT,
    VX_TOK_KW_BY,
    VX_TOK_KW_INDEX,
    VX_TOK_KW_UNIQUE,
    VX_TOK_KW_AND,
    VX_TOK_KW_OR,
    VX_TOK_KW_NOT,
    VX_TOK_KW_IN,
    VX_TOK_KW_TRUE,
    VX_TOK_KW_FALSE,
    VX_TOK_KW_NULL,

    /* V2 Pipeline / DDL / Meta Soft Keywords */
    VX_TOK_KW_SKIP,
    VX_TOK_KW_TAKE,
    VX_TOK_KW_DESC,
    VX_TOK_KW_ASC,
    VX_TOK_KW_LIMIT,
    VX_TOK_KW_OFFSET,
    VX_TOK_KW_TABLES,
    VX_TOK_KW_SCHEMA,
    VX_TOK_KW_KEY,
    VX_TOK_KW_AS,
    VX_TOK_KW_IS
} vx_tok_kind_t;

typedef struct vx_tok {
    vx_tok_kind_t kind;
    const char   *ptr;
    size_t        len;
    uint32_t      line;
    uint32_t      col;
    int64_t       i64_val;
    double        f64_val;
    bool          has_escape;
} vx_tok_t;

typedef struct vx_lexer {
    const char *src;
    size_t      len;
    size_t      pos;
    uint32_t    line;
    uint32_t    col;
    bool        has_peek;
    vx_tok_t    peek_tok;
    const char *err_msg;
} vx_lexer_t;

void vx_lexer_init(vx_lexer_t *lx, const char *src, size_t len);
vx_tok_t vx_lexer_next(vx_lexer_t *lx);
vx_tok_t vx_lexer_peek(vx_lexer_t *lx);

bool vx_tok_is_soft_ident(vx_tok_kind_t k);
bool vx_lexer_decode_str(vx_arena_t *arena, const vx_tok_t *tk,
                         const char **out_ptr, int32_t *out_len);
const char *vx_tok_kind_name(vx_tok_kind_t kind);

