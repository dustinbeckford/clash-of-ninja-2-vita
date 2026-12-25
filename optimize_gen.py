"""Keeps guest registers in C locals inside each recompiled function.

The recompiler's output reads and writes every guest register through the CPU struct, and
since a guest store might alias that struct, the compiler has to do each access for real.
This pass rewrites each function to work on locals: loaded where they are needed, written
back where something else can see them (a call, an interrupt poll, a return). The result is
meant to be exact: guest RAM matches the plain translation's at every frame.

    python optimize_gen.py <game> <gen dir> <output dir> [<order file>]
"""
import pathlib
import re
import shutil
import sys

from games import GAMES, fn as at_name

REG = re.compile(r'c->(?:r\[(\d+)\]|f\[(\d+)\]|ps1\[(\d+)\]|cr\[(\d+)\]|(ctr)\b)')
FUNC = re.compile(r'^void (fn_[0-9A-F]{8})\(CPU\* c\) \{$')
CALL = re.compile(r'\b(fn_[0-9A-F]{8})\(c\);|\bcall_indirect\(c, ((?:[^();]|\([^();]*\))*)\);')
TAIL = re.compile(r'(\bfn_[0-9A-F]{8}\(c\);|\bcall_indirect\(c, (?:[^();]|\([^();]*\))*\);)\s*RET\(\);')
ALL = frozenset([f'r{i}' for i in range(32)] + [f'f{i}' for i in range(32)] + [f'p{i}' for i in range(32)] +
                [f'k{i}' for i in range(8)] + ['ctr'])
ORDER = {n: i for i, n in enumerate(sorted(ALL))}


def reg_of(m):
    for g, p in zip(m.groups()[:4], 'rfpk'):
        if g is not None:
            return p + g
    return 'ctr'


def mem(n):
    if n == 'ctr':
        return 'c->ctr'
    return {'r': 'c->r[%s]', 'f': 'c->f[%s]', 'p': 'c->ps1[%s]', 'k': 'c->cr[%s]'}[n[0]] % n[1:]


def loc(n):
    return n + '_'


def ctype(n):
    return 'uint32_t' if n == 'ctr' else {'r': 'uint32_t', 'f': 'FPR', 'p': 'double', 'k': 'uint8_t'}[n[0]]


def spill(regs):
    return ''.join(f'{mem(n)} = {loc(n)}; ' for n in sorted(regs, key=ORDER.get))


def fill(regs):
    return ''.join(f'{loc(n)} = {mem(n)}; ' for n in sorted(regs, key=ORDER.get))


def args_at(s, i):
    """The arguments of the call whose '(' is at i, and the index after its ')'."""
    depth, start, out = 0, i + 1, []
    for j in range(i, len(s)):
        ch = s[j]
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
            if depth == 0:
                out.append(s[start:j].strip())
                return out, j + 1
        elif ch == ',' and depth == 1:
            out.append(s[start:j].strip())
            start = j + 1
    raise ValueError(s)


def replace_call(s, name, fn):
    pos = 0
    while True:
        m = re.compile(r'\b' + name + r'\(').search(s, pos)
        if not m:
            return s
        a, e = args_at(s, m.end() - 1)
        new = fn(a)
        s = s[:m.start()] + new + s[e:]
        pos = m.start() if name in ('CRB',) else m.start() + len(new)


def crb(a):
    n = int(a[0])
    return f'((c->cr[{n >> 2}] >> {3 - (n & 3)}) & 1)'


def set_crb(a):
    n, v = int(a[0]), ', '.join(a[1:])
    s = 3 - (n & 3)
    return f'c->cr[{n >> 2}] = (uint8_t)((c->cr[{n >> 2}] & {~(1 << s) & 0xF}) | ((!!({v})) << {s}))'


