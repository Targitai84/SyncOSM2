#!/usr/bin/env python3
"""Repair OV12 cells affected by the depth-12 region clipping bug.

By default creates and checks a new map directory. Use --in-place to replace
only affected files after staging them, with rollback on validation failure.
After an interruption run --recover on the source directory. In copy mode,
--link-unchanged shares unchanged regions with the source via hard links.
"""
import argparse
import math
import json
import re
import tempfile
import os
from pathlib import Path
import shutil
import struct
import subprocess
import zlib

HEADER = struct.Struct("<IIIIQ4iIII5I")
ENTRY = struct.Struct("<IIQIIII")
INFO = struct.Struct("<48s16sII4iIII8I")
REGION = struct.Struct("<Q4iI20s")
MAGIC = 0x4D534F53
MASK = (1 << 61) - 1


def directory(path):
    with path.open("rb") as f:
        h = list(HEADER.unpack(f.read(HEADER.size)))
        if h[0] != MAGIC or h[1] != 1:
            raise ValueError(f"Unsupported map file: {path}")
        f.seek(h[9])
        entries = [list(ENTRY.unpack(f.read(ENTRY.size))) for _ in range(h[3])]
    return h, entries


def read_block(path, entry):
    with path.open("rb") as f:
        f.seek(entry[3])
        data = f.read(entry[4])
    if len(data) != entry[4] or entry[1] not in (0, 8):
        raise ValueError(f"Invalid block in {path}")
    data = data if entry[1] == 0 else zlib.decompress(data, -15)
    if len(data) != entry[5] or zlib.crc32(data) != entry[6]:
        raise ValueError(f"Invalid block checksum in {path}")
    return data


def varint(data, pos):
    value = 0
    for shift in range(0, 70, 7):
        byte = data[pos]
        pos += 1
        value |= (byte & 127) << shift
        if byte < 128:
            return value, pos
    raise ValueError("Invalid varint")


def putvar(value):
    if value < 0:
        raise ValueError("Negative unsigned varint")
    out = bytearray()
    while value >= 128:
        out.append((value & 127) | 128)
        value >>= 7
    out.append(value)
    return out


def unzig(value):
    return (value >> 1) ^ -(value & 1)


def zig(value):
    return value * 2 if value >= 0 else -value * 2 - 1


def bounds(key):
    depth = (key >> 56) & 31
    if depth > 26:
        raise ValueError("Invalid cell depth")
    side = 1 << (26 - depth)
    x = -(1 << 25) + (key & 0xFFFFFFF) * side
    y = -(1 << 25) + ((key >> 28) & 0xFFFFFFF) * side
    return x, y, x + side, y + side


def inside(p, box, plane):
    return (p[0] >= box[0], p[0] <= box[2],
            p[1] >= box[1], p[1] <= box[3])[plane]


def intersection(a, b, axis, value):
    if a[axis] > b[axis]:
        a, b = b, a
    t = (value - a[axis]) / (b[axis] - a[axis])
    other = 1 - axis
    q = a[other] + t * (b[other] - a[other])
    return (value, q) if axis == 0 else (q, value)


def clean(points, box, closed):
    result = []
    for x, y in points:
        p = (max(box[0], min(box[2], math.floor(x + 0.5))),
             max(box[1], min(box[3], math.floor(y + 0.5))))
        if not result or p != result[-1]:
            result.append(p)
    if closed and len(result) > 1 and result[0] == result[-1]:
        result.pop()
    return result


def clip_polygon(points, box):
    for plane, (axis, value) in enumerate(
            ((0, box[0]), (0, box[2]), (1, box[1]), (1, box[3]))):
        if not points:
            break
        out = []
        for i, a in enumerate(points):
            b = points[(i + 1) % len(points)]
            ia, ib = inside(a, box, plane), inside(b, box, plane)
            if ia:
                out.append(a)
            if ia != ib:
                out.append(intersection(a, b, axis, value))
        points = out
    points = clean(points, box, True)
    return points if len(points) >= 3 else []


