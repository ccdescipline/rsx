"""Compare a python-cropped export (export_map_collision.py + crop_map_collision.py) with an rsxlib cropped dump.
Ignored: props_world/*.csv.full (the script's backup of the whole csv), the last line of cull.txt (triangle counts,
rsxlib writes only "nodes pruned N"), client .ent files present on one side only (older golden exports).
CSV rows are compared one by one and differing rows are printed."""
import csv
import hashlib
import io
import os
import sys


def tree(root):
    out = {}
    for d, _, fs in os.walk(root):
        for f in fs:
            p = os.path.join(d, f)
            out[os.path.relpath(p, root).replace(os.sep, '/').lower()] = p
    return out


def sha(p):
    return hashlib.sha1(open(p, 'rb').read()).hexdigest()


py_root, rx_root = sys.argv[1], sys.argv[2]
a, b = tree(py_root), tree(rx_root)
a = {k: v for k, v in a.items() if not k.endswith('.csv.full')}
only_a = sorted(k for k in set(a) - set(b) if not k.endswith('.ent'))
only_b = sorted(k for k in set(b) - set(a) if not k.endswith('.ent'))
same = differ = 0
for k in sorted(set(a) & set(b)):
    if k == 'cull.txt':
        la = open(a[k], encoding='utf-8').read().splitlines()
        lb = open(b[k], encoding='utf-8').read().splitlines()
        ok = la[:-1] == lb[:-1] and la[-1].split(';')[0] == lb[-1]
        print('cull.txt', 'same (but the triangle counts)' if ok else 'DIFFERS', '\n  py:', la, '\n  rx:', lb)
        same += ok
        differ += not ok
        continue
    if sha(a[k]) == sha(b[k]):
        same += 1
        continue
    differ += 1
    print('DIFFERS', k)
    if k.endswith('.csv'):
        ra = {r['index']: r for r in csv.DictReader(io.open(a[k], newline=''))}
        rb = {r['index']: r for r in csv.DictReader(io.open(b[k], newline=''))}
        print(f'  rows py {len(ra)} rx {len(rb)}; only py {len(set(ra) - set(rb))}, only rx {len(set(rb) - set(ra))}')
        for i in sorted(set(ra) ^ set(rb), key=int)[:20]:
            r = ra.get(i) or rb.get(i)
            print('   ', 'py' if i in ra else 'rx', 'only:', {f: r[f] for f in ('index', 'model', 'in_bvh', 'has_stl', 'ox', 'oy', 'oz')})
        for i in sorted(set(ra) & set(rb), key=int):
            if ra[i] != rb[i]:
                print('    row', i, {f: (ra[i][f], rb[i][f]) for f in ra[i] if ra[i][f] != rb[i][f]})
print(f'{same} same, {differ} differ, only py {len(only_a)}, only rsxlib {len(only_b)}')
for k in only_a[:20]:
    print('  only py:', k)
for k in only_b[:20]:
    print('  only rsxlib:', k)
