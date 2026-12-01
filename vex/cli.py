#!/usr/bin/env python3
"""Vex v2.0 interactive REPL, telemetry CLI, and V1-to-V2 database migrator."""

from __future__ import annotations

import argparse
import csv
import io
import json
import os
import re
import shlex
import shutil
import struct
import sys
import time
import zlib
from collections.abc import Iterator, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import vex

_readline: Any = None
try:
    import readline as _readline_mod

    _readline = _readline_mod
except ImportError:  # Windows stdlib has no readline
    _readline = None

_SUBCOMMANDS = frozenset({"repl", "migrate", "stats", "check"})
_SIZE_RE = re.compile(r"^\s*(\d+(?:\.\d+)?)\s*([kmgt]?i?b?)?\s*$", re.IGNORECASE)

NUMERIC_DTYPES = frozenset({"i64", "u64", "f64"})

HELP_TEXT = """\
Vex v2.0 REPL Commands:
  ? <query>                Show physical optimizer explain plan (cost/zmap/index)
  begin / commit / rollback Manage interactive ACID transaction
  .stats [--json]          Show Hot RAM, segments, tombstones, LSN & WAL telemetry
  .checkpoint              Flush Hot RAM chunks & dirty .del sidecars to disk
  .tables                  List all tables in catalog
  .schema [table]          Show table columns, types, and indexes
  .mode table|csv|json     Set query output format
  .limit <N>               Max rows printed in table mode (0 = unlimited)
  .timer on|off            Toggle query execution timing
  .export <file> <query>   Export query output to .csv or .json
  .quit / .exit            Close database and exit
"""

# V1 binary wire constants (real V1 C snapshot/WAL + legacy docs/v2/34 framing)
_V1_SNAP01_MAGIC = b"VXSNAP01"
_V1_SNAP01_HDR_SIZE = 48
_V1_WAL001_MAGIC = b"VXWAL001"
_V1_WAL001_HDR_SIZE = 16
_V1_WAL001_REC_MAGIC = 0x56585245  # "VXRE"
_V1_WAL001_REC_HDR_SIZE = 28
_V1_WAL_MAX_PAYLOAD = 16 * 1024 * 1024

_V1_SNAP_LEGACY_MAGIC = b"VXSN01\x00\x00"
_V1_WAL_LEGACY_MAGIC = b"VXW1"

# Actual V1 vx_type_t codes from include/vx_chunk.h vs docs/v2/34 draft codes
_V1_SNAP01_TYPES = {1: "i64", 2: "u64", 3: "f64", 4: "bool", 5: "str"}
_V1_TYPES = {0: "bool", 1: "i64", 2: "u64", 3: "f64", 4: "str"}

_V1_WAL_OP_QUERY = 1
_V1_WAL_OP_PUT_ROW = 2
_V1_WAL_OP_QUERY_PARAMS = 3


# =============================================================================
# 1. Size, Value & Telemetry Formatters
# =============================================================================
def parse_byte_size(raw: str) -> int:
    """Parse human-readable byte sizes such as '256M', '1.5G', '64KiB', or '0'."""
    m = _SIZE_RE.match(raw)
    if not m:
        raise argparse.ArgumentTypeError(
            f"Invalid byte size: {raw!r} (expected e.g. 256M, 1G, 0)"
        )
    num = float(m.group(1))
    unit = (m.group(2) or "").lower().rstrip("b").rstrip("i")
    scale = {"": 1, "k": 1024, "m": 1024**2, "g": 1024**3, "t": 1024**4}.get(unit)
    if scale is None:
        raise argparse.ArgumentTypeError(f"Unknown size unit in {raw!r}")
    return int(num * scale)


def format_bytes(n: int) -> str:
    """Format an integer byte count into human-readable IEC units."""
    val = float(max(n, 0))
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if val < 1024.0 or unit == "TiB":
            return f"{int(val)} B" if unit == "B" else f"{val:.2f} {unit}"
        val /= 1024.0
    return f"{n} B"


_fmt_bytes = format_bytes


def _format_cell(val: Any, max_width: int = 60) -> str:
    if val is None:
        return "NULL"
    if isinstance(val, bool):
        return "true" if val else "false"
    s = str(val).replace("\n", "\\n").replace("\r", "\\r").replace("\t", "\\t")
    if max_width > 3 and len(s) > max_width:
        return s[: max_width - 1] + "…"
    return s


def _fmt_cell(val: Any, max_width: int = 48) -> str:
    """Compatibility helper for desktop/web Studio formatting."""
    return _format_cell(val, max_width=max_width)


def _is_input_complete(buf: str) -> bool:
    """Return True when all (), [], {} delimiters outside quotes/# comments are closed."""
    in_quote: str | None = None
    in_comment = False
    escaped = False
    depth = 0
    for ch in buf:
        if in_comment:
            if ch == "\n":
                in_comment = False
            continue
        if in_quote is not None:
            if escaped:
                escaped = False
            elif ch == "\\" and in_quote != "`":
                escaped = True
            elif ch == in_quote:
                in_quote = None
            continue
        if ch == "#":
            in_comment = True
        elif ch in ("'", '"', "`"):
            in_quote = ch
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth = max(0, depth - 1)
    return in_quote is None and depth == 0


def _result_rows_slice(res: vex.Result, shown: int) -> list[tuple[Any, ...]]:
    """Extract up to `shown` row tuples from either V2 Result or legacy V1 Result."""
    if not hasattr(res, "rows"):
        return [tuple(res[i]) for i in range(shown)]
    rows_fn = getattr(res, "rows")
    return [tuple(r) for r in rows_fn()[:shown]]


def _iter_result_rows(res: vex.Result) -> Iterator[tuple[Any, ...]]:
    """Iterate row tuples across both V2 Result (__iter__) and V1 Result (rows())."""
    if not hasattr(res, "rows"):
        for row in res:
            yield tuple(row)
        return
    rows_fn = getattr(res, "rows")
    for row in rows_fn():
        yield tuple(row)


def _result_to_dicts(res: vex.Result) -> list[dict[str, Any]]:
    """Materialize a result to row dicts across both V2 and legacy V1 builds."""
    to_dicts = getattr(res, "to_dicts", None)
    if callable(to_dicts):
        return list(to_dicts())
    dicts_fn = getattr(res, "dicts", None)
    if callable(dicts_fn):
        return list(dicts_fn())
    raise vex.VexError("Result object supports neither to_dicts() nor dicts()")


