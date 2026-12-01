#include "vx_parser.h"
#include "vx_lexer.h"
#include "vx_plan.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VP_MAX_DEPTH     128
#define VP_MAX_STMTS     64
#define VP_MAX_VARS      32

/* ============================================================================
 * Arena & Error Helpers
 * ============================================================================ */
typedef struct vp_ctx {
    vx_lexer_t            lx;
    vx_arena_t           *arena;
    const vx_catalog_t   *cat;
    const vx_param_t     *params;
    uint32_t              nparams;
    char                 *err_buf;
    size_t                err_sz;
    bool                  had_err;
    int                   depth;
} vp_ctx_t;

static void vp_set_err(vp_ctx_t *vp, uint32_t line, uint32_t col, const char *fmt, ...) {
    if (vp->had_err) return;
    vp->had_err = true;
    if (!vp->err_buf || vp->err_sz == 0u) return;

    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (line > 0u) {
        snprintf(vp->err_buf, vp->err_sz, "line %u:%u: %s", line, col, msg);
    } else {
        snprintf(vp->err_buf, vp->err_sz, "%s", msg);
    }
}

static void *vp_alloc(vp_ctx_t *vp, size_t sz) {
    void *p = vx_arena_calloc(vp->arena, 1u, sz ? sz : 1u);
    if (!p) vp_set_err(vp, 0u, 0u, "out of memory");
    return p;
}

static char *vp_strdup_n(vp_ctx_t *vp, const char *s, size_t n) {
    char *d = (char *)vx_arena_alloc(vp->arena, n + 1u);
    if (!d) {
        vp_set_err(vp, 0u, 0u, "out of memory");
        return NULL;
    }
    if (n > 0u && s) memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

static char *vp_strdup(vp_ctx_t *vp, const char *s) {
    return vp_strdup_n(vp, s ? s : "", s ? strlen(s) : 0u);
}

static vx_tok_t vp_peek(vp_ctx_t *vp) {
    vx_tok_t tk = vx_lexer_peek(&vp->lx);
    if (tk.kind == VX_TOK_ERR) vp_set_err(vp, tk.line, tk.col, "%s", tk.ptr ? tk.ptr : "lex error");
    return tk;
}

static vx_tok_t vp_next(vp_ctx_t *vp) {
    vx_tok_t tk = vx_lexer_next(&vp->lx);
    if (tk.kind == VX_TOK_ERR) vp_set_err(vp, tk.line, tk.col, "%s", tk.ptr ? tk.ptr : "lex error");
    return tk;
}

static void vp_skip_trivia(vp_ctx_t *vp) {
    for (;;) {
        vx_tok_t pk = vp_peek(vp);
        if (pk.kind == VX_TOK_NEWLINE || pk.kind == VX_TOK_SEMI) {
            (void)vp_next(vp);
        } else {
            break;
        }
    }
}

static void vp_skip_newlines(vp_ctx_t *vp) {
    while (vp_peek(vp).kind == VX_TOK_NEWLINE) {
        (void)vp_next(vp);
    }
}

static vx_tok_t vp_peek_after_newlines(vp_ctx_t *vp) {
    vx_lexer_t saved = vp->lx;
    while (vx_lexer_peek(&vp->lx).kind == VX_TOK_NEWLINE) {
        (void)vx_lexer_next(&vp->lx);
    }
    vx_tok_t res = vx_lexer_peek(&vp->lx);
    vp->lx       = saved;
    return res;
}

static bool vp_consume_ident_like(vp_ctx_t *vp, const char **out_str) {
    vx_tok_t tk = vp_peek(vp);
    if (!vx_tok_is_soft_ident(tk.kind)) return false;
    (void)vp_next(vp);
    *out_str = vp_strdup_n(vp, tk.ptr, tk.len);
    return *out_str != NULL;
}

/* ============================================================================
 * Unbound Raw Pipeline AST Structures
 * ============================================================================ */
typedef enum raw_stage_kind : uint8_t {
    RAW_STAGE_PK = 0,
    RAW_STAGE_FILTER,
    RAW_STAGE_SLICE,
    RAW_STAGE_PROJECT,
    RAW_STAGE_JOIN,
    RAW_STAGE_GROUP,
    RAW_STAGE_SORT
} raw_stage_kind_t;

typedef struct raw_proj_item {
    const char    *alias;
    vx_ast_expr_t *expr;
} raw_proj_item_t;

typedef struct raw_agg_item {
    const char    *alias;
    vx_ast_expr_t *expr;
} raw_agg_item_t;

typedef struct raw_sort_item {
    const char *parts[2];
    uint32_t    nparts;
    bool        desc;
} raw_sort_item_t;

typedef struct raw_ident_ref {
    const char *parts[2];
    uint32_t    nparts;
} raw_ident_ref_t;

typedef struct raw_stage {
    raw_stage_kind_t kind;
    union {
        struct { vx_ast_expr_t *key; } pk;
        struct { vx_ast_expr_t *pred; } filter;
        struct {
            bool    has_start;
            bool    has_stop;
            int64_t start;
            int64_t stop;
            bool    is_offset_only;
            bool    is_limit_only;
        } slice;
        struct {
            uint32_t         nitems;
            raw_proj_item_t *items;
        } project;
        struct {
            uint8_t         join_kind; /* VX_JOIN_INNER=0, VX_JOIN_LEFT=1, 255=FULL */
            const char     *right_table;
            bool            has_on;
            raw_ident_ref_t lhs;
            raw_ident_ref_t rhs;
        } join;
        struct {
            uint32_t         nkeys;
            raw_ident_ref_t *keys;
            uint32_t         naggs;
            raw_agg_item_t  *aggs;
        } group;
        struct {
            uint32_t         nitems;
            raw_sort_item_t *items;
        } sort;
    } u;
} raw_stage_t;

typedef struct raw_query_pipe {
    const char  *source_table;
    uint32_t     nstages;
    uint32_t     cap_stages;
    raw_stage_t *stages;
} raw_query_pipe_t;

typedef struct raw_field_val {
    const char    *name;
    vx_ast_expr_t *value;
} raw_field_val_t;

typedef struct raw_record {
    uint32_t         nfields;
    raw_field_val_t *fields;
} raw_record_t;

typedef struct raw_stmt {
    vx_stmt_kind_t    kind;
    bool              explain;
    const char       *bind_name;
    const char       *table_name;
    const char       *schema_table;
    bool              is_upsert;
    bool              is_unique;
    bool              has_pk_target;
    bool              is_full_slice;
    vx_ast_expr_t    *pk_target_expr;
    vx_ast_expr_t    *filter_target_expr;
    vx_ast_col_def_t *ddl_cols;
    uint32_t          ddl_ncols;
    const char      **idx_cols;
    uint32_t          idx_ncols;
    raw_record_t     *records;
    uint32_t          nrecords;
    raw_record_t      patch;
    raw_query_pipe_t  pipe;
} raw_stmt_t;

/* ============================================================================
 * Recursive-Descent Expression Parser
 * ============================================================================ */
static vx_ast_expr_t *parse_expr(vp_ctx_t *vp);

static vx_ast_expr_t *new_expr(vp_ctx_t *vp, vx_aexpr_kind_t k) {
    vx_ast_expr_t *e = (vx_ast_expr_t *)vp_alloc(vp, sizeof(*e));
    if (e) e->kind = k;
    return e;
}

static vx_ast_expr_t *parse_primary(vp_ctx_t *vp) {
    if (vp->had_err) return NULL;
    if (++vp->depth > VP_MAX_DEPTH) {
        vp->depth--;
        vp_set_err(vp, vp_peek(vp).line, vp_peek(vp).col, "expression nesting limit exceeded");
        return NULL;
    }

    vx_tok_t pk = vp_peek(vp);
    vx_ast_expr_t *res = NULL;

    if (pk.kind == VX_TOK_INT) {
        (void)vp_next(vp);
        res = new_expr(vp, VX_AEXPR_INT);
        if (res) res->u.i64 = pk.i64_val;
    } else if (pk.kind == VX_TOK_FLOAT) {
        (void)vp_next(vp);
        res = new_expr(vp, VX_AEXPR_FLOAT);
        if (res) res->u.f64 = pk.f64_val;
    } else if (pk.kind == VX_TOK_STR) {
        (void)vp_next(vp);
        res = new_expr(vp, VX_AEXPR_STR);
        if (res) {
            if (!vx_lexer_decode_str(vp->arena, &pk, &res->u.str.ptr, &res->u.str.len)) {
                vp_set_err(vp, pk.line, pk.col, "out of memory decoding string");
                res = NULL;
            }
        }
    } else if (pk.kind == VX_TOK_KW_TRUE || pk.kind == VX_TOK_KW_FALSE) {
        (void)vp_next(vp);
        res = new_expr(vp, VX_AEXPR_BOOL);
        if (res) res->u.b = (pk.kind == VX_TOK_KW_TRUE);
    } else if (pk.kind == VX_TOK_KW_NULL) {
        (void)vp_next(vp);
        res = new_expr(vp, VX_AEXPR_NULL);
    } else if (pk.kind == VX_TOK_PARAM) {
        (void)vp_next(vp);
        res = new_expr(vp, VX_AEXPR_PARAM);
        if (res) res->u.param_name = vp_strdup_n(vp, pk.ptr, pk.len);
    } else if (pk.kind == VX_TOK_LPAREN) {
        (void)vp_next(vp);
        vp_skip_newlines(vp);
        res = parse_expr(vp);
        vp_skip_newlines(vp);
        if (!vp->had_err && vp_peek(vp).kind != VX_TOK_RPAREN) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected ')' after parenthesized expression");
            res = NULL;
        } else if (!vp->had_err) {
            (void)vp_next(vp);
        }
    } else if (pk.kind == VX_TOK_LBRACK) {
        (void)vp_next(vp);
        vp_skip_newlines(vp);
        uint32_t       cap   = 8u;
        uint32_t       count = 0u;
        vx_ast_expr_t **items = (vx_ast_expr_t **)vp_alloc(vp, cap * sizeof(*items));
        if (!items) { vp->depth--; return NULL; }
        while (!vp->had_err && vp_peek(vp).kind != VX_TOK_RBRACK) {
            vx_ast_expr_t *it = parse_expr(vp);
            if (!it) break;
            if (count == cap) {
                uint32_t ncap = cap * 2u;
                vx_ast_expr_t **ni = (vx_ast_expr_t **)vp_alloc(vp, ncap * sizeof(*ni));
                if (!ni) { items = NULL; break; }
                memcpy(ni, items, count * sizeof(*ni));
                items = ni;
                cap   = ncap;
            }
            items[count++] = it;
            vp_skip_newlines(vp);
            if (vp_peek(vp).kind == VX_TOK_COMMA) {
                (void)vp_next(vp);
                vp_skip_newlines(vp);
            } else {
                break;
            }
        }
        if (!vp->had_err && vp_peek(vp).kind != VX_TOK_RBRACK) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected ']' closing list literal");
        } else if (!vp->had_err) {
            (void)vp_next(vp);
            res = new_expr(vp, VX_AEXPR_LIST);
            if (res) {
                res->u.list.items  = items;
                res->u.list.nitems = count;
            }
        }
    } else if (vx_tok_is_soft_ident(pk.kind)) {
        (void)vp_next(vp);
        const char *name = vp_strdup_n(vp, pk.ptr, pk.len);
        if (name && vp_peek(vp).kind == VX_TOK_LPAREN) {
            (void)vp_next(vp);
            vp_skip_newlines(vp);
            uint32_t        cap   = 4u;
            uint32_t        nargs = 0u;
            vx_ast_expr_t **args  = (vx_ast_expr_t **)vp_alloc(vp, cap * sizeof(*args));
            while (args && !vp->had_err && vp_peek(vp).kind != VX_TOK_RPAREN) {
                vx_ast_expr_t *arg = parse_expr(vp);
                if (!arg) break;
                if (nargs == cap) {
                    uint32_t ncap = cap * 2u;
                    vx_ast_expr_t **na = (vx_ast_expr_t **)vp_alloc(vp, ncap * sizeof(*na));
                    if (!na) { args = NULL; break; }
                    memcpy(na, args, nargs * sizeof(*na));
                    args = na;
                    cap  = ncap;
                }
                args[nargs++] = arg;
                vp_skip_newlines(vp);
                if (vp_peek(vp).kind == VX_TOK_COMMA) {
                    (void)vp_next(vp);
                    vp_skip_newlines(vp);
                } else {
                    break;
                }
            }
            if (!vp->had_err && vp_peek(vp).kind != VX_TOK_RPAREN) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected ')' after function arguments");
            } else if (!vp->had_err && args) {
                (void)vp_next(vp);
                res = new_expr(vp, VX_AEXPR_CALL);
                if (res) {
                    res->u.call.fn_name = name;
                    res->u.call.args    = args;
                    res->u.call.nargs   = nargs;
                }
            }
        } else if (name && vp_peek(vp).kind == VX_TOK_DOT) {
            (void)vp_next(vp);
            const char *part2 = NULL;
            if (!vp_consume_ident_like(vp, &part2)) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected column name after '.'");
            } else {
                res = new_expr(vp, VX_AEXPR_IDENT);
                if (res) {
                    res->u.ident.parts[0] = name;
                    res->u.ident.parts[1] = part2;
                    res->u.ident.nparts   = 2u;
                }
            }
        } else if (name) {
            res = new_expr(vp, VX_AEXPR_IDENT);
            if (res) {
                res->u.ident.parts[0] = name;
                res->u.ident.nparts   = 1u;
            }
        }
    } else {
        vp_set_err(vp, pk.line, pk.col, "unexpected %s in expression", vx_tok_kind_name(pk.kind));
    }

    vp->depth--;
    return res;
}

static vx_ast_expr_t *parse_unary(vp_ctx_t *vp) {
    if (vp->had_err) return NULL;
    vx_tok_t pk = vp_peek(vp);
    if (pk.kind == VX_TOK_MINUS) {
        (void)vp_next(vp);
        vx_ast_expr_t *sub = parse_unary(vp);
        if (!sub) return NULL;
        if (sub->kind == VX_AEXPR_INT) {
            if (sub->u.i64 == INT64_MIN) {
                return sub; /* literal -9223372036854775808 already holds INT64_MIN */
            }
            sub->u.i64 = -sub->u.i64;
            return sub;
        }
        if (sub->kind == VX_AEXPR_FLOAT) {
            sub->u.f64 = -sub->u.f64;
            return sub;
        }
        vx_ast_expr_t *u = new_expr(vp, VX_AEXPR_UNARY);
        if (u) {
            u->u.unary.op      = VX_AUNOP_NEG;
            u->u.unary.operand = sub;
        }
        return u;
    }
    if (pk.kind == VX_TOK_KW_NOT || pk.kind == VX_TOK_BANG) {
        (void)vp_next(vp);
        vx_ast_expr_t *sub = parse_unary(vp);
        if (!sub) return NULL;
        vx_ast_expr_t *u = new_expr(vp, VX_AEXPR_UNARY);
        if (u) {
            u->u.unary.op      = VX_AUNOP_NOT;
            u->u.unary.operand = sub;
        }
        return u;
    }
    return parse_primary(vp);
}

static vx_ast_expr_t *make_binary(vp_ctx_t *vp, vx_abinop_kind_t op,
                                  vx_ast_expr_t *l, vx_ast_expr_t *r) {
    if (!l || !r) return NULL;
    vx_ast_expr_t *b = new_expr(vp, VX_AEXPR_BINARY);
    if (b) {
        b->u.binary.op  = op;
        b->u.binary.lhs = l;
        b->u.binary.rhs = r;
    }
    return b;
}

static vx_ast_expr_t *parse_mul(vp_ctx_t *vp) {
    vx_ast_expr_t *l = parse_unary(vp);
    while (l && !vp->had_err) {
        vx_tok_t pk = vp_peek(vp);
        if (pk.kind == VX_TOK_STAR || pk.kind == VX_TOK_SLASH || pk.kind == VX_TOK_PERCENT) {
            (void)vp_next(vp);
            vx_abinop_kind_t op = (pk.kind == VX_TOK_STAR)  ? VX_ABINOP_MUL :
                                  (pk.kind == VX_TOK_SLASH) ? VX_ABINOP_DIV : VX_ABINOP_MOD;
            l = make_binary(vp, op, l, parse_unary(vp));
        } else {
            break;
        }
    }
    return l;
}

static vx_ast_expr_t *parse_add(vp_ctx_t *vp) {
    vx_ast_expr_t *l = parse_mul(vp);
    while (l && !vp->had_err) {
        vx_tok_t pk = vp_peek(vp);
        if (pk.kind == VX_TOK_PLUS || pk.kind == VX_TOK_MINUS) {
            (void)vp_next(vp);
            l = make_binary(vp, (pk.kind == VX_TOK_PLUS) ? VX_ABINOP_ADD : VX_ABINOP_SUB,
                            l, parse_mul(vp));
        } else {
            break;
        }
    }
    return l;
}

