#!/usr/bin/env python3
"""tools/monitor.html -> src/monitor_page.h (the live monitor page served by remote.c).
Run after editing the HTML: python3 tools/make_monitor_page.py (make does it too)."""
import os, sys

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
src = os.path.join(root, 'tools', 'monitor.html')
dst = os.path.join(root, 'src', 'monitor_page.h')
html = open(src, encoding='utf-8').read()
out = ['/* generated from tools/monitor.html by tools/make_monitor_page.py - edit the HTML, not this */',
       'static const char page_html[] =']
for line in html.splitlines():
    line = line.strip()
    if not line:
        continue
    esc = line.replace('\\', '\\\\').replace('"', '\\"')
    out.append('"' + esc + '\\n"')
out[-1] += ';'
open(dst, 'w', encoding='utf-8', newline='\n').write('\n'.join(out) + '\n')
print('wrote', dst, len(html), 'bytes')
