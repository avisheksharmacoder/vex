#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vx_db.h"
#include "vx_op.h"
#include "vx_result.h"

struct vx_lplan;

typedef enum vx_stmt_kind : uint8_t {
    VX_STMT_QUERY = 0,
    VX_STMT_INSERT,
    VX_STMT_UPDATE,
    VX_STMT_DELETE,
    VX_STMT_CREATE_TABLE,
    VX_STMT_DROP_TABLE,
    VX_STMT_CREATE_INDEX,
    VX_STMT_META_TABLES,
    VX_STMT_META_SCHEMA
} vx_stmt_kind_t;

typedef struct vx_param {
    const char *name; /* without leading '$' */
    vx_val_t    val;
} vx_param_t;

typedef struct vx_parsed_stmt {
    vx_stmt_kind_t          kind;
    bool                    explain;
    const char             *table_name;
    uint32_t                table_id;
    const vx_table_state_t *target_tbl;
    struct vx_lplan        *lplan;
    const char            **out_col_names;
    const vx_type_t        *out_col_types;
    uint32_t                out_ncols;
    void                   *ast; /* arena-allocated vx_ast_bound_stmt_t */
} vx_parsed_stmt_t;

/* --- Custom Scan Sources for Optimizer Access Paths --- */
typedef struct vx_pk_src_cfg {
    const vx_table_state_t *ts;
    uint64_t                pk_val;
    uint32_t                out_ncols;
    const uint32_t         *col_ids;
} vx_pk_src_cfg_t;

typedef struct vx_idx_src_cfg {
    const vx_table_state_t *ts;
    uint32_t                idx_pos;
    bool                    is_eq;
    vx_type_t               key_type;
    vx_val_t                eq_val;
    const uint8_t          *eq_bytes;
    uint32_t                eq_len;
    bool                    has_lo;
    bool                    lo_inc;
    vx_val_t                lo_val;
    const uint8_t          *lo_bytes;
    uint32_t                lo_len;
    bool                    has_hi;
    bool                    hi_inc;
    vx_val_t                hi_val;
    const uint8_t          *hi_bytes;
    uint32_t                hi_len;
    uint32_t                out_ncols;
    const uint32_t         *col_ids;
} vx_idx_src_cfg_t;

extern const vx_source_vtbl_t VX_SOURCE_EMPTY;
extern const vx_source_vtbl_t VX_SOURCE_PK_POINT;
extern const vx_source_vtbl_t VX_SOURCE_SEC_IDX;

/* --- Query & Write Public Entry Points --- */
vx_status_t vx_db_query(vx_db_t *db, vx_tx_t *opt_tx,
                        const char *query,
                        const vx_param_t *params, uint32_t nparams,
                        bool wal_sync,
                        vx_result_t **out_res,
                        char *err_buf, size_t err_sz);

vx_status_t vx_db_put_row(vx_db_t *db, vx_tx_t *opt_tx,
                          const char *table_name,
                          const char *const *col_names,
                          const vx_val_t *vals, uint32_t ncols,
                          bool upsert, bool wal_sync,
                          char *err_buf, size_t err_sz);

/* --- WAL & Transaction COW Rebase Hook (used by vx_db.c & vx_tx.c) --- */
vx_status_t vx_exec_apply_cow_mutation(vx_db_t *db, vx_catalog_t *in_cat,
                                       uint32_t op_type,
                                       const uint8_t *payload, uint32_t payload_len,
                                       vx_catalog_t **out_next_cat,
                                       uint64_t *out_table_bit,
                                       size_t *out_hot_added);

/* --- Parser, Schema Binder & DML/DDL/Meta Helpers --- */
bool        vx_parser_parse_and_bind(const vx_catalog_t *cat, const char *query,
                                     const vx_param_t *params, uint32_t nparams,
                                     vx_arena_t *arena, vx_parsed_stmt_t *out,
                                     char *err_buf, size_t err_sz);
void        vx_parsed_stmt_destroy(vx_parsed_stmt_t *p);

vx_status_t vx_exec_apply_parsed_dml_ddl(vx_db_t *db, vx_tx_t *opt_tx,
                                         const vx_parsed_stmt_t *p, bool wal_sync,
                                         char *err_buf, size_t err_sz);

vx_status_t vx_exec_eval_meta(const vx_catalog_t *cat, const vx_parsed_stmt_t *p,
                              vx_result_t **out_res, char *err_buf, size_t err_sz);

