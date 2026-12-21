#!/usr/bin/env python3
"""Turn a frame-thread profile (RL_PROFILE, src/rl_profile.cpp) into names.

    python scripts/profile_report.py <logs/profile_PID.txt> <rally.map> [top] [part of a name]

With the last argument it prints only who calls the functions with that in
their name.

Prints, as shares of the samples:
  * where the thread was, by source file or DLL ("self")
  * the functions it was in most often
  * the functions that were anywhere among the callers most often ("with
    what they call"), which is where a frame's time goes from the top down
"""
import bisect
import collections
import re
import sys


def read_map(path):
    """[(address, name, object file)] sorted by address, and the load address."""
    symbols = []
    load = 0x140000000
    line_re = re.compile(r'^\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s+(?:f\s+)?(?:i\s+)?(\S+)?')
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            if 'Preferred load address is' in line:
                load = int(line.split()[-1], 16)
                continue
            m = line_re.match(line)
            if not m:
                continue
            symbols.append((int(m.group(2), 16), m.group(1), m.group(3) or ''))
    symbols.sort()
    return symbols, load


def short_obj(obj):
    obj = obj.replace('.cpp.obj', '.cpp').replace('.c.obj', '.c')
    if ':' in obj:      # library.lib:member.obj
        obj = obj.split(':')[0]
    return obj


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    top = int(sys.argv[3]) if len(sys.argv) > 3 else 30
    leaf_of = sys.argv[4] if len(sys.argv) > 4 else None   # print who calls the functions with this in their name
    callers = collections.Counter()
    symbols, load = read_map(sys.argv[2])
    addresses = [s[0] for s in symbols]
    modules = {}
    exe_base = None
    stacks = []
    with open(sys.argv[1], encoding='utf-8', errors='replace') as f:
        for line in f:
            parts = line.split()
            if not parts:
                continue
            if parts[0] == 'module':
                modules[int(parts[1], 16)] = parts[2]
                if parts[2].lower().endswith('.exe'):
                    exe_base = int(parts[1], 16)
                continue
            if parts[0] == 'samples':
                continue
            stacks.append([tuple(int(x, 16) for x in p.split('+')) for p in parts])

    def name(frame):
        base, offset = frame
        if base == 0:
            return ('?', '(no module)')
        if base != exe_base:
            return (modules.get(base, '?'), modules.get(base, '?'))
        address = load + offset
        i = bisect.bisect_right(addresses, address) - 1
        if i < 0:
            return ('?', 'rally.exe')
        _, sym, obj = symbols[i]
        obj = short_obj(obj)
        if obj.startswith('rally_recomp.') or obj.startswith('rally_init'):
            obj = 'the game\'s own code'
        return (sym, obj)

    total = len(stacks)
    if total == 0:
        print('no samples')
        return 1
    dll_from = collections.Counter()
    self_obj = collections.Counter()
    self_fn = collections.Counter()
    incl_fn = collections.Counter()
    incl_obj = collections.Counter()
    for stack in stacks:
        named = [name(fr) for fr in stack]
        if stack[0][0] != exe_base:
            # time inside a DLL: which function of the program asked for it
            for fr, nm in zip(stack, named):
                if fr[0] == exe_base:
                    dll_from[(named[0][1], nm[0], nm[1])] += 1
                    break
        if leaf_of and leaf_of in named[0][0] and len(named) > 1:
            callers[(named[0][0][:30], named[1][0][:70])] += 1
        self_fn[named[0]] += 1
        self_obj[named[0][1]] += 1
        for item in set(named):
            incl_fn[item] += 1
        for obj in set(n[1] for n in named):
            incl_obj[obj] += 1

    def pct(n):
        return '%5.1f%%' % (100.0 * n / total)

    print('%d samples' % total)
    if leaf_of:
        print('\nWho calls *%s*:' % leaf_of)
        for (leaf, caller), n in callers.most_common(top):
            print('  %s  %-30s from %s' % (pct(n), leaf, caller))
        return 0
    print('\nWhere the thread was, by file or DLL:')
    for obj, n in self_obj.most_common(top):
        print('  %s  %s' % (pct(n), obj))
    print('\nThe functions it was in most often:')
    for (sym, obj), n in self_fn.most_common(top):
        print('  %s  %-60s %s' % (pct(n), sym[:60], obj))
    print('\nTime inside a DLL, by the function of the program that asked for it:')
    for (dll, sym, obj), n in dll_from.most_common(top):
        print('  %s  %-18s from %-50s %s' % (pct(n), dll, sym[:50], obj))
    print('\nWith what they call (a file or DLL anywhere among the callers):')
    for obj, n in incl_obj.most_common(top):
        print('  %s  %s' % (pct(n), obj))
    print('\nWith what they call (functions):')
    for (sym, obj), n in incl_fn.most_common(top * 2):
        print('  %s  %-60s %s' % (pct(n), sym[:60], obj))
    return 0


if __name__ == '__main__':
    sys.exit(main())
