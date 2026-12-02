#!/usr/bin/env python3
"""mkdist.py - pack out/ into dist/MacBrowse-<version>.lha (run after "make").
The LhA packer is ShapeShifter's tools/mklha.py, from a checkout next to this one."""
import os, re, shutil, sys
here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(here)
sys.path.insert(0, os.path.join(here, '..', 'ShapeShifter', 'tools'))
import mklha
ver = re.search(r'MB_VERSION "([^"]+)"', open('src/version.h').read()).group(1)
top = 'dist/MacBrowse-' + ver
shutil.rmtree(top, ignore_errors=True)
d = top + '/MacBrowse'
os.makedirs(d)
for f in ('MacBrowse', 'MacBrowse.info', 'MacHFS-Handler', 'MacMount'):
    shutil.copy('out/' + f, d + '/' + f)
shutil.copy('docs/HFV0', d + '/HFV0')
shutil.copy('LICENSE', d + '/LICENSE')
shutil.copy('dist/pkg/MacBrowse.info', top + '/MacBrowse.info')     # the drawer's icon
open(d + '/MacBrowse.readme', 'wb').write(open('README.md', encoding='utf-8').read().encode('latin-1', 'replace'))
lha = top + '.lha'
n = mklha.pack(top, lha)
print(lha, n, 'files', os.path.getsize(lha), 'bytes')
