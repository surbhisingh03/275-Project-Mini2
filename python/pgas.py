"""Python wrapper for libpgas, only needs ctypes.

    import pgas
    pgas.init()
    a = pgas.malloc_int64(10)     # ctypes array in the shared heap
    pgas.put(a, 3, 42, pe=1)      # a[3] = 42 on PE 1
    pgas.barrier()
    pgas.finalize()
"""
import ctypes
import os

_here = os.path.dirname(os.path.abspath(__file__))
_path = os.environ.get("PGAS_LIB", os.path.join(_here, "..", "build", "libpgas.so"))
_lib = ctypes.CDLL(_path)

_int = ctypes.c_int
_i64 = ctypes.c_int64
_ptr = ctypes.c_void_p
_size = ctypes.c_size_t

_lib.pgas_errmsg.restype = ctypes.c_char_p
_lib.pgas_errmsg.argtypes = [_int]
_lib.pgas_malloc.restype = _ptr
_lib.pgas_malloc.argtypes = [_size]
_lib.pgas_free.argtypes = [_ptr]
_lib.pgas_put.argtypes = [_ptr, _ptr, _size, _int]
_lib.pgas_get.argtypes = [_ptr, _ptr, _size, _int]
_lib.pgas_int64_fetch.restype = _i64
_lib.pgas_int64_fetch.argtypes = [_ptr, _int]
_lib.pgas_int64_set.restype = None
_lib.pgas_int64_set.argtypes = [_ptr, _i64, _int]
_lib.pgas_int64_fetch_add.restype = _i64
_lib.pgas_int64_fetch_add.argtypes = [_ptr, _i64, _int]
_lib.pgas_int64_cswap.restype = _i64
_lib.pgas_int64_cswap.argtypes = [_ptr, _i64, _i64, _int]


class PgasError(Exception):
    def __init__(self, code):
        super().__init__(_lib.pgas_errmsg(code).decode())
        self.code = code


def _check(code):
    if code != 0:
        raise PgasError(code)


def _addr(arr, index):
    if not 0 <= index < len(arr):
        raise IndexError(index)
    return ctypes.addressof(arr) + index * 8


def init():
    _check(_lib.pgas_init())


def finalize():
    _check(_lib.pgas_finalize())


def my_pe():
    return _lib.pgas_my_pe()


def n_pes():
    return _lib.pgas_n_pes()


def malloc_int64(count):
    p = _lib.pgas_malloc(count * 8)
    if not p:
        raise PgasError(_lib.pgas_last_error())
    return (_i64 * count).from_address(p)


def free(arr):
    _check(_lib.pgas_free(ctypes.addressof(arr)))


def put(arr, index, value, pe):
    v = _i64(value)
    _check(_lib.pgas_put(_addr(arr, index), ctypes.addressof(v), 8, pe))


def get(arr, index, pe):
    v = _i64()
    _check(_lib.pgas_get(ctypes.addressof(v), _addr(arr, index), 8, pe))
    return v.value


def quiet():
    _check(_lib.pgas_quiet())


def fence():
    _check(_lib.pgas_fence())


def barrier():
    _check(_lib.pgas_barrier_all())


def fetch(arr, index, pe):
    old = _lib.pgas_int64_fetch(_addr(arr, index), pe)
    _check(_lib.pgas_last_error())
    return old


def fetch_add(arr, index, value, pe):
    old = _lib.pgas_int64_fetch_add(_addr(arr, index), value, pe)
    _check(_lib.pgas_last_error())
    return old


def cswap(arr, index, cond, value, pe):
    old = _lib.pgas_int64_cswap(_addr(arr, index), cond, value, pe)
    _check(_lib.pgas_last_error())
    return old
