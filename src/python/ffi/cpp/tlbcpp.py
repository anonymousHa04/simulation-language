"""ctypes binding for libtlbcpp.dylib (C++ kernel). ctypes.CDLL releases the GIL for the duration
of every foreign call, so several Python threads can run the C++ kernel in parallel."""
import ctypes
import os

import numpy as np

_lib = ctypes.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)), "libtlbcpp.dylib"))
_P = ctypes.c_void_p
_lib.tlb_cpp_dataset_wrap.restype = _P
_lib.tlb_cpp_dataset_wrap.argtypes = [_P, _P, _P, _P, ctypes.c_uint64]
_lib.tlb_cpp_dataset_gen.restype = _P
_lib.tlb_cpp_dataset_gen.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
_lib.tlb_cpp_dataset_export.restype = None
_lib.tlb_cpp_dataset_export.argtypes = [_P, _P, _P, _P, _P]
_lib.tlb_cpp_dataset_bars.restype = ctypes.c_uint64
_lib.tlb_cpp_dataset_bars.argtypes = [_P]
_lib.tlb_cpp_dataset_free.restype = None
_lib.tlb_cpp_dataset_free.argtypes = [_P]
_lib.tlb_cpp_run_strategies.restype = None
_lib.tlb_cpp_run_strategies.argtypes = [_P, ctypes.c_uint32, ctypes.c_uint32, _P, _P]


def _ptr(a, dtype):
    if a.dtype != dtype or not a.flags.c_contiguous:
        raise TypeError("expected C-contiguous %s array" % dtype)
    return a.ctypes.data


class CppDataset:
    def __init__(self, handle):
        if not handle:
            raise ValueError("dataset creation failed")
        self._h = handle
        self.bars = _lib.tlb_cpp_dataset_bars(handle)

    @classmethod
    def from_arrays(cls, high, low, close, volume):
        """Pointers to the numpy buffers are passed directly (no Python-side conversion); the shim
        copies them once into the kernel's bt::Dataset."""
        return cls(_lib.tlb_cpp_dataset_wrap(_ptr(high, np.float64), _ptr(low, np.float64),
                                             _ptr(close, np.float64), _ptr(volume, np.uint32), len(close)))

    @classmethod
    def generate(cls, name, bars):
        return cls(_lib.tlb_cpp_dataset_gen(name.encode(), bars))

    def export(self):
        B = self.bars
        h = np.empty(B); l = np.empty(B); c = np.empty(B); v = np.empty(B, dtype=np.uint32)
        _lib.tlb_cpp_dataset_export(self._h, h.ctypes.data, l.ctypes.data, c.ctypes.data, v.ctypes.data)
        return h, l, c, v

    def run_strategies(self, start, count):
        oi = np.empty(3 * count, dtype=np.int64)
        of = np.empty(2 * count, dtype=np.float64)
        _lib.tlb_cpp_run_strategies(self._h, start, count, oi.ctypes.data, of.ctypes.data)
        oi = oi.tolist(); of = of.tolist()
        return [(start + k, oi[3 * k], oi[3 * k + 1], oi[3 * k + 2], of[2 * k], of[2 * k + 1])
                for k in range(count)]

    def __del__(self):
        if getattr(self, "_h", None):
            _lib.tlb_cpp_dataset_free(self._h)
            self._h = None
