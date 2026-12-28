"""CPU feasibility model of the exact weighted region index (not GUI code)."""
from dataclasses import dataclass
from collections import defaultdict
from math import cos, radians, sqrt, gcd, isfinite
import time

import reference as ref


@dataclass
class Result:
    selected: set
    boundary: list
    work: dict


class RegionIndex:
    def __init__(self, fixture, block_roots=64, budget=32*1024*1024):
        self.fixture = fixture
        if block_roots < 1:
            raise ValueError('block size')
        self.block_roots, self.budget = block_roots, budget
        self.cells = ref.leaves(fixture)
        if len(self.cells) * 128 > budget:
            raise ValueError('index budget')
        self.by_key = {c['key']: i for i, c in enumerate(self.cells)}
        supplied_weights = fixture.get('edge_weights')
        predicates = {tuple(sorted((a, b))): weight for a, b, weight in supplied_weights} if supplied_weights is not None else None
        if predicates is not None and any(not isfinite(w) or not 0 <= w <= 1 for w in predicates.values()):
            raise ValueError('source edge weight')
        self.normals = []
        source_edges = defaultdict(list)
        for f, ids in enumerate(fixture['indices']):
            a, b, c = (fixture['vertices'][v] for v in ids)
            normal = ref.cross(ref.sub(b, a), ref.sub(c, a))
            length = sqrt(ref.dot(normal, normal))
            if not length or not isfinite(length):
                raise ValueError('degenerate normal')
            self.normals.append(tuple(x/length for x in normal))
            for e in range(3):
                source_edges[tuple(sorted((ids[e], ids[(e+1) % 3])))].append((f, e))
        if any(len(owners) > 2 for owners in source_edges.values()):
            raise ValueError('nonmanifold source')
        topology = fixture.get('topology', [])
        if len(topology) != len(fixture['indices'])*3:
            raise ValueError('missing source topology')
        for owners in source_edges.values():
            for f, e in owners:
                expected = [ref.INVALID, 0]
                if len(owners) == 2:
                    g, edge = next(pair for pair in owners if pair != (f, e))
                    flip = fixture['indices'][f][e] == fixture['indices'][g][(edge+1)%3]
                    expected = [g, edge | (4 if flip else 0)]
                if list(topology[f*3+e]) != expected:
                    raise ValueError('unsupported nonreciprocal/mismatched source topology')
        # Candidate topology uses logical barycentric/source-edge intervals,
        # unlike the independent oracle's world-space collinear segment join.
        groups = defaultdict(list)
        for i, cell in enumerate(self.cells):
            root = cell['key'][0]
            for e in range(3):
                a, b = cell['bary'][e], cell['bary'][(e+1) % 3]
                wa, wb = (ref.D-a[0]-a[1], *a), (ref.D-b[0]-b[1], *b)
                zero = next((k for k in range(3) if wa[k] == wb[k] == 0), None)
                if zero is not None:
                    corners = [k for k in range(3) if k != zero]
                    ids = fixture['indices'][root]
                    left, right = sorted((ids[k] for k in corners))
                    axis = next(k for k in corners if ids[k] == right)
                    key, ta, tb = ('source', left, right), wa[axis], wb[axis]
                else:
                    dx, dy = b[0]-a[0], b[1]-a[1]
                    scale = gcd(dx, dy)
                    dx, dy = dx//scale, dy//scale
                    if dx < 0 or (dx == 0 and dy < 0):
                        dx, dy = -dx, -dy
                    axis = 0 if dx else 1
                    key = ('root', root, dx, dy, a[0]*dy-a[1]*dx)
                    ta, tb = a[axis], b[axis]
                groups[key].append((min(ta, tb), max(ta, tb), i, ta, tb,
                                    cell['world'][e], cell['world'][(e+1) % 3]))
        self.segments, weights = [], {}
        for parts in groups.values():
            cuts = sorted({p[k] for p in parts for k in (0, 1)})
            for lo, hi in zip(cuts, cuts[1:]):
                touching = [p for p in parts if p[0] <= lo < hi <= p[1]]
                if not touching:
                    continue
                owners = sorted({p[2] for p in touching})
                if len(owners) > 2:
                    raise ValueError('nonmanifold leaf')
                p = touching[0]
                def point(t):
                    return tuple(p[5][k] + (p[6][k]-p[5][k])*(t-p[3])//(p[4]-p[3])
                                 for k in range(3))
                self.segments.append((owners, point(lo), point(hi)))
                if len(owners) == 2:
                    i, j = owners
                    ni, nj = (self.normals[self.cells[k]['key'][0]] for k in (i, j))
                    f, g = self.cells[i]['key'][0], self.cells[j]['key'][0]
                    if predicates is not None and f != g:
                        if tuple(sorted((f, g))) not in predicates:
                            raise ValueError('missing production edge predicate')
                        weights[i, j] = predicates[tuple(sorted((f, g)))]
                    else:
                        weights[i, j] = min(1., max(0., ref.dot(ni, nj)))
        self.edges = [(i, j, weight) for (i, j), weight in weights.items()]
        if len(self.cells)*128 + len(self.segments)*64 + len(self.edges)*16 > budget:
            raise ValueError('index budget')
        self.cached_key, self.cached_view = object(), None

    def view(self, seed_key, clip=None):
        seed = self.by_key[seed_key]
        clipped = [clip is not None and any(sum(v[k]*clip[k] for k in range(3)) +
                   ref.D*clip[3] > 0 for v in c['world']) for c in self.cells]
        key = (tuple(clip) if clip is not None else None, seed if clipped[seed] else None)
        if key == self.cached_key:
            return self.cached_view, True
        begin = time.perf_counter()
        allowed = [not c or i == seed for i, c in enumerate(clipped)]
        uf = Union(len(self.cells))
        for i, j, _ in self.edges:
            if allowed[i] and allowed[j] and self.cells[i]['state'] == self.cells[j]['state'] and \
                    self.cells[i]['key'][0] == self.cells[j]['key'][0]:
                uf.join(i, j)
        roots, regions, mapping = {}, [], [-1]*len(self.cells)
        for i, cell in enumerate(self.cells):
            if allowed[i]:
                root = uf.find(i)
                if root not in roots:
                    roots[root] = len(regions)
                    regions.append([])
                mapping[i] = roots[root]
                regions[mapping[i]].append(i)
        links = {}
        for i, j, weight in self.edges:
            a, b = mapping[i], mapping[j]
            if a >= 0 and b >= 0 and a != b and self.cells[i]['state'] == self.cells[j]['state']:
                pair = tuple(sorted((a, b)))
                links[pair] = max(links.get(pair, -1), weight)
        blocks = [self.cells[members[0]]['key'][0] // self.block_roots for members in regions]
        # A maximum spanning forest within each block preserves every threshold
        # connectivity. External links remain; the second forest composes them.
        local = Union(len(regions))
        forest = []
        for (a, b), weight in sorted(links.items(), key=lambda p: -p[1]):
            if blocks[a] != blocks[b] or local.join(a, b):
                forest.append((a, b, weight))
        tree = MergeTree(len(regions), forest)
        view = dict(regions=regions, mapping=mapping, tree=tree, links=forest,
                    prepare_ms=(time.perf_counter()-begin)*1000, clipped=clipped)
        if tree.serialized_bytes() + len(self.segments)*32 + len(self.cells)*16 > self.budget:
            raise ValueError('hierarchy budget')
        self.cached_key, self.cached_view = key, view
        return view, False

    def query(self, seed_key, angle_deg=-1, clip=None, *, threshold=None):
        if not isfinite(angle_deg) or angle_deg > 90 or (clip is not None and
                (len(clip) != 4 or not all(isfinite(v) for v in clip))):
            raise ValueError('query parameters')
        begin = time.perf_counter()
        view, hit = self.view(seed_key, clip)
        seed_region = view['mapping'][self.by_key[seed_key]]
        threshold = (-1 if angle_deg < 0 else cos(radians(angle_deg))-1e-4) if threshold is None else threshold
        if not isfinite(threshold):
            raise ValueError('query threshold')
        chosen_regions = view['tree'].component(seed_region, threshold)
        selected = {i for r in chosen_regions for i in view['regions'][r]}
        edges = [(a, b) for owners, a, b in self.segments if len(owners) == 2 and sum(i in selected for i in owners) == 1]
        return Result({self.cells[i]['key'] for i in selected}, ref.normalize(edges),
                      dict(regions=len(view['regions']), leaves=len(self.cells),
                           forest_edges=len(view['links']), cache_hit=hit,
                           prepare_ms=0 if hit else view['prepare_ms'],
                           query_ms=(time.perf_counter()-begin)*1000))


class Union:
    def __init__(self, n):
        self.parents = list(range(n))

    def find(self, i):
        while self.parents[i] != i:
            self.parents[i] = self.parents[self.parents[i]]
            i = self.parents[i]
        return i

    def join(self, a, b):
        a, b = self.find(a), self.find(b)
        if a == b:
            return False
        self.parents[b] = a
        return True


class MergeTree:
    def __init__(self, n, links):
        uf = Union(n)
        tops = list(range(n))
        self.parents = list(range(n))
        self.weights = [2.]*n
        self.children = [None]*n
        for a, b, weight in sorted(links, key=lambda edge: -edge[2]):
            a, b = uf.find(a), uf.find(b)
            if a == b:
                continue
            node = len(self.parents)
            self.parents[tops[a]] = self.parents[tops[b]] = node
            self.parents.append(node)
            self.weights.append(weight)
            self.children.append((tops[a], tops[b]))
            uf.parents[b] = a
            tops[a] = node
        self.order, self.intervals = [], [(0, 0)]*len(self.parents)
        for root in (i for i, p in enumerate(self.parents) if i == p):
            stack = [(root, False)]
            while stack:
                node, post = stack.pop()
                if self.children[node] is None:
                    self.intervals[node] = (len(self.order), len(self.order)+1)
                    self.order.append(node)
                elif post:
                    a, b = self.children[node]
                    self.intervals[node] = (self.intervals[a][0], self.intervals[b][1])
                else:
                    a, b = self.children[node]
                    stack.extend([(node, True), (b, False), (a, False)])
        self.jumps = [self.parents]
        for _ in range(max(0, len(self.parents).bit_length()-1)):
            last = self.jumps[-1]
            self.jumps.append([last[last[i]] for i in range(len(last))])

    def component(self, leaf, threshold):
        node = leaf
        for jumps in reversed(self.jumps):
            ancestor = jumps[node]
            if self.weights[ancestor] >= threshold:
                node = ancestor
        lo, hi = self.intervals[node]
        return self.order[lo:hi]

    def serialized_bytes(self):
        return len(self.parents)*(16+len(self.jumps)*4)
