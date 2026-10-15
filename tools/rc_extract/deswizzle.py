"""GCN 1D-thin detiling (PS4, kTileModeThin_1dThin).

Micro tile = 8x8 BC blocks, tiles in raster order, blocks inside a tile
in Morton/Z-order. Reference: external/texture-doc/Texture_Format.md.
Pure interface: bytes in/out, block counts in BC blocks (pixels // 4).
"""

import numpy as np

TILE = 8


def _morton(lx: int, ly: int) -> int:
    m = 0
    for bit in range(3):  # 8 = 2**3
        m |= ((lx >> bit) & 1) << (bit * 2)
        m |= ((ly >> bit) & 1) << (bit * 2 + 1)
    return m


def _perm_map(w_blocks: int, h_blocks: int) -> np.ndarray:
    """perm[tiled_index] = linear_index for every BC block."""
    pw = (w_blocks + TILE - 1) // TILE  # tiles per row (padded width)
    perm = np.empty(w_blocks * h_blocks, dtype=np.int64)
    for by in range(h_blocks):
        for bx in range(w_blocks):
            tile = (by // TILE) * pw + (bx // TILE)
            morton = _morton(bx % TILE, by % TILE)
            perm[tile * TILE * TILE + morton] = by * w_blocks + bx
    return perm


def detile(data: bytes, w_blocks: int, h_blocks: int, elem: int = 16) -> bytes:
    """Tiled GCN -> linear. out[linear] = data[tiled], i.e. scatter by perm."""
    arr = np.frombuffer(data, dtype=np.uint8).reshape(-1, elem)
    out = np.empty_like(arr)
    out[_perm_map(w_blocks, h_blocks)] = arr
    return out.tobytes()[: w_blocks * h_blocks * elem]


def retile(data: bytes, w_blocks: int, h_blocks: int, elem: int = 16) -> bytes:
    """Linear -> tiled GCN (inverse of detile, for roundtrip tests)."""
    arr = np.frombuffer(data, dtype=np.uint8).reshape(-1, elem)
    return arr[_perm_map(w_blocks, h_blocks)].tobytes()