def clip_line(points, box):
    runs, current = [], None
    for a, b in zip(points, points[1:]):
        dx, dy = b[0] - a[0], b[1] - a[1]
        p = (-dx, dx, -dy, dy)
        q = (a[0] - box[0], box[2] - a[0],
             a[1] - box[1], box[3] - a[1])
        lo, hi, pl, ph, ok = 0.0, 1.0, -1, -1, True
        for k in range(4):
            if p[k] == 0:
                if q[k] < 0:
                    ok = False
                    break
            else:
                t = q[k] / p[k]
                if p[k] < 0:
                    if t > hi:
                        ok = False
                        break
                    if t > lo:
                        lo, pl = t, k
                else:
                    if t < lo:
                        ok = False
                        break
                    if t < hi:
                        hi, ph = t, k
        if not ok or lo >= hi:
            current = None
            continue
        start = (a[0] + lo * dx, a[1] + lo * dy)
        end = (a[0] + hi * dx, a[1] + hi * dy)
        limits = ((0, box[0]), (0, box[2]), (1, box[1]), (1, box[3]))
        if pl >= 0:
            start = intersection(a, b, *limits[pl])
        if ph >= 0:
            end = intersection(a, b, *limits[ph])
        if current is None or lo > 0:
            current = [start]
            runs.append(current)
        current.append(end)
        if hi < 1:
            current = None
    runs = [clean(run, box, False) for run in runs]
    return [run for run in runs if len(run) >= 2]


def encode_object(cls, flags, label, rings, box):
    if not rings:
        return b""
    flags = (flags | 2) if len(rings) > 1 else (flags & ~2)
    out = bytearray((cls, flags))
    if flags & 1:
        out.extend(putvar(label))
    if flags & 2:
        out.extend(putvar(len(rings)))
    for points in rings:
        out.extend(putvar(len(points)))
        x, y = box[0], box[1]
        for nx, ny in points:
            out.extend(putvar(zig(nx - x)))
            out.extend(putvar(zig(ny - y)))
            x, y = nx, ny
    return bytes(out)


def repair_cell(data, key):
    box = bounds(key)
    n, pos = varint(data, 0)
    for _ in range(n):
        length, pos = varint(data, pos)
        pos += length
        if pos > len(data):
            raise ValueError("Invalid string table")
    prefix = data[:pos]
    count, pos = varint(data, pos)
    objects, changed, removed = [], 0, 0
    for _ in range(count):
        start = pos
        cls, flags = data[pos:pos + 2]
        pos += 2
        if not 1 <= cls < 45:
            raise ValueError(f"Invalid class {cls}")
        label = None
        if flags & 1:
            label, pos = varint(data, pos)
        nr = 1
        if flags & 2:
            nr, pos = varint(data, pos)
        rings = []
        for _ in range(nr):
            size, pos = varint(data, pos)
            x, y = box[0], box[1]
            pts = []
            for _ in range(size):
                vx, pos = varint(data, pos)
                vy, pos = varint(data, pos)
                x += unzig(vx)
                y += unzig(vy)
                pts.append((x, y))
            rings.append(pts)
        outside = any(x < box[0] or x > box[2] or y < box[1] or y > box[3]
                      for ring in rings for x, y in ring)
        if not outside:
            objects.append(data[start:pos])
            continue
        changed += 1
        clipped = []
        for points in rings:
            if cls <= 9:
                ring = clip_polygon(points, box)
                if ring:
                    clipped.append(ring)
            elif cls >= 28:
                clipped.extend([[p] for p in points if
                                box[0] <= p[0] < box[2] and box[1] <= p[1] < box[3]])
            else:
                clipped.extend(clip_line(points, box))
        if clipped:
            objects.append(encode_object(cls, flags, label, clipped, box))
        else:
            removed += 1
    if pos != len(data):
        raise ValueError("Unexpected cell payload length")
    if not changed:
        return data, 0, 0
    return prefix + putvar(len(objects)) + b"".join(objects), changed, removed


def copy_prefix(src, dst, size):
    with src.open("rb") as fin, dst.open("xb") as fout:
        left = size
        while left:
            part = fin.read(min(left, 1024 * 1024))
            if not part:
                raise ValueError("Unexpected end of file")
            fout.write(part)
            left -= len(part)