static vx_ast_expr_t *parse_cmp(vp_ctx_t *vp) {
    vx_ast_expr_t *l = parse_add(vp);
    if (!l || vp->had_err) return l;

    vx_tok_t pk = vp_peek(vp);
    if (pk.kind == VX_TOK_KW_IS) {
        (void)vp_next(vp);
        bool neg = false;
        if (vp_peek(vp).kind == VX_TOK_KW_NOT) {
            (void)vp_next(vp);
            neg = true;
        }
        vx_tok_t nt = vp_peek(vp);
        if (nt.kind != VX_TOK_KW_NULL) {
            vp_set_err(vp, nt.line, nt.col, "expected 'null' after 'is'");
            return NULL;
        }
        (void)vp_next(vp);
        vx_ast_expr_t *e = new_expr(vp, neg ? VX_AEXPR_IS_NOT_NULL : VX_AEXPR_IS_NULL);
        if (e) e->u.unary.operand = l;
        return e;
    }

    if (pk.kind == VX_TOK_KW_IN) {
        (void)vp_next(vp);
        return make_binary(vp, VX_ABINOP_IN, l, parse_add(vp));
    }

    vx_abinop_kind_t op;
    switch (pk.kind) {
    case VX_TOK_EQ_EQ:   op = VX_ABINOP_EQ; break;
    case VX_TOK_BANG_EQ: op = VX_ABINOP_NE; break;
    case VX_TOK_LT:      op = VX_ABINOP_LT; break;
    case VX_TOK_LE:      op = VX_ABINOP_LE; break;
    case VX_TOK_GT:      op = VX_ABINOP_GT; break;
    case VX_TOK_GE:      op = VX_ABINOP_GE; break;
    default:             return l;
    }
    (void)vp_next(vp);
    return make_binary(vp, op, l, parse_add(vp));
}

static vx_ast_expr_t *parse_and(vp_ctx_t *vp) {
    vx_ast_expr_t *l = parse_cmp(vp);
    while (l && !vp->had_err) {
        vx_tok_t pk = vp_peek(vp);
        if (pk.kind == VX_TOK_KW_AND || pk.kind == VX_TOK_AMP_AMP) {
            (void)vp_next(vp);
            l = make_binary(vp, VX_ABINOP_AND, l, parse_cmp(vp));
        } else {
            break;
        }
    }
    return l;
}

static vx_ast_expr_t *parse_or(vp_ctx_t *vp) {
    vx_ast_expr_t *l = parse_and(vp);
    while (l && !vp->had_err) {
        vx_tok_t pk = vp_peek(vp);
        if (pk.kind == VX_TOK_KW_OR || pk.kind == VX_TOK_PIPE_PIPE) {
            (void)vp_next(vp);
            l = make_binary(vp, VX_ABINOP_OR, l, parse_and(vp));
        } else {
            break;
        }
    }
    return l;
}

static vx_ast_expr_t *parse_expr(vp_ctx_t *vp) {
    return parse_or(vp);
}

/* ============================================================================
 * Raw VQL Statement / Stage Parsers
 * ============================================================================ */
static bool pipe_push_stage(vp_ctx_t *vp, raw_query_pipe_t *p, raw_stage_t st) {
    if (p->nstages == p->cap_stages) {
        uint32_t     ncap = p->cap_stages ? p->cap_stages * 2u : 8u;
        raw_stage_t *ns   = (raw_stage_t *)vp_alloc(vp, ncap * sizeof(*ns));
        if (!ns) return false;
        if (p->nstages > 0u) memcpy(ns, p->stages, p->nstages * sizeof(*ns));
        p->stages     = ns;
        p->cap_stages = ncap;
    }
    p->stages[p->nstages++] = st;
    return true;
}

static bool parse_ident_ref(vp_ctx_t *vp, raw_ident_ref_t *out) {
    const char *p0 = NULL;
    if (!vp_consume_ident_like(vp, &p0)) return false;
    out->parts[0] = p0;
    out->nparts   = 1u;
    if (vp_peek(vp).kind == VX_TOK_DOT) {
        (void)vp_next(vp);
        const char *p1 = NULL;
        if (!vp_consume_ident_like(vp, &p1)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected column identifier after '.'");
            return false;
        }
        out->parts[1] = p1;
        out->nparts   = 2u;
    }
    return true;
}

static bool parse_record_obj(vp_ctx_t *vp, raw_record_t *out) {
    vx_tok_t lb = vp_peek(vp);
    if (lb.kind != VX_TOK_LBRACE) {
        vp_set_err(vp, lb.line, lb.col, "expected '{' for record literal");
        return false;
    }
    (void)vp_next(vp);
    vp_skip_newlines(vp);

    uint32_t         cap = 8u;
    uint32_t         n   = 0u;
    raw_field_val_t *fs  = (raw_field_val_t *)vp_alloc(vp, cap * sizeof(*fs));
    if (!fs) return false;

    while (!vp->had_err && vp_peek(vp).kind != VX_TOK_RBRACE) {
        const char *fname = NULL;
        if (!vp_consume_ident_like(vp, &fname)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected field name inside '{...}'");
            return false;
        }
        vx_tok_t col_tk = vp_peek(vp);
        if (col_tk.kind != VX_TOK_COLON) {
            vp_set_err(vp, col_tk.line, col_tk.col, "expected ':' after field '%s'", fname);
            return false;
        }
        (void)vp_next(vp);
        vx_ast_expr_t *val = parse_expr(vp);
        if (!val) return false;
        if (n == cap) {
            uint32_t         ncap = cap * 2u;
            raw_field_val_t *nf   = (raw_field_val_t *)vp_alloc(vp, ncap * sizeof(*nf));
            if (!nf) return false;
            memcpy(nf, fs, n * sizeof(*nf));
            fs  = nf;
            cap = ncap;
        }
        fs[n].name  = fname;
        fs[n].value = val;
        n++;
        vp_skip_newlines(vp);
        if (vp_peek(vp).kind == VX_TOK_COMMA) {
            (void)vp_next(vp);
            vp_skip_newlines(vp);
        } else {
            break;
        }
    }

    vx_tok_t rb = vp_peek(vp);
    if (rb.kind != VX_TOK_RBRACE) {
        vp_set_err(vp, rb.line, rb.col, "expected '}' closing record");
        return false;
    }
    (void)vp_next(vp);
    out->fields  = fs;
    out->nfields = n;
    return true;
}

static bool parse_bracket_stage(vp_ctx_t *vp, raw_stage_t *out, bool *out_is_full_slice) {
    if (out_is_full_slice) *out_is_full_slice = false;
    vx_tok_t lb = vp_next(vp);
    (void)lb;
    vp_skip_newlines(vp);

    memset(out, 0, sizeof(*out));
    vx_tok_t pk = vp_peek(vp);
    if (pk.kind == VX_TOK_RBRACK) {
        vp_set_err(vp, pk.line, pk.col, "empty '[]' is invalid");
        return false;
    }

    /* Case A: Slice starting with ':' -> [:stop] or [:] */
    if (pk.kind == VX_TOK_COLON) {
        (void)vp_next(vp);
        out->kind = RAW_STAGE_SLICE;
        vp_skip_newlines(vp);
        if (vp_peek(vp).kind != VX_TOK_RBRACK) {
            vx_tok_t st = vp_peek(vp);
            if (st.kind != VX_TOK_INT) {
                vp_set_err(vp, st.line, st.col, "slice upper bound must be non-negative integer");
                return false;
            }
            (void)vp_next(vp);
            if (st.i64_val < 0) {
                vp_set_err(vp, st.line, st.col, "slice upper bound must be >= 0");
                return false;
            }
            out->u.slice.has_stop = true;
            out->u.slice.stop     = st.i64_val;
        } else {
            if (out_is_full_slice) *out_is_full_slice = true;
        }
        vx_tok_t rb = vp_peek(vp);
        if (rb.kind != VX_TOK_RBRACK) {
            vp_set_err(vp, rb.line, rb.col, "expected ']' closing slice");
            return false;
        }
        (void)vp_next(vp);
        return true;
    }

    vx_ast_expr_t *first = parse_expr(vp);
    if (!first) return false;
    vp_skip_newlines(vp);

    /* Case B: Slice [start:stop] or [start:] */
    if (vp_peek(vp).kind == VX_TOK_COLON) {
        if (first->kind != VX_AEXPR_INT || first->u.i64 < 0) {
            vp_set_err(vp, pk.line, pk.col, "slice start must be non-negative integer");
            return false;
        }
        (void)vp_next(vp);
        out->kind              = RAW_STAGE_SLICE;
        out->u.slice.has_start = true;
        out->u.slice.start     = first->u.i64;
        vp_skip_newlines(vp);
        if (vp_peek(vp).kind != VX_TOK_RBRACK) {
            vx_tok_t st = vp_peek(vp);
            if (st.kind != VX_TOK_INT || st.i64_val < 0) {
                vp_set_err(vp, st.line, st.col, "slice end must be non-negative integer");
                return false;
            }
            (void)vp_next(vp);
            out->u.slice.has_stop = true;
            out->u.slice.stop     = st.i64_val;
        }
        vx_tok_t rb = vp_peek(vp);
        if (rb.kind != VX_TOK_RBRACK) {
            vp_set_err(vp, rb.line, rb.col, "expected ']' closing slice");
            return false;
        }
        (void)vp_next(vp);
        return true;
    }

    /* Case C: Point PK literal/param OR comma-AND filter */
    if (vp_peek(vp).kind == VX_TOK_RBRACK &&
        (first->kind == VX_AEXPR_INT || first->kind == VX_AEXPR_PARAM || first->kind == VX_AEXPR_STR)) {
        (void)vp_next(vp);
        out->kind     = RAW_STAGE_PK;
        out->u.pk.key = first;
        return true;
    }

    vx_ast_expr_t *combined = first;
    while (vp_peek(vp).kind == VX_TOK_COMMA) {
        (void)vp_next(vp);
        vp_skip_newlines(vp);
        vx_ast_expr_t *rhs = parse_expr(vp);
        if (!rhs) return false;
        combined = make_binary(vp, VX_ABINOP_AND, combined, rhs);
        if (!combined) return false;
        vp_skip_newlines(vp);
    }

    vx_tok_t rb = vp_peek(vp);
    if (rb.kind != VX_TOK_RBRACK) {
        vp_set_err(vp, rb.line, rb.col, "expected ']' closing filter predicate");
        return false;
    }
    (void)vp_next(vp);
    out->kind          = RAW_STAGE_FILTER;
    out->u.filter.pred = combined;
    return true;
}

static bool parse_agg_block(vp_ctx_t *vp, uint32_t *out_n, raw_agg_item_t **out_items) {
    vx_tok_t lb = vp_next(vp);
    (void)lb;
    vp_skip_newlines(vp);

    uint32_t        cap = 8u;
    uint32_t        n   = 0u;
    raw_agg_item_t *arr = (raw_agg_item_t *)vp_alloc(vp, cap * sizeof(*arr));
    if (!arr) return false;

    while (!vp->had_err && vp_peek(vp).kind != VX_TOK_RBRACE) {
        const char    *alias = NULL;
        vx_lexer_t     save  = vp->lx;
        const char    *cand  = NULL;
        if (vp_consume_ident_like(vp, &cand) && vp_peek(vp).kind == VX_TOK_COLON) {
            (void)vp_next(vp);
            alias = cand;
        } else {
            vp->lx = save;
        }
        vx_ast_expr_t *e = parse_expr(vp);
        if (!e) return false;
        if (!alias && vp_peek(vp).kind == VX_TOK_KW_AS) {
            (void)vp_next(vp);
            if (!vp_consume_ident_like(vp, &alias)) {
                vp_set_err(vp, vp_peek(vp).line, vp_peek(vp).col, "expected alias after 'as'");
                return false;
            }
        }
        if (n == cap) {
            uint32_t        ncap = cap * 2u;
            raw_agg_item_t *na   = (raw_agg_item_t *)vp_alloc(vp, ncap * sizeof(*na));
            if (!na) return false;
            memcpy(na, arr, n * sizeof(*na));
            arr = na;
            cap = ncap;
        }
        arr[n].alias = alias;
        arr[n].expr  = e;
        n++;
        vp_skip_newlines(vp);
        if (vp_peek(vp).kind == VX_TOK_COMMA) {
            (void)vp_next(vp);
            vp_skip_newlines(vp);
        } else {
            break;
        }
    }

    vx_tok_t rb = vp_peek(vp);
    if (rb.kind != VX_TOK_RBRACE) {
        vp_set_err(vp, rb.line, rb.col, "expected '}' closing aggregate list");
        return false;
    }
    (void)vp_next(vp);
    if (n == 0u) {
        vp_set_err(vp, rb.line, rb.col, "empty aggregation block '{}' is invalid");
        return false;
    }
    *out_n     = n;
    *out_items = arr;
    return true;
}

static bool parse_sort_stage(vp_ctx_t *vp, raw_stage_t *out) {
    (void)vp_next(vp); /* consume 'sort' */
    memset(out, 0, sizeof(*out));
    out->kind = RAW_STAGE_SORT;

    uint32_t         cap = 4u;
    uint32_t         n   = 0u;
    raw_sort_item_t *arr = (raw_sort_item_t *)vp_alloc(vp, cap * sizeof(*arr));
    if (!arr) return false;

    for (;;) {
        bool desc = false;
        if (vp_peek(vp).kind == VX_TOK_MINUS) {
            (void)vp_next(vp);
            desc = true;
        }
        raw_ident_ref_t ref;
        if (!parse_ident_ref(vp, &ref)) {
            if (!vp->had_err) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected sort key column");
            }
            return false;
        }
        if (vp_peek(vp).kind == VX_TOK_KW_DESC) {
            (void)vp_next(vp);
            desc = true;
        } else if (vp_peek(vp).kind == VX_TOK_KW_ASC) {
            (void)vp_next(vp);
        }
        if (n == cap) {
            uint32_t         ncap = cap * 2u;
            raw_sort_item_t *na   = (raw_sort_item_t *)vp_alloc(vp, ncap * sizeof(*na));
            if (!na) return false;
            memcpy(na, arr, n * sizeof(*na));
            arr = na;
            cap = ncap;
        }
        arr[n].parts[0] = ref.parts[0];
        arr[n].parts[1] = ref.parts[1];
        arr[n].nparts   = ref.nparts;
        arr[n].desc     = desc;
        n++;
        if (vp_peek(vp).kind == VX_TOK_COMMA) {
            (void)vp_next(vp);
            continue;
        }
        break;
    }

    out->u.sort.nitems = n;
    out->u.sort.items  = arr;
    return true;
}

static bool parse_group_stage(vp_ctx_t *vp, raw_stage_t *out) {
    memset(out, 0, sizeof(*out));
    out->kind = RAW_STAGE_GROUP;

    if (vp_peek(vp).kind == VX_TOK_KW_BY) {
        (void)vp_next(vp);
        uint32_t         cap = 4u;
        uint32_t         n   = 0u;
        raw_ident_ref_t *ks  = (raw_ident_ref_t *)vp_alloc(vp, cap * sizeof(*ks));
        if (!ks) return false;
        for (;;) {
            raw_ident_ref_t ref;
            if (!parse_ident_ref(vp, &ref)) {
                if (!vp->had_err) {
                    vx_tok_t t = vp_peek(vp);
                    vp_set_err(vp, t.line, t.col, "expected group-by key column");
                }
                return false;
            }
            if (n == cap) {
                uint32_t         ncap = cap * 2u;
                raw_ident_ref_t *nk   = (raw_ident_ref_t *)vp_alloc(vp, ncap * sizeof(*nk));
                if (!nk) return false;
                memcpy(nk, ks, n * sizeof(*nk));
                ks  = nk;
                cap = ncap;
            }
            ks[n++] = ref;
            if (vp_peek(vp).kind == VX_TOK_COMMA) {
                (void)vp_next(vp);
                continue;
            }
            break;
        }
        out->u.group.keys  = ks;
        out->u.group.nkeys = n;
    }

    if (vp_peek(vp).kind == VX_TOK_LBRACE) {
        if (!parse_agg_block(vp, &out->u.group.naggs, &out->u.group.aggs)) return false;
    } else if (out->u.group.nkeys == 0u) {
        vx_tok_t t = vp_peek(vp);
        vp_set_err(vp, t.line, t.col, "expected grouping keys or '{...}'");
        return false;
    }
    return true;
}

static bool parse_join_stage(vp_ctx_t *vp, raw_stage_t *out) {
    vx_tok_t jtk = vp_next(vp);
    memset(out, 0, sizeof(*out));
    out->kind = RAW_STAGE_JOIN;
    if (jtk.kind == VX_TOK_AMP) out->u.join.join_kind = 0u;      /* INNER */
    else if (jtk.kind == VX_TOK_PLUS) out->u.join.join_kind = 1u; /* LEFT */
    else out->u.join.join_kind = 255u;                            /* FULL */

    const char *rt = NULL;
    if (!vp_consume_ident_like(vp, &rt)) {
        vx_tok_t t = vp_peek(vp);
        vp_set_err(vp, t.line, t.col, "expected right table name in join");
        return false;
    }
    out->u.join.right_table = rt;

    if (vp_peek(vp).kind == VX_TOK_LPAREN) {
        (void)vp_next(vp);
        vp_skip_newlines(vp);
        raw_ident_ref_t lref;
        if (!parse_ident_ref(vp, &lref)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected join key column");
            return false;
        }
        out->u.join.has_on = true;
        out->u.join.lhs    = lref;
        if (vp_peek(vp).kind == VX_TOK_EQ_EQ) {
            (void)vp_next(vp);
            if (!parse_ident_ref(vp, &out->u.join.rhs)) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected right join key after '=='");
                return false;
            }
        } else {
            out->u.join.rhs = lref; /* shorthand: table(col) -> col == col */
        }
        vp_skip_newlines(vp);
        vx_tok_t rp = vp_peek(vp);
        if (rp.kind != VX_TOK_RPAREN) {
            vp_set_err(vp, rp.line, rp.col, "expected ')' after join condition");
            return false;
        }
        (void)vp_next(vp);
    }
    return true;
}