def format_table(
    headers: Sequence[str],
    rows: Sequence[Sequence[Any]],
    dtypes: Sequence[str] | None = None,
    *,
    row_limit: int = 50,
    max_col_width: int = 48,
) -> str:
    """Render tabular output with aligned columns for Studio/helper compatibility."""
    ncols = len(headers)
    if ncols == 0:
        return ""
    total_rows = len(rows)
    shown_rows = rows if (row_limit <= 0 or total_rows <= row_limit) else rows[:row_limit]
    formatted = [[_fmt_cell(cell, max_col_width) for cell in row] for row in shown_rows]

    widths = [len(h) for h in headers]
    for row in formatted:
        for i, cell in enumerate(row):
            if len(cell) > widths[i]:
                widths[i] = len(cell)

    right_align = [
        bool(dtypes and i < len(dtypes) and dtypes[i] in NUMERIC_DTYPES)
        for i in range(ncols)
    ]

    sep = "+" + "+".join("-" * (w + 2) for w in widths) + "+"
    hdr_line = "| " + " | ".join(headers[i].ljust(widths[i]) for i in range(ncols)) + " |"
    lines = [sep, hdr_line, sep]
    for row in formatted:
        cells = [
            row[i].rjust(widths[i]) if right_align[i] else row[i].ljust(widths[i])
            for i in range(ncols)
        ]
        lines.append("| " + " | ".join(cells) + " |")
    lines.append(sep)
    if total_rows > len(shown_rows):
        lines.append(
            f"... showing {len(shown_rows)} of {total_rows} rows (use '.limit N' or '.limit 0')"
        )
    return "\n".join(lines)


def format_result_table(res: vex.Result, max_rows: int = 100) -> str:
    """Render a Result with Unicode box borders and optional row truncation."""
    cols = res.columns
    total = len(res)
    if not cols:
        return f"({total} row{'s' if total != 1 else ''})"

    shown = min(total, max_rows) if max_rows > 0 else total
    rows_str: list[list[str]] = [
        [_format_cell(v) for v in row] for row in _result_rows_slice(res, shown)
    ]
    widths = [len(c) for c in cols]
    for row in rows_str:
        for i, cell in enumerate(row):
            if len(cell) > widths[i]:
                widths[i] = len(cell)

    top = "┌" + "┬".join("─" * (w + 2) for w in widths) + "┐"
    hdr = "│" + "│".join(f" {cols[i].ljust(widths[i])} " for i in range(len(cols))) + "│"
    sep = "├" + "┼".join("─" * (w + 2) for w in widths) + "┤"
    bot = "└" + "┴".join("─" * (w + 2) for w in widths) + "┘"

    lines = [top, hdr, sep]
    for row in rows_str:
        lines.append(
            "│" + "│".join(f" {row[i].ljust(widths[i])} " for i in range(len(cols))) + "│"
        )
    lines.append(bot)
    if shown < total:
        lines.append(f"({shown} of {total:,} rows shown — use .limit <N> or .export to view all)")
    else:
        lines.append(f"({total:,} row{'s' if total != 1 else ''})")
    return "\n".join(lines)


def format_result_csv(res: vex.Result) -> str:
    """Serialize a Result to RFC 4180 CSV."""
    buf = io.StringIO()
    writer = csv.writer(buf)
    if res.columns:
        writer.writerow(res.columns)
    for row in _iter_result_rows(res):
        writer.writerow(["" if v is None else v for v in row])
    return buf.getvalue().rstrip("\r\n")


def format_result_json(res: vex.Result) -> str:
    """Serialize a Result to pretty-printed JSON."""
    return json.dumps(_result_to_dicts(res), indent=2, ensure_ascii=False)


def _extract_stats_dict(db: vex.Database) -> dict[str, Any]:
    stats_fn = getattr(db, "stats", None)
    if stats_fn is None:
        raise vex.VexError("This build of vex._vex does not expose db.stats()")
    raw = stats_fn()
    if isinstance(raw, Mapping):
        return dict(raw)
    return {k: getattr(raw, k) for k in dir(raw) if not k.startswith("_")}


def format_stats_report(stats: Mapping[str, Any], db_dir: Path) -> str:
    """Render engine telemetry as a clean box-drawn report."""
    if "hot_bytes" not in stats and "wal_lsn" in stats:
        rows: list[tuple[str, str]] = [
            ("Directory", str(db_dir)),
            ("WAL LSN", f"{int(stats.get('wal_lsn', 0)):,}"),
            ("Queries Executed", f"{int(stats.get('queries_executed', 0)):,}"),
            ("Mutations Committed", f"{int(stats.get('mutations_committed', 0)):,}"),
            ("Checkpoints", str(stats.get("checkpoints", 0))),
            ("Dead Rows", f"{int(stats.get('dead_rows', 0)):,}"),
        ]
    else:
        hot_b = int(stats.get("hot_bytes", 0))
        max_b = int(stats.get("max_memory_bytes", 0))
        pct = f" ({(hot_b / max_b) * 100.0:.1f}%)" if max_b > 0 else " (unbounded)"
        limit_str = format_bytes(max_b) if max_b > 0 else "unlimited"
        tomb_pct = float(stats.get("avg_tombstone_ratio", 0.0)) * 100.0
        rows = [
            ("Directory", str(db_dir)),
            ("Hot RAM Usage", f"{format_bytes(hot_b)} / {limit_str}{pct}"),
            ("LSN / Checkpoint", f"{stats.get('lsn', 0):,} / {stats.get('checkpoint_lsn', 0):,}"),
            ("MANIFEST Gen", str(stats.get("manifest_gen", 0))),
            ("Tables", str(stats.get("n_tables", 0))),
            ("Hot Chunks", str(stats.get("n_hot_chunks", 0))),
            (
                "Cold Segments",
                f"{stats.get('n_cold_segments', 0)} (L0: {stats.get('n_l0_segments', 0)})",
            ),
            ("Avg Tombstone Ratio", f"{tomb_pct:.2f}%"),
            ("Sealed WAL Files", str(stats.get("n_sealed_wals", 0))),
            (
                "Flusher Status",
                "OK"
                if stats.get("flusher_last_err", 0) == 0
                else f"ERR ({stats.get('flusher_last_err')})",
            ),
            (
                "Compactor Status",
                "OK"
                if stats.get("compactor_last_err", 0) == 0
                else f"ERR ({stats.get('compactor_last_err')})",
            ),
        ]

    kw = max(len(k) for k, _ in rows)
    vw = max(len(v) for _, v in rows)
    lines = [
        "┌" + "─" * (kw + 2) + "┬" + "─" * (vw + 2) + "┐",
        f"│ {'Metric'.ljust(kw)} │ {'Value'.ljust(vw)} │",
        "├" + "─" * (kw + 2) + "┼" + "─" * (vw + 2) + "┤",
    ]
    for k, v in rows:
        lines.append(f"│ {k.ljust(kw)} │ {v.ljust(vw)} │")
    lines.append("└" + "─" * (kw + 2) + "┴" + "─" * (vw + 2) + "┘")
    return "\n".join(lines)


