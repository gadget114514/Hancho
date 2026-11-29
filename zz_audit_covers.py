import json, glob, os, collections

covered = collections.defaultdict(list)
for p in sorted(glob.glob('tests/regression/scenarios/**/*.json', recursive=True)):
    s = json.load(open(p, encoding='utf-8'))
    for layer in ('core', 'cli', 'mcp'):
        for it in s.get('covers', {}).get(layer, []) or []:
            covered[(layer, it)].append(s['id'])

for k in sorted(covered):
    print(k, covered[k])
