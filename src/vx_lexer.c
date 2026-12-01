#include "vx_lexer.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static bool is_ident_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_ident_cont(unsigned char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

void vx_lexer_init(vx_lexer_t *lx, const char *src, size_t len) {
    lx->src      = src ? src : "";
    lx->len      = src ? len : 0u;
    lx->pos      = 0u;
    lx->line     = 1u;
    lx->col      = 1u;
    lx->has_peek = false;
    memset(&lx->peek_tok, 0, sizeof(lx->peek_tok));
    lx->err_msg  = NULL;
}

static vx_tok_kind_t lookup_keyword(const char *s, size_t len) {
    switch (len) {
    case 2:
        if (memcmp(s, "by", 2u) == 0) return VX_TOK_KW_BY;
        if (memcmp(s, "in", 2u) == 0) return VX_TOK_KW_IN;
        if (memcmp(s, "or", 2u) == 0) return VX_TOK_KW_OR;
        if (memcmp(s, "as", 2u) == 0) return VX_TOK_KW_AS;
        if (memcmp(s, "is", 2u) == 0) return VX_TOK_KW_IS;
        break;
    case 3:
        if (memcmp(s, "del", 3u) == 0) return VX_TOK_KW_DEL;
        if (memcmp(s, "and", 3u) == 0) return VX_TOK_KW_AND;
        if (memcmp(s, "not", 3u) == 0) return VX_TOK_KW_NOT;
        if (memcmp(s, "asc", 3u) == 0) return VX_TOK_KW_ASC;
        if (memcmp(s, "key", 3u) == 0) return VX_TOK_KW_KEY;
        break;
    case 4:
        if (memcmp(s, "sort", 4u) == 0) return VX_TOK_KW_SORT;
        if (memcmp(s, "true", 4u) == 0) return VX_TOK_KW_TRUE;
        if (memcmp(s, "null", 4u) == 0) return VX_TOK_KW_NULL;
        if (memcmp(s, "skip", 4u) == 0) return VX_TOK_KW_SKIP;
        if (memcmp(s, "take", 4u) == 0) return VX_TOK_KW_TAKE;
        if (memcmp(s, "desc", 4u) == 0) return VX_TOK_KW_DESC;
        break;
    case 5:
        if (memcmp(s, "table", 5u) == 0) return VX_TOK_KW_TABLE;
        if (memcmp(s, "index", 5u) == 0) return VX_TOK_KW_INDEX;
        if (memcmp(s, "false", 5u) == 0) return VX_TOK_KW_FALSE;
        if (memcmp(s, "limit", 5u) == 0) return VX_TOK_KW_LIMIT;
        break;
    case 6:
        if (memcmp(s, "unique", 6u) == 0) return VX_TOK_KW_UNIQUE;
        if (memcmp(s, "offset", 6u) == 0) return VX_TOK_KW_OFFSET;
        if (memcmp(s, "tables", 6u) == 0) return VX_TOK_KW_TABLES;
        if (memcmp(s, "schema", 6u) == 0) return VX_TOK_KW_SCHEMA;
        break;
    default:
        break;
    }
    return VX_TOK_IDENT;
}

bool vx_tok_is_soft_ident(vx_tok_kind_t k) {
    switch (k) {
    case VX_TOK_IDENT:
    case VX_TOK_KW_SKIP:
    case VX_TOK_KW_TAKE:
    case VX_TOK_KW_DESC:
    case VX_TOK_KW_ASC:
    case VX_TOK_KW_LIMIT:
    case VX_TOK_KW_OFFSET:
    case VX_TOK_KW_TABLES:
    case VX_TOK_KW_SCHEMA:
    case VX_TOK_KW_KEY:
    case VX_TOK_KW_AS:
    case VX_TOK_KW_IS:
        return true;
    default:
        return false;
    }
}

static char advance_ch(vx_lexer_t *lx) {
    char c = lx->src[lx->pos++];
    if (c == '\n') {
        lx->line++;
        lx->col = 1u;
    } else {
        lx->col++;
    }
    return c;
}

