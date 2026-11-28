"""A small pure-Python AArch64 interpreter for gen.py's jump-table resolution.

gen.py runs short windows of guest code (the address arithmetic between a bounds check and a `br`) once per index
value to collect the table's targets. This module executes exactly that kind of code: integer data processing,
loads/stores, branches, and the scalar/vector FP and SIMD instructions those windows contain, with ARMv8.0
semantics (FPCR = 0: round to nearest, no flush to zero, NaNs propagated, default NaN only when one is generated).

Contract:
- `MemoryFault`: an access (data or instruction fetch) outside the mapped regions. Raised before the instruction
  writes any register (or base writeback); only a store pair / 128-bit store can have written its first part, as
  under QEMU (Unicorn), which this matches. The caller treats it like a failed emulation.
- `UnsupportedInstruction`: an encoding this interpreter doesn't implement (or an unallocated one). Never caught by
  the generator: a table must not be dropped silently because its code could not be run.

Decoding is strict (whole-field masks per instruction class), and decoded instructions are cached by encoding.
"""
import math
import struct
from fractions import Fraction

from lifter import bits, decode_bit_masks, ones, ror, sext
from lifter import Unsupported as _LifterUnsupported
from simd_c import simd_expand_imm, vfp_expand_imm

M32 = 0xFFFFFFFF
M64 = (1 << 64) - 1
M128 = (1 << 128) - 1
ZR = 31  # index of the zero register in Interpreter.r (always 0 between instructions)
SP = 32  # index of the stack pointer in Interpreter.r


class MemoryFault(Exception):
    pass


class UnsupportedInstruction(Exception):
    pass


def _cond_table():
    t = []
    for c in range(16):
        row = []
        for f in range(16):
            n, z, cy, v = f >> 3, (f >> 2) & 1, (f >> 1) & 1, f & 1
            b = c >> 1
            r = (z, cy, n, v, cy and not z, n == v, n == v and not z, True)[b]
            if c & 1 and c != 15:
                r = not r
            row.append(bool(r))
        t.append(row)
    return t


COND = _cond_table()  # COND[cond][nzcv]


def _add_flags(x, y, carry, size):
    """AddWithCarry: (result, NZCV) for size-bit operands."""
    mask = (1 << size) - 1
    u = x + y + carry
    r = u & mask
    top = size - 1
    n = r >> top
    v = (x >> top) == (y >> top) and n != (x >> top)
    return r, (n << 3) | ((r == 0) << 2) | ((u > mask) << 1) | v


def _shift(v, typ, amt, size):
    mask = (1 << size) - 1
    if typ == 0:
        return (v << amt) & mask
    if typ == 1:
        return v >> amt
    if typ == 2:
        return (sext(v, size) >> amt) & mask
    return ror(v, amt, size)


def _extend(v, option, size):
    """ExtendReg without the shift: UXTB..UXTX, SXTB..SXTX of a register value."""
    w = 8 << (option & 3)
    v &= (1 << w) - 1
    if option & 4:
        v = sext(v, w)
    return v & ((1 << size) - 1)


# ------------------------------------------------------------------ floating point (bit patterns)

class _Fmt:
    def __init__(self, n, e):
        self.n, self.e, self.f = n, e, n - e - 1
        self.sign = 1 << (n - 1)
        self.exp_mask = ones(e) << self.f
        self.frac_mask = ones(self.f)
        self.quiet = 1 << (self.f - 1)
        self.bias = (1 << (e - 1)) - 1
        self.default_nan = self.exp_mask | self.quiet
        self.inf = self.exp_mask
        self.st = struct.Struct('<f' if n == 32 else '<d')
        self.si = struct.Struct('<I' if n == 32 else '<Q')

    def is_nan(self, b):
        return (b & self.exp_mask) == self.exp_mask and b & self.frac_mask

    def is_snan(self, b):
        return self.is_nan(b) and not b & self.quiet

    def is_inf(self, b):
        return (b & ~self.sign) == self.inf

    def is_zero(self, b):
        return not b & ~self.sign

    def value(self, b):
        """Python float of a non-NaN pattern (exact: f32 and f64 values are doubles)."""
        return self.st.unpack(self.si.pack(b))[0]

    def pattern(self, x):
        """Pattern of a Python float rounded to this format (round to nearest even); NaN -> default NaN."""
        if x != x:
            return self.default_nan
        try:
            return self.si.unpack(self.st.pack(x))[0]
        except OverflowError:  # (finite double beyond the f32 range: rounds to infinity)
            return self.inf | (self.sign if x < 0 else 0)

    def round_exact(self, q):
        """Pattern of the exact rational q rounded to this format (round to nearest even); q != 0."""
        neg = q < 0
        if neg:
            q = -q
        num, den = q.numerator, q.denominator
        e = num.bit_length() - den.bit_length()
        if (num << max(0, -e)) < (den << max(0, e)):
            e -= 1  # now 2^e <= q < 2^(e+1)
        emin = 1 - self.bias
        e = max(e, emin)
        sh = self.f - e  # q * 2^sh: the significand, as an integer with f+1 bits (fewer when subnormal)
        if sh >= 0:
            m, r = divmod(num << sh, den)
            d = den
        else:
            d = den << -sh
            m, r = divmod(num, d)
        if 2 * r > d or (2 * r == d and m & 1):
            m += 1
        if m >> (self.f + 1):  # rounding carried into the next binade
            m >>= 1
            e += 1
        sign = self.sign if neg else 0
        if e > self.bias:
            return sign | self.inf
        if m >> self.f:
            return sign | ((e + self.bias) << self.f) | (m & self.frac_mask)
        return sign | m  # subnormal (e == emin)

    def exact(self, b):
        """Exact rational of a finite pattern."""
        return Fraction(self.value(b))


F32 = _Fmt(32, 8)
F64 = _Fmt(64, 11)


def _process_nans(fmt, *ops):
    """FPProcessNaNs: the first signalling NaN (quietened), else the first quiet NaN, else None."""
    for b in ops:
        if fmt.is_snan(b):
            return b | fmt.quiet
    for b in ops:
        if fmt.is_nan(b):
            return b
    return None


