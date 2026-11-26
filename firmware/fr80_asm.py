"""Minimal standalone FR80 assembler primitives for the Nikon D5100 (v1.01b) runtime RAM payload."""
import struct

BASE = 0xCE7509A0
RESULT = 0xCE75105C
RESULT_BYTES = 0x44

SLOT31 = 0x8F9D704C
ORIG31 = 0x001D9AD8
SLOT53 = 0x8F9D70A4
ORIG53 = 0x001D9BB8
TCB17 = 0x68000D04
WAIT = 0x00100004


class FR80Code:
    """Compact big-endian FR80 code emitter with label/branch fixups and RESULT-relative addressing."""

    def __init__(self, base: int):
        self.base = base
        self.b = bytearray()
        self.labels = {}
        self.fix = []
        self.absolute = []

    def w(self, v: int) -> None:
        self.b += struct.pack(">H", v & 0xFFFF)

    def ldi(self, r: int, v: int) -> None:
        v &= 0xFFFFFFFF
        if v <= 0xFF:
            self.w(0xC000 | (v << 4) | r)
        elif v <= 0xFFFFF:
            self.w(0x9B00 | ((v >> 16) << 4) | r)
            self.w(v & 0xFFFF)
        else:
            self.w(0x9F80 | r)
            self.b += struct.pack(">I", v)

    def label(self, name: str) -> None:
        self.labels[name] = self.base + len(self.b)

    def branch(self, op: int, name: str) -> None:
        self.fix.append((len(self.b), op, name))
        self.w(op)

    def jump(self, name: str) -> None:
        self.w(0x9F8C)
        self.absolute.append((len(self.b), name))
        self.b += bytes(4)
        self.w(0x970C)

    def load(self, r: int, addr: int, width: int = 4) -> None:
        if RESULT <= addr < RESULT + RESULT_BYTES:
            d = addr - RESULT
            if d == 0 and width == 4:
                self.w(0x04A0 | r)
            else:
                self.ldi(13, d)
                self.w({4: 0x00A0, 2: 0x01A0, 1: 0x02A0}[width] | r)
        else:
            self.ldi(0, addr)
            self.w({4: 0x0400, 2: 0x0500, 1: 0x0600}[width] | r)

    def store(self, r: int, addr: int, width: int = 4) -> None:
        if RESULT <= addr < RESULT + RESULT_BYTES:
            d = addr - RESULT
            if d == 0 and width == 4:
                self.w(0x14A0 | r)
            else:
                self.ldi(13, d)
                self.w({4: 0x10A0, 2: 0x11A0, 1: 0x12A0}[width] | r)
        else:
            assert width == 4
            self.ldi(0, addr)
            self.w(0x1400 | r)

    def finish(self) -> bytes:
        for at, op, label in self.fix:
            delta = (self.labels[label] - (self.base + at + 2)) // 2
            if not -128 <= delta <= 127:
                raise ValueError((label, delta))
            struct.pack_into(">H", self.b, at, op | (delta & 0xFF))
        for at, label in self.absolute:
            struct.pack_into(">I", self.b, at, self.labels[label])
        return bytes(self.b)


def rel_call(c: FR80Code, target: int) -> None:
    if BASE <= target < BASE + 0x700:
        delta = (target - (c.base + len(c.b) + 2)) // 2
        assert -1024 <= delta <= 1023, delta
        c.w(0xD000 | (delta & 0x7FF))
    else:
        c.ldi(12, target)
        c.w(0x971C)


def sys_call(c: FR80Code, sys_at: int, num_u8: int, arg_r4: int) -> None:
    c.ldi(4, arg_r4)
    c.ldi(12, num_u8)
    rel_call(c, sys_at)


def save_regs(a: FR80Code) -> None:
    for w in (0x8FFE, 0x8EFF, 0x1784, 0x1785, 0x1781):
        a.w(w)


def restore_regs(a: FR80Code) -> None:
    for w in (0x0781, 0x0785, 0x0784, 0x8CFF, 0x8D7F):
        a.w(w)


def critical(a: FR80Code) -> None:
    a.w(0x1790)
    a.w(0x83EF)
    a.w(0x9FA0)


def restore_ps(a: FR80Code) -> None:
    a.w(0x0790)
    a.w(0x9FA0)
