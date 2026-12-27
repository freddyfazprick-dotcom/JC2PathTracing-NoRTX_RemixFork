"""Makes the textures of your own copy of Portal 2 twice as large and sharper.

    python improve_textures.py "C:\\...\\steamapps\\common\\Portal 2" --preview 12     look at some first
    python improve_textures.py "C:\\...\\steamapps\\common\\Portal 2"                  do all of them
    python improve_textures.py "C:\\...\\steamapps\\common\\Portal 2" --remove         undo

The game's files are only read. The results go to a new folder of their own next to them. See README.md."""
import argparse
import collections
import concurrent.futures as cf
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

import valve

MARKER = "made_by_improve_textures.txt"
PAD = 16                                                           # pixels of surroundings, so that tiles still fit together
SKIP = ("vgui/", "console/", "hud/", "engine/", "dev/", "debug/", "editor/", "tools/", "particle/", "particles/",
        "sprites/", "effects/", "lights/", "correction/", "signage/hud", "models/weapons/v_hud")


def why_skip(name, tex, max_size):
    if name.removeprefix("materials/").startswith(SKIP):
        return "menu, effect or tool texture"
    if tex.flags & valve.FLAG_NOMIP or tex.mips < 2:
        return "drawn at one fixed size"
    if max(tex.width, tex.height) * 2 > max_size:
        return f"would be larger than {max_size}"
    if min(tex.width, tex.height) < 32:
        return "too small to have detail"
    if tex.frames > 16:
        return "long animation"
    return None


def pad(px, flags):
    """Adds what the game shows next to the texture: its other side, or its own edge where it does not repeat."""
    for axis, clamp in ((0, valve.FLAG_CLAMP_T), (1, valve.FLAG_CLAMP_S)):
        width = [(0, 0)] * px.ndim
        width[axis] = (PAD, PAD)
        px = np.pad(px, width, mode="edge" if flags & clamp else "wrap")
    return px


def resize(px, scale):
    """Each channel on its own, as floats, so that nothing is rounded or cut off on the way."""
    h, w = px.shape[0] * scale, px.shape[1] * scale
    return np.stack([np.asarray(Image.fromarray(px[..., c].astype(np.float32)).resize((w, h), Image.Resampling.LANCZOS))
                     for c in range(px.shape[2])], -1)


def halve(px):
    return (px[0::2, 0::2] + px[1::2, 0::2] + px[0::2, 1::2] + px[1::2, 1::2]) / 4


def blur(px, radius=4):
    """Average of the surroundings."""
    for axis in (0, 1):
        width = [(0, 0)] * px.ndim
        width[axis] = (radius + 1, radius)
        total = np.pad(px, width, mode="edge").cumsum(axis, dtype=np.float64)
        n = 2 * radius + 1
        px = (total[n:] - total[:-n] if axis == 0 else total[:, n:] - total[:, :-n]) / n
    return px.astype(np.float32)


def keep_faithful(big, small, fine=.5, rounds=2):
    """Pulls the large picture towards one that shrinks to the original: fully for colours, by half for single pixels,
    whose stair-steps would come back otherwise. Half was the closest to the truth on textures with a known large version."""
    for _ in range(rounds):
        off = small - halve(big)
        wide = blur(off)
        big = np.clip(big + resize(wide + fine * (off - wide), 2), 0, 255)
    return big


def roughness(grey):
    """How strong the finest detail of a surface is. Outlines are not roughness: the middle value of the surroundings
    ignores them, where an average would put speckles all along the edges of signs and letters."""
    off = np.abs(grey - blur(grey, 1))
    near = np.lib.stride_tricks.sliding_window_view(np.pad(off, 4, mode="edge"), (9, 9))[:, :, ::2, ::2]
    middle = np.median(near.reshape(*grey.shape, -1), axis=-1).astype(np.float32)
    return blur(middle, 1) * 1.48                                  # middle distance to standard deviation


def add_grain(big, small, strength=.6):
    """Upscalers leave rough surfaces too smooth. Adds grain as strong as the original's own finest detail at that spot,
    so flat areas stay flat. It cancels out in every 2x2 pixels: smaller sizes and colours do not change."""
    grey = small.mean(-1)
    rough = roughness(grey)
    noise = np.random.default_rng(1).normal(0, 1, big.shape[:2]).astype(np.float32)
    noise -= np.repeat(np.repeat(halve(noise), 2, 0), 2, 1)
    p = PAD * 2                                                    # the borders of a tile must continue on its other side
    noise = np.pad(noise[p:-p, p:-p], p, mode="wrap")
    return big + (strength * noise * np.repeat(np.repeat(rough, 2, 0), 2, 1))[..., None]


