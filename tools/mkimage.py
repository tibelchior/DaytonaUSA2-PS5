#!/usr/bin/env python3
"""Turns the PE image of daytona2.exe into an assembly file the PS5 title links in.

The PS5 title converter lays a program out as code | read-only | relro | data, so the
exe's own layout (every rip-relative displacement between code and data fixed by one
contiguous image) cannot be kept. This tool keeps the exe's machine code as it is and
re-targets what has to move:

  * every rip-relative operand and rel32 branch of the code that reaches another region
    (code -> data, code -> import table, ...) becomes an assembler expression, so the
    linker resolves it for the final layout;
  * every 64-bit absolute pointer (the PE's base relocations) becomes a `.quad`;
  * the 32-bit relative switch tables (`movslq (R,idx,4)`, `add R`, `jmp`) are rewritten
    for the new distance between code and table;
  * the three `%gs:` loads (TEB, fiber data) become loads from variables the runtime owns.

Output (in --out): sr_image.S, sr_image.bin (the exe, byte-patched), sr_imports.h (the import table).
The exe is the user's own copy; nothing of it is kept in the repository.
"""
import argparse, bisect, collections, os, struct, sys
sys.path.insert(0, os.path.dirname(__file__))
from pe import PE, symbols
import capstone
from capstone import x86_const as X

CODE0 = 0x1000
CODE1 = IMAGE_END = 0       # layout(): read from the exe
REGIONS, STARTS = [], []
ODD = {}            # rva of a `lea` -> bias (layout())
# Loops whose table address the compiler biased: `lea TABLE-START(%rip)`, indexed from START. The biased address lies in
# another region, so it must be re-targeted by where the loop really reads, or the console reads its own execute-only code
# (SYSTEM_XO_VIOLATION). (function, offset of the lea in it, START). A new release: check these again.
BIASED = [('r3d_lists_init', 0x50b, 0x1002a0), ('m3_isr_end', 0x2a, 0x100000)]


def layout(pe, sym):
    """code ends where the constructor list starts (pointers, kept at the end of .text); the rest follows the sections"""
    global CODE1, IMAGE_END
    sec = {s['name']: s['va'] for s in pe.sections}
    CODE1 = sym['__CTOR_LIST__']
    IMAGE_END = sec['.reloc']
    REGIONS[:] = [  # name, start rva, end rva, section, kind
        ('sr_hdr',  0x0,           0x1000,        '.data.sr_hdr',  'data'),
        ('sr_code', CODE0,         CODE1,         '.text.sr_code', 'code'),
        ('sr_rw1',  CODE1,         sec['.bss'],   '.data.sr_rw1',  'data'),
        ('sr_bss',  sec['.bss'],   sec['.idata'], '.bss.sr_bss',   'bss'),
        ('sr_rw3',  sec['.idata'], IMAGE_END,     '.data.sr_rw3',  'data'),
    ]
    STARTS[:] = [r[1] for r in REGIONS]
    ODD.clear()
    for fn, off, bias in BIASED:
        ODD[sym[fn] + off] = bias


def region_of(rva):
    i = bisect.bisect_right(STARTS, rva) - 1
    r = REGIONS[i]
    if not (r[1] <= rva < r[2]):
        raise SystemExit('rva %#x outside the image regions' % rva)
    return r