def rewrite(src, dst, changes):
    h, entries = directory(src)
    copy_prefix(src, dst, h[9])
    with dst.open("r+b") as f:
        f.seek(0, os.SEEK_END)
        for index, data in changes.items():
            enc = zlib.compressobj(6, zlib.DEFLATED, -15)
            compressed = enc.compress(data) + enc.flush()
            method, payload = (8, compressed) if len(compressed) < len(data) else (0, data)
            entry = entries[index]
            entry[1] = method
            entry[3:7] = [f.tell(), len(payload), len(data), zlib.crc32(data)]
            f.write(payload)
        h[9] = f.tell()
        if h[9] + len(entries) * ENTRY.size >= 0xF0000000:
            raise ValueError("Rewritten file exceeds the format size limit")
        for entry in entries:
            f.write(ENTRY.pack(*entry))
        size = f.tell()
        f.seek(0)
        f.write(HEADER.pack(*h))
    return size


def repair_region(source, output, region_key):
    _, entries = directory(source)
    cells = [j for j, e in enumerate(entries) if e[0] == 2 and e[2] >> 61 == 2]
    if len(cells) != 1 or (entries[cells[0]][2] & MASK) != region_key:
        raise ValueError(f"Unexpected OV12 layout in {source.name}")
    j = cells[0]
    fixed, changed, removed = repair_cell(read_block(source, entries[j]), entries[j][2])
    if not changed:
        return None
    return rewrite(source, output, {j: fixed}), changed, removed


def journal(work, phase, names):
    tmp = work / "journal.tmp"
    with tmp.open("w", encoding="utf-8") as f:
        json.dump({"version": 1, "phase": phase, "files": names}, f)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, work / "journal.json")


def recover(src):
    work = src / ".repair-in-place"
    if work.is_symlink() or not work.is_dir():
        raise ValueError(f"No valid repair journal in {work}")
    state = json.loads((work / "journal.json").read_text(encoding="utf-8"))
    names = state["files"]
    if (state.get("version") != 1 or state.get("phase") not in
            ("preparing", "replacing", "validated") or
            len(set(names)) != len(names) or
            any(not re.fullmatch(r"index\.smi|r[0-3_]+\.smr", n) for n in names)):
        raise ValueError("Invalid repair journal; preserve the directory for manual recovery")
    if state["phase"] != "validated":
        for name in names:
            backup = work / "original" / name
            if backup.is_file():
                os.replace(backup, src / name)
                print(f"Restored {name}", flush=True)
    shutil.rmtree(work)


def save_check_log(src, work):
    log = work / "check.log"
    if not log.is_file():
        return
    fd, path = tempfile.mkstemp(prefix="repair-check-", suffix=".log", dir=src)
    os.close(fd)
    os.replace(log, path)
    print(f"Check log: {path}", flush=True)


