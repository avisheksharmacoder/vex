"""Comprehensive tests for vex.cli (V2 REPL, formatters, V1 migrator, and CLI entry)."""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
import struct
import sys
import types
import unittest
import zlib
from pathlib import Path
from typing import Any
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))


def _install_fake_vex_module() -> types.ModuleType:
    """Provide an in-memory V2-compatible `vex` module when C extension isn't built."""

    class VexError(RuntimeError):
        pass

    class VexConflictError(VexError):
        pass

    class FakeResult:
        def __init__(
            self,
            columns: tuple[str, ...],
            rows: list[tuple[Any, ...]],
            dtypes: tuple[str, ...] | None = None,
        ) -> None:
            self.columns = columns
            self._rows = rows
            self.dtypes = dtypes or tuple("str" for _ in columns)
            self.nbatches = 1 if rows else 0

        def __len__(self) -> int:
            return len(self._rows)

        def __getitem__(self, idx: int) -> tuple[Any, ...]:
            return self._rows[idx]

        def __iter__(self):
            return iter(self._rows)

        def to_dicts(self) -> list[dict[str, Any]]:
            return [dict(zip(self.columns, r)) for r in self._rows]

    class FakeTx:
        def __init__(self, db: FakeDatabase) -> None:
            self.db = db
            self.staged_puts: list[tuple[str, dict[str, Any]]] = []
            self.staged_queries: list[tuple[str, dict[str, Any]]] = []
            self.closed = False

        def q(self, query: str, **params: Any) -> FakeResult:
            self.staged_queries.append((query, params))
            if query.startswith("?"):
                return FakeResult(("plan",), [(f"Project([id])\n└── PKLookup(pk={query[1:].strip()})",)])
            return FakeResult((), [])

        def put(self, table: str, row: dict[str, Any]) -> None:
            self.staged_puts.append((table, dict(row)))

        def commit(self) -> None:
            if self.closed:
                raise VexError("transaction already closed")
            self.closed = True
            for tname, row in self.staged_puts:
                self.db.tables.setdefault(tname, []).append(row)
            self.db.lsn += len(self.staged_puts) + len(self.staged_queries)

        def rollback(self) -> None:
            self.staged_puts.clear()
            self.staged_queries.clear()
            self.closed = True

        def __enter__(self) -> FakeTx:
            return self

        def __exit__(self, exc_type: Any, exc_val: Any, exc_tb: Any) -> bool:
            if not self.closed:
                if exc_type is None:
                    self.commit()
                else:
                    self.rollback()
            return False

    _PERSISTED_STORES: dict[str, dict[str, Any]] = {}

    class FakeDatabase:
        def __init__(self, db_dir: Path, max_memory_bytes: int, work_mem_bytes: int, wal_sync: bool) -> None:
            self.db_dir = db_dir
            self.max_memory_bytes = max_memory_bytes
            self.work_mem_bytes = work_mem_bytes
            self.wal_sync = wal_sync
            key = str(db_dir.resolve())
            saved = _PERSISTED_STORES.get(key)
            if saved is not None:
                self.tables: dict[str, list[dict[str, Any]]] = {
                    k: [dict(r) for r in v] for k, v in saved["tables"].items()
                }
                self.ddls: list[str] = list(saved["ddls"])
                self.indexes: list[str] = list(saved["indexes"])
                self.lsn: int = saved["lsn"]
                self.checkpoint_lsn: int = saved["checkpoint_lsn"]
                self.manifest_gen: int = saved["manifest_gen"]
            else:
                self.tables = {}
                self.ddls = []
                self.indexes = []
                self.lsn = 0
                self.checkpoint_lsn = 0
                self.manifest_gen = 1
            self.crc_checked = 0
            (self.db_dir / "wal_000001.log").write_bytes(b"VXW2")

        def q(self, query: str, **params: Any) -> FakeResult:
            q = query.strip()
            if q.startswith("?"):
                plan = "Project([id, name])\n└── TableScan(users, rows=2)"
                return FakeResult(("plan",), [(plan,)], ("str",))
            if q.startswith("table "):
                self.ddls.append(q)
                tname = q[6:].split("(", 1)[0].split("{", 1)[0].strip()
                self.tables.setdefault(tname, [])
                return FakeResult((), [])
            if q.startswith("unique(") or q.startswith("index("):
                self.indexes.append(q)
                return FakeResult((), [])
            if q == "tables":
                return FakeResult(("table",), [(t,) for t in sorted(self.tables)])
            if q.startswith("schema"):
                parts = q.split()
                tname = parts[1] if len(parts) > 1 else "users"
                return FakeResult(("table", "ddl"), [(tname, f"table {tname} (...)")])
            if q.endswith("| count()"):
                tname = q.split("|", 1)[0].strip()
                return FakeResult(("val",), [(len(self.tables.get(tname, [])),)], ("i64",))
            if q.endswith("+= { id: 99, name: \"Walt\" }") or "+=" in q and params:
                self.lsn += 1
                self.tables.setdefault("u", []).append({"id": params.get("id", 99), "name": params.get("name", "Walt")})
                return FakeResult((), [])
            rows = self.tables.get(q, [])
            if rows:
                cols = tuple(rows[0].keys())
                return FakeResult(cols, [tuple(r[c] for c in cols) for r in rows])
            return FakeResult(("id", "name"), [(1, "Ada"), (2, None)])

        def put(self, table: str, row: dict[str, Any]) -> None:
            self.tables.setdefault(table, []).append(dict(row))
            self.lsn += 1

        def tx(self) -> FakeTx:
            return FakeTx(self)

        def checkpoint(self) -> None:
            (self.db_dir / "MANIFEST").write_bytes(b"VXMAN02")
            (self.db_dir / "seg_000001.vx").write_bytes(b"VXSEG02")
            self.checkpoint_lsn = self.lsn
            self.manifest_gen += 1
            _PERSISTED_STORES[str(self.db_dir.resolve())] = {
                "tables": {k: [dict(r) for r in v] for k, v in self.tables.items()},
                "ddls": list(self.ddls),
                "indexes": list(self.indexes),
                "lsn": self.lsn,
                "checkpoint_lsn": self.checkpoint_lsn,
                "manifest_gen": self.manifest_gen,
            }

        def stats(self) -> dict[str, int | float]:
            return {
                "hot_bytes": 2048,
                "max_memory_bytes": self.max_memory_bytes or 64 * 1024 * 1024,
                "lsn": self.lsn,
                "checkpoint_lsn": self.checkpoint_lsn,
                "manifest_gen": self.manifest_gen,
                "n_tables": len(self.tables),
                "n_hot_chunks": 1,
                "n_cold_segments": 1 if (self.db_dir / "MANIFEST").exists() else 0,
                "n_l0_segments": 1 if (self.db_dir / "MANIFEST").exists() else 0,
                "n_sealed_wals": 0,
                "avg_tombstone_ratio": 0.125,
                "flusher_last_err": 0,
                "compactor_last_err": 0,
            }

        def _verify_all_segments_crc(self) -> None:
            self.crc_checked += 1

        def close(self) -> None:
            pass

        def __enter__(self) -> FakeDatabase:
            return self

        def __exit__(self, *args: Any) -> bool:
            self.close()
            return False

    mod = types.ModuleType("vex")
    mod.__version__ = "2.0.0"
    mod.__path__ = [str(ROOT / "vex")]
    mod.VexError = VexError
    mod.VexConflictError = VexConflictError
    mod.Result = FakeResult
    mod.Database = FakeDatabase
    mod.Transaction = FakeTx
    mod.ColumnView = object
    mod._opened = []

    def open_db(
        path: str | os.PathLike[str],
        *,
        max_memory_bytes: int = 0,
        work_mem_bytes: int = 64 * 1024 * 1024,
        wal_sync: bool = True,
    ) -> FakeDatabase:
        p = Path(path)
        p.mkdir(parents=True, exist_ok=True)
        db = FakeDatabase(p, max_memory_bytes, work_mem_bytes, wal_sync)
        mod._opened.append(db)
        return db

    mod.open = open_db
    return mod


