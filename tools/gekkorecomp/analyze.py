"""Function discovery and control-flow analysis for Gekko executables.

Model: every guest function becomes one host C function, and all guest
register state lives in the CPU context, so a function may legally be split
at any instruction boundary (fall-through becomes a tail call). Splits are
still avoided where possible because a loop that spans a split turns into
host recursion. Functions are assumed contiguous, which holds for
Metrowerks CodeWarrior output (the compiler used for GameCube titles).

Seeds:
  strong - entry point, `bl` targets, config-listed functions
  weak   - code addresses found in data (vtables, callbacks) and lis/addi
           constants that point into code, filtered to plausible starts
           and excluding jump-table targets.
"""

import struct
from collections import defaultdict
from .ppc import decode, bo_always

MAX_ITERS = 400


class JumpTable:
    def __init__(self, bctr, base, targets, relative, guessed):
        self.bctr = bctr
        self.base = base
        self.targets = targets
        self.relative = relative
        self.guessed = guessed


class Function:
    def __init__(self, start, end):
        self.start = start
        self.end = end              # exclusive bound of the contiguous range
        self.addrs = []             # reachable instruction addresses, sorted
        self.labels = set()         # branch targets inside the function
        self.chunks = []            # extra (lo, hi) ranges owned by the function
        self.calls = set()
        self.tailcalls = set()

    @property
    def name(self):
        return f'f_{self.start:08X}'