# =============================================================================
# 2. Interactive Vex v2.0 REPL
# =============================================================================
class VexRepl:
    """Interactive Vex v2.0 REPL supporting ? explain plans, .stats, and ACID tx."""

    def __init__(
        self,
        db: vex.Database,
        db_dir: Path,
        *,
        mode: str = "table",
        max_rows: int = 100,
        show_timer: bool = True,
    ) -> None:
        self.db = db
        self.db_dir = db_dir
        self.tx: vex.Transaction | None = None
        self.mode = mode
        self.max_rows = max_rows
        self.show_timer = show_timer
        self._history_path = Path.home() / ".vex_history"

    def _setup_readline(self) -> None:
        if _readline is None:
            return
        try:
            _readline.set_history_length(1000)
            if self._history_path.exists():
                _readline.read_history_file(str(self._history_path))
        except OSError:
            pass

    def _save_readline(self) -> None:
        if _readline is None:
            return
        try:
            _readline.write_history_file(str(self._history_path))
        except OSError:
            pass

    def _prompt(self, continuation: bool = False) -> str:
        if continuation:
            return "   ...> " if self.tx is None else "  [tx]> "
        return "vex> " if self.tx is None else "vex[tx]> "

    @staticmethod
    def _is_incomplete(buf: str) -> bool:
        """Detect unclosed quotes or (), [], {} delimiters for multi-line entry."""
        return not _is_input_complete(buf)

    def _exec_query(self, query: str) -> None:
        q = query.strip()
        if not q:
            return

        low = q.lower()
        if low == "begin":
            if self.tx is not None:
                print(
                    "Error: transaction already active (use commit or rollback).",
                    file=sys.stderr,
                )
                return
            self.tx = self.db.tx()
            print("Transaction started.")
            return
        if low == "commit":
            if self.tx is None:
                print("Error: no active transaction.", file=sys.stderr)
                return
            t0 = time.perf_counter()
            tx = self.tx
            self.tx = None
            try:
                tx.commit()
                dt = (time.perf_counter() - t0) * 1000.0
                print(f"Committed ({dt:.2f} ms)." if self.show_timer else "Committed.")
            except vex.VexError as exc:
                print(f"Commit failed: {exc}", file=sys.stderr)
            return
        if low == "rollback":
            if self.tx is None:
                print("Error: no active transaction.", file=sys.stderr)
                return
            tx = self.tx
            self.tx = None
            tx.rollback()
            print("Rolled back.")
            return

        target: vex.Database | vex.Transaction = self.tx if self.tx is not None else self.db
        is_explain = q.startswith("?")
        t0 = time.perf_counter()
        res = target.q(q)
        elapsed_ms = (time.perf_counter() - t0) * 1000.0

        if is_explain:
            self._print_explain(res)
        elif self.mode == "csv":
            print(format_result_csv(res))
        elif self.mode == "json":
            print(format_result_json(res))
        else:
            print(format_result_table(res, max_rows=self.max_rows))

        if self.show_timer:
            print(f"Time: {elapsed_ms:.2f} ms")

    @staticmethod
    def _print_explain(res: vex.Result) -> None:
        """Render ? physical explain tree directly without outer table borders."""
        explain_attr = getattr(res, "explain", None)
        if explain_attr is not None:
            print(str(explain_attr).rstrip("\n"))
            return
        if len(res) == 0:
            print("(empty plan)")
            return
        for row in _iter_result_rows(res):
            if row and row[0] is not None:
                print(str(row[0]).rstrip("\n"))

    def _handle_dot_command(self, line: str) -> bool:
        """Execute a REPL dot-command. Returns False to exit the REPL."""
        try:
            parts = shlex.split(line)
        except ValueError as exc:
            print(f"Syntax error: {exc}", file=sys.stderr)
            return True
        if not parts:
            return True

        cmd = parts[0].lower()
        args = parts[1:]

        if cmd in (".quit", ".exit", ".q"):
            return False

        if cmd == ".help":
            print(HELP_TEXT.rstrip("\n"))
            return True

        if cmd == ".stats":
            stats = _extract_stats_dict(self.db)
            if "--json" in args:
                print(json.dumps(stats, indent=2))
            else:
                print(format_stats_report(stats, self.db_dir))
            return True

        if cmd == ".checkpoint":
            t0 = time.perf_counter()
            self.db.checkpoint()
            dt = (time.perf_counter() - t0) * 1000.0
            print(f"Checkpoint complete ({dt:.2f} ms).")
            return True

        if cmd == ".tables":
            res = self.db.q("tables")
            print(format_result_table(res, max_rows=0))
            return True

        if cmd == ".schema":
            q = f"schema {args[0]}" if args else "schema"
            res = self.db.q(q)
            print(format_result_table(res, max_rows=0))
            return True

        if cmd == ".mode":
            if len(args) != 1 or args[0].lower() not in ("table", "csv", "json"):
                print("Usage: .mode table|csv|json", file=sys.stderr)
            else:
                self.mode = args[0].lower()
                print(f"Output mode set to {self.mode}.")
            return True

        if cmd == ".limit":
            if len(args) != 1 or not args[0].isdigit():
                print("Usage: .limit <non-negative int>", file=sys.stderr)
            else:
                self.max_rows = int(args[0])
                print(f"Row display limit set to {self.max_rows or 'unlimited'}.")
            return True

        if cmd == ".timer":
            if len(args) != 1 or args[0].lower() not in ("on", "off"):
                print("Usage: .timer on|off", file=sys.stderr)
            else:
                self.show_timer = args[0].lower() == "on"
                print(f"Timer {'enabled' if self.show_timer else 'disabled'}.")
            return True

        if cmd == ".export":
            if len(args) < 2:
                print("Usage: .export <path.csv|path.json> <query>", file=sys.stderr)
                return True
            out_path = Path(args[0])
            query = " ".join(args[1:])
            target: vex.Database | vex.Transaction = self.tx if self.tx is not None else self.db
            res = target.q(query)
            if out_path.suffix.lower() == ".json":
                out_path.write_text(format_result_json(res) + "\n", encoding="utf-8")
            else:
                out_path.write_text(format_result_csv(res) + "\n", encoding="utf-8")
            print(f"Exported {len(res):,} row(s) to {out_path}.")
            return True

        print(f"Unknown command: {cmd!r} (type .help for commands)", file=sys.stderr)
        return True

    def run(self) -> int:
        """Run interactive readline loop until EOF or .quit."""
        self._setup_readline()
        gil_note = ""
        is_gil_fn = getattr(sys, "_is_gil_enabled", None)
        if callable(is_gil_fn) and not is_gil_fn():
            gil_note = " [free-threaded GIL=0]"
        print(f"Vex v{vex.__version__}{gil_note} — opened {self.db_dir}")
        print(
            "Type '.help' for commands, '? <query>' for physical explain plan, "
            "'.stats' for telemetry."
        )

        buf_lines: list[str] = []
        try:
            while True:
                try:
                    raw = input(self._prompt(continuation=bool(buf_lines)))
                except KeyboardInterrupt:
                    print()
                    buf_lines.clear()
                    continue
                except EOFError:
                    print()
                    break

                if not buf_lines and raw.strip().startswith("."):
                    try:
                        if not self._handle_dot_command(raw.strip()):
                            break
                    except vex.VexError as exc:
                        print(f"VexError: {exc}", file=sys.stderr)
                    continue

                buf_lines.append(raw)
                joined = "\n".join(buf_lines)
                if self._is_incomplete(joined):
                    continue
                buf_lines.clear()

                try:
                    self._exec_query(joined)
                except vex.VexConflictError as exc:
                    print(f"VexConflictError: {exc}", file=sys.stderr)
                except vex.VexError as exc:
                    print(f"VexError: {exc}", file=sys.stderr)
        finally:
            if self.tx is not None:
                print("Auto-rolling back uncommitted transaction...", file=sys.stderr)
                self.tx.rollback()
                self.tx = None
            self._save_readline()
        return 0