if "vex" not in sys.modules:
    try:
        import vex as _real_vex  # type: ignore  # noqa: F401
        if not hasattr(getattr(_real_vex, "Result", object), "to_dicts"):
            sys.modules["vex"] = _install_fake_vex_module()
    except ImportError:
        sys.modules["vex"] = _install_fake_vex_module()

import vex
from vex import cli as vex_cli


class _SampleResult:
    """Minimal Result test double matching vex.__init__.pyi protocol."""

    def __init__(self, columns: tuple[str, ...], rows: list[tuple[Any, ...]]) -> None:
        self.columns = columns
        self._rows = rows

    def __len__(self) -> int:
        return len(self._rows)

    def __getitem__(self, idx: int) -> tuple[Any, ...]:
        return self._rows[idx]

    def __iter__(self):
        return iter(self._rows)

    def to_dicts(self) -> list[dict[str, Any]]:
        return [dict(zip(self.columns, r)) for r in self._rows]


def _pack_str16(s: str) -> bytes:
    raw = s.encode("utf-8")
    return struct.pack("<H", len(raw)) + raw


def _pack_str32(s: str) -> bytes:
    raw = s.encode("utf-8")
    return struct.pack("<I", len(raw)) + raw


def _build_real_vxsnap01(snap_lsn: int, tables: list[dict[str, Any]]) -> bytes:
    """Build exact VXSNAP01 binary bytes matching src/vx_snap.c vx_snap_write()."""
    type_codes = {"i64": 1, "u64": 2, "f64": 3, "bool": 4, "str": 5}
    body = bytearray()
    grand_total_rows = 0
    for ti, tbl in enumerate(tables, start=1):
        rows = tbl["rows"]
        grand_total_rows += len(rows)
        cols = tbl["cols"]
        pk_idx = tbl.get("pk_idx", -1)
        body += _pack_str16(tbl["name"])
        body += struct.pack("<IIiQ", ti, len(cols), pk_idx, len(rows))
        for cname, dtype, is_key, fk in cols:
            flags = (1 if is_key else 0) | (2 if fk else 0)
            body += _pack_str16(cname) + bytes([type_codes[dtype], flags])
            if fk:
                body += _pack_str16(fk[0]) + _pack_str16(fk[1])
        idxs = tbl.get("indexes", [])
        body += struct.pack("<I", len(idxs))
        for is_unique, cidxs in idxs:
            body += bytes([1 if is_unique else 0]) + struct.pack("<I", len(cidxs))
            for ci in cidxs:
                body += struct.pack("<I", ci)
        for row in rows:
            for cname, dtype, _, _ in cols:
                v = row.get(cname)
                if v is None:
                    body += b"\x01"
                    continue
                body += b"\x00"
                if dtype == "i64":
                    body += struct.pack("<q", v)
                elif dtype == "u64":
                    body += struct.pack("<Q", v)
                elif dtype == "f64":
                    body += struct.pack("<d", v)
                elif dtype == "bool":
                    body += bytes([1 if v else 0])
                else:
                    body += _pack_str32(v)

    body_bytes = bytes(body)
    body_crc = zlib.crc32(body_bytes) & 0xFFFFFFFF
    hdr_prefix = (
        b"VXSNAP01"
        + struct.pack(
            "<IIQIIQI",
            1,
            0,
            snap_lsn,
            len(tables),
            len(tables) + 1,
            grand_total_rows,
            body_crc,
        )
    )
    hdr_crc = zlib.crc32(hdr_prefix) & 0xFFFFFFFF
    return hdr_prefix + struct.pack("<I", hdr_crc) + body_bytes


