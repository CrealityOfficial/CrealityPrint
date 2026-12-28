"""Independent, deliberately small CPU oracle. Never called by the GPU candidate.

Enumerates leaves for verification and joins positive-length world-space edge
intervals using exact integer geometry. It does not implement the shader's
Page-neighbor DFS or use its selected IDs/contours to construct expectations.
"""
from collections import defaultdict, deque
from math import gcd, sqrt

D = 65536
INVALID = 0xffffffff


def sub(a,b):
    return tuple(x-y for x,y in zip(a,b))


def cross(a,b):
    return (a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0])


def dot(a,b):
    return sum(x*y for x,y in zip(a,b))


def edge_key(a,b):
    delta = sub(b,a)
    scale = gcd(*delta)
    assert scale, 'degenerate fixture edge'
    direction = tuple(x//scale for x in delta)
    k = next(i for i,x in enumerate(direction) if x)
    if direction[k] < 0:
        direction = tuple(-x for x in direction)
    return (direction,cross(a,direction)), k, min(a[k],b[k]), max(a[k],b[k])


def normalize(edges):
    groups = defaultdict(list)
    for a,b in edges:
        key,_,lo,hi = edge_key(a,b)
        groups[key].append((lo,hi))
    output = []
    for key,parts in sorted(groups.items()):
        merged = []
        for lo,hi in sorted(parts):
            if merged and lo < merged[-1][1]:
                raise AssertionError('duplicated boundary coverage')
            if merged and lo == merged[-1][1]:
                merged[-1] = (merged[-1][0],hi)
            else:
                merged.append((lo,hi))
        output.append((key,tuple(merged)))
    return output


def children(t):
    # Barycentric matrix multiplication, including the rotated third child.
    weights = (((2,0,0),(1,1,0),(1,0,1)),
               ((1,1,0),(0,2,0),(0,1,1)),
               ((0,1,1),(0,0,2),(1,0,1)),
               ((1,1,0),(0,1,1),(1,0,1)))
    return [tuple(tuple(sum(w[i]*t[i][k] for i in range(3))//2 for k in range(2))
                  for w in tri) for tri in weights]


def world(fixture,facet,p):
    vs = [fixture['vertices'][v] for v in fixture['indices'][facet]]
    return tuple(vs[0][k]*(D-p[0]-p[1])+vs[1][k]*p[0]+vs[2][k]*p[1] for k in range(3))


def leaves(fixture):
    out = []
    def visit(f,node,path,depth,t):
        if node[1]&7 == 1:
            out.append({'key':(f,path,depth),'state':node[0], 'bary':t,
                        'world':tuple(world(fixture,f,p) for p in t)})
        else:
            page = fixture['pages'][node[2]]
            assert page[17] == node[3] and page[18]&7 == 3
            assert depth < 16
            for c,tri in enumerate(children(t)):
                visit(f,page[c*4:c*4+4],path+(c<<(2*depth)),depth+1,tri)
    for f,node in enumerate(fixture['roots']):
        visit(f,node,0,0,((0,0),(D,0),(0,D)))
    return out


def contains(t,p):
    signs = []
    for i in range(3):
        a,b = t[i],t[(i+1)%3]
        signs.append((b[0]-a[0])*(p[1]-a[1])-(b[1]-a[1])*(p[0]-a[0]))
    return min(signs) >= 0 or max(signs) <= 0


def component(fixture,seed,bary,clip=None,angle=-1):
    cells = leaves(fixture)
    hit = [i for i,c in enumerate(cells) if c['key'][0] == seed and
           contains(c['bary'],tuple(x*D for x in bary))]
    assert len(hit) == 1, 'oracle seeds must be strictly inside a leaf'
    groups = defaultdict(list)
    for i,c in enumerate(cells):
        for e in range(3):
            a,b = c['world'][e],c['world'][(e+1)%3]
            key,k,lo,hi = edge_key(a,b)
            groups[key].append((i,k,lo,hi,a,b))
    adjacent = defaultdict(set)
    def connected(i,j):
        f,g = cells[i]['key'][0],cells[j]['key'][0]
        if f == g:
            return True
        if len(set(fixture['indices'][f]) & set(fixture['indices'][g])) != 2:
            return False
        if angle < 0:
            return True
        normals = []
        for face in (f,g):
            a,b,c = (fixture['vertices'][v] for v in fixture['indices'][face])
            normals.append(cross(sub(b,a),sub(c,a)))
        n,m = normals
        return max(0,dot(n,m)/sqrt(dot(n,n)*dot(m,m))) >= angle
    for segments in groups.values():
        for i,_,lo,hi,_,_ in segments:
            for j,_,l,h,_,_ in segments:
                if i != j and max(lo,l) < min(hi,h) and connected(i,j):
                    adjacent[i].add(j)
    def clipped(i):
        return clip and any(sum(p[k]*clip[k] for k in range(3))+D*clip[3] > 0
                            for p in cells[i]['world'])
    assert not clipped(hit[0]), 'seed is clipped'
    chosen,queue = {hit[0]},deque(hit)
    while queue:
        for j in adjacent[queue.popleft()]:
            if j not in chosen and cells[j]['state'] == cells[hit[0]]['state'] and not clipped(j):
                chosen.add(j); queue.append(j)
    boundary = []
    for segments in groups.values():
        cuts = sorted({x for _,_,lo,hi,_,_ in segments for x in (lo,hi)})
        for i,k,lo,hi,a,b in segments:
            if i not in chosen:
                continue
            for l,h in zip(cuts,cuts[1:]):
                if lo <= l and h <= hi and not any(j in chosen and j in adjacent[i] and
                        jl <= l and h <= jh for j,_,jl,jh,_,_ in segments):
                    def point(x):
                        return tuple(a[q]+(b[q]-a[q])*(x-a[k])//(b[k]-a[k]) for q in range(3))
                    boundary.append((point(l),point(h)))
    return {cells[i]['key'] for i in chosen},normalize(boundary),boundary


def fixture(trees,fold=False):
    result = {'vertices':[(0,0,0),(2,0,0),(0,2,0),(2,2,2 if fold else 0),
                           (5,0,0),(7,0,0),(5,2,0)],
              'indices':[(0,1,2),(2,1,3),(4,5,6)],'roots':[],'pages':[]}
    def node(tree):
        if isinstance(tree,int):
            return [tree,1,INVALID,0]
        slot = len(result['pages']); result['pages'].append(None)
        result['pages'][slot] = sum((node(c) for c in tree),[]) + [0,1,3,0]
        return [0,3,slot,1]
    result['roots'] = [node(t) for t in trees]
    topology = [[INVALID,0] for _ in range(9)]
    topology[1],topology[3] = [1,4],[0,5]
    result['topology'] = topology
    return result
