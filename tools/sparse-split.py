#!/usr/bin/env python3
"""A raw image cut into Android sparse images that a fastboot can take one at a time.

Some bootloaders cannot take a large raw image: the OnePlus 9 Pro's fastboot (and fastboot 37 itself, bad_alloc
on a 4.6 GB file) failed on the iOS system image for userdata, and its bootloader has no `fetch`. The pieces made
here each cover the whole partition: DONT_CARE up to where the piece starts, its blocks (RAW, or FILL for runs of
zero blocks), DONT_CARE to the end. Flashed one after the other to the same partition they write the image.

  tools/sparse-split.py split RAW OUTDIR [--limit MB]     part00.simg, part01.simg, ... each under MB (default 200)
  tools/sparse-split.py verify OUTDIR [RAW]               the pieces put together: their blocks in order, the SHA-256
                                                          of what they write, and with RAW whether it is RAW's

Then, from fastbootd (`fastboot reboot fastboot`; the bootloader's own fastboot may refuse userdata):
  for p in OUTDIR/part*.simg; do fastboot flash userdata "$p" || break; done
"""
import argparse
import glob
import hashlib
import os
import struct
import sys

BS = 4096
MAGIC = 0xED26FF3A
RAW, FILL, DONT_CARE = 0xCAC1, 0xCAC2, 0xCAC3


def chunk(kind, blocks, data=b''):
    return struct.pack('<HHII', kind, 0, blocks, 12 + len(data)) + data


def split(raw, outdir, limit):
    size = os.path.getsize(raw)
    if size % BS:
        sys.exit(f'sparse-split: {raw}: {size} bytes, not whole blocks of {BS}')
    total = size // BS
    zero = bytes(BS)
    os.makedirs(outdir, exist_ok=True)
    with open(raw, 'rb') as f:
        blk = n = 0
        while blk < total:
            chunks, body, start = [], 0, blk
            if start:
                chunks.append(chunk(DONT_CARE, start))
            run_raw, run_zero = [], 0

            def flush():
                nonlocal run_zero
                if run_raw:
                    chunks.append(chunk(RAW, len(run_raw), b''.join(run_raw)))
                    run_raw.clear()
                if run_zero:
                    chunks.append(chunk(FILL, run_zero, b'\0\0\0\0'))
                    run_zero = 0

            while blk < total and body < limit - 2 * 2**20:
                b = f.read(BS)
                if b == zero:
                    if run_raw:
                        flush()
                    run_zero += 1
                else:
                    if run_zero:
                        flush()
                    run_raw.append(b)
                    body += BS
                blk += 1
            flush()
            if blk < total:
                chunks.append(chunk(DONT_CARE, total - blk))
            header = struct.pack('<IHHHHIIII', MAGIC, 1, 0, 28, 12, BS, total, len(chunks), 0)
            path = os.path.join(outdir, f'part{n:02d}.simg')
            with open(path, 'wb') as o:
                o.write(header)
                for c in chunks:
                    o.write(c)
            print(f'{path}: blocks {start}..{blk - 1}, {os.path.getsize(path) / 2**20:.0f} MiB', flush=True)
            n += 1


def verify(outdir, raw=None):
    h = hashlib.sha256()
    pos = total = 0
    parts = sorted(glob.glob(os.path.join(outdir, 'part*.simg')))
    if not parts:
        sys.exit(f'sparse-split: no part*.simg in {outdir}')
    for p in parts:
        with open(p, 'rb') as f:
            magic, _, _, _, _, bs, total, count, _ = struct.unpack('<IHHHHIIII', f.read(28))
            if magic != MAGIC or bs != BS:
                sys.exit(f'sparse-split: {p}: not a sparse image of {BS}-byte blocks')
            blk = 0
            for _ in range(count):
                kind, _, n, size = struct.unpack('<HHII', f.read(12))
                data = f.read(size - 12)
                if kind in (RAW, FILL):
                    if blk != pos:
                        sys.exit(f'sparse-split: {p}: writes block {blk}, the pieces before it end at {pos}')
                    h.update(data if kind == RAW else data * (n * bs // 4))
                    pos += n
                blk += n
            if blk != total:
                sys.exit(f'sparse-split: {p}: covers {blk} blocks of {total}')
    if pos != total:
        sys.exit(f'sparse-split: the pieces write {pos} blocks of {total}')
    print(f'{len(parts)} pieces, {pos} of {total} blocks -> {h.hexdigest()}')
    if raw:
        r = hashlib.sha256()
        with open(raw, 'rb') as f:
            for b in iter(lambda: f.read(1 << 20), b''):
                r.update(b)
        if r.hexdigest() != h.hexdigest():
            sys.exit(f'sparse-split: {raw} is {r.hexdigest()}: NOT what the pieces write')
        print(f'{raw}: the same')


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = a.add_subparsers(dest='command', required=True)
    s = sub.add_parser('split')
    s.add_argument('raw')
    s.add_argument('outdir')
    s.add_argument('--limit', type=int, default=200, help='MiB a piece stays under (default 200)')
    v = sub.add_parser('verify')
    v.add_argument('outdir')
    v.add_argument('raw', nargs='?')
    args = a.parse_args()
    if args.command == 'split':
        split(args.raw, args.outdir, args.limit * 2**20)
    else:
        verify(args.outdir, args.raw)


if __name__ == '__main__':
    main()
