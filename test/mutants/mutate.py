"""mutate.py SRC OUT MAP: writes copies of SRC/*.cpp in which every `if`, simple statement and `return true/false` can be
switched to do the opposite or nothing. MAP lists the switches: number, file, line, kind, text. See test/GARDENING.md."""

import re, sys, pathlib

src, out, mapf = map(pathlib.Path, sys.argv[1:4])
n = 0
rows = []
ID = r'[A-Za-z_][\w]*'
ASSIGN = re.compile(r'^(\s+)((?:' + ID + r')(?:(?:\.|->|::)' + ID + r'|\[[^\]=]*\]|\(\))* = [^;]*;)$')
CALL = re.compile(r'^(\s+)((?:' + ID + r')(?:(?:\.|->|::)' + ID + r'|\[[^\]=]*\]|\(\))*\([^;]*\);)$')
RET = re.compile(r'^(\s+)return (true|false);$')


def close(t, i):
    d = 0
    while i < len(t):
        c = t[i]
        if c == '"' and t[i - 1] != "'":
            if t[i - 1] == 'R':
                m = re.match(r'"([^(]*)\(', t[i:])
                i = t.index(')' + m[1] + '"', i) + len(m[1]) + 2
                continue
            i += 1
            while t[i] != '"':
                i += 2 if t[i] == '\\' else 1
        elif c == "'" and not t[i - 1].isdigit():
            i += 1
            while t[i] != "'":
                i += 2 if t[i] == '\\' else 1
        elif c == '(':
            d += 1
        elif c == ')':
            d -= 1
            if d == 0:
                return i
        i += 1
    raise ValueError


out.mkdir(exist_ok=True, parents=True)
for f in sorted(src.glob('*.cpp')):
    t = f.read_text()
    raw = [m.span() for m in re.finditer(r'R"(\w*)\(.*?\)\1"', t, re.S)]
    inraw = lambda p: any(a <= p < b for a, b in raw)
    edits = []  # (pos,end,new)

    def add(line, kind, text):
        global n
        n += 1
        rows.append((n, f.name, line, kind, ' '.join(text.split())[:160]))
        return n

    for m in re.finditer(r'\bif \(', t):
        a = m.end() - 1
        ls = t.rfind('\n', 0, a) + 1
        if inraw(a) or t[ls:a].lstrip().startswith(('//', '*', '#')):
            continue
        b = close(t, a)
        c = t[a + 1 : b]
        line = t.count('\n', 0, a) + 1
        if ';' in re.sub(r'"(\\.|[^"])*"|\'.\'', '', c) and '[' not in c:
            continue
        if re.match(r'\s*(const )?[\w:<>]+ ?[&*]? ?\w+ =\s', c):
            continue
        k = add(line, 'if', c)
        if k:
            edits += [(a + 1, a + 1, f'QMI({k}, static_cast<bool>('), (b, b, '))')]
    p = 0
    prev = ''
    for i, l in enumerate(t.split('\n'), 1):
        if not inraw(p) and prev.count('(') <= prev.count(')') and re.search(r'[;{}:]\s*$|^\s*//|^\s*$', prev):
            m = RET.match(l)
            if m:
                k = add(i, 'ret', l)
                if k:
                    s = p + l.index('return ') + 7
                    edits.append((s, p + len(l) - 1, f'QMI({k}, {m[2]})'))
            else:
                m = ASSIGN.match(l) or CALL.match(l)
                if (
                    m
                    and '= default;' not in l
                    and not re.match(r'\s*(return|throw|D_ASSERT|static_assert|PDF_|case|lock|guard)\b', l)
                    and l.count('(') == l.count(')')
                    and '{' not in l
                ):
                    k = add(i, 'del', l)
                    if k:
                        s = p + len(m[1])
                        edits += [(s, s, f'if (QMS({k})) {{ '), (p + len(l), p + len(l), ' }')]
        if l.strip():
            prev = l
        p += len(l) + 1
    o = []
    q = 0
    for a, b, new in sorted(edits, key=lambda e: e[0]):
        if a < q:
            continue
        o += [t[q:a], new]
        q = b
    o.append(t[q:])
    (out / f.name).write_text(
        f'#include "{pathlib.Path(__file__).resolve().parent}/switch.hpp"\n' + '#line 1 "' + f.name + '"\n' + ''.join(o)
    )
mapf.write_text(''.join('\t'.join(map(str, r)) + '\n' for r in rows))
print(n)
