"""DXT1/DXT3/DXT5 blocks to pixels and back, with numpy only. Pixels are uint8 arrays of shape (height, width, 4)."""
import numpy as np

BLOCK_BYTES = {"DXT1": 8, "DXT1A": 8, "DXT3": 16, "DXT5": 16}       # DXT1A: DXT1 whose see-through pixels count


def _to_blocks(img):
    h, w = img.shape[:2]
    img = np.pad(img, ((0, -h % 4), (0, -w % 4), (0, 0)), mode="edge")
    h, w = img.shape[:2]
    return img.reshape(h // 4, 4, w // 4, 4, 4).swapaxes(1, 2).reshape(-1, 16, 4)


def _from_blocks(blocks, w, h):
    bw, bh = (w + 3) // 4, (h + 3) // 4
    return blocks.reshape(bh, bw, 4, 4, 4).swapaxes(1, 2).reshape(bh * 4, bw * 4, 4)[:h, :w]


def _expand565(c):
    c = c.astype(np.int32)
    r, g, b = c >> 11 & 31, c >> 5 & 63, c & 31
    return np.stack([r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2], -1)


def _pack565(rgb):
    q = np.rint(np.clip(rgb, 0, 255) * np.array([31, 63, 31]) / 255).astype(np.int32)
    return (q[..., 0] << 11 | q[..., 1] << 5 | q[..., 2]).astype(np.uint16)


def _palette(c0, c1, allow_three):
    a, b = _expand565(c0), _expand565(c1)
    four = np.stack([a, b, (2 * a + b) // 3, (a + 2 * b) // 3], 1)
    if not allow_three:
        return four
    three = np.stack([a, b, (a + b) // 2, np.zeros_like(a)], 1)
    return np.where((c0 > c1)[:, None, None], four, three)


def _alpha_palette(a0, a1):
    a0, a1 = a0.astype(np.int32), a1.astype(np.int32)
    eight = np.stack([a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)], 1)
    six = np.stack([a0, a1] + [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [np.zeros_like(a0), np.full_like(a0, 255)], 1)
    return np.where((a0 > a1)[:, None], eight, six)


def size(fmt, w, h):
    return ((w + 3) // 4) * ((h + 3) // 4) * BLOCK_BYTES[fmt]


def decode(data, w, h, fmt):
    raw = np.frombuffer(data, np.uint8).reshape(-1, BLOCK_BYTES[fmt])
    col = raw[:, -8:].copy()
    ends, bits = col[:, :4].copy().view("<u2"), col[:, 4:].copy().view("<u4")
    idx = (bits >> (2 * np.arange(16, dtype=np.uint32)) & 3).astype(np.intp)
    dxt1 = fmt.startswith("DXT1")
    out = np.full((len(raw), 16, 4), 255, np.uint8)
    out[..., :3] = np.take_along_axis(_palette(ends[:, 0], ends[:, 1], dxt1), idx[..., None], 1)
    if fmt == "DXT1A":
        out[..., 3] = np.where((ends[:, :1] <= ends[:, 1:]) & (idx == 3), 0, 255)
    elif fmt == "DXT3":
        out[..., 3] = np.stack([raw[:, :8] & 15, raw[:, :8] >> 4], -1).reshape(-1, 16) * 17
    elif fmt == "DXT5":
        b = raw[:, 2:8].astype(np.uint64) @ (np.uint64(1) << np.arange(0, 48, 8, dtype=np.uint64))
        ai = (b[:, None] >> (3 * np.arange(16, dtype=np.uint64)) & np.uint64(7)).astype(np.intp)
        out[..., 3] = np.take_along_axis(_alpha_palette(raw[:, 0], raw[:, 1]), ai, 1)
    return _from_blocks(out, w, h)


def _nearest(px, pal):
    d = ((px[:, :, None, :] - pal[:, None, :, :].astype(np.float32)) ** 2).sum(-1)
    idx = d.argmin(-1)
    return idx, np.take_along_axis(d, idx[..., None], -1)[..., 0]


def _encode_colour(px, solid):
    """px: (n, 16, 3) float; solid: (n, 16) bool, False = a see-through pixel."""
    n = len(px)
    w = solid.astype(np.float32)[..., None]
    total = np.maximum(w.sum(1), 1)
    mean = (px * w).sum(1) / total
    d = (px - mean[:, None]) * w
    cov = np.einsum("nij,nik->njk", d, d)
    axis = np.linalg.eigh(cov)[1][:, :, -1]
    t = np.einsum("nij,nj->ni", d, axis)
    lo, hi = np.where(solid, t, np.inf).min(1), np.where(solid, t, -np.inf).max(1)
    empty = ~solid.any(1)
    lo, hi = np.where(empty, 0, lo), np.where(empty, 0, hi)
    holes = ~solid.all(1)
    e0, e1 = mean + axis * hi[:, None], mean + axis * lo[:, None]
    best_err = np.full(n, np.inf, np.float32)
    best = [np.zeros(n, np.uint16), np.zeros(n, np.uint16), np.zeros((n, 16), np.intp)]
    share4, share3 = np.array([1, 0, 2 / 3, 1 / 3], np.float32), np.array([1, 0, .5, 0], np.float32)
    for step in range(3):
        a, b = _pack565(e0), _pack565(e1)
        # four colours need c0 > c1, three colours and see-through need c0 <= c1
        c0, c1 = np.where(holes, np.minimum(a, b), np.maximum(a, b)), np.where(holes, np.maximum(a, b), np.minimum(a, b))
        pal = _palette(c0, c1, True)
        usable = pal.astype(np.float32)
        usable[c0 <= c1, 3] = 1e6                                  # never pick black/see-through for a solid pixel
        idx, err = _nearest(px, usable)
        err = (err * solid).sum(1)
        idx = np.where(solid, idx, 3)
        better = err < best_err
        best_err = np.where(better, err, best_err)
        best = [np.where(better, c0, best[0]), np.where(better, c1, best[1]), np.where(better[:, None], idx, best[2])]
        if step == 2:
            break
        # least squares: the two ends that fit these choices best
        s = np.where((c0 > c1)[:, None], share4[idx], share3[idx]) * solid
        r = (1 - s) * solid
        aa, bb, ab = (s * s).sum(1), (r * r).sum(1), (s * r).sum(1)
        det = aa * bb - ab * ab
        ok = det > 1e-3
        det = np.where(ok, det, 1)[:, None]
        xa, xb = np.einsum("ni,nij->nj", s, px), np.einsum("ni,nij->nj", r, px)
        p0, p1 = _expand565(c0).astype(np.float32), _expand565(c1).astype(np.float32)
        e0 = np.where(ok[:, None], (xa * bb[:, None] - xb * ab[:, None]) / det, p0)
        e1 = np.where(ok[:, None], (xb * aa[:, None] - xa * ab[:, None]) / det, p1)
    return best


def encode(img, fmt):
    blocks = _to_blocks(img)
    out = []
    for i in range(0, len(blocks), 16384):                         # in parts, to keep the memory small
        b = blocks[i:i + 16384]
        n = len(b)
        solid = b[..., 3] >= 128 if fmt == "DXT1A" else np.ones((n, 16), bool)
        c0, c1, idx = _encode_colour(b[..., :3].astype(np.float32), solid)
        if not fmt.startswith("DXT1"):                             # DXT3 and DXT5 always read four colours
            idx = np.where((c0 <= c1)[:, None], 0, idx)
        raw = np.zeros((n, BLOCK_BYTES[fmt]), np.uint8)
        raw[:, -8:-4] = np.stack([c0, c1], 1).astype("<u2").view(np.uint8)
        bits = (idx.astype(np.uint32) << (2 * np.arange(16, dtype=np.uint32))).sum(1).astype("<u4")
        raw[:, -4:] = bits[:, None].view(np.uint8)
        a = b[..., 3].astype(np.int32)
        if fmt == "DXT3":
            q = ((a * 15 + 127) // 255).reshape(n, 8, 2)
            raw[:, :8] = q[..., 0] | q[..., 1] << 4
        elif fmt == "DXT5":
            hi, lo = a.max(1), a.min(1)
            pal = _alpha_palette(hi, lo)
            ai = np.abs(a[:, :, None] - pal[:, None, :]).argmin(-1).astype(np.uint64)
            v = (ai << (3 * np.arange(16, dtype=np.uint64))).sum(1, dtype=np.uint64)
            raw[:, 0], raw[:, 1] = hi, lo
            raw[:, 2:8] = v.astype("<u8")[:, None].view(np.uint8)[:, :6]
        out.append(raw.tobytes())
    return b"".join(out)
