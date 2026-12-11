#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Compare the bus traces of the vendor read-retry code (vendor_trace) with
# those of the new code (new_trace_core, new_trace_uboot), scenario by
# scenario and step by step.
#
# Per step: identical cycles -> nothing to explain. Otherwise the vendor's
# step is transformed by the deviation rules below, each a small edit
# conditioned only on the vendor trace, the scenario facts ("# meta") and the
# state of earlier steps -- never on the new trace. If the result equals the
# new trace cycle for cycle, the difference is explained by the rules that
# fired; whatever is left is an unexplained (undocumented) difference.
#
# Verdict per scenario: PASS (identical), DOCUMENTED-DIFF (all differences
# explained by D rules, i.e. deviations SPEC.md documents), UNDOCUMENTED-DIFF
# (an unexplained residue R, or a rule of class "undocumented": none at
# present, D6-D8 were U1-U3 until SPEC.md covered them), N/A (the variant
# cannot run the scenario).
#
# Copyright (C) 2026 Vicy-DE <maier_victor@web.de>

import argparse
import copy
import difflib
import re
import sys

REGS = ['cc', 'bf', 'aa', 'ab', 'cd', 'ad', 'ae', 'af']
OTP_READ = ('C ff|W|C 36|A ff|O 40|A cc|O 4d|C 16|C 17|C 04|C 19|C 00|'
            'A 00|A 00|A 00|A 02|A 00|C 30|W|I 2|I 1024|C ff|W|C 38|W').split('|')
RESET = ['C ff', 'W']
OTP_EXIT = ['C ff', 'W', 'C 38', 'W']
OTP_ATTEMPTS = 5
# an OTP read whose entry 16h timed out, as SPEC §3.3 has it: the cycles
# before that operation, then the exit sequence
OTP_READ_NO_16 = OTP_READ[:OTP_READ.index('C 16')] + OTP_EXIT
PROBE_ROWS = [0x800, 0x900, 0xa00, 0xb00]   # page 0 of blocks 8..11
CYCLE_RE = re.compile(r'^(C [0-9a-f]{2}|A [0-9a-f]{2}|O [0-9a-f]{2}|I \d+|W)$')

RULES = {
    'D1': ('documented', 'SPEC §3.3, §4 (rules 3-5, "Why stricter than V")',
           'stricter OTP table acceptance: >= 2 intact, identical copies, '
           'not flat (V takes the first intact copy); a table V accepts but '
           'the rules refuse costs up to 5 OTP reads and read-retry stays off '
           '(no level writes at all)'),
    'D2': ('documented', 'SPEC §5.2',
           'restore = FFh + wait, then level 0 (V writes level 0 only)'),
    'D3': ('documented', 'SPEC §5.1 (last paragraphs), §5.2',
           'FFh + wait before the level write that follows a failed level '
           'write (V starts with 36h, into the open frame)'),
    'D4': ('documented', 'SPEC §5.1 ("V\'s boot0 differs: the level is sticky")',
           'levels stepped by the NAND core: every page starts at level 0, '
           '1..7 on failures, back to 0 after the page; V keeps the last level '
           'per chip and the next failing page continues from it, modulo 8 '
           '(VS:184-225)'),
    'D5': ('documented', 'SPEC §5.1 ("does not write a level again")',
           'a level the chip is known to hold is not written again'),
    'D6': ('documented', 'SPEC §3.3 deviation 1',
           'the OTP page is always read: boot0 PHY_GetDefaultParam() first '
           'reads page 0 of blocks 8..11 (1 KiB) for a saved table with spare '
           '00 4f 4f 42; if found it neither reads the OTP nor writes level 0 '
           '(VS:325-363)'),
    'D7': ('documented', 'SPEC §3.3 deviation 2, §8',
           'nothing is written without a valid table: V writes level 0 and '
           'keeps using the table even when no OTP read validated, '
           'NFC_GetDefaultParam() returns 0 after 5 failed reads '
           '(V:1279-1302) and NFC_SetDefaultParam() follows unconditionally '
           '(VS:366-367); the values are whatever the last scan left in '
           'hynix_read_retry_otp_value'),
    'D8': ('documented', 'SPEC §3.3 (bus error = failed attempt, deviation 3)',
           'a controller timeout during the OTP read ends that attempt: the '
           'new code stops at the failing operation, sends the exit (FFh, '
           '38h) and uses the next of the 5 attempts; V ignores every '
           '_wait_cmd_finish() result of the OTP read (V:955-1075) and sends '
           'the rest of the sequence into the open frame before it retries'),
    'R': ('undocumented', '-', 'unexplained residue (see the diff)'),
}