def _fp_binop(fmt, op, a, b):
    nan = _process_nans(fmt, a, b)
    if nan is not None:
        return nan
    x, y = fmt.value(a), fmt.value(b)
    if op == 0:
        r = x * y
    elif op == 1:
        if y == 0.0:
            if x == 0.0:
                return fmt.default_nan
            return fmt.inf | ((a ^ b) & fmt.sign)
        r = x / y
    elif op == 2:
        r = x + y
    elif op == 3:
        r = x - y
    else:
        raise AssertionError(op)
    # (single precision: the double result rounded again is the correctly rounded f32 for + - * /)
    return fmt.pattern(r)


def _fp_minmax(fmt, a, b, is_max, nm):
    if fmt.is_nan(a) or fmt.is_nan(b):
        if nm:
            qa = fmt.is_nan(a) and not fmt.is_snan(a)
            qb = fmt.is_nan(b) and not fmt.is_snan(b)
            if qa and not fmt.is_nan(b):
                return b
            if qb and not fmt.is_nan(a):
                return a
        return _process_nans(fmt, a, b)
    x, y = fmt.value(a), fmt.value(b)
    if x == y == 0.0:
        sa, sb = a & fmt.sign, b & fmt.sign
        return (sa & sb) if is_max else (sa | sb)
    if is_max:
        return a if x > y else b
    return a if x < y else b


def _fp_muladd(fmt, addend, op1, op2):
    """FPMulAdd: addend + op1 * op2 with one rounding."""
    s = fmt.sign
    inf1, inf2, infa = fmt.is_inf(op1), fmt.is_inf(op2), fmt.is_inf(addend)
    zero1, zero2, zeroa = fmt.is_zero(op1), fmt.is_zero(op2), fmt.is_zero(addend)
    infzero = (inf1 and zero2) or (zero1 and inf2)
    if fmt.is_nan(addend) and not fmt.is_snan(addend) and infzero:
        return fmt.default_nan
    nan = _process_nans(fmt, addend, op1, op2)
    if nan is not None:
        return nan
    sign_a = addend & s
    sign_p = (op1 ^ op2) & s
    infp = inf1 or inf2
    if infzero or (infa and infp and sign_a != sign_p):
        return fmt.default_nan
    if infa:
        return addend
    if infp:
        return fmt.inf | sign_p
    zerop = zero1 or zero2
    if zeroa and zerop and sign_a == sign_p:
        return sign_a
    q = fmt.exact(addend) + fmt.exact(op1) * fmt.exact(op2)
    return fmt.round_exact(q) if q else 0


def _fp_rsqrt_step(fmt, op1, op2):
    """FRSQRTS: (3 - op1 * op2) / 2, fused (the negated op1 takes part in NaN propagation)."""
    op1 ^= fmt.sign
    if (fmt.is_inf(op1) and fmt.is_zero(op2)) or (fmt.is_zero(op1) and fmt.is_inf(op2)):
        return fmt.pattern(1.5)
    nan = _process_nans(fmt, op1, op2)
    if nan is not None:
        return nan
    if fmt.is_inf(op1) or fmt.is_inf(op2):
        return fmt.inf | ((op1 ^ op2) & fmt.sign)
    q = (3 + fmt.exact(op1) * fmt.exact(op2)) / 2
    return fmt.round_exact(q) if q else 0


def _fp_compare(fmt, a, b):
    """NZCV of FCMP a, b."""
    if fmt.is_nan(a) or fmt.is_nan(b):
        return 0b0011
    x, y = fmt.value(a), fmt.value(b)
    if x == y:
        return 0b0110
    return 0b1000 if x < y else 0b0010


def _fp_to_int(fmt, b, size, signed):
    """FCVTZS / FCVTZU: round toward zero, saturating; NaN -> 0."""
    if fmt.is_nan(b):
        return 0
    lo, hi = (-(1 << (size - 1)), (1 << (size - 1)) - 1) if signed else (0, (1 << size) - 1)
    if fmt.is_inf(b):
        v = lo if b & fmt.sign else hi
    else:
        v = min(max(math.trunc(fmt.value(b)), lo), hi)
    return v & ((1 << size) - 1)


def _int_to_fp(fmt, v):
    return fmt.round_exact(Fraction(v)) if v else 0


def _lanes(v, esize, count):
    m = (1 << esize) - 1
    return [(v >> (i * esize)) & m for i in range(count)]


def _join(vals, esize):
    r = 0
    for i, x in enumerate(vals):
        r |= x << (i * esize)
    return r


# ------------------------------------------------------------------ the interpreter

class Interpreter:
    """AArch64 register file, flat mapped memory regions and a single-step executor.

    r[0..30] = X0..X30, r[31] = zero register, r[32] = SP; nzcv = flags as a 4-bit value; v[0..31] = 128-bit V
    registers. Registers and memory persist across steps until the owner changes them.
    """

    def __init__(self):
        self.r = [0] * 33
        self.nzcv = 0
        self.v = [0] * 32
        self.regions = []  # (lo, hi, bytearray)
        self._decoded = {}

    def map(self, base, data):
        """Map `data` (a bytearray, used in place: stores modify it) at guest address `base`."""
        self.regions.append((base, base + len(data), data))

    def _region(self, addr, size):
        for lo, hi, buf in self.regions:
            if lo <= addr and addr + size <= hi:
                return buf, addr - lo
        raise MemoryFault(f'unmapped access of {size} bytes at {addr:#x}')

    def read(self, addr, size):
        buf, off = self._region(addr, size)
        return int.from_bytes(buf[off:off + size], 'little')

    def write(self, addr, size, value):
        buf, off = self._region(addr, size)
        buf[off:off + size] = (value & ((1 << (8 * size)) - 1)).to_bytes(size, 'little')

    def step(self, pc):
        """Execute the instruction at pc; returns the next pc."""
        w = self.read(pc, 4)
        fn = self._decoded.get(w)
        if fn is None:
            try:
                fn = _decode(w)
            except (UnsupportedInstruction, _LifterUnsupported) as e:
                raise UnsupportedInstruction(f'AArch64 instruction {w:08x} at {pc:#x} not supported by the '
                                             f'jump-table interpreter (tools/a64interp.py): {e}') from None
            self._decoded[w] = fn
        nxt = fn(self, pc)
        self.r[ZR] = 0
        return nxt


