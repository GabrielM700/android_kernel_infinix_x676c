#!/usr/bin/env python3
"""check.py DAILY TURBO [MODULE.ko ...]

The turbo kernel runs the modules that were built for the daily one, and MODVERSIONS is off,
so nothing would notice a struct that has changed. DAILY and TURBO are the two build trees.
Prints each struct whose members, offsets or size differ (pahole on vmlinux.unstripped), and
the symbols the modules need that the turbo kernel does not export. Structs that differ are
fine only if no module uses them: for BBR3 those of TCP sockets do.
"""
import re
import subprocess
import sys

EXPECTED = {'struct bbr', 'struct inet_connection_sock', 'struct rate_sample',
            'struct tcp_bbr_info', 'struct tcp_congestion_ops', 'struct tcp_plb_state',
            'struct tcp_skb_cb', 'struct tcp_sock', 'union tcp_cc_info'}


def layouts(tree):
    out, name, body = {}, None, []
    p = subprocess.Popen(['pahole', tree + '/vmlinux.unstripped'], stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True)
    for line in p.stdout:
        if name is None:
            m = re.match(r'(struct|union) (\w+) \{', line)
            if m:
                name, body = m.group(0)[:-2], []
            continue
        if line.startswith('}'):
            out.setdefault(name, set()).add(hash('\n'.join(body)))
            name = None
            continue
        s = line.strip()
        if s.startswith('/*'):
            if 'size:' in s:
                body.append(re.sub(r'cachelines.*', '', s))
        elif s:
            body.append(re.sub(r'\s+', ' ', s))
    return out


def main():
    daily, turbo, modules = sys.argv[1], sys.argv[2], sys.argv[3:]
    a, b = layouts(daily), layouts(turbo)
    bad = 0
    for k in sorted(a.keys() & b.keys()):
        if not (a[k] <= b[k] or b[k] <= a[k]):
            print('expected' if k in EXPECTED else 'DIFFERS ', k)
            bad += k not in EXPECTED
    have = {l.split('\t')[1] for l in open(turbo + '/vmlinux.symvers')}
    need = {}
    for m in modules:
        for l in subprocess.run(['llvm-nm', m], capture_output=True, text=True).stdout.splitlines():
            w = l.split()
            if w[0] == 'U':
                need.setdefault(w[1], m)
            elif w[-1].startswith('__ksymtab_'):
                have.add(w[-1][len('__ksymtab_'):])
    for k in sorted(need.keys() - have):
        print('MISSING ', k, need[k])
        bad += 1
    print(f'{len(a)} structs, {len(need)} symbols, {bad} problems')
    return bad > 0


sys.exit(main())