static bool expr_has_filter_ops(const vx_ast_expr_t *e) {
    if (!e) return false;
    switch (e->kind) {
    case VX_AEXPR_IS_NULL:
    case VX_AEXPR_IS_NOT_NULL:
        return true;
    case VX_AEXPR_UNARY:
        return e->u.unary.op == VX_AUNOP_NOT || expr_has_filter_ops(e->u.unary.operand);
    case VX_AEXPR_BINARY:
        if (e->u.binary.op >= VX_ABINOP_EQ && e->u.binary.op <= VX_ABINOP_OR) return true;
        return expr_has_filter_ops(e->u.binary.lhs) || expr_has_filter_ops(e->u.binary.rhs);
    case VX_AEXPR_CALL:
        if (strcmp(e->u.call.fn_name, "startswith") == 0 ||
            strcmp(e->u.call.fn_name, "contains") == 0) {
            return true;
        }
        return false;
    default:
        return false;
    }
}

static bool is_agg_call_expr(const vx_ast_expr_t *e) {
    if (!e || e->kind != VX_AEXPR_CALL) return false;
    const char *fn = e->u.call.fn_name;
    return strcmp(fn, "count") == 0 || strcmp(fn, "sum") == 0 ||
           strcmp(fn, "avg") == 0 || strcmp(fn, "min") == 0 || strcmp(fn, "max") == 0;
}

static bool parse_projection_stage(vp_ctx_t *vp, raw_stage_t *out) {
    memset(out, 0, sizeof(*out));
    out->kind = RAW_STAGE_PROJECT;

    uint32_t         cap = 8u;
    uint32_t         n   = 0u;
    raw_proj_item_t *arr = (raw_proj_item_t *)vp_alloc(vp, cap * sizeof(*arr));
    if (!arr) return false;

    for (;;) {
        const char *alias = NULL;
        vx_lexer_t  save  = vp->lx;
        const char *cand  = NULL;
        if (vp_consume_ident_like(vp, &cand) && vp_peek(vp).kind == VX_TOK_COLON) {
            (void)vp_next(vp);
            alias = cand;
        } else {
            vp->lx = save;
        }
        vx_ast_expr_t *e = parse_expr(vp);
        if (!e) return false;
        if (!alias && vp_peek(vp).kind == VX_TOK_KW_AS) {
            (void)vp_next(vp);
            if (!vp_consume_ident_like(vp, &alias)) {
                vp_set_err(vp, vp_peek(vp).line, vp_peek(vp).col, "expected alias after 'as'");
                return false;
            }
        }
        if (n == cap) {
            uint32_t         ncap = cap * 2u;
            raw_proj_item_t *na   = (raw_proj_item_t *)vp_alloc(vp, ncap * sizeof(*na));
            if (!na) return false;
            memcpy(na, arr, n * sizeof(*na));
            arr = na;
            cap = ncap;
        }
        arr[n].alias = alias;
        arr[n].expr  = e;
        n++;
        if (vp_peek(vp).kind == VX_TOK_COMMA) {
            (void)vp_next(vp);
            vp_skip_newlines(vp);
            continue;
        }
        break;
    }
    out->u.project.items  = arr;
    out->u.project.nitems = n;
    return true;
}

static bool next_starts_stage(vx_tok_kind_t k) {
    switch (k) {
    case VX_TOK_LBRACK:
    case VX_TOK_LBRACE:
    case VX_TOK_AMP:
    case VX_TOK_PLUS:
    case VX_TOK_PLUS_PLUS:
    case VX_TOK_KW_BY:
    case VX_TOK_KW_SORT:
    case VX_TOK_KW_SKIP:
    case VX_TOK_KW_TAKE:
    case VX_TOK_KW_LIMIT:
    case VX_TOK_KW_OFFSET:
    case VX_TOK_PIPE:
    case VX_TOK_IDENT:
        return true;
    default:
        return false;
    }
}

static bool parse_slice_kw_stage(vp_ctx_t *vp, raw_stage_t *out) {
    vx_tok_t kw = vp_next(vp);
    vx_tok_t nt = vp_peek(vp);
    if (nt.kind != VX_TOK_INT || nt.i64_val < 0) {
        vp_set_err(vp, nt.line, nt.col, "expected non-negative integer after '%s'",
                   vx_tok_kind_name(kw.kind));
        return false;
    }
    (void)vp_next(vp);
    memset(out, 0, sizeof(*out));
    out->kind = RAW_STAGE_SLICE;
    if (kw.kind == VX_TOK_KW_SKIP || kw.kind == VX_TOK_KW_OFFSET) {
        out->u.slice.has_start      = true;
        out->u.slice.start          = nt.i64_val;
        out->u.slice.is_offset_only = true;
    } else {
        out->u.slice.has_stop      = true;
        out->u.slice.stop          = nt.i64_val;
        out->u.slice.is_limit_only = true;
    }
    return true;
}

static bool pipe_push_disambiguated_stage(vp_ctx_t *vp, raw_stmt_t *st, raw_stage_t *stage) {
    /* Disambiguate single-item stage: agg vs filter vs projection (both piped and shorthand) */
    if (stage->u.project.nitems == 1u && is_agg_call_expr(stage->u.project.items[0].expr)) {
        raw_stage_t agg_st;
        memset(&agg_st, 0, sizeof(agg_st));
        agg_st.kind          = RAW_STAGE_GROUP;
        agg_st.u.group.naggs = 1u;
        agg_st.u.group.aggs  = (raw_agg_item_t *)vp_alloc(vp, sizeof(raw_agg_item_t));
        if (!agg_st.u.group.aggs) return false;
        agg_st.u.group.aggs[0].alias = stage->u.project.items[0].alias;
        agg_st.u.group.aggs[0].expr  = stage->u.project.items[0].expr;
        return pipe_push_stage(vp, &st->pipe, agg_st);
    }
    if (stage->u.project.nitems == 1u && !stage->u.project.items[0].alias &&
        expr_has_filter_ops(stage->u.project.items[0].expr)) {
        raw_stage_t filt_st;
        memset(&filt_st, 0, sizeof(filt_st));
        filt_st.kind          = RAW_STAGE_FILTER;
        filt_st.u.filter.pred = stage->u.project.items[0].expr;
        return pipe_push_stage(vp, &st->pipe, filt_st);
    }
    return pipe_push_stage(vp, &st->pipe, *stage);
}

static bool parse_pipeline_body(vp_ctx_t *vp, raw_stmt_t *st, const char *first_ident) {
    st->kind              = VX_STMT_QUERY;
    st->pipe.source_table = first_ident;

    for (;;) {
        vx_tok_t pk = vp_peek(vp);
        if (pk.kind == VX_TOK_NEWLINE) {
            vx_tok_t after = vp_peek_after_newlines(vp);
            if (after.kind == VX_TOK_PIPE || after.kind == VX_TOK_PLUS ||
                after.kind == VX_TOK_PLUS_PLUS || after.kind == VX_TOK_AMP ||
                after.kind == VX_TOK_LBRACK || after.kind == VX_TOK_LBRACE ||
                after.kind == VX_TOK_KW_BY || after.kind == VX_TOK_KW_SORT ||
                after.kind == VX_TOK_KW_SKIP || after.kind == VX_TOK_KW_TAKE ||
                after.kind == VX_TOK_KW_LIMIT || after.kind == VX_TOK_KW_OFFSET) {
                vp_skip_newlines(vp);
                pk = vp_peek(vp);
            } else {
                break;
            }
        }
        if (vp->had_err || pk.kind == VX_TOK_EOF || pk.kind == VX_TOK_SEMI) break;

        bool after_pipe = false;
        if (pk.kind == VX_TOK_PIPE) {
            after_pipe = true;
            (void)vp_next(vp);
            vp_skip_newlines(vp);
            pk = vp_peek(vp);
        }

        if (after_pipe && pk.kind == VX_TOK_KW_DEL) {
            (void)vp_next(vp);
            if (st->pipe.nstages == 0u) {
                vp_set_err(vp, pk.line, pk.col, "safety error: delete requires predicate or [:]");
                return false;
            }
            raw_stage_t *last = &st->pipe.stages[st->pipe.nstages - 1u];
            if (st->pipe.nstages != 1u ||
                (last->kind != RAW_STAGE_FILTER && last->kind != RAW_STAGE_PK &&
                 last->kind != RAW_STAGE_SLICE)) {
                vp_set_err(vp, pk.line, pk.col, "delete pipeline requires table filter or PK");
                return false;
            }
            st->kind       = VX_STMT_DELETE;
            st->table_name = st->pipe.source_table;
            if (last->kind == RAW_STAGE_PK) {
                st->has_pk_target  = true;
                st->pk_target_expr = last->u.pk.key;
            } else if (last->kind == RAW_STAGE_FILTER) {
                st->filter_target_expr = last->u.filter.pred;
            } else {
                st->is_full_slice = !last->u.slice.has_start && !last->u.slice.has_stop;
            }
            return true;
        }

        raw_stage_t stage;
        if (pk.kind == VX_TOK_LBRACK) {
            bool is_full = false;
            if (!parse_bracket_stage(vp, &stage, &is_full)) return false;

            /* Mutation target immediately after table[...]: = {...} or -= */
            vx_tok_t nxt = vp_peek(vp);
            if (st->pipe.nstages == 0u && (nxt.kind == VX_TOK_EQ || nxt.kind == VX_TOK_MINUS_EQ)) {
                (void)vp_next(vp);
                st->table_name = st->pipe.source_table;
                if (nxt.kind == VX_TOK_MINUS_EQ) {
                    st->kind = VX_STMT_DELETE;
                } else {
                    st->kind = VX_STMT_UPDATE;
                    if (!parse_record_obj(vp, &st->patch)) return false;
                }
                if (stage.kind == RAW_STAGE_PK) {
                    st->has_pk_target  = true;
                    st->pk_target_expr = stage.u.pk.key;
                } else if (stage.kind == RAW_STAGE_FILTER) {
                    st->filter_target_expr = stage.u.filter.pred;
                } else {
                    if (!is_full) {
                        vp_set_err(vp, nxt.line, nxt.col,
                                   "mutation slice target only supports [:]");
                        return false;
                    }
                    st->is_full_slice = true;
                }
                return true;
            }
            if (!pipe_push_stage(vp, &st->pipe, stage)) return false;
        } else if (pk.kind == VX_TOK_AMP || pk.kind == VX_TOK_PLUS || pk.kind == VX_TOK_PLUS_PLUS) {
            if (!parse_join_stage(vp, &stage)) return false;
            if (!pipe_push_stage(vp, &st->pipe, stage)) return false;
        } else if (pk.kind == VX_TOK_KW_BY || pk.kind == VX_TOK_LBRACE) {
            if (!parse_group_stage(vp, &stage)) return false;
            if (!pipe_push_stage(vp, &st->pipe, stage)) return false;
        } else if (pk.kind == VX_TOK_KW_SORT) {
            if (!parse_sort_stage(vp, &stage)) return false;
            if (!pipe_push_stage(vp, &st->pipe, stage)) return false;
        } else if (pk.kind == VX_TOK_KW_SKIP || pk.kind == VX_TOK_KW_TAKE ||
                   pk.kind == VX_TOK_KW_LIMIT || pk.kind == VX_TOK_KW_OFFSET) {
            if (!parse_slice_kw_stage(vp, &stage)) return false;
            if (!pipe_push_stage(vp, &st->pipe, stage)) return false;
        } else if (after_pipe) {
            /* Pipe stage: either `col = val` update, predicate filter, aggregate, or projection */
            vx_lexer_t  save = vp->lx;
            const char *lhs_col = NULL;
            if (vp_consume_ident_like(vp, &lhs_col) && vp_peek(vp).kind == VX_TOK_EQ) {
                (void)vp_next(vp);
                vx_ast_expr_t *val = parse_expr(vp);
                if (!val) return false;
                if (st->pipe.nstages != 1u ||
                    (st->pipe.stages[0].kind != RAW_STAGE_FILTER &&
                     st->pipe.stages[0].kind != RAW_STAGE_PK &&
                     st->pipe.stages[0].kind != RAW_STAGE_SLICE)) {
                    vp_set_err(vp, pk.line, pk.col,
                               "safety error: piped update requires preceding filter/PK/[:]");
                    return false;
                }
                st->kind          = VX_STMT_UPDATE;
                st->table_name    = st->pipe.source_table;
                st->patch.nfields = 1u;
                st->patch.fields  = (raw_field_val_t *)vp_alloc(vp, sizeof(raw_field_val_t));
                if (!st->patch.fields) return false;
                st->patch.fields[0].name  = lhs_col;
                st->patch.fields[0].value = val;
                if (st->pipe.stages[0].kind == RAW_STAGE_PK) {
                    st->has_pk_target  = true;
                    st->pk_target_expr = st->pipe.stages[0].u.pk.key;
                } else if (st->pipe.stages[0].kind == RAW_STAGE_FILTER) {
                    st->filter_target_expr = st->pipe.stages[0].u.filter.pred;
                } else {
                    st->is_full_slice = true;
                }
                return true;
            }
            vp->lx = save;

            if (!parse_projection_stage(vp, &stage)) return false;
            if (!pipe_push_disambiguated_stage(vp, st, &stage)) return false;
        } else if (next_starts_stage(pk.kind) || pk.kind == VX_TOK_PARAM ||
                   pk.kind == VX_TOK_LPAREN || pk.kind == VX_TOK_INT ||
                   pk.kind == VX_TOK_FLOAT || pk.kind == VX_TOK_STR) {
            if (!parse_projection_stage(vp, &stage)) return false;
            if (!pipe_push_disambiguated_stage(vp, st, &stage)) return false;
        } else {
            vp_set_err(vp, pk.line, pk.col, "unexpected token %s in query pipeline",
                       vx_tok_kind_name(pk.kind));
            return false;
        }
    }
    return true;
}

static bool parse_type_name(const char *s, vx_type_t *out) {
    if (strcmp(s, "i64") == 0)  { *out = VX_TYPE_I64;  return true; }
    if (strcmp(s, "u64") == 0)  { *out = VX_TYPE_U64;  return true; }
    if (strcmp(s, "f64") == 0)  { *out = VX_TYPE_F64;  return true; }
    if (strcmp(s, "bool") == 0) { *out = VX_TYPE_BOOL; return true; }
    if (strcmp(s, "str") == 0)  { *out = VX_TYPE_STR;  return true; }
    return false;
}

static bool parse_create_table(vp_ctx_t *vp, raw_stmt_t *st) {
    (void)vp_next(vp); /* consume 'table' */
    if (!vp_consume_ident_like(vp, &st->table_name)) {
        vx_tok_t t = vp_peek(vp);
        vp_set_err(vp, t.line, t.col, "expected table name after 'table'");
        return false;
    }
    vx_tok_t open_tk = vp_peek(vp);
    if (open_tk.kind != VX_TOK_LBRACE && open_tk.kind != VX_TOK_LPAREN) {
        vp_set_err(vp, open_tk.line, open_tk.col, "expected '{' or '(' for table schema");
        return false;
    }
    vx_tok_kind_t close_kind = (open_tk.kind == VX_TOK_LBRACE) ? VX_TOK_RBRACE : VX_TOK_RPAREN;
    (void)vp_next(vp);
    vp_skip_newlines(vp);

    uint32_t          cap  = 16u;
    uint32_t          n    = 0u;
    vx_ast_col_def_t *cols = (vx_ast_col_def_t *)vp_alloc(vp, cap * sizeof(*cols));
    if (!cols) return false;

    while (!vp->had_err && vp_peek(vp).kind != close_kind) {
        const char *cname = NULL;
        if (!vp_consume_ident_like(vp, &cname)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected column name in table definition");
            return false;
        }
        if (vp_peek(vp).kind == VX_TOK_COLON) {
            (void)vp_next(vp);
        }
        const char *tname = NULL;
        if (!vp_consume_ident_like(vp, &tname)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected column type for '%s'", cname);
            return false;
        }
        vx_type_t ctype;
        if (!parse_type_name(tname, &ctype)) {
            vp_set_err(vp, open_tk.line, open_tk.col, "unknown type '%s' for column '%s'",
                       tname, cname);
            return false;
        }

        vx_ast_col_def_t cd;
        memset(&cd, 0, sizeof(cd));
        cd.name = cname;
        cd.type = ctype;

        if (vp_peek(vp).kind == VX_TOK_KW_KEY) {
            (void)vp_next(vp);
            cd.is_key = true;
        }
        if (vp_peek(vp).kind == VX_TOK_ARROW) {
            (void)vp_next(vp);
            if (!vp_consume_ident_like(vp, &cd.fk_table)) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected foreign key table name after '->'");
                return false;
            }
            if (vp_peek(vp).kind == VX_TOK_DOT) {
                (void)vp_next(vp);
                if (!vp_consume_ident_like(vp, &cd.fk_col)) {
                    vx_tok_t t = vp_peek(vp);
                    vp_set_err(vp, t.line, t.col, "expected foreign key column after '.'");
                    return false;
                }
            } else {
                cd.fk_col = "id";
            }
            cd.has_fk = true;
        }
        if (!cd.is_key && vp_peek(vp).kind == VX_TOK_KW_KEY) {
            (void)vp_next(vp);
            cd.is_key = true;
        }

        if (n == cap) {
            uint32_t          ncap = cap * 2u;
            vx_ast_col_def_t *nc   = (vx_ast_col_def_t *)vp_alloc(vp, ncap * sizeof(*nc));
            if (!nc) return false;
            memcpy(nc, cols, n * sizeof(*nc));
            cols = nc;
            cap  = ncap;
        }
        cols[n++] = cd;
        vp_skip_newlines(vp);
        if (vp_peek(vp).kind == VX_TOK_COMMA) {
            (void)vp_next(vp);
            vp_skip_newlines(vp);
        } else if (vp_peek(vp).kind == close_kind) {
            break;
        } else {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected ',' or closing delimiter in table definition");
            return false;
        }
    }

    vx_tok_t cl = vp_peek(vp);
    if (cl.kind != close_kind) {
        vp_set_err(vp, cl.line, cl.col, "unclosed table definition");
        return false;
    }
    (void)vp_next(vp);
    if (n == 0u) {
        vp_set_err(vp, cl.line, cl.col, "table must define at least one column");
        return false;
    }
    st->kind      = VX_STMT_CREATE_TABLE;
    st->ddl_cols  = cols;
    st->ddl_ncols = n;
    return true;
}