def _build_real_vxwal001(records: list[tuple[int, int, bytes]], trailing_garbage: bytes = b"") -> bytes:
    """Build exact VXWAL001/VXRE binary WAL matching HEAD:src/vx_wal.c."""
    fhdr_pre = b"VXWAL001" + struct.pack("<I", 1)
    fhdr = fhdr_pre + struct.pack("<I", zlib.crc32(fhdr_pre) & 0xFFFFFFFF)
    out = bytearray(fhdr)
    for lsn, op_type, payload in records:
        meta = struct.pack("<QIHHI", lsn, 1, op_type, 0, len(payload))
        crc = zlib.crc32(meta, 0)
        crc = zlib.crc32(payload, crc) & 0xFFFFFFFF
        out += struct.pack("<II", 0x56585245, crc) + meta + payload
    out += trailing_garbage
    return bytes(out)


def _encode_v1_put_bin(table: str, fields: list[tuple[str, int, Any]], upsert: bool = False) -> bytes:
    out = bytearray([1 if upsert else 0]) + _pack_str16(table) + struct.pack("<H", len(fields))
    for cname, tcode, val in fields:
        out += _pack_str16(cname) + bytes([tcode, 1 if val is None else 0])
        if val is not None:
            if tcode == 1:
                out += struct.pack("<q", val)
            elif tcode == 2:
                out += struct.pack("<Q", val)
            elif tcode == 3:
                out += struct.pack("<d", val)
            elif tcode == 4:
                out += bytes([1 if val else 0])
            else:
                out += _pack_str32(val)
    return bytes(out)