def psq(kind):
    def fn(a):
        _, ea, r, w, q = a
        w = int(w)
        # GQR0 is the SDK's plain-float format: its start-up code clears it and nothing in
        # the game sets it to anything else (psq_load_quantised says so if one ever does).
        if int(q) == 0:
            if kind == 'load':
                return (f'{{ const uint32_t ea_ = {ea}; c->f[{r}].d = LDF32(ea_); ' +
                        (f'c->ps1[{r}] = 1.0;' if w else f'c->ps1[{r}] = LDF32(ea_ + 4);') + ' }')
            return f'{{ const uint32_t ea_ = {ea}; STF32(ea_, c->f[{r}].d);' + ('' if w else f' STF32(ea_ + 4, c->ps1[{r}]);') + ' }'
        if kind == 'load':
            fast = f'c->f[{r}].d = LDF32(ea_); ' + (f'c->ps1[{r}] = 1.0;' if w else f'c->ps1[{r}] = LDF32(ea_ + 4);')
            return (f'{{ const uint32_t ea_ = {ea}; if (LIKELY(((c->gqr[{q}] >> 16) & 7) < 4)) {{ {fast} }} '
                    f'else {{ psq_load_quantised(@C, ea_, {r}, {w}, {q}); @FILL<{r}> }} }}')
        fast = f'STF32(ea_, c->f[{r}].d);' + ('' if w else f' STF32(ea_ + 4, c->ps1[{r}]);')
        return (f'{{ const uint32_t ea_ = {ea}; if (LIKELY((c->gqr[{q}] & 7) < 4)) {{ {fast} }} '
                f'else {{ @SPILL{w}<{r}> psq_store_quantised(@C, ea_, {r}, {w}, {q}); }} }}')   # one single: the second half is not stored, and may not even be loaded
    return fn


ACCESS = re.compile(r'\b(LD|ST)(8|16|S16|32|F32|64)\(')
STACK = ('r1_', 'r2_', 'r13_')
BASED = re.compile(r'^\(?(r\d+_)(?: \+ \(uint32_t\)(-?\d+)\))?$')


def based(s, stepped=frozenset()):
    """Accesses at a register plus a constant, as accesses at a base and an offset: the test
    for a hardware register and the mask are then the base's alone, and the compiler makes
    them once for a run of accesses to one object. The stack and the two small-data areas are
    memory without a test.

    The mask only works when the base lies in the same region as the address. A loop that steps
    its pointer in the load itself starts below the first element, and the first element can be
    the disc ID at 0x80000000: memcmp of a save's owner with it read past the end of memory, and
    no game could save. So a stepping access is made at the new address, and a register the
    function steps like that (`stepped`) is no base for a positive offset."""
    at = {}
    if len(re.findall(r'uint32_t ea = ', s)) == 1:
        m = re.search(r'uint32_t ea = ([^;]*);', s)
        b = BASED.match(m[1])
        if b:
            step = re.search(r'\b' + b[1] + r' = ea;', s) and b[1] not in STACK
            at['ea'] = ('ea', 0, m.end()) if step else (b[1], int(b[2] or 0), m.end())
    if len(re.findall(r'uint32_t ea_ = ', s)) == 1:
        m = re.search(r'uint32_t ea_ = ([^;]*);', s)
        b = BASED.match(m[1])
        if m[1] in at:
            at['ea_'] = at[m[1]]
        elif b:
            at['ea_'] = (b[1], int(b[2] or 0), m.end())
    pos = 0
    while True:
        m = ACCESS.search(s, pos)
        if not m:
            return s
        a, e = args_at(s, m.end() - 1)
        pos = m.end()
        b = BASED.match(a[0])
        if b:
            reg, off = b[1], int(b[2] or 0)
        else:
            x = re.match(r'^(ea_?)(?: \+ (\d+))?$', a[0])
            if not x or x[1] not in at:
                continue
            reg, off, since = at[x[1]]
            if re.search(r'\b' + reg + r' [-+*|&^]?=(?!=)', s[since:m.start()]):
                continue
            off += int(x[2] or 0)
        if reg in stepped and off > 0:
            continue
        kind = m[1] + ('R' if reg in STACK else 'O') + m[2]
        new = f'{kind}({reg}, {off}' + ''.join(', ' + v for v in a[1:]) + ')'
        s = s[:m.start()] + new + s[e:]
        pos = m.start() + len(kind) + 1