def repair_in_place(src, exe, regions, names, targets, info, info_idx):
    work = src / ".repair-in-place"
    if work.exists():
        raise ValueError("An earlier repair exists. Run with --recover first")
    estimate = (src / "index.smi").stat().st_size + sum(
        (src / names[i]).stat().st_size for i in targets)
    if shutil.disk_usage(src).free < estimate * 1.1 + 1048576:
        raise ValueError("Insufficient free space for temporary replacement files")
    work.mkdir()
    (work / "new").mkdir()
    (work / "original").mkdir()
    files = []
    journal(work, "preparing", files)
    try:
        changed_total = removed_total = 0
        for i in targets:
            name = names[i]
            result = repair_region(src / name, work / "new" / name, regions[i][0])
            if result is None:
                continue
            size, changed, removed = result
            struct.pack_into("<I", info, INFO.size + i * REGION.size + 24, size)
            files.append(name)
            changed_total += changed
            removed_total += removed
        if files:
            rewrite(src / "index.smi", work / "new" / "index.smi",
                    {info_idx: bytes(info)})
            files.append("index.smi")  # Replace the index last.
        journal(work, "replacing", files)
        for name in files:
            os.replace(src / name, work / "original" / name)
            os.replace(work / "new" / name, src / name)
        print(f"Replaced {len(files)} files; clipped {changed_total} objects "
              f"({removed_total} outside). Running full check.", flush=True)
        result = subprocess.run([str(exe), "--check", str(src), "-log", str(work / "check.log")])
        save_check_log(src, work)
        if result.returncode:
            raise RuntimeError(f"Validation failed ({result.returncode}); restoring originals")
        journal(work, "validated", files)
    except BaseException:
        # If restoration itself fails, retain the journal and remaining originals.
        recover(src)
        raise
    shutil.rmtree(work)
    print(f"Validated map: {src}", flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("source", type=Path)
    ap.add_argument("destination", nargs="?", type=Path)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--in-place", action="store_true", help="Repair the source map after staging replacements")
    mode.add_argument("--recover", action="store_true", help="Restore an interrupted in-place repair")
    ap.add_argument("--mapmaker", type=Path,
                    help="Mapmaker executable used for the final full check")
    ap.add_argument("--link-unchanged", action="store_true",
                    help="Hard-link unchanged regions instead of copying them")
    args = ap.parse_args()
    src = args.source.resolve()
    if args.recover:
        if args.destination or args.link_unchanged:
            ap.error("--recover takes only the source directory")
        recover(src)
        print(f"Recovery complete: {src}")
        return
    if not args.mapmaker:
        ap.error("--mapmaker is required for repair")
    exe = args.mapmaker.resolve()
    if not exe.is_file():
        ap.error("Mapmaker executable not found")
    if args.in_place:
        if args.destination or args.link_unchanged:
            ap.error("--in-place does not accept a destination or --link-unchanged")
    else:
        if not args.destination:
            ap.error("A destination is required unless --in-place is used")
        dst = args.destination.resolve()
        if dst.exists() or dst == src or src in dst.parents or not dst.parent.is_dir():
            ap.error("Destination must be a new directory outside the source")
    index = src / "index.smi"
    _, entries = directory(index)
    info_idx = next(i for i, e in enumerate(entries) if e[0] == 1)
    info = bytearray(read_block(index, entries[info_idx]))
    nregions = INFO.unpack_from(info)[2]
    if len(info) != INFO.size + nregions * REGION.size:
        raise ValueError("Invalid region list")
    regions = [REGION.unpack_from(info, INFO.size + i * REGION.size)
               for i in range(nregions)]
    names = [r[6].split(b"\0", 1)[0].decode("ascii") for r in regions]
    if len(set(names)) != len(names) or any(Path(n).name != n or not n.endswith(".smr") for n in names):
        raise ValueError("Invalid region filenames")
    targets = [i for i, r in enumerate(regions) if (r[0] >> 56) & 31 == 12]
    print(f"{nregions} regions; {len(targets)} at depth 12", flush=True)
    if args.in_place:
        repair_in_place(src, exe, regions, names, targets, info, info_idx)
        return
    estimate = index.stat().st_size + sum((src / names[i]).stat().st_size for i in targets)
    if not args.link_unchanged:
        estimate = index.stat().st_size + sum((src / n).stat().st_size for n in names)
    if shutil.disk_usage(dst.parent).free < estimate * 1.1 + 1048576:
        ap.error("Insufficient free space for the selected copy mode")
    dst.mkdir()
    marker = dst / ".repair-incomplete"
    marker.write_text("Repair or validation has not completed.\n", encoding="utf-8")
    target_set = set(targets)
    sizes, total_objects, total_removed = {}, 0, 0
    for i, name in enumerate(names):
        source, output = src / name, dst / name
        if i in target_set:
            _, ents = directory(source)
            cells = [j for j, e in enumerate(ents) if e[0] == 2 and e[2] >> 61 == 2]
            if len(cells) != 1 or (ents[cells[0]][2] & MASK) != regions[i][0]:
                raise ValueError(f"Unexpected OV12 layout in {name}")
            j = cells[0]
            data = read_block(source, ents[j])
            fixed, changed, removed = repair_cell(data, ents[j][2])
            if changed:
                sizes[i] = rewrite(source, output, {j: fixed})
                total_objects += changed
                total_removed += removed
                print(f"{name}: {changed} clipped, {removed} outside", flush=True)
                continue
        if args.link_unchanged:
            os.link(source, output)
        else:
            shutil.copy2(source, output)
    for i, size in sizes.items():
        struct.pack_into("<I", info, INFO.size + i * REGION.size + 24, size)
    rewrite(index, dst / "index.smi", {info_idx: bytes(info)})
    if (src / "version.txt").is_file():
        shutil.copy2(src / "version.txt", dst / "version.txt")
    print(f"Rewritten {len(sizes)} regions; {total_objects} objects clipped "
          f"({total_removed} removed). Running full check.", flush=True)
    result = subprocess.run([str(exe), "--check", str(dst), "-log", str(dst / "repair-check.log")])
    if result.returncode:
        raise SystemExit(f"Validation failed ({result.returncode}); output remains marked incomplete")
    marker.unlink()
    print(f"Validated map: {dst}", flush=True)


if __name__ == "__main__":
    main()
