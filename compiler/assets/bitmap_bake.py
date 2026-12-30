"""Optional Windows importer acceleration. Scalar fallback is authoritative."""
from __future__ import annotations
import ctypes as ct
import os
from pathlib import Path
from compiler import ROOT

def _load():
    if os.name != "nt" or os.environ.get("BVN_BAKE_SCALAR"):
        return None
    build = ROOT / "engine/build"
    tool = build / "Release" / "bvn_bitmap_bake.dll"
    if os.environ.get("BVN_BAKE_SYMBOLS"):
        tool = build / "RelWithDebInfo" / tool.name
    try:
        lib = ct.CDLL(str(tool))
        ptr = ct.c_void_p
        u32, i32, size = ct.c_uint32, ct.c_int, ct.c_size_t
        lib.bvn_image_rgba.argtypes = [ct.c_char_p, u32, ct.POINTER(u32), ct.POINTER(u32), ptr, u32]
        lib.bvn_image_rgba.restype = i32
        lib.bvn_bitmap_span.argtypes = [ct.c_char_p, size, i32, i32, ct.POINTER(ct.c_int64),
                                        i32, ptr, size, i32, i32, i32, i32]
        lib.bvn_bitmap_span.restype = i32
        if hasattr(lib,"bvn_unpremultiply"):
            lib.bvn_unpremultiply.argtypes = [ptr, size, ct.c_char_p, size]
            lib.bvn_unpremultiply.restype = i32
        if hasattr(lib, "bvn_color_span") and hasattr(lib, "bvn_gradient_span"):
            span = [ptr, size, i32, i32, i32, i32]
            lib.bvn_color_span.argtypes = [u32] + span
            lib.bvn_color_span.restype = i32
            lib.bvn_gradient_span.argtypes = [ct.POINTER(ct.c_double), ct.POINTER(u32), i32, i32] + span
            lib.bvn_gradient_span.restype = i32
            if hasattr(lib, "bvn_gradient_span_ex"):
                lib.bvn_gradient_span_ex.argtypes = [
                    ct.POINTER(ct.c_double), ct.POINTER(u32), i32, i32, i32, i32, ct.c_double] + span
                lib.bvn_gradient_span_ex.restype = i32
        return lib
    except (OSError, AttributeError):
        return None


_native = _load()


def unpremultiply(pixels, alpha=None):
    if not _native or not hasattr(_native,"bvn_unpremultiply") or not pixels:
        return False
    if not isinstance(pixels, bytearray) or (alpha is not None and not isinstance(alpha, bytes)):
        return False
    dest = ct.c_uint8.from_buffer(pixels)
    return bool(_native.bvn_unpremultiply(ct.byref(dest),len(pixels),alpha,len(alpha or b"")))


def decode_image(data, width=0, height=0):
    if not _native or not data or len(data) > 0xffffffff:
        return None
    if not isinstance(data, bytes):
        data = bytes(data)
    guess = (width or 0) * (height or 0)
    cap = guess*4 if 0 < guess <= 64000000 else 0
    w, h = ct.c_uint32(), ct.c_uint32()
    for _ in range(2):
        pixels = (ct.c_uint8 * cap)() if cap else None
        status = _native.bvn_image_rgba(data,len(data),ct.byref(w),ct.byref(h),pixels,cap)
        if status == 1:
            return w.value, h.value, ct.string_at(pixels,w.value*h.value*4)
        if status != -1:
            return None
        cap = w.value*h.value*4
    return None


def _span(fill, *args):
    def span(buf, stride, left, right, y):
        if not isinstance(buf, bytearray) or not buf:
            return False
        dest = ct.c_uint8.from_buffer(buf)
        return bool(fill(*args, ct.byref(dest), len(buf), stride, left, right, y))
    return span


def color_span(color):
    if not isinstance(color, int) or not _native or not hasattr(_native, "bvn_color_span"):
        return None
    return _span(_native.bvn_color_span, color)


def gradient_span(matrix, scale, origin, stops, radial, spread=0, linear_rgb=False, focal=0.):
    if (not _native or not hasattr(_native, "bvn_gradient_span")
            or len(matrix) != 6 or not 1 <= len(stops) <= 15
            or any(not isinstance(r, int) or not 0 <= r <= 255 for r, _ in stops)):
        return None
    coords = (ct.c_double * 10)(*matrix, *scale, *origin)
    palette = (ct.c_uint32 * (2 * len(stops)))(*(v for stop in stops for v in stop))
    if spread or linear_rgb or focal:
        if not hasattr(_native, "bvn_gradient_span_ex"):
            return None
        return _span(_native.bvn_gradient_span_ex, coords, palette, len(stops), int(radial),
                     spread, int(linear_rgb), focal)
    return _span(_native.bvn_gradient_span, coords, palette, len(stops), int(radial))


def span_sampler(rgba, w, h, grid, clipped, smooth):
    if (not _native or not rgba or not isinstance(rgba,bytes) or len(rgba)!=w*h*4
            or len(grid)!=6 or any(abs(n)>2**44 for n in grid)):
        return None
    matrix = (ct.c_int64 * 6)(*grid)
    flags = int(clipped) | (int(smooth)<<1)
    return _span(_native.bvn_bitmap_span, ct.c_char_p(rgba), len(rgba), w, h, matrix, flags)