def expr(rva, adj=0):
    r = region_of(rva)
    return '%s%+d' % (r[0], rva - r[1] + adj)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('exe')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    pe = PE(a.exe)
    sym = symbols(pe)
    layout(pe, sym)
    img = bytearray(pe.d)
    base = pe.base
    os.makedirs(a.out, exist_ok=True)

    # ---- sections of the file by rva -> file offset (only for bytes we emit)
    def foff(rva):
        o = pe.off(rva)
        if o is None:
            raise SystemExit('no file bytes at rva %#x' % rva)
        return o

    # headers: the file's first 0x400 bytes (SizeOfHeaders) live at rva 0
    def file_range(r):
        """[(rva, fileoff, length)] of the file-backed parts of a region"""
        out = []
        if r[0] == 'sr_hdr':
            out.append((0, 0, 0x400))
        else:
            for s in pe.sections:
                lo = max(r[1], s['va']); hi = min(r[2], s['va'] + s['rawsz'])
                if lo < hi:
                    out.append((lo, s['raw'] + lo - s['va'], hi - lo))
        return out

    # ---- patches: dict region -> list of (rva, length, expression-string) in rva order
    patches = collections.defaultdict(list)

    def add_patch(rva, kind, target):
        patches[region_of(rva)[0]].append((rva, kind, target))

    # ---- code scan
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    code = bytes(img[foff(CODE0):foff(CODE0) + (CODE1 - CODE0)])
    # pdata function ranges give extra resync points
    pd = next(s for s in pe.sections if s['name'] == '.pdata')
    fn_ranges = []
    for k in range(0, pd['vs'] // 12):
        b, e, _u = struct.unpack_from('<III', pe.d, pd['raw'] + 12 * k)
        if b == 0 and e == 0:
            break
        fn_ranges.append((b, e))
    fn_ranges.sort()
    fn_starts = [b for b, e in fn_ranges]

    def fn_of(rva):
        i = bisect.bisect_right(fn_starts, rva) - 1
        if i >= 0 and fn_ranges[i][0] <= rva < fn_ranges[i][1]:
            return fn_ranges[i]
        return None

    cross = 0; same = 0; bad = 0
    gs_sites = []
    tables = {}          # table rva -> function range (or None)
    movslq_unresolved = []
    ins_count = 0
    pos = 0
    n = len(code)
    recent = collections.deque(maxlen=14)
    pending = []
    while pos < n:
        rva = CODE0 + pos
        got = False
        for ins in md.disasm(code[pos:pos + 15], rva, count=1):
            got = True
            ins_count += 1
            size = ins.size
            # %gs: segment accesses
            if ins.prefix[1] == 0x65:
                gs_sites.append((rva, ins))
            disp_off = ins.disp_offset
            rip_target = None
            for op in ins.operands:
                if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
                    rip_target = rva + size + op.mem.disp
            if rip_target is None and (ins.group(capstone.CS_GRP_JUMP) or ins.group(capstone.CS_GRP_CALL)):
                if ins.operands and ins.operands[0].type == X.X86_OP_IMM:
                    # rel32 branch (rel8 stays inside the function)
                    if size >= 5 and ins.mnemonic not in ('jrcxz', 'loop'):
                        tgt = ins.operands[0].imm
                        if not (CODE0 <= tgt < CODE1):
                            raise SystemExit('branch at %#x leaves the code: %#x' % (rva, tgt))
            if rip_target is not None:
                if rva in ODD:
                    bias = ODD.pop(rva)
                    if ins.mnemonic != 'lea':
                        raise SystemExit('the biased table at %#x is no lea any more: %s %s' % (rva, ins.mnemonic, ins.op_str))
                    trail = size - (disp_off + 4)
                    add_patch(rva + disp_off, 'R_X86_64_PC32', expr(rip_target + bias, -bias - (4 + trail)))
                    cross += 1
                    pos += size
                    break
                if not (0 <= rip_target < IMAGE_END):
                    raise SystemExit('unexpected rip target at %#x: %s %s -> %#x' % (rva, ins.mnemonic, ins.op_str, rip_target))
                tr = region_of(rip_target)
                if tr[0] == 'sr_code':
                    same += 1
                    if ins.mnemonic not in ('lea', 'call', 'jmp') and not ins.group(capstone.CS_GRP_JUMP):
                        print('  XO-read? %#x %s %s -> %#x' % (rva, ins.mnemonic, ins.op_str, rip_target))
                else:
                    cross += 1
                    trail = size - (disp_off + 4)
                    add_patch(rva + disp_off, 'R_X86_64_PC32', expr(rip_target, -(4 + trail)))
                    # `lea table(%rip), R` feeding a switch?
                    if ins.mnemonic == 'lea' and tr[0] == 'sr_rw1':
                        recent.append((rva, ins.operands[0].reg, rip_target))
            # a relative switch: movslq (R,idx,4) ; add R,dest ; jmp dest
            if ins.mnemonic == 'movsxd':
                for op in ins.operands:
                    if op.type == X.X86_OP_MEM and op.mem.scale == 4 and op.mem.base not in (0, X.X86_REG_RIP) and op.mem.index != 0:
                        pending.append((rva, op.mem.base, ins.operands[0].reg))
            if pending:
                still = []
                for (prva, pbase, pdest) in pending:
                    if rva - prva > 24:
                        continue
                    if ins.mnemonic == 'jmp' and ins.operands and ins.operands[0].type == X.X86_OP_REG and ins.operands[0].reg == pdest:
                        brk = None
                        for (lrva, lreg, ltgt) in reversed(recent):
                            if lreg == pbase:
                                brk = ltgt; break
                        if brk is None:
                            movslq_unresolved.append(prva)
                        else:
                            tables[brk] = fn_of(prva)
                        continue
                    still.append((prva, pbase, pdest))
                pending = still
            pos += size
            break
        if not got:
            bad += 1
            pos += 1
    if ODD:
        raise SystemExit('biased tables not found: %s' % [hex(x) for x in ODD])
    print('instructions %d, rip-relative same-region %d, cross-region %d, undecodable bytes %d, gs sites %d' %
          (ins_count, same, cross, bad, len(gs_sites)))
    print('switch tables %d, unresolved movslq %d' % (len(tables), len(movslq_unresolved)))
    if movslq_unresolved:
        print('  unresolved at', [hex(x) for x in movslq_unresolved[:10]])

    # ---- switch tables
    tb = sorted(tables)
    jt_entries = 0
    for ti, t in enumerate(tb):
        limit = tb[ti + 1] if ti + 1 < len(tb) else t + 4 * 4096
        fr = tables[t]
        k = 0
        while t + 4 * k < limit:
            e = struct.unpack_from('<i', pe.d, foff(t + 4 * k))[0]
            tgt = t + e
            ok = CODE0 <= tgt < CODE1 and (fr is None or fr[0] <= tgt < fr[1] or tgt >= 0x378000 or True)
            if fr is not None and not (fr[0] <= tgt < fr[1]):
                # cold parts of the function live elsewhere; accept targets in code reachable as .cold only
                ok = ok and tgt >= 0x377000
            if not ok:
                break
            add_patch(t + 4 * k, 'R_X86_64_PC32', expr(tgt, 4 * k))
            k += 1; jt_entries += 1
        if k == 0:
            print('  table %#x: no entries' % t)
    print('switch table entries %d' % jt_entries)

    # ---- the %gs: loads
    gs_info = []
    for rva, ins in gs_sites:
        raw = bytes(code[rva - CODE0:rva - CODE0 + ins.size])
        gs_info.append((rva, raw.hex(), ins.mnemonic + ' ' + ins.op_str))
    for g in gs_info:
        print('  gs', hex(g[0]), g[1], g[2])

    # ---- pointers (base relocations)
    nreloc = 0
    for r in pe.relocs():
        if not any(rg[1] <= r < rg[2] for rg in REGIONS):
            continue
        v = pe.u64(r)
        t = v - base
        if t < 0 or t > IMAGE_END:
            raise SystemExit('reloc at %#x points outside the image: %#x' % (r, v))
        rg = region_of(r)
        if rg[0] == 'sr_code':
            raise SystemExit('base relocation inside code at %#x' % r)
        add_patch(r, 'R_X86_64_64', expr(t))
        nreloc += 1
    print('pointer relocations %d' % nreloc)

    # ---- gs patches go into the byte image + symbol patches
    GS = {0x30: 'sr_gs_teb', 0x20: 'sr_gs_fiber'}
    for rva, hx, txt in gs_info:
        raw = bytes.fromhex(hx)
        if not (len(raw) == 9 and raw[:3] == b'\x65\x48\x8b' and raw[4] == 0x25):
            raise SystemExit('unexpected gs instruction at %#x: %s %s' % (rva, hx, txt))
        reg = raw[3] >> 3 & 7
        disp = struct.unpack_from('<I', raw, 5)[0]
        o = foff(rva)
        if disp == 0x20:
            # the current fiber is per thread: `call sr_get_fiber` (result in rax, every other register kept) + a 4-byte nop
            if reg != 0:
                raise SystemExit('gs:0x20 load into a register other than rax at %#x' % rva)
            img[o:o + 9] = b'\xe8\0\0\0\0' + b'\x0f\x1f\x40\x00'
            patches['sr_code'].append((rva + 1, 'R_X86_64_PC32', 'sr_get_fiber-4'))
            continue
        gsym = GS[disp]
        # mov sym(%rip), %reg  = 48 8b (modrm: 00 reg 101) rel32 ; padded with a 2-byte nop
        new = bytes([0x48, 0x8b, (reg << 3) | 5]) + b'\0\0\0\0' + b'\x66\x90'
        img[o:o + 9] = new
        patches['sr_code'].append((rva + 3, 'R_X86_64_PC32', '%s-4' % gsym))

    # ---- the exe's own x87 libm routines are replaced by the runtime's (the console's process dies inside them); by symbol name, so a new
    # release only needs a rebuild. emutls: the runtime's per-thread table.
    LIBM = {n: n for n in ('pow', 'exp', 'log', 'log2', 'logf', 'sin', 'sinf', 'cos', 'cosf', 'atan2', 'atan2f', 'fmod', 'fmodf', 'ldexp',
                           'frexp', 'cbrt', 'hypot', 'log2f', 'sincos', 'sincosf', 'acosf', 'asinf')}
    LIBM['__emutls_get_address'] = 'emutls'
    done = []
    for sname, name in LIBM.items():
        if sname not in sym:
            continue                        # not linked into this exe
        frva = sym[sname]
        o = foff(frva)
        img[o:o + 5] = b'\xe9\0\0\0\0'      # jmp sr_m_<name>
        patches['sr_code'].append((frva + 1, 'R_X86_64_PC32', 'sr_m_%s-4' % name))
        done.append(sname)
    print('replaced:', ' '.join(done))
    # ---- floor / ceil / rint / sqrt are one SSE4.1 instruction: written straight into the exe's routines
    INLINE = {'floor': '660f3a0bc009c3', 'floorf': '660f3a0ac009c3', 'ceil': '660f3a0bc00ac3', 'ceilf': '660f3a0ac00ac3',
              'nearbyint': '660f3a0bc00cc3', 'nearbyintf': '660f3a0ac00cc3', 'lrint': 'f2480f2dc0c3', 'sqrt': 'f20f51c0c3', 'sqrtf': 'f30f51c0c3'}
    for name, code in INLINE.items():
        if name not in sym:
            continue
        b = bytes.fromhex(code); o = foff(sym[name]); img[o:o + len(b)] = b
    # ---- the pad's stick-position crosshair (platform_present's crosshair.isra.0) is drawn in the middle of the picture: not wanted
    if 'crosshair.isra.0' in sym:
        img[foff(sym['crosshair.isra.0'])] = 0xc3
    # ---- emit
    with open(os.path.join(a.out, 'sr_image.bin'), 'wb') as f:
        f.write(img)
    with open(os.path.join(a.out, 'sr_image.S'), 'w') as o:
        o.write('# generated by tools/mkimage.py from daytona2.exe: do not edit\n')
        for name, lo, hi, sect, kind in REGIONS:
            flags = {'code': '"ax",@progbits', 'data': '"aw",@progbits', 'bss': '"aw",@nobits'}[kind]
            o.write('\n.section %s,%s\n' % (sect, flags))
            o.write('.balign 4096\n.skip %d\n' % (lo % 4096))
            o.write('.globl %s\n%s:\n' % (name, name))
            if kind == 'bss':
                o.write('.skip %d\n' % (hi - lo))
                continue
            emit_bytes(o, file_range((name, lo, hi, sect, kind)), lo, hi)
            seen = set()
            for rva, rkind, target in sorted(patches.get(name, [])):
                if rva in seen:
                    raise SystemExit('two patches at %#x in %s' % (rva, name))
                seen.add(rva)
                o.write('.reloc %s+%d, %s, %s\n' % (name, rva - lo, rkind, target))
    # ---- imports
    iat = next(x['va'] for x in pe.sections if x['name'] == '.idata')
    with open(os.path.join(a.out, 'sr_imports.h'), 'w') as o:
        o.write('// generated by tools/mkimage.py: the exe\'s import table (dll, function, slot offset in sr_rw3)\n')
        o.write('#define SR_IAT_BASE_RVA 0x%x\n' % iat)
        o.write('#define SR_CODE_END 0x%x\n' % CODE1)
        o.write('static const struct { const char *dll, *name; unsigned slot; } sr_imports[] = {\n')
        for dll, fns in pe.imports():
            for nm, slot in fns:
                o.write('    {"%s", "%s", 0x%x},\n' % (dll, nm, slot - iat))
        o.write('    {0, 0, 0}\n};\n')
        o.write('#define SR_ENTRY_OFFSET 0x%x\n' % (pe.entry - CODE0))
    print('wrote', a.out)


def emit_bytes(o, ranges, lo, hi):
    """emit [lo, hi) of a region: file bytes via .incbin, the remainder (past the raw data) as zeros"""
    cur = lo
    while cur < hi:
        for (rva, fo, ln) in ranges:
            if rva <= cur < rva + ln:
                take = min(hi, rva + ln) - cur
                o.write('.incbin "sr_image.bin", %d, %d\n' % (fo + cur - rva, take))
                cur += take
                break
        else:
            # no file bytes here: zeros up to the next file range or hi
            nxt = min([rva for (rva, fo, ln) in ranges if rva > cur] + [hi])
            nxt = min(nxt, hi)
            o.write('.skip %d\n' % (nxt - cur))
            cur = nxt


main()