class Analysis:
    def __init__(self, img, cfg=None, log=print):
        self.img = img
        self.cfg = cfg or {}
        self.log = log
        self.insns = {}
        for s in img.code_sections():
            for o in range(0, len(s.data) - 3, 4):
                a = s.addr + o
                w = struct.unpack_from('>I', s.data, o)[0]
                self.insns[a] = decode(w, a)
        self.warnings = []
        self.dropped_weak = set()
        self.jumptables = {}
        self.funcs = {}

    # -- helpers -----------------------------------------------------------
    def code(self, a):
        return a in self.insns

    def ins(self, a):
        return self.insns.get(a)

    def warn(self, msg):
        self.warnings.append(msg)

    @staticmethod
    def is_pc_idiom(i):
        """`bl .+4` / `bcl 20,31,.+4`: reads the PC into LR, not a call."""
        return i.op in ('b', 'bc') and i.lk and i.target == i.addr + 4 and \
            (i.op == 'b' or bo_always(i.bo))

    # -- jump tables -----------------------------------------------------
    def _find_def(self, start, reg, limit=24):
        """Scan backwards from `start` (exclusive) for the last write to reg."""
        a = start - 4
        for _ in range(limit):
            i = self.ins(a)
            if i is None:
                return None, None
            f = i.f
            if i.is_branch and a != start - 4 and i.op == 'b':
                return None, None
            dst = f.get('d') if i.op not in ('stw', 'stwu', 'stb', 'stbu', 'sth', 'sthu',
                                            'stwx', 'stbx', 'sthx', 'stfs', 'stfd') else None
            if i.op in ('rlwinm', 'ori', 'oris', 'andi', 'andis', 'xori', 'xoris',
                        'and', 'or', 'xor', 'slw', 'srw', 'srawi', 'extsb', 'extsh'):
                dst = f.get('a')
            if i.op.startswith('cmp') or i.op.startswith('f') or i.op.startswith('ps'):
                dst = None
            if dst == reg:
                return a, i
            a -= 4
        return None, None

    def _const(self, at, reg, depth=0):
        """Resolve a register to a constant via lis/addi/ori chains."""
        if depth > 4:
            return None
        da, d = self._find_def(at, reg)
        if d is None:
            return None
        if d.op == 'addis' and d.a == 0:
            return (d.imm << 16) & 0xFFFFFFFF
        if d.op == 'addi':
            if d.a == 0:
                return d.imm & 0xFFFFFFFF
            hi = self._const(da, d.a, depth + 1)
            return None if hi is None else (hi + d.imm) & 0xFFFFFFFF
        if d.op == 'ori':
            hi = self._const(da, d.a if d.a != reg else d.s, depth + 1) if d.s != reg else None
            if d.s == reg or hi is None:
                hi = self._const(da, d.s, depth + 1)
            return None if hi is None else hi | d.imm
        return None

    def detect_jumptable(self, p):
        a = p - 4
        mt = None
        for _ in range(8):
            i = self.ins(a)
            if i is None:
                return None
            if i.op == 'mtspr' and i.spr == 9:
                mt = (a, i)
                break
            a -= 4
        if not mt:
            return None
        ma, mi = mt
        treg = mi.d
        da, d = self._find_def(ma, treg)
        relative = False
        if d is not None and d.op == 'add':
            # relative table: target = entry + table_base (either operand order)
            relative = True
            for lreg in (d.a, d.b):
                la, ld = self._find_def(da, lreg)
                if ld is not None and ld.op == 'lwzx':
                    da, d = la, ld
                    break
            else:
                return None
        if d is None or d.op != 'lwzx':
            return None
        lwa = da
        base = None
        idx_reg = None
        for breg, ireg in ((d.a, d.b), (d.b, d.a)):
            if breg == 0:
                continue
            v = self._const(lwa, breg)
            if v is not None:
                base, idx_reg = v, ireg
                break
        if base is None:
            return None
        # find the unscaled index and the bound check
        count = None
        sa, sdef = self._find_def(lwa, idx_reg)
        raw_idx = idx_reg
        if sdef is not None and sdef.op == 'rlwinm' and sdef.sh == 2 and sdef.mb == 0 and sdef.me == 29:
            raw_idx = sdef.s
        scan = lwa - 4
        for _ in range(32):
            i = self.ins(scan)
            if i is None:
                break
            if i.op == 'cmpli' and i.a in (raw_idx, idx_reg):
                count = i.imm + 1
                break
            scan -= 4
        if count is None:
            # strength-reduced loops keep the index and index*4 in different
            # registers: use the bounds check that directly guards the load
            # (cmplwi rX,N immediately followed by a conditional branch)
            scan = lwa - 4
            for _ in range(10):
                i = self.ins(scan)
                nx = self.ins(scan + 4)
                if i is None:
                    break
                if i.op == 'cmpli' and nx is not None and nx.op == 'bc':
                    count = i.imm + 1
                    break
                if i.op in ('b', 'bclr', 'bcctr'):
                    break
                scan -= 4
        targets = []
        guessed = count is None
        n = count if count is not None else 512
        if n > 4096:
            return None
        for k in range(n):
            w = self.img.read32(base + 4 * k)
            if w is None:
                break
            t = (base + struct.unpack('>i', struct.pack('>I', w))[0]) & 0xFFFFFFFF if relative else w
            if not self.code(t) or (guessed and abs(t - p) > 0x10000):
                if guessed:
                    break
                return None
            targets.append(t)
        if not targets:
            return None
        return JumpTable(p, base, targets, relative, guessed)

    # -- seeds -------------------------------------------------------------
    def _plausible_start(self, t):
        if t % 4 or not self.code(t):
            return False
        if self.insns[t].op == 'illegal':
            return False
        prev = self.ins(t - 4)
        if prev is None:
            return True
        if prev.word == 0:
            return True
        if prev.op == 'b' and not prev.lk:
            return True
        if prev.op in ('bclr', 'bcctr', 'rfi') and bo_always(prev.bo if prev.op != 'rfi' else 0x14) and not getattr(prev, 'lk', 0):
            return True
        if prev.op == 'rfi':
            return True
        return False

    def seeds(self):
        strong = {self.img.entry}
        strong |= set(self.cfg.get('functions', []))
        for a, i in self.insns.items():
            if i.op in ('b', 'bc') and i.lk and self.code(i.target) and not self.is_pc_idiom(i):
                strong.add(i.target)
        jt_targets = set()
        for a, i in self.insns.items():
            if i.op == 'bcctr' and not i.lk:
                jt = self.cfg.get('jumptables', {}).get(a)
                if jt is not None:
                    self.jumptables[a] = JumpTable(a, 0, list(jt), False, False)
                else:
                    jt = self.detect_jumptable(a)
                    if jt:
                        self.jumptables[a] = jt
                if a in self.jumptables:
                    jt_targets |= set(self.jumptables[a].targets)
        weak = set()
        for s in self.img.sections:
            if s.code:
                continue
            for o in range(0, len(s.data) - 3, 4):
                w = struct.unpack_from('>I', s.data, o)[0]
                if w not in jt_targets and self._plausible_start(w):
                    weak.add(w)
        # lis/addi constants pointing into code
        for a, i in self.insns.items():
            if i.op == 'addi' and i.a != 0:
                v = self._const(a + 4, i.d)
                if v is not None and v not in jt_targets and self._plausible_start(v):
                    weak.add(v)
        weak -= strong
        weak -= set(self.cfg.get('not_functions', []))
        return strong, weak, jt_targets

    # -- extents -------------------------------------------------------------
    def _walk(self, start, end, starts, chunks=()):
        """Recursive descent over a function's main range [start, end) plus
        any attached chunks (lo, hi). Returns (addrs, labels, calls,
        tailcalls, escapes); escapes are branch targets outside the function
        that are not known starts."""
        ranges = [(start, end)] + list(chunks)
        def inside(t):
            for lo, hi in ranges:
                if lo <= t < hi:
                    return True
            return False
        seen = set()
        labels = set()
        calls = set()
        tails = set()
        escapes = set()
        work = [start] + [lo for lo, _ in chunks]
        labels |= {lo for lo, _ in chunks}
        while work:
            a = work.pop()
            while inside(a) and a not in seen:
                if a != start and a in starts:
                    tails.add(a)            # fell through into another function
                    break
                i = self.ins(a)
                if i is None:
                    break
                seen.add(a)
                op = i.op
                if op == 'illegal':
                    break
                nxt = a + 4
                if self.is_pc_idiom(i):
                    pass
                elif op in ('b', 'bc'):
                    t = i.target
                    uncond = op == 'b' or (bo_always(i.bo) and not i.lk)
                    if i.lk:
                        calls.add(t)
                    elif t != start and inside(t) and (t not in starts):
                        labels.add(t)
                        work.append(t)
                    elif t in starts:
                        tails.add(t)
                    else:
                        escapes.add(t)
                    if uncond and not i.lk:
                        break
                elif op == 'bclr':
                    if bo_always(i.bo) and not i.lk:
                        break
                elif op == 'bcctr':
                    if not i.lk:
                        jt = self.jumptables.get(a)
                        if jt:
                            for t in jt.targets:
                                if inside(t) and t not in starts and t != start:
                                    labels.add(t)
                                    work.append(t)
                                elif t in starts:
                                    tails.add(t)
                                else:
                                    escapes.add(t)
                        if bo_always(i.bo):
                            break
                elif op == 'rfi':
                    break
                a = nxt
            else:
                if not inside(a) and a in starts and a not in seen:
                    tails.add(a)
        return seen, labels, calls, tails, escapes

    def run(self):
        strong, weak, jt_targets = self.seeds()
        starts = strong | weak
        chunks = {}                      # function start -> [(lo, hi)]
        for it in range(MAX_ITERS):
            order = sorted(starts)
            nxt = {order[k]: (order[k + 1] if k + 1 < len(order) else self._section_end(order[k]))
                   for k in range(len(order))}
            def next_start_after(t):
                import bisect
                k = bisect.bisect_right(order, t)
                return min(order[k] if k < len(order) else self._section_end(t), self._section_end(t))
            funcs, esc = {}, {}
            covered = set()
            for s in order:
                e = min(nxt[s], self._section_end(s))
                ch = chunks.get(s, [])
                seen, labels, calls, tails, escapes = self._walk(s, e, starts, ch)
                f = Function(s, e)
                f.addrs, f.labels, f.calls, f.tailcalls = sorted(seen), labels, calls, tails
                f.chunks = list(ch)
                funcs[s] = f
                esc[s] = escapes
                covered |= seen
            changed = False
            # orphans: escape targets that no function's walk reaches
            claim = defaultdict(set)
            for s, escapes in esc.items():
                for t in escapes:
                    if not self.code(t):
                        self.warn(f'{s:08X}: branch to non-code {t:08X}')
                    elif t not in covered:
                        claim[t].add(s)
                    elif t not in starts:
                        # inside another function's body: split there
                        starts.add(t)
                        changed = True
            for t, owners in claim.items():
                if len(owners) == 1:
                    s = next(iter(owners))
                    lo_hi = (t, next_start_after(t))
                    if lo_hi not in chunks.setdefault(s, []):
                        chunks[s].append(lo_hi)
                        changed = True
                elif t not in starts:
                    starts.add(t)        # shared code: becomes its own function
                    changed = True
            # a chunk that is now a start, or swallowed by a start, is dropped
            for s in list(chunks):
                kept = [(lo, hi) for (lo, hi) in chunks[s] if lo not in starts]
                if kept != chunks[s]:
                    chunks[s] = kept
                    changed = True
            # a start guessed only from a pointer (weak) whose code reaches an
            # invalid instruction is data that looks like code: drop it
            for s0, f in funcs.items():
                if s0 in weak and s0 in starts and any(self.insns[a].op == 'illegal' for a in f.addrs):
                    starts.discard(s0)
                    self.dropped_weak.add(s0)
                    changed = True
            if not changed:
                self.funcs = funcs
                break
        else:
            self.warn('function discovery did not converge')
            self.funcs = funcs
        self.funcs = {k: v for k, v in self.funcs.items() if v.addrs}
        return self.funcs

    def _section_end(self, a):
        s = self.img.find(a)
        return s.end if s else a + 4

    def func_containing(self, a):
        for f in self.funcs.values():
            if f.start <= a < f.end:
                return f
        return None
