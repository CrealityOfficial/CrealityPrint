"""Small executable specification. Host preparation here is never GUI evidence.

The persistent summary stores terminal trees and source ranges, not every local
leaf. Dropped branches and internal islands are reconstructed from the source.
"""
from collections import deque
import math
import struct

import reference as ref
from hierarchy.regions import RegionIndex, Union


def compress_forest(count, edges, terminals):
    union = Union(count)
    tree = [dict() for _ in range(count)]
    for a, b, weight in sorted(edges, key=lambda e: (-e[2], min(e[:2]), max(e[:2]))):
        if union.join(a, b):
            tree[a][b] = tree[b][a] = weight
    # Delete all branches which cannot connect two terminals.
    pending = deque(i for i in range(count) if i not in terminals and len(tree[i]) <= 1)
    removed = set()
    while pending:
        i = pending.popleft()
        if i in removed:
            continue
        removed.add(i)
        for j in list(tree[i]):
            del tree[j][i]
            if j not in terminals and len(tree[j]) <= 1:
                pending.append(j)
        tree[i].clear()
    # Min edge weight preserves connectivity at every threshold in both directions.
    for i in range(count):
        if i not in terminals and len(tree[i]) == 2:
            (a, wa), (b, wb) = tree[i].items()
            del tree[a][i]; del tree[b][i]
            tree[a][b] = tree[b][a] = min(wa, wb)
            tree[i].clear(); removed.add(i)
    kept = [i for i in range(count) if i in terminals or tree[i]]
    return kept, [(a, b, w) for a in kept for b, w in tree[a].items() if a < b]


def _clipped(cell, clip):
    return clip is not None and any(sum(p[k]*clip[k] for k in range(3)) + ref.D*clip[3] > 0
                                    for p in cell['world'])


def _view(fixture, roots, clip):
    index = RegionIndex(fixture)
    members = {i for i, c in enumerate(index.cells) if c['key'][0] in roots}
    allowed = {i for i in range(len(index.cells)) if not _clipped(index.cells[i], clip)}
    links = [(a, b, w) for a, b, w in index.edges
             if a in allowed and b in allowed and index.cells[a]['state'] == index.cells[b]['state']]
    terminals = {a for a, b, _ in links if a in members and b not in members} | \
                {b for a, b, _ in links if b in members and a not in members}
    return index, members, links, terminals


def serialize(summary):
    # Ranges are reconstruction references; no hidden leaf mapping is serialized.
    ranges = []
    for root in summary['interior_refs']:
        if ranges and ranges[-1][1] == root:
            ranges[-1][1] += 1
        else:
            ranges.append([root, root+1])
    result = struct.pack('<4I', len(ranges), len(summary['terminals']), len(summary['nodes']), len(summary['links']))
    result += b''.join(struct.pack('<2I', *r) for r in ranges)
    for key in summary['terminals'] + summary['nodes']:
        root, path, depth = key
        result += struct.pack('<4I', root, path & 0xffffffff, path >> 32, depth)
    result += b''.join(struct.pack('<2If', a, b, w) for a, b, w in summary['links'])
    return result


def build_block(fixture, roots, clip, budget):
    roots = tuple(sorted(set(roots)))
    if not roots or any(not 0 <= r < len(fixture['indices']) for r in roots):
        raise ValueError('block roots')
    index, members, edges, terminals = _view(fixture, roots, clip)
    kept, links = compress_forest(len(index.cells), [(a, b, w) for a, b, w in edges
                                                    if a in members and b in members], terminals)
    ids = {n: i for i, n in enumerate(kept)}
    summary = dict(terminals=[index.cells[i]['key'] for i in sorted(terminals)],
                   nodes=[index.cells[i]['key'] for i in kept],
                   links=[(ids[a], ids[b], w) for a, b, w in links],
                   interior_refs=roots, boundary_refs=roots,
                   clip=tuple(clip) if clip is not None else None, complete=True)
    summary['bytes'] = len(serialize(summary))
    if summary['bytes'] > budget:
        raise ValueError('block summary budget')
    return summary


