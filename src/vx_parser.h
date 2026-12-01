#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vx_arena.h"
#include "vx_db.h"
#include "vx_exec.h"
#include "vx_simd.h"

typedef enum vx_aexpr_kind : uint8_t {
    VX_AEXPR_INT = 0,
    VX_AEXPR_FLOAT,
    VX_AEXPR_STR,
    VX_AEXPR_BOOL,
    VX_AEXPR_NULL,
    VX_AEXPR_PARAM,
    VX_AEXPR_IDENT,
    VX_AEXPR_UNARY,
    VX_AEXPR_BINARY,
    VX_AEXPR_CALL,
    VX_AEXPR_LIST,
    VX_AEXPR_IS_NULL,
    VX_AEXPR_IS_NOT_NULL
} vx_aexpr_kind_t;

typedef enum vx_aunop_kind : uint8_t {
    VX_AUNOP_NEG = 0,
    VX_AUNOP_NOT
} vx_aunop_kind_t;

typedef enum vx_abinop_kind : uint8_t {
    VX_ABINOP_MUL = 0,
    VX_ABINOP_DIV,
    VX_ABINOP_MOD,
    VX_ABINOP_ADD,
    VX_ABINOP_SUB,
    VX_ABINOP_EQ,
    VX_ABINOP_NE,
    VX_ABINOP_LT,
    VX_ABINOP_LE,
    VX_ABINOP_GT,
    VX_ABINOP_GE,
    VX_ABINOP_IN,
    VX_ABINOP_AND,
    VX_ABINOP_OR
} vx_abinop_kind_t;

typedef struct vx_ast_expr {
    vx_aexpr_kind_t kind;
    vx_type_t       val_type;
    bool            is_bound;
    bool            is_const;
    vx_val_t        const_val;
    uint32_t        bound_col_idx;
    uint32_t        orig_table_id;
    uint32_t        orig_col_idx;
    union {
        int64_t i64;
        double  f64;
        struct {
            const char *ptr;
            int32_t     len;
        } str;
        bool        b;
        const char *param_name;
        struct {
            const char *parts[2];
            uint32_t    nparts;
        } ident;
        struct {
            vx_aunop_kind_t     op;
            struct vx_ast_expr *operand;
        } unary;
        struct {
            vx_abinop_kind_t    op;
            struct vx_ast_expr *lhs;
            struct vx_ast_expr *rhs;
        } binary;
        struct {
            const char          *fn_name;
            uint32_t             nargs;
            struct vx_ast_expr **args;
            bool                 has_builtin;
            vx_builtin_id_t      builtin_id;
        } call;
        struct {
            uint32_t             nitems;
            struct vx_ast_expr **items;
        } list;
    } u;
} vx_ast_expr_t;

typedef struct vx_ast_field_assign {
    const char    *col_name;
    uint32_t       col_idx;
    vx_type_t      col_type;
    vx_ast_expr_t *value;
    vx_val_t       bound_val; /* populated for INSERT literal/param records */
} vx_ast_field_assign_t;

typedef struct vx_ast_insert_rec {
    uint32_t               nfields;
    vx_ast_field_assign_t *fields;
    vx_val_t              *full_row; /* length == table ncols after binding */
} vx_ast_insert_rec_t;

typedef struct vx_ast_col_def {
    const char *name;
    vx_type_t   type;
    bool        is_key;
    bool        has_fk;
    const char *fk_table;
    const char *fk_col;
} vx_ast_col_def_t;

typedef struct vx_ast_bound_stmt {
    vx_stmt_kind_t            kind;
    bool                      explain;
    const char               *table_name;
    uint32_t                  table_id;
    const char               *schema_table; /* optional for META_SCHEMA */
    bool                      is_upsert;
    bool                      is_unique_idx;
    bool                      has_pk_target;
    bool                      is_full_slice;
    uint64_t                  target_pk_u64;
    const char               *index_name;
    uint32_t                  idx_ncols;
    const char              **idx_col_names;
    uint32_t                 *idx_col_ids;
    uint32_t                  idx_flags;
    uint32_t                  ddl_ncols;
    uint32_t                  ddl_pk_col_idx;
    vx_ast_col_def_t         *ddl_cols;
    uint32_t                  n_records;
    vx_ast_insert_rec_t      *records;
    uint32_t                  n_patch;
    vx_ast_field_assign_t    *patch;
    struct vx_lplan          *lplan;
    const char              **out_col_names;
    vx_type_t                *out_col_types;
    uint32_t                  out_ncols;
    struct vx_ast_bound_stmt *next;
} vx_ast_bound_stmt_t;

