#!/usr/bin/env python3
"""bin2h.py <file> <name>: the bytes of file as a C array (WarpOS/cdhelper.h)."""
import sys
d = open(sys.argv[1], 'rb').read()
print('/* cdhelper.s assembled (its header says how): the 68k disc image reader\n'
      ' * wos_cdasync.c starts. "CTL!" marks the control block address slot. */')
print('static const unsigned char %s[%d] = {' % (sys.argv[2], len(d)))
for i in range(0, len(d), 12):
    print('    ' + ', '.join('0x%02x' % b for b in d[i:i + 12]) + ',')
print('};')