def _unsupported(w):
    raise UnsupportedInstruction('unimplemented or unallocated encoding')


# ------------------------------------------------------------------ decoders

def _decode(w):
    op0 = bits(w, 25, 4)
    if op0 & 0b1110 == 0b1000:
        return _dp_imm(w)
    if op0 & 0b1110 == 0b1010:
        return _branch(w)
    if op0 & 0b0101 == 0b0100:
        return _ldst(w)
    if op0 & 0b0111 == 0b0101:
        return _dp_reg(w)
    if op0 & 0b0111 == 0b0111:
        return _simd_fp(w)
    return _unsupported(w)


def _dp_imm(w):
    sf = w >> 31
    size = 64 if sf else 32
    mask = (1 << size) - 1
    rd, rn = w & 31, bits(w, 5, 5)
    if (w & 0x1F000000) == 0x10000000:  # ADR / ADRP
        imm = sext((bits(w, 5, 19) << 2) | bits(w, 29, 2), 21)
        if sf:
            imm <<= 12

            def adrp(c, pc):
                c.r[rd] = ((pc & ~0xFFF) + imm) & M64
                return pc + 4
            return adrp

        def adr(c, pc):
            c.r[rd] = (pc + imm) & M64
            return pc + 4
        return adr
    if (w & 0x1F800000) == 0x11000000:  # ADD/SUB (immediate)
        op, S = bits(w, 30, 1), bits(w, 29, 1)
        imm = bits(w, 10, 12) << (12 * bits(w, 22, 1))
        n = SP if rn == 31 else rn
        if not S:
            d = SP if rd == 31 else rd
            if op:
                def sub_imm(c, pc):
                    R = c.r
                    R[d] = (R[n] - imm) & mask
                    return pc + 4
                return sub_imm

            def add_imm(c, pc):
                R = c.r
                R[d] = (R[n] + imm) & mask
                return pc + 4
            return add_imm
        y, carry = ((~imm) & mask, 1) if op else (imm, 0)

        def addsub_imm_flags(c, pc):
            R = c.r
            R[rd], c.nzcv = _add_flags(R[n] & mask, y, carry, size)
            return pc + 4
        return addsub_imm_flags
    if (w & 0x1F800000) == 0x12000000:  # logical (immediate)
        opc, N = bits(w, 29, 2), bits(w, 22, 1)
        if not sf and N:
            return _unsupported(w)
        imm = decode_bit_masks(N, bits(w, 10, 6), bits(w, 16, 6), size, True)[0]
        d = rd if opc == 3 else (SP if rd == 31 else rd)

        def logical_imm(c, pc):
            R = c.r
            x = R[rn] & mask
            if opc == 0 or opc == 3:
                r = x & imm
            elif opc == 1:
                r = x | imm
            else:
                r = x ^ imm
            R[d] = r
            if opc == 3:
                c.nzcv = ((r >> (size - 1)) << 3) | ((r == 0) << 2)
            return pc + 4
        return logical_imm
    if (w & 0x1F800000) == 0x12800000:  # move wide
        opc, hw = bits(w, 29, 2), bits(w, 21, 2)
        if opc == 1 or (not sf and hw >= 2):
            return _unsupported(w)
        sh = hw * 16
        imm = bits(w, 5, 16) << sh
        if opc == 3:
            keep = mask & ~(0xFFFF << sh)

            def movk(c, pc):
                R = c.r
                R[rd] = (R[rd] & keep) | imm
                return pc + 4
            return movk
        val = imm if opc == 2 else (~imm) & mask

        def movzn(c, pc):
            c.r[rd] = val
            return pc + 4
        return movzn
    if (w & 0x1F800000) == 0x13000000:  # bitfield
        opc, N, immr, imms = bits(w, 29, 2), bits(w, 22, 1), bits(w, 16, 6), bits(w, 10, 6)
        if opc == 3 or N != sf or (not sf and (immr >= 32 or imms >= 32)):
            return _unsupported(w)
        wmask, tmask = decode_bit_masks(N, imms, immr, size, False)

        def bitfield(c, pc):
            R = c.r
            src = R[rn] & mask
            bot = ror(src, immr, size) & wmask
            if opc == 0:  # SBFM
                top = mask if (src >> imms) & 1 else 0
                r = (top & ~tmask) | (bot & tmask)
            elif opc == 1:  # BFM
                dst = R[rd] & mask
                bot = (dst & ~wmask) | bot
                r = (dst & ~tmask) | (bot & tmask)
            else:  # UBFM
                r = bot & tmask
            R[rd] = r & mask
            return pc + 4
        return bitfield
    if (w & 0x1F800000) == 0x13800000:  # EXTR
        lsb, rm = bits(w, 10, 6), bits(w, 16, 5)
        if bits(w, 29, 2) or bits(w, 21, 1) or bits(w, 22, 1) != sf or (not sf and lsb >= 32):
            return _unsupported(w)

        def extr(c, pc):
            R = c.r
            R[rd] = ((((R[rn] & mask) << size) | (R[rm] & mask)) >> lsb) & mask
            return pc + 4
        return extr
    return _unsupported(w)