def _encode_v1_query_params_bin(qstr: str, params: list[tuple[str, int, Any]]) -> bytes:
    out = bytearray(_pack_str32(qstr) + struct.pack("<H", len(params)))
    for pname, tcode, val in params:
        out += _pack_str16(pname) + bytes([tcode, 1 if val is None else 0])
        if val is not None:
            if tcode == 1:
                out += struct.pack("<q", val)
            elif tcode == 2:
                out += struct.pack("<Q", val)
            elif tcode == 3:
                out += struct.pack("<d", val)
            elif tcode == 4:
                out += bytes([1 if val else 0])
            else:
                out += _pack_str32(val)
    return bytes(out)


def _build_legacy_vxsn01(snap_lsn: int) -> bytes:
    """Build synthetic VXSN01 columnar snapshot from docs/v2/34."""
    body = bytearray()
    body += _pack_str32("metrics")
    body += struct.pack("<IIQII", 2, 0, 2, 1, 0)  # ncols=2, pk=0, nrows=2, 1 unique, 0 idx
    body += _pack_str32("id") + bytes([2, 0])  # type 2=u64 in docs/v2/34 map
    body += _pack_str32("val") + bytes([3, 1])  # type 3=f64, nullable
    body += _pack_str32("id")
    # col 0: has_nulls=0, two u64 values
    body += b"\x00" + struct.pack("<QQ", 10, 20)
    # col 1: has_nulls=1, bitmap (row 1 is NULL -> bit 1), two f64s
    body += b"\x01" + bytes([0b10]) + struct.pack("<dd", 3.5, 0.0)
    hdr_pre = b"VXSN01\x00\x00" + struct.pack("<IIQ", 1, 1, snap_lsn)  # 24 bytes
    crc = zlib.crc32(body, zlib.crc32(hdr_pre[:20], 0)) & 0xFFFFFFFF
    return hdr_pre + struct.pack("<II", crc, 0) + bytes(body)  # 32-byte header + body


def _build_legacy_vxw1(records: list[tuple[int, int, bytes]]) -> bytes:
    out = bytearray()
    for op_type, lsn, payload in records:
        head = b"VXW1" + struct.pack("<IQI", op_type, lsn, len(payload))
        crc = zlib.crc32(payload, zlib.crc32(head, 0)) & 0xFFFFFFFF
        out += head + struct.pack("<I", crc) + payload
    return bytes(out)