class Step:
    def __init__(self, idx, kind, arg):
        self.idx, self.kind, self.arg = idx, kind, arg
        self.meta, self.notes, self.cycles = [], [], []
        self.fault_at = None    # cycle index where the first injected fault hit


class Scenario:
    def __init__(self, sid, title):
        self.id, self.title = sid, title
        self.table = {}
        self.steps = []
        self.na = None
        self.footer = ''
        self.pre = []     # cycles before the first step (must be none)

    def violations(self):
        m = re.search(r'violations (\d+), program/erase (\d+)', self.footer)
        return (int(m.group(1)), int(m.group(2))) if m else (-1, -1)


def parse(path):
    scen, cur = {}, None
    with open(path) as f:
        for raw in f:
            line = raw.rstrip('\n')
            if line.startswith('== '):
                sid, title = line[3:].split(' | ', 1)
                cur = Scenario(sid, title)
                scen[sid] = cur
            elif cur is None or not line:
                continue
            elif line.startswith('-- '):
                cur.footer = line[3:]
                if 'HARNESS FAILURE' in line:
                    raise SystemExit('%s: %s' % (path, line))
            elif line.startswith('# step '):
                p = line.split()
                cur.steps.append(Step(int(p[2]), p[3], p[4] if len(p) > 4 else None))
            elif line.startswith('# meta table '):
                p = line.split()
                cur.table[int(p[3])] = [int(x, 16) for x in p[4:]]
            elif line.startswith('# meta '):
                cur.steps[-1].meta.append(line[7:])
            elif line.startswith('# n/a '):
                cur.na = line[6:]
            elif line.startswith('#'):
                if cur.steps:
                    cur.steps[-1].notes.append(line)
                    if (line.startswith('# note fault:')
                            and cur.steps[-1].fault_at is None):
                        cur.steps[-1].fault_at = len(cur.steps[-1].cycles)
            elif CYCLE_RE.match(line):
                (cur.steps[-1].cycles if cur.steps else cur.pre).append(line)
            else:
                raise SystemExit('%s: unparsable line %r' % (path, line))
    return scen


# --- tokens ------------------------------------------------------------------

class Tok:
    def __init__(self, kind, cycles, label):
        self.kind, self.cycles, self.label = kind, list(cycles), label

    def __eq__(self, other):
        return self.kind == other.kind and self.cycles == other.cycles

    def __repr__(self):
        return self.label


def level_cycles(values):
    out = []
    for r, v in zip(REGS, values):
        out += ['C 36', 'A ' + r, 'O %02x' % v, 'C 16']
    return out


def page_cycles(row, n):
    return ['C 00', 'A 00', 'A 00', 'A %02x' % (row & 0xff),
            'A %02x' % ((row >> 8) & 0xff), 'A %02x' % ((row >> 16) & 0xff),
            'C 30', 'W', 'I %d' % n]


def level_name(values, table):
    for lvl in range(8):
        if table.get(lvl) == values:
            return 'LEVEL %d' % lvl
    return 'LEVEL ?[%s]' % ' '.join('%02x' % v for v in values)


def tok_level(values, table):
    return Tok('LEVEL', level_cycles(values), level_name(values, table))


def tok_otp():
    return Tok('OTP_READ', OTP_READ, 'OTP_READ')


