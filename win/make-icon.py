#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Draws win/emberglass.ico. Needs rsvg-convert; run it only after changing the drawing."""
import os
import struct
import subprocess

SVG = """<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
<defs><linearGradient id="g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#ffb02e"/>
<stop offset="1" stop-color="#e8442a"/></linearGradient></defs>
<path fill="url(#g)" d="M8.6.6c.5 2.6-1 3.9-2.5 5.6C4.600 7.800 3 9.200 3 11c0 2.700 2.200 4.700 5 4.700s5-2 5-4.700
c0-2.200-1.100-3.900-2.100-5-.1 1.200-.6 2-1.400 2.500C10 5.300 9.900 2.500 8.600.6z"/>
<path fill="#ffe9b0" d="M8.200 8.800c-.9 1.200-2 2-2 3.400 0 1.200.8 2.100 1.900 2.100s1.900-.9 1.900-2.100c0-1.400-1-2.200-1.800-3.400z"/></svg>"""
SIZES = (16, 20, 24, 32, 40, 48, 64, 128, 256)

pictures = [subprocess.run(['rsvg-convert', '-w', str(n), '-h', str(n)], input=SVG.encode(),
                           stdout=subprocess.PIPE, check=True).stdout for n in SIZES]
at = 6 + 16 * len(SIZES)
out = struct.pack('<HHH', 0, 1, len(SIZES))
for n, data in zip(SIZES, pictures):
    out += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(data), at)
    at += len(data)
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'emberglass.ico'), 'wb') as f:
    f.write(out + b''.join(pictures))