G = GAMES[sys.argv[1]]
FIGHT_LOOPS = {at_name(a) for a in G.get('loops', ())}
READINGS = at_name(G['readings']) if 'readings' in G else 'fn_none'
REVERB = {at_name(G[k]): 'native_' + k for k in ('reverb', 'cross', 'echo', 'axfx', 'thp', 'shadow', 'outline') if k in G}   # gcn-recomp/runtime/reverb_native.cpp, wii/axfx_native.cpp, wii/thp_native.cpp, quality.cpp; built on every machine
SWITCH = {'native_axfx': 'g_axfx_native', 'native_thp': 'g_thp_native', 'native_shadow': 'g_less_shadow', 'native_outline': 'g_less_outline'}   # else g_reverb_native
NATIVE = {at_name(G[k]): f'native_mtx_{k}(c); return;' for k in ('concat', 'inv_xpose') if k in G}
# A game that leaves functions by the back door (longjmp-like): the test after each call (recomp/escapes.txt). The struct is current there.
ESCAPE = re.compile(r'if \(c->lr != (0x[0-9A-F]+u) && c->ctr != \1\) RET\(\);')


class Line:
    __slots__ = ('raw', 'text', 'label', 'use', 'defs', 'cond', 'barrier', 'opaque', 'calls', 'succ', 'falls', 'din', 'lout')


def analyse(raw):
    L = Line()
    L.raw = raw
    L.label = None
    m = re.match(r'^(L_[0-9A-F]{8}):\s*(.*)$', raw)
    body = raw
    if m:
        L.label, body = m[1], m[2]
    s = re.sub(r'/\*.*?\*/', '', body).strip()
    s = ESCAPE.sub(r'@ESC<\1>', s)
    s = replace_call(s, 'WATCH_LOAD', lambda a: '')
    s = replace_call(s, 'WATCH_STORE', lambda a: '')
    s = re.sub(r'\bENTER\([^)]*\);', '', s)
    s = re.sub(r'^(\s*;)+\s*', '', s).strip()
    s = re.sub(r';(\s*;)+', ';', s)
    # The product of two singles is exact in a double, so for single-precision operands
    # this rounds once, as the fused instruction does.
    if 'fma(' in s and '(float)' in s:
        s = re.sub(r'\bfma\(', 'MADD(', s)
    # The class of a result, which the FPSCR reports: this game only ever saves and restores it.
    s = re.sub(r' ?c->fprf_v = v0?; c->fprf_pending = [12];', '', s)
    s = replace_call(s, 'SET_CRB', set_crb)
    s = replace_call(s, 'CRB', crb)
    s = replace_call(s, 'SET_CR0', lambda a: f'c->cr[0] = CMPS((int32_t)({", ".join(a)}), 0)')
    s = replace_call(s, 'psq_load', psq('load'))
    s = replace_call(s, 'psq_store', psq('store'))
    L.text = s
    L.calls = [x[0] or '*' for x in CALL.findall(s)]
    rest = CALL.sub('', s)
    L.opaque = bool(re.search(r'\(c\b(?!->)|, c\b(?!->)|\bG?SET_CR\(|\bGET_CR\(|&c->|c->(r|f|ps1|cr)\[(?!\d+\])', rest))
    # A return or a poll is fine: the whole line works on the struct, which is current by then.
    if L.opaque and (L.calls or 'goto' in s or '@' in s.replace('@ESC', '')):
        raise ValueError('cannot place: ' + raw)
    polls = 'IRQ_CHECK()' in s or 'IDLE_CHECK()' in s
    L.barrier = bool(L.calls) or polls or 'RET();' in s
    L.cond = bool(re.search(r'\bif \((?!LIKELY\()|\bswitch \(|\bfor \(|\bwhile \(', s))
    L.succ = re.findall(r'\bgoto (L_[0-9A-F]{8});', s)
    end = s.rstrip('} ')
    L.falls = L.cond or not (end.endswith('RET();') or re.search(r'goto L_[0-9A-F]{8};$', end))
    L.use, L.defs = set(), set()
    if L.opaque:
        return L
    seen = {}
    for m in REG.finditer(s):
        n = reg_of(m)
        after = s[m.end():]
        d = re.match(r'(?:\.[du])?\s*(=(?!=)|\+\+|--|[-+*|&^]=|<<=|>>=)', after)
        if d:
            L.defs.add(n)
            first = n not in seen
            seen[n] = 1
            if d[1] != '=':
                L.use.add(n)
            elif first:
                rhs = after[d.end():].split(';', 1)[0]
                if any(reg_of(x) == n for x in REG.finditer(rhs)):
                    L.use.add(n)
        elif n not in seen:
            seen[n] = 1
            L.use.add(n)
    return L


