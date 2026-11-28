"""sesd.py: the battle / capture sequence format (.bseq, "SESD") - parse, dump, write, and a check that every file of
the game reads and writes back byte for byte.

Layout (L9-WILD-BATTLE-PLAN.md, stage E4):
  header 0x10: "SESD", u32 version (3), u32 0, u32 length in frames
  records: 16-byte head - u32 start frame, u32 end frame, u16 target index, u16 target side (0x6e / 0x6f: the two
           sides' Pokemon; 0 otherwise), u16 0, u16 opcode - then a payload whose size depends on the opcode
           (PAYLOAD below: the game's own size table)
  end:     u32 0xffffffff, u32 0 (kept as the tail)

Usage:
  sesd.py check DIR_OR_FILES...      parse + write back every file, report the ones that differ or don't parse
  sesd.py dump FILE                  one line per record (opcode, frames, target, strings / words)
  sesd.py learn DIR_OR_FILES...      (research) the payload sizes the files imply
As a module: Sequence.read(bytes) -> .header, .records [Record(start, end, tindex, tside, op, payload)], .tail;
.write() -> bytes; Record.text(i) / set_text(i, s) for the payload's string fields.
"""
import glob
import os
import struct
import sys
from collections import Counter, defaultdict

HEAD = struct.Struct('<IIHHHH')
END = 0xffffffff
# opcode -> payload bytes: the game's own table (Pikachu 1.0.0 main at 0x7000f97e30, u32 per opcode, 0x00..0xe2)
PAYLOAD_TABLE = [
    0x0, 0x0, 0x2c, 0x3c, 0x40, 0x8, 0x4, 0x18, 0x1c, 0x14, 0x24, 0xc,
    0x8, 0x4, 0x4, 0x8, 0x8, 0x48, 0x48, 0x8, 0x8, 0x8, 0x4, 0x8,
    0x24, 0x8, 0x4c, 0x4, 0x1c, 0x4, 0xc, 0x4, 0x14, 0xc, 0x0, 0x3c,
    0x54, 0x2c, 0x4, 0x14, 0x14, 0x8, 0x18, 0x14, 0x224, 0x210, 0x248, 0x34,
    0x218, 0x4, 0x4, 0xc, 0x4, 0x0, 0x114, 0x0, 0x0, 0x20, 0x3c, 0x1c,
    0x28, 0x3c, 0x14, 0x14, 0x14, 0x30, 0x14, 0x1c, 0x48, 0x20, 0x4c, 0x4,
    0x10, 0x18, 0x0, 0x14, 0x0, 0x110, 0x10, 0x0, 0x20, 0x3c, 0x1c, 0x3c,
    0x14, 0x14, 0x14, 0x30, 0x14, 0x1c, 0x4, 0x48, 0x20, 0x54, 0x2c, 0x4,
    0x10, 0x34, 0x18, 0x4c, 0x44, 0x44, 0x108, 0x100, 0x4, 0x8, 0x40, 0x28,
    0x2c, 0x0, 0x14, 0x0, 0x44, 0x84, 0x40, 0x40, 0xc, 0x14, 0x1c, 0x18,
    0x18, 0x14, 0x10, 0x0, 0xc, 0x4, 0x4, 0x4, 0x8, 0x0, 0x14, 0x10,
    0x8, 0x4, 0x18, 0xc, 0x18, 0xc, 0xc, 0x14, 0x10, 0x0, 0x50, 0x48,
    0x10, 0x2c, 0x18, 0x10, 0x10, 0x10, 0x18, 0x18, 0x18, 0x1c, 0x18, 0x50,
    0x50, 0x14, 0x4, 0xc, 0x0, 0x18, 0x40, 0x8, 0x4, 0x18, 0x8, 0x4,
    0x4, 0x8, 0x44, 0xc, 0xc, 0x8, 0x8, 0x8, 0x0, 0x0, 0x10, 0xc,
    0x0, 0x4, 0x0, 0x4, 0x8, 0x8, 0x8, 0x8, 0x30, 0x4, 0x8, 0x4,
    0x4, 0x4, 0x4, 0x4, 0x4, 0x0, 0x8, 0x8, 0x8, 0x0, 0x8, 0x1c,
    0x8, 0x0, 0x14, 0x0, 0x1c, 0x8, 0x8, 0x8, 0x8, 0x4, 0x8, 0x18,
    0x18, 0x4, 0x10, 0x18, 0x18, 0x14, 0x14, 0x10, 0x10, 0x4, 0x8,
]
PAYLOAD = dict(enumerate(PAYLOAD_TABLE))
NAMES = {0x1c: 'move?', 0x26: 'op26', 0x2c: 'camera', 0x2e: 'camera2', 0x36: 'particle', 0x3a: 'ptcl-param',
         0x3d: 'attach', 0x3e: 'scale', 0x4d: 'model', 0x67: 'anim-cfg', 0x6a: 'anim', 0x70: 'sound', 0x7d: 'op7d'}


