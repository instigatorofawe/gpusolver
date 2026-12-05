import sys, re, collections, xml.etree.ElementTree as ET
frames, bts, weights = {}, {}, {}
by = collections.Counter(); total = 0
def fname(f):
    if 'ref' in f.attrib: return frames[f.attrib['ref']]
    n = f.attrib.get('name','?'); frames[f.attrib['id']] = n; return n
def short(n):
    m = re.search(r'([A-Za-z_]+(::[A-Za-z_<>]+)*)::h[0-9a-f]{16}$', n)
    n = re.sub(r'::h[0-9a-f]{16}$', '', n); return n.split('::')[-1][:40]
for ev, el in ET.iterparse(sys.argv[1], events=('end',)):
    if el.tag != 'row': continue
    w = el.find('weight'); wn = weights[w.attrib['ref']] if 'ref' in w.attrib else int(w.text)
    if 'ref' not in w.attrib: weights[w.attrib['id']] = wn
    bt = el.find('tagged-backtrace')
    if bt is None: el.clear(); continue
    if 'ref' in bt.attrib: st = bts[bt.attrib['ref']]
    else: st = tuple(fname(f) for f in bt.iter('frame')); bts[bt.attrib['id']] = st
    total += wn
    leaf = st[0]
    kind = 'memset' if 'memset' in leaf else 'memmove' if 'memmove' in leaf else 'alloc/free' if re.search(r'malloc|free|xzm_|mvm_', leaf) else None
    if kind:
        caller = next((short(f) for f in st[1:] if 'postflop_solver' in f or 'solve_recursive' in f or 'regret_matching' in f), '?')
        by[(kind, caller)] += wn
    el.clear()
for (k, c), ns in by.most_common(14): print(f'  {100*ns/total:5.2f}%  {k:10s} <- {c}')