def optimise(name, body, mods):
    lines = [analyse(x) for x in body]
    at = {L.label: i for i, L in enumerate(lines) if L.label}
    n = len(lines)
    succ = [[at[t] for t in L.succ] + ([i + 1] if L.falls and i + 1 < n else []) for i, L in enumerate(lines)]
    pred = [[] for _ in lines]
    for i, ss in enumerate(succ):
        for t in ss:
            pred[t].append(i)

    # Which locals may be newer than the struct, going forward.
    for L in lines:
        L.din = set()

    def dirty_out(L):
        if L.opaque:
            return set()
        if L.calls and not L.cond:
            return set()
        return L.din | L.defs
    work = list(range(n))
    while work:
        i = work.pop()
        o = dirty_out(lines[i])
        for t in succ[i]:
            if not o <= lines[t].din:
                lines[t].din |= o
                work.append(t)

    def clobbered(L):
        if L.opaque:
            return ALL
        s = set()
        for f in L.calls:
            s |= mods.get(f, ALL)
        return s

    # Which locals are needed later, going backward. Writing one back is a use of it, so a
    # register that is newer on one path only is loaded on the others.
    for L in lines:
        L.lout = set()

    def live_in(L):
        if L.opaque:
            return set(L.din)
        use = set(L.use)
        if L.barrier:
            use |= L.din | (L.defs if L.cond or L.calls or 'CHECK()' in L.text else set())
        kill = set()
        if not L.cond:
            kill = L.defs | (clobbered(L) if L.calls else set())
        return use | (L.lout - kill)
    work = list(range(n))
    while work:
        i = work.pop()
        v = live_in(lines[i])
        for p in pred[i]:
            if not v <= lines[p].lout:
                lines[p].lout |= v
                work.append(p)

    stepped = {f'r{x}_' for L in lines for x in re.findall(r'c->r\[(\d+)\] = ea;', L.text)} - set(STACK)
    used = set()
    out = []
    for L in lines:
        pre = f'{L.label}:\n' if L.label else ''
        s = L.text
        if L.opaque:
            refill = L.lout
            out.append(f'{pre}\t{{ {spill(L.din)}{s} {fill(refill)}}}')
            used |= L.din | refill
            continue
        dirty = L.din | L.defs
        refill = clobbered(L) & (L.lout | (L.use if L.cond else set())) if L.calls else set()
        used |= L.use | L.defs | refill
        if L.barrier:
            used |= dirty
        s = REG.sub(lambda m: loc(reg_of(m)), s)
        s = based(s, stepped)
        s = TAIL.sub(lambda m: f'{{ {spill(dirty)}{m[1].replace("(c", "(@C")} @RETURN }}', s)
        s = CALL.sub(lambda m: f'{{ {spill(dirty)}{m[0].replace("(c", "(@C")} {fill(refill)}}}', s)
        s = s.replace('IRQ_CHECK();', f'if (UNLIKELY(++g_vclock.count >= g_vclock.limit)) {{ {spill(dirty)}irq_poll(@C); }}')
        s = s.replace('IDLE_CHECK();', f'{{ {spill(dirty)}idle_hint(@C); }}')
        s = s.replace('RET();', f'{{ {spill(dirty)}@RETURN }}')
        s = re.sub(r'@FILL<(\d+)>', lambda m: fill({'f' + m[1], 'p' + m[1]}), s)
        s = re.sub(r'@SPILL([01])<(\d+)>', lambda m: spill({'f' + m[2]} if m[1] == '1' else {'f' + m[2], 'p' + m[2]}), s)
        s = re.sub(r'@ESC<(\w+)>', r'if (UNLIKELY(c->lr != \1 && c->ctr != \1)) return;', s)
        s = s.replace('@RETURN', 'return;').replace('@C', 'c')
        out.append(f'{pre}\t{s}' if s else f'{pre}\t;')
    entry = live_in(lines[0]) if lines else set()
    decl = []
    for r in sorted(used, key=ORDER.get):
        decl.append(f'\t{ctype(r)} {loc(r)}' + (f' = {mem(r)};' if r in entry else ';'))
    return decl + out


