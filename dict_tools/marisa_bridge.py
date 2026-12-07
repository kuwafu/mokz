#!/usr/bin/env python3
"""
Thin ctypes bridge to system libmarisa.so for building and querying MARISA-Trie
directly from Python with exact C++ marisa::Trie binary compatibility.
"""

from __future__ import annotations

import ctypes
import os
import subprocess
import tempfile
from pathlib import Path
from typing import Iterable, List, Optional, Tuple

_SHIM_CPP = r"""
#include <marisa.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" {

int marisa_build_to_file(
    const char* const* keys,
    const size_t* lengths,
    size_t count,
    const char* out_path,
    uint32_t* out_ids
) {
    try {
        marisa::Keyset keyset;
        for (size_t i = 0; i < count; ++i) {
            keyset.push_back(keys[i], lengths[i]);
        }
        marisa::Trie trie;
        trie.build(keyset);
        trie.save(out_path);
        for (size_t i = 0; i < count; ++i) {
            out_ids[i] = static_cast<uint32_t>(keyset[i].id());
        }
        return 0;
    } catch (...) {
        return -1;
    }
}

void* marisa_trie_map(const void* ptr, size_t size) {
    try {
        auto* trie = new marisa::Trie();
        trie->map(ptr, size);
        return static_cast<void*>(trie);
    } catch (...) {
        return nullptr;
    }
}

void marisa_trie_free(void* handle) {
    if (handle) {
        delete static_cast<marisa::Trie*>(handle);
    }
}

size_t marisa_trie_num_keys(void* handle) {
    if (!handle) return 0;
    return static_cast<marisa::Trie*>(handle)->num_keys();
}

int32_t marisa_trie_lookup(void* handle, const char* query, size_t length) {
    if (!handle) return -1;
    auto* trie = static_cast<marisa::Trie*>(handle);
    marisa::Agent agent;
    agent.set_query(query, length);
    if (trie->lookup(agent)) {
        return static_cast<int32_t>(agent.key().id());
    }
    return -1;
}

size_t marisa_trie_common_prefix_search(
    void* handle,
    const char* query,
    size_t length,
    uint32_t* out_ids,
    uint32_t* out_lens,
    size_t max_results
) {
    if (!handle) return 0;
    auto* trie = static_cast<marisa::Trie*>(handle);
    marisa::Agent agent;
    agent.set_query(query, length);
    size_t n = 0;
    while (trie->common_prefix_search(agent)) {
        if (n < max_results) {
            out_ids[n] = static_cast<uint32_t>(agent.key().id());
            out_lens[n] = static_cast<uint32_t>(agent.key().length());
            ++n;
        }
    }
    return n;
}

} // extern "C"
"""

_LIB_INSTANCE: Optional[ctypes.CDLL] = None


def _load_lib() -> ctypes.CDLL:
    global _LIB_INSTANCE
    if _LIB_INSTANCE is not None:
        return _LIB_INSTANCE

    shim_dir = Path(__file__).resolve().parent
    shim_so = shim_dir / "libmarisa_c_shim.so"

    if not shim_so.exists():
        with tempfile.NamedTemporaryFile(mode="w", suffix=".cpp", delete=False) as f:
            f.write(_SHIM_CPP)
            cpp_path = f.name
        try:
            cmd = [
                "g++",
                "-O2",
                "-shared",
                "-fPIC",
                cpp_path,
                "-lmarisa",
                "-o",
                str(shim_so),
            ]
            subprocess.run(cmd, check=True, capture_output=True, text=True)
        finally:
            os.unlink(cpp_path)

    lib = ctypes.CDLL(str(shim_so))

    lib.marisa_build_to_file.argtypes = [
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_size_t),
        ctypes.c_size_t,
        ctypes.c_char_p,
        ctypes.POINTER(ctypes.c_uint32),
    ]
    lib.marisa_build_to_file.restype = ctypes.c_int

    lib.marisa_trie_map.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    lib.marisa_trie_map.restype = ctypes.c_void_p

    lib.marisa_trie_free.argtypes = [ctypes.c_void_p]
    lib.marisa_trie_free.restype = None

    lib.marisa_trie_num_keys.argtypes = [ctypes.c_void_p]
    lib.marisa_trie_num_keys.restype = ctypes.c_size_t

    lib.marisa_trie_lookup.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.marisa_trie_lookup.restype = ctypes.c_int32

    lib.marisa_trie_common_prefix_search.argtypes = [
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_uint32),
        ctypes.POINTER(ctypes.c_uint32),
        ctypes.c_size_t,
    ]
    lib.marisa_trie_common_prefix_search.restype = ctypes.c_size_t

    _LIB_INSTANCE = lib
    return lib


def build_marisa_bytes(keys: Iterable[str]) -> Tuple[bytes, dict[str, int]]:
    """Build a MARISA-Trie from unique ASCII strings.

    Returns (trie_bytes, key_to_id).
    """
    lib = _load_lib()
    key_list = list(keys)
    n = len(key_list)
    encoded = [k.encode("ascii") for k in key_list]

    c_keys = (ctypes.c_char_p * n)(*encoded)
    c_lens = (ctypes.c_size_t * n)(*(len(b) for b in encoded))
    c_ids = (ctypes.c_uint32 * n)()

    with tempfile.NamedTemporaryFile(suffix=".marisa", delete=False) as tf:
        tmp_path = tf.name

    try:
        rc = lib.marisa_build_to_file(
            c_keys, c_lens, n, tmp_path.encode("utf-8"), c_ids
        )
        if rc != 0:
            raise RuntimeError(f"marisa_build_to_file failed with rc={rc}")
        trie_bytes = Path(tmp_path).read_bytes()
    finally:
        if os.path.exists(tmp_path):
            os.unlink(tmp_path)

    key_to_id = {key_list[i]: int(c_ids[i]) for i in range(n)}
    return trie_bytes, key_to_id


class MarisaTrie:
    """Zero-copy MARISA-Trie reader backed by libmarisa.so."""

    def __init__(self, blob: bytes) -> None:
        self._lib = _load_lib()
        self._buf = ctypes.create_string_buffer(blob, len(blob))
        self._handle = self._lib.marisa_trie_map(ctypes.addressof(self._buf), len(blob))
        if not self._handle:
            raise RuntimeError("marisa_trie_map failed")
        self._ids_buf = (ctypes.c_uint32 * 64)()
        self._lens_buf = (ctypes.c_uint32 * 64)()

    def __del__(self) -> None:
        if getattr(self, "_handle", None):
            self._lib.marisa_trie_free(self._handle)
            self._handle = None

    @property
    def num_keys(self) -> int:
        return int(self._lib.marisa_trie_num_keys(self._handle))

    def lookup(self, key: str) -> Optional[int]:
        b = key.encode("ascii", errors="ignore")
        res = int(self._lib.marisa_trie_lookup(self._handle, b, len(b)))
        return res if res >= 0 else None

    def common_prefix_search(self, query: str) -> List[Tuple[int, int]]:
        b = query.encode("ascii", errors="ignore")
        n = int(
            self._lib.marisa_trie_common_prefix_search(
                self._handle, b, len(b), self._ids_buf, self._lens_buf, 64
            )
        )
        return [(int(self._ids_buf[i]), int(self._lens_buf[i])) for i in range(n)]
