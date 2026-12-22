"""Minimal PE32+ reader shared by the DaytonaUSA2-PS5 tools."""
import struct

class PE:
    def __init__(self, path):
        self.d = d = open(path, 'rb').read()
        pe = struct.unpack_from('<I', d, 0x3c)[0]
        n = struct.unpack_from('<H', d, pe + 6)[0]
        optsz = struct.unpack_from('<H', d, pe + 20)[0]
        opt = pe + 24
        self.entry = struct.unpack_from('<I', d, opt + 16)[0]
        self.base = struct.unpack_from('<Q', d, opt + 24)[0]
        self.size_of_image = struct.unpack_from('<I', d, opt + 56)[0]
        self.dirs = [struct.unpack_from('<II', d, opt + 112 + 8 * i) for i in range(16)]
        s = opt + optsz
        self.sections = []
        for i in range(n):
            name = d[s + i * 40:s + i * 40 + 8].rstrip(b'\0').decode()
            vs, va, rs, rp = struct.unpack_from('<IIII', d, s + i * 40 + 8)
            ch = struct.unpack_from('<I', d, s + i * 40 + 36)[0]
            self.sections.append(dict(name=name, va=va, vs=vs, raw=rp, rawsz=rs, flags=ch))

    def sec_of(self, rva):
        for s in self.sections:
            if s['va'] <= rva < s['va'] + max(s['vs'], s['rawsz']):
                return s
    def off(self, rva):
        s = self.sec_of(rva)
        if s is None or rva - s['va'] >= s['rawsz']:
            return None
        return rva - s['va'] + s['raw']
    def u32(self, rva): return struct.unpack_from('<I', self.d, self.off(rva))[0]
    def u64(self, rva): return struct.unpack_from('<Q', self.d, self.off(rva))[0]
    def cstr(self, rva):
        o = self.off(rva); return self.d[o:self.d.index(b'\0', o)].decode()

    def relocs(self):
        rr, rsz = self.dirs[5]
        p = self.off(rr); end = p + rsz
        out = []
        while p < end:
            pg, bs = struct.unpack_from('<II', self.d, p)
            for e in struct.unpack_from('<%dH' % ((bs - 8) // 2), self.d, p + 8):
                t = e >> 12
                if t == 10: out.append(pg + (e & 0xfff))
                elif t != 0: raise SystemExit('reloc type %d' % t)
            p += bs
        return out

    def imports(self):
        """[(dll, [(name, iat_rva)])]"""
        irva, _ = self.dirs[1]
        p = self.off(irva); out = []
        while True:
            ol, _, _, nm, ft = struct.unpack_from('<IIIII', self.d, p)
            if not nm: break
            q = ol or ft; slot = ft; fn = []
            while True:
                v = self.u64(q)
                if not v: break
                fn.append((self.cstr((v & 0x7fffffff) + 2) if not v >> 63 else 'ord%d' % (v & 0xffff), slot))
                q += 8; slot += 8
            out.append((self.cstr(nm), fn)); p += 20
        return out

def symbols(p):
    """{name: rva} from the exe's COFF symbol table (the upstream build keeps it)"""
    d = p.d
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    tab, n = struct.unpack_from('<II', d, pe + 12)
    strs = tab + 18 * n
    out = {}
    i = 0
    while i < n:
        e = tab + 18 * i
        if d[e:e + 4] == b'\0\0\0\0':
            o = strs + struct.unpack_from('<I', d, e + 4)[0]
            name = d[o:d.index(b'\0', o)]
        else:
            name = d[e:e + 8].rstrip(b'\0')
        val, sec = struct.unpack_from('<Ih', d, e + 8)
        if 0 < sec <= len(p.sections) and not name.startswith(b'.'):
            out.setdefault(name.decode('latin1'), p.sections[sec - 1]['va'] + val)
        i += 1 + d[e + 17]
    return out