IDLE = re.compile(r'^\t(?:/\*.*?\*/ )?(?:;|hle_dcbi\(c, c->r\[\d+\]\);)$')
STEP = re.compile(r'^\t(?:/\*.*?\*/ )?c->r\[(\d+)\] = c->r\[\1\] \+ (\(uint32_t\)-?\d+);$')
TURN = re.compile(r'^\t(?:/\*.*?\*/ )?c->ctr--; if \(\(c->ctr != 0\)\) \{ IRQ_CHECK\(\); goto (L_\w+); \}$')


def fold_loops(body):
    """Loops over the lines of the data cache (DCInvalidateRange, DCFlushRange and their kind): there is no such cache here,
    and all a turn does is step an address. All turns but the last become one step, unless a poll is due before the last:
    then the loop runs as it is, so an interrupt comes at the same moment as in the plain translation."""
    out, i = [], 0
    while i < len(body):
        out.append(body[i])
        i += 1
        if not re.match(r'^L_\w+:$', out[-1]):
            continue
        j = i
        while j < len(body) and j < i + 4 and (IDLE.match(body[j]) or STEP.match(body[j])):
            j += 1
        t = TURN.match(body[j]) if j < len(body) else None
        steps = [STEP.match(x) for x in body[i:j] if STEP.match(x)]
        if t and t[1] + ':' == out[-1] and len(steps) == 1 and j - i > 1:
            r, k = steps[0].groups()
            out[-1:-1] = [f'\tif (g_vclock.count < g_vclock.limit && c->ctr - 1u < g_vclock.limit - g_vclock.count) {{ g_vclock.count += c->ctr - 1u; c->r[{r}] = c->r[{r}] + (c->ctr - 1u) * {k}; c->ctr = 1u; }}']
    return out


SAVE = re.compile(r'^ST32\(\(c->r\[11\] \+ \(uint32_t\)-(\d+)\), c->r\[(\d+)\]\);$')
LOAD = re.compile(r'^c->r\[(\d+)\] = LD32\(\(c->r\[11\] \+ \(uint32_t\)-(\d+)\)\);$')


def helpers(funcs):
    """_savegpr_n and _restgpr_n: a function for each register from r14 on, which stores or loads it and goes on into the next.
    A game compiled for size calls them in nearly every function. Returns the body to use instead, by name."""
    def text(x):
        x = replace_call(replace_call(re.sub(r'/\*.*?\*/', '', x), 'WATCH_LOAD', lambda a: ''), 'WATCH_STORE', lambda a: '')
        return re.sub(r'\bENTER\([^)]*\);', '', x).strip(' \t;') + ';'
    def one(name, kind, n):
        for x in filter(lambda t: t != ';', map(text, funcs[name])):
            m = (SAVE if kind == 'save' else LOAD).match(x)
            if m:
                off, r = (int(m[1]), int(m[2])) if kind == 'save' else (int(m[2]), int(m[1]))
                if r != n or off != 4 * (32 - n):
                    return None
                n += 1
            elif x == 'RET();':
                return n
            else:
                t = re.match(r'^(fn_\w+)\(c\); RET\(\);$', x)
                return one(t[1], kind, n) if t and t[1] in funcs else None
        return None
    out = {}
    for name, body in funcs.items():
        if len(body) > 24:
            continue
        first = next((x for x in map(text, body) if x != ';'), '')
        for kind, m in (('save', SAVE.match(first)), ('load', LOAD.match(first))):
            if m:
                n = int(m[2] if kind == 'save' else m[1])
                if n >= 14 and one(name, kind, n) == 32:
                    out[name] = f'\tgcn_{kind}_gprs(c, {n});'
    return out