VexREPL = VexRepl


# =============================================================================
# 3. V1 (.snap / .wal) -> V2 (.vx + MANIFEST + wal_000001.log) Migrator
# =============================================================================
@dataclass(frozen=True)
class V1ColumnDef:
    name: str
    dtype: str
    nullable: bool
    fk_table: str | None = None
    fk_col: str | None = None


@dataclass(frozen=True)
class V1TableDump:
    name: str
    columns: tuple[V1ColumnDef, ...]
    pk_col: str | None
    uniques: tuple[str, ...]
    indexes: tuple[str, ...]
    rows: list[dict[str, Any]]


@dataclass(frozen=True)
class V1WalRecord:
    lsn: int
    op_type: int
    payload: bytes


class V1FormatError(RuntimeError):
    """Raised when V1 .snap or .wal files fail magic or CRC32 validation."""


def _read_u16(data: memoryview, pos: int) -> tuple[int, int]:
    if pos + 2 > len(data):
        raise V1FormatError("Unexpected EOF reading u16")
    return struct.unpack_from("<H", data, pos)[0], pos + 2


def _read_u32(data: memoryview, pos: int) -> tuple[int, int]:
    if pos + 4 > len(data):
        raise V1FormatError("Unexpected EOF reading u32")
    return struct.unpack_from("<I", data, pos)[0], pos + 4


def _read_u64(data: memoryview, pos: int) -> tuple[int, int]:
    if pos + 8 > len(data):
        raise V1FormatError("Unexpected EOF reading u64")
    return struct.unpack_from("<Q", data, pos)[0], pos + 8


def _read_str16(data: memoryview, pos: int) -> tuple[str, int]:
    slen, pos = _read_u16(data, pos)
    if pos + slen > len(data):
        raise V1FormatError("Unexpected EOF reading u16 UTF-8 string")
    return bytes(data[pos : pos + slen]).decode("utf-8"), pos + slen


def _read_str(data: memoryview, pos: int) -> tuple[str, int]:
    slen, pos = _read_u32(data, pos)
    if pos + slen > len(data):
        raise V1FormatError("Unexpected EOF reading UTF-8 string")
    return bytes(data[pos : pos + slen]).decode("utf-8"), pos + slen


def _decode_v1_scalar(
    data: memoryview, pos: int, dtype: str, is_null: bool
) -> tuple[Any, int]:
    if is_null:
        return None, pos
    if dtype == "bool":
        if pos + 1 > len(data):
            raise V1FormatError("Truncated bool value")
        return bool(data[pos]), pos + 1
    if dtype == "i64":
        if pos + 8 > len(data):
            raise V1FormatError("Truncated i64 value")
        return struct.unpack_from("<q", data, pos)[0], pos + 8
    if dtype == "u64":
        if pos + 8 > len(data):
            raise V1FormatError("Truncated u64 value")
        return struct.unpack_from("<Q", data, pos)[0], pos + 8
    if dtype == "f64":
        if pos + 8 > len(data):
            raise V1FormatError("Truncated f64 value")
        return struct.unpack_from("<d", data, pos)[0], pos + 8
    return _read_str(data, pos)


