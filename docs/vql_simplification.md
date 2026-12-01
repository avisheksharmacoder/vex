# VQL Syntax Simplification Strategy (Priority 2)

> **Status:** Deferred / Backlog  
> **Status:** V2 core execution, parser/binder unification (`src/vx_parser.c`), CPython `-DVEX_V2_ENGINE=1` wiring, and removal of `vx_normalize_query()` (`docs/v2/36`, `docs/v2/38`, `docs/v2/39`) are **completed**. The notes below document the V2 VQL unification design and remaining long-term grammar simplification considerations.

---

## 1. Why This Needs Attention

VQL originally set out to eliminate SQL ceremony and stay minimal, but organic additions across V1 and V2 workarounds have introduced **overloaded punctuation, implicit stage boundaries, duplicate forms, and a Python-vs-C grammar split**. Writing or reading non-trivial queries now requires memorizing positional rules rather than following one obvious pattern.

### Current Pain Points (Verified in Codebase)

1. **Heavy punctuation overloading** ([src/vx_lexer.c](../src/vx_lexer.c), [src/vx_parser.c](../src/vx_parser.c)):
   - **Joins reuse arithmetic/logic symbols:** `&` = inner join, `+` = left outer join, `++` = full outer join (so `+` means addition inside expressions and outer join between tables).
   - **`[...]` has five meanings:** point PK lookup (`users[42]`), `WHERE` predicate (`users[age > 18]`), `HAVING` predicate (`by u { s: sum(x) } [s > 10]`), row slice (`users[:10]`), and insert batch (`users += [{...}, {...}]`).
   - **`{...}` has three meanings:** table DDL (`table users { ... }`), row literal (`+= { ... }`), and aggregation projection block (`orders { count() }`).
   - **`:` has four meanings:** column type (`id: u64`), row field value (`id: 1`), **prefix** alias (`total: sum(amt)` instead of `expr as alias`), and slice range (`[10:20]`).
   - **`=` vs `==` vs `|=` vs `-=`:** `=` is both variable binding (`top = ...`) and `UPDATE` patch (`users[1] = {...}`), equality is `==`, upsert is `|=` (visibly colliding with `|` pipe), and delete is `-=` or `del`.
