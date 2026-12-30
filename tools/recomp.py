#!/usr/bin/env python3
"""Translates the game's main program to C.

recomp.py DISC.bin OUTDIR [ENTRIES]

Functions are found from calls, pointers in the data and ENTRIES, a list of
addresses the interpreter was seen starting at (see tools/entries.txt). What is
missed still works: the interpreter runs it. Each function takes the address to
start from and returns the address where control went, so any mix works.
"""
import os
import struct
import sys

SECTOR, DATA = 2352, 24
NAMES = 'zero at v0 v1 a0 a1 a2 a3 t0 t1 t2 t3 t4 t5 t6 t7 s0 s1 s2 s3 s4 s5 s6 s7 t8 t9 k0 k1 gp sp fp ra'.split()
ALL = (1 << 32) - 2
FILES = 12

# The renderer is hand-written assembly: it uses sp, gp and ra as plain registers
# and calls as jumps. Its routines are joined into groups that know each other,
# where calls and returns are gotos.
ASSEMBLY = 0x80038C00, 0x80045800


def read_program(path):
    with open(path, 'rb') as image:
        def read(lba, size):
            out = b''
            for i in range((size + 2047) // 2048):
                image.seek((lba + i) * SECTOR + DATA)
                out += image.read(2048)
            return out[:size]

        root = read(16, 2048)[156:190]
        at, size = struct.unpack_from('<I', root, 2)[0], struct.unpack_from('<I', root, 10)[0]
        directory = read(at, size)
        files, o = {}, 0
        while o < len(directory):
            n = directory[o]
            if n == 0:
                o = (o // 2048 + 1) * 2048
                continue
            entry = directory[o:o + n]
            files[entry[33:33 + entry[32]].split(b';')[0].decode('latin1')] = struct.unpack_from('<I', entry, 2)[0], struct.unpack_from('<I', entry, 10)[0]
            o += n
        config = read(*files['SYSTEM.CNF']).decode('latin1')
        name = config.split('cdrom:')[1].split(';')[0].strip('\\/ ')
        program = read(*files[name])
    entry, _, start, length = struct.unpack_from('<4I', program, 16)
    return name, entry, start, struct.unpack('<%dI' % (length // 4), program[2048:2048 + length])


# The loop that waits for the vertical blank: skip to the next event instead.
# (vertical blank, data from the disc)
IDLE = {0x8004B57C, 0x800140F0}

# Functions that use the hardware's registers: the libraries, and these. The PC
# build stops with a message when one is missing.
LIBRARIES = 0x80045800
HARDWARE = set()


class Op:
    """One instruction: what it reads and writes, and its kind."""

    def __init__(self, pc, w):
        self.pc, self.w = pc, w
        op, rs, rt, rd = w >> 26, w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
        self.op, self.rs, self.rt, self.rd = op, rs, rt, rd
        self.imm = (w & 0xFFFF) - ((w & 0x8000) << 1)
        self.kind = 'plain'  # or load, branch, jump, call, jr, jalr, syscall, bad
        self.target = None
        reads, writes = 0, 0
        f = w & 63
        if w == 0:
            pass
        elif op == 0:
            if f in (0, 2, 3):
                reads, writes = 1 << rt, 1 << rd
            elif f in (4, 6, 7) or 32 <= f <= 39 or f in (42, 43):
                reads, writes = 1 << rs | 1 << rt, 1 << rd
            elif f == 8:
                self.kind, reads = 'jr', 1 << rs
            elif f == 9:
                self.kind, reads, writes = 'jalr', 1 << rs, 1 << rd
            elif f == 12:
                self.kind, reads, writes = 'syscall', 1 << 4, 1 << 2
            elif f == 13:
                pass  # break: compilers put it after divisions, for errors
            elif f in (16, 18):
                writes = 1 << rd
            elif f in (17, 19):
                reads = 1 << rs
            elif 24 <= f <= 27:
                reads = 1 << rs | 1 << rt
            else:
                self.kind = 'bad'
        elif op == 1:
            self.kind, reads, self.target = 'branch', 1 << rs, pc + 4 + self.imm * 4
            if rt & 16:
                self.kind, writes = 'bal', 1 << 31
            if rt & ~17:
                self.kind = 'bad'
        elif op in (2, 3):
            self.kind = 'jump' if op == 2 else 'call'
            self.target = pc & 0xF0000000 | (w & 0x3FFFFFF) << 2
            writes = 0 if op == 2 else 1 << 31
        elif 4 <= op <= 7:
            self.kind, self.target = 'branch', pc + 4 + self.imm * 4
            reads = 1 << rs | (1 << rt if op < 6 else 0)
        elif 8 <= op <= 14:
            reads, writes = 1 << rs, 1 << rt
        elif op == 15:
            writes = 1 << rt
        elif op == 16:
            if rs == 0:
                self.kind, writes = 'load', 1 << rt
            elif rs == 4:
                reads = 1 << rt
            elif rs != 16:
                self.kind = 'bad'
        elif op == 18:
            if rs & 16:
                pass
            elif rs in (0, 2):
                self.kind, writes = 'load', 1 << rt
            elif rs in (4, 6):
                reads = 1 << rt
            else:
                self.kind = 'bad'
        elif op in (32, 33, 34, 35, 36, 37, 38):
            self.kind, reads, writes = 'load', 1 << rs, 1 << rt
            if op in (34, 38):
                reads |= 1 << rt
        elif op in (40, 41, 42, 43, 46):
            reads = 1 << rs | 1 << rt
        elif op in (50, 58):
            reads = 1 << rs
        else:
            self.kind = 'bad'
        self.reads, self.writes = reads & ALL, writes & ALL
        self.flow = self.kind in ('branch', 'bal', 'jump', 'call', 'jr', 'jalr')


class Program:
    def __init__(self, entry, start, words, extra):
        self.start, self.words, self.end = start, words, start + len(words) * 4
        self.ops = {}
        self.entries = {entry} | {a for a in extra if self.inside(a)}
        self.functions = {}
        self.tables = {}
        self.find()

    def inside(self, a):
        return self.start <= a < self.end and a % 4 == 0

    def word(self, a):
        return self.words[(a - self.start) // 4]

    def at(self, a):
        if a not in self.ops:
            self.ops[a] = Op(a, self.word(a))
        return self.ops[a]

    def jump_table(self, jr):
        """Targets of `jr reg` after `lui/addiu table; addu; lw reg`."""
        if jr in self.tables:
            return self.tables[jr]
        found = []
        load = None
        base = {}
        for a in range(max(self.start, jr.pc - 80), jr.pc, 4):
            o = self.at(a)
            if o.op == 15:
                base[o.rt] = (o.w & 0xFFFF) << 16
            elif o.op == 9 and o.rs in base:
                base[o.rt] = base[o.rs] + o.imm & 0xFFFFFFFF
            elif o.op == 0 and o.w & 63 == 33 and (o.rs in base) != (o.rt in base):
                base[o.rd] = base[o.rs] if o.rs in base else base[o.rt]
            elif o.op == 35 and o.rt == jr.rs and o.rs in base:
                load = base[o.rs] + o.imm & 0xFFFFFFFF
        if load is not None and self.inside(load):
            while self.inside(load) and self.inside(self.word(load)) and len(found) < 512:
                if abs(self.word(load) - jr.pc) > 0x4000:
                    break
                found.append(self.word(load))
                load += 4
        self.tables[jr] = found
        return found

    def body(self, entry):
        """Addresses reached from entry without going through another function."""
        seen, todo, labels, bad = set(), [entry], {entry}, False
        while todo:
            a = todo.pop()
            while a not in seen:
                if not self.inside(a) or not self.inside(a + 4):
                    bad = True
                    break
                if a != entry and a in self.entries:
                    break
                o = self.at(a)
                if o.kind == 'bad':
                    bad = True
                    break
                seen.add(a)
                if not o.flow:
                    a += 4
                    continue
                seen.add(a + 4)
                if self.at(a + 4).flow or self.at(a + 4).kind in ('bad', 'syscall'):
                    bad = True
                if o.kind == 'branch':
                    todo.append(o.target)
                    labels.add(o.target)
                    if o.op == 4 and o.rs == o.rt:
                        break
                elif o.kind == 'jump':
                    todo.append(o.target)
                    labels.add(o.target)
                    break
                elif o.kind == 'jr':
                    if o.rs != 31:
                        targets = self.jump_table(o)
                        todo += targets
                        labels.update(targets)
                    break
                labels.add(a + 8)
                a += 8
        return seen, labels, bad

    def find(self):
        text = [i for i, w in enumerate(self.words) if w == 0x03E00008]
        after_return = set()
        for i in text:
            a = self.start + i * 4 + 8
            while self.inside(a) and self.word(a) == 0:
                after_return.add(a)
                a += 4
            after_return.add(a)
        self.entries |= {w for w in self.words if w in after_return}
        for i, w in enumerate(self.words):  # and those made in code
            if w >> 26 == 15:
                for k in range(i + 1, min(i + 6, len(self.words))):
                    o = self.words[k]
                    if o >> 26 == 9 and o >> 21 & 31 == w >> 16 & 31:
                        a = ((w & 0xFFFF) << 16) + (o & 0xFFFF) - ((o & 0x8000) << 1)
                        if a in after_return:
                            self.entries.add(a)
        done, todo = set(), sorted(self.entries)
        rejected = set()
        while todo:
            entry = todo.pop()
            if entry in done:
                continue
            done.add(entry)
            seen, _, bad = self.body(entry)
            if bad:
                rejected.add(entry)
                continue
            for a in seen:
                o = self.at(a)
                if o.kind in ('call', 'bal') and self.inside(o.target):
                    self.entries.add(o.target)
                    todo.append(o.target)
        self.entries -= rejected
        self.owner, self.group = {}, {}
        for entry in sorted(self.entries):
            seen, labels, bad = self.body(entry)
            if not bad:
                self.functions[entry] = seen, labels
                self.owner[entry] = entry
        self.join()
        print('%d functions, %d instructions, %d rejected' % (len(self.functions), len(set().union(*(f[0] for f in self.functions.values()))), len(rejected)))


    def join(self):
        first, last = ASSEMBLY
        constants = {}
        for a in range(first, last, 4):  # addresses the code makes for itself
            o = self.at(a)
            if o.op != 15:
                continue
            for b in range(a + 4, min(a + 48, last), 4):
                n = self.at(b)
                if n.op in (9, 13) and n.rs == o.rt:
                    low = n.imm if n.op == 9 else n.w & 0xFFFF
                    constants[a] = ((o.w & 0xFFFF) << 16) + low & 0xFFFFFFFF
                    break
        known = {a for a in self.functions if first <= a < last}
        while True:
            seen = set().union(*(self.functions[a][0] for a in known))
            more = {c for a, c in constants.items() if a in seen and first <= c < last and c % 4 == 0} - known - {None}
            for a in seen:
                o = self.at(a)
                if o.kind in ('call', 'bal') and first <= o.target < last and o.target not in known:
                    more.add(o.target)
            fresh = False
            for a in sorted(more):
                body, labels, _ = self.body(a)
                known.add(a)
                self.functions[a] = body, labels
                fresh = True
            if not fresh:
                break
        self.entries |= known
        parent = {a: a for a in known}

        def top(a):
            while parent[a] != a:
                a = parent[a]
            return a
        holder = {}
        for a in sorted(known):
            for b in self.functions[a][0]:
                if b in holder:
                    parent[top(a)] = top(holder[b])
                holder[b] = a
        for a in sorted(known):
            for b in self.functions[a][0]:
                for target in (self.at(b).target, constants.get(b)):
                    if target in holder:
                        parent[top(a)] = top(holder[target])
        groups = {}
        for a in sorted(known):
            groups.setdefault(top(a), []).append(a)
        for members in groups.values():
            if len(members) == 1 and self.plain(members[0]):
                self.owner[members[0]] = members[0]
                continue
            seen = set().union(*(self.functions[a][0] for a in members))
            labels = set(members).union(*(self.functions[a][1] for a in members))
            for a in members:
                del self.functions[a]
                self.owner[a] = members[0]
            self.functions[members[0]] = seen, labels
            self.group[members[0]] = set(members)
            print('group %x: %d routines, %d instructions' % (members[0], len(members), len(seen)))

    def plain(self, a):
        return all(self.at(b).kind != 'jr' or self.at(b).rs == 31 for b in self.functions[a][0])


def r(i):
    return NAMES[i] if i else '0'


class Writer:
    def __init__(self, program, entry):
        self.p, self.entry = program, entry
        self.seen, self.labels = program.functions[entry]
        self.labels = {a for a in self.labels if a in self.seen}
        self.members = program.group.get(entry)
        self.hardware = entry >= LIBRARIES or entry in HARDWARE or bool(self.members and self.members & HARDWARE)
        self.lines = []
        self.used = 0
        for a in self.seen:
            self.used |= program.at(a).reads | program.at(a).writes
        self.flow()
        if self.members:
            self.live = dict.fromkeys(self.blocks, 0)
            self.dirty = dict.fromkeys(self.blocks, 0)

    # Data flow, by instruction, delay slots folded into their branch.

    def steps(self):
        """Blocks as lists of addresses; a branch stands for itself and its slot."""
        out, order = {}, sorted(self.seen)
        for label in sorted(self.labels):
            block, a = [], label
            while a in self.seen:
                block.append(a)
                if self.p.at(a).flow:
                    break
                a += 4
                if a in self.labels:
                    break
            out[label] = block
        return out

    def after(self, block):
        """Successor labels in this function, and whether control can leave."""
        a = block[-1]
        o = self.p.at(a)
        if not o.flow:
            return ([a + 4], False) if a + 4 in self.labels else ([], True)
        if o.kind == 'branch':
            nexts = [o.target] + ([] if o.op == 4 and o.rs == o.rt else [a + 8])
        elif o.kind == 'jump':
            nexts = [o.target]
        else:
            return [], True  # everything is written back around calls
        return [n for n in nexts if n in self.labels], any(n not in self.labels for n in nexts)

    def flow(self):
        self.blocks = self.steps()
        succ = {b: self.after(l) for b, l in self.blocks.items()}
        # dirty: may differ from memory on the way in.
        self.dirty = dict.fromkeys(self.blocks, 0)
        changed = True
        while changed:
            changed = False
            for b in self.blocks:
                l = self.blocks[b]
                out = self.dirty[b]
                for a in l:
                    o = self.p.at(a)
                    out |= o.writes
                    if o.flow:
                        out |= self.p.at(a + 4).writes
                for n in succ[b][0]:
                    if out & ~self.dirty[n]:
                        self.dirty[n] |= out
                        changed = True
        gen, kill = {}, {}
        for b, l in self.blocks.items():
            read = written = 0
            for a in l:
                o = self.p.at(a)
                read |= o.reads & ~written
                if o.flow:
                    slot = self.p.at(a + 4)
                    if o.kind in ('call', 'bal', 'jalr'):
                        written |= o.writes
                    read |= slot.reads & ~written
                    written |= slot.writes
                else:
                    written |= o.writes
            # Writing back a register that only some paths changed needs its value.
            if succ[b][1]:
                changes = self.dirty[b]
                for a in l:
                    changes |= self.p.at(a).writes
                if self.p.at(l[-1]).flow:
                    changes |= self.p.at(l[-1] + 4).writes
                read |= changes & ~written
            gen[b], kill[b] = read, written
        # live: needs loading on the way in.
        self.live = dict.fromkeys(self.blocks, 0)
        changed = True
        while changed:
            changed = False
            for b in reversed(list(self.blocks)):
                out = 0
                for n in succ[b][0]:
                    out |= self.live[n]
                new = gen[b] | out & ~kill[b]
                if new != self.live[b]:
                    self.live[b], changed = new, True

    # Output

    def put(self, text):
        self.lines.append('    ' + text)

    def save(self, mask):
        if self.members:
            self.put('SAVE();')
            return
        names = [i for i in range(1, 32) if mask >> i & 1]
        if names:
            self.put(' '.join('R(%d) = %s;' % (i, r(i)) for i in names))

    def load(self, mask):
        names = [i for i in range(1, 32) if mask >> i & 1]
        if names:
            self.put(' '.join('%s = R(%d);' % (r(i), i) for i in names))

    def goto(self, a, dirty, here, indent=''):
        """Goes to a, in this function or another one."""
        if a in self.labels:
            if a <= here:  # a loop: let time pass
                # Interrupts put all registers back, so ours can stay as they are.
                if a in IDLE:
                    self.put('%scpu.left = 0;' % indent)
                self.put('%sif (cpu.left <= 0)' % indent)
                self.put('%s    hw_run();' % indent)
            self.put('%sgoto L%x;' % (indent, a))
        else:
            self.save(dirty)
            if a in self.p.owner:
                self.put('%sreturn f_%x(0x%Xu);' % (indent, self.p.owner[a], a))
            else:
                self.put('%sreturn 0x%Xu;' % (indent, a))

    def value(self, o):
        s, t, sh = r(o.rs), r(o.rt), o.w >> 6 & 31
        address = '%s + %d' % (s, o.imm) if o.imm else s
        address = address.replace('+ -', '- ')
        place = '%s, %d' % (s, o.imm) if o.rs else '0x%Xu, 0' % (o.imm & 0xFFFFFFFF)
        if o.rs == 0:
            address = '0x%Xu' % (o.imm & 0xFFFFFFFF)
        u = o.w & 0xFFFF
        if o.op == 0:
            return {
                0: '%s << %d' % (t, sh), 2: '%s >> %d' % (t, sh), 3: '(u32)((s32)%s >> %d)' % (t, sh),
                4: '%s << (%s & 31)' % (t, s), 6: '%s >> (%s & 31)' % (t, s), 7: '(u32)((s32)%s >> (%s & 31))' % (t, s),
                16: 'cpu.hi', 18: 'cpu.lo', 32: '%s + %s' % (s, t), 33: '%s + %s' % (s, t), 34: '%s - %s' % (s, t), 35: '%s - %s' % (s, t),
                36: '%s & %s' % (s, t), 37: '%s | %s' % (s, t), 38: '%s ^ %s' % (s, t), 39: '~(%s | %s)' % (s, t),
                42: '(s32)%s < (s32)%s' % (s, t), 43: '(u32)%s < (u32)%s' % (s, t),
            }[o.w & 63]
        if o.op == 16:
            return 'recomp_mfc0(%d)' % o.rd
        if o.op == 18:
            return 'recomp_mfc2(%d)' % o.rd if o.rs == 0 else 'recomp_cfc2(%d)' % o.rd
        return {
            8: address, 9: address, 10: '(s32)%s < %d' % (s, o.imm), 11: '(u32)%s < 0x%Xu' % (s, o.imm & 0xFFFFFFFF),
            12: '%s & 0x%X' % (s, u), 13: '%s | 0x%X' % (s, u), 14: '%s ^ 0x%X' % (s, u), 15: '0x%Xu' % (u << 16),
            32: '(u32)(s32)(s8)READ8(%s)' % place, 33: '(u32)(s32)(s16)READ16(%s)' % place, 34: 'READ_LEFT(%s, %s)' % (place, t),
            35: 'READ32(%s)' % place, 36: 'READ8(%s)' % place, 37: 'READ16(%s)' % place, 38: 'READ_RIGHT(%s, %s)' % (place, t),
        }[o.op]

    def effect(self, o):
        """An instruction without a register result, or None."""
        s, t = r(o.rs), r(o.rt)
        place = '%s, %d' % (s, o.imm) if o.rs else '0x%Xu, 0' % (o.imm & 0xFFFFFFFF)
        if o.op == 0:
            return {
                13: 'recomp_break(0x%Xu);' % o.pc,
                17: 'cpu.hi = %s;' % s, 19: 'cpu.lo = %s;' % s,
                24: '{ s64 p = (s64)(s32)%s * (s32)%s; cpu.lo = (u32)p; cpu.hi = (u32)(p >> 32); }' % (s, t),
                25: '{ u64 p = (u64)%s * %s; cpu.lo = (u32)p; cpu.hi = (u32)(p >> 32); }' % (s, t),
                26: 'recomp_div(%s, %s);' % (s, t), 27: 'recomp_divu(%s, %s);' % (s, t),
            }.get(o.w & 63)
        if o.op == 16:
            return {4: 'recomp_mtc0(%d, %s);' % (o.rd, t), 16: 'recomp_rfe();'}.get(o.rs)
        if o.op == 18:
            if o.rs & 16:
                direct = {1: 'gte_rtps();', 0x30: 'gte_rtpt();', 0x2A: 'gte_dpct();'}.get(o.w & 63) if o.w >> 19 & 1 and not o.w >> 10 & 1 else None
                direct = {6: 'gte_nclip();', 0x2D: 'gte_avsz3();', 0x2E: 'gte_avsz4();'}.get(o.w & 63, direct)
                return direct or 'gte_command(0x%Xu);' % (o.w & 0x1FFFFFF)
            return {4: 'recomp_mtc2(%d, %s);' % (o.rd, t), 6: 'recomp_ctc2(%d, %s);' % (o.rd, t)}.get(o.rs)
        return {
            40: 'WRITE8(%s, %s);' % (place, t), 41: 'WRITE16(%s, %s);' % (place, t), 42: 'WRITE_LEFT(%s, %s);' % (place, t),
            43: 'WRITE32(%s, %s);' % (place, t), 46: 'WRITE_RIGHT(%s, %s);' % (place, t),
            50: 'recomp_mtc2(%d, READ32(%s));' % (o.rt, place), 58: 'WRITE32(%s, recomp_mfc2(%d));' % (place, o.rt),
        }.get(o.op)

    def simple(self, o):
        """Any instruction that does not change the flow."""
        if o.w == 0:
            return
        text = self.effect(o)
        if text is not None:
            self.put(text)
        elif o.writes:
            self.put('%s = %s;' % (r(o.writes.bit_length() - 1), self.value(o)))
        elif o.kind == 'load':
            self.put('(void)(%s);' % self.value(o))

    def delayed(self, o, follower):
        """Whether the next instruction still sees the register o loads as it was."""
        return o.kind == 'load' and o.writes & follower.reads and not (o.op in (34, 38) and False)

    def condition(self, o):
        s, t = r(o.rs), r(o.rt)
        if o.op == 1:
            return '(s32)%s %s 0' % (s, '>=' if o.rt & 1 else '<')
        return {4: '%s == %s' % (s, t), 5: '%s != %s' % (s, t), 6: '(s32)%s <= 0' % s, 7: '(s32)%s > 0' % s}[o.op]

    def block(self, label):
        dirty = self.dirty[label]
        addresses = self.blocks[label]
        self.lines.append('L%x:' % label)
        count = len(addresses) + (1 if self.p.at(addresses[-1]).flow else 0)
        if self.cost[label]:
            self.put('cpu.left -= %d;' % self.cost[label])
        if label == self.entry or self.is_entry(label) and label in self.p.owner:
            self.put('PROFILE(0x%X);' % label)
        pending = None  # register whose load lands after the next instruction
        for a in addresses:
            o = self.p.at(a)
            landing, pending = pending, None
            if o.kind == 'syscall':
                self.put('R(4) = a0; cpu_syscall(0); v0 = R(2);')
                dirty |= o.writes
                continue
            if o.flow:
                self.leave(o, dirty, landing)
                return
            follower = self.p.at(a + 4) if self.p.inside(a + 4) else None
            merges = follower is not None and follower.op in (34, 38) and follower.kind == 'load' and follower.rt == o.rt and not (follower.rs == o.rt)
            if a != addresses[-1] and self.delayed(o, follower) and not merges:
                self.put('late = %s;' % self.value(o))
                pending = o.writes
                dirty |= o.writes
            else:
                self.simple(o)
                dirty |= o.writes
            if landing and not o.writes & landing:
                self.put('%s = late;' % r(landing.bit_length() - 1))
            elif landing and o.writes & landing and pending is None:
                pass
        end = addresses[-1] + 4
        if end in self.labels:
            self.put('goto L%x;' % end)
        else:
            self.goto(end, dirty, end)

    def leave(self, o, dirty, landing):
        slot = self.p.at(o.pc + 4)
        back = o.pc + 8

        def land():
            if landing:
                self.put('%s = late;' % r(landing.bit_length() - 1))
        if o.kind == 'branch':
            always = o.op == 4 and o.rs == o.rt
            if not always:
                self.put('taken = %s;' % self.condition(o))
            land()
            self.simple(slot)
            dirty |= slot.writes
            if always:
                self.goto(o.target, dirty, o.pc)
                return
            self.put('if (taken) {')
            self.goto(o.target, dirty, o.pc, '    ')
            self.put('}')
            self.goto(back, dirty, o.pc)
        elif o.kind == 'jump':
            land()
            self.simple(slot)
            self.goto(o.target, dirty | slot.writes, o.pc)
        elif o.kind == 'jr':
            self.put('pc = %s;' % r(o.rs))
            land()
            self.simple(slot)
            dirty |= slot.writes
            if self.members:
                self.put('goto top;')
                return
            self.save(dirty)
            if o.rs == 31:
                self.put('return pc;')
            else:
                targets = sorted(t for t in set(self.p.jump_table(o)) if t in self.labels)
                if targets:
                    self.put('goto top;')
                else:
                    self.put('return recomp_jump(pc);')
        else:  # calls
            if o.kind == 'jalr':
                self.put('pc = %s;' % r(o.rs))
            elif o.kind == 'bal':
                self.put('taken = %s;' % self.condition(o))
            link = o.writes.bit_length() - 1
            land()
            if o.writes:
                self.put('%s = 0x%Xu;' % (r(link), back))
            self.simple(slot)
            dirty |= o.writes | slot.writes
            if self.members and o.kind == 'jalr':
                self.put('goto top;')
                return
            if self.members and o.target in self.labels:
                if o.kind == 'bal':
                    self.put('if (!taken)')
                    self.goto(back, dirty, back, '    ')
                self.goto(o.target, dirty, o.pc)
                return
            self.save(dirty)
            if o.kind == 'jalr':
                self.put('pc = recomp_call(pc, 0x%Xu);' % back)
            else:
                call = 'f_%x(0x%Xu)' % (self.p.owner[o.target], o.target) if o.target in self.p.owner else 'recomp_call(0x%Xu, 0x%Xu)' % (o.target, back)
                self.put('pc = %s%s;' % ('!taken ? 0x%Xu : ' % back if o.kind == 'bal' else '', call))
            self.put('if (pc != 0x%Xu)' % back)
            self.put('    return pc;')
            if back in self.labels:
                if self.members:
                    self.put('LOAD();')
                self.load(self.live[back])
                self.put('goto L%x;' % back)
            else:
                self.put('return pc;')

    def costs(self):
        """Cycles by block. Those of a block with a single way in are charged on the way."""
        self.cost = {b: 2 * (len(l) + (1 if self.p.at(l[-1]).flow else 0)) for b, l in self.blocks.items()}
        ways = {b: [] for b in self.blocks}
        nexts = {b: self.after(l) for b, l in self.blocks.items()}
        for b, (to, _) in nexts.items():
            for n in to:
                ways[n].append(b)
        for b in sorted(self.blocks, reverse=True):
            if b != self.entry and not self.is_entry(b) and len(ways[b]) == 1 and ways[b][0] < b:
                before = ways[b][0]
                self.cost[before] += self.cost[b] // (len(nexts[before][0]) + nexts[before][1])
                self.cost[b] = 0

    def write(self):
        self.costs()
        entries = [a for a in sorted(self.labels) if a == self.entry or self.is_entry(a)]
        self.lines = []
        for label in self.blocks:
            self.block(label)
        body = self.lines
        self.lines = []
        names = [NAMES[i] for i in range(1, 32) if self.used >> i & 1]
        out = ['u32 f_%x(u32 pc)' % self.entry, '{']
        if names:
            out.append('    u32 %s;' % ', '.join(names))
        text = '\n'.join(body)
        if self.hardware:
            for size in ('8', '16', '32', '_LEFT', '_RIGHT'):
                text = text.replace('READ%s(' % size, 'slow_read%s(' % size.lower()).replace('WRITE%s(' % size, 'slow_write%s(' % size.lower())
            body = text.split('\n')
        if 'late' in text:
            out.append('    u32 late;')
        if 'taken' in text:
            out.append('    int taken;')
        if 'READ' in text or 'WRITE' in text:
            out.append('    MEMORY;')
        out.append('')
        if self.members:
            out.insert(0, '#define SAVE() do { %s } while (0)' % ' '.join('R(%d) = %s;' % (i, r(i)) for i in range(1, 32) if self.used >> i & 1))
            out.insert(1, '#define LOAD() do { %s } while (0)' % ' '.join('%s = R(%d);' % (r(i), i) for i in range(1, 32) if self.used >> i & 1))
            out.append('    LOAD();')
        if 'goto top;' in text:
            out.append('top:')
            if self.members:
                out.append('    if (cpu.left <= 0)')
                out.append('        hw_run();')
        out.append('    switch (pc) {')
        for a in entries:
            self.lines = []
            self.load(self.live[a])
            out.append('    case 0x%Xu: %s goto L%x;' % (a, ' '.join(l.strip() for l in self.lines), a))
        out.append('    default: %sreturn recomp_jump(pc);' % ('SAVE(); ' if self.members else ''))
        out.append('    }')
        out += body
        out.append('}')
        if self.members:
            out.append('#undef SAVE')
            out.append('#undef LOAD')
        return '\n'.join(out) + '\n', entries

    def is_entry(self, a):
        if a - 8 in self.seen and self.p.at(a - 8).kind in ('call', 'bal', 'jalr'):
            return True
        return a in self.tables or self.members is not None and a in self.members

    @property
    def tables(self):
        if not hasattr(self, '_tables'):
            self._tables = set()
            for a in self.seen:
                o = self.p.at(a)
                if o.kind == 'jr' and o.rs != 31:
                    self._tables.update(self.p.jump_table(o))
        return self._tables


def main():
    disc, out = sys.argv[1:3]
    extra = set()
    if len(sys.argv) > 3 and os.path.exists(sys.argv[3]):
        with open(sys.argv[3]) as f:
            extra = {int(l.split('#')[0], 16) for l in f if l.split('#')[0].strip()}
    name, entry, start, words = read_program(disc)
    program = Program(entry, start, words, extra)
    os.makedirs(out, exist_ok=True)
    files = [[] for _ in range(FILES)]
    sizes = [0] * FILES
    table = {}
    for address in program.functions:
        text, entries = Writer(program, address).write()
        i = min(range(FILES), key=lambda n: sizes[n])
        files[i].append(text)
        sizes[i] += len(text)
        for a in entries:
            if a in program.owner and program.owner[a] == address or a not in table:
                table[a] = address
    note = '// Made from %s by tools/recomp.py. Game code: do not distribute.\n' % name
    with open(out + '/functions.h', 'w') as f:
        f.write(note + '#include "../src/psx/recomp_code.h"\n')
        for a in program.functions:
            f.write('u32 f_%x(u32 pc);\n' % a)
    for i, texts in enumerate(files):
        with open('%s/code%02d.c' % (out, i), 'w') as f:
            f.write(note + '#include "functions.h"\n\n' + '\n'.join(texts))
    with open(out + '/table.c', 'w') as f:
        f.write(note + '#include "functions.h"\n\nconst struct RecompEntry recomp_entries[] = {\n')
        for a in sorted(table):
            f.write('    { 0x%Xu, f_%x },\n' % (a, table[a]))
        f.write('};\nconst unsigned recomp_entry_count = %d;\n' % len(table))
        starts = sorted(program.owner)
        f.write('const u32 recomp_starts[] = {\n' + ''.join('    0x%Xu,\n' % a for a in starts))
        f.write('};\nconst unsigned recomp_start_count = %d;\n' % len(starts))


main()
