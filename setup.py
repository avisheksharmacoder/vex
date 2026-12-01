from __future__ import annotations

import os
import platform
import sysconfig
from pathlib import Path
from setuptools import Extension, setup
from setuptools.command.build_ext import build_ext

ROOT = Path(__file__).parent

CORE_SOURCES = [
    "src/vx_arena.c",
    "src/vx_str.c",
    "src/vx_chunk.c",
    "src/vx_delmap.c",
    "src/vx_rhmap.c",
    "src/vx_ebr.c",
    "src/vx_crc32.c",
    "src/vx_simd.c",
    "src/vx_batch.c",
    "src/vx_batch_compact.c",
    "src/vx_builtin.c",
    "src/vx_op_scan.c",
    "src/vx_op_filter.c",
    "src/vx_op_project.c",
    "src/vx_op_slice.c",
    "src/vx_sink_result.c",
    "src/vx_sink_hash_agg.c",
    "src/vx_src_hash_agg.c",
    "src/vx_sink_hj_build.c",
    "src/vx_op_hj_probe.c",
    "src/vx_grace_join.c",
    "src/vx_mmap_guard.c",
    "src/vx_sink_topk.c",
    "src/vx_sink_sort.c",
    "src/vx_pipeline.c",
    "src/vx_seg.c",
    "src/vx_manifest.c",
    "src/vx_flusher.c",
    "src/vx_compact.c",
    "src/vx_enc.c",
    "src/vx_art.c",
    "src/vx_idx.c",
    "src/vx_plan.c",
    "src/vx_tx.c",
    "src/vx_wal.c",
    "src/vx_lexer.c",
    "src/vx_parser.c",
    "src/vx_exec.c",
    "src/vx_db.c",
    "python/vex_py.c",
    "python/vex_arrow.c",
]


def target_arch() -> str:
    # Respect macOS cross-compilation via ARCHFLAGS (e.g. "-arch arm64" on x86_64 runners)
    archflags = os.environ.get("ARCHFLAGS", "")
    if "-arch arm64" in archflags:
        return "arm64"
    if "-arch x86_64" in archflags:
        return "x86_64"
    m = platform.machine().lower()
    if m in ("x86_64", "amd64"):
        return "x86_64"
    if m in ("aarch64", "arm64"):
        return "arm64"
    return m


class VexBuildExt(build_ext):
    """Compiles vx_simd_avx2.c with -mavx2 in isolation without -march=native."""

    def build_extension(self, ext: Extension) -> None:
        arch = target_arch()
        orig_compile = self.compiler._compile

        def isolated_compile(obj, src, ext_name, cc_args, extra_postargs, pp_opts):
            per_file_args = list(extra_postargs or [])
            if src.endswith("vx_simd_avx2.c") and arch == "x86_64":
                if self.compiler.compiler_type == "msvc":
                    per_file_args.append("/arch:AVX2")
                else:
                    per_file_args.append("-mavx2")
            return orig_compile(obj, src, ext_name, cc_args, per_file_args, pp_opts)

        self.compiler._compile = isolated_compile
        try:
            super().build_extension(ext)
        finally:
            self.compiler._compile = orig_compile


arch = target_arch()
sources = list(CORE_SOURCES)
if arch == "x86_64":
    sources.append("src/vx_simd_avx2.c")
elif arch == "arm64":
    sources.append("src/vx_simd_neon.c")

is_msvc = os.name == "nt" and "MSC" in platform.python_compiler()
base_cflags = (
    ["/O2", "/std:c11", "/D_WIN32_WINNT=0x0A00"]
    if is_msvc
    else ["-std=c11", "-O3", "-fno-fast-math", "-fno-strict-aliasing", "-fvisibility=hidden", "-pthread"]
)
base_ldflags = [] if is_msvc else ["-pthread"]
libraries = ["kernel32"] if is_msvc else ["m"]

# Ensure VEX_V2_ENGINE and Py_GIL_DISABLED are defined across all platforms (including Windows)
define_macros: list[tuple[str, str | None]] = [("VEX_V2_ENGINE", "1")]
if not is_msvc:
    define_macros.append(("_GNU_SOURCE", "1"))
if sysconfig.get_config_var("Py_GIL_DISABLED"):
    define_macros.append(("Py_GIL_DISABLED", "1"))

ext_modules = [
    Extension(
        name="vex._vex",
        sources=sources,
        include_dirs=[str(ROOT / "src"), str(ROOT / "python")],
        define_macros=define_macros,
        extra_compile_args=base_cflags,
        extra_link_args=base_ldflags,
        libraries=libraries,
    )
]

setup(
    ext_modules=ext_modules,
    cmdclass={"build_ext": VexBuildExt},
)