def expand_block(summary, fixture, seeds, threshold, clip):
    if not summary['complete'] or summary['clip'] != (tuple(clip) if clip is not None else None):
        raise ValueError('incomplete or stale clip summary')
    if not math.isfinite(threshold):
        raise ValueError('threshold')
    index = RegionIndex(fixture)
    chosen = {index.by_key[k] for k in seeds}
    roots = set(summary['interior_refs'])
    if any(index.cells[i]['key'][0] not in roots for i in chosen):
        raise ValueError('seed outside block')
    adjacency = [[] for _ in index.cells]
    for a, b, w in index.edges:
        if w >= threshold and index.cells[a]['state'] == index.cells[b]['state']:
            adjacency[a].append(b); adjacency[b].append(a)
    todo = list(chosen)
    while todo:
        for j in adjacency[todo.pop()]:
            if j not in chosen and index.cells[j]['key'][0] in roots and not _clipped(index.cells[j], clip):
                chosen.add(j); todo.append(j)
    boundary = [(a, b) for owners, a, b in index.segments
                if len(owners) == 2 and sum(i in chosen for i in owners) == 1]
    return {index.cells[i]['key'] for i in chosen}, ref.normalize(boundary)


def query(summaries, fixture, seed, threshold, clip):
    index = RegionIndex(fixture)
    owner = {}
    for block, summary in enumerate(summaries):
        if not summary['complete'] or summary['clip'] != (tuple(clip) if clip is not None else None):
            raise ValueError('incomplete or stale clip summary')
        for root in summary['interior_refs']:
            if root in owner:
                raise ValueError('overlapping blocks')
            owner[root] = block
    seed_block = owner[seed[0]]
    # Inject an internal (possibly clipped) seed by local reconstruction only.
    initial, _ = expand_block(summaries[seed_block], fixture, (seed,), threshold, clip)
    nodes = [{k: i for i, k in enumerate(s['nodes'])} for s in summaries]
    adjacency = {}
    for b, s in enumerate(summaries):
        for a, c, w in s['links']:
            if w >= threshold:
                adjacency.setdefault((b, a), []).append((b, c))
                adjacency.setdefault((b, c), []).append((b, a))
    for a, c, w in index.edges:
        ca, cc = index.cells[a], index.cells[c]
        if owner[ca['key'][0]] == owner[cc['key'][0]] or w < threshold or ca['state'] != cc['state']:
            continue
        if _clipped(ca, clip) or _clipped(cc, clip):
            continue
        ba, bc = owner[ca['key'][0]], owner[cc['key'][0]]
        for b, cell in ((ba, ca), (bc, cc)):
            if cell['key'] not in summaries[b]['terminals'] or cell['key'] not in nodes[b]:
                raise ValueError('missing terminal')
        na, nc = (ba, nodes[ba][ca['key']]), (bc, nodes[bc][cc['key']])
        adjacency.setdefault(na, []).append(nc); adjacency.setdefault(nc, []).append(na)
    reached = {(seed_block, nodes[seed_block][k]) for k in initial if k in nodes[seed_block]}
    # A clipped seed may leave its block even though it is absent from summaries.
    seed_i = index.by_key[seed]
    if _clipped(index.cells[seed_i], clip):
        for a, c, w in index.edges:
            j = c if a == seed_i else a if c == seed_i else None
            if j is not None and w >= threshold and index.cells[j]['state'] == index.cells[seed_i]['state'] and not _clipped(index.cells[j], clip):
                key = index.cells[j]['key']; b = owner[key[0]]
                local, _ = expand_block(summaries[b], fixture, (key,), threshold, clip)
                initial |= local
                reached |= {(b, nodes[b][k]) for k in local if k in nodes[b]}
    todo = list(reached)
    while todo:
        for j in adjacency.get(todo.pop(), ()):
            if j not in reached:
                reached.add(j); todo.append(j)
    selected = set(initial)
    for b, summary in enumerate(summaries):
        keys = tuple(summary['nodes'][n] for block, n in reached if block == b)
        if keys:
            selected |= expand_block(summary, fixture, keys, threshold, clip)[0]
    chosen = {index.by_key[k] for k in selected}
    boundary = [(a, b) for owners, a, b in index.segments
                if len(owners) == 2 and sum(i in chosen for i in owners) == 1]
    return selected, ref.normalize(boundary)