static bool parse_create_index(vp_ctx_t *vp, raw_stmt_t *st, bool is_unique) {
    vx_tok_t kw = vp_next(vp);
    st->kind      = VX_STMT_CREATE_INDEX;
    st->is_unique = is_unique;

    uint32_t     cap = 8u;
    uint32_t     n   = 0u;
    const char **cols = (const char **)vp_alloc(vp, cap * sizeof(*cols));
    if (!cols) return false;

    if (vp_peek(vp).kind == VX_TOK_LPAREN) {
        /* Shorthand: index(table.col[, ...]) */
        (void)vp_next(vp);
        vp_skip_newlines(vp);
        while (!vp->had_err && vp_peek(vp).kind != VX_TOK_RPAREN) {
            const char *tpart = NULL;
            if (!vp_consume_ident_like(vp, &tpart)) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected table.col inside index(...)");
                return false;
            }
            if (vp_peek(vp).kind == VX_TOK_DOT) {
                (void)vp_next(vp);
                const char *cpart = NULL;
                if (!vp_consume_ident_like(vp, &cpart)) {
                    vx_tok_t t = vp_peek(vp);
                    vp_set_err(vp, t.line, t.col, "expected column after '%s.'", tpart);
                    return false;
                }
                if (!st->table_name) st->table_name = tpart;
                else if (strcmp(st->table_name, tpart) != 0) {
                    vp_set_err(vp, kw.line, kw.col, "index columns must belong to one table");
                    return false;
                }
                cols[n++] = cpart;
            } else if (st->table_name) {
                cols[n++] = tpart;
            } else {
                vp_set_err(vp, kw.line, kw.col, "expected table.column inside index(...)");
                return false;
            }
            if (vp_peek(vp).kind == VX_TOK_COMMA) {
                (void)vp_next(vp);
                vp_skip_newlines(vp);
                if (n == cap) {
                    uint32_t ncap = cap * 2u;
                    const char **nc = (const char **)vp_alloc(vp, ncap * sizeof(*nc));
                    if (!nc) return false;
                    memcpy(nc, cols, n * sizeof(*nc));
                    cols = nc;
                    cap  = ncap;
                }
            } else {
                break;
            }
        }
        vx_tok_t rp = vp_peek(vp);
        if (rp.kind != VX_TOK_RPAREN) {
            vp_set_err(vp, rp.line, rp.col, "expected ')' closing index definition");
            return false;
        }
        (void)vp_next(vp);
    } else {
        /* Standard: index tbl(c1, c2) */
        if (!vp_consume_ident_like(vp, &st->table_name)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected table name in index definition");
            return false;
        }
        vx_tok_t lp = vp_peek(vp);
        if (lp.kind != VX_TOK_LPAREN) {
            vp_set_err(vp, lp.line, lp.col, "expected '(' after table '%s'", st->table_name);
            return false;
        }
        (void)vp_next(vp);
        vp_skip_newlines(vp);
        while (!vp->had_err && vp_peek(vp).kind != VX_TOK_RPAREN) {
            const char *cname = NULL;
            if (!vp_consume_ident_like(vp, &cname)) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected column name in index");
                return false;
            }
            if (n == cap) {
                uint32_t ncap = cap * 2u;
                const char **nc = (const char **)vp_alloc(vp, ncap * sizeof(*nc));
                if (!nc) return false;
                memcpy(nc, cols, n * sizeof(*nc));
                cols = nc;
                cap  = ncap;
            }
            cols[n++] = cname;
            vp_skip_newlines(vp);
            if (vp_peek(vp).kind == VX_TOK_COMMA) {
                (void)vp_next(vp);
                vp_skip_newlines(vp);
            } else {
                break;
            }
        }
        vx_tok_t rp = vp_peek(vp);
        if (rp.kind != VX_TOK_RPAREN) {
            vp_set_err(vp, rp.line, rp.col, "expected ')' closing index columns");
            return false;
        }
        (void)vp_next(vp);
    }

    if (n == 0u) {
        vp_set_err(vp, kw.line, kw.col, "index must cover at least one column");
        return false;
    }
    st->idx_cols  = cols;
    st->idx_ncols = n;
    return true;
}

static bool parse_raw_stmt(vp_ctx_t *vp, raw_stmt_t *st) {
    memset(st, 0, sizeof(*st));
    if (vp_peek(vp).kind == VX_TOK_QMARK) {
        (void)vp_next(vp);
        st->explain = true;
    }

    vx_tok_t pk = vp_peek(vp);
    if (pk.kind == VX_TOK_KW_TABLES) {
        (void)vp_next(vp);
        st->kind = VX_STMT_META_TABLES;
        return true;
    }
    if (pk.kind == VX_TOK_KW_SCHEMA) {
        (void)vp_next(vp);
        st->kind = VX_STMT_META_SCHEMA;
        vx_tok_t nx = vp_peek(vp);
        if (vx_tok_is_soft_ident(nx.kind)) {
            (void)vp_consume_ident_like(vp, &st->schema_table);
        }
        return true;
    }
    if (pk.kind == VX_TOK_KW_TABLE) return parse_create_table(vp, st);
    if (pk.kind == VX_TOK_KW_INDEX) return parse_create_index(vp, st, false);
    if (pk.kind == VX_TOK_KW_UNIQUE) return parse_create_index(vp, st, true);

    if (pk.kind == VX_TOK_KW_DEL) {
        (void)vp_next(vp);
        if (vp_peek(vp).kind == VX_TOK_KW_TABLE) {
            (void)vp_next(vp);
            if (!vp_consume_ident_like(vp, &st->table_name)) {
                vx_tok_t t = vp_peek(vp);
                vp_set_err(vp, t.line, t.col, "expected table name after 'del table'");
                return false;
            }
            st->kind = VX_STMT_DROP_TABLE;
            return true;
        }
        if (!vp_consume_ident_like(vp, &st->table_name)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected table name after 'del'");
            return false;
        }
        vx_tok_t br = vp_peek(vp);
        if (br.kind != VX_TOK_LBRACK) {
            vp_set_err(vp, br.line, br.col, "safety error: 'del %s' requires [...] filter or [:]",
                       st->table_name);
            return false;
        }
        raw_stage_t target;
        bool        is_full = false;
        if (!parse_bracket_stage(vp, &target, &is_full)) return false;
        st->kind = VX_STMT_DELETE;
        if (target.kind == RAW_STAGE_PK) {
            st->has_pk_target  = true;
            st->pk_target_expr = target.u.pk.key;
        } else if (target.kind == RAW_STAGE_FILTER) {
            st->filter_target_expr = target.u.filter.pred;
        } else {
            if (!is_full) {
                vp_set_err(vp, br.line, br.col, "delete slice only supports [:]");
                return false;
            }
            st->is_full_slice = true;
        }
        return true;
    }

    const char *first_ident = NULL;
    if (!vp_consume_ident_like(vp, &first_ident)) {
        vp_set_err(vp, pk.line, pk.col, "expected statement, found %s",
                   vx_tok_kind_name(pk.kind));
        return false;
    }

    vx_tok_t after = vp_peek(vp);
    if (after.kind == VX_TOK_PLUS_EQ || after.kind == VX_TOK_PIPE_EQ) {
        (void)vp_next(vp);
        st->kind       = VX_STMT_INSERT;
        st->table_name = first_ident;
        st->is_upsert  = (after.kind == VX_TOK_PIPE_EQ);

        if (vp_peek(vp).kind == VX_TOK_LBRACK) {
            (void)vp_next(vp);
            vp_skip_newlines(vp);
            uint32_t      cap  = 8u;
            uint32_t      n    = 0u;
            raw_record_t *recs = (raw_record_t *)vp_alloc(vp, cap * sizeof(*recs));
            if (!recs) return false;
            while (!vp->had_err && vp_peek(vp).kind != VX_TOK_RBRACK) {
                if (n == cap) {
                    uint32_t      ncap = cap * 2u;
                    raw_record_t *nr   = (raw_record_t *)vp_alloc(vp, ncap * sizeof(*nr));
                    if (!nr) return false;
                    memcpy(nr, recs, n * sizeof(*nr));
                    recs = nr;
                    cap  = ncap;
                }
                if (!parse_record_obj(vp, &recs[n])) return false;
                n++;
                vp_skip_newlines(vp);
                if (vp_peek(vp).kind == VX_TOK_COMMA) {
                    (void)vp_next(vp);
                    vp_skip_newlines(vp);
                } else {
                    break;
                }
            }
            vx_tok_t rb = vp_peek(vp);
            if (rb.kind != VX_TOK_RBRACK) {
                vp_set_err(vp, rb.line, rb.col, "expected ']' closing insert batch");
                return false;
            }
            (void)vp_next(vp);
            if (n == 0u) {
                vp_set_err(vp, rb.line, rb.col, "empty record batch in insert");
                return false;
            }
            st->records  = recs;
            st->nrecords = n;
        } else {
            st->records = (raw_record_t *)vp_alloc(vp, sizeof(raw_record_t));
            if (!st->records) return false;
            if (!parse_record_obj(vp, &st->records[0])) return false;
            st->nrecords = 1u;
        }
        return true;
    }

    if (after.kind == VX_TOK_MINUS_EQ) {
        vp_set_err(vp, after.line, after.col,
                   "safety error: '%s -=' requires explicit [...] target", first_ident);
        return false;
    }

    if (after.kind == VX_TOK_EQ) {
        (void)vp_next(vp);
        if (vp_peek(vp).kind == VX_TOK_LBRACE) {
            vp_set_err(vp, after.line, after.col,
                       "safety error: unqualified update '%s = {...}' requires [...] or [:]",
                       first_ident);
            return false;
        }
        const char *rhs_src = NULL;
        if (!vp_consume_ident_like(vp, &rhs_src)) {
            vx_tok_t t = vp_peek(vp);
            vp_set_err(vp, t.line, t.col, "expected query source after '%s =' ", first_ident);
            return false;
        }
        st->bind_name = first_ident;
        return parse_pipeline_body(vp, st, rhs_src);
    }

    return parse_pipeline_body(vp, st, first_ident);
}

/* ============================================================================
 * Schema Binding & Logical Plan Lowering
 * ============================================================================ */
typedef struct bind_col {
    const char *name;
    vx_type_t   type;
    uint32_t    orig_table_id;
    uint32_t    orig_col_idx;
    const char *table_name;
} bind_col_t;

typedef struct bind_schema {
    uint32_t    ncols;
    bind_col_t  cols[64];
} bind_schema_t;

typedef struct bind_var {
    const char   *name;
    vx_lplan_t   *lplan;
    bind_schema_t schema;
} bind_var_t;

typedef struct bind_state {
    vp_ctx_t              *vp;
    const vx_catalog_t    *cat;
    vx_table_state_t     **virt_tables;
    uint32_t               n_virt;
    bind_var_t             vars[VP_MAX_VARS];
    uint32_t               n_vars;
} bind_state_t;

static const vx_table_state_t *bs_find_table(const bind_state_t *bs, const char *name) {
    for (uint32_t i = 0u; i < bs->n_virt; ++i) {
        if (bs->virt_tables[i] && strcmp(bs->virt_tables[i]->name, name) == 0) {
            return bs->virt_tables[i];
        }
    }
    return vx_catalog_find_table_by_name(bs->cat, name, NULL);
}

static const bind_var_t *bs_find_var(const bind_state_t *bs, const char *name) {
    for (uint32_t i = 0u; i < bs->n_vars; ++i) {
        if (strcmp(bs->vars[i].name, name) == 0) return &bs->vars[i];
    }
    return NULL;
}

static bool bs_resolve_col(vp_ctx_t *vp, const bind_schema_t *sch,
                           const char *tbl_part, const char *col_part,
                           uint32_t *out_idx) {
    int matches = 0;
    uint32_t last_idx = 0u;
    for (uint32_t i = 0u; i < sch->ncols; ++i) {
        if (strcmp(sch->cols[i].name, col_part) != 0) continue;
        if (tbl_part && (!sch->cols[i].table_name || strcmp(sch->cols[i].table_name, tbl_part) != 0)) {
            continue;
        }
        last_idx = i;
        matches++;
    }
    if (matches == 0) {
        if (tbl_part) vp_set_err(vp, 0u, 0u, "unknown column '%s.%s'", tbl_part, col_part);
        else vp_set_err(vp, 0u, 0u, "unknown column '%s'", col_part);
        return false;
    }
    if (matches > 1 && !tbl_part) {
        vp_set_err(vp, 0u, 0u, "ambiguous column '%s'; qualify with table.%s", col_part, col_part);
        return false;
    }
    *out_idx = last_idx;
    return true;
}

static const vx_param_t *vp_find_param(vp_ctx_t *vp, const char *name) {
    for (uint32_t i = 0u; i < vp->nparams; ++i) {
        if (vp->params[i].name && strcmp(vp->params[i].name, name) == 0) {
            return &vp->params[i];
        }
    }
    vp_set_err(vp, 0u, 0u, "unbound query parameter '$%s'", name);
    return NULL;
}

static bool val_to_f64(const vx_val_t *v, double *out) {
    if (v->is_null) return false;
    switch (v->type) {
    case VX_TYPE_I64: *out = (double)v->v.i64; return true;
    case VX_TYPE_U64: *out = (double)v->v.u64; return true;
    case VX_TYPE_F64: *out = v->v.f64;         return true;
    default:          return false;
    }
}

static bool coerce_lit_to_col(vp_ctx_t *vp, const vx_val_t *src, vx_type_t target_type,
                              vx_lit_val_t *out_lit, int *out_const_cmp_dir) {
    /* out_const_cmp_dir: 0 = normal coerced; -1 = signed val < 0 compared against u64 */
    if (out_const_cmp_dir) *out_const_cmp_dir = 0;
    if (src->is_null) return false;

    memset(out_lit, 0, sizeof(*out_lit));
    out_lit->type = target_type;

    switch (target_type) {
    case VX_TYPE_I64:
        if (src->type == VX_TYPE_I64) { out_lit->v.i64 = src->v.i64; return true; }
        if (src->type == VX_TYPE_U64 && src->v.u64 <= (uint64_t)INT64_MAX) {
            out_lit->v.i64 = (int64_t)src->v.u64;
            return true;
        }
        break;
    case VX_TYPE_U64:
        if (src->type == VX_TYPE_U64) { out_lit->v.u64 = src->v.u64; return true; }
        if (src->type == VX_TYPE_I64) {
            if (src->v.i64 >= 0) { out_lit->v.u64 = (uint64_t)src->v.i64; return true; }
            if (out_const_cmp_dir) { *out_const_cmp_dir = -1; return true; }
        }
        break;
    case VX_TYPE_F64:
        if (val_to_f64(src, &out_lit->v.f64)) return true;
        break;
    case VX_TYPE_BOOL:
        if (src->type == VX_TYPE_BOOL) { out_lit->v.b = src->v.b ? 1u : 0u; return true; }
        if (src->type == VX_TYPE_I64 && (src->v.i64 == 0 || src->v.i64 == 1)) {
            out_lit->v.b = (uint8_t)src->v.i64;
            return true;
        }
        break;
    case VX_TYPE_STR:
        if (src->type == VX_TYPE_STR) {
            out_lit->v.str.bytes = (const uint8_t *)src->v.str.ptr;
            out_lit->v.str.len   = src->v.str.len;
            return true;
        }
        break;
    }
    vp_set_err(vp, 0u, 0u, "type mismatch comparing column against literal");
    return false;
}

