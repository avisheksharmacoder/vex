# Vex Query Language (VQL) Reference

The **Vex Query Language (VQL)** is a left-to-right pipeline analytical query language parsed directly in C ([src/vx_lexer.c](../src/vx_lexer.c), [src/vx_parser.c](../src/vx_parser.c)) with Pythonic slicing, optional `|` pipes, and compile-time safety guards.

---

## 1. Core Principles

1. **Left-to-Right Pipelining**: Queries start with a table identifier (or bound variable) and flow through filters, joins, projections, groupings, sorts, and slices—using either inline bracket/keyword notation or `|` stage separators.
2. **Compact Keyword Core**: Primary statement keywords are `table`, `del`, `sort`, `by`, `index`, and `unique` *(plus modifiers/operators `and`/`&&`, `or`/`||`, `not`/`!`, `in`, `is`, `as`, `asc`, `desc`, `skip`, `offset`, `take`, `limit`, `key`, `true`, `false`, `null`, and catalog meta commands `tables` and `schema`)*.
3. **Flexible Delimiters**: Schema definitions accept either `{ ... }` or `( ... )`; indexes accept `index tbl(col)` or `index(tbl.col)`.
4. **Compile-Time Safety**: Bare `del users` and unqualified `users = {...}` are rejected at parse time; unguarded Cartesian joins are forbidden.

---

## 2. Querying, Expressions & Built-Ins

### 2.1 Scans, Projections & Pipes
```text
users
users id, name, email
orders | id, total: price * qty, tax: round(price * qty * 0.18, 2)
orders id, subtotal: price * qty as net
```

* Commas inside projection lists select multiple expressions; aliases work with `alias: expr` or `expr as alias`.

### 2.2 Arithmetic, Predicates & Scalar Built-Ins
* **Operators:** `+`, `-`, `*`, `/`, `%`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `in`, `is null`, `is not null`, `and` / `&&`, `or` / `||`, `not` / `!`.
* **Built-In Functions ([src/vx_builtin.c](../src/vx_builtin.c)):**
  * `len(s)` $\to$ `i64`
  * `lower(s)` / `upper(s)` $\to$ `str`
  * `startswith(s, prefix)` / `contains(s, sub)` $\to$ `bool`
  * `coalesce(a, b, ...)` $\to$ first non-null value
  * `abs(x)` $\to$ `i64` or `f64`
  * `round(x, digits)` $\to$ `f64`

---

## 3. Filtering, PK Lookups & Slicing

### 3.1 Predicates (Inline `[...]` or Piped `|`)
```text
users[age >= 21, country == "IN"]
users | age >= 21 and (country == "IN" or country == "US") and not is_banned
users[phone != null, name in ["Aarav", "Meera"]]
```

* Inside `[...]`, commas behave as logical `and`.

### 3.2 O(1) Primary-Key Lookups
When `[...]` contains an integer literal, string literal, or `$param` key target on a table with a primary key:
```text
users[1042] name, email
orders[$order_id] amount
```
`vx_plan.c` selects `VX_SOURCE_PK_POINT`, probing the 128-way hot Robin Hood index and cold segment Bloom/Robin Hood maps without scanning data chunks.

### 3.3 Slicing, `skip` & `take`
```text
users[:10]                  # limit 10
users[20:50]                # offset 20, limit 30
users skip 20 take 30       # keyword form (also accepts offset / limit)
users | skip 20 | take 30   # piped form
```

---

## 4. Joins

| Join Type | Operator | Example | Notes |
| :--- | :---: | :--- | :--- |
| **Inner Join** | `&` | `orders & users` | Auto-joins via declared `->` Foreign Key |
| **Left Outer Join** | `+` | `orders + users(user_id == id)` | Shorthand `orders + users(user_id)` |
| **Full Outer Join** | `++` | `orders ++ users(orders.uid == users.id)` | Unmatched rows preserved on both sides |

Without a declared FK (`-> target.col`), omitting `(lcol == rcol)` is rejected at parse time.

---

## 5. Grouping, Aggregations & Sorting

### 5.1 Grouping & Aggregates
```text
orders by user_id { n: count(), total: sum(amount), avg_amt: avg(amount) }
orders by country, status { n: count(), rev: sum(amount) } [rev > 5000.0]
users by country, city    # distinct combinations
orders | sum(amount)      # single-item aggregate shorthand
```

Supported aggregate functions: `count()`, `sum(col)`, `avg(col)`, `min(col)`, `max(col)`.

### 5.2 Sorting & Top-K Fusion
```text
users sort age, -salary
users sort age asc, salary desc
orders by user_id { rev: sum(amount) } sort -rev [:5]
```
When `sort ...` feeds `[:k]` / `take k`, the cost optimizer fuses them into a bounded $O(N \log K)$ `TopK` sink.

---

## 6. Multi-Statement Bindings

Bind intermediate queries cleanly instead of writing nested SQL subqueries:
```text
top_spenders = orders by user_id { total: sum(amount) } [total > 1000]
top_spenders & users name, total sort -total
```

---

## 7. DDL, Secondary Indexes & Meta Statements

### 7.1 Creating Tables & Foreign Keys (`{...}` or `(...)`)
```text
table users {
    id: u64 key,
    name: str,
    country: str,
    age: i64
}

table orders (
    id: u64 key,
    user_id: u64 -> users.id,
    amount: f64,
    paid: bool
)
```
Supported column types: `i64`, `u64` (required for `key`), `f64`, `bool`, `str`.

### 7.2 Secondary Indexes & Unique Constraints
```text
index orders(user_id)        # or: index(orders.user_id)
unique users(name)           # or: unique(users.name)
```
Non-unique single-column indexes support equality (Robin Hood `.idx`) and ordered range scans (ART `.idx`); `unique` enforces duplicate-free commits across Hot + Cold tiers.

### 7.3 Dropping Tables & Catalog Inspection
```text
del table orders
tables
schema
schema users
```

---

## 8. Mutations (DML) & REPL Transactions

```text
# Insert & batch insert (+=)
users += { id: 1, name: "Aarav", country: "IN", age: 28 }
users += [{ id: 2, name: "Diya", country: "IN", age: 32 }]

# Upsert (|=)
users |= { id: 1, name: "Aarav", country: "IN", age: 29 }

# Point update & piped update
users[1] = { age: 30 }
users[id == 1] | age = 31

# Point, filtered & full-slice deletes
del users[1]
users[1] -=
del users[age < 18]
users[age < 18] | del
del users[:]
```

In the interactive CLI REPL (`python3 -m vex.cli repl <dir>`), `begin`, `commit`, and `rollback` control an interactive `db.tx()` session. From Python code, use `with db.tx():`.

---

## 9. Safety Guards & Query Plan Inspection (`?`)

* `del users` (without `[...]`) and `users = { age: 0 }` (without `[...]` / `[:]`) fail immediately at parse time.
* Prefix any query with `?` to inspect the V2 cost-optimizer physical plan without executing it:

```python
res = db.q("? orders[amount > 100] & users name, amount sort -amount [:10]")
print(res.explain)
```
`vx_plan.c` renders the physical operator tree showing table scan/index source selection, pushed-down `eager_cols`, zone-map pruning eligibility, join build/probe strategy, `TopK` fusion, and estimated cost/cardinality.
