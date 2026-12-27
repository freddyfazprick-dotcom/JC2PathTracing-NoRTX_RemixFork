"""Reads Valve's VPK archives, and adds one larger top size to a VTF texture."""
import os
import struct

import numpy as np

import bcn

FLAG_CLAMP_S, FLAG_CLAMP_T, FLAG_NORMAL, FLAG_NOMIP = 0x4, 0x8, 0x80, 0x100
FLAG_ENVMAP, FLAG_SSBUMP = 0x4000, 0x8000000
FORMATS = {0: "RGBA", 2: "RGB", 3: "BGR", 12: "BGRA", 13: "DXT1", 14: "DXT3", 15: "DXT5", 16: "BGRX", 20: "DXT1A"}


class Unsupported(Exception):
    """A texture that is left as it is; the text says why."""


class Vpk:
    def __init__(self, dir_path):
        self.path, self.files = dir_path, {}
        with open(dir_path, "rb") as f:
            magic, version, tree = struct.unpack("<III", f.read(12))
            if magic != 0x55AA1234 or version not in (1, 2):
                raise ValueError(f"{dir_path} is not a VPK archive this tool knows")
            if version == 2:
                f.read(16)
            self.data_start = f.tell() + tree
            data = f.read(tree)
        pos = 0

        def text():
            nonlocal pos
            end = data.index(b"\0", pos)
            s, pos = data[pos:end].decode("utf-8", "replace"), end + 1
            return s

        while ext := text():
            while folder := text():
                while name := text():
                    _, preload, archive, offset, length, _ = struct.unpack_from("<IHHIIH", data, pos)
                    pos += 18
                    full = f"{name}.{ext}" if folder == " " else f"{folder}/{name}.{ext}"
                    self.files[full.lower()] = (archive, offset, length, data[pos:pos + preload])
                    pos += preload

    def read(self, name):
        archive, offset, length, preload = self.files[name]
        if not length:
            return preload
        path = self.path if archive == 0x7FFF else f"{self.path[:-len('dir.vpk')]}{archive:03d}.vpk"
        with open(path, "rb") as f:
            f.seek(offset + (self.data_start if archive == 0x7FFF else 0))
            return preload + f.read(length)


def _bytes(fmt, w, h):
    return bcn.size(fmt, w, h) if fmt.startswith("DXT") else w * h * len(fmt)


class Vtf:
    """One texture. frame(i) gives its pixels; with_top(frames) gives the file with a new, twice as large top size.
    Everything that was in the file stays in it, byte for byte: the old top size becomes the second one."""

    def __init__(self, data):
        if data[:4] != b"VTF\0":
            raise Unsupported("not a VTF file")
        self.data = data
        major, minor, header = struct.unpack_from("<III", data, 4)
        self.width, self.height, self.flags, self.frames = struct.unpack_from("<HHIH", data, 16)
        code, self.mips, low, lw, lh = struct.unpack_from("<IBIBB", data, 52)
        depth = struct.unpack_from("<H", data, 63)[0] if minor >= 2 else 1
        if major != 7 or minor > 5:
            raise Unsupported(f"VTF version {major}.{minor}")
        if code not in FORMATS:
            raise Unsupported(f"pixel format {code}")
        if self.flags & FLAG_ENVMAP or depth > 1:
            raise Unsupported("cube map or volume")
        self.fmt = FORMATS[code]
        if self.fmt == "DXT1" and self.flags & 0x1000:
            self.fmt = "DXT1A"
        self.entries = []                                          # (where its offset is written, offset)
        if minor >= 3:
            start = None
            for i in range(struct.unpack_from("<I", data, 68)[0]):
                tag, offset = struct.unpack_from("<II", data, 80 + 8 * i)
                if tag >> 24 & 2:                                  # the number is the value itself, not a place in the file
                    continue
                self.entries.append((84 + 8 * i, offset))
                if tag & 0xFFFFFF == 0x30:
                    start = offset
            if start is None:
                raise Unsupported("no picture inside")
        else:
            start = header + (bcn.size("DXT1", lw, lh) if low == 13 and lw and lh else 0)
        total = sum(_bytes(self.fmt, max(1, self.width >> m), max(1, self.height >> m)) for m in range(self.mips)) * self.frames
        self.end = start + total
        if self.end > len(data) or not total:
            raise Unsupported("file is cut short")
        self.frame_bytes = _bytes(self.fmt, self.width, self.height)

    def frame(self, i):
        at = self.end - self.frame_bytes * (self.frames - i)
        raw = self.data[at:at + self.frame_bytes]
        if self.fmt.startswith("DXT"):
            return bcn.decode(raw, self.width, self.height, self.fmt)
        px = np.frombuffer(raw, np.uint8).reshape(self.height, self.width, -1)
        out = np.full((self.height, self.width, 4), 255, np.uint8)
        for c, name in enumerate(self.fmt):
            if name != "X":
                out[..., "RGBA".index(name)] = px[..., c]
        return out

    def with_top(self, frames):
        top = b""
        for px in frames:
            if px.shape != (self.height * 2, self.width * 2, 4):
                raise ValueError("the new top size must be exactly twice as large")
            if self.fmt.startswith("DXT"):
                top += bcn.encode(px, self.fmt)
            else:
                top += np.stack([px[..., 3 if c == "X" else "RGBA".index(c)] for c in self.fmt], -1).tobytes()
        out = bytearray(self.data[:self.end] + top + self.data[self.end:])
        struct.pack_into("<HH", out, 16, self.width * 2, self.height * 2)
        out[56] = self.mips + 1
        for at, offset in self.entries:
            if offset >= self.end:
                struct.pack_into("<I", out, at, offset + len(top))
        return bytes(out)


def find_archives(game):
    """The game's own archives, the one that wins last: base game, then its DLCs in order."""
    names = ["portal2"] + [f"portal2_dlc{i}" for i in range(1, 10)]
    paths = [os.path.join(game, n, "pak01_dir.vpk") for n in names]
    return [p for p in paths if os.path.isfile(p)]