def _parse_v1_snap01_bytes(raw: bytes) -> tuple[int, list[V1TableDump]]:
    """Decode real V1 C snapshot written by src/vx_snap.c (VXSNAP01, 48B header)."""
    if len(raw) < _V1_SNAP01_HDR_SIZE:
        raise V1FormatError("V1 snapshot file is truncated (< 48 bytes)")

    (
        version,
        _reserved,
        snap_lsn,
        ntables,
        _next_table_id,
        _grand_total_rows,
        expected_body_crc,
        expected_hdr_crc,
    ) = struct.unpack_from("<IIQIIQII", raw, 8)
    if version != 1:
        raise V1FormatError(f"Unsupported V1 snapshot version: {version}")

    calc_hdr_crc = zlib.crc32(raw[:44], 0) & 0xFFFFFFFF
    if calc_hdr_crc != expected_hdr_crc:
        raise V1FormatError(
            f"V1 snapshot header CRC32 mismatch (expected 0x{expected_hdr_crc:08x}, got 0x{calc_hdr_crc:08x})"
        )
    calc_body_crc = zlib.crc32(raw[_V1_SNAP01_HDR_SIZE:], 0) & 0xFFFFFFFF
    if calc_body_crc != expected_body_crc:
        raise V1FormatError(
            f"V1 snapshot body CRC32 mismatch (expected 0x{expected_body_crc:08x}, got 0x{calc_body_crc:08x})"
        )

    mv = memoryview(raw)
    pos = _V1_SNAP01_HDR_SIZE
    tables: list[V1TableDump] = []

    for _ in range(ntables):
        tname, pos = _read_str16(mv, pos)
        if pos + 20 > len(mv):
            raise V1FormatError("Truncated table descriptor in V1 snapshot")
        _table_id, ncols, pk_idx, live_rows = struct.unpack_from("<IIiQ", mv, pos)
        pos += 20

        col_defs: list[V1ColumnDef] = []
        for _ in range(ncols):
            cname, pos = _read_str16(mv, pos)
            if pos + 2 > len(mv):
                raise V1FormatError("Truncated column descriptor in V1 snapshot")
            type_code = mv[pos]
            flags = mv[pos + 1]
            pos += 2
            dtype = _V1_SNAP01_TYPES.get(type_code)
            if dtype is None:
                raise V1FormatError(f"Unknown V1 column type code: {type_code}")
            is_key = (flags & 1) != 0
            has_fk = (flags & 2) != 0
            fk_table: str | None = None
            fk_col: str | None = None
            if has_fk:
                fk_table, pos = _read_str16(mv, pos)
                fk_col, pos = _read_str16(mv, pos)
            col_defs.append(
                V1ColumnDef(
                    name=cname,
                    dtype=dtype,
                    nullable=not is_key,
                    fk_table=fk_table,
                    fk_col=fk_col,
                )
            )

        nindexes, pos = _read_u32(mv, pos)
        uniques: list[str] = []
        indexes: list[str] = []
        for _ in range(nindexes):
            if pos + 1 > len(mv):
                raise V1FormatError("Truncated index descriptor in V1 snapshot")
            is_unique = mv[pos] != 0
            pos += 1
            inc_ncols, pos = _read_u32(mv, pos)
            col_idxs: list[int] = []
            for _ in range(inc_ncols):
                cidx, pos = _read_u32(mv, pos)
                if cidx >= ncols:
                    raise V1FormatError(f"Invalid V1 index column ordinal: {cidx}")
                col_idxs.append(cidx)
            if inc_ncols == 1:
                cname = col_defs[col_idxs[0]].name
                if is_unique:
                    uniques.append(cname)
                else:
                    indexes.append(cname)

        rows: list[dict[str, Any]] = []
        for _ in range(live_rows):
            row: dict[str, Any] = {}
            for cdef in col_defs:
                if pos + 1 > len(mv):
                    raise V1FormatError("Truncated cell null byte in V1 snapshot")
                is_null = mv[pos] != 0
                pos += 1
                val, pos = _decode_v1_scalar(mv, pos, cdef.dtype, is_null)
                row[cdef.name] = val
            rows.append(row)

        pk_col = col_defs[pk_idx].name if 0 <= pk_idx < len(col_defs) else None
        tables.append(
            V1TableDump(
                name=tname,
                columns=tuple(col_defs),
                pk_col=pk_col,
                uniques=tuple(uniques),
                indexes=tuple(indexes),
                rows=rows,
            )
        )

    return snap_lsn, tables


def _parse_v1_legacy_sn01_bytes(raw: bytes) -> tuple[int, list[V1TableDump]]:
    """Decode legacy VXSN01 columnar V1 snapshot framing documented in docs/v2/34."""
    if len(raw) < 32:
        raise V1FormatError("V1 snapshot file is truncated (< 32 bytes)")

    version, ntables, snap_lsn, expected_crc = struct.unpack_from("<IIQI", raw, 8)
    if version != 1:
        raise V1FormatError(f"Unsupported V1 snapshot version: {version}")

    calc_crc = zlib.crc32(raw[:20], 0)
    calc_crc = zlib.crc32(raw[32:], calc_crc) & 0xFFFFFFFF
    if calc_crc != expected_crc:
        raise V1FormatError(
            f"V1 snapshot CRC32 mismatch (expected 0x{expected_crc:08x}, got 0x{calc_crc:08x})"
        )

    mv = memoryview(raw)
    pos = 32
    tables: list[V1TableDump] = []

    for _ in range(ntables):
        tname, pos = _read_str(mv, pos)
        ncols, pos = _read_u32(mv, pos)
        pk_idx, pos = _read_u32(mv, pos)
        nrows, pos = _read_u64(mv, pos)
        n_uniques, pos = _read_u32(mv, pos)
        n_indexes, pos = _read_u32(mv, pos)

        col_defs: list[V1ColumnDef] = []
        for _ in range(ncols):
            cname, pos = _read_str(mv, pos)
            if pos + 2 > len(mv):
                raise V1FormatError("Truncated column descriptor in V1 snapshot")
            type_code = mv[pos]
            nullable = bool(mv[pos + 1])
            pos += 2
            dtype = _V1_TYPES.get(type_code)
            if dtype is None:
                raise V1FormatError(f"Unknown V1 column type code: {type_code}")
            col_defs.append(V1ColumnDef(cname, dtype, nullable))

        uniques: list[str] = []
        for _ in range(n_uniques):
            ucol, pos = _read_str(mv, pos)
            uniques.append(ucol)

        indexes: list[str] = []
        for _ in range(n_indexes):
            icol, pos = _read_str(mv, pos)
            indexes.append(icol)

        col_values: list[list[Any]] = []
        null_bm_bytes = (nrows + 7) // 8
        for cdef in col_defs:
            if pos + 1 > len(mv):
                raise V1FormatError("Truncated column null flag")
            has_nulls = bool(mv[pos])
            pos += 1
            null_bm = bytes(mv[pos : pos + null_bm_bytes]) if has_nulls else b""
            if has_nulls:
                if pos + null_bm_bytes > len(mv):
                    raise V1FormatError("Truncated V1 null bitmap")
                pos += null_bm_bytes

            vals: list[Any] = []
            if cdef.dtype == "bool":
                if pos + nrows > len(mv):
                    raise V1FormatError("Truncated bool column")
                for i in range(nrows):
                    if has_nulls and ((null_bm[i >> 3] >> (i & 7)) & 1):
                        vals.append(None)
                    else:
                        vals.append(bool(mv[pos + i]))
                pos += nrows
            elif cdef.dtype in ("i64", "u64", "f64"):
                fmt = {"i64": "<q", "u64": "<Q", "f64": "<d"}[cdef.dtype]
                need = nrows * 8
                if pos + need > len(mv):
                    raise V1FormatError(f"Truncated {cdef.dtype} column")
                for i in range(nrows):
                    if has_nulls and ((null_bm[i >> 3] >> (i & 7)) & 1):
                        vals.append(None)
                    else:
                        vals.append(struct.unpack_from(fmt, mv, pos + i * 8)[0])
                pos += need
            else:
                for i in range(nrows):
                    s, pos = _read_str(mv, pos)
                    if has_nulls and ((null_bm[i >> 3] >> (i & 7)) & 1):
                        vals.append(None)
                    else:
                        vals.append(s)
            col_values.append(vals)

        rows: list[dict[str, Any]] = []
        for r in range(nrows):
            rows.append({col_defs[c].name: col_values[c][r] for c in range(ncols)})

        pk_col = col_defs[pk_idx].name if pk_idx < len(col_defs) else None
        tables.append(
            V1TableDump(
                name=tname,
                columns=tuple(col_defs),
                pk_col=pk_col,
                uniques=tuple(uniques),
                indexes=tuple(indexes),
                rows=rows,
            )
        )

    return snap_lsn, tables