class Record:
    def __init__(self, start, end, tindex, tside, op, payload, pad=0):
        self.start, self.end, self.tindex, self.tside, self.op, self.payload, self.pad = start, end, tindex, tside, op, bytearray(payload), pad

    def bytes(self):
        return HEAD.pack(self.start, self.end, self.tindex, self.tside, self.pad, self.op) + bytes(self.payload)

    def strings(self):
        out = []
        p = self.payload
        i = 0
        while i < len(p):
            j = i
            while j < len(p) and 0x20 <= p[j] < 0x7f: j += 1
            if j - i >= 3 and (j == len(p) or p[j] == 0):
                out.append((i, p[i:j].decode()))
                i = j
            else:
                i += 1
        return out

    def describe(self):
        s = ' '.join(repr(t) for _, t in self.strings())
        if not s:
            n = len(self.payload) // 4
            words = struct.unpack_from(f'<{n}I', self.payload)
            s = ' '.join(f'{w:x}' for w in words[:12]) + (' ...' if n > 12 else '')
        tgt = f'{self.tindex}/{self.tside:#x}' if self.tside else f'{self.tindex}'
        return f'{self.op:#04x} {NAMES.get(self.op, ""):10} {self.start:4}-{self.end:<4} t {tgt:8} {s}'


class Sequence:
    def __init__(self, header, records, tail):
        self.header, self.records, self.tail = bytearray(header), records, bytes(tail)

    @property
    def frames(self): return struct.unpack_from('<I', self.header, 0xc)[0]

    @frames.setter
    def frames(self, n): struct.pack_into('<I', self.header, 0xc, n)

    @classmethod
    def read(cls, b, sizes=None):
        sizes = sizes or PAYLOAD
        if b[:4] != b'SESD': raise ValueError('not SESD')
        header = b[:0x10]
        recs, o = [], 0x10
        while True:
            if o + 4 <= len(b) and struct.unpack_from('<I', b, o)[0] == END:
                return cls(header, recs, b[o:])  # (the end: u32 0xffffffff, u32 0)
            if o + 16 > len(b): raise ValueError(f'no end marker (at {o:#x})')
            start, end, ti, ts, pad, op = HEAD.unpack_from(b, o)
            if op not in sizes: raise ValueError(f'opcode {op:#x} at {o:#x}: size unknown')
            n = sizes[op]
            recs.append(Record(start, end, ti, ts, op, b[o + 16:o + 16 + n], pad))
            o += 16 + n

    def write(self):
        return bytes(self.header) + b''.join(r.bytes() for r in self.records) + self.tail


def files_of(args):
    out = []
    for a in args:
        if os.path.isdir(a):
            out += sorted(glob.glob(os.path.join(a, '*.bseq')) + glob.glob(os.path.join(a, '*.SESD.bin')))
        else:
            out += glob.glob(a)
    return out


# verified by hand in ee006 (L9-WILD-BATTLE-PLAN.md): the seed the rest is learned from
SEED = {0x1c: 0x1c, 0x26: 0x4, 0x36: 0x114, 0x3a: 0x3c, 0x3e: 0x14, 0x4d: 0x110, 0x67: 0x100, 0x6a: 0x40, 0x70: 0x44,
        0x7d: 0x4, 0x51: 0x3c, 0x54: 0x14, 0x6e: 0x14}


def _plausible(b, q, frames):
    if q + 16 > len(b): return False
    s, e, ti, ts, pad, op = HEAD.unpack_from(b, q)
    if s == END: return True
    return s <= e <= frames + 2 and pad == 0 and op < 0x100 and ts in (0, 0x6e, 0x6f) and ti < 8


