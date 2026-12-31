#!/usr/bin/env python3
"""kit-lang-test.py: whoever does not read Chinese must be able to use the kit. Every Chinese string of the package's
PowerShell scripts has to stand in L "..." "..." with an English one beside it that names the same variables, and a batch file
may not say something in one language only. (start.ps1 said all of its 82 lines in Chinese alone up to kit 1.15.)
Without arguments the package of this checkout; else the folder given."""
import glob
import os
import re
import sys

ZH = re.compile(r'[\u4e00-\u9fff]')
STRING = re.compile(r'"((?:[^"`$]|`.|""|\$\((?:[^()]|\((?:[^()]|\([^()]*\))*\))*\)|\$)*)"|\'((?:[^\']|\'\')*)\'')
NAMES = re.compile(r'\{\d[^}]*\}|\$\w+')
here = os.path.dirname(os.path.abspath(__file__))
folder = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', 'devices', 'redmi-k40', 'kit', 'package')
bad = seen = 0


def fail(path, line, text):
    global bad
    bad += 1
    print('%s:%d: %s' % (os.path.basename(path), line, text))


for path in sorted(glob.glob(os.path.join(folder, '*.ps1'))):
    joined = ''                                     # (the line before, when it goes on here: "..." +)
    for number, line in enumerate(open(path, encoding='utf-8-sig').read().split('\n'), 1):
        before, joined = joined, line if line.rstrip().endswith('+') else ''
        if line.lstrip().startswith('#'):
            continue
        strings, second = list(STRING.finditer(line)), None
        for i, m in enumerate(strings):
            if not ZH.search(m[0]) or m is second:
                continue
            seen += 1
            after = strings[i + 1] if i + 1 < len(strings) else None
            if re.search(r'\bL\s+$', line[:m.start()]):
                if after is None or line[m.end():after.start()] != ' ' or len(re.findall(r'[A-Za-z]{2,}', after[0])) < 1:
                    fail(path, number, 'no English beside: ' + m[0][:70])
                    continue
                second = after                      # (it may name a file whose name is Chinese)
                if sorted(NAMES.findall(m[0])) != sorted(NAMES.findall(after[0])):
                    fail(path, number, 'the two languages do not name the same things: ' + m[0][:70])
            elif not (before or joined or '(L ' in m[0]):
                fail(path, number, 'Chinese alone: ' + m[0][:70])
for path in sorted(glob.glob(os.path.join(folder, '*.bat'))):
    said = [l for l in open(path, encoding='utf-8').read().splitlines() if re.match(r'\s*echo\s', l)]
    if any(ZH.search(l) for l in said) and all(ZH.search(l) for l in said):
        fail(path, 0, 'speaks Chinese only')
print('kit-lang-test: %d Chinese strings, %d without English' % (seen, bad))
sys.exit(1 if bad or not seen else 0)