def _parse_v1_snapshot_bytes(raw: bytes) -> tuple[int, list[V1TableDump]]:
    """Decode V1 binary snapshot (both real VXSNAP01 from vx_snap.c and VXSN01)."""
    if len(raw) < 8:
        raise V1FormatError("V1 snapshot file is truncated (< 8 bytes)")
    magic = raw[:8]
    if magic == _V1_SNAP01_MAGIC:
        return _parse_v1_snap01_bytes(raw)
    if magic == _V1_SNAP_LEGACY_MAGIC:
        return _parse_v1_legacy_sn01_bytes(raw)
    raise V1FormatError(f"Unrecognized V1 snapshot magic: {magic!r}")


def _iter_v1_wal_records(wal_path: Path, after_lsn: int) -> Iterator[V1WalRecord]:
    """Stream valid CRC32-checked V1 WAL records with LSN greater than after_lsn."""
    if not wal_path.exists():
        return
    raw = wal_path.read_bytes()
    total = len(raw)
    if total == 0:
        return

    # Real V1 C WAL (src/vx_wal.c): 16-byte VXWAL001 file header + 28-byte VXRE records
    if total >= _V1_WAL001_HDR_SIZE and raw[:8] == _V1_WAL001_MAGIC:
        version, hdr_crc = struct.unpack_from("<II", raw, 8)
        if version != 1 or (zlib.crc32(raw[:12], 0) & 0xFFFFFFFF) != hdr_crc:
            return
        pos = _V1_WAL001_HDR_SIZE
        prev_lsn = 0
        while pos + _V1_WAL001_REC_HDR_SIZE <= total:
            magic, stored_crc, lsn, _tid, op_type, _flags, plen = struct.unpack_from(
                "<IIQIHHI", raw, pos
            )
            if (
                magic != _V1_WAL001_REC_MAGIC
                or plen > _V1_WAL_MAX_PAYLOAD
                or lsn <= prev_lsn
            ):
                break
            end = pos + _V1_WAL001_REC_HDR_SIZE + plen
            if end > total:
                break
            payload = raw[pos + _V1_WAL001_REC_HDR_SIZE : end]
            calc_crc = zlib.crc32(raw[pos + 8 : pos + _V1_WAL001_REC_HDR_SIZE], 0)
            calc_crc = zlib.crc32(payload, calc_crc) & 0xFFFFFFFF
            if calc_crc != stored_crc:
                break
            prev_lsn = lsn
            pos = end
            if lsn > after_lsn:
                yield V1WalRecord(lsn=lsn, op_type=op_type, payload=payload)
        return

    # Fallback: VXW1 24-byte record framing documented in docs/v2/34
    pos = 0
    while pos + 24 <= total:
        magic = raw[pos : pos + 4]
        if magic != _V1_WAL_LEGACY_MAGIC:
            break
        op_type, lsn, plen, expected_crc = struct.unpack_from("<IQII", raw, pos + 4)
        end = pos + 24 + plen
        if end > total:
            break
        payload = raw[pos + 24 : end]
        calc_crc = zlib.crc32(raw[pos : pos + 20], 0)
        calc_crc = zlib.crc32(payload, calc_crc) & 0xFFFFFFFF
        if calc_crc != expected_crc:
            break
        pos = end
        if lsn > after_lsn:
            yield V1WalRecord(lsn=lsn, op_type=op_type, payload=payload)


def _decode_v1_wal_val(mv: memoryview, pos: int) -> tuple[Any, int]:
    if pos + 2 > len(mv):
        raise V1FormatError("Truncated V1 WAL value header")
    type_code = mv[pos]
    is_null = mv[pos + 1] != 0
    pos += 2
    dtype = _V1_SNAP01_TYPES.get(type_code)
    if dtype is None:
        raise V1FormatError(f"Unknown V1 WAL value type code: {type_code}")
    return _decode_v1_scalar(mv, pos, dtype, is_null)


def _decode_v1_wal_put_row(payload: bytes) -> tuple[str, dict[str, Any]]:
    """Decode either JSON put_row (docs/v2/34) or V1 C binary build_put_msg."""
    stripped = payload.lstrip()
    if stripped.startswith(b"{"):
        obj = json.loads(payload.decode("utf-8"))
        return str(obj["table"]), dict(obj["row"])

    mv = memoryview(payload)
    if len(mv) < 5:
        raise V1FormatError("Truncated V1 binary PUT_ROW WAL payload")
    pos = 1  # upsert byte
    tname, pos = _read_str16(mv, pos)
    ncols, pos = _read_u16(mv, pos)
    row: dict[str, Any] = {}
    for _ in range(ncols):
        cname, pos = _read_str16(mv, pos)
        val, pos = _decode_v1_wal_val(mv, pos)
        row[cname] = val
    return tname, row


def _decode_v1_wal_query_params(payload: bytes) -> tuple[str, dict[str, Any]]:
    """Decode V1 C binary VX_WAL_OP_QUERY_PARAMS payload."""
    mv = memoryview(payload)
    qstr, pos = _read_str(mv, 0)
    nparams, pos = _read_u16(mv, pos)
    params: dict[str, Any] = {}
    for _ in range(nparams):
        pname, pos = _read_str16(mv, pos)
        val, pos = _decode_v1_wal_val(mv, pos)
        params[pname] = val
    return qstr, params


