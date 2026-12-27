"""python portal2/textures/tests/test_textures.py  - made-up textures in a made-up game folder; no game files."""
import io
import os
import stat
import struct
import sys
import tempfile
import unittest

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import bcn
import improve_textures as tool
import valve


def picture(w, h, seed=0, alpha=False):
    """Tiles, seams and a little grain; repeats without a visible edge."""
    y, x = np.mgrid[0:h, 0:w]
    rng = np.random.default_rng(seed)
    base = 120 + 50 * np.sin(2 * np.pi * x / w * 3) * np.cos(2 * np.pi * y / h * 2)
    base[(x % 32 < 2) | (y % 32 < 2)] -= 70
    px = np.stack([base + 10, base, base - 15, np.full((h, w), 255.0)], -1)
    px[..., :3] += rng.normal(0, 4, (h, w, 1))
    if alpha:
        px[..., 3] = np.where((x // 16 + y // 16) % 2, 255, 0)
    return np.clip(px, 0, 255).astype(np.uint8)


def vtf(px, fmt="DXT1", minor=5, flags=0, frames=1, trailing=b""):
    """A texture file with all its smaller sizes. trailing: another resource behind the picture (7.3 and later)."""
    h, w = px.shape[:2]
    sizes, p = [], px
    while True:
        raw = bcn.encode(p, fmt) if fmt.startswith("DXT") else np.stack([p[..., "RGBA".index(c)] for c in fmt], -1).tobytes()
        sizes.insert(0, raw * frames)
        if max(p.shape[:2]) == 1:
            break
        p = np.asarray(Image.fromarray(p).resize((max(1, p.shape[1] // 2), max(1, p.shape[0] // 2)), Image.Resampling.BOX))
    low = b"\x11" * bcn.size("DXT1", 16, 16)
    code = {v: k for k, v in valve.FORMATS.items()}[fmt]
    header = 80 if minor < 3 else 80 + 8 * (3 if trailing else 2)
    head = struct.pack("<4sIIIHHIHH4x3f4xfIBIBBH", b"VTF\0", 7, minor, header, w, h, flags, frames, 0, .2, .2, .2, 1.0, code, len(sizes), 13, 16, 16, 1)
    body = b"".join(sizes)
    if minor >= 3:
        res = struct.pack("<II", 0x01, header) + struct.pack("<II", 0x30, header + len(low))
        if trailing:
            res += struct.pack("<II", 0x44564B, header + len(low) + len(body))
        head = head.ljust(68, b"\0") + struct.pack("<I8x", len(res) // 8) + res
    return head.ljust(header, b"\0") + low + body + trailing


def write_vpk(folder, files, version):
    os.makedirs(folder, exist_ok=True)
    tree, archive = b"", b""
    for name, data in files.items():
        path, file = name.rsplit("/", 1)
        stem, ext = file.rsplit(".", 1)
        small = data[:10]                                          # the start of a file can sit in the directory itself
        tree += ext.encode() + b"\0" + path.encode() + b"\0" + stem.encode() + b"\0"
        tree += struct.pack("<IHHIIH", 0, len(small), 0, len(archive), len(data) - 10, 0xFFFF) + small + b"\0\0"
        archive += data[10:]
    tree += b"\0"
    head = struct.pack("<III", 0x55AA1234, version, len(tree)) + (b"\0" * 16 if version == 2 else b"")
    for name, data in (("pak01_dir.vpk", head + tree), ("pak01_000.vpk", archive)):
        with open(os.path.join(folder, name), "wb") as f:
            f.write(data)


def read(path):
    with open(path, "rb") as f:
        return f.read()


def dds(raw, w, h, fourcc):
    return struct.pack("<4s7I44x2I4s5I5I", b"DDS ", 124, 0x81007, h, w, len(raw), 0, 0, 32, 4, fourcc, 0, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0) + raw


class Blocks(unittest.TestCase):
    def test_decoder_agrees_with_pillow(self):
        rng = np.random.default_rng(3)
        for fmt in ("DXT1A", "DXT3", "DXT5"):
            raw = rng.integers(0, 256, bcn.size(fmt, 64, 32), np.uint8).tobytes()
            ref = np.asarray(Image.open(io.BytesIO(dds(raw, 64, 32, fmt[:4].encode()))).convert("RGBA")).astype(int)
            mine = bcn.decode(raw, 64, 32, fmt).astype(int)
            self.assertLessEqual(np.abs(ref - mine).max(), 2, fmt)

    def test_encoder_quality(self):
        for fmt in ("DXT1", "DXT3", "DXT5"):
            px = picture(128, 64)
            err = bcn.decode(bcn.encode(px, fmt), 128, 64, fmt).astype(float) - px
            self.assertGreater(10 * np.log10(255 ** 2 / (err[..., :3] ** 2).mean()), 33, fmt)

    def test_flat_and_see_through_blocks(self):
        for v in (0, 7, 128, 255):
            px = np.full((8, 8, 4), v, np.uint8)
            px[..., 3] = 255
            for fmt in ("DXT1", "DXT5"):
                got = bcn.decode(bcn.encode(px, fmt), 8, 8, fmt)
                self.assertLessEqual(np.abs(got.astype(int) - px).max(), 5)
        px = picture(64, 64, alpha=True)
        px[:16, :16, 3] = np.indices((16, 16)).sum(0) % 2 * 255    # holes inside a block
        got = bcn.decode(bcn.encode(px, "DXT1A"), 64, 64, "DXT1A")
        self.assertTrue((got[..., 3] == px[..., 3]).all())


class Textures(unittest.TestCase):
    def test_old_sizes_stay_untouched(self):
        for minor, fmt, trailing, frames in ((2, "DXT1", b"", 1), (4, "DXT5", b"", 1), (5, "DXT1", b"extra data", 3), (5, "BGR", b"tail", 1), (5, "DXT1A", b"", 1)):
            data = vtf(picture(64, 128, alpha=fmt == "DXT1A"), fmt, minor, 0x1000 if fmt == "DXT1A" else 0, frames, trailing)
            tex = valve.Vtf(data)
            tops = [tool.finish(tex, tex.frame(i), None) for i in range(frames)]
            new = tex.with_top(tops)
            got = valve.Vtf(new)
            start = struct.unpack_from("<I", data, 12)[0]
            self.assertEqual((got.width, got.height, got.mips, got.frames), (128, 256, tex.mips + 1, frames))
            self.assertEqual(new[start:tex.end], data[start:tex.end])
            self.assertTrue(new.endswith(trailing))
            if trailing:                                           # the resource behind the picture is still found
                offset = struct.unpack_from("<I", new, 80 + 8 * 2 + 4)[0]
                self.assertEqual(new[offset:], trailing)
            seen, shown = got.frame(0).astype(int), tops[0][..., 3] >= 128
            self.assertLess(np.abs(seen - tops[0])[..., :3][shown].mean(), 4)
            if fmt == "DXT1A":                                     # this format only knows solid and see-through
                self.assertTrue(((seen[..., 3] >= 128) == shown).all())
            else:
                self.assertLess(np.abs(seen - tops[0])[..., 3].mean(), 4)

    def test_colours_stay_the_games_own(self):
        tex = valve.Vtf(vtf(picture(64, 64), "BGR"))
        px = tex.frame(0)
        odd = np.clip(tool.resize(tool.pad(px, 0)[..., :3].astype(np.float32), 2) * .8 + 40, 0, 255)      # an upscaler that shifts colours
        big = tool.finish(tex, px, odd)
        self.assertLess(np.abs(tool.halve(big.astype(np.float32))[..., :3] - px[..., :3]).mean(), 1.5)

    def test_grain_only_where_the_original_is_rough(self):
        px = np.full((64, 64, 4), 255, np.uint8)
        px[..., :3] = 120
        px[:, 32:, :3] = np.random.default_rng(5).integers(90, 150, (64, 32, 1))
        small = tool.pad(px, 0)[..., :3].astype(np.float32)
        plain = tool.resize(small, 2)
        grain = tool.add_grain(plain, small) - plain
        inner = grain[tool.PAD * 2:-tool.PAD * 2, tool.PAD * 2:-tool.PAD * 2]
        self.assertEqual(np.abs(inner[:, 20:40]).max(), 0)
        self.assertGreater(inner[:, 80:110].std(), 3)
        self.assertLess(np.abs(tool.halve(grain)).max(), 1e-3)

    def test_no_grain_along_hard_edges(self):
        y, x = np.mgrid[0:96, 0:96]                                # a sign: dark shapes on a clean, light plate
        px = np.full((96, 96, 4), 255, np.uint8)
        px[..., :3] = np.where((x - 48) ** 2 + (y - 48) ** 2 < 900, 10, 235)[..., None]
        px[8:12, :, :3] = 10                                       # and a thin line
        small = tool.pad(px, 0)[..., :3].astype(np.float32)
        plain = tool.resize(small, 2)
        self.assertLess(np.abs(tool.add_grain(plain, small) - plain).max(), 2)

    def test_tiles_still_fit_together(self):
        y, x = np.mgrid[0:64, 0:64]
        px = np.full((64, 64, 4), 255, np.uint8)
        px[..., :3] = (128 + 90 * np.sin(2 * np.pi * (x + y) / 64))[..., None]
        big = tool.finish(valve.Vtf(vtf(px, "BGR")), px, None).astype(int)
        inside = np.abs(np.diff(big[..., 0], axis=1)).max()
        self.assertLessEqual(np.abs(big[:, 0, 0] - big[:, -1, 0]).max(), inside + 2)

    def test_normal_maps_keep_unit_length(self):
        rng = np.random.default_rng(1)
        n = np.dstack([rng.normal(0, .3, (64, 64, 2)), np.ones((64, 64))])
        n /= np.linalg.norm(n, axis=-1, keepdims=True)
        px = np.dstack([(n + 1) * 127.5, np.full((64, 64), 99)]).astype(np.uint8)
        tex = valve.Vtf(vtf(px, "RGBA", flags=valve.FLAG_NORMAL))
        big = tool.finish(tex, px, None)
        self.assertLess(np.abs(np.linalg.norm(big[..., :3] / 127.5 - 1, axis=-1) - 1).max(), .03)
        self.assertFalse(tool.wants_ai(tex))
        self.assertTrue((big[..., 3] == 99).all())

    def test_broken_files_are_refused(self):
        good = vtf(picture(64, 64))
        for bad in (b"", b"RIFF" + good[4:], good[:-200], vtf(picture(64, 64), flags=valve.FLAG_ENVMAP)):
            with self.assertRaises(valve.Unsupported):
                valve.Vtf(bad)


class WholeRun(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.game = os.path.join(self.tmp.name, "Portal 2")
        old = vtf(picture(64, 64, 1))
        self.files = {"materials/made_up/wall.vtf": vtf(picture(64, 64, 2)), "materials/made_up/floor.vtf": vtf(picture(128, 64, 3), "DXT5", trailing=b"kv"),
                      "materials/vgui/button.vtf": old, "materials/made_up/huge.vtf": vtf(picture(1024, 64)), "materials/made_up/broken.vtf": old[:300],
                      "materials/made_up/bumps.vtf": vtf(picture(64, 64), flags=valve.FLAG_NORMAL), "materials/made_up/wall.vmt": b"LightmappedGeneric {}"}
        write_vpk(os.path.join(self.game, "portal2"), {**self.files, "materials/made_up/wall.vtf": old}, 1)
        write_vpk(os.path.join(self.game, "portal2_dlc1"), {"materials/made_up/wall.vtf": self.files["materials/made_up/wall.vtf"]}, 2)
        os.makedirs(os.path.join(self.game, "portal2_dlc3"))       # another mod's folder

    def snapshot(self):
        return {os.path.join(d, f): read(os.path.join(d, f)) for d, _, fs in os.walk(self.game) for f in fs}

    def test_run_resume_and_remove(self):
        before = self.snapshot()
        self.assertEqual(tool.main([self.game, "--jobs", "2"]), 0)
        out = os.path.join(self.game, "portal2_dlc4")
        made = {os.path.relpath(os.path.join(d, f), out).replace(os.sep, "/") for d, _, fs in os.walk(out) for f in fs}
        self.assertEqual(made, {tool.MARKER, "materials/made_up/wall.vtf", "materials/made_up/floor.vtf", "materials/made_up/bumps.vtf"})
        wall = valve.Vtf(read(os.path.join(out, "materials/made_up/wall.vtf")))
        newest = valve.Vtf(self.files["materials/made_up/wall.vtf"])
        self.assertEqual(wall.data[104:newest.end], newest.data[104:])        # the DLC's version won, not the base game's
        path = os.path.join(out, "materials/made_up/floor.vtf")
        os.remove(path)
        stamp = os.stat(os.path.join(out, "materials/made_up/wall.vtf")).st_mtime_ns
        tool.main([self.game, "--jobs", "2"])
        self.assertTrue(os.path.isfile(path))
        self.assertEqual(os.stat(os.path.join(out, "materials/made_up/wall.vtf")).st_mtime_ns, stamp)
        tool.main([self.game, "--remove"])
        self.assertEqual(self.snapshot(), before)
        self.assertTrue(os.path.isdir(os.path.join(self.game, "portal2_dlc3")))

    @unittest.skipIf(os.name == "nt", "the stand-in upscaler is a script")
    def test_with_an_upscaler(self):
        exe = os.path.join(self.tmp.name, "fake")
        with open(exe, "w") as f:
            f.write(f"#!{sys.executable}\nimport os,sys\nfrom PIL import Image\na=sys.argv\ni,o=a[a.index('-i')+1],a[a.index('-o')+1]\n"
                    "for n in sorted(os.listdir(i))[1:]:\n    p=Image.open(os.path.join(i,n)); p.resize((p.width*4,p.height*4)).save(os.path.join(o,n))\n")
        os.chmod(exe, os.stat(exe).st_mode | stat.S_IXUSR)
        self.assertEqual(tool.main([self.game, "--jobs", "1", "--upscaler", exe]), 0)      # one picture never comes back
        self.assertTrue(os.path.isfile(os.path.join(self.game, "portal2_dlc4/materials/made_up/floor.vtf")))
        with open(exe, "w") as f:
            f.write("#!/bin/sh\necho no Vulkan device >&2\nexit 1\n")
        tool.main([self.game, "--remove"])
        with self.assertRaisesRegex(RuntimeError, "no Vulkan device"):
            tool.main([self.game, "--jobs", "1", "--upscaler", exe])

    def test_wrong_folder(self):
        with self.assertRaises(SystemExit):
            tool.main([self.tmp.name])

    def test_preview_writes_nothing_into_the_game(self):
        before, here = self.snapshot(), os.getcwd()
        os.chdir(self.tmp.name)
        self.addCleanup(os.chdir, here)
        tool.main([self.game, "--preview", "2", "--jobs", "1"])
        self.assertEqual(Image.open(io.BytesIO(read("preview.png"))).size, (768, 768))
        self.assertEqual(self.snapshot(), before)


if __name__ == "__main__":
    unittest.main()