class TestV2Cli(unittest.TestCase):
    def test_byte_sizes_and_formatting(self) -> None:
        self.assertEqual(vex_cli.parse_byte_size("0"), 0)
        self.assertEqual(vex_cli.parse_byte_size("256M"), 256 * 1024**2)
        self.assertEqual(vex_cli.parse_byte_size("1.5GiB"), int(1.5 * 1024**3))
        with self.assertRaises(argparse.ArgumentTypeError):
            vex_cli.parse_byte_size("bad_size")
        self.assertEqual(vex_cli.format_bytes(512), "512 B")
        self.assertEqual(vex_cli.format_bytes(1536), "1.50 KiB")
        self.assertEqual(vex_cli._format_cell(None), "NULL")
        self.assertEqual(vex_cli._format_cell(True), "true")

    def test_result_and_stats_formatting(self) -> None:
        res = _SampleResult(("id", "name"), [(1, "Ada"), (2, None), (3, "Grace")])
        tbl = vex_cli.format_result_table(res, max_rows=2)
        self.assertIn("┌", tbl)
        self.assertIn("Ada", tbl)
        self.assertIn("NULL", tbl)
        self.assertIn("2 of 3 rows shown", tbl)
        self.assertEqual(vex_cli.format_result_csv(res), "id,name\r\n1,Ada\r\n2,\r\n3,Grace")
        parsed = json.loads(vex_cli.format_result_json(res))
        self.assertEqual(parsed[1]["name"], None)

        empty_res = _SampleResult((), [])
        self.assertEqual(vex_cli.format_result_table(empty_res), "(0 rows)")

        rpt = vex_cli.format_stats_report(
            {
                "hot_bytes": 4096,
                "max_memory_bytes": 8192,
                "lsn": 10,
                "checkpoint_lsn": 8,
                "manifest_gen": 3,
                "n_tables": 2,
                "n_hot_chunks": 1,
                "n_cold_segments": 4,
                "n_l0_segments": 2,
                "avg_tombstone_ratio": 0.25,
                "n_sealed_wals": 1,
                "flusher_last_err": 0,
                "compactor_last_err": 0,
            },
            Path("/tmp/fake_db"),
        )
        self.assertIn("50.0%", rpt)
        self.assertIn("25.00%", rpt)
        self.assertIn("Compactor Status", rpt)

    def test_repl_interactive_tx_explain_dot_cmds(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            db_dir = Path(td)
            db = vex.open(db_dir, max_memory_bytes=16 * 1024 * 1024)
            db.q("table users { id: u64 key, name: str }")
            db.put("users", {"id": 1, "name": "Ada"})
            db.put("users", {"id": 2, "name": None})
            repl = vex_cli.VexRepl(db, db_dir, show_timer=False)

            self.assertTrue(repl._is_incomplete('users[name == "unclosed'))
            self.assertTrue(repl._is_incomplete("table t {\n  id: u64 key"))
            self.assertFalse(repl._is_incomplete("table t {\n  id: u64 key\n}"))
            self.assertFalse(repl._is_incomplete("users # comment with { [ ("))

            export_csv = db_dir / "out.csv"
            script = iter(
                [
                    "begin",
                    "users",
                    "commit",
                    "? users",
                    ".tables",
                    ".schema users",
                    ".stats --json",
                    ".mode json",
                    ".limit 1",
                    ".timer off",
                    f".export {export_csv} users",
                    "begin",
                    "rollback",
                    "begin",
                    ".quit",
                ]
            )
            out = io.StringIO()
            err = io.StringIO()
            with (
                mock.patch("builtins.input", lambda _p: next(script)),
                contextlib.redirect_stdout(out),
                contextlib.redirect_stderr(err),
            ):
                rc = repl.run()

            self.assertEqual(rc, 0)
            stdout_txt = out.getvalue()
            self.assertIn("Transaction started.", stdout_txt)
            self.assertIn("Committed.", stdout_txt)
            self.assertIn("TableScan (users", stdout_txt)
            self.assertIn("hot_bytes", stdout_txt)
            self.assertIn("Exported 2 row(s)", stdout_txt)
            self.assertIn("Rolled back.", stdout_txt)
            self.assertTrue(export_csv.exists())
            self.assertIn("Auto-rolling back uncommitted transaction", err.getvalue())
            db.close()

    def test_migrate_real_vxsnap01_and_vxwal001(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "v1_src"
            dst = root / "v2_dst"
            src.mkdir()

            snap_bytes = _build_real_vxsnap01(
                snap_lsn=10,
                tables=[
                    {
                        "name": "users",
                        "pk_idx": 0,
                        "cols": [
                            ("id", "u64", True, None),
                            ("name", "str", False, None),
                            ("score", "f64", False, None),
                            ("active", "bool", False, None),
                        ],
                        "indexes": [(True, [1]), (False, [2])],
                        "rows": [
                            {"id": 1, "name": "Ada", "score": 9.5, "active": True},
                            {"id": 2, "name": None, "score": None, "active": False},
                        ],
                    },
                    {
                        "name": "orders",
                        "pk_idx": 0,
                        "cols": [
                            ("oid", "u64", True, None),
                            ("uid", "u64", False, ("users", "id")),
                        ],
                        "indexes": [],
                        "rows": [{"oid": 100, "uid": 1}],
                    },
                ],
            )
            (src / "app.wal.snap").write_bytes(snap_bytes)

            wal_records = [
                (9, 1, b"users += { id: 999, name: 'stale', score: 0.0, active: false }"),
                (11, 2, _encode_v1_put_bin("users", [("id", 2, 3), ("name", 5, "Grace"), ("score", 3, 8.0), ("active", 4, True)])),
                (12, 3, _encode_v1_query_params_bin("users += { id: $id, name: $name }", [("id", 2, 7), ("name", 5, "Lin")])),
            ]
            # Append corrupt tail to verify torn-tail stopping works without raising
            (src / "app.wal").write_bytes(_build_real_vxwal001(wal_records, b"\xff\x00BROKEN"))

            summary = vex_cli.migrate_v1_to_v2(src, dst, verify=True)
            self.assertEqual(summary["wal_replayed"], 2)  # LSN 9 skipped; LSN 11 & 12 replayed
            self.assertEqual(summary["tables"], {"users": 4, "orders": 1})
            self.assertIsNone(summary["backup"])
            self.assertTrue((dst / "MANIFEST").exists())

            # Test in-place migration preserves backup and swaps atomically
            dst2 = root / "v1_inplace"
            dst2.mkdir()
            (dst2 / "wal.snap").write_bytes(snap_bytes)  # also tests `wal`/`wal.snap` discovery
            ip_sum = vex_cli.migrate_v1_to_v2(dst2, dst2, in_place=True, keep_backup=True)
            self.assertIsNotNone(ip_sum["backup"])
            self.assertTrue(Path(ip_sum["backup"]).exists())
            self.assertTrue((dst2 / "MANIFEST").exists())

    def test_migrate_legacy_vxsn01_and_corruption_cleanup(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "legacy_v1"
            dst = root / "legacy_v2"
            src.mkdir()

            (src / "app.wal.snap").write_bytes(_build_legacy_vxsn01(snap_lsn=5))
            (src / "app.wal").write_bytes(
                _build_legacy_vxw1(
                    [
                        (1, 4, b"ignored_old"),
                        (2, 6, json.dumps({"table": "metrics", "row": {"id": 30, "val": 9.25}}).encode("utf-8")),
                    ]
                )
            )
            summary = vex_cli.migrate_v1_to_v2(src, dst)
            self.assertEqual(summary["wal_replayed"], 1)
            self.assertEqual(summary["tables"], {"metrics": 3})

            # CRC32 corruption must raise V1FormatError and leave no leftover staging dir
            bad_src = root / "bad_v1"
            bad_dst = root / "bad_v2"
            bad_src.mkdir()
            corrupted = bytearray(_build_legacy_vxsn01(snap_lsn=1))
            corrupted[-1] ^= 0xFF
            (bad_src / "app.wal.snap").write_bytes(bytes(corrupted))
            with self.assertRaises(vex_cli.V1FormatError):
                vex_cli.migrate_v1_to_v2(bad_src, bad_dst)
            self.assertFalse(bad_dst.exists())
            staging_leftovers = [p for p in root.iterdir() if "v2_staging" in p.name]
            self.assertEqual(staging_leftovers, [])

    def test_cli_main_subcommands(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            db_dir = Path(td) / "mydb"
            seed = vex.open(db_dir)
            seed.q("table users { id: u64 key, name: str }")
            seed.put("users", {"id": 1, "name": "Ada"})
            seed.put("users", {"id": 2, "name": None})
            seed.close()

            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc_q = vex_cli.main([str(db_dir), "-c", "? users"])
            self.assertEqual(rc_q, 0)
            self.assertIn("TableScan (users", out.getvalue())

            out_s = io.StringIO()
            with contextlib.redirect_stdout(out_s):
                rc_s = vex_cli.main(["stats", str(db_dir), "--json"])
            self.assertEqual(rc_s, 0)
            self.assertIn("hot_bytes", out_s.getvalue())

            out_c = io.StringIO()
            with contextlib.redirect_stdout(out_c):
                rc_c = vex_cli.main(["check", str(db_dir)])
            self.assertEqual(rc_c, 0)
            self.assertIn("verified in", out_c.getvalue())


if __name__ == "__main__":
    unittest.main(verbosity=2)