def _discover_v1_files(src_dir: Path) -> tuple[Path, Path]:
    """Locate V1 .wal.snap and .wal files inside src_dir (supports app.wal, wal, *.wal)."""
    app_snap = src_dir / "app.wal.snap"
    app_wal = src_dir / "app.wal"
    if app_snap.exists() or app_wal.exists():
        return app_snap, app_wal

    dir_snap = src_dir / "wal.snap"
    dir_wal = src_dir / "wal"
    if dir_snap.exists() or dir_wal.exists():
        return dir_snap, dir_wal

    wals = sorted(src_dir.glob("*.wal"))
    snaps = sorted(src_dir.glob("*.wal.snap"))
    if len(wals) == 1:
        w = wals[0]
        return Path(f"{w}.snap"), w
    if len(snaps) == 1:
        s = snaps[0]
        return s, Path(str(s)[: -len(".snap")])
    return app_snap, app_wal


def _create_v2_table_ddl(t: V1TableDump) -> str:
    col_specs: list[str] = []
    for c in t.columns:
        spec = f"{c.name}: {c.dtype}"
        if t.pk_col == c.name:
            spec += " key"
        if c.fk_table and c.fk_col:
            spec += f" -> {c.fk_table}.{c.fk_col}"
        col_specs.append(spec)
    return f"table {t.name} ({', '.join(col_specs)})"


def migrate_v1_to_v2(
    src_dir: Path,
    dst_dir: Path,
    *,
    in_place: bool = False,
    keep_backup: bool = True,
    batch_size: int = 4096,
    max_memory_bytes: int = 256 * 1024 * 1024,
    verify: bool = True,
) -> dict[str, Any]:
    """Convert a V1 (.snap/.wal) directory into a verified V2 (.vx + MANIFEST) directory."""
    src_dir = src_dir.resolve()
    dst_dir = src_dir if in_place else dst_dir.resolve()

    if not src_dir.is_dir():
        raise FileNotFoundError(f"Source directory does not exist: {src_dir}")
    if (src_dir / "MANIFEST").exists():
        raise vex.VexError(f"{src_dir} already contains a V2 MANIFEST — nothing to migrate.")

    snap_path, wal_path = _discover_v1_files(src_dir)
    if not snap_path.exists() and not wal_path.exists():
        raise vex.VexError(f"No V1 snapshot (app.wal.snap) or WAL (app.wal) found in {src_dir}.")

    if not in_place and dst_dir.exists() and any(dst_dir.iterdir()):
        raise vex.VexError(f"Destination directory {dst_dir} is not empty.")

    # Step 1: Decode V1 snapshot (prefer native C exporter if exposed by _vex, else stdlib parser)
    native_reader = getattr(vex, "_read_v1_snapshot", None)
    snap_lsn = 0
    tables: list[V1TableDump] = []
    if snap_path.exists():
        if callable(native_reader):
            snap_lsn, tables = native_reader(str(snap_path))
        else:
            snap_lsn, tables = _parse_v1_snapshot_bytes(snap_path.read_bytes())

    # Step 2: Stage the new V2 database in a sibling temp directory (crash-safe)
    stage_dir = dst_dir.parent / f".{dst_dir.name}.v2_staging_{os.getpid()}"
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    stage_dir.mkdir(parents=True, exist_ok=False)

    t0 = time.perf_counter()
    expected_counts: dict[str, int] = {}
    wal_replayed = 0

    try:
        db = vex.open(str(stage_dir), max_memory_bytes=max_memory_bytes)
        try:
            for tbl in tables:
                db.q(_create_v2_table_ddl(tbl))
                rows = tbl.rows
                for start in range(0, len(rows), batch_size):
                    chunk = rows[start : start + batch_size]
                    with db.tx() as tx:
                        for row in chunk:
                            tx.put(tbl.name, row)
                for ucol in tbl.uniques:
                    db.q(f"unique({tbl.name}.{ucol})")
                for icol in tbl.indexes:
                    db.q(f"index({tbl.name}.{icol})")

            for rec in _iter_v1_wal_records(wal_path, after_lsn=snap_lsn):
                if rec.op_type == _V1_WAL_OP_QUERY:
                    db.q(rec.payload.decode("utf-8"))
                elif rec.op_type == _V1_WAL_OP_PUT_ROW:
                    tname, row_dict = _decode_v1_wal_put_row(rec.payload)
                    db.put(tname, row_dict)
                elif rec.op_type == _V1_WAL_OP_QUERY_PARAMS:
                    qstr, params = _decode_v1_wal_query_params(rec.payload)
                    db.q(qstr, **params)
                wal_replayed += 1

            db.checkpoint()

            for tbl in tables:
                cnt_res = db.q(f"{tbl.name} | count()")
                expected_counts[tbl.name] = int(cnt_res[0][0]) if len(cnt_res) else 0
        finally:
            db.close()

        # Step 3: Independent reopen verification pass on staged V2 directory
        if verify:
            vdb = vex.open(str(stage_dir), max_memory_bytes=max_memory_bytes)
            try:
                if not (stage_dir / "MANIFEST").exists():
                    raise vex.VexError("Migration verification failed: MANIFEST missing")
                scrub = getattr(vdb, "_verify_all_segments_crc", None)
                if callable(scrub):
                    scrub()
                for tname, exp_cnt in expected_counts.items():
                    got = int(vdb.q(f"{tname} | count()")[0][0])
                    if got != exp_cnt:
                        raise vex.VexError(
                            f"Verification mismatch on {tname}: expected {exp_cnt}, got {got}"
                        )
            finally:
                vdb.close()

        # Step 4: Promote staging directory atomically
        backup_dir: Path | None = None
        if in_place:
            backup_dir = src_dir.parent / f"{src_dir.name}.v1.bak"
            if backup_dir.exists():
                backup_dir = src_dir.parent / f"{src_dir.name}.v1.bak.{int(time.time())}"
            os.replace(src_dir, backup_dir)
            try:
                os.replace(stage_dir, src_dir)
            except OSError:
                os.replace(backup_dir, src_dir)
                raise
            if not keep_backup:
                shutil.rmtree(backup_dir)
                backup_dir = None
        else:
            if dst_dir.exists():
                dst_dir.rmdir()
            os.replace(stage_dir, dst_dir)

        return {
            "source": str(src_dir),
            "destination": str(dst_dir),
            "backup": str(backup_dir) if backup_dir else None,
            "tables": expected_counts,
            "wal_replayed": wal_replayed,
            "elapsed_ms": round((time.perf_counter() - t0) * 1000.0, 2),
        }
    except BaseException:
        if stage_dir.exists():
            shutil.rmtree(stage_dir, ignore_errors=True)
        raise