def learn_smallest(paths, rounds=30):
    """Payload sizes: every file walked whole; an unknown opcode takes the smallest size that lands on a strictly
    plausible head, voted at every occurrence in every file; each round sets every non-seed size to its majority."""
    data = [open(p, 'rb').read() for p in paths]
    data = [b for b in data if b[:4] == b'SESD' and len(b) > 0x30]
    sizes = dict(SEED)
    votes = defaultdict(Counter)
    for _ in range(rounds):
        votes = defaultdict(Counter)
        for b in data:
            frames = struct.unpack_from('<I', b, 0xc)[0]
            o = 0x10
            while o + 16 <= len(b) and _plausible(b, o, frames):
                start, end, ti, ts, pad, op = HEAD.unpack_from(b, o)
                if start == END: break
                n = sizes.get(op)
                if op not in SEED:
                    guess = next((m for m in range(0, 0x400, 4) if _plausible(b, o + 16 + m, frames)), None)
                    if guess is None: break
                    votes[op][guess] += 1
                    n = n if n is not None else guess
                o += 16 + n
        new = dict(SEED)
        for op, c in votes.items():
            if op not in SEED: new[op] = c.most_common(1)[0][0]
        if new == sizes: break
        sizes = new
    return sizes, votes


def _walk(b, o, sizes, frames, limit=64):
    """Records parsed from o with the known sizes before an unknown opcode or a bad head; -1 if it reached the end."""
    n = 0
    while n < limit:
        if not _plausible(b, o, frames): return n
        s, e, ti, ts, pad, op = HEAD.unpack_from(b, o)
        if s == END: return 1000 if o + 16 <= len(b) else n
        if op not in sizes: return n
        o += 16 + sizes[op]
        n += 1
    return n


def learn(paths):
    """Payload sizes: walk every file with the sizes known so far; at an unknown opcode try each size that lands on a
    plausible head and keep the one the walk goes furthest from (votes over all files, the majority wins), repeated
    until nothing new is learned."""
    data = [open(p, 'rb').read() for p in paths]
    data = [b for b in data if b[:4] == b'SESD' and len(b) > 0x30]
    sizes = dict(SEED)
    votes = defaultdict(Counter)
    for _ in range(400):
        round_votes = defaultdict(Counter)
        for b in data:
            frames = struct.unpack_from('<I', b, 0xc)[0]
            o = 0x20
            while o + 16 <= len(b) and _plausible(b, o, frames):
                start, end, ti, ts, pad, op = HEAD.unpack_from(b, o)
                if start == END: break
                if op in sizes:
                    o += 16 + sizes[op]
                    continue
                best, best_n = None, -1
                for n in range(0, 0x400, 4):
                    q = o + 16 + n
                    if q + 16 > len(b): break
                    if _plausible(b, q, frames):
                        k = _walk(b, q, sizes, frames)
                        if k > best_n: best, best_n = n, k
                if best is not None: round_votes[op][best] += 1
                break
        if not round_votes: break
        # adopt the opcode with the most agreeing votes this round (one at a time: each adoption improves later walks)
        op, c = max(round_votes.items(), key=lambda kv: kv[1].most_common(1)[0][1])
        sizes[op] = c.most_common(1)[0][0]
        votes[op] = c
    return sizes, votes


def main():
    global PAYLOAD
    cmd, args = sys.argv[1], sys.argv[2:]
    paths = files_of(args)
    if cmd == 'learn':
        PAYLOAD, votes = learn_smallest(paths if cmd != 'dump' else files_of([os.path.dirname(paths[0])]))
        if cmd == 'learn':
            for op in sorted(PAYLOAD):
                alt = ', '.join(f'{n:#x}x{k}' for n, k in votes[op].most_common(4))
                print(f'{op:#04x}: {PAYLOAD[op]:#x}   ({alt})')
            return
    if cmd == 'dump':
        s = Sequence.read(open(paths[0], 'rb').read())
        print(f'{paths[0]}: {s.frames} frames, header {bytes(s.header[0x10:0x20]).hex(" ", 4)}, {len(s.records)} records, tail {len(s.tail)} bytes')
        for r in s.records:
            print('  ' + r.describe())
        return
    if cmd == 'check':
        ok = bad = 0
        errs = Counter()
        for p in paths:
            b = open(p, 'rb').read()
            try:
                if Sequence.read(b).write() == b: ok += 1
                else: bad += 1; errs['differs'] += 1; print('differs', p)
            except ValueError as e:
                bad += 1
                errs[str(e).split(' at ')[0]] += 1
                print('fails  ', os.path.basename(p), e)
        print(f'{ok} round-trip byte for byte, {bad} not; {dict(errs)}')


if __name__ == '__main__':
    main()