def tok_reset():
    return Tok('RESET', RESET, 'RESET')


def tok_page(row, n):
    return Tok('PAGE', page_cycles(row, n), 'PAGE_READ 0x%05x/%d' % (row, n))


def tokenize(cyc, table):
    toks, i = [], 0
    while i < len(cyc):
        if cyc[i:i + len(OTP_READ)] == OTP_READ:
            toks.append(tok_otp())
            i += len(OTP_READ)
            continue
        vals = []
        for k, r in enumerate(REGS):
            j = i + 4 * k
            if (cyc[j:j + 1] == ['C 36'] and cyc[j + 1:j + 2] == ['A ' + r]
                    and j + 2 < len(cyc) and cyc[j + 2].startswith('O ')
                    and cyc[j + 3:j + 4] == ['C 16']):
                vals.append(int(cyc[j + 2][2:], 16))
            else:
                break
        if len(vals) == 8:
            toks.append(tok_level(vals, table))
            i += 32
            continue
        c = cyc[i:i + 4]
        if (len(c) >= 3 and c[0] == 'C 36' and c[1].startswith('A ')
                and c[2].startswith('O ')):
            if c[3:4] == ['C 16']:
                toks.append(Tok('FRAME', c, 'FRAME %s=%s' % (c[1][2:], c[2][2:])))
                i += 4
            else:
                toks.append(Tok('OPEN', c[:3], 'OPEN-FRAME %s=%s' % (c[1][2:], c[2][2:])))
                i += 3
            continue
        if cyc[i:i + 2] == RESET:
            toks.append(tok_reset())
            i += 2
            continue
        c = cyc[i:i + 9]
        if (len(c) == 9 and c[0] == 'C 00' and all(x.startswith('A ') for x in c[1:6])
                and c[6:8] == ['C 30', 'W'] and c[8].startswith('I ')):
            row = int(c[3][2:], 16) | int(c[4][2:], 16) << 8 | int(c[5][2:], 16) << 16
            toks.append(Tok('PAGE', c, 'PAGE_READ 0x%05x/%s' % (row, c[8][2:])))
            i += 9
            continue
        toks.append(Tok('RAW', [cyc[i]], cyc[i]))
        i += 1
    return toks


def flat(toks):
    out = []
    for t in toks:
        out += t.cycles
    return out


# --- documented behaviour of each side, used by the rules ----------------------

def first_level(mask, start=0):
    return next((lvl for lvl in range(start, 8) if mask >> lvl & 1), None)


def core_stepping(row, mask, table):
    """SPEC §5.1: the NAND core's loop for one page, starting at level 0."""
    toks = [tok_page(row, 8192)]
    good = mask & 1
    lvl = 0
    while not good and lvl < 7:
        lvl += 1
        toks += [tok_level(table[lvl], table), tok_page(row, 8192)]
        good = mask >> lvl & 1
    if lvl:
        toks.append(tok_level(table[0], table))
    return toks


def sticky_stepping(row, mask, table, rc, chip_level):
    """VS:184-225 for one page: returns tokens, new RetryCount, chip level."""
    toks = []
    for k in range(8):
        if rc == 8:
            rc = 0
        if k > 0:
            toks.append(tok_level(table[rc], table))
            chip_level = rc
        toks.append(tok_page(row, 8192))
        ok = chip_level is not None and mask >> chip_level & 1
        if ok or k == 7:
            break
        rc += 1
    return toks, rc, chip_level


def parse_attempts(meta):
    att = []
    for m in meta:
        p = re.match(r'otp-attempt (\d+) vendor=(\w+):(\d+)(\S*) spec=(\w+):(\d+)(\S*)', m)
        if p:
            att.append((p.group(2) == 'accept', p.group(5) == 'accept'))
    return att


class Track:
    """What earlier steps established, as both sides see it."""
    def __init__(self):
        self.enabled = None     # new code: read-retry installed
        self.off_rule = None    # D1, D7 or D8: why it is not
        self.n_level = 0        # new code's tracked level, None = unknown
        self.v_rc = 0           # vendor RetryCount
        self.v_level = 0        # level the vendor last wrote (None = no level)


