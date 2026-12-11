#!/usr/bin/env python3
"""Build logcap for the Mac against a temporary log root and check what `logcap once` removes.

  python3 tools/mappled/tests/logcap_test.py
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
MIB = 1024 * 1024


def make(path, mib, age):
    with open(path, 'wb') as f:
        f.truncate(mib * MIB)
    t = 1700000000 - age
    os.utime(path, (t, t))


with tempfile.TemporaryDirectory() as root:
    exe = os.path.join(root, 'logcap')
    sym = os.path.join(root, 'symcache')
    proc = os.path.join(root, 'lcsymtest')
    subprocess.run(['clang', '-O2', '-Wall', '-Werror', '-DLOG_ROOT="%s"' % root, '-DSYMCACHE_DIR="%s"' % sym,
                    '-DSYMCACHE_PROC="lcsymtest"', '-o', exe,
                    os.path.join(HERE, '..', 'logcap.c')], check=True)
    for d in ('Persist', 'Special', 'Signpost', 'HighVolume'):
        os.mkdir(os.path.join(root, d))
    p = lambda d, n: os.path.join(root, d, n)
    # Persist: 120 MiB over an 80 limit; the two oldest go (a tie in age goes by name)
    make(p('Persist', 'a.tracev3'), 20, 300)
    make(p('Persist', 'b.tracev3'), 30, 300)
    make(p('Persist', 'c.tracev3'), 40, 200)
    make(p('Persist', 'd.tracev3'), 30, 100)
    make(p('Persist', 'keep.txt'), 50, 900)
    # Special: within the limit, untouched
    make(p('Special', 'a.tracev3'), 40, 100)
    # Signpost: a single file over the limit stays
    make(p('Signpost', 'only.tracev3'), 20, 100)
    # HighVolume: a symlink and a directory named like logs are skipped
    make(p('HighVolume', 'old.tracev3'), 8, 300)
    make(p('HighVolume', 'new.tracev3'), 8, 100)
    os.symlink(p('Persist', 'c.tracev3'), p('HighVolume', 'link.tracev3'))
    os.mkdir(p('HighVolume', 'dir.tracev3'))
    # the symbol cache: 130 MiB in one file over a 64 limit goes, newest or not, and its holder is killed
    os.mkdir(sym)
    make(os.path.join(sym, '22H374'), 130, 100)
    subprocess.run(['cp', '/bin/sleep', proc], check=True)
    holder = subprocess.Popen([proc, '60'])
    out = subprocess.run([exe, 'once'], check=True, capture_output=True, text=True)
    assert holder.wait(timeout=5) == -9

    def left(d):
        return sorted(os.listdir(os.path.join(root, d)))
    assert left('Persist') == ['c.tracev3', 'd.tracev3', 'keep.txt'], left('Persist')
    assert left('Special') == ['a.tracev3']
    assert left('Signpost') == ['only.tracev3']
    assert left('HighVolume') == ['dir.tracev3', 'link.tracev3', 'new.tracev3'], left('HighVolume')
    assert out.stdout.splitlines() == [
        'logcap: %s/Persist: 2 removed, 120 -> 70 MiB' % root,
        'logcap: %s/HighVolume: 1 removed, 16 -> 8 MiB' % root,
        'logcap: %s: 1 removed, 130 -> 0 MiB' % sym,
        'logcap: lcsymtest (%d) killed' % holder.pid], out.stdout
    assert os.listdir(sym) == []
    assert out.stderr == ''
    assert subprocess.run([exe, 'once'], capture_output=True, text=True).stdout == ''
print('logcap: ok')