static vx_tok_t make_err(vx_lexer_t *lx, uint32_t line, uint32_t col, const char *msg) {
    lx->err_msg = msg;
    vx_tok_t t;
    memset(&t, 0, sizeof(t));
    t.kind = VX_TOK_ERR;
    t.line = line;
    t.col  = col;
    t.ptr  = msg;
    t.len  = strlen(msg);
    return t;
}

static vx_tok_t lex_string(vx_lexer_t *lx, char quote, uint32_t sline, uint32_t scol) {
    size_t content_start = lx->pos;
    bool   has_esc       = false;

    while (lx->pos < lx->len) {
        char c = lx->src[lx->pos];
        if (c == quote) {
            size_t content_end = lx->pos;
            advance_ch(lx);
            vx_tok_t t;
            memset(&t, 0, sizeof(t));
            t.kind       = VX_TOK_STR;
            t.ptr        = lx->src + content_start;
            t.len        = content_end - content_start;
            t.line       = sline;
            t.col        = scol;
            t.has_escape = has_esc;
            return t;
        }
        if (c == '\\') {
            has_esc = true;
            advance_ch(lx);
            if (lx->pos >= lx->len) {
                return make_err(lx, sline, scol, "unterminated string escape");
            }
            advance_ch(lx);
        } else {
            advance_ch(lx);
        }
    }
    return make_err(lx, sline, scol, "unterminated string literal");
}

static vx_tok_t lex_backtick(vx_lexer_t *lx, uint32_t sline, uint32_t scol) {
    size_t start = lx->pos;
    while (lx->pos < lx->len) {
        char c = lx->src[lx->pos];
        if (c == '`') {
            size_t slen = lx->pos - start;
            advance_ch(lx);
            if (slen == 0u) return make_err(lx, sline, scol, "empty backtick identifier");
            vx_tok_t t;
            memset(&t, 0, sizeof(t));
            t.kind = VX_TOK_IDENT;
            t.ptr  = lx->src + start;
            t.len  = slen;
            t.line = sline;
            t.col  = scol;
            return t;
        }
        if (c == '\n' || c == '\r') {
            return make_err(lx, sline, scol, "newline inside backtick identifier");
        }
        advance_ch(lx);
    }
    return make_err(lx, sline, scol, "unterminated backtick identifier");
}

static vx_tok_t lex_number(vx_lexer_t *lx, size_t start, uint32_t sline, uint32_t scol) {
    bool is_float = false;
    while (lx->pos < lx->len && isdigit((unsigned char)lx->src[lx->pos])) {
        advance_ch(lx);
    }
    if (lx->pos + 1u < lx->len && lx->src[lx->pos] == '.' &&
        isdigit((unsigned char)lx->src[lx->pos + 1u])) {
        is_float = true;
        advance_ch(lx);
        while (lx->pos < lx->len && isdigit((unsigned char)lx->src[lx->pos])) {
            advance_ch(lx);
        }
    }
    if (lx->pos < lx->len && (lx->src[lx->pos] == 'e' || lx->src[lx->pos] == 'E')) {
        size_t save_pos  = lx->pos;
        uint32_t save_l  = lx->line;
        uint32_t save_c  = lx->col;
        advance_ch(lx);
        if (lx->pos < lx->len && (lx->src[lx->pos] == '+' || lx->src[lx->pos] == '-')) {
            advance_ch(lx);
        }
        if (lx->pos < lx->len && isdigit((unsigned char)lx->src[lx->pos])) {
            is_float = true;
            while (lx->pos < lx->len && isdigit((unsigned char)lx->src[lx->pos])) {
                advance_ch(lx);
            }
        } else {
            lx->pos  = save_pos;
            lx->line = save_l;
            lx->col  = save_c;
        }
    }

    size_t nlen = lx->pos - start;
    char   tmp[128];
    if (nlen >= sizeof(tmp)) return make_err(lx, sline, scol, "numeric literal too long");
    memcpy(tmp, lx->src + start, nlen);
    tmp[nlen] = '\0';

    vx_tok_t t;
    memset(&t, 0, sizeof(t));
    t.ptr  = lx->src + start;
    t.len  = nlen;
    t.line = sline;
    t.col  = scol;

    errno = 0;
    if (is_float) {
        char *endp = NULL;
        t.f64_val  = strtod(tmp, &endp);
        if (errno == ERANGE || endp != tmp + nlen) {
            return make_err(lx, sline, scol, "invalid floating-point literal");
        }
        t.kind = VX_TOK_FLOAT;
    } else {
        char *endp = NULL;
        unsigned long long uv = strtoull(tmp, &endp, 10);
        if (errno == ERANGE || endp != tmp + nlen) {
            return make_err(lx, sline, scol, "integer literal out of range");
        }
        if (uv > (unsigned long long)INT64_MAX) {
            if (uv == (unsigned long long)INT64_MAX + 1ULL) {
                /* INT64_MIN magnitude; allow parser to handle unary minus or store raw bitcast */
                t.i64_val = INT64_MIN;
            } else {
                t.f64_val = (double)uv;
                t.kind    = VX_TOK_FLOAT;
                return t;
            }
        } else {
            t.i64_val = (int64_t)uv;
        }
        t.kind = VX_TOK_INT;
    }
    return t;
}

