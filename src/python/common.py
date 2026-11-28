"""Shared helpers for the Python implementation (reference implementation of SPEC.md)."""
import struct

M32 = 0xFFFFFFFF


class XorShift32:
    __slots__ = ("state",)

    def __init__(self, seed):
        self.state = seed & M32

    def next(self):
        x = self.state
        x ^= (x << 13) & M32
        x ^= x >> 17
        x ^= (x << 5) & M32
        self.state = x
        return x

    def f64(self):
        return (self.next() >> 8) / 16777216.0


def bits(d):
    return "%016x" % struct.unpack("<Q", struct.pack("<d", d))[0]


def fnv1a32(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & M32
    return h
