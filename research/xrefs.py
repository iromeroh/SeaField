"""Find RIP-relative references to strings in Starfield.exe and disassemble around them.

    python xrefs.py <Starfield.exe> [--before N] [--after N] STRING...

Bethesda settings are registered at runtime (lea rdx,[name]; movss/mov value; call Setting ctor), so the
instructions around each reference show the default value and the global the Setting lives in.
Needs capstone + numpy (scratch venv).
"""
import argparse
import mmap
import struct

import capstone
import numpy as np


class PE:
    def __init__(self, path):
        self.f = open(path, 'rb')
        self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        m = self.m
        pe = struct.unpack_from('<I', m, 0x3c)[0]
        nsec = struct.unpack_from('<H', m, pe + 6)[0]
        opt = struct.unpack_from('<H', m, pe + 20)[0]
        self.base = struct.unpack_from('<Q', m, pe + 24 + 24)[0]
        self.secs = {}
        o = pe + 24 + opt
        for _ in range(nsec):
            name = m[o:o + 8].rstrip(b'\0').decode()
            vs, va, rs, ra = struct.unpack_from('<IIII', m, o + 8)
            self.secs[name] = (va, vs, ra, rs)
            o += 40

    def off2va(self, off):
        for va, vs, ra, rs in self.secs.values():
            if ra <= off < ra + rs:
                return self.base + va + off - ra
        return None

    def va2off(self, v):
        r = v - self.base
        for va, vs, ra, rs in self.secs.values():
            if va <= r < va + rs:
                return ra + r - va
        return None

    def find_cstring(self, s):
        needle = s.encode() + b'\0'
        i = self.m.find(needle)
        while i > 0 and self.m[i - 1] != 0:
            i = self.m.find(needle, i + 1)
        return self.off2va(i) if i >= 0 else None

    def text(self):
        va, vs, ra, rs = self.secs['.text']
        return np.frombuffer(self.m, dtype=np.uint8, count=rs, offset=ra), self.base + va

    def rip_refs(self, target, text_cache=[]):
        if not text_cache:
            text_cache.append(self.text())
        arr, tva = text_cache[0]
        n = arr.size - 4
        disp = (arr[:n].astype(np.int64) | (arr[1:n + 1].astype(np.int64) << 8) |
                (arr[2:n + 2].astype(np.int64) << 16) | (arr[3:n + 3].astype(np.int64) << 24))
        disp = np.where(disp >= 1 << 31, disp - (1 << 32), disp)
        pos = np.arange(n, dtype=np.int64) + tva
        # disp32 is at insn_end-4 for lea/mov without immediate: target = pos + 4 + disp
        hits = np.nonzero(pos + 4 + disp == target)[0]
        return [int(tva + h) for h in hits]


def disasm(pe, va, before, after):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    start = va - before
    off = pe.va2off(start)
    code = pe.m[off:off + before + after]
    # resync: try start offsets until one decodes an instruction boundary at the ref
    for skew in range(0, 16):
        insns = list(md.disasm(code[skew:], start + skew))
        if any(i.address <= va < i.address + i.size for i in insns):
            return insns
    return []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('exe')
    ap.add_argument('--before', type=int, default=48)
    ap.add_argument('--after', type=int, default=48)
    ap.add_argument('--limit', type=int, default=40, help='max references shown per target')
    ap.add_argument('strings', nargs='+', help='C strings, or 0x... virtual addresses')
    a = ap.parse_args()
    pe = PE(a.exe)
    for s in a.strings:
        sva = int(s, 16) if s.startswith('0x') else pe.find_cstring(s)
        print(f'\n##### {s} @ {sva and hex(sva)}')
        if not sva:
            continue
        refs = sorted({r for k in (0, 1, 2, 4) for r in pe.rip_refs(sva - k)})
        print(f'{len(refs)} refs')
        for ref in refs[:a.limit]:
            print(f'--- ref disp @ {hex(ref)} (rva {hex(ref - pe.base)})')
            for i in disasm(pe, ref, a.before, a.after):
                mark = '>>' if i.address <= ref < i.address + i.size else '  '
                extra = ''
                if 'rip' in i.op_str and '[' in i.op_str:
                    # resolve rip-relative operand
                    d = i.disp if hasattr(i, 'disp') else None
                    try:
                        dd = i.operands
                        for op in dd:
                            if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
                                t = i.address + i.size + op.mem.disp
                                o = pe.va2off(t)
                                if o is not None:
                                    raw = pe.m[o:o + 8]
                                    extra = f'   ; [{hex(t)}] f={struct.unpack("<f", raw[:4])[0]:.6g} q={raw.hex()}'
                    except Exception:
                        pass
                print(f'{mark} {i.address:x}: {i.mnemonic} {i.op_str}{extra}')


if __name__ == '__main__':
    main()
