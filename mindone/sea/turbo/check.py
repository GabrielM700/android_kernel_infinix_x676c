#!/usr/bin/env python3
"""check.py DAILY TURBO [MODULE.ko ...]

The turbo kernel runs the modules that were built for the daily one, and
MODVERSIONS is off, so nothing would catch a struct that changed shape. DAILY
and TURBO are the two build trees. For every struct, the real (non-padding)
members must keep their offset and size; a member that lives in ANDROID_KABI
reserve padding (sysvsem/sysvshm here) is allowed to appear, since the padding
was already there. Then every symbol the modules import must be exported by the
turbo kernel. Structs the shipped modules never touch may differ freely; the
TCP ones do, because of BBR3.
"""
import re
import subprocess
import sys

# Structs the modules do not use, free to differ: BBR3's TCP structs, and the
# readdir callbacks that SUSFS extends (static to fs/readdir.c, in no header).
EXPECTED = {'struct bbr', 'struct inet_connection_sock', 'struct rate_sample',
            'struct tcp_bbr_info', 'struct tcp_congestion_ops', 'struct tcp_plb_state',
            'struct tcp_skb_cb', 'struct tcp_sock', 'union tcp_cc_info',
            'struct getdents_callback', 'struct getdents_callback64',
            'struct compat_getdents_callback', 'struct compat_readdir_callback',
            'struct lsm_static_calls_table'}  # grows by one slot when baseband_guard is added; internal, no module uses it

RESERVE = re.compile(r'__kabi_reserved|__kabi_backport')
MEMBER = re.compile(r'^\s+[a-z_][\w ]*?\s+\**(\w+)(\[[^\]]*\])?;\s+/\*\s+(\d+)\s+(\d+)')


def layouts(tree):
    """Map each struct/union name to {member: (offset, size)} of its real members."""
    out, name, cur = {}, None, {}
    depth = 0
    p = subprocess.Popen(['pahole', tree + '/vmlinux.unstripped'], stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True)
    for line in p.stdout:
        if name is None:
            m = re.match(r'((?:struct|union) \w+) \{', line)
            if m:
                name, cur, depth = m.group(1), {}, 1
            continue
        depth += line.count('{') - line.count('}')
        mm = MEMBER.match(line)
        if mm and not RESERVE.search(line):
            cur.setdefault(mm.group(1), (int(mm.group(3)), int(mm.group(4))))
        if depth <= 0:
            out.setdefault(name, cur)
            name = None
    return out


def main():
    daily, turbo, modules = sys.argv[1], sys.argv[2], sys.argv[3:]
    a, b = layouts(daily), layouts(turbo)
    bad = 0
    for k in sorted(a.keys() & b.keys()):
        moved = [m for m in a[k].keys() & b[k].keys() if a[k][m] != b[k][m]]
        if moved:
            tag = 'expected' if k in EXPECTED else 'MOVES FIELDS'
            print(tag, k, moved[:4])
            bad += k not in EXPECTED
    have = {l.split('\t')[1] for l in open(turbo + '/Module.symvers')}
    need = {}
    for m in modules:
        for l in subprocess.run(['llvm-nm', m], capture_output=True, text=True).stdout.splitlines():
            w = l.split()
            if len(w) >= 2 and w[0] == 'U':
                need.setdefault(w[1], m)
            elif w and w[-1].startswith('__ksymtab_'):
                have.add(w[-1][len('__ksymtab_'):])
    for k in sorted(need.keys() - have):
        print('MISSING ', k, need[k])
        bad += 1
    print(f'{len(a)} structs, {len(need)} imported symbols, {bad} problems')
    return bad > 0


sys.exit(main())
