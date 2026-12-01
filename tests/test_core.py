from __future__ import annotations

import gc
from pathlib import Path

import numpy as np
import pytest

import vex


def test_open_temp_and_file_rejection(tmp_path: Path):
    # Pathless vex.open() creates a private directory and cleans it up on close()
    db = vex.open()
    assert isinstance(vex.simd_backend(), str) and len(vex.simd_backend()) > 0
    db.q("table t (id: u64, v: i64)")
    db.put("t", {"id": 1, "v": 10})
    assert db.q("t").to_dicts() == [{"id": 1, "v": 10}]
    db.close()

    # Passing an existing regular file must fail with VexError (V2 requires a directory)
    bad_file = tmp_path / "legacy.wal"
    bad_file.write_bytes(b"VXW1")
    with pytest.raises(vex.VexError):
        vex.open(bad_file)


def test_result_and_columnview_surface_v2(tmp_path: Path):
    db_dir = tmp_path / "core_res_db"
    with vex.open(db_dir, max_memory_bytes=8 * 1024 * 1024, work_mem_bytes=4 * 1024 * 1024, wal_sync=False) as db:
        db.q("table ev (id: u64, active: bool, score: f64, note: str)")
        with db.tx() as tx:
            tx.put("ev", {"id": 1, "active": True, "score": 1.5, "note": "short"})
            tx.put("ev", {"id": 2, "active": False, "score": None, "note": "long_payload_over_twelve_bytes"})
            tx.put("ev", {"id": 3, "active": None, "score": 3.5, "note": None})

        res = db.q("ev | sort id")
        assert res.columns == ("id", "active", "score", "note")
        assert res.dtypes == ("u64", "bool", "f64", "str")
        assert res.nbatches >= 1
        assert len(res) == 3

        # __getitem__ by int -> row tuple, negative indexing, slice, KeyError/IndexError
        assert res[0] == (1, True, 1.5, "short")
        assert res[-1] == (3, None, 3.5, None)
        assert res[1:3] == [
            (2, False, None, "long_payload_over_twelve_bytes"),
            (3, None, 3.5, None),
        ]
        assert list(res) == [
            (1, True, 1.5, "short"),
            (2, False, None, "long_payload_over_twelve_bytes"),
            (3, None, 3.5, None),
        ]
        assert res.to_dicts() == [
            {"id": 1, "active": True, "score": 1.5, "note": "short"},
            {"id": 2, "active": False, "score": None, "note": "long_payload_over_twelve_bytes"},
            {"id": 3, "active": None, "score": 3.5, "note": None},
        ]
        with pytest.raises(KeyError):
            _ = res["missing"]
        with pytest.raises(IndexError):
            _ = res[99]
        with pytest.raises(IndexError):
            _ = res[-99]

        # ColumnView properties, slicing, V2 validity polarity (has_nulls), PEP 3118
        c_id = res["id"]
        c_act = res["active"]
        c_score = res["score"]
        c_note = res["note"]

        assert c_id.name == "id" and c_id.dtype == "u64" and c_id.has_nulls is False
        assert c_act.has_nulls is True
        assert c_score.has_nulls is True
        assert c_note.has_nulls is True
        assert len(c_note) == 3
        assert c_note[1] == "long_payload_over_twelve_bytes"
        assert c_note[-1] is None
        assert c_note[0:2] == ["short", "long_payload_over_twelve_bytes"]
        assert c_note.to_list() == ["short", "long_payload_over_twelve_bytes", None]

        arr_id = c_id.np()
        assert arr_id.dtype == np.uint64 and arr_id.tolist() == [1, 2, 3]
        assert arr_id.flags.writeable is False
        mv = memoryview(c_id)
        assert mv.readonly is True
        mv.release()

        with pytest.raises(TypeError):
            memoryview(c_note)

        # Empty result np() / memoryview() buffer must not fail
        empty = db.q("ev[id > 999]")
        assert len(empty) == 0
        assert empty["id"].has_nulls is False
        assert empty["id"].np().tolist() == []

        # Stats & CRC scrub
        db.checkpoint()
        db._verify_all_segments_crc()
        st = db.stats()
        assert st["n_tables"] == 1
        assert st["n_cold_segments"] >= 1
        assert st["lsn"] >= 2


