"""Vex v2.0 — out-of-core, zero-deserialization columnar database engine."""

from __future__ import annotations

from ._vex import (
    ColumnView,
    Database,
    Result,
    Transaction,
    VexConflictError,
    VexError,
    open,
    simd_backend,
)

__version__ = "2.0.0"

__all__ = [
    "__version__",
    "open",
    "simd_backend",
    "Database",
    "Transaction",
    "Result",
    "ColumnView",
    "VexError",
    "VexConflictError",
]