def vendor_level(vt):
    """level the chip holds after V's init: the last one written, None if
    that is no row of the table, 0 (power-on) if none was written"""
    lv = [x for x in vt if x.kind == 'LEVEL']
    if not lv:
        return 0
    return next((lvl for lvl in range(8) if lv[-1].label == 'LEVEL %d' % lvl), None)


def predict(sc, st, vt, tr):
    """Vendor tokens of one step -> predicted new tokens, rules fired."""
    table, fired = sc.table, []
    kind = st.kind

    if kind == 'init' and any(m.startswith('fault c16') for m in st.meta):
        # SPEC §3.3: a timed-out entry 16h ends that attempt (the cycles
        # before it, then the exit); the remaining attempts follow, and
        # level 0 only after a valid table
        fired.append('D8')
        every = 'fault c16 every' in st.meta
        failed = OTP_ATTEMPTS if every else 1
        att = parse_attempts(st.meta)[:OTP_ATTEMPTS - failed]
        s_ok = any(a[1] for a in att)
        n_s = next((i + 1 for i, a in enumerate(att) if a[1]), len(att))
        cyc = OTP_READ_NO_16 * failed + OTP_READ * n_s
        if s_ok:
            cyc += level_cycles(table[0])
        else:
            fired.append('D7')      # V writes a level all the same
        tr.enabled, tr.off_rule = s_ok, None if s_ok else 'D8'
        tr.n_level = 0 if s_ok else None
        tr.v_level = vendor_level(vt)
        return tokenize(cyc, table), fired

    if kind == 'init':
        att = parse_attempts(st.meta)
        n_v = next((i + 1 for i, a in enumerate(att) if a[0]), len(att))
        n_s = next((i + 1 for i, a in enumerate(att) if a[1]), len(att))
        v_ok, s_ok = any(a[0] for a in att), any(a[1] for a in att)
        t = list(vt)
        probes = 0
        while (probes < len(t) and t[probes].kind == 'PAGE'
               and t[probes] == tok_page(PROBE_ROWS[min(probes, 3)], 1024)):
            probes += 1
        if probes:
            fired.append('D6')
            t = t[probes:]
            if not any(x.kind == 'OTP_READ' for x in t) and not t:
                # saved table used: V skipped the OTP; the new code reads it
                t = [tok_otp()] * n_s + ([tok_level(table[0], table)] if s_ok else [])
                v_ok, n_v = s_ok, n_s
        # V: n_v reads, then a level write in any case (VS:366-367);
        # new: n_s reads, a level write only after a valid table
        shape_v = [x.kind for x in t]
        if shape_v == ['OTP_READ'] * n_v + ['LEVEL'] and (n_v != n_s or not s_ok):
            fired.append('D1' if v_ok else 'D7')
            t = [tok_otp()] * n_s + (t[-1:] if s_ok else [])
        tr.enabled = s_ok
        tr.off_rule = None if s_ok else ('D1' if v_ok else 'D7')
        tr.n_level = 0 if s_ok else None
        tr.v_level = vendor_level(vt)
        return t, fired

    if not tr.enabled:
        # read-retry is off in the new code: no level writes, no retries
        if kind == 'read':
            row, mask = [int(x, 0) for x in st.meta[0].split()[1:4:2]]
            t = [tok_page(row, 8192)]
        else:
            t = []
        if t != vt:
            fired.append(tr.off_rule)
        return t, fired

    if kind == 'set':
        level = int(st.arg)
        failed = any(m.startswith('fault') for m in st.meta)
        t = list(vt)
        if tr.n_level == level:
            fired.append('D5')
            t = []
        elif tr.n_level is None:
            fired.append('D3')
            t = [tok_reset()] + t
        tr.n_level = None if failed else level
        if not failed:
            tr.v_level = level
        return t, fired

    if kind == 'read':
        row, mask = [int(x, 0) for x in st.meta[0].split()[1:4:2]]
        v_model, rc, chip = sticky_stepping(row, mask, table, tr.v_rc, tr.v_level)
        n_model = core_stepping(row, mask, table)
        t = list(vt)
        if vt == v_model and v_model != n_model and tr.n_level == 0:
            fired.append('D4')
            t = n_model
        tr.v_rc, tr.v_level, tr.n_level = rc, chip, 0
        return t, fired

    if kind == 'exit':
        fired.append('D2')
        tr.n_level = 0
        tr.v_level = 0
        return [tok_reset()] + list(vt), fired

    return list(vt), fired