def main():
    src, dst = map(pathlib.Path, sys.argv[2:4])
    dst.mkdir(parents=True, exist_ok=True)
    files = sorted(src.glob('recomp_[0-9]*.c'))
    funcs, parts = {}, {}
    for f in files:
        items, cur = [], None
        for line in f.read_text(encoding='utf8').split('\n'):
            m = FUNC.match(line)
            if m and cur is None:
                cur = [m[1], line, []]
            elif cur is not None:
                if line == '}':
                    cur[2] = funcs[cur[0]] = fold_loops(cur[2])
                    items.append(tuple(cur))
                    cur = None
                else:
                    cur[2].append(line)
            else:
                items.append(line)
        assert cur is None, f
        parts[f.name] = items

    # What each function may write, calls included.
    own, calls, plain = {}, {}, set()
    for name, body in funcs.items():
        text = '\n'.join(body)
        if 'GCN_SETJMP' in text or '/* ' not in text or re.search(r'\bREL_|\bhle_[A-Z]|\borig_|\bgnt3_\w+\(', text):
            plain.add(name)
            own[name], calls[name] = ALL, set()
            continue
        d, k = set(), set()
        for x in body:
            L = analyse(x)
            d |= ALL if L.opaque else L.defs
            k |= set(L.calls)
        if any(c not in funcs for c in k):
            d = ALL
        own[name], calls[name] = frozenset(d), {c for c in k if c in funcs}
    mods = {k: set(v) for k, v in own.items()}
    changed = True
    while changed:
        changed = False
        for k, cs in calls.items():
            for c in cs:
                if not mods[c] <= mods[k]:
                    mods[k] |= mods[c]
                    changed = True

    short = helpers(funcs)
    # Where each function a fight runs should lie (order_gen.py).
    f = pathlib.Path(sys.argv[4] if len(sys.argv) > 4 else 'none')
    order = {n: i for i, n in enumerate(f.read_text().split())} if f.exists() else {}
    done = 0
    for name, items in parts.items():
        out, first = [], True
        for it in items:
            if isinstance(it, str):
                out.append(it)
                if first and it.startswith('#include'):
                    out.insert(len(out) - 1, '#define GCN_GENERATED 1')
                    out.append('#include "mtx_native.h"')
                    out.append('extern uint32_t catchup_limit(uint32_t);')
                    out += ['#ifdef __vita__', '#define GCN_AT(n) __attribute__((section(".text.sorted." n)))', '#else', '#define GCN_AT(n)', '#endif']
                    out.append('#define MADD(a, c, b) ((a) * (c) + (b))')
                    first = False
                continue
            fn, head, body = it
            out.append(f'GCN_AT("{order[fn]:04d}") {head}' if fn in order else head)
            if fn in FIGHT_LOOPS:   # GCN_MAX_CATCHUP: see catchup_limit in reverb_native.cpp
                body = [x for l in body for x in ((l, '\tc->r[3] = catchup_limit(c->r[3]);') if (READINGS + '(c);') in l else (l,))]
            if fn in short:
                out.append(short[fn])
            elif fn in plain:
                out += body
            else:
                if fn in REVERB:
                    sw = SWITCH.get(REVERB[fn], 'g_reverb_native')
                    out.append(f'\textern int {sw}, {REVERB[fn]}(CPU*); if ({sw} && {REVERB[fn]}(c)) return;')
                if fn in NATIVE:
                    out += ['#ifdef GCN_NATIVE_MTX', '\t' + NATIVE[fn], '#endif']
                out += optimise(fn, body, mods)
                done += 1
            out.append('}')
        new = '\n'.join(out)
        p = dst / name
        if not p.exists() or p.read_text(encoding='utf8') != new:
            p.write_text(new, encoding='utf8', newline='\n')
    for f in src.iterdir():
        if f.is_file() and f.name not in parts:
            shutil.copy2(f, dst / f.name)
    print(f'{done} functions rewritten, {len(plain)} left as they were, {len(short)} register helpers')


main()
