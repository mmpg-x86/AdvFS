#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""messages.py FILE.msg: the names of the messages of a catalog as C defines

mkcatdefs of Tru64 UNIX makes such a header.  No catalog is built, so the tools
print the English texts that they have themselves.
"""

import os
import re
import sys

name = os.path.basename(sys.argv[1])[:-len('.msg')]
print('#define MF_%s "%s.cat"' % (name.upper(), name))
sets = number = 0
for line in open(sys.argv[1], encoding='latin-1'):
    m = re.match(r'\$set\s+(\w+)', line)
    if m:
        sets += 1
        number = 0
        print('#define %s %d' % (m[1], sets))
        continue
    m = re.match(r'([A-Za-z_]\w*)\s+"', line)
    if m:
        number += 1
        print('#define %s %d' % (m[1], number))