# --- comparison ---------------------------------------------------------------

def tok_lines(toks):
    return [repr(t) for t in toks]


def diff_lines(a, b, an, bn):
    return list(difflib.unified_diff(a, b, an, bn, n=2, lineterm=''))


def compare(v, n):
    """-> verdict, fired rules (ordered), detail lines, absent rules

    "absent": a step identical to the vendor's although SPEC predicts a
    documented deviation there (the new code does what V does, not what
    SPEC says). Still PASS against the vendor, but marked "!Dn".
    """
    if n.na:
        return 'N/A', [], ['  n/a: ' + n.na], []
    if v.pre or n.pre:
        return 'UNDOCUMENTED-DIFF', ['R'], ['  cycles before the first step'], []
    if [(s.idx, s.kind, s.arg) for s in v.steps] != [(s.idx, s.kind, s.arg) for s in n.steps]:
        return 'UNDOCUMENTED-DIFF', ['R'], ['  step lists differ'], []
    tr, fired_all, detail, absent, residue = Track(), [], [], [], False
    for sv, sn in zip(v.steps, n.steps):
        vt, nt = tokenize(sv.cycles, v.table), tokenize(sn.cycles, n.table)
        pred, fired = predict(v, sv, vt, tr)
        same = sv.cycles == sn.cycles
        explained = flat(pred) == sn.cycles
        head = '  step %d %s%s: ' % (sv.idx, sv.kind, ' ' + sv.arg if sv.arg else '')
        if same:
            if not explained:
                absent += [r for r in fired if r not in absent]
                detail.append(head + 'identical to the vendor, but SPEC predicts %s here '
                              '(documented deviation absent)' % ', '.join(fired))
            continue
        if explained:
            detail.append(head + 'differs, explained by %s' % ', '.join(fired))
        else:
            residue = True
            fired = fired + ['R']
            detail.append(head + 'differs, NOT explained%s'
                          % (' (rules tried: %s)' % ', '.join(fired[:-1]) if fired[:-1] else ''))
            detail += ['      ' + x for x in diff_lines(
                flat(pred), sn.cycles, 'predicted', 'new')][2:]
        detail.append('    vendor: %s' % ' | '.join(tok_lines(vt)))
        detail.append('    new:    %s' % ' | '.join(tok_lines(nt)))
        detail += ['      ' + x for x in diff_lines(
            sv.cycles, sn.cycles, 'vendor', 'new')][2:]
        for r in fired:
            if r not in fired_all:
                fired_all.append(r)
    if not fired_all and not residue:
        return 'PASS', [], detail, absent
    if residue or any(RULES[r][0] == 'undocumented' for r in fired_all):
        return 'UNDOCUMENTED-DIFF', fired_all, detail, absent
    return 'DOCUMENTED-DIFF', fired_all, detail, absent


def level_values(sc):
    """register values of every complete level write, by step"""
    out = []
    for st in sc.steps:
        for t in tokenize(st.cycles, sc.table):
            if t.kind == 'LEVEL':
                out.append((st, [int(c[2:], 16) for c in t.cycles[2::4]]))
    return out


