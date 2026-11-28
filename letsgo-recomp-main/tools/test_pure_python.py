"""Tests of the generator's pure-Python parts that replaced native wheels: the jump-table interpreter (a64interp.py)
and nso.py's LZ4 block decoder. No game data needed: every instruction and block is hand-encoded.

Run from letsgo-recomp-main/tools: python -m unittest test_pure_python
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from a64interp import SP, Interpreter, MemoryFault, UnsupportedInstruction  # noqa: E402
from nso import lz4_block_decompress  # noqa: E402

CODE = 0x10000
DATA = 0x80000


def cpu_with(words, data=b''):
    cpu = Interpreter()
    code = bytearray(0x1000)
    for i, w in enumerate(words):
        code[4 * i:4 * i + 4] = w.to_bytes(4, 'little')
    cpu.map(CODE, code)
    cpu.map(DATA, bytearray(data.ljust(0x1000, b'\0')))
    return cpu


def run(cpu, pc, steps):
    for _ in range(steps):
        pc = cpu.step(pc)
    return pc


class InterpreterTests(unittest.TestCase):
    def test_jump_table(self):
        # cmp w0, #3 ; b.hi out ; adrp x8, page(table) ; add x8, x8, #0x100 ; ldrsw x9, [x8, x0, lsl #2] ;
        # add x8, x8, x9 ; br x8    -- the table holds offsets from its own address (at CODE + 0x100)
        words = [0x71000C1F, 0x54000008 | (6 << 5), 0x90000008, 0x91040108, 0xB8A07909, 0x8B090108, 0xD61F0100]
        cpu = cpu_with(words)
        offsets = [-0x100 + 0x40, -0x100 + 0x48, -0x100 + 0x40, -0x100 + 0x60]
        code = cpu.regions[0][2]
        for i, off in enumerate(offsets):
            code[0x100 + 4 * i:0x104 + 4 * i] = (off & 0xFFFFFFFF).to_bytes(4, 'little')
        for i, off in enumerate(offsets):
            cpu.r[0] = i
            pc = run(cpu, CODE, 2)
            self.assertEqual(pc, CODE + 8)  # (bound check passed: falls through)
            self.assertEqual(run(cpu, pc, 5), CODE + 0x100 + off)
        cpu.r[0] = 4
        self.assertEqual(run(cpu, CODE, 2), CODE + 4 + 6 * 4)  # b.hi taken past the bound

    def test_flags_and_select(self):
        # subs x2, x0, x1 ; csel x3, x0, x1, lo ; ccmp x0, #5, #0b0100, hs
        words = [0xEB010002, 0x9A813003, 0xFA452804]
        cpu = cpu_with(words)
        cpu.r[0], cpu.r[1] = 3, 7
        run(cpu, CODE, 2)
        self.assertEqual(cpu.r[2], (3 - 7) & (2 ** 64 - 1))
        self.assertEqual(cpu.nzcv, 0b1000)  # N, no carry (borrow)
        self.assertEqual(cpu.r[3], 3)
        run(cpu, CODE + 8, 1)
        self.assertEqual(cpu.nzcv, 0b0100)  # condition false: the immediate flags

    def test_bitfield_and_sp(self):
        # ubfx w4, w0, #4, #8 ; sbfx x5, x0, #0, #4 ; add sp, sp, #0x10 ; mov x6, sp
        words = [0x53042C04, 0x93400C05, 0x910043FF, 0x910003E6]
        cpu = cpu_with(words)
        cpu.r[0] = 0xABCD
        cpu.r[SP] = 0x1000
        run(cpu, CODE, 4)
        self.assertEqual(cpu.r[4], 0xBC)
        self.assertEqual(cpu.r[5], 2 ** 64 - 3)  # 0xD sign-extended from 4 bits
        self.assertEqual(cpu.r[6], 0x1010)

    def test_load_store_pair_writeback(self):
        # stp x0, x1, [x2, #-16]! ; ldp w3, w4, [x2] ; ldrb w5, [x2, #8]
        words = [0xA9BF0440, 0x29401043, 0x39402045]
        cpu = cpu_with(words)
        cpu.r[0], cpu.r[1], cpu.r[2] = 0x1122334455667788, 0x99, DATA + 0x20
        run(cpu, CODE, 3)
        self.assertEqual(cpu.r[2], DATA + 0x10)
        self.assertEqual((cpu.r[3], cpu.r[4]), (0x55667788, 0x11223344))
        self.assertEqual(cpu.r[5], 0x99)

    def test_memory_fault_changes_nothing(self):
        # ldr x1, [x2, #8]! (pre-index) from an unmapped address
        cpu = cpu_with([0xF8408C41])
        cpu.r[1], cpu.r[2] = 7, 0x5000000
        with self.assertRaises(MemoryFault):
            cpu.step(CODE)
        self.assertEqual((cpu.r[1], cpu.r[2]), (7, 0x5000000))
        with self.assertRaises(MemoryFault):  # fetch outside the mapped regions
            cpu.step(0x4000)

    def test_unsupported_is_loud(self):
        for w in (0xD4000001,  # svc #0
                  0x9240FC00,  # and x0, x0, #<reserved bitmask: all ones>
                  0xC85F7C00):  # ldxr x0, [x0]
            cpu = cpu_with([w])
            with self.assertRaises(UnsupportedInstruction):
                cpu.step(CODE)

    def test_floating_point(self):
        # fmov s0, #1.0 ; fmov s2, wzr ; fdiv s1, s0, s2 ; fcvtzu w3, s1 ; fcmp s0, s2 ; ucvtf s4, w5 ;
        # fmla v6.4s, v4.4s, v0.s[0]
        words = [0x1E2E1000, 0x1E2703E2, 0x1E221801, 0x1E390023, 0x1E222000, 0x1E2300A4, 0x4F801086]
        cpu = cpu_with(words)
        cpu.r[5] = 16777217  # 2^24 + 1: rounds to even in single precision
        cpu.v[6] = 0x3F800000_3F800000_3F800000_3F800000  # 1.0 in every lane
        run(cpu, CODE, 7)
        self.assertEqual(cpu.v[1], 0x7F800000)  # 1 / +0 = +inf
        self.assertEqual(cpu.r[3], 0xFFFFFFFF)  # saturated
        self.assertEqual(cpu.nzcv, 0b0010)  # 1.0 > 0.0
        self.assertEqual(cpu.v[4], 0x4B800000)  # 16777216.0
        self.assertEqual(cpu.v[6] & 0xFFFFFFFF, 0x4B800000)  # 1 + 16777216 * 1, one rounding: 16777216 (even)

    def test_fmla_is_fused(self):
        # fmla v9.4s, v7.4s, v8.s[0] with -1 + (1 + 2^-12)^2: exactly 2^-11 + 2^-24 (an unfused product would round)
        cpu = cpu_with([0x4F8810E9])
        cpu.v[7] = 0x3F800800 * 0x00000001_00000001_00000001_00000001
        cpu.v[8] = 0x3F800800
        cpu.v[9] = 0xBF800000 * 0x00000001_00000001_00000001_00000001
        cpu.step(CODE)
        self.assertEqual(cpu.v[9], 0x3A000400 * 0x00000001_00000001_00000001_00000001)


class Lz4Tests(unittest.TestCase):
    def test_literals_only(self):
        self.assertEqual(lz4_block_decompress(b'\x30abc', 3), b'abc')
        self.assertEqual(lz4_block_decompress(b'\x00', 0), b'')

    def test_overlapping_match(self):
        # 'ab', then a 9-byte match at offset 2 (overlaps its own output), then the literal 'z'
        self.assertEqual(lz4_block_decompress(b'\x25ab\x02\x00\x10z', 12), b'ab' * 5 + b'a' + b'z')

    def test_long_lengths(self):
        # 15 + 5 = 20 literals 'x', a match of 15 + 4 + 300 at offset 1, 'y'
        block = b'\xff\x05' + b'x' * 20 + b'\x01\x00' + b'\xff\x2d' + b'\x10y'
        self.assertEqual(lz4_block_decompress(block, 20 + 319 + 1), b'x' * 339 + b'y')

    def test_malformed(self):
        with self.assertRaises(ValueError):
            lz4_block_decompress(b'\x14a\x00\x00\x10b', 10)  # offset 0
        with self.assertRaises(ValueError):
            lz4_block_decompress(b'\x14a\x02\x00\x10b', 10)  # offset before the start of the output
        with self.assertRaises(ValueError):
            lz4_block_decompress(b'\x30abc', 4)  # shorter than declared
        with self.assertRaises(ValueError):
            lz4_block_decompress(b'\x30ab', 3)  # truncated literals


if __name__ == '__main__':
    unittest.main()