static bool coerce_val_for_insert(vp_ctx_t *vp, const vx_val_t *src, vx_type_t target,
                                  vx_val_t *dst) {
    if (src->is_null) {
        memset(dst, 0, sizeof(*dst));
        dst->type    = target;
        dst->is_null = true;
        return true;
    }
    memset(dst, 0, sizeof(*dst));
    dst->type = target;
    switch (target) {
    case VX_TYPE_I64:
        if (src->type == VX_TYPE_I64) { dst->v.i64 = src->v.i64; return true; }
        if (src->type == VX_TYPE_U64 && src->v.u64 <= (uint64_t)INT64_MAX) {
            dst->v.i64 = (int64_t)src->v.u64;
            return true;
        }
        break;
    case VX_TYPE_U64:
        if (src->type == VX_TYPE_U64) { dst->v.u64 = src->v.u64; return true; }
        if (src->type == VX_TYPE_I64 && src->v.i64 >= 0) {
            dst->v.u64 = (uint64_t)src->v.i64;
            return true;
        }
        break;
    case VX_TYPE_F64:
        if (val_to_f64(src, &dst->v.f64)) return true;
        break;
    case VX_TYPE_BOOL:
        if (src->type == VX_TYPE_BOOL) { dst->v.b = src->v.b; return true; }
        if (src->type == VX_TYPE_I64 && (src->v.i64 == 0 || src->v.i64 == 1)) {
            dst->v.b = (src->v.i64 != 0);
            return true;
        }
        break;
    case VX_TYPE_STR:
        if (src->type == VX_TYPE_STR) {
            dst->v.str = src->v.str;
            return true;
        }
        break;
    }
    vp_set_err(vp, 0u, 0u, "incompatible value type for column");
    return false;
}

static bool resolve_builtin_meta(const char *fn, uint32_t nargs, const vx_ast_expr_t *const *args,
                                 vx_builtin_id_t *out_id, vx_type_t *out_ret) {
    if (strcmp(fn, "len") == 0 && nargs == 1u) {
        *out_id  = VX_FN_LEN;
        *out_ret = VX_TYPE_I64;
        return args[0]->val_type == VX_TYPE_STR;
    }
    if (strcmp(fn, "lower") == 0 && nargs == 1u) {
        *out_id  = VX_FN_LOWER;
        *out_ret = VX_TYPE_STR;
        return args[0]->val_type == VX_TYPE_STR;
    }
    if (strcmp(fn, "upper") == 0 && nargs == 1u) {
        *out_id  = VX_FN_UPPER;
        *out_ret = VX_TYPE_STR;
        return args[0]->val_type == VX_TYPE_STR;
    }
    if (strcmp(fn, "startswith") == 0 && nargs == 2u) {
        *out_id  = VX_FN_STARTSWITH;
        *out_ret = VX_TYPE_BOOL;
        return args[0]->val_type == VX_TYPE_STR && args[1]->val_type == VX_TYPE_STR;
    }
    if (strcmp(fn, "contains") == 0 && nargs == 2u) {
        *out_id  = VX_FN_CONTAINS;
        *out_ret = VX_TYPE_BOOL;
        return args[0]->val_type == VX_TYPE_STR && args[1]->val_type == VX_TYPE_STR;
    }
    if (strcmp(fn, "coalesce") == 0 && nargs >= 2u && nargs <= 4u) {
        *out_id  = VX_FN_COALESCE;
        *out_ret = args[0]->val_type;
        if (args[0]->kind == VX_AEXPR_NULL) {
            for (uint32_t i = 1u; i < nargs; ++i) {
                if (args[i]->kind != VX_AEXPR_NULL) { *out_ret = args[i]->val_type; break; }
            }
        }
        return true;
    }
    if (strcmp(fn, "abs") == 0 && nargs == 1u) {
        *out_id  = VX_FN_ABS;
        *out_ret = args[0]->val_type;
        return args[0]->val_type == VX_TYPE_I64 || args[0]->val_type == VX_TYPE_U64 ||
               args[0]->val_type == VX_TYPE_F64;
    }
    if (strcmp(fn, "round") == 0 && (nargs == 1u || nargs == 2u)) {
        *out_id  = VX_FN_ROUND;
        *out_ret = VX_TYPE_F64;
        return args[0]->val_type == VX_TYPE_I64 || args[0]->val_type == VX_TYPE_U64 ||
               args[0]->val_type == VX_TYPE_F64;
    }
    return false;
}

static bool bind_expr(vp_ctx_t *vp, const bind_schema_t *sch, vx_ast_expr_t *e,
                      vx_colmask_t *out_cols) {
    if (!e || vp->had_err) return false;
    if (e->is_const) return true;
    switch (e->kind) {
    case VX_AEXPR_INT:
        e->val_type         = VX_TYPE_I64;
        e->is_const         = true;
        e->const_val.type   = VX_TYPE_I64;
        e->const_val.v.i64  = e->u.i64;
        return true;
    case VX_AEXPR_FLOAT:
        e->val_type         = VX_TYPE_F64;
        e->is_const         = true;
        e->const_val.type   = VX_TYPE_F64;
        e->const_val.v.f64  = e->u.f64;
        return true;
    case VX_AEXPR_STR:
        e->val_type              = VX_TYPE_STR;
        e->is_const              = true;
        e->const_val.type        = VX_TYPE_STR;
        e->const_val.v.str.ptr   = e->u.str.ptr;
        e->const_val.v.str.len   = e->u.str.len;
        return true;
    case VX_AEXPR_BOOL:
        e->val_type       = VX_TYPE_BOOL;
        e->is_const       = true;
        e->const_val.type = VX_TYPE_BOOL;
        e->const_val.v.b  = e->u.b;
        return true;
    case VX_AEXPR_NULL:
        e->val_type          = VX_TYPE_I64;
        e->is_const          = true;
        e->const_val.is_null = true;
        return true;
    case VX_AEXPR_PARAM: {
        const vx_param_t *p = vp_find_param(vp, e->u.param_name);
        if (!p) return false;
        e->is_const  = true;
        e->const_val = p->val;
        e->val_type  = p->val.type;
        if (p->val.is_null) {
            e->kind = VX_AEXPR_NULL;
        } else {
            switch (p->val.type) {
            case VX_TYPE_I64:  e->kind = VX_AEXPR_INT;   e->u.i64 = p->val.v.i64; break;
            case VX_TYPE_U64:  e->kind = VX_AEXPR_INT;   break; /* const_val holds exact u64 */
            case VX_TYPE_F64:  e->kind = VX_AEXPR_FLOAT; e->u.f64 = p->val.v.f64; break;
            case VX_TYPE_BOOL: e->kind = VX_AEXPR_BOOL;  e->u.b   = p->val.v.b;   break;
            case VX_TYPE_STR:
                e->kind      = VX_AEXPR_STR;
                e->u.str.ptr = vp_strdup_n(vp, p->val.v.str.ptr,
                                           p->val.v.str.len > 0 ? (size_t)p->val.v.str.len : 0u);
                e->u.str.len = p->val.v.str.len;
                if (!e->u.str.ptr) return false;
                e->const_val.v.str.ptr = e->u.str.ptr;
                break;
            }
        }
        return true;
    }
    case VX_AEXPR_IDENT: {
        if (!sch) {
            vp_set_err(vp, 0u, 0u, "column '%s' not valid in constant expression",
                       e->u.ident.parts[0]);
            return false;
        }
        uint32_t cidx = 0u;
        if (!bs_resolve_col(vp, sch,
                            e->u.ident.nparts == 2u ? e->u.ident.parts[0] : NULL,
                            e->u.ident.nparts == 2u ? e->u.ident.parts[1] : e->u.ident.parts[0],
                            &cidx)) {
            return false;
        }
        e->is_bound      = true;
        e->bound_col_idx = cidx;
        e->orig_table_id = sch->cols[cidx].orig_table_id;
        e->orig_col_idx  = sch->cols[cidx].orig_col_idx;
        e->val_type      = sch->cols[cidx].type;
        if (out_cols) vx_cm_set(out_cols, cidx);
        return true;
    }
    case VX_AEXPR_IS_NULL:
    case VX_AEXPR_IS_NOT_NULL:
        if (!bind_expr(vp, sch, e->u.unary.operand, out_cols)) return false;
        e->val_type = VX_TYPE_BOOL;
        if (e->u.unary.operand->is_const) {
            e->is_const         = true;
            e->const_val.type   = VX_TYPE_BOOL;
            e->const_val.v.b    = (e->kind == VX_AEXPR_IS_NULL)
                                      ? e->u.unary.operand->const_val.is_null
                                      : !e->u.unary.operand->const_val.is_null;
        }
        return true;
    case VX_AEXPR_UNARY:
        if (!bind_expr(vp, sch, e->u.unary.operand, out_cols)) return false;
        if (e->u.unary.op == VX_AUNOP_NEG) {
            if (e->u.unary.operand->val_type != VX_TYPE_I64 &&
                e->u.unary.operand->val_type != VX_TYPE_F64 &&
                e->u.unary.operand->val_type != VX_TYPE_U64) {
                vp_set_err(vp, 0u, 0u, "unary '-' requires numeric operand");
                return false;
            }
            e->val_type = (e->u.unary.operand->val_type == VX_TYPE_U64)
                              ? VX_TYPE_I64 : e->u.unary.operand->val_type;
        } else {
            e->val_type = VX_TYPE_BOOL;
            if (e->u.unary.operand->is_const) {
                e->is_const       = true;
                e->const_val.type = VX_TYPE_BOOL;
                e->const_val.v.b  = !e->u.unary.operand->const_val.v.b;
            }
        }
        return true;
    case VX_AEXPR_LIST:
        for (uint32_t i = 0u; i < e->u.list.nitems; ++i) {
            if (!bind_expr(vp, sch, e->u.list.items[i], out_cols)) return false;
        }
        e->val_type = VX_TYPE_BOOL;
        return true;
    case VX_AEXPR_CALL:
        for (uint32_t i = 0u; i < e->u.call.nargs; ++i) {
            if (!bind_expr(vp, sch, e->u.call.args[i], out_cols)) return false;
        }
        if (resolve_builtin_meta(e->u.call.fn_name, e->u.call.nargs,
                                 (const vx_ast_expr_t *const *)e->u.call.args,
                                 &e->u.call.builtin_id, &e->val_type)) {
            e->u.call.has_builtin = true;
            return true;
        }
        vp_set_err(vp, 0u, 0u, "unknown function '%s' or invalid arguments", e->u.call.fn_name);
        return false;
    case VX_AEXPR_BINARY: {
        vx_ast_expr_t *l = e->u.binary.lhs;
        vx_ast_expr_t *r = e->u.binary.rhs;
        if (!bind_expr(vp, sch, l, out_cols) || !bind_expr(vp, sch, r, out_cols)) return false;
        switch (e->u.binary.op) {
        case VX_ABINOP_MUL:
        case VX_ABINOP_DIV:
        case VX_ABINOP_MOD:
        case VX_ABINOP_ADD:
        case VX_ABINOP_SUB: {
            bool lf = (l->val_type == VX_TYPE_F64);
            bool rf = (r->val_type == VX_TYPE_F64);
            bool ln = lf || l->val_type == VX_TYPE_I64 || l->val_type == VX_TYPE_U64;
            bool rn = rf || r->val_type == VX_TYPE_I64 || r->val_type == VX_TYPE_U64;
            if (!ln || !rn) {
                vp_set_err(vp, 0u, 0u, "arithmetic requires numeric operands");
                return false;
            }
            if (lf || rf || e->u.binary.op == VX_ABINOP_DIV) e->val_type = VX_TYPE_F64;
            else if (l->val_type == VX_TYPE_U64 && r->val_type == VX_TYPE_U64) e->val_type = VX_TYPE_U64;
            else e->val_type = VX_TYPE_I64;

            if (l->is_const && r->is_const && !l->const_val.is_null && !r->const_val.is_null) {
                e->is_const       = true;
                e->const_val.type = e->val_type;
                if (e->val_type == VX_TYPE_F64) {
                    double lv = 0.0, rv = 0.0;
                    val_to_f64(&l->const_val, &lv);
                    val_to_f64(&r->const_val, &rv);
                    if (e->u.binary.op == VX_ABINOP_DIV && rv == 0.0) {
                        vp_set_err(vp, 0u, 0u, "division by zero");
                        return false;
                    }
                    e->const_val.v.f64 =
                        (e->u.binary.op == VX_ABINOP_MUL) ? (lv * rv) :
                        (e->u.binary.op == VX_ABINOP_DIV) ? (lv / rv) :
                        (e->u.binary.op == VX_ABINOP_MOD) ? fmod(lv, rv) :
                        (e->u.binary.op == VX_ABINOP_ADD) ? (lv + rv) : (lv - rv);
                    e->u.f64 = e->const_val.v.f64;
                } else {
                    int64_t lv = (l->const_val.type == VX_TYPE_U64) ? (int64_t)l->const_val.v.u64 : l->const_val.v.i64;
                    int64_t rv = (r->const_val.type == VX_TYPE_U64) ? (int64_t)r->const_val.v.u64 : r->const_val.v.i64;
                    if (e->u.binary.op == VX_ABINOP_MOD && rv == 0) {
                        vp_set_err(vp, 0u, 0u, "modulo by zero");
                        return false;
                    }
                    int64_t ans = (e->u.binary.op == VX_ABINOP_MUL) ? (lv * rv) :
                                  (e->u.binary.op == VX_ABINOP_MOD) ? (lv % rv) :
                                  (e->u.binary.op == VX_ABINOP_ADD) ? (lv + rv) : (lv - rv);
                    if (e->val_type == VX_TYPE_U64) e->const_val.v.u64 = (uint64_t)ans;
                    else e->const_val.v.i64 = ans;
                }
            }
            return true;
        }
        case VX_ABINOP_IN:
            if (r->kind != VX_AEXPR_LIST) {
                vp_set_err(vp, 0u, 0u, "'in' requires [...] list on right side");
                return false;
            }
            e->val_type = VX_TYPE_BOOL;
            return true;
        case VX_ABINOP_AND:
        case VX_ABINOP_OR:
            e->val_type = VX_TYPE_BOOL;
            if (l->is_const && r->is_const) {
                e->is_const       = true;
                e->const_val.type = VX_TYPE_BOOL;
                e->const_val.v.b  = (e->u.binary.op == VX_ABINOP_AND)
                                        ? (l->const_val.v.b && r->const_val.v.b)
                                        : (l->const_val.v.b || r->const_val.v.b);
            }
            return true;
        default: /* comparison */
            if (e->u.binary.op == VX_ABINOP_EQ || e->u.binary.op == VX_ABINOP_NE) {
                bool is_eq = (e->u.binary.op == VX_ABINOP_EQ);
                if (l->kind == VX_AEXPR_NULL && r->kind == VX_AEXPR_NULL) {
                    e->val_type       = VX_TYPE_BOOL;
                    e->is_const       = true;
                    e->const_val.type = VX_TYPE_BOOL;
                    e->const_val.v.b  = is_eq;
                    return true;
                }
                if (l->kind == VX_AEXPR_NULL || r->kind == VX_AEXPR_NULL) {
                    vx_ast_expr_t *opnd = (l->kind == VX_AEXPR_NULL) ? r : l;
                    e->kind            = is_eq ? VX_AEXPR_IS_NULL : VX_AEXPR_IS_NOT_NULL;
                    e->u.unary.operand = opnd;
                    e->val_type        = VX_TYPE_BOOL;
                    if (opnd->is_const) {
                        e->is_const       = true;
                        e->const_val.type = VX_TYPE_BOOL;
                        e->const_val.v.b  = is_eq ? opnd->const_val.is_null : !opnd->const_val.is_null;
                    }
                    return true;
                }
            }
            e->val_type = VX_TYPE_BOOL;
            return true;
        }
    }
    }
    return false;
}

static vx_cmp_op_t abinop_to_cmp(vx_abinop_kind_t op) {
    switch (op) {
    case VX_ABINOP_EQ: return VX_CMP_EQ;
    case VX_ABINOP_NE: return VX_CMP_NE;
    case VX_ABINOP_LT: return VX_CMP_LT;
    case VX_ABINOP_LE: return VX_CMP_LE;
    case VX_ABINOP_GT: return VX_CMP_GT;
    case VX_ABINOP_GE: return VX_CMP_GE;
    default:           return VX_CMP_EQ;
    }
}

static vx_cmp_op_t flip_cmp_op(vx_cmp_op_t op) {
    switch (op) {
    case VX_CMP_LT: return VX_CMP_GT;
    case VX_CMP_LE: return VX_CMP_GE;
    case VX_CMP_GT: return VX_CMP_LT;
    case VX_CMP_GE: return VX_CMP_LE;
    default:        return op;
    }
}

static void collect_conjuncts(vp_ctx_t *vp, vx_ast_expr_t *e,
                              vx_ast_expr_t ***arr, uint32_t *n, uint32_t *cap) {
    if (!e || vp->had_err) return;
    if (e->kind == VX_AEXPR_BINARY && e->u.binary.op == VX_ABINOP_AND) {
        collect_conjuncts(vp, e->u.binary.lhs, arr, n, cap);
        collect_conjuncts(vp, e->u.binary.rhs, arr, n, cap);
        return;
    }
    if (*n == *cap) {
        uint32_t ncap = (*cap) ? (*cap) * 2u : 8u;
        vx_ast_expr_t **na = (vx_ast_expr_t **)vp_alloc(vp, ncap * sizeof(*na));
        if (!na) return;
        if (*n > 0u) memcpy(na, *arr, (*n) * sizeof(*na));
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*n)++] = e;
}