def _branch(w):
    if (w & 0x7C000000) == 0x14000000:  # B / BL
        off = sext(w & 0x03FFFFFF, 26) * 4
        if w >> 31:
            def bl(c, pc):
                c.r[30] = pc + 4
                return (pc + off) & M64
            return bl
        return lambda c, pc: (pc + off) & M64
    if (w & 0xFF000010) == 0x54000000:  # B.cond
        off = sext(bits(w, 5, 19), 19) * 4
        row = COND[w & 15]
        return lambda c, pc: (pc + off) & M64 if row[c.nzcv] else pc + 4
    if (w & 0x7E000000) == 0x34000000:  # CBZ / CBNZ
        mask = M64 if w >> 31 else M32
        rt, nz = w & 31, bits(w, 24, 1)
        off = sext(bits(w, 5, 19), 19) * 4
        return lambda c, pc: (pc + off) & M64 if bool(c.r[rt] & mask) == bool(nz) else pc + 4
    if (w & 0x7E000000) == 0x36000000:  # TBZ / TBNZ
        rt, nz = w & 31, bits(w, 24, 1)
        bit = (bits(w, 31, 1) << 5) | bits(w, 19, 5)
        off = sext(bits(w, 5, 14), 14) * 4
        return lambda c, pc: (pc + off) & M64 if ((c.r[rt] >> bit) & 1) == nz else pc + 4
    base = w & 0xFFFFFC1F
    rn = bits(w, 5, 5)
    if base in (0xD61F0000, 0xD65F0000):  # BR / RET
        return lambda c, pc: c.r[rn]
    if base == 0xD63F0000:  # BLR
        def blr(c, pc):
            t = c.r[rn]
            c.r[30] = pc + 4
            return t
        return blr
    if (w & 0xFFFFF01F) == 0xD503201F or ((w & 0xFFFFF09F) == 0xD503309F and bits(w, 5, 2) != 3):
        # hints (NOP, ...); DSB / DMB / ISB
        return lambda c, pc: pc + 4
    return _unsupported(w)