def finish(tex, original, upscaled):
    """original: (h, w, 4). upscaled: padded RGB at twice the size from the AI upscaler, or None."""
    small = pad(original, tex.flags).astype(np.float32)
    big = resize(small, 2)
    if tex.flags & valve.FLAG_NORMAL and not tex.flags & valve.FLAG_SSBUMP:
        n = big[..., :3] / 127.5 - 1
        big[..., :3] = (n / np.maximum(np.linalg.norm(n, axis=-1, keepdims=True), 1e-4) + 1) * 127.5
    elif not tex.flags & valve.FLAG_SSBUMP:
        rgb = keep_faithful(big[..., :3] if upscaled is None else upscaled.astype(np.float32), small[..., :3])
        big[..., :3] = add_grain(rgb, small[..., :3])
    p = PAD * 2
    return np.rint(np.clip(big[p:-p, p:-p], 0, 255)).astype(np.uint8)


def wants_ai(tex):
    return not tex.flags & (valve.FLAG_NORMAL | valve.FLAG_SSBUMP)


def run_ai(exe, model, pictures, work):
    """pictures: {key: padded RGB}. Gives {key: twice as large RGB}; pictures the upscaler did not return are missing."""
    src, dst = os.path.join(work, "in"), os.path.join(work, "out")
    for d in (src, dst):
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
    for key, px in pictures.items():
        Image.fromarray(px).save(os.path.join(src, f"{key}.png"), compress_level=1)
    r = subprocess.run([exe, "-i", src, "-o", dst, "-n", model, "-s", "4", "-f", "png"], capture_output=True, text=True, errors="replace")
    result = {}
    for key, px in pictures.items():
        path = os.path.join(dst, f"{key}.png")
        if os.path.isfile(path):
            big = np.asarray(Image.open(path).convert("RGB")).astype(np.float32)
            if big.shape[:2] == (px.shape[0] * 4, px.shape[1] * 4):
                result[key] = halve(big)
    if not result and pictures:
        raise RuntimeError("the AI upscaler gave nothing back. Its last words:\n" + (r.stderr or r.stdout)[-600:])
    return result


def make(job):
    data, ups = job
    tex = valve.Vtf(data)
    return tex.with_top([finish(tex, tex.frame(i), ups.get(i)) for i in range(tex.frames)])


def output_folder(game):
    """Our own folder if there is one, else the first free portal2_dlcN: the game reads these by itself, in order."""
    for i in range(3, 100):
        path = os.path.join(game, f"portal2_dlc{i}")
        if os.path.isfile(os.path.join(path, MARKER)) or not os.path.exists(path):
            return path
    raise SystemExit("no free portal2_dlc folder")