static bool expr_to_lpred(vp_ctx_t *vp, const bind_schema_t *sch, vx_ast_expr_t *e,
                          vx_lpred_t *out_p) {
    memset(out_p, 0, sizeof(*out_p));
    vx_colmask_t cols;
    vx_cm_clear(&cols);
    if (!bind_expr(vp, sch, e, &cols)) return false;

    out_p->cols_used = cols;
    out_p->expr_ast  = e;

    if (e->is_const) {
        out_p->kind      = VX_PRED_CONST_BOOL;
        out_p->const_val = !e->const_val.is_null && e->const_val.v.b;
        return true;
    }

    if (e->kind == VX_AEXPR_IDENT && e->val_type == VX_TYPE_BOOL) {
        out_p->kind          = VX_PRED_CMP_LIT;
        out_p->op            = VX_CMP_EQ;
        out_p->col_idx       = e->bound_col_idx;
        out_p->lit.type      = VX_TYPE_BOOL;
        out_p->lit.v.b       = 1u;
        return true;
    }

    if (e->kind == VX_AEXPR_UNARY && e->u.unary.op == VX_AUNOP_NOT &&
        e->u.unary.operand->kind == VX_AEXPR_IDENT &&
        e->u.unary.operand->val_type == VX_TYPE_BOOL) {
        out_p->kind    = VX_PRED_CMP_LIT;
        out_p->op      = VX_CMP_EQ;
        out_p->col_idx = e->u.unary.operand->bound_col_idx;
        out_p->lit.type = VX_TYPE_BOOL;
        out_p->lit.v.b = 0u;
        return true;
    }

    if (e->kind == VX_AEXPR_IS_NULL && e->u.unary.operand->kind == VX_AEXPR_IDENT) {
        out_p->kind    = VX_PRED_IS_NULL;
        out_p->col_idx = e->u.unary.operand->bound_col_idx;
        return true;
    }
    if (e->kind == VX_AEXPR_IS_NOT_NULL && e->u.unary.operand->kind == VX_AEXPR_IDENT) {
        out_p->kind    = VX_PRED_IS_NOTNULL;
        out_p->col_idx = e->u.unary.operand->bound_col_idx;
        return true;
    }

    if (e->kind == VX_AEXPR_BINARY &&
        e->u.binary.op >= VX_ABINOP_EQ && e->u.binary.op <= VX_ABINOP_GE) {
        vx_ast_expr_t *l = e->u.binary.lhs;
        vx_ast_expr_t *r = e->u.binary.rhs;
        vx_cmp_op_t    cmp = abinop_to_cmp(e->u.binary.op);

        if (l->kind == VX_AEXPR_IDENT && r->kind == VX_AEXPR_NULL) {
            if (cmp == VX_CMP_EQ) { out_p->kind = VX_PRED_IS_NULL;    out_p->col_idx = l->bound_col_idx; return true; }
            if (cmp == VX_CMP_NE) { out_p->kind = VX_PRED_IS_NOTNULL; out_p->col_idx = l->bound_col_idx; return true; }
            out_p->kind = VX_PRED_CONST_BOOL; out_p->const_val = false; return true;
        }
        if (r->kind == VX_AEXPR_IDENT && l->kind == VX_AEXPR_NULL) {
            if (cmp == VX_CMP_EQ) { out_p->kind = VX_PRED_IS_NULL;    out_p->col_idx = r->bound_col_idx; return true; }
            if (cmp == VX_CMP_NE) { out_p->kind = VX_PRED_IS_NOTNULL; out_p->col_idx = r->bound_col_idx; return true; }
            out_p->kind = VX_PRED_CONST_BOOL; out_p->const_val = false; return true;
        }

        vx_ast_expr_t *col_e = NULL;
        vx_ast_expr_t *lit_e = NULL;
        if (l->kind == VX_AEXPR_IDENT && r->is_const) {
            col_e = l; lit_e = r;
        } else if (r->kind == VX_AEXPR_IDENT && l->is_const) {
            col_e = r; lit_e = l; cmp = flip_cmp_op(cmp);
        }

        if (col_e && lit_e && !lit_e->const_val.is_null) {
            vx_lit_val_t coerced;
            int          neg_u64 = 0;
            if (!coerce_lit_to_col(vp, &lit_e->const_val, col_e->val_type, &coerced, &neg_u64)) {
                return false;
            }
            if (neg_u64 < 0) {
                /* u64 column compared against negative constant */
                out_p->kind = VX_PRED_CONST_BOOL;
                out_p->const_val = (cmp == VX_CMP_NE || cmp == VX_CMP_GT || cmp == VX_CMP_GE);
                return true;
            }
            out_p->kind    = VX_PRED_CMP_LIT;
            out_p->op      = cmp;
            out_p->col_idx = col_e->bound_col_idx;
            out_p->lit     = coerced;
            return true;
        }
    }

    out_p->kind = VX_PRED_GENERAL;
    return true;
}

static bool build_filter_lplan(vp_ctx_t *vp, vx_lplan_t *child, const bind_schema_t *sch,
                               vx_ast_expr_t *pred_expr, vx_lplan_t **out_lp) {
    vx_ast_expr_t **conjs = NULL;
    uint32_t        nc = 0u, cap = 0u;
    collect_conjuncts(vp, pred_expr, &conjs, &nc, &cap);
    if (vp->had_err || nc == 0u) return false;

    vx_lpred_t *preds = (vx_lpred_t *)vp_alloc(vp, nc * sizeof(*preds));
    if (!preds) return false;
    for (uint32_t i = 0u; i < nc; ++i) {
        if (!expr_to_lpred(vp, sch, conjs[i], &preds[i])) return false;
    }

    vx_lfilter_cfg_t *fc = (vx_lfilter_cfg_t *)vp_alloc(vp, sizeof(*fc));
    vx_lplan_t       *lp = (vx_lplan_t *)vp_alloc(vp, sizeof(*lp));
    if (!fc || !lp) return false;
    fc->preds   = preds;
    fc->n_preds = nc;

    lp->kind     = VX_LOP_FILTER;
    lp->left     = child;
    lp->node_cfg = fc;
    *out_lp      = lp;
    return true;
}

