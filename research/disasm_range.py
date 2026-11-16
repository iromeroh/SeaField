"""Linear disassembly of a VA range with rip-relative operands resolved: disasm_range.py <exe> <start> <end>
The start is snapped to the enclosing function via .pdata when possible."""
import struct, sys
import capstone
from xrefs import PE

pe = PE(sys.argv[1]); start = int(sys.argv[2], 16); end = int(sys.argv[3], 16)
va, vs, ra, rs = pe.secs['.pdata']
for i in range(0, vs, 12):
    b, e, u = struct.unpack_from('<III', pe.m, ra + i)
    if b == 0: break
    if pe.base + b <= start < pe.base + e:
        print(f'; function {hex(pe.base + b)}..{hex(pe.base + e)}'); start = pe.base + b; end = max(end, pe.base + e) if len(sys.argv) > 4 else end
        break
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64); md.detail = True
off = pe.va2off(start)
for ins in md.disasm(pe.m[off:off + (end - start)], start):
    extra = ''
    for op in ins.operands:
        if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
            t = ins.address + ins.size + op.mem.disp; o = pe.va2off(t)
            if o is not None:
                raw = pe.m[o:o + 8]
                extra = f'   ; [{hex(t)}] f={struct.unpack("<f", raw[:4])[0]:.6g} q={raw.hex()}'
    print(f'{ins.address:x}: {ins.mnemonic} {ins.op_str}{extra}')