# =============================================================================
# 4. CLI Argument Parser & Entry Point (`vex` Console Script)
# =============================================================================
def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="vex",
        description="Vex v2.0 columnar database CLI, REPL, and V1-to-V2 migrator.",
    )
    parser.add_argument(
        "-V", "--version", action="version", version=f"vex {vex.__version__}"
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_repl = sub.add_parser("repl", help="Open interactive Vex v2.0 REPL (default)")
    p_repl.add_argument("dir", type=Path, help="Database directory path")
    p_repl.add_argument(
        "--max-memory",
        type=parse_byte_size,
        default=0,
        help="Hot RAM limit (e.g. 256M, 1G; 0 = unlimited)",
    )
    p_repl.add_argument(
        "--work-mem",
        type=parse_byte_size,
        default=64 * 1024 * 1024,
        help="Per-query operator spill budget (default: 64M)",
    )
    p_repl.add_argument(
        "--no-wal-sync",
        action="store_true",
        help="Disable per-commit fdatasync on WAL",
    )
    p_repl.add_argument(
        "-c", "--query", type=str, default=None, help="Execute a single query and exit"
    )
    p_repl.add_argument(
        "--mode", choices=("table", "csv", "json"), default="table", help="Output format"
    )
    p_repl.add_argument(
        "--limit", type=int, default=100, help="Max rows displayed in table mode (0 = all)"
    )

    p_stats = sub.add_parser("stats", help="Display Vex v2.0 storage and memory telemetry")
    p_stats.add_argument("dir", type=Path, help="Database directory path")
    p_stats.add_argument("--json", action="store_true", help="Emit telemetry as JSON")

    p_check = sub.add_parser("check", help="Verify MANIFEST, .del, and full .vx CRC32 checksums")
    p_check.add_argument("dir", type=Path, help="Database directory path")

    p_mig = sub.add_parser(
        "migrate", help="Convert a V1 (.snap/.wal) database into V2 (.vx + MANIFEST)"
    )
    p_mig.add_argument("src", type=Path, help="Source V1 database directory")
    p_mig.add_argument(
        "dst",
        type=Path,
        nargs="?",
        default=None,
        help="Destination V2 directory (omit when using --in-place)",
    )
    p_mig.add_argument(
        "--in-place",
        action="store_true",
        help="Replace source directory atomically (keeps <src>.v1.bak unless --no-backup)",
    )
    p_mig.add_argument(
        "--no-backup",
        action="store_true",
        help="Delete V1 backup after verified --in-place swap",
    )
    p_mig.add_argument(
        "--batch-size",
        type=int,
        default=4096,
        help="Rows per migration transaction batch (default: 4096)",
    )
    p_mig.add_argument(
        "--max-memory",
        type=parse_byte_size,
        default=256 * 1024 * 1024,
        help="Hot RAM limit during migration (default: 256M)",
    )
    p_mig.add_argument(
        "--no-verify",
        action="store_true",
        help="Skip post-migration reopen and CRC verification pass",
    )

    return parser


build_arg_parser = _build_parser


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point for the `vex` console script."""
    raw_args = list(sys.argv[1:] if argv is None else argv)

    # Shorthand: `vex ./mydb ...` dispatches directly to `vex repl ./mydb ...`
    if raw_args and raw_args[0] not in _SUBCOMMANDS and not raw_args[0].startswith("-"):
        raw_args.insert(0, "repl")

    parser = _build_parser()
    ns = parser.parse_args(raw_args)

    try:
        if ns.command == "repl":
            ns.dir.mkdir(parents=True, exist_ok=True)
            db = vex.open(
                str(ns.dir),
                max_memory_bytes=ns.max_memory,
                work_mem_bytes=ns.work_mem,
                wal_sync=not ns.no_wal_sync,
            )
            try:
                repl = VexRepl(db, ns.dir.resolve(), mode=ns.mode, max_rows=ns.limit)
                if ns.query is not None:
                    repl.show_timer = False
                    repl._exec_query(ns.query)
                    return 0
                return repl.run()
            finally:
                db.close()

        if ns.command == "stats":
            db = vex.open(str(ns.dir))
            try:
                stats = _extract_stats_dict(db)
                if ns.json:
                    print(json.dumps(stats, indent=2))
                else:
                    print(format_stats_report(stats, ns.dir.resolve()))
            finally:
                db.close()
            return 0

        if ns.command == "check":
            t0 = time.perf_counter()
            db = vex.open(str(ns.dir))
            try:
                scrub = getattr(db, "_verify_all_segments_crc", None)
                if callable(scrub):
                    scrub()
                stats = _extract_stats_dict(db)
                dt = (time.perf_counter() - t0) * 1000.0
                print(
                    f"OK: {ns.dir.resolve()} verified in {dt:.2f} ms "
                    f"(MANIFEST gen={stats.get('manifest_gen', 0)}, "
                    f"segments={stats.get('n_cold_segments', 0)}, "
                    f"tables={stats.get('n_tables', 0)})."
                )
            finally:
                db.close()
            return 0

        if ns.command == "migrate":
            if not ns.in_place and ns.dst is None:
                parser.error("migrate requires a destination path or --in-place")
            if ns.in_place and ns.dst is not None:
                parser.error("cannot specify both a destination path and --in-place")
            summary = migrate_v1_to_v2(
                ns.src,
                ns.dst if ns.dst is not None else ns.src,
                in_place=ns.in_place,
                keep_backup=not ns.no_backup,
                batch_size=max(1, ns.batch_size),
                max_memory_bytes=ns.max_memory,
                verify=not ns.no_verify,
            )
            total_rows = sum(summary["tables"].values())
            print(
                f"Migrated {len(summary['tables'])} table(s), {total_rows:,} row(s), "
                f"{summary['wal_replayed']:,} WAL tail op(s) in {summary['elapsed_ms']:.2f} ms."
            )
            print(f"V2 database ready at: {summary['destination']}")
            if summary["backup"]:
                print(f"V1 backup preserved at: {summary['backup']}")
            return 0

    except (vex.VexError, V1FormatError, OSError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
