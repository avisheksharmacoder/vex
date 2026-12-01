import gc
from concurrent.futures import ThreadPoolExecutor

import pytest

import vex

pa = pytest.importorskip("pyarrow")
pl = pytest.importorskip("polars")
duckdb = pytest.importorskip("duckdb")


def test_zero_copy_arrow_handoff_and_detached_lifetime(tmp_path):
    wal = tmp_path / "arrow.wal"
    db = vex.open(str(wal))
    db.q("table t { id: u64 key, delta: i64, score: f64, note: str, ok: bool }", sync=True)
    db.put("t", {"id": 1, "delta": -10, "score": 3.5, "note": "short", "ok": True}, sync=True)
    db.put(
        "t",
        {
            "id": 2,
            "delta": 42,
            "score": None,
            "note": "a_string_longer_than_twelve_bytes_utf8_🚀",
            "ok": False,
        },
        sync=True,
    )
    db.put("t", {"id": 3, "delta": None, "score": -0.0, "note": None, "ok": None}, sync=True)

    res = db.q("t sort id")
    np_ids = res["id"].np()

    # Result.__arrow_c_schema__ / __arrow_c_stream__ and ColumnView.__arrow_c_array__
    schema = pa.schema(res)
    assert schema.names == ["id", "delta", "score", "note", "ok"]
    assert schema.field("note").type == pa.string_view()

    pa_tbl = pa.table(res)
    pa_col_id = pa.array(res["id"])
    pa_col_note = pa.array(res["note"])
    pl_df = pl.DataFrame(res)
    pl_series = pl.Series(res["ok"])
    dk_rows = duckdb.sql("SELECT id, delta, note, ok FROM res ORDER BY id").fetchall()

    # Exact zero-copy proof on non-null numeric column (both via stream and ColumnView)
    assert pa_tbl["id"].chunk(0).buffers()[1].address == np_ids.__array_interface__["data"][0]
    assert pa_col_id.buffers()[1].address == np_ids.__array_interface__["data"][0]

    assert pa_tbl["note"].type == pa.string_view()
    assert pa_col_note.to_pylist() == [
        "short",
        "a_string_longer_than_twelve_bytes_utf8_🚀",
        None,
    ]
    assert isinstance(pl_df, pl.DataFrame)
    assert pl_df["note"].to_list() == [
        "short",
        "a_string_longer_than_twelve_bytes_utf8_🚀",
        None,
    ]
    assert pl_series.to_list() == [True, False, None]
    assert dk_rows == [
        (1, -10, "short", True),
        (2, 42, "a_string_longer_than_twelve_bytes_utf8_🚀", False),
        (3, None, None, None),
    ]

    # Detach Result, NumPy view, and Database completely; exported Arrow views must stay valid
    del res, np_ids
    db.close()
    del db
    gc.collect()

    assert pa_tbl["id"].to_pylist() == [1, 2, 3]
    assert pa_tbl["delta"].to_pylist() == [-10, 42, None]
    assert pa_tbl["score"].to_pylist()[0:2] == [3.5, None]
    assert pa_tbl["ok"].to_pylist() == [True, False, None]
    assert pa_col_id.to_pylist() == [1, 2, 3]
    assert pa_col_note.to_pylist() == [
        "short",
        "a_string_longer_than_twelve_bytes_utf8_🚀",
        None,
    ]


def test_arrow_inline_only_strings_zero_copy_numerics_and_empty_results():
    with vex.open() as db:
        ddl_res = db.q("table items { id: u64 key, tag: str, flag: bool, val: f64 }", sync=True)
        assert pa.schema(ddl_res).names == []
        assert pa.table(ddl_res).num_rows == 0

        for i in range(1, 20):
            db.put(
                "items",
                {"id": i, "tag": f"t_{i}", "flag": (i % 2 == 0), "val": float(i) * 1.5},
                sync=False,
            )
        db.flush()

        # Inline-only StringView export (0 variadic data buffers) + zero-copy f64/u64
        res = db.q("items sort id")
        np_val = res["val"].np()
        tbl = pa.table(res)
        assert tbl["val"].chunk(0).buffers()[1].address == np_val.__array_interface__["data"][0]
        assert tbl["tag"].type == pa.string_view()
        assert tbl["tag"].to_pylist() == [f"t_{i}" for i in range(1, 20)]
        assert tbl["flag"].to_pylist() == [(i % 2 == 0) for i in range(1, 20)]
        assert pl.DataFrame(res)["tag"].to_list() == [f"t_{i}" for i in range(1, 20)]
        assert duckdb.sql("SELECT COUNT(*) FROM res WHERE flag").fetchall()[0][0] == 9

        # Empty result set (0 rows, >0 cols)
        empty = db.q("items[id > 99999]")
        empty_pa = pa.table(empty)
        empty_pl = pl.DataFrame(empty)
        empty_dk = duckdb.sql("SELECT * FROM empty").fetchall()
        assert empty_pa.num_rows == 0 and empty_pa.schema.names == ["id", "tag", "flag", "val"]
        assert empty_pl.height == 0 and empty_pl.columns == ["id", "tag", "flag", "val"]
        assert empty_dk == []
        assert pa.array(empty["tag"]).to_pylist() == []
        assert pa.array(empty["id"]).to_pylist() == []

        # Non-None requested_schema must raise NotImplementedError
        with pytest.raises(NotImplementedError):
            res.__arrow_c_stream__(requested_schema=pa.schema([("id", pa.int64())]))
        with pytest.raises(NotImplementedError):
            res["id"].__arrow_c_array__(requested_schema=pa.schema([("id", pa.int64())]))


def test_arrow_concurrent_exports_and_releases():
    with vex.open(workers=4) as db:
        db.q("table ev { id: u64 key, grp: i64, label: str }", sync=True)
        for i in range(1, 301):
            lbl = f"s{i}" if (i % 2 == 0) else f"long_payload_label_{i:06d}"
            db.put("ev", {"id": i, "grp": i % 5, "label": lbl}, sync=False)
        db.flush()

        def worker(idx: int) -> int:
            r = db.q("ev[grp == $g] id, label sort id", g=(idx % 5))
            tbl = pa.table(r)
            col = pa.array(r["label"])
            df = pl.DataFrame(r)
            del r
            assert tbl.num_rows == 60
            assert len(col) == 60
            assert df.height == 60
            return int(tbl["id"].to_pylist()[-1])

        with ThreadPoolExecutor(max_workers=6) as ex:
            outs = list(ex.map(worker, range(24)))
        assert len(outs) == 24