def values_check(v, n):
    """E scenarios: init writes level 0, then set 1..7, 0. Compare 8x8 numbers."""
    if n.na or not v.id.startswith('E'):
        return None
    got = {}
    for name, sc in (('vendor', v), ('new', n)):
        m = {}
        for st, vals in level_values(sc):
            lvl = 0 if st.kind == 'init' else int(st.arg)
            m[lvl] = vals
        got[name] = m
    total = equal = 0
    bad = []
    for lvl in range(8):
        for r in range(8):
            o = v.table[lvl][r]
            a = got['vendor'].get(lvl, [None] * 8)[r]
            b = got['new'].get(lvl, [None] * 8)[r]
            total += 1
            if a == b == o:
                equal += 1
            else:
                bad.append('L%d %s: otp %02x vendor %s new %s' % (
                    lvl, REGS[r], o, '--' if a is None else '%02x' % a,
                    '--' if b is None else '%02x' % b))
    return total, equal, bad


def run(vendor, news, report, strict, quiet=False):
    vs = parse(vendor)
    ns = {name: parse(path) for name, path in news}
    out, table_rows, any_undoc = [], [], False
    names = [name for name, _ in news]
    for sid, v in vs.items():
        row = [sid, v.title]
        sect = ['== %s | %s' % (sid, v.title)]
        vv, vp = v.violations()
        sect.append('  vendor: %d cycles; chip-model protocol violations %d, '
                    'program/erase %d%s' % (sum(len(s.cycles) for s in v.steps), vv, vp,
                                            '' if not vv else ' (' + v.footer.split('first: ', 1)[-1] + ')'))
        for name in names:
            n = ns[name].get(sid)
            if n is None:
                raise SystemExit('%s: scenario %s missing' % (name, sid))
            verdict, fired, detail, absent = compare(v, n)
            nv, npe = n.violations()
            if not n.na and (nv or npe):
                verdict = 'UNDOCUMENTED-DIFF'
                fired = fired + ['R']
                detail.append('  new code: chip-model violations %d, program/erase %d: %s'
                              % (nv, npe, n.footer))
            if verdict == 'UNDOCUMENTED-DIFF':
                any_undoc = True
            marks = fired + ['!' + r for r in absent]
            row.append(verdict + (' (%s)' % ','.join(marks) if marks else ''))
            sect.append('  [%s] %s%s' % (name, verdict,
                                         ' -- rules: ' + ', '.join(marks) if marks else ''))
            sect += ['  ' + d for d in detail]
            vc = values_check(v, n)
            if vc:
                total, equal, bad = vc
                sect.append('    register values: %d/%d equal (vendor = new = OTP)'
                            % (equal, total))
                sect += ['      ' + b for b in bad]
                if not bad:
                    sect.append('      level  ' + '  '.join(REGS))
                    sect += ['      L%d     %s' % (lvl, '  '.join('%02x' % x for x in v.table[lvl]))
                             for lvl in range(8)]
                row[-1] += ' %d/%d' % (equal, total)
        out += sect + ['']
        table_rows.append(row)

    widths = [max(len(r[i]) for r in table_rows + [['id', 'scenario'] + names])
              for i in range(2 + len(names))]
    hdr = ['id', 'scenario'] + names
    lines = ['  '.join(h.ljust(w) for h, w in zip(hdr, widths)),
             '  '.join('-' * w for w in widths)]
    lines += ['  '.join(c.ljust(w) for c, w in zip(r, widths)) for r in table_rows]
    legend = ['', 'rules:']
    for k, (cls, ref, text) in RULES.items():
        legend.append('  %s %-12s %s -- %s' % (k, cls, ref, text))
    if report:
        with open(report, 'w') as f:
            f.write('\n'.join(lines + legend) + '\n\n' + '\n'.join(out) + '\n')
    if not quiet:
        print('\n'.join(lines + legend))
        print('\nfull report: %s' % report)
    if strict and any_undoc:
        return 1
    return 0


# --- self-test: the comparator must notice changes in the new trace ------------