def preview(path, pairs):
    size, rows = 384, []
    for old, new in pairs:
        h, w = min(old.shape[0], 192), min(old.shape[1], 192)      # a detail, both at the same scale
        a = Image.fromarray(old[:h, :w, :3]).resize((size, size), Image.Resampling.NEAREST)
        b = Image.fromarray(new[:h * 2, :w * 2, :3]).resize((size, size), Image.Resampling.LANCZOS)
        rows.append(np.hstack([np.asarray(a), np.asarray(b)]))
    Image.fromarray(np.vstack(rows)).save(path)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Makes the textures of your own copy of Portal 2 twice as large and sharper.")
    ap.add_argument("game", help="the folder with portal2.exe")
    ap.add_argument("--upscaler", help="path of realesrgan-ncnn-vulkan.exe; without it a simpler sharpening is used")
    ap.add_argument("--model", default="realesrgan-x4plus")
    ap.add_argument("--max-size", type=int, default=1024, help="largest side a texture may get (default 1024)")
    ap.add_argument("--preview", type=int, metavar="N", help="only write preview.png with N textures, old next to new")
    ap.add_argument("--only", default="", help="only textures whose path contains this")
    ap.add_argument("--remove", action="store_true", help="delete the improved textures again")
    ap.add_argument("--jobs", type=int, default=max(1, min(8, (os.cpu_count() or 2) - 1)))
    args = ap.parse_args(argv)

    archives = valve.find_archives(args.game)
    if not archives:
        raise SystemExit(f"No portal2\\pak01_dir.vpk in {args.game}. Give the folder that holds portal2.exe.")
    out = output_folder(args.game)
    if args.remove:
        if not os.path.isfile(os.path.join(out, MARKER)):
            raise SystemExit("There are no improved textures to remove.")
        shutil.rmtree(out)
        print(f"Removed {out}. The game uses its own textures again.")
        return 0
    if args.upscaler and not os.path.isfile(args.upscaler):
        raise SystemExit(f"Upscaler not found: {args.upscaler}")

    where = {}
    for path in archives:
        vpk = valve.Vpk(path)
        where.update({n: vpk for n in vpk.files if n.startswith("materials/") and n.endswith(".vtf") and args.only.lower() in n})
    print(f"{len(where)} textures in {len(archives)} archives. " + ("AI upscaler: " + args.model if args.upscaler else "No AI upscaler given: simple sharpening."))

    names, skipped, done, before, after = sorted(where), collections.Counter(), 0, 0, 0
    if args.preview:                                               # spread over all folders, not just the first
        names = [names[i] for i in np.random.default_rng(1).permutation(len(names))]
    else:
        os.makedirs(out, exist_ok=True)
        with open(os.path.join(out, MARKER), "w") as f:
            f.write("improve_textures.py made this folder from your own game files. Delete it to undo. Do not share it.\n")
    pairs = []

    with tempfile.TemporaryDirectory() as work, cf.ProcessPoolExecutor(args.jobs) as pool:
        def flush(batch):
            nonlocal done, before, after
            pictures = {f"{b}_{i}": pad(tex.frame(i)[..., :3], tex.flags)
                        for b, (_, _, tex) in enumerate(batch) if args.upscaler and wants_ai(tex) for i in range(tex.frames)}
            big = run_ai(args.upscaler, args.model, pictures, work) if pictures else {}
            missing = len(pictures) - len(big)
            if missing:
                print(f"  {missing} pictures came back empty from the AI upscaler and got the simple sharpening")
            jobs = [(data, {i: big[f"{b}_{i}"] for i in range(tex.frames) if f"{b}_{i}" in big}) for b, (_, data, tex) in enumerate(batch)]
            for (name, data, tex), result in zip(batch, pool.map(make, jobs)):
                if args.preview:
                    pairs.append((tex.frame(0), valve.Vtf(result).frame(0)))
                else:
                    path = os.path.join(out, *name.split("/"))
                    os.makedirs(os.path.dirname(path), exist_ok=True)
                    with open(path + ".part", "wb") as f:
                        f.write(result)
                    os.replace(path + ".part", path)               # a stopped run never leaves half a texture
                done, before, after = done + 1, before + len(data), after + len(result)
            if not args.preview:
                print(f"  {done} done, now at {batch[-1][0]}", flush=True)

        batch = []
        for name in names:
            if not args.preview and os.path.isfile(os.path.join(out, *name.split("/"))):
                skipped["already done"] += 1
                continue
            try:
                data = where[name].read(name)
                tex = valve.Vtf(data)
                reason = why_skip(name, tex, args.max_size)
            except valve.Unsupported as e:
                reason = str(e)
            except OSError as e:
                reason = f"can not be read ({e.strerror})"
            if reason:
                skipped[reason] += 1
                continue
            batch.append((name, data, tex))
            if len(batch) == 32 or args.preview and len(pairs) + len(batch) == args.preview:
                flush(batch)
                batch = []
                if args.preview and len(pairs) >= args.preview:
                    break
        if batch:
            flush(batch)

    if args.preview:
        if not pairs:
            raise SystemExit("No texture qualified for the preview.")
        preview("preview.png", pairs)
        print(f"{len(pairs)} textures in {os.path.abspath('preview.png')}: the game's on the left, the improved ones on the right.")
        return 0
    print(f"{done} textures improved, {before / 1e6:.0f} MB became {after / 1e6:.0f} MB. Folder: {out}")
    for reason, n in skipped.most_common():
        print(f"  {n} left as they are: {reason}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