def test_multibatch_stitching_and_detached_lifetime(tmp_path: Path):
    pa = pytest.importorskip("pyarrow")
    db_dir = tmp_path / "multibatch_db"
    db = vex.open(db_dir, wal_sync=False)
    db.q("table items (id: u64, val: i64, label: str)")

    total = 5000
    with db.tx() as tx:
        for i in range(1, total + 1):
            lbl = None if (i % 100 == 0) else (f"s_{i}" if i % 2 == 0 else f"long_multibatch_string_{i:06d}")
            tx.put("items", {"id": i, "val": i * 2 if i % 50 != 0 else None, "label": lbl})

    res = db.q("items | sort id")
    assert len(res) == total
    assert res.nbatches >= 2
    assert len(list(res)) == total

    col_id = res["id"]
    col_val = res["val"]
    col_lbl = res["label"]
    assert col_id.has_nulls is False
    assert col_val.has_nulls is True
    assert col_lbl.has_nulls is True

    np_ids = col_id.np()
    pa_lbl = pa.array(col_lbl)

    # Close DB and drop Result/ColumnViews while downstream buffers remain alive
    del res, col_id, col_val, col_lbl
    db.close()
    gc.collect()

    assert int(np_ids[0]) == 1 and int(np_ids[-1]) == total
    py_lbl = pa_lbl.to_pylist()
    assert len(py_lbl) == total
    assert py_lbl[0] == "long_multibatch_string_000001"
    assert py_lbl[99] is None


def test_transactions_ryow_conflicts_and_closed_db_safety(tmp_path: Path):
    db_dir = tmp_path / "tx_db"
    db = vex.open(db_dir, wal_sync=False)
    db.q("table acct (id: u64, bal: i64)")
    db.put("acct", {"id": 1, "bal": 100})
    db.put("acct", {"id": 2, "bal": 200})

    # RYOW inside explicit tx without `with` block
    tx = db.tx()
    tx.q("acct id == 1 | bal = 150")
    assert tx.q("acct id == 1")["bal"][0] == 150
    assert db.q("acct id == 1")["bal"][0] == 100  # snapshot isolation before commit
    tx.commit()
    assert db.q("acct id == 1")["bal"][0] == 150

    with pytest.raises(vex.VexError):
        tx.commit()
    tx.rollback()  # idempotent

    # Rollback on exception inside context manager
    with pytest.raises(RuntimeError):
        with db.tx():
            db.put("acct", {"id": 3, "bal": 300})
            assert db.q("acct id == 3")["bal"][0] == 300
            raise RuntimeError("abort")
    assert len(db.q("acct id == 3")) == 0

    # Manual rollback inside `with` exits cleanly
    with db.tx() as mtx:
        mtx.put("acct", {"id": 4, "bal": 400})
        mtx.rollback()
    assert len(db.q("acct id == 4")) == 0

    # Optimistic concurrency conflict between overlapping transactions
    t1 = db.tx()
    t2 = db.tx()
    assert t1.q("acct id == 1")["bal"][0] == 150
    assert t2.q("acct id == 1")["bal"][0] == 150
    t1.q("acct id == 1 | bal = 175")
    t2.q("acct id == 1 | bal = 225")
    t1.commit()
    with pytest.raises(vex.VexConflictError):
        t2.commit()
    assert db.q("acct id == 1")["bal"][0] == 175

    # Dangling transaction after db.close() must error cleanly without UAF
    dangling = db.tx()
    dangling.put("acct", {"id": 5, "bal": 500})
    db.close()
    with pytest.raises(vex.VexError):
        dangling.q("acct")
    with pytest.raises(vex.VexError):
        dangling.put("acct", {"id": 6, "bal": 600})
    with pytest.raises(vex.VexError):
        dangling.commit()
    dangling.rollback()
