import sys, re, collections, xml.etree.ElementTree as ET
path = sys.argv[1]
frames = {}      # frame id -> name
bts = {}         # backtrace id -> tuple(frame names), leaf first
weights = {}     # weight id -> ns
states = {}
leaf_ns = collections.Counter()
cat_ns = collections.Counter()
total = 0
def frame_name(f):
    if 'ref' in f.attrib: return frames[f.attrib['ref']]
    n = f.attrib.get('name', '?'); frames[f.attrib['id']] = n; return n

CATS = [  # (category, regex on frame name); first match walking leaf -> root wins
  ('best response (excluded)', r'compute_best_cfv_recursive|compute_exploitability'),
  ('showdown eval', r'prof_eval_showdown'),
  ('fold eval', r'prof_eval_fold'),
  ('regret matching', r'regret_matching'),
  ('chance: sum f64 + iso swap', r'sum_slices_f64_uninit|apply_swap'),
  ('chance: scale reach', r'mul_slice_scalar_uninit'),
  ('opp node: reach x strategy', r'sliceop::mul_slice\b|sliceop::mul_slice::'),
  ('opp node: sum child cfv', r'sum_slices_uninit'),
  ('trav node: cfv = sum sigma*cfv', r'fma_slices_uninit'),
  ('trav node: regret -= cfv', r'sub_slice'),
  ('malloc/free/memcpy', r'malloc|free|_platform_mem|xzm_|mvm_|madvise|vm_|page'),
  ('rayon/threading', r'rayon|crossbeam|pthread|psynch|swtch|thread_switch|semaphore|ulock|sched_yield'),
  ('solve_recursive (inline: regret/strategy update, misc)', r'solve_recursive'),
]
CATS = [(c, re.compile(r)) for c, r in CATS]
def classify(stack):
    for name in stack:
        for c, rx in CATS:
            if rx.search(name): return c
    return 'other'

for ev, el in ET.iterparse(path, events=('end',)):
    if el.tag != 'row': continue
    w = el.find('weight')
    if 'ref' in w.attrib: wn = weights[w.attrib['ref']]
    else: wn = int(w.text); weights[w.attrib['id']] = wn
    bt = el.find('tagged-backtrace')
    if bt is None: bt = el.find('backtrace')
    if bt is None: stack = ('<no stack>',)
    elif 'ref' in bt.attrib: stack = bts[bt.attrib['ref']]
    else:
        stack = tuple(frame_name(f) for f in bt.iter('frame')); bts[bt.attrib['id']] = stack
    st = el.find('thread-state')
    total += wn
    leaf_ns[stack[0]] += wn
    cat_ns[classify(stack)] += wn
    el.clear()

excl = cat_ns.pop('best response (excluded)', 0)
solve_total = sum(cat_ns.values())
print(f'total samples {total/1e9:.1f} cpu-s; best-response excluded {excl/1e9:.1f} cpu-s; solve {solve_total/1e9:.1f} cpu-s')
for c, ns in cat_ns.most_common():
    print(f'  {100*ns/solve_total:5.1f}%  {ns/1e9:7.1f} cpu-s  {c}')
print('\nTop leaf frames:')
for n, ns in leaf_ns.most_common(25):
    print(f'  {100*ns/total:5.1f}%  {n[:110]}')
