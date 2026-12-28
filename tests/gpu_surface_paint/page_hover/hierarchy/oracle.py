"""Small exact geometry oracle; independent of candidate region contraction."""
from collections import defaultdict, deque
from math import cos, radians, sqrt

import reference as ref


def oracle(fixture, seed_key, angle_deg=-1, clip=None):
    cells = ref.leaves(fixture)
    seed = next(i for i, cell in enumerate(cells) if cell['key'] == seed_key)
    normals = []
    for face in fixture['indices']:
        a, b, c = (fixture['vertices'][v] for v in face)
        normal = ref.cross(ref.sub(b, a), ref.sub(c, a))
        length = sqrt(ref.dot(normal, normal))
        if not length:
            raise ValueError('degenerate normal')
        normals.append(tuple(v / length for v in normal))
    segments = defaultdict(list)
    for i, cell in enumerate(cells):
        for e in range(3):
            a, b = cell['world'][e], cell['world'][(e+1) % 3]
            key, axis, lo, hi = ref.edge_key(a, b)
            segments[key].append((i, axis, lo, hi, a, b))
    adjacent = [set() for _ in cells]

    def source_neighbors(i, j):
        f, g = cells[i]['key'][0], cells[j]['key'][0]
        return f == g or (len(set(fixture['indices'][f]) & set(fixture['indices'][g])) == 2 and
                         any(link[0] == g for link in fixture['topology'][3*f:3*f+3]))

    for parts in segments.values():
        for i, _, lo, hi, _, _ in parts:
            for j, _, l, h, _, _ in parts:
                if i != j and max(lo, l) < min(hi, h) and source_neighbors(i, j):
                    adjacent[i].add(j)

    def clipped(i):
        return clip is not None and any(sum(p[k] * clip[k] for k in range(3)) +
            ref.D * clip[3] > 0 for p in cells[i]['world'])

    threshold = -1 if angle_deg < 0 else cos(radians(angle_deg)) - 1e-4
    selected, queue = {seed}, deque([seed])
    while queue:
        i = queue.popleft()
        for j in adjacent[i]:
            if j in selected or cells[j]['state'] != cells[seed]['state'] or clipped(j):
                continue
            n, m = (normals[cells[k]['key'][0]] for k in (i, j))
            if min(1., max(0., ref.dot(n, m))) >= threshold:
                selected.add(j)
                queue.append(j)
    boundary = []
    for parts in segments.values():
        cuts = sorted({v for _, _, lo, hi, _, _ in parts for v in (lo, hi)})
        for i, axis, lo, hi, a, b in parts:
            if i not in selected:
                continue
            for l, h in zip(cuts, cuts[1:]):
                # Physical adjacency, independent of whether the angle permits
                # directly crossing this edge. An alternate path may select both.
                if lo <= l < h <= hi and any(j in adjacent[i] and jl <= l < h <= jh
                        for j, _, jl, jh, _, _ in parts) and not any(j in selected and j in adjacent[i]
                        and jl <= l < h <= jh for j, _, jl, jh, _, _ in parts):
                    def point(t):
                        return tuple(a[k] + (b[k]-a[k]) * (t-a[axis]) //
                                     (b[axis]-a[axis]) for k in range(3))
                    boundary.append((point(l), point(h)))
    return {cells[i]['key'] for i in selected}, ref.normalize(boundary)