static bool bind_pipeline(bind_state_t *bs, const raw_query_pipe_t *pipe,
                          vx_lplan_t **out_lp, bind_schema_t *out_sch) {
    vp_ctx_t *vp = bs->vp;
    vx_lplan_t *cur_lp = NULL;
    bind_schema_t cur_sch;
    memset(&cur_sch, 0, sizeof(cur_sch));

    const bind_var_t *bv = bs_find_var(bs, pipe->source_table);
    if (bv) {
        cur_lp  = bv->lplan;
        cur_sch = bv->schema;
    } else {
        const vx_table_state_t *ts = bs_find_table(bs, pipe->source_table);
        if (!ts) {
            vp_set_err(vp, 0u, 0u, "unknown table '%s'", pipe->source_table);
            return false;
        }
        if (ts->ncols > 64u) {
            vp_set_err(vp, 0u, 0u, "table '%s' exceeds max 64 columns", ts->name);
            return false;
        }
        vx_lscan_cfg_t *sc = (vx_lscan_cfg_t *)vp_alloc(vp, sizeof(*sc));
        vx_lplan_t     *lp = (vx_lplan_t *)vp_alloc(vp, sizeof(*lp));
        if (!sc || !lp) return false;
        sc->table_id    = ts->table_id;
        sc->table_name  = vp_strdup(vp, ts->name);
        sc->table_ncols = ts->ncols;
        if (!sc->table_name) return false;

        lp->kind     = VX_LOP_SCAN;
        lp->node_cfg = sc;
        cur_lp       = lp;

        cur_sch.ncols = ts->ncols;
        for (uint32_t c = 0u; c < ts->ncols; ++c) {
            cur_sch.cols[c].name          = ts->col_names[c];
            cur_sch.cols[c].type          = ts->col_types[c];
            cur_sch.cols[c].orig_table_id = ts->table_id;
            cur_sch.cols[c].orig_col_idx  = c;
            cur_sch.cols[c].table_name    = ts->name;
        }
    }

    for (uint32_t si = 0u; si < pipe->nstages; ++si) {
        const raw_stage_t *st = &pipe->stages[si];
        switch (st->kind) {
        case RAW_STAGE_PK: {
            if (cur_lp->kind != VX_LOP_SCAN) {
                vp_set_err(vp, 0u, 0u, "point key lookup '[key]' must directly follow a table");
                return false;
            }
            const vx_table_state_t *ts = bs_find_table(bs, pipe->source_table);
            if (!ts || ts->pk_col_idx == UINT32_MAX) {
                vp_set_err(vp, 0u, 0u, "table '%s' has no key column for point lookup",
                           pipe->source_table);
                return false;
            }
            vx_ast_expr_t *k = st->u.pk.key;
            if (!bind_expr(vp, NULL, k, NULL)) return false;

            vx_ast_expr_t *eq_e = new_expr(vp, VX_AEXPR_BINARY);
            vx_ast_expr_t *id_e = new_expr(vp, VX_AEXPR_IDENT);
            if (!eq_e || !id_e) return false;
            id_e->is_bound       = true;
            id_e->bound_col_idx  = ts->pk_col_idx;
            id_e->orig_table_id  = ts->table_id;
            id_e->orig_col_idx   = ts->pk_col_idx;
            id_e->val_type       = ts->col_types[ts->pk_col_idx];
            id_e->u.ident.nparts = 1u;
            id_e->u.ident.parts[0] = ts->col_names[ts->pk_col_idx];

            eq_e->u.binary.op  = VX_ABINOP_EQ;
            eq_e->u.binary.lhs = id_e;
            eq_e->u.binary.rhs = k;
            if (!build_filter_lplan(vp, cur_lp, &cur_sch, eq_e, &cur_lp)) return false;
            break;
        }
        case RAW_STAGE_FILTER:
            if (!build_filter_lplan(vp, cur_lp, &cur_sch, st->u.filter.pred, &cur_lp)) {
                return false;
            }
            break;
        case RAW_STAGE_SLICE: {
            if (!st->u.slice.has_start && !st->u.slice.has_stop) {
                break; /* [:] no-op in queries */
            }
            uint64_t off = st->u.slice.has_start ? (uint64_t)st->u.slice.start : 0ULL;
            bool     hl  = st->u.slice.has_stop;
            uint64_t lim = 0ULL;
            if (hl) {
                uint64_t stop_u = (uint64_t)st->u.slice.stop;
                lim = (stop_u > off) ? (stop_u - off) : 0ULL;
            }

            /* Fuse skip N | take M into single SLICE so planner can emit TopK */
            if (st->u.slice.is_limit_only && cur_lp->kind == VX_LOP_SLICE) {
                vx_lslice_cfg_t *prev_sl = (vx_lslice_cfg_t *)cur_lp->node_cfg;
                if (prev_sl && !prev_sl->has_limit) {
                    prev_sl->has_limit = true;
                    prev_sl->limit     = lim;
                    break;
                }
            }
            vx_lslice_cfg_t *sl = (vx_lslice_cfg_t *)vp_alloc(vp, sizeof(*sl));
            vx_lplan_t      *lp = (vx_lplan_t *)vp_alloc(vp, sizeof(*lp));
            if (!sl || !lp) return false;
            sl->offset    = off;
            sl->limit     = lim;
            sl->has_limit = hl;

            lp->kind     = VX_LOP_SLICE;
            lp->left     = cur_lp;
            lp->node_cfg = sl;
            cur_lp       = lp;
            break;
        }
        case RAW_STAGE_JOIN: {
            if (st->u.join.join_kind == 255u) {
                vp_set_err(vp, 0u, 0u, "full outer join (++) not supported in V2 pipeline");
                return false;
            }
            const vx_table_state_t *rtbl = bs_find_table(bs, st->u.join.right_table);
            if (!rtbl) {
                vp_set_err(vp, 0u, 0u, "unknown join table '%s'", st->u.join.right_table);
                return false;
            }
            if (cur_sch.ncols + rtbl->ncols > 64u) {
                vp_set_err(vp, 0u, 0u, "joined schema exceeds max 64 columns");
                return false;
            }

            bind_schema_t rsch;
            memset(&rsch, 0, sizeof(rsch));
            rsch.ncols = rtbl->ncols;
            for (uint32_t c = 0u; c < rtbl->ncols; ++c) {
                rsch.cols[c].name          = rtbl->col_names[c];
                rsch.cols[c].type          = rtbl->col_types[c];
                rsch.cols[c].orig_table_id = rtbl->table_id;
                rsch.cols[c].orig_col_idx  = c;
                rsch.cols[c].table_name    = rtbl->name;
            }

            uint32_t lk_idx = 0u, rk_idx = 0u;
            bool resolved = false;
            if (st->u.join.has_on) {
                const raw_ident_ref_t *lref = &st->u.join.lhs;
                const raw_ident_ref_t *rref = &st->u.join.rhs;
                const char *l_tp = (lref->nparts == 2u) ? lref->parts[0] : NULL;
                const char *l_cp = (lref->nparts == 2u) ? lref->parts[1] : lref->parts[0];
                const char *r_tp = (rref->nparts == 2u) ? rref->parts[0] : NULL;
                const char *r_cp = (rref->nparts == 2u) ? rref->parts[1] : rref->parts[0];

                if (l_tp && strcmp(l_tp, rtbl->name) == 0 && r_tp && strcmp(r_tp, rtbl->name) != 0) {
                    /* User wrote right.col == left.col -> swap */
                    const char *tmp_t = l_tp; const char *tmp_c = l_cp;
                    l_tp = r_tp; l_cp = r_cp; r_tp = tmp_t; r_cp = tmp_c;
                }
                if (!bs_resolve_col(vp, &cur_sch, l_tp, l_cp, &lk_idx) ||
                    !bs_resolve_col(vp, &rsch, r_tp, r_cp, &rk_idx)) {
                    return false;
                }
                resolved = true;
            } else {
                /* Auto-FK resolution */
                for (uint32_t c = 0u; c < cur_sch.ncols && !resolved; ++c) {
                    const vx_table_state_t *lt = NULL;
                    if (bs->cat) {
                        for (uint32_t t = 0u; t < bs->cat->n_tables; ++t) {
                            if (bs->cat->tables[t]->table_id == cur_sch.cols[c].orig_table_id) {
                                lt = bs->cat->tables[t];
                                break;
                            }
                        }
                    }
                    if (!lt) {
                        for (uint32_t t = 0u; t < bs->n_virt; ++t) {
                            if (bs->virt_tables[t]->table_id == cur_sch.cols[c].orig_table_id) {
                                lt = bs->virt_tables[t];
                                break;
                            }
                        }
                    }
                    uint32_t oc = cur_sch.cols[c].orig_col_idx;
                    if (lt && lt->col_fks && oc < lt->ncols && lt->col_fks[oc].has_fk &&
                        strcmp(lt->col_fks[oc].fk_table, rtbl->name) == 0) {
                        if (bs_resolve_col(vp, &rsch, NULL, lt->col_fks[oc].fk_col, &rk_idx)) {
                            lk_idx   = c;
                            resolved = true;
                        }
                    }
                }
                for (uint32_t c = 0u; c < rtbl->ncols && !resolved; ++c) {
                    if (rtbl->col_fks && rtbl->col_fks[c].has_fk) {
                        uint32_t cand = 0u;
                        bool found_l  = false;
                        for (uint32_t lc = 0u; lc < cur_sch.ncols; ++lc) {
                            if (cur_sch.cols[lc].table_name &&
                                strcmp(cur_sch.cols[lc].table_name, rtbl->col_fks[c].fk_table) == 0 &&
                                strcmp(cur_sch.cols[lc].name, rtbl->col_fks[c].fk_col) == 0) {
                                cand    = lc;
                                found_l = true;
                                break;
                            }
                        }
                        if (found_l) {
                            lk_idx   = cand;
                            rk_idx   = c;
                            resolved = true;
                        }
                    }
                }
                if (!resolved) {
                    vp_set_err(vp, 0u, 0u,
                               "join with '%s' requires condition or declared foreign key",
                               rtbl->name);
                    return false;
                }
            }

            if (cur_sch.cols[lk_idx].type != rsch.cols[rk_idx].type) {
                vp_set_err(vp, 0u, 0u, "join key types do not match");
                return false;
            }

            vx_lscan_cfg_t *rsc = (vx_lscan_cfg_t *)vp_alloc(vp, sizeof(*rsc));
            vx_lplan_t     *rlp = (vx_lplan_t *)vp_alloc(vp, sizeof(*rlp));
            vx_ljoin_cfg_t *jc  = (vx_ljoin_cfg_t *)vp_alloc(vp, sizeof(*jc));
            vx_lplan_t     *jlp = (vx_lplan_t *)vp_alloc(vp, sizeof(*jlp));
            uint32_t       *lk  = (uint32_t *)vp_alloc(vp, sizeof(uint32_t));
            uint32_t       *rk  = (uint32_t *)vp_alloc(vp, sizeof(uint32_t));
            if (!rsc || !rlp || !jc || !jlp || !lk || !rk) return false;

            rsc->table_id    = rtbl->table_id;
            rsc->table_name  = vp_strdup(vp, rtbl->name);
            rsc->table_ncols = rtbl->ncols;
            if (!rsc->table_name) return false;
            rlp->kind     = VX_LOP_SCAN;
            rlp->node_cfg = rsc;

            *lk = lk_idx;
            *rk = rk_idx;
            jc->join_type   = (st->u.join.join_kind == 1u) ? VX_JOIN_LEFT : VX_JOIN_INNER;
            jc->left_ncols  = cur_sch.ncols;
            jc->right_ncols = rsch.ncols;
            jc->n_keys      = 1u;
            jc->left_keys   = lk;
            jc->right_keys  = rk;

            jlp->kind     = VX_LOP_JOIN;
            jlp->left     = cur_lp;
            jlp->right    = rlp;
            jlp->node_cfg = jc;
            cur_lp        = jlp;

            for (uint32_t c = 0u; c < rsch.ncols; ++c) {
                cur_sch.cols[cur_sch.ncols++] = rsch.cols[c];
            }
            break;
        }
        case RAW_STAGE_PROJECT: {
            uint32_t        nout   = st->u.project.nitems;
            if (nout > 64u) {
                vp_set_err(vp, 0u, 0u, "projection exceeds max 64 columns");
                return false;
            }
            vx_lproject_cfg_t *pc     = (vx_lproject_cfg_t *)vp_alloc(vp, sizeof(*pc));
            vx_lplan_t        *lp     = (vx_lplan_t *)vp_alloc(vp, sizeof(*lp));
            uint32_t          *in_map = (uint32_t *)vp_alloc(vp, nout * sizeof(uint32_t));
            const char       **names  = (const char **)vp_alloc(vp, nout * sizeof(char *));
            vx_type_t         *types  = (vx_type_t *)vp_alloc(vp, nout * sizeof(vx_type_t));
            vx_ast_expr_t    **easts  = (vx_ast_expr_t **)vp_alloc(vp, nout * sizeof(*easts));
            if (!pc || !lp || !in_map || !names || !types || !easts) return false;

            vx_cm_clear(&pc->expr_cols);
            bind_schema_t nsch;
            memset(&nsch, 0, sizeof(nsch));
            nsch.ncols = nout;

            for (uint32_t o = 0u; o < nout; ++o) {
                const raw_proj_item_t *it = &st->u.project.items[o];
                vx_colmask_t           used;
                vx_cm_clear(&used);
                if (!bind_expr(vp, &cur_sch, it->expr, &used)) return false;

                easts[o] = it->expr;
                types[o] = it->expr->val_type;
                if (it->expr->kind == VX_AEXPR_IDENT) {
                    uint32_t in_c = it->expr->bound_col_idx;
                    in_map[o]     = in_c;
                    names[o]      = it->alias ? it->alias : cur_sch.cols[in_c].name;
                    nsch.cols[o]  = cur_sch.cols[in_c];
                    nsch.cols[o].name = names[o];
                } else {
                    in_map[o]     = UINT32_MAX;
                    vx_cm_or(&pc->expr_cols, &used);
                    char fallback[32];
                    snprintf(fallback, sizeof(fallback), "col_%u", o);
                    names[o]          = it->alias ? it->alias : vp_strdup(vp, fallback);
                    if (!names[o]) return false;
                    nsch.cols[o].name = names[o];
                    nsch.cols[o].type = types[o];
                }
            }

            pc->n_out_cols = nout;
            pc->in_col_map = in_map;
            pc->out_names  = names;
            pc->out_types  = types;
            pc->exprs_ast  = easts;

            lp->kind     = VX_LOP_PROJECT;
            lp->left     = cur_lp;
            lp->node_cfg = pc;
            cur_lp       = lp;
            cur_sch      = nsch;
            break;
        }
        case RAW_STAGE_GROUP: {
            uint32_t nk = st->u.group.nkeys;
            uint32_t na = st->u.group.naggs;
            if (nk + na > 64u) {
                vp_set_err(vp, 0u, 0u, "group-by exceeds max 64 output columns");
                return false;
            }
            uint32_t *key_cols = nk ? (uint32_t *)vp_alloc(vp, nk * sizeof(uint32_t)) : NULL;
            if (nk && !key_cols) return false;

            bind_schema_t nsch;
            memset(&nsch, 0, sizeof(nsch));
            nsch.ncols = nk + na;

            for (uint32_t k = 0u; k < nk; ++k) {
                const raw_ident_ref_t *ref = &st->u.group.keys[k];
                uint32_t               kc  = 0u;
                if (!bs_resolve_col(vp, &cur_sch,
                                    ref->nparts == 2u ? ref->parts[0] : NULL,
                                    ref->nparts == 2u ? ref->parts[1] : ref->parts[0], &kc)) {
                    return false;
                }
                key_cols[k]  = kc;
                nsch.cols[k] = cur_sch.cols[kc];
            }

            vx_agg_spec_t *aggs = na ? (vx_agg_spec_t *)vp_alloc(vp, na * sizeof(*aggs)) : NULL;
            if (na && !aggs) return false;

            /* If any non-COUNT_STAR aggregate wraps a non-column expression, project first */
            bool need_pre_proj = false;
            for (uint32_t a = 0u; a < na; ++a) {
                vx_ast_expr_t *ex = st->u.group.aggs[a].expr;
                if (ex->kind != VX_AEXPR_CALL) {
                    vp_set_err(vp, 0u, 0u, "expected aggregate function in '{}' block");
                    return false;
                }
                if (strcmp(ex->u.call.fn_name, "count") != 0 && ex->u.call.nargs == 1u &&
                    ex->u.call.args[0]->kind != VX_AEXPR_IDENT) {
                    need_pre_proj = true;
                }
            }

            if (need_pre_proj) {
                uint32_t pcols = nk + na;
                if (pcols > 64u) return false;
                vx_lproject_cfg_t *pc     = (vx_lproject_cfg_t *)vp_alloc(vp, sizeof(*pc));
                vx_lplan_t        *plp    = (vx_lplan_t *)vp_alloc(vp, sizeof(*plp));
                uint32_t          *in_map = (uint32_t *)vp_alloc(vp, pcols * sizeof(uint32_t));
                const char       **pnames = (const char **)vp_alloc(vp, pcols * sizeof(char *));
                vx_type_t         *ptypes = (vx_type_t *)vp_alloc(vp, pcols * sizeof(vx_type_t));
                vx_ast_expr_t    **peasts = (vx_ast_expr_t **)vp_alloc(vp, pcols * sizeof(*peasts));
                if (!pc || !plp || !in_map || !pnames || !ptypes || !peasts) return false;
                vx_cm_clear(&pc->expr_cols);
                bind_schema_t psch;
                memset(&psch, 0, sizeof(psch));
                psch.ncols = pcols;
                for (uint32_t k = 0u; k < nk; ++k) {
                    uint32_t oc = key_cols[k];
                    in_map[k]   = oc;
                    pnames[k]   = cur_sch.cols[oc].name;
                    ptypes[k]   = cur_sch.cols[oc].type;
                    peasts[k]   = new_expr(vp, VX_AEXPR_IDENT);
                    if (!peasts[k]) return false;
                    peasts[k]->is_bound      = true;
                    peasts[k]->bound_col_idx = oc;
                    peasts[k]->val_type      = ptypes[k];
                    psch.cols[k]             = cur_sch.cols[oc];
                    key_cols[k]              = k;
                }
                for (uint32_t a = 0u; a < na; ++a) {
                    vx_ast_expr_t *ex  = st->u.group.aggs[a].expr;
                    uint32_t       oid = nk + a;
                    if (ex->u.call.nargs == 1u) {
                        vx_colmask_t u;
                        vx_cm_clear(&u);
                        if (!bind_expr(vp, &cur_sch, ex->u.call.args[0], &u)) return false;
                        vx_cm_or(&pc->expr_cols, &u);
                        in_map[oid] = (ex->u.call.args[0]->kind == VX_AEXPR_IDENT)
                                          ? ex->u.call.args[0]->bound_col_idx : UINT32_MAX;
                        ptypes[oid] = ex->u.call.args[0]->val_type;
                        peasts[oid] = ex->u.call.args[0];
                        vx_ast_expr_t *rep = new_expr(vp, VX_AEXPR_IDENT);
                        if (!rep) return false;
                        rep->is_bound       = true;
                        rep->bound_col_idx  = oid;
                        rep->val_type       = ptypes[oid];
                        ex->u.call.args[0]  = rep;
                    } else {
                        in_map[oid] = 0u;
                        ptypes[oid] = VX_TYPE_I64;
                        peasts[oid] = new_expr(vp, VX_AEXPR_INT);
                        if (!peasts[oid]) return false;
                        peasts[oid]->is_const       = true;
                        peasts[oid]->val_type       = VX_TYPE_I64;
                        peasts[oid]->const_val.type = VX_TYPE_I64;
                        peasts[oid]->const_val.v.i64 = 1;
                    }
                    pnames[oid]          = "_agg_arg";
                    psch.cols[oid].name  = "_agg_arg";
                    psch.cols[oid].type  = ptypes[oid];
                }
                pc->n_out_cols = pcols;
                pc->in_col_map = in_map;
                pc->out_names  = pnames;
                pc->out_types  = ptypes;
                pc->exprs_ast  = peasts;
                plp->kind      = VX_LOP_PROJECT;
                plp->left      = cur_lp;
                plp->node_cfg  = pc;
                cur_lp         = plp;
                cur_sch        = psch;
            }

            for (uint32_t a = 0u; a < na; ++a) {
                const raw_agg_item_t *ai = &st->u.group.aggs[a];
                const char           *fn = ai->expr->u.call.fn_name;
                vx_agg_kind_t         ak;
                if (strcmp(fn, "count") == 0 && ai->expr->u.call.nargs == 0u)      ak = VX_AGG_COUNT_STAR;
                else if (strcmp(fn, "count") == 0 && ai->expr->u.call.nargs == 1u) ak = VX_AGG_COUNT;
                else if (strcmp(fn, "sum") == 0 && ai->expr->u.call.nargs == 1u)   ak = VX_AGG_SUM;
                else if (strcmp(fn, "avg") == 0 && ai->expr->u.call.nargs == 1u)   ak = VX_AGG_AVG;
                else if (strcmp(fn, "min") == 0 && ai->expr->u.call.nargs == 1u)   ak = VX_AGG_MIN;
                else if (strcmp(fn, "max") == 0 && ai->expr->u.call.nargs == 1u)   ak = VX_AGG_MAX;
                else {
                    vp_set_err(vp, 0u, 0u, "invalid aggregate call '%s'", fn);
                    return false;
                }

                aggs[a].kind = ak;
                if (ak == VX_AGG_COUNT_STAR) {
                    aggs[a].in_type       = VX_TYPE_I64;
                    aggs[a].out_type      = VX_TYPE_I64;
                    aggs[a].batch_col_idx = 0u;
                    aggs[a].table_col_idx = UINT32_MAX;
                } else {
                    vx_ast_expr_t *arg = ai->expr->u.call.args[0];
                    if (arg->kind != VX_AEXPR_IDENT) {
                        vp_set_err(vp, 0u, 0u, "aggregate argument must reference column");
                        return false;
                    }
                    if (!arg->is_bound && !bind_expr(vp, &cur_sch, arg, NULL)) return false;
                    uint32_t ac_idx = arg->bound_col_idx;
                    vx_type_t itype = cur_sch.cols[ac_idx].type;
                    if ((ak == VX_AGG_SUM || ak == VX_AGG_AVG) &&
                        itype != VX_TYPE_I64 && itype != VX_TYPE_U64 && itype != VX_TYPE_F64) {
                        vp_set_err(vp, 0u, 0u, "'%s' requires numeric column", fn);
                        return false;
                    }
                    aggs[a].in_type       = itype;
                    aggs[a].out_type      = (ak == VX_AGG_COUNT) ? VX_TYPE_I64 :
                                            (ak == VX_AGG_AVG)   ? VX_TYPE_F64 : itype;
                    aggs[a].batch_col_idx = ac_idx;
                    aggs[a].table_col_idx = ac_idx;
                }
                nsch.cols[nk + a].name          = ai->alias ? ai->alias : fn;
                nsch.cols[nk + a].type          = aggs[a].out_type;
                nsch.cols[nk + a].orig_table_id = UINT32_MAX;
                nsch.cols[nk + a].table_name    = NULL;
            }

            vx_lagg_cfg_t *ac = (vx_lagg_cfg_t *)vp_alloc(vp, sizeof(*ac));
            vx_lplan_t    *lp = (vx_lplan_t *)vp_alloc(vp, sizeof(*lp));
            if (!ac || !lp) return false;
            ac->n_keys   = nk;
            ac->key_cols = key_cols;
            ac->n_aggs   = na;
            ac->aggs     = aggs;

            lp->kind     = VX_LOP_AGG;
            lp->left     = cur_lp;
            lp->node_cfg = ac;
            cur_lp       = lp;
            cur_sch      = nsch;
            break;
        }
        case RAW_STAGE_SORT: {
            uint32_t         nk   = st->u.sort.nitems;
            vx_lsort_cfg_t  *sc   = (vx_lsort_cfg_t *)vp_alloc(vp, sizeof(*sc));
            vx_lplan_t      *lp   = (vx_lplan_t *)vp_alloc(vp, sizeof(*lp));
            uint32_t        *kcol = (uint32_t *)vp_alloc(vp, nk * sizeof(uint32_t));
            bool            *desc = (bool *)vp_alloc(vp, nk * sizeof(bool));
            if (!sc || !lp || !kcol || !desc) return false;

            char pkey[64];
            pkey[0] = '\0';
            for (uint32_t k = 0u; k < nk; ++k) {
                const raw_sort_item_t *si_it = &st->u.sort.items[k];
                uint32_t               kc    = 0u;
                if (!bs_resolve_col(vp, &cur_sch,
                                    si_it->nparts == 2u ? si_it->parts[0] : NULL,
                                    si_it->nparts == 2u ? si_it->parts[1] : si_it->parts[0],
                                    &kc)) {
                    return false;
                }
                kcol[k] = kc;
                desc[k] = si_it->desc;
                if (k == 0u) {
                    snprintf(pkey, sizeof(pkey), "%s%s", cur_sch.cols[kc].name,
                             si_it->desc ? " DESC" : "");
                }
            }
            sc->n_keys           = nk;
            sc->key_cols         = kcol;
            sc->desc             = desc;
            sc->primary_key_name = vp_strdup(vp, pkey);
            if (!sc->primary_key_name) return false;

            lp->kind     = VX_LOP_SORT;
            lp->left     = cur_lp;
            lp->node_cfg = sc;
            cur_lp       = lp;
            break;
        }
        }
    }

    for (uint32_t c = 0u; c < cur_sch.ncols && c < 64u; ++c) {
        vx_cm_set(&cur_lp->required_cols, c);
    }
    *out_lp  = cur_lp;
    *out_sch = cur_sch;
    return true;
}

static bool bind_record_for_insert(vp_ctx_t *vp, const vx_table_state_t *ts,
                                   const raw_record_t *raw, vx_ast_insert_rec_t *out) {
    uint32_t ncols = ts->ncols;
    out->nfields  = raw->nfields;
    out->fields   = (vx_ast_field_assign_t *)vp_alloc(vp, raw->nfields * sizeof(*out->fields));
    out->full_row = (vx_val_t *)vp_alloc(vp, ncols * sizeof(vx_val_t));
    if (!out->fields || !out->full_row) return false;

    for (uint32_t c = 0u; c < ncols; ++c) {
        out->full_row[c].type    = ts->col_types[c];
        out->full_row[c].is_null = true;
    }

    bool seen[64];
    memset(seen, 0, sizeof(seen));
    for (uint32_t f = 0u; f < raw->nfields; ++f) {
        const char *fn = raw->fields[f].name;
        uint32_t cidx  = UINT32_MAX;
        for (uint32_t c = 0u; c < ncols; ++c) {
            if (strcmp(ts->col_names[c], fn) == 0) { cidx = c; break; }
        }
        if (cidx == UINT32_MAX) {
            vp_set_err(vp, 0u, 0u, "unknown column '%s' in table '%s'", fn, ts->name);
            return false;
        }
        if (seen[cidx]) {
            vp_set_err(vp, 0u, 0u, "duplicate column '%s' in record", fn);
            return false;
        }
        seen[cidx] = true;

        if (!bind_expr(vp, NULL, raw->fields[f].value, NULL) || !raw->fields[f].value->is_const) {
            vp_set_err(vp, 0u, 0u, "insert value for '%s' must be constant", fn);
            return false;
        }
        vx_val_t coerced;
        if (!coerce_val_for_insert(vp, &raw->fields[f].value->const_val,
                                   ts->col_types[cidx], &coerced)) {
            return false;
        }
        out->fields[f].col_name  = fn;
        out->fields[f].col_idx   = cidx;
        out->fields[f].col_type  = ts->col_types[cidx];
        out->fields[f].value     = raw->fields[f].value;
        out->fields[f].bound_val = coerced;
        out->full_row[cidx]      = coerced;
    }

    if (ts->pk_col_idx != UINT32_MAX && out->full_row[ts->pk_col_idx].is_null) {
        vp_set_err(vp, 0u, 0u, "missing non-null primary key '%s' for table '%s'",
                   ts->col_names[ts->pk_col_idx], ts->name);
        return false;
    }
    return true;
}