def selftest(vendor, news):
    vs = parse(vendor)
    core = dict(news)['core']
    base = parse(core)

    def outcome(sid, n):
        verdict, _, _, absent = compare(vs[sid], n)
        return verdict + ''.join(' !' + r for r in absent)

    def mutate(sid, step_kind, fn):
        n = copy.deepcopy(base[sid])
        st = next(s for s in n.steps if s.kind == step_kind)
        st.cycles = fn(list(st.cycles))
        return outcome(sid, n)

    def drop_first_reset(c):
        i = c.index('C ff')
        return c[:i] + c[i + 2:]

    def change_dout(c):
        i = [k for k, x in enumerate(c) if x.startswith('O ')][3]
        c[i] = 'O %02x' % (int(c[i][2:], 16) ^ 1)
        return c

    def swap_frames(c):
        return c[4:8] + c[0:4] + c[8:]

    def drop_last_level(c):
        return c[:-32]

    def extra_apply(c):
        return c[:6] + ['C 16'] + c[6:]

    def two_addr_cycles(c):
        i = c.index('A cc')
        return c[:i + 1] + ['A 00'] + c[i + 1:]

    def exec_op_trap(c):
        # SPEC §9.1: [ADDR CC, DOUT 4D, CMD 16] as one sunxi operation
        i = c.index('A cc')
        assert c[i + 1:i + 3] == ['O 4d', 'C 16']
        return c[:i] + ['C 16', 'A cc', 'O 4d'] + c[i + 3:]

    def single_frame(c):
        # the RFC's framing: one 36h ... 16h frame for all eight registers
        i = c.index('C 36')
        regs, vals = c[i + 1:i + 32:4], c[i + 2:i + 32:4]
        merged = ['C 36'] + [x for p in zip(regs, vals) for x in p] + ['C 16']
        return c[:i] + merged + c[i + 32:]

    def no_second_attempt(c):
        # the behaviour before SPEC §3.3 made a bus error a failed attempt
        return c[:len(OTP_READ_NO_16)]

    # removing a documented deviation makes the step equal to the vendor's:
    # PASS against V, marked with the deviation SPEC predicts there
    U = 'UNDOCUMENTED-DIFF'
    cases = [
        ('D1', 'exit', 'restore without FFh', drop_first_reset, 'PASS !D2'),
        ('C3', 'read', 'no return to level 0', drop_last_level, 'PASS !D4'),
        ('B3', 'set#2', 'no FFh after the failed write', drop_first_reset, 'PASS !D3'),
        ('B1', 'set', 'one level value changed', change_dout, U),
        ('A1', 'init', 'two register frames swapped', swap_frames, U),
        ('B1', 'set', 'extra 16h inside a level write', extra_apply, U),
        ('E2', 'set', 'register address sent as 2 cycles', two_addr_cycles, U),
        ('A1', 'init', '16h before CC/4D (exec_op trap)', exec_op_trap, U),
        ('B1', 'set', 'one frame for all 8 registers', single_frame, U),
        ('A12', 'init', 'no retry after a timed-out 16h', no_second_attempt, U),
    ]
    fails = 0
    for sid, kind, what, fn, want in cases:
        if kind == 'set#2':
            n = copy.deepcopy(base[sid])
            st = [s for s in n.steps if s.kind == 'set'][1]
            st.cycles = fn(list(st.cycles))
            got = outcome(sid, n)
        else:
            got = mutate(sid, kind, fn)
        ok = got == want
        fails += not ok
        print('selftest %-4s %-36s -> %-18s %s' % (sid, what, got,
                                                   'ok' if ok else 'MISSED (want %s)' % want))
    print('selftest: %d of %d mutations detected' % (len(cases) - fails, len(cases)))
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', required=True)
    ap.add_argument('--new', action='append', required=True, help='name=trace')
    ap.add_argument('--report')
    ap.add_argument('--strict', default='0')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    news = [tuple(x.split('=', 1)) for x in a.new]
    if a.selftest:
        return selftest(a.vendor, news)
    return run(a.vendor, news, a.report, a.strict == '1')


if __name__ == '__main__':
    sys.exit(main())