static vx_tok_t lex_scan_one(vx_lexer_t *lx) {
    while (lx->pos < lx->len) {
        char c = lx->src[lx->pos];
        if (c == ' ' || c == '\t' || c == '\r') {
            advance_ch(lx);
            continue;
        }
        if (c == '#') {
            while (lx->pos < lx->len && lx->src[lx->pos] != '\n') {
                advance_ch(lx);
            }
            continue;
        }
        break;
    }

    if (lx->pos >= lx->len) {
        vx_tok_t eof;
        memset(&eof, 0, sizeof(eof));
        eof.kind = VX_TOK_EOF;
        eof.line = lx->line;
        eof.col  = lx->col;
        return eof;
    }

    uint32_t sline = lx->line;
    uint32_t scol  = lx->col;
    size_t   start = lx->pos;
    char     c     = advance_ch(lx);

    if (c == '\n') {
        vx_tok_t t;
        memset(&t, 0, sizeof(t));
        t.kind = VX_TOK_NEWLINE;
        t.ptr  = lx->src + start;
        t.len  = 1u;
        t.line = sline;
        t.col  = scol;
        return t;
    }

    if (c == '"' || c == '\'') return lex_string(lx, c, sline, scol);
    if (c == '`') return lex_backtick(lx, sline, scol);

    if (c == '$') {
        if (lx->pos >= lx->len || !is_ident_start((unsigned char)lx->src[lx->pos])) {
            return make_err(lx, sline, scol, "expected parameter name after '$'");
        }
        size_t pstart = lx->pos;
        while (lx->pos < lx->len && is_ident_cont((unsigned char)lx->src[lx->pos])) {
            advance_ch(lx);
        }
        vx_tok_t t;
        memset(&t, 0, sizeof(t));
        t.kind = VX_TOK_PARAM;
        t.ptr  = lx->src + pstart;
        t.len  = lx->pos - pstart;
        t.line = sline;
        t.col  = scol;
        return t;
    }

    if (isdigit((unsigned char)c)) return lex_number(lx, start, sline, scol);

    if (is_ident_start((unsigned char)c)) {
        while (lx->pos < lx->len && is_ident_cont((unsigned char)lx->src[lx->pos])) {
            advance_ch(lx);
        }
        size_t   ilen = lx->pos - start;
        vx_tok_t t;
        memset(&t, 0, sizeof(t));
        t.kind = lookup_keyword(lx->src + start, ilen);
        t.ptr  = lx->src + start;
        t.len  = ilen;
        t.line = sline;
        t.col  = scol;
        return t;
    }

    vx_tok_t t;
    memset(&t, 0, sizeof(t));
    t.ptr  = lx->src + start;
    t.line = sline;
    t.col  = scol;

    char next = (lx->pos < lx->len) ? lx->src[lx->pos] : '\0';
    switch (c) {
    case '[': t.kind = VX_TOK_LBRACK; t.len = 1u; return t;
    case ']': t.kind = VX_TOK_RBRACK; t.len = 1u; return t;
    case '{': t.kind = VX_TOK_LBRACE; t.len = 1u; return t;
    case '}': t.kind = VX_TOK_RBRACE; t.len = 1u; return t;
    case '(': t.kind = VX_TOK_LPAREN; t.len = 1u; return t;
    case ')': t.kind = VX_TOK_RPAREN; t.len = 1u; return t;
    case ',': t.kind = VX_TOK_COMMA;  t.len = 1u; return t;
    case ':': t.kind = VX_TOK_COLON;  t.len = 1u; return t;
    case ';': t.kind = VX_TOK_SEMI;   t.len = 1u; return t;
    case '.': t.kind = VX_TOK_DOT;    t.len = 1u; return t;
    case '?': t.kind = VX_TOK_QMARK;  t.len = 1u; return t;
    case '*': t.kind = VX_TOK_STAR;   t.len = 1u; return t;
    case '/': t.kind = VX_TOK_SLASH;  t.len = 1u; return t;
    case '%': t.kind = VX_TOK_PERCENT; t.len = 1u; return t;
    case '+':
        if (next == '+') { advance_ch(lx); t.kind = VX_TOK_PLUS_PLUS; t.len = 2u; }
        else if (next == '=') { advance_ch(lx); t.kind = VX_TOK_PLUS_EQ; t.len = 2u; }
        else { t.kind = VX_TOK_PLUS; t.len = 1u; }
        return t;
    case '-':
        if (next == '>') { advance_ch(lx); t.kind = VX_TOK_ARROW; t.len = 2u; }
        else if (next == '=') { advance_ch(lx); t.kind = VX_TOK_MINUS_EQ; t.len = 2u; }
        else { t.kind = VX_TOK_MINUS; t.len = 1u; }
        return t;
    case '=':
        if (next == '=') { advance_ch(lx); t.kind = VX_TOK_EQ_EQ; t.len = 2u; }
        else { t.kind = VX_TOK_EQ; t.len = 1u; }
        return t;
    case '!':
        if (next == '=') { advance_ch(lx); t.kind = VX_TOK_BANG_EQ; t.len = 2u; }
        else { t.kind = VX_TOK_BANG; t.len = 1u; }
        return t;
    case '<':
        if (next == '=') { advance_ch(lx); t.kind = VX_TOK_LE; t.len = 2u; }
        else { t.kind = VX_TOK_LT; t.len = 1u; }
        return t;
    case '>':
        if (next == '=') { advance_ch(lx); t.kind = VX_TOK_GE; t.len = 2u; }
        else { t.kind = VX_TOK_GT; t.len = 1u; }
        return t;
    case '&':
        if (next == '&') { advance_ch(lx); t.kind = VX_TOK_AMP_AMP; t.len = 2u; }
        else { t.kind = VX_TOK_AMP; t.len = 1u; }
        return t;
    case '|':
        if (next == '=') { advance_ch(lx); t.kind = VX_TOK_PIPE_EQ; t.len = 2u; }
        else if (next == '|') { advance_ch(lx); t.kind = VX_TOK_PIPE_PIPE; t.len = 2u; }
        else { t.kind = VX_TOK_PIPE; t.len = 1u; }
        return t;
    default:
        return make_err(lx, sline, scol, "unexpected character in query");
    }
}