def _dp_reg(w):
    sf = w >> 31
    size = 64 if sf else 32
    mask = (1 << size) - 1
    rd, rn, rm = w & 31, bits(w, 5, 5), bits(w, 16, 5)
    top = size - 1
    if (w & 0x1F000000) == 0x0A000000:  # logical (shifted register)
        opc, typ, inv, amt = bits(w, 29, 2), bits(w, 22, 2), bits(w, 21, 1), bits(w, 10, 6)
        if not sf and amt >= 32:
            return _unsupported(w)

        def logical_reg(c, pc):
            R = c.r
            y = _shift(R[rm] & mask, typ, amt, size)
            if inv:
                y ^= mask
            x = R[rn] & mask
            if opc == 0 or opc == 3:
                r = x & y
            elif opc == 1:
                r = x | y
            else:
                r = x ^ y
            R[rd] = r
            if opc == 3:
                c.nzcv = ((r >> top) << 3) | ((r == 0) << 2)
            return pc + 4
        return logical_reg
    if (w & 0x1F200000) == 0x0B000000:  # ADD/SUB (shifted register)
        op, S, typ, amt = bits(w, 30, 1), bits(w, 29, 1), bits(w, 22, 2), bits(w, 10, 6)
        if typ == 3 or (not sf and amt >= 32):
            return _unsupported(w)

        def addsub_reg(c, pc):
            R = c.r
            y = _shift(R[rm] & mask, typ, amt, size)
            x = R[rn] & mask
            if S:
                R[rd], c.nzcv = _add_flags(x, (~y) & mask, 1, size) if op else _add_flags(x, y, 0, size)
            else:
                R[rd] = (x - y if op else x + y) & mask
            return pc + 4
        return addsub_reg
    if (w & 0x1F200000) == 0x0B200000:  # ADD/SUB (extended register)
        op, S, option, amt = bits(w, 30, 1), bits(w, 29, 1), bits(w, 13, 3), bits(w, 10, 3)
        if bits(w, 22, 2) or amt > 4:
            return _unsupported(w)
        n = SP if rn == 31 else rn
        d = rd if S else (SP if rd == 31 else rd)

        def addsub_ext(c, pc):
            R = c.r
            y = (_extend(R[rm], option, size) << amt) & mask
            x = R[n] & mask
            if S:
                R[d], c.nzcv = _add_flags(x, (~y) & mask, 1, size) if op else _add_flags(x, y, 0, size)
            else:
                R[d] = (x - y if op else x + y) & mask
            return pc + 4
        return addsub_ext
    if (w & 0x1FE0FC00) == 0x1A000000:  # ADC / SBC (and the flag-setting forms)
        op, S = bits(w, 30, 1), bits(w, 29, 1)

        def adc(c, pc):
            R = c.r
            y = R[rm] & mask
            r, f = _add_flags(R[rn] & mask, (~y) & mask if op else y, (c.nzcv >> 1) & 1, size)
            R[rd] = r
            if S:
                c.nzcv = f
            return pc + 4
        return adc
    if (w & 0x1FE00000) == 0x1A400000:  # CCMN / CCMP (register or immediate)
        if not bits(w, 29, 1) or bits(w, 10, 1) or bits(w, 4, 1):
            return _unsupported(w)
        op, is_imm, row, nzcv = bits(w, 30, 1), bits(w, 11, 1), COND[bits(w, 12, 4)], w & 15

        def ccmp(c, pc):
            if row[c.nzcv]:
                R = c.r
                y = rm if is_imm else R[rm] & mask
                c.nzcv = (_add_flags(R[rn] & mask, (~y) & mask, 1, size) if op else
                          _add_flags(R[rn] & mask, y, 0, size))[1]
            else:
                c.nzcv = nzcv
            return pc + 4
        return ccmp
    if (w & 0x1FE00000) == 0x1A800000:  # conditional select
        if bits(w, 29, 1) or bits(w, 11, 1):
            return _unsupported(w)
        op, o2, row = bits(w, 30, 1), bits(w, 10, 1), COND[bits(w, 12, 4)]

        def csel(c, pc):
            R = c.r
            if row[c.nzcv]:
                R[rd] = R[rn] & mask
            else:
                y = R[rm] & mask
                if op:
                    y ^= mask
                if o2:
                    y += 1
                R[rd] = y & mask
            return pc + 4
        return csel
    if (w & 0x7FE00000) == 0x1AC00000:  # data processing (2 source)
        opcode = bits(w, 10, 6)
        if opcode in (2, 3):
            signed = opcode == 3

            def div(c, pc):
                R = c.r
                x, y = R[rn] & mask, R[rm] & mask
                if signed:
                    x, y = sext(x, size), sext(y, size)
                if y == 0:
                    R[rd] = 0
                else:
                    q = abs(x) // abs(y)
                    R[rd] = (q if (x < 0) == (y < 0) else -q) & mask
                return pc + 4
            return div
        if 8 <= opcode <= 11:
            typ = opcode - 8

            def shiftv(c, pc):
                R = c.r
                R[rd] = _shift(R[rn] & mask, typ, R[rm] % size, size)
                return pc + 4
            return shiftv
        return _unsupported(w)
    if (w & 0x7FFF0000) == 0x5AC00000:  # data processing (1 source)
        opcode = bits(w, 10, 6)
        if opcode == 0:  # RBIT
            def rbit(c, pc):
                c.r[rd] = int(format(c.r[rn] & mask, f'0{size}b')[::-1], 2)
                return pc + 4
            return rbit
        if opcode in (1, 2, 3) and not (opcode == 3 and not sf):  # REV16, REV32 / REV (W), REV (X)
            chunk = {1: 2, 2: 4, 3: 8}[opcode]

            def rev(c, pc):
                b = (c.r[rn] & mask).to_bytes(size // 8, 'little')
                c.r[rd] = int.from_bytes(b''.join(b[i:i + chunk][::-1] for i in range(0, len(b), chunk)), 'little')
                return pc + 4
            return rev
        if opcode == 4:  # CLZ
            def clz(c, pc):
                c.r[rd] = size - (c.r[rn] & mask).bit_length()
                return pc + 4
            return clz
        if opcode == 5:  # CLS
            def cls(c, pc):
                x = c.r[rn] & mask
                c.r[rd] = size - 1 - ((x ^ (x >> 1)) & (mask >> 1)).bit_length()
                return pc + 4
            return cls
        return _unsupported(w)
    if (w & 0x1F000000) == 0x1B000000:  # data processing (3 source)
        if bits(w, 29, 2):
            return _unsupported(w)
        op31, o0, ra = bits(w, 21, 3), bits(w, 15, 1), bits(w, 10, 5)
        if op31 == 0:
            def madd(c, pc):
                R = c.r
                p = (R[rn] & mask) * (R[rm] & mask)
                R[rd] = ((R[ra] - p) if o0 else (R[ra] + p)) & mask
                return pc + 4
            return madd
        if not sf:
            return _unsupported(w)
        if op31 in (1, 5):
            signed = op31 == 1

            def maddl(c, pc):
                R = c.r
                x, y = R[rn] & M32, R[rm] & M32
                if signed:
                    x, y = sext(x, 32), sext(y, 32)
                R[rd] = ((R[ra] - x * y) if o0 else (R[ra] + x * y)) & M64
                return pc + 4
            return maddl
        if op31 in (2, 6) and not o0:
            signed = op31 == 2

            def mulh(c, pc):
                R = c.r
                x, y = R[rn], R[rm]
                if signed:
                    x, y = sext(x, 64), sext(y, 64)
                R[rd] = ((x * y) >> 64) & M64
                return pc + 4
            return mulh
        return _unsupported(w)
    return _unsupported(w)


# ------------------------------------------------------------------ loads and stores

def _gpr_access(size, opc):
    """(bytes, signed, result width, is_load) of a GPR load/store, or None for PRFM."""
    nbytes = 1 << size
    if opc == 0:
        return nbytes, False, 64, False
    if opc == 1:
        return nbytes, False, 64, True
    if opc == 2:
        if size == 3:
            return None
        return nbytes, True, 64, True
    if size >= 2:
        raise UnsupportedInstruction('unallocated load/store')
    return nbytes, True, 32, True


def _ldst_single(w, address, prfm_ok=True):
    """A single register load/store whose address comes from `address(c) -> (addr, writeback value or None)`.
    prfm_ok: the addressing mode has a PRFM form (not with writeback or unprivileged)."""
    size, V, opc, rt = bits(w, 30, 2), bits(w, 26, 1), bits(w, 22, 2), w & 31
    rn = bits(w, 5, 5)
    n = SP if rn == 31 else rn
    if V:
        if opc & 2:
            if size:
                return _unsupported(w)
            nbytes = 16
        else:
            nbytes = 1 << size
        load = opc & 1

        def fp_ldst(c, pc):
            addr, wb = address(c)
            if load:
                if nbytes == 16:
                    lo, hi = c.read(addr, 8), c.read((addr + 8) & M64, 8)
                    c.v[rt] = lo | (hi << 64)
                else:
                    c.v[rt] = c.read(addr, nbytes)
            else:
                val = c.v[rt]
                if nbytes == 16:  # (two 64-bit stores, like QEMU)
                    c.write(addr, 8, val)
                    c.write((addr + 8) & M64, 8, val >> 64)
                else:
                    c.write(addr, nbytes, val)
            if wb is not None:
                c.r[n] = wb
            return pc + 4
        return fp_ldst
    acc = _gpr_access(size, opc)
    if acc is None:  # PRFM: no access
        if not prfm_ok:
            return _unsupported(w)
        return lambda c, pc: pc + 4
    nbytes, signed, width, load = acc
    wmask = (1 << width) - 1
    nbits = 8 * nbytes

    def gpr_ldst(c, pc):
        addr, wb = address(c)
        if load:
            val = c.read(addr, nbytes)
            if signed:
                val = sext(val, nbits) & wmask
            c.r[rt] = val  # (then the writeback, as QEMU orders them when rt == rn)
            if wb is not None:
                c.r[n] = wb
        else:
            c.write(addr, nbytes, c.r[rt])
            if wb is not None:
                c.r[n] = wb
        return pc + 4
    return gpr_ldst


def _ldst(w):
    rn = bits(w, 5, 5)
    n = SP if rn == 31 else rn
    if (w & 0x3B000000) == 0x39000000:  # unsigned offset
        size, V, opc = bits(w, 30, 2), bits(w, 26, 1), bits(w, 22, 2)
        scale = 4 if V and opc & 2 else size
        off = bits(w, 10, 12) << scale
        return _ldst_single(w, lambda c: ((c.r[n] + off) & M64, None))
    if (w & 0x3B200000) == 0x38000000:  # 9-bit signed offset: unscaled, post-index, unprivileged, pre-index
        imm = sext(bits(w, 12, 9), 9)
        mode = bits(w, 10, 2)
        if mode == 2 and bits(w, 26, 1):
            return _unsupported(w)
        if mode == 1:
            return _ldst_single(w, lambda c: (c.r[n], (c.r[n] + imm) & M64), False)
        if mode == 3:
            return _ldst_single(w, lambda c: ((c.r[n] + imm) & M64, (c.r[n] + imm) & M64), False)
        return _ldst_single(w, lambda c: ((c.r[n] + imm) & M64, None), mode == 0)
    if (w & 0x3B200C00) == 0x38200800:  # register offset
        size, V, opc, option, S = bits(w, 30, 2), bits(w, 26, 1), bits(w, 22, 2), bits(w, 13, 3), bits(w, 12, 1)
        if not option & 2:
            return _unsupported(w)
        scale = 4 if V and opc & 2 else size
        sh = scale if S else 0
        rm = bits(w, 16, 5)
        return _ldst_single(w, lambda c: ((c.r[n] + (_extend(c.r[rm], option, 64) << sh)) & M64, None))
    if (w & 0x3B000000) == 0x18000000:  # load literal
        opc, V, rt = bits(w, 30, 2), bits(w, 26, 1), w & 31
        off = sext(bits(w, 5, 19), 19) * 4
        if V:
            if opc == 3:
                return _unsupported(w)
            nbytes = 4 << opc

            def ldr_lit_fp(c, pc):
                a = (pc + off) & M64
                c.v[rt] = c.read(a, 8) | (c.read(a + 8, 8) << 64) if nbytes == 16 else c.read(a, nbytes)
                return pc + 4
            return ldr_lit_fp
        if opc == 3:  # PRFM (literal)
            return lambda c, pc: pc + 4

        def ldr_lit(c, pc):
            val = c.read((pc + off) & M64, 8 if opc == 1 else 4)
            c.r[rt] = sext(val, 32) & M64 if opc == 2 else val
            return pc + 4
        return ldr_lit
    if (w & 0x3A000000) == 0x28000000:  # load/store pair
        return _ldst_pair(w, n)
    if (w & 0x3F000000) == 0x08000000:  # load/store exclusive / ordered: LDAR and STLR only
        size, rt = bits(w, 30, 2), w & 31
        nbytes = 1 << size
        if (w & 0x3FFFFC00) == 0x08DFFC00:
            def ldar(c, pc):
                c.r[rt] = c.read(c.r[n], nbytes)
                return pc + 4
            return ldar
        if (w & 0x3FFFFC00) == 0x089FFC00:
            def stlr(c, pc):
                c.write(c.r[n], nbytes, c.r[rt])
                return pc + 4
            return stlr
        return _unsupported(w)
    if (w & 0xBFBF0000) == 0x0D000000:  # LD1 / ST1 (single structure, no post-index)
        return _ldst_lane(w, n)
    return _unsupported(w)


def _ldst_pair(w, n):
    opc, V, mode, L = bits(w, 30, 2), bits(w, 26, 1), bits(w, 23, 2), bits(w, 22, 1)
    rt, rt2 = w & 31, bits(w, 10, 5)
    signed = False
    if V:
        if opc == 3:
            return _unsupported(w)
        nbytes = 4 << opc
    else:
        if opc == 3 or (opc == 1 and (not L or mode == 0)):
            return _unsupported(w)
        if opc == 1:  # LDPSW
            signed = True
        nbytes = 8 if opc == 2 else 4
    off = sext(bits(w, 15, 7), 7) * nbytes

    def pair(c, pc):
        base = c.r[n]
        a = base if mode == 1 else (base + off) & M64
        a2 = (a + nbytes) & M64
        wb = (base + off) & M64 if mode in (1, 3) else None
        if V:
            if L:
                if nbytes == 16:
                    x = c.read(a, 8) | (c.read((a + 8) & M64, 8) << 64)
                    y = c.read(a2, 8) | (c.read((a2 + 8) & M64, 8) << 64)
                else:
                    x, y = c.read(a, nbytes), c.read(a2, nbytes)
                c.v[rt], c.v[rt2] = x, y
            else:
                for addr, val in ((a, c.v[rt]), (a2, c.v[rt2])):
                    if nbytes == 16:
                        c.write(addr, 8, val)
                        c.write((addr + 8) & M64, 8, val >> 64)
                    else:
                        c.write(addr, nbytes, val)
        elif L:
            x, y = c.read(a, nbytes), c.read(a2, nbytes)
            if signed:
                x, y = sext(x, 32) & M64, sext(y, 32) & M64
            c.r[rt2] = y  # (rt last, as QEMU does: it wins when rt == rt2)
            c.r[rt] = x
        else:
            c.write(a, nbytes, c.r[rt])
            c.write(a2, nbytes, c.r[rt2])
        if wb is not None:
            c.r[n] = wb
        return pc + 4
    return pair


def _ldst_lane(w, n):
    Q, L, opcode, S, size, rt = bits(w, 30, 1), bits(w, 22, 1), bits(w, 13, 3), bits(w, 12, 1), bits(w, 10, 2), w & 31
    if opcode == 0:
        esize, index = 8, (Q << 3) | (S << 2) | size
    elif opcode == 2 and not size & 1:
        esize, index = 16, (Q << 2) | (S << 1) | (size >> 1)
    elif opcode == 4 and size == 0:
        esize, index = 32, (Q << 1) | S
    elif opcode == 4 and size == 1 and not S:
        esize, index = 64, Q
    else:
        return _unsupported(w)
    nbytes, sh = esize // 8, index * esize
    lane = ((1 << esize) - 1) << sh

    def lane_ldst(c, pc):
        if L:
            c.v[rt] = (c.v[rt] & ~lane) | (c.read(c.r[n], nbytes) << sh)
        else:
            c.write(c.r[n], nbytes, c.v[rt] >> sh)
        return pc + 4
    return lane_ldst


# ------------------------------------------------------------------ FP / SIMD

def _fp_type(w):
    t = bits(w, 22, 2)
    if t == 0:
        return F32
    if t == 1:
        return F64
    raise UnsupportedInstruction('half-precision FP')


def _simd_fp(w):
    if (w & 0x5F000000) == 0x1E000000 and not bits(w, 29, 1):  # scalar floating point
        return _fp_scalar(w)
    if (w & 0x9F200400) == 0x0E200400 and bits(w, 11, 5) >= 0x18:  # vector three same, FP
        return _vec_three_same_fp(w)
    if (w & 0x9F000400) == 0x0F000000:  # vector by element
        return _vec_by_element(w)
    if (w & 0x9FF80400) == 0x0F000400:  # modified immediate
        return _vec_modimm(w)
    if (w & 0xBF3FFC00) == 0x0E212800:  # XTN / XTN2
        return _vec_xtn(w)
    if (w & 0x9F20FC00) == 0x0E201C00:  # vector logical: AND, BIC, ORR (MOV), ORN, EOR, BSL, BIT, BIF
        return _vec_logical(w)
    if (w & 0x9FE08400) == 0x0E000400 or (w & 0xFFE0FC00) == 0x5E000400:  # copy: DUP, INS, SMOV, UMOV
        return _vec_copy(w)
    return _unsupported(w)


def _fp_scalar(w):
    rd, rn, rm = w & 31, bits(w, 5, 5), bits(w, 16, 5)
    if (w & 0x7F20FC00) == 0x1E200000:  # conversion between FP and integer
        sf, ptype, rmode, opcode = w >> 31, bits(w, 22, 2), bits(w, 19, 2), bits(w, 16, 3)
        isize = 64 if sf else 32
        if (rmode, opcode) in ((0, 6), (0, 7)):  # FMOV between a general and an FP register
            if (sf, ptype) not in ((0, 0), (1, 1)):
                return _unsupported(w)
            m = (1 << isize) - 1
            if opcode == 6:
                def fmov_to_gpr(c, pc):
                    c.r[rd] = c.v[rn] & m
                    return pc + 4
                return fmov_to_gpr

            def fmov_to_fp(c, pc):
                c.v[rd] = c.r[rn] & m
                return pc + 4
            return fmov_to_fp
        fmt = _fp_type(w)
        if rmode == 0 and opcode in (2, 3):  # SCVTF / UCVTF
            signed = opcode == 2
            m = (1 << isize) - 1

            def cvtf(c, pc):
                x = c.r[rn] & m
                if signed:
                    x = sext(x, isize)
                c.v[rd] = _int_to_fp(fmt, x)
                return pc + 4
            return cvtf
        if rmode == 3 and opcode in (0, 1):  # FCVTZS / FCVTZU
            signed = opcode == 0
            fm = (1 << fmt.n) - 1

            def fcvtz(c, pc):
                c.r[rd] = _fp_to_int(fmt, c.v[rn] & fm, isize, signed)
                return pc + 4
            return fcvtz
        return _unsupported(w)
    if w >> 31:
        return _unsupported(w)
    if (w & 0xFF201FE0) == 0x1E201000 and bits(w, 22, 2) < 2:  # FMOV (scalar, immediate)
        fmt = _fp_type(w)
        val = vfp_expand_imm(bits(w, 13, 8), fmt.n)

        def fmov_imm(c, pc):
            c.v[rd] = val
            return pc + 4
        return fmov_imm
    if (w & 0xFF200C00) == 0x1E200800:  # data processing (2 source)
        fmt = _fp_type(w)
        opcode = bits(w, 12, 4)
        fm = (1 << fmt.n) - 1
        if opcode <= 3:
            op = opcode

            def fp2(c, pc):
                c.v[rd] = _fp_binop(fmt, op, c.v[rn] & fm, c.v[rm] & fm)
                return pc + 4
            return fp2
        if opcode <= 7:
            is_max, nm = not opcode & 1, opcode >= 6

            def fminmax(c, pc):
                c.v[rd] = _fp_minmax(fmt, c.v[rn] & fm, c.v[rm] & fm, is_max, nm)
                return pc + 4
            return fminmax
        if opcode == 8:  # FNMUL
            def fnmul(c, pc):  # (the sign flips on NaN results too)
                c.v[rd] = _fp_binop(fmt, 0, c.v[rn] & fm, c.v[rm] & fm) ^ fmt.sign
                return pc + 4
            return fnmul
        return _unsupported(w)
    if (w & 0xFF20FC07) == 0x1E202000:  # FCMP / FCMPE
        fmt = _fp_type(w)
        fm = (1 << fmt.n) - 1
        zero = bits(w, 3, 1)
        if zero and rm:
            return _unsupported(w)

        def fcmp(c, pc):
            c.nzcv = _fp_compare(fmt, c.v[rn] & fm, 0 if zero else c.v[rm] & fm)
            return pc + 4
        return fcmp
    if (w & 0xFF200C00) == 0x1E200C00:  # FCSEL
        fmt = _fp_type(w)
        fm = (1 << fmt.n) - 1
        row = COND[bits(w, 12, 4)]

        def fcsel(c, pc):
            c.v[rd] = c.v[rn if row[c.nzcv] else rm] & fm
            return pc + 4
        return fcsel
    if (w & 0xFF207C00) == 0x1E204000:  # data processing (1 source): FMOV, FABS, FNEG
        fmt = _fp_type(w)
        fm = (1 << fmt.n) - 1
        opcode = bits(w, 15, 6)
        if opcode > 2:
            return _unsupported(w)
        clear = fmt.sign if opcode == 1 else 0
        flip = fmt.sign if opcode == 2 else 0

        def fp1(c, pc):
            c.v[rd] = ((c.v[rn] & fm) & ~clear) ^ flip
            return pc + 4
        return fp1
    return _unsupported(w)


def _vec_fmt(Q, sz):
    if sz and not Q:
        raise UnsupportedInstruction('reserved vector arrangement')
    fmt = F64 if sz else F32
    return fmt, (128 if Q else 64) // fmt.n


def _vec_three_same_fp(w):
    Q, U, a, sz, opcode = bits(w, 30, 1), bits(w, 29, 1), bits(w, 23, 1), bits(w, 22, 1), bits(w, 11, 5)
    rd, rn, rm = w & 31, bits(w, 5, 5), bits(w, 16, 5)
    fmt, count = _vec_fmt(Q, sz)
    es = fmt.n
    key = (U, a, opcode)
    binop = {(0, 0, 0x1A): 2, (0, 1, 0x1A): 3, (1, 0, 0x1B): 0, (1, 0, 0x1F): 1}
    if key in binop:
        op = binop[key]

        def lanes(x, y):
            return _fp_binop(fmt, op, x, y)
    elif key == (0, 1, 0x1F):  # FRSQRTS
        def lanes(x, y):
            return _fp_rsqrt_step(fmt, x, y)
    else:
        return _unsupported(w)

    def vec3(c, pc):
        xs, ys = _lanes(c.v[rn], es, count), _lanes(c.v[rm], es, count)
        c.v[rd] = _join([lanes(x, y) for x, y in zip(xs, ys)], es)
        return pc + 4
    return vec3


def _vec_by_element(w):
    Q, U, size, L, M, opcode, H = (bits(w, 30, 1), bits(w, 29, 1), bits(w, 22, 2), bits(w, 21, 1), bits(w, 20, 1),
                                   bits(w, 12, 4), bits(w, 11, 1))
    rd, rn = w & 31, bits(w, 5, 5)
    if U or size < 2 or opcode not in (0b0001, 0b0101, 0b1001):
        return _unsupported(w)
    sz = size & 1
    if sz and L:
        return _unsupported(w)
    fmt, count = _vec_fmt(Q, sz)
    es = fmt.n
    index = H if sz else (H << 1) | L
    rm = (M << 4) | bits(w, 16, 4)
    neg = fmt.sign if opcode == 0b0101 else 0

    def by_element(c, pc):
        e = _lanes(c.v[rm], es, 128 // es)[index]
        xs = _lanes(c.v[rn], es, count)
        if opcode == 0b1001:
            r = [_fp_binop(fmt, 0, x, e) for x in xs]
        else:
            r = [_fp_muladd(fmt, acc, x ^ neg, e) for acc, x in zip(_lanes(c.v[rd], es, count), xs)]
        c.v[rd] = _join(r, es)
        return pc + 4
    return by_element


def _vec_modimm(w):
    Q, op, cmode = bits(w, 30, 1), bits(w, 29, 1), bits(w, 12, 4)
    if bits(w, 11, 1):
        return _unsupported(w)
    if cmode < 12 and cmode & 1:  # ORR / BIC (immediate)
        return _unsupported(w)
    if op and cmode == 15 and not Q:
        return _unsupported(w)
    imm8 = (bits(w, 16, 3) << 5) | bits(w, 5, 5)
    imm = simd_expand_imm(op, cmode, imm8)
    if op and cmode < 14:  # MVNI
        imm ^= M64
    val = imm | (imm << 64) if Q else imm
    rd = w & 31

    def movi(c, pc):
        c.v[rd] = val
        return pc + 4
    return movi


def _vec_xtn(w):
    Q, size, rd, rn = bits(w, 30, 1), bits(w, 22, 2), w & 31, bits(w, 5, 5)
    if size == 3:
        return _unsupported(w)
    es = 8 << size
    count = 64 // es

    def xtn(c, pc):
        r = _join([x & ((1 << es) - 1) for x in _lanes(c.v[rn], 2 * es, count)], es)
        c.v[rd] = (c.v[rd] & M64) | (r << 64) if Q else r
        return pc + 4
    return xtn


def _vec_logical(w):
    Q, U, opc, rd, rn, rm = bits(w, 30, 1), bits(w, 29, 1), bits(w, 22, 2), w & 31, bits(w, 5, 5), bits(w, 16, 5)
    width = M128 if Q else M64
    op = (U << 2) | opc

    def vlogic(c, pc):
        V = c.v
        n, m, d = V[rn], V[rm], V[rd]
        if op == 0:
            r = n & m
        elif op == 1:
            r = n & ~m
        elif op == 2:
            r = n | m
        elif op == 3:
            r = n | ~m
        elif op == 4:
            r = n ^ m
        elif op == 5:  # BSL
            r = (d & n) | (~d & m)
        elif op == 6:  # BIT
            r = (m & n) | (~m & d)
        else:  # BIF
            r = (~m & n) | (m & d)
        V[rd] = r & width
        return pc + 4
    return vlogic


def _vec_copy(w):
    scalar = (w & 0xFFE0FC00) == 0x5E000400
    Q, op, imm5, imm4, rd, rn = (bits(w, 30, 1), bits(w, 29, 1), bits(w, 16, 5), bits(w, 11, 4), w & 31,
                                 bits(w, 5, 5))
    s = (imm5 & -imm5).bit_length() - 1  # element size: 8 << s bits
    if not imm5 & 15:
        return _unsupported(w)
    es = 8 << s
    em = (1 << es) - 1
    index = imm5 >> (s + 1)
    sh = es * index
    if scalar:  # DUP (element), scalar: MOV <V>d, Vn.T[index]
        def dup_scalar(c, pc):
            c.v[rd] = (c.v[rn] >> sh) & em
            return pc + 4
        return dup_scalar
    if op:  # INS (element)
        if not Q:
            return _unsupported(w)
        sh2 = es * (imm4 >> s)
        lane = em << sh

        def ins_element(c, pc):
            c.v[rd] = (c.v[rd] & ~lane) | (((c.v[rn] >> sh2) & em) << sh)
            return pc + 4
        return ins_element
    width = 128 if Q else 64
    if imm4 in (0, 1):  # DUP (element), DUP (general)
        if es == 64 and not Q:
            return _unsupported(w)
        reps = width // es

        def dup(c, pc):
            x = (c.v[rn] >> sh) & em if imm4 == 0 else c.r[rn] & em
            c.v[rd] = _join([x] * reps, es)
            return pc + 4
        return dup
    if imm4 == 3 and Q:  # INS (general)
        lane = em << sh

        def ins_general(c, pc):
            c.v[rd] = (c.v[rd] & ~lane) | ((c.r[rn] & em) << sh)
            return pc + 4
        return ins_general
    if imm4 == 5 and es < (64 if Q else 32):  # SMOV
        rmask = M64 if Q else M32

        def smov(c, pc):
            c.r[rd] = sext((c.v[rn] >> sh) & em, es) & rmask
            return pc + 4
        return smov
    if imm4 == 7 and Q == (es == 64):  # UMOV
        def umov(c, pc):
            c.r[rd] = (c.v[rn] >> sh) & em
            return pc + 4
        return umov
    return _unsupported(w)
