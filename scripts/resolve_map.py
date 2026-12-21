#!/usr/bin/env python3
"""Turn addresses inside rally.exe into function names with the link map.

Usage: resolve_map.py <rally.map> <offset or address>...
  An offset is relative to the start of the module (the "Fault offset" Windows
  records, or a debugger's rally+0x...); a value at or above the preferred load
  address (0x140000000) is taken as an address.
"""
import bisect, re, sys
BASE = 0x140000000
syms = []
pat = re.compile(r'^\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s')
for line in open(sys.argv[1], errors='replace'):
    m = pat.match(line)
    if m and int(m.group(2), 16) >= BASE: syms.append((int(m.group(2), 16), m.group(1)))
syms.sort(); addrs = [a for a, _ in syms]
for arg in sys.argv[2:]:
    v = int(arg, 16); a = v if v >= BASE else BASE + v
    i = bisect.bisect_right(addrs, a) - 1
    print('%s -> %s + 0x%X' % (arg, syms[i][1], a - syms[i][0]) if i >= 0 else '%s -> ?' % arg)