vx_tok_t vx_lexer_next(vx_lexer_t *lx) {
    if (lx->has_peek) {
        lx->has_peek = false;
        return lx->peek_tok;
    }
    return lex_scan_one(lx);
}

vx_tok_t vx_lexer_peek(vx_lexer_t *lx) {
    if (!lx->has_peek) {
        lx->peek_tok = lex_scan_one(lx);
        lx->has_peek = true;
    }
    return lx->peek_tok;
}

bool vx_lexer_decode_str(vx_arena_t *arena, const vx_tok_t *tk,
                         const char **out_ptr, int32_t *out_len) {
    if (!arena || !tk || !out_ptr || !out_len) return false;
    if (tk->len > (size_t)INT32_MAX - 1u) return false;

    char *buf = (char *)vx_arena_alloc(arena, tk->len + 1u);
    if (!buf) return false;

    if (!tk->has_escape) {
        if (tk->len > 0u) memcpy(buf, tk->ptr, tk->len);
        buf[tk->len] = '\0';
        *out_ptr = buf;
        *out_len = (int32_t)tk->len;
        return true;
    }

    size_t di = 0u;
    for (size_t si = 0u; si < tk->len; ++si) {
        char ch = tk->ptr[si];
        if (ch == '\\' && si + 1u < tk->len) {
            char esc = tk->ptr[++si];
            switch (esc) {
            case 'n':  buf[di++] = '\n'; break;
            case 'r':  buf[di++] = '\r'; break;
            case 't':  buf[di++] = '\t'; break;
            case '0':  buf[di++] = '\0'; break;
            case '\\': buf[di++] = '\\'; break;
            case '"':  buf[di++] = '"';  break;
            case '\'': buf[di++] = '\''; break;
            default:   buf[di++] = esc;  break;
            }
        } else {
            buf[di++] = ch;
        }
    }
    buf[di]  = '\0';
    *out_ptr = buf;
    *out_len = (int32_t)di;
    return true;
}