2. **Implicit stage separators:** Query stages stack side-by-side on whitespace in `parse_pipeline_or_mutation()` ([src/vx_parser.c](../src/vx_parser.c#L1166-L1278)), making chained queries (`orders[a > 1] by u { s: sum(x) } [s > 10] sort -s [:5]`) dense and brittle across line breaks.
3. **Inconsistent DDL / DML forms:**
   - `table users {...}` uses curly braces while `index users(age)` / `unique users(email)` uses parentheses ([src/vx_parser.c](../src/vx_parser.c#L946-L1071)).
   - Point lookup vs. filter switches implicitly inside `[...]` depending on whether the inner AST node is a literal/`$param` (`t[42]`) or expression (`t[id == 42]`).
   - Two delete forms exist (`del users[1]` and `users[1] -=`), while descending sort uses unary `-` (`sort -salary`).
4. **Python vs. C split-brain:**
   - *(Completed in V2)* Previously, `vx_normalize_query()` in [python/vex_py.c](../python/vex_py.c) rewrote single-stage shorthands (`table t(...)`, `unique(t.c)`, `index(t.c)`, `&&`, `t pred | del`, `t pred | col = val`, `t pred | sum(x)`, `t pred | sort col`) before calling C. In V2, [src/vx_parser.c](../src/vx_parser.c) parses those constructs directly.
   - Meanwhile, [src/vx_lexer.c](../src/vx_lexer.c#L259-L268) rejects bare `|` as `VX_TOK_ERR`, lacks `begin`/`commit`/`rollback`/`skip`/`take`/`desc` keywords, and tests/docs already expect multi-pipe queries (e.g., `t | sort score desc | skip 50000 | take 100`) that fail everywhere today.
   - [vex/cli.py](../vex/cli.py#L400-L433) intercepts `begin`/`commit`/`rollback` in the Python REPL rather than via C grammar.

---

## 2. Simplification Goals & Design Decisions to Make Later

When picking this up, aim for **one obvious syntax parsed natively in C** (removing client-side regex/string rewriting in Python):

### Candidate Cleanup Rules
1. **Pick one explicit stage separator (recommend `|`):**
   - Example direction: `orders | amount > 100 | sort amount desc | skip 20 | take 10`
   - If `|` becomes the pipeline operator, **rename upsert `|=`** (e.g., `upsert` / `~=` / method or keyword) so `|` never conflicts with mutation operators.
2. **Use words instead of math symbols for structural operations:**
   - Replace join symbols `&` / `+` / `++` with readable join clauses (e.g., `join users on user_id == id`, `left join users`, `full join users`), keeping `+` strictly for arithmetic.
3. **Decouple brackets (`[...]`, `{...}`) from overloaded query stages:**
   - Decide whether `[...]` stays purely for indexing/slicing (or gets replaced by explicit stages like `where`, `select`, `group`, `sort`, `skip`, `take`).
   - Unify aliases (`expr as alias` vs `alias: expr` — pick one and use it everywhere).
4. **One DDL style & one DML style:**
   - Align `table`, `index`, and `unique` delimiters (`{...}` or `(...)`, not both).
   - Keep a single delete form and explicit `asc`/`desc` sort ordering instead of `-col`.
   - Move `begin` / `commit` / `rollback` (if exposed as VQL statements per M17) into [src/vx_lexer.c](../src/vx_lexer.c) and [src/vx_parser.c](../src/vx_parser.c) rather than special-casing only in CLI REPL.
5. **Single parser truth in C:**
   - *(Completed in V2)* Removed `vx_normalize_query()` and `vx_substitute_params()` from [python/vex_py.c](../python/vex_py.c) so Python `db.q()`, C `vx_db_query()`, and the CLI REPL share the exact same [src/vx_parser.c](../src/vx_parser.c) grammar.
6. **Check V1 compatibility commitment:**
   - Review the V1 Compatibility Floor in [docs/v2/1-docs](v2/1-docs#L281) before breaking legacy V1 test strings — decide between:
     - *(a)* Breaking cleanly in a versioned VQL v2 / V3 cutover and updating V1 tests, or
     - *(b)* Keeping an opt-in/legacy V1 parser path behind a mode flag during transition.

---

## 3. Execution Order Reminder (Why P2)

Do **not** redesign VQL mid-way through V2 engine wiring:

1. **Completed in V2.0 (`docs/v2/36`, `docs/v2/38`, `docs/v2/39`):** V2 core execution ([src/vx_exec.c](../src/vx_exec.c)), unified VQL parser/binder ([src/vx_parser.c](../src/vx_parser.c)), CPython bindings ([python/vex_py.c](../python/vex_py.c) without `vx_normalize_query()`), and unified `Makefile` targets are all landed and passing.
2. **P2 (this task):** Once V2 engine parity is green, lock the simplified VQL grammar spec first, then update:
   - [docs/query_language.md](query_language.md) (new single grammar spec)
   - [src/vx_lexer.c](../src/vx_lexer.c), [src/vx_parser.c](../src/vx_parser.c), [src/vx_parser.h](../src/vx_parser.h) (V2 parser/binder `vx_parser_parse_and_bind`)
   - [python/vex_py.c](../python/vex_py.c) (ad-hoc `vx_normalize_query()` translation dropped in `-DVEX_V2_ENGINE=1`)
   - [vex/cli.py](../vex/cli.py) (keep REPL highlighting/completion aligned with the simplified grammar)
   - Parser, fuzz (`fuzz/fuzz_parser.c`), and Python integration tests.