static bool bind_target_scan_filter(vp_ctx_t *vp, const vx_table_state_t *ts,
                                    const raw_stmt_t *raw, vx_ast_bound_stmt_t *bst) {
    bind_schema_t sch;
    memset(&sch, 0, sizeof(sch));
    sch.ncols = ts->ncols;
    for (uint32_t c = 0u; c < ts->ncols; ++c) {
        sch.cols[c].name          = ts->col_names[c];
        sch.cols[c].type          = ts->col_types[c];
        sch.cols[c].orig_table_id = ts->table_id;
        sch.cols[c].orig_col_idx  = c;
        sch.cols[c].table_name    = ts->name;
    }

    vx_lscan_cfg_t *sc = (vx_lscan_cfg_t *)vp_alloc(vp, sizeof(*sc));
    vx_lplan_t     *lp = (vx_lplan_t *)vp_alloc(vp, sizeof(*lp));
    if (!sc || !lp) return false;
    sc->table_id    = ts->table_id;
    sc->table_name  = vp_strdup(vp, ts->name);
    sc->table_ncols = ts->ncols;
    if (!sc->table_name) return false;
    lp->kind     = VX_LOP_SCAN;
    lp->node_cfg = sc;

    if (raw->has_pk_target) {
        if (ts->pk_col_idx == UINT32_MAX) {
            vp_set_err(vp, 0u, 0u, "table '%s' has no key column", ts->name);
            return false;
        }
        if (!bind_expr(vp, NULL, raw->pk_target_expr, NULL) || !raw->pk_target_expr->is_const ||
            raw->pk_target_expr->const_val.is_null) {
            vp_set_err(vp, 0u, 0u, "primary key target must be a constant scalar");
            return false;
        }
        vx_val_t coerced;
        if (!coerce_val_for_insert(vp, &raw->pk_target_expr->const_val,
                                   ts->col_types[ts->pk_col_idx], &coerced)) {
            return false;
        }
        bst->has_pk_target = true;
        bst->target_pk_u64 = (ts->col_types[ts->pk_col_idx] == VX_TYPE_U64)
                                 ? coerced.v.u64 : (uint64_t)coerced.v.i64;
        bst->lplan         = lp;
    } else if (raw->filter_target_expr) {
        if (!build_filter_lplan(vp, lp, &sch, raw->filter_target_expr, &bst->lplan)) return false;
    } else {
        bst->is_full_slice = raw->is_full_slice;
        bst->lplan         = lp;
    }

    if (raw->kind == VX_STMT_UPDATE) {
        bst->n_patch = raw->patch.nfields;
        bst->patch   = (vx_ast_field_assign_t *)vp_alloc(vp, bst->n_patch * sizeof(*bst->patch));
        if (!bst->patch) return false;
        for (uint32_t f = 0u; f < bst->n_patch; ++f) {
            const char *fn = raw->patch.fields[f].name;
            uint32_t cidx  = UINT32_MAX;
            for (uint32_t c = 0u; c < ts->ncols; ++c) {
                if (strcmp(ts->col_names[c], fn) == 0) { cidx = c; break; }
            }
            if (cidx == UINT32_MAX) {
                vp_set_err(vp, 0u, 0u, "unknown column '%s' in update", fn);
                return false;
            }
            if (!bind_expr(vp, &sch, raw->patch.fields[f].value, NULL)) return false;
            bst->patch[f].col_name = fn;
            bst->patch[f].col_idx  = cidx;
            bst->patch[f].col_type = ts->col_types[cidx];
            bst->patch[f].value    = raw->patch.fields[f].value;
        }
    }
    return true;
}

static bool schema_to_arrays(vp_ctx_t *vp, const bind_schema_t *sch,
                             const char ***out_names, vx_type_t **out_types) {
    uint32_t n = sch->ncols;
    const char **names = (const char **)vp_alloc(vp, (n ? n : 1u) * sizeof(char *));
    vx_type_t   *types = (vx_type_t *)vp_alloc(vp, (n ? n : 1u) * sizeof(vx_type_t));
    if (!names || !types) return false;
    for (uint32_t i = 0u; i < n; ++i) {
        names[i] = sch->cols[i].name;
        types[i] = sch->cols[i].type;
    }
    *out_names = names;
    *out_types = types;
    return true;
}

static vx_table_state_t *alloc_virt_table(vp_ctx_t *vp, uint32_t tid,
                                          const raw_stmt_t *raw, uint32_t pk_col_idx) {
    vx_table_state_t *ts = (vx_table_state_t *)vp_alloc(vp, sizeof(*ts));
    if (!ts) return NULL;
    ts->table_id   = tid;
    ts->name       = (char *)raw->table_name;
    ts->ncols      = raw->ddl_ncols;
    ts->pk_col_idx = pk_col_idx;
    ts->col_types  = (vx_type_t *)vp_alloc(vp, raw->ddl_ncols * sizeof(vx_type_t));
    ts->col_names  = (char **)vp_alloc(vp, raw->ddl_ncols * sizeof(char *));
    if (!ts->col_types || !ts->col_names) return NULL;

    bool any_fk = false;
    for (uint32_t c = 0u; c < raw->ddl_ncols; ++c) {
        ts->col_types[c] = raw->ddl_cols[c].type;
        ts->col_names[c] = (char *)raw->ddl_cols[c].name;
        if (raw->ddl_cols[c].has_fk) any_fk = true;
    }
    if (any_fk) {
        ts->col_fks = (vx_fk_def_t *)vp_alloc(vp, raw->ddl_ncols * sizeof(vx_fk_def_t));
        if (!ts->col_fks) return NULL;
        for (uint32_t c = 0u; c < raw->ddl_ncols; ++c) {
            if (raw->ddl_cols[c].has_fk) {
                ts->col_fks[c].has_fk   = true;
                ts->col_fks[c].fk_table = (char *)raw->ddl_cols[c].fk_table;
                ts->col_fks[c].fk_col   = (char *)raw->ddl_cols[c].fk_col;
            }
        }
    }
    return ts;
}

bool vx_parser_parse_and_bind(const vx_catalog_t *cat, const char *query,
                              const vx_param_t *params, uint32_t nparams,
                              vx_arena_t *arena, vx_parsed_stmt_t *out,
                              char *err_buf, size_t err_sz) {
    if (!query || !arena || !out) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "invalid parser arguments");
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (err_buf && err_sz) err_buf[0] = '\0';

    vp_ctx_t vp;
    memset(&vp, 0, sizeof(vp));
    vx_lexer_init(&vp.lx, query, strlen(query));
    vp.arena   = arena;
    vp.cat     = cat;
    vp.params  = params;
    vp.nparams = nparams;
    vp.err_buf = err_buf;
    vp.err_sz  = err_sz;

    raw_stmt_t *raws = (raw_stmt_t *)vp_alloc(&vp, VP_MAX_STMTS * sizeof(*raws));
    if (!raws) return false;
    uint32_t n_raw = 0u;

    vp_skip_trivia(&vp);
    while (!vp.had_err && vp_peek(&vp).kind != VX_TOK_EOF) {
        if (n_raw >= VP_MAX_STMTS) {
            vp_set_err(&vp, 0u, 0u, "too many statements in batch");
            break;
        }
        if (!parse_raw_stmt(&vp, &raws[n_raw])) break;
        n_raw++;

        vx_tok_t sep = vp_peek(&vp);
        if (sep.kind == VX_TOK_NEWLINE || sep.kind == VX_TOK_SEMI) {
            vp_skip_trivia(&vp);
        } else if (sep.kind != VX_TOK_EOF) {
            vp_set_err(&vp, sep.line, sep.col, "unexpected trailing token %s",
                       vx_tok_kind_name(sep.kind));
            break;
        }
    }
    if (vp.had_err) return false;
    if (n_raw == 0u) {
        vp_set_err(&vp, 1u, 1u, "empty query");
        return false;
    }

    bind_state_t bs;
    memset(&bs, 0, sizeof(bs));
    bs.vp          = &vp;
    bs.cat         = cat;
    bs.virt_tables = (vx_table_state_t **)vp_alloc(&vp, VP_MAX_STMTS * sizeof(vx_table_state_t *));
    if (!bs.virt_tables) return false;

    uint32_t next_virt_id = cat ? cat->next_table_id : 0u;
    if (cat) {
        for (uint32_t i = 0u; i < cat->n_tables; ++i) {
            if (cat->tables[i]->table_id >= next_virt_id) {
                next_virt_id = cat->tables[i]->table_id + 1u;
            }
        }
    }

    vx_ast_bound_stmt_t *head = NULL;
    vx_ast_bound_stmt_t *tail = NULL;
    vx_lplan_t          *last_query_lp  = NULL;
    bind_schema_t        last_query_sch;
    memset(&last_query_sch, 0, sizeof(last_query_sch));
    bool                 last_explain   = false;
    const vx_table_state_t *last_tbl    = NULL;

    for (uint32_t si = 0u; si < n_raw; ++si) {
        const raw_stmt_t *r = &raws[si];
        if (r->kind == VX_STMT_QUERY && r->bind_name) {
            if (si + 1u == n_raw) {
                vp_set_err(&vp, 0u, 0u, "variable assignment '%s =' cannot be last statement",
                           r->bind_name);
                return false;
            }
            if (bs.n_vars >= VP_MAX_VARS) {
                vp_set_err(&vp, 0u, 0u, "too many intermediate bindings");
                return false;
            }
            vx_lplan_t   *lp = NULL;
            bind_schema_t sch;
            if (!bind_pipeline(&bs, &r->pipe, &lp, &sch)) return false;
            bs.vars[bs.n_vars].name   = r->bind_name;
            bs.vars[bs.n_vars].lplan  = lp;
            bs.vars[bs.n_vars].schema = sch;
            bs.n_vars++;
            continue;
        }

        vx_ast_bound_stmt_t *bst = (vx_ast_bound_stmt_t *)vp_alloc(&vp, sizeof(*bst));
        if (!bst) return false;
        bst->kind         = r->kind;
        bst->explain      = r->explain;
        bst->table_name   = r->table_name;
        bst->schema_table = r->schema_table;

        if (r->kind == VX_STMT_META_TABLES || r->kind == VX_STMT_META_SCHEMA) {
            bst->kind = r->kind;
        } else if (r->kind == VX_STMT_CREATE_TABLE) {
            if (bs_find_table(&bs, r->table_name)) {
                vp_set_err(&vp, 0u, 0u, "table '%s' already exists", r->table_name);
                return false;
            }
            uint32_t pk_col = UINT32_MAX;
            for (uint32_t c = 0u; c < r->ddl_ncols; ++c) {
                for (uint32_t j = 0u; j < c; ++j) {
                    if (strcmp(r->ddl_cols[c].name, r->ddl_cols[j].name) == 0) {
                        vp_set_err(&vp, 0u, 0u, "duplicate column '%s' in table '%s'",
                                   r->ddl_cols[c].name, r->table_name);
                        return false;
                    }
                }
                if (r->ddl_cols[c].is_key) {
                    if (pk_col != UINT32_MAX) {
                        vp_set_err(&vp, 0u, 0u, "table '%s' has multiple key columns", r->table_name);
                        return false;
                    }
                    if (r->ddl_cols[c].type != VX_TYPE_U64 && r->ddl_cols[c].type != VX_TYPE_I64) {
                        vp_set_err(&vp, 0u, 0u, "key column '%s' must have u64 or i64 type",
                                   r->ddl_cols[c].name);
                        return false;
                    }
                    pk_col = c;
                }
                if (r->ddl_cols[c].has_fk) {
                    const vx_table_state_t *ft = bs_find_table(&bs, r->ddl_cols[c].fk_table);
                    if (!ft) {
                        vp_set_err(&vp, 0u, 0u, "foreign key references unknown table '%s'",
                                   r->ddl_cols[c].fk_table);
                        return false;
                    }
                    bool found_fc = false;
                    for (uint32_t fc = 0u; fc < ft->ncols; ++fc) {
                        if (strcmp(ft->col_names[fc], r->ddl_cols[c].fk_col) == 0) {
                            found_fc = true;
                            if (ft->col_types[fc] != r->ddl_cols[c].type) {
                                vp_set_err(&vp, 0u, 0u, "foreign key type mismatch on '%s.%s'",
                                           ft->name, ft->col_names[fc]);
                                return false;
                            }
                            break;
                        }
                    }
                    if (!found_fc) {
                        vp_set_err(&vp, 0u, 0u, "foreign key references unknown column '%s.%s'",
                                   ft->name, r->ddl_cols[c].fk_col);
                        return false;
                    }
                }
            }
            bst->ddl_ncols      = r->ddl_ncols;
            bst->ddl_pk_col_idx = pk_col;
            bst->ddl_cols       = r->ddl_cols;
            bs.virt_tables[bs.n_virt++] = alloc_virt_table(&vp, next_virt_id++, r, pk_col);
            if (!bs.virt_tables[bs.n_virt - 1u]) return false;
        } else if (r->kind == VX_STMT_DROP_TABLE) {
            const vx_table_state_t *ts = bs_find_table(&bs, r->table_name);
            if (!ts) {
                vp_set_err(&vp, 0u, 0u, "unknown table '%s'", r->table_name);
                return false;
            }
            bst->table_id = ts->table_id;
        } else if (r->kind == VX_STMT_CREATE_INDEX) {
            const vx_table_state_t *ts = bs_find_table(&bs, r->table_name);
            if (!ts) {
                vp_set_err(&vp, 0u, 0u, "unknown table '%s'", r->table_name);
                return false;
            }
            bst->table_id      = ts->table_id;
            bst->is_unique_idx = r->is_unique;
            bst->idx_ncols     = r->idx_ncols;
            bst->idx_col_names = r->idx_cols;
            bst->idx_col_ids   = (uint32_t *)vp_alloc(&vp, r->idx_ncols * sizeof(uint32_t));
            if (!bst->idx_col_ids) return false;

            char iname[128];
            snprintf(iname, sizeof(iname), "%s_%s", r->is_unique ? "uniq" : "idx", ts->name);
            for (uint32_t c = 0u; c < r->idx_ncols; ++c) {
                uint32_t cid = UINT32_MAX;
                for (uint32_t k = 0u; k < ts->ncols; ++k) {
                    if (strcmp(ts->col_names[k], r->idx_cols[c]) == 0) { cid = k; break; }
                }
                if (cid == UINT32_MAX) {
                    vp_set_err(&vp, 0u, 0u, "unknown column '%s' in index", r->idx_cols[c]);
                    return false;
                }
                bst->idx_col_ids[c] = cid;
                size_t cur_len = strlen(iname);
                snprintf(iname + cur_len, sizeof(iname) - cur_len, "_%s", r->idx_cols[c]);
            }
            bst->index_name = vp_strdup(&vp, iname);
            if (!bst->index_name) return false;
            bst->idx_flags = r->is_unique ? (VX_IDX_FLAG_UNIQUE | VX_IDX_FLAG_HASH) : VX_IDX_FLAG_ART;
        } else if (r->kind == VX_STMT_INSERT) {
            const vx_table_state_t *ts = bs_find_table(&bs, r->table_name);
            if (!ts) {
                vp_set_err(&vp, 0u, 0u, "unknown table '%s'", r->table_name);
                return false;
            }
            bst->table_id  = ts->table_id;
            bst->is_upsert = r->is_upsert;
            bst->n_records = r->nrecords;
            bst->records   = (vx_ast_insert_rec_t *)vp_alloc(&vp, r->nrecords * sizeof(*bst->records));
            if (!bst->records) return false;
            for (uint32_t ri = 0u; ri < r->nrecords; ++ri) {
                if (!bind_record_for_insert(&vp, ts, &r->records[ri], &bst->records[ri])) {
                    return false;
                }
            }
            last_tbl = ts;
        } else if (r->kind == VX_STMT_UPDATE || r->kind == VX_STMT_DELETE) {
            const vx_table_state_t *ts = bs_find_table(&bs, r->table_name);
            if (!ts) {
                vp_set_err(&vp, 0u, 0u, "unknown table '%s'", r->table_name);
                return false;
            }
            bst->table_id = ts->table_id;
            if (!bind_target_scan_filter(&vp, ts, r, bst)) return false;
            last_tbl = ts;
        } else if (r->kind == VX_STMT_QUERY) {
            vx_lplan_t   *lp = NULL;
            bind_schema_t sch;
            if (!bind_pipeline(&bs, &r->pipe, &lp, &sch)) return false;
            if (!schema_to_arrays(&vp, &sch, &bst->out_col_names, &bst->out_col_types)) {
                return false;
            }
            bst->out_ncols = sch.ncols;
            bst->lplan     = lp;
            last_query_lp  = lp;
            last_query_sch = sch;
            last_explain   = r->explain;
            last_tbl       = bs_find_table(&bs, r->pipe.source_table);
        }

        if (!head) head = bst;
        else tail->next = bst;
        tail = bst;
    }

    if (!head) {
        vp_set_err(&vp, 0u, 0u, "no executable statements found");
        return false;
    }

    /* Reject mixing queries after DML unless final statement is a query following variable bindings */
    if (tail->kind == VX_STMT_QUERY && head != tail) {
        /* If earlier statements were DML/DDL before a final SELECT in one batch */
        out->kind = VX_STMT_QUERY;
    } else {
        out->kind = head->kind;
    }

    out->explain    = tail->kind == VX_STMT_QUERY ? last_explain : head->explain;
    out->table_name = tail->table_name ? tail->table_name : head->table_name;
    out->table_id   = tail->table_id ? tail->table_id : head->table_id;
    out->target_tbl = (last_tbl && bs.cat &&
                       vx_catalog_find_table_by_name(bs.cat, last_tbl->name, NULL) == last_tbl)
                          ? last_tbl : NULL;
    out->ast        = head;

    if (tail->kind == VX_STMT_QUERY) {
        out->lplan         = last_query_lp;
        out->out_ncols     = last_query_sch.ncols;
        out->out_col_names = tail->out_col_names;
        out->out_col_types = tail->out_col_types;
    }
    return true;
}

void vx_parsed_stmt_destroy(vx_parsed_stmt_t *p) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
}