const char *vx_tok_kind_name(vx_tok_kind_t kind) {
    switch (kind) {
    case VX_TOK_EOF:       return "EOF";
    case VX_TOK_ERR:       return "ERR";
    case VX_TOK_NEWLINE:   return "newline";
    case VX_TOK_IDENT:     return "identifier";
    case VX_TOK_INT:       return "integer";
    case VX_TOK_FLOAT:     return "float";
    case VX_TOK_STR:       return "string";
    case VX_TOK_PARAM:     return "parameter";
    case VX_TOK_LBRACK:    return "'['";
    case VX_TOK_RBRACK:    return "']'";
    case VX_TOK_LBRACE:    return "'{'";
    case VX_TOK_RBRACE:    return "'}'";
    case VX_TOK_LPAREN:    return "'('";
    case VX_TOK_RPAREN:    return "')'";
    case VX_TOK_COMMA:     return "','";
    case VX_TOK_COLON:     return "':'";
    case VX_TOK_SEMI:      return "';'";
    case VX_TOK_DOT:       return "'.'";
    case VX_TOK_QMARK:     return "'?'";
    case VX_TOK_PLUS:      return "'+'";
    case VX_TOK_PLUS_PLUS: return "'++'";
    case VX_TOK_PLUS_EQ:   return "'+='";
    case VX_TOK_MINUS:     return "'-'";
    case VX_TOK_MINUS_EQ:  return "'-='";
    case VX_TOK_STAR:      return "'*'";
    case VX_TOK_SLASH:     return "'/'";
    case VX_TOK_PERCENT:   return "'%'";
    case VX_TOK_ARROW:     return "'->'";
    case VX_TOK_EQ:        return "'='";
    case VX_TOK_EQ_EQ:     return "'=='";
    case VX_TOK_BANG:      return "'!'";
    case VX_TOK_BANG_EQ:   return "'!='";
    case VX_TOK_LT:        return "'<'";
    case VX_TOK_LE:        return "'<='";
    case VX_TOK_GT:        return "'>'";
    case VX_TOK_GE:        return "'>='";
    case VX_TOK_AMP:       return "'&'";
    case VX_TOK_AMP_AMP:   return "'&&'";
    case VX_TOK_PIPE:      return "'|'";
    case VX_TOK_PIPE_EQ:   return "'|='";
    case VX_TOK_PIPE_PIPE: return "'||'";
    default:               return "keyword";
    }
}
