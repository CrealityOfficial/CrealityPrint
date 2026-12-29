"""Independent, bounded direct traversal of immutable production compact sources.

No candidate graph, forest, labels or selection output participates in an answer.
Coordinates are exact source-facet barycentrics; topology supplies every seam.
The output is diagnostic evidence, never paint input or full-gate acceptance.
"""
from collections import deque
from dataclasses import dataclass
import hashlib
import json
from math import gcd
import mmap
from pathlib import Path
import struct
import time
import tracemalloc

D = 1 << 31
BAD = 0xffffffff
ROOT_TRIANGLE = ((0, 0), (D, 0), (0, D))


class DirectReferenceError(ValueError):
    pass


class InvalidSource(DirectReferenceError):
    pass


class UnsupportedRequest(DirectReferenceError):
    pass


class ReferenceLimitExceeded(DirectReferenceError):
    pass


class SourceChanged(InvalidSource):
    pass


@dataclass(frozen=True)
class Limits:
    memory_bytes: int = 512 * 1024 * 1024
    seconds: float = 600
    output_bytes: int = 2 * 1024 * 1024 * 1024

    def __post_init__(self):
        if not (0 < self.memory_bytes <= 512 * 1024 * 1024 and
                0 <= self.seconds <= 600 and
                0 < self.output_bytes <= 2 * 1024 * 1024 * 1024):
            raise ValueError('limits must stay inside the reference hard caps')


class _Budget:
    def __init__(self, limits):
        self.limits = limits
        self.started = time.monotonic()
        self.reserved = 0
        self.source_bytes = 0
        self.output_bytes = 0
        self.tracing_owned = not tracemalloc.is_tracing()
        if self.tracing_owned:
            tracemalloc.start()
        self.trace_base = tracemalloc.get_traced_memory()[0]
        # Temporary hashing/encoding buffers and the bounded depth-31 DFS stack.
        try:
            self.reserve(8 * 1024 * 1024)
        except BaseException:
            self.close()
            raise

    def check(self):
        if time.monotonic() - self.started >= self.limits.seconds:
            raise ReferenceLimitExceeded('reference deadline, including source load')
        traced = max(0, tracemalloc.get_traced_memory()[0] - self.trace_base)
        if (self.reserved > self.limits.memory_bytes or
                traced + self.source_bytes > self.limits.memory_bytes):
            raise ReferenceLimitExceeded('reference memory, including source mappings')

    def reserve(self, count, source=False):
        self.reserved += count
        if source:
            self.source_bytes += count
        self.check()

    def output(self, count):
        self.check()
        if self.output_bytes + count > self.limits.output_bytes:
            raise ReferenceLimitExceeded('reference output limit')
        self.output_bytes += count

    def close(self):
        if self.tracing_owned:
            tracemalloc.stop()


def _integer(value, name, maximum=BAD):
    if type(value) is not int or not 0 <= value <= maximum:
        raise InvalidSource('invalid ' + name)
    return value


def _key(key):
    if not isinstance(key, (list, tuple)) or len(key) != 4:
        raise InvalidSource('canonical key must have four words')
    root, lo, hi, depth = (_integer(v, 'key word') for v in key)
    if depth > 31 or (lo | (hi << 32)) >> (2 * depth):
        raise InvalidSource('canonical key depth/path')
    return root, lo, hi, depth


def _child_triangle(triangle, child):
    a, b, c = triangle
    ab, ac, bc = (tuple((x + y) // 2 for x, y in zip(p, q))
                  for p, q in ((a, b), (a, c), (b, c)))
    return ((a, ab, ac), (ab, b, bc), (bc, c, ac), (ab, bc, ac))[child]


def canonical_triangle(key):
    root, lo, hi, depth = _key(key)
    path = lo | (hi << 32)
    triangle = ROOT_TRIANGLE
    for level in range(depth):
        triangle = _child_triangle(triangle, (path >> (2 * level)) & 3)
    return triangle


def canonical_order(key):
    root, lo, hi, depth = _key(key)
    path = lo | (hi << 32)
    return root, tuple(-((path >> (2 * level)) & 3) for level in range(depth))


def _line(a, b):
    aa, bb = a[1] - b[1], b[0] - a[0]
    cc = -(aa * a[0] + bb * a[1])
    scale = gcd(gcd(abs(aa), abs(bb)), abs(cc))
    if not scale:
        raise InvalidSource('degenerate edge')
    aa, bb, cc = aa // scale, bb // scale, cc // scale
    if aa < 0 or (aa == 0 and bb < 0):
        aa, bb, cc = -aa, -bb, -cc
    return aa, bb, cc


def _segment_record(root, a, b, other_root):
    aa, bb, cc = _line(a, b)
    axis = 0 if a[0] != b[0] else 1
    return root, aa, bb, cc, axis, min(a[axis], b[axis]), max(a[axis], b[axis]), other_root


def _normalize_segments(records, budget=None):
    # A line sweep retains coverage multiplicity, including coincident surfaces.
    records.sort(key=lambda row: (row[:5], row[7], row[5], row[6]))
    result = []
    at = 0
    while at < len(records):
        if budget:
            budget.check()
        identity = records[at][:5] + (records[at][7],)
        events = []
        while at < len(records) and records[at][:5] + (records[at][7],) == identity:
            lo, hi = records[at][5:7]
            if not lo < hi:
                raise InvalidSource('nonpositive boundary interval')
            events.extend(((lo, 1), (hi, -1)))
            at += 1
        events.sort()
        levels, index = [], 0
        while index < len(events):
            if budget:
                budget.check()
            position = events[index][0]
            delta = 0
            while index < len(events) and events[index][0] == position:
                delta += events[index][1]
                index += 1
            if delta > 0:
                levels.extend([position] * delta)
            else:
                for _ in range(-delta):
                    result.append(identity[:5] + (levels.pop(), position, identity[5]))
    result.sort()
    return result


def normalize_boundary_records(logical_records):
    """Normalize candidate logical records without using them to make an answer.

    Input words: root,pathLo,pathHi,depth,edge,t0,t1,otherRoot. Output records:
    selectedRoot,A,B,C,axis,lo,hi,otherRoot, with primitive Ax+By+C=0, sign positive,
    axis=0 for x intervals (1 for vertical-line y intervals). Units are D.
    """
    segments = []
    for record in logical_records:
        if len(record) != 8:
            raise InvalidSource('logical boundary must have eight words')
        root, lo, hi, depth, edge, t0, t1, other = record
        _integer(other, 'other root')
        if type(edge) is not int or not 0 <= edge < 3 or not 0 <= t0 < t1 <= D:
            raise InvalidSource('logical boundary edge/interval')
        triangle = canonical_triangle((root, lo, hi, depth))
        a, b = triangle[edge], triangle[(edge + 1) % 3]
        def point(t):
            numerators = [a[k] * D + (b[k] - a[k]) * t for k in range(2)]
            if any(n % D for n in numerators):
                raise InvalidSource('logical boundary endpoint outside exact dyadic grid')
            return tuple(n // D for n in numerators)
        segments.append(_segment_record(root, point(t0), point(t1), other))
    return _normalize_segments(segments)


class SourceSnapshot:
    """Read-only mapped production source, sparse group summaries and no leaf graph."""
    def __init__(self, manifest_path, limits=None, _budget=None):
        self.path = Path(manifest_path).resolve()
        self.budget = _budget or _Budget(limits or Limits())
        self.owns_budget = _budget is None
        self.handles, self.maps, self.paths, self.stamps = {}, {}, {}, {}
        self.mixed, self.summary = {}, {}
        try:
            self.budget.check()
            if self.path.stat().st_size > 1024 * 1024:
                raise InvalidSource('snapshot manifest too large')
            self.manifest_bytes = self.path.read_bytes()
            self.manifest = json.loads(self.manifest_bytes)
            m = self.manifest
            if m.get('schema') != 'gpu_fill_component_source_v1':
                raise InvalidSource('snapshot schema')
            self.facets = _integer(m.get('source_facets'), 'source facet count')
            self.groups = _integer(m.get('group_count'), 'group count', 0x7fffffff)
            self.mixed_count = _integer(m.get('mixed_count'), 'mixed count')
            _integer(m.get('annotation_token'), 'annotation token', (1 << 64) - 1)
            if not isinstance(m.get('source_identity'), (str, list, dict)) or not m['source_identity']:
                raise InvalidSource('source identity')
            if m.get('material') != 4 or m.get('mode') != 'same_color' or m.get('clip') != 'inactive':
                raise UnsupportedRequest('reference supports material 4, same_color, inactive clip only')
            self.seed = _key(m.get('seed'))
            if self.seed[0] >= self.facets:
                raise InvalidSource('seed root outside source')
            expected = dict(labels=self.facets, mixed_roots=self.mixed_count * 8,
                            groups=self.groups * 16, topology=self.facets * 24)
            for name, size in expected.items():
                self.budget.check()
                descriptor = m.get('files', {}).get(name)
                if not isinstance(descriptor, dict) or descriptor.get('bytes') != size:
                    raise InvalidSource(name + ' byte count')
                if not isinstance(descriptor.get('path'), str):
                    raise InvalidSource(name + ' path')
                path = (self.path.parent / descriptor['path']).resolve()
                handle = path.open('rb')
                self.handles[name], self.paths[name] = handle, path
                stat = path.stat()
                if stat.st_size != size:
                    raise InvalidSource(name + ' file size')
                self.stamps[name] = (stat.st_size, stat.st_mtime_ns, stat.st_dev, stat.st_ino)
                self.budget.reserve(size, source=True)
                self.maps[name] = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) if size else b''
                if self._hash(name) != descriptor.get('sha256'):
                    raise SourceChanged(name + ' source hash mismatch')
            for index in range(self.mixed_count):
                self.budget.check()
                root, token = struct.unpack_from('<II', self.maps['mixed_roots'], index * 8)
                if root >= self.facets or root in self.mixed:
                    raise InvalidSource('mixed root outside source or duplicated')
                self.budget.reserve(256)
                self.mixed[root] = token
        except BaseException:
            self.close()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    def close(self):
        for value in self.maps.values():
            if isinstance(value, mmap.mmap):
                value.close()
        self.maps.clear()
        for handle in self.handles.values():
            handle.close()
        self.handles.clear()
        if self.owns_budget:
            self.budget.close()

    def _hash(self, name):
        digest = hashlib.sha256()
        source = self.maps[name]
        for offset in range(0, len(source), 1024 * 1024):
            self.budget.check()
            digest.update(source[offset:offset + 1024 * 1024])
        return digest.hexdigest()

    def validate_unchanged(self):
        self.budget.check()
        if (self.path.stat().st_size != len(self.manifest_bytes) or
                self.path.read_bytes() != self.manifest_bytes):
            raise SourceChanged('source manifest changed during query')
        for name, path in self.paths.items():
            stat = path.stat()
            if ((stat.st_size, stat.st_mtime_ns, stat.st_dev, stat.st_ino) != self.stamps[name] or
                    self._hash(name) != self.manifest['files'][name]['sha256']):
                raise SourceChanged(name + ' source changed during query')

    def root_token(self, root):
        self.budget.check()
        if not 0 <= root < self.facets:
            raise InvalidSource('missing source root')
        label = self.maps['labels'][root]
        if label <= 64:
            return label
        if label != 255 or root not in self.mixed:
            raise InvalidSource('missing or malformed mixed source root')
        return self.mixed[root]

    def children(self, token):
        group = token & 0x7fffffff
        if not token & 0x80000000 or group >= self.groups:
            raise InvalidSource('malformed or missing group token')
        return struct.unpack_from('<4I', self.maps['groups'], group * 16)

    def canonical(self, token, depth=0, active=None):
        self.budget.check()
        if depth > 31:
            raise InvalidSource('group depth exceeds 31')
        if token <= 64:
            return token, 0
        group = token & 0x7fffffff
        if not token & 0x80000000 or group >= self.groups:
            raise InvalidSource('malformed or missing group token')
        active = set() if active is None else active
        if group in active:
            raise InvalidSource('group cycle')
        if group in self.summary:
            value, height = self.summary[group]
        else:
            active.add(group)
            children = [self.canonical(child, depth + 1, active) for child in self.children(token)]
            active.remove(group)
            height = max(child[1] for child in children) + 1
            state = children[0][0]
            value = state if state is not None and all(child[0] == state for child in children) else None
            self.budget.reserve(320)
            self.summary[group] = value, height
        if height + depth > 31:
            raise InvalidSource('group depth exceeds 31')
        return value, height

    def seed_state(self):
        root, lo, hi, depth = self.seed
        token = self.root_token(root)
        path = lo | (hi << 32)
        for level in range(depth):
            state, _ = self.canonical(token, level)
            if state is not None:
                raise InvalidSource('seed is not a canonical leaf')
            token = self.children(token)[(path >> (2 * level)) & 3]
        state, _ = self.canonical(token, depth)
        if state != 4:
            raise InvalidSource('seed is not a canonical material-4 leaf')
        return state

    def topology(self, root, edge):
        self.budget.check()
        neighbor, metadata = struct.unpack_from('<II', self.maps['topology'], (3 * root + edge) * 8)
        target_edge, flip, flags = metadata & 255, bool(metadata & 256), metadata >> 16
        if metadata & 0xfe00:
            raise InvalidSource('unsupported topology metadata')
        if flags == 1 and neighbor == BAD and target_edge == 255:
            return None
        if flags not in (2, 2 | 32) or neighbor >= self.facets or target_edge >= 3 or neighbor == root:
            raise InvalidSource('unsupported or missing traversed topology')
        peer, peer_metadata = struct.unpack_from('<II', self.maps['topology'], (3 * neighbor + target_edge) * 8)
        if (peer != root or (peer_metadata & 255) != edge or bool(peer_metadata & 256) != flip or
                peer_metadata >> 16 not in (2, 2 | 32) or peer_metadata & 0xfe00):
            raise InvalidSource('missing reciprocal topology')
        return neighbor, target_edge, flip

    def touching(self, root, a, b, opposite_sign=None):
        """Yield only canonical leaves with a positive edge overlap, lazily."""
        aa, bb, cc = _line(a, b)
        axis = 0 if a[0] != b[0] else 1
        lo, hi = sorted((a[axis], b[axis]))
        token = self.root_token(root)
        stack = [(token, 0, 0, ROOT_TRIANGLE)]
        while stack:
            self.budget.check()
            token, path, depth, triangle = stack.pop()
            signs = [aa * p[0] + bb * p[1] + cc for p in triangle]
            if min(signs) > 0 or max(signs) < 0:
                continue
            if opposite_sign is not None and ((opposite_sign > 0 and min(signs) >= 0) or
                                               (opposite_sign < 0 and max(signs) <= 0)):
                continue
            if max(p[axis] for p in triangle) <= lo or min(p[axis] for p in triangle) >= hi:
                continue
            state, _ = self.canonical(token, depth)
            if state is None:
                for child, value in enumerate(self.children(token)):
                    stack.append((value, path | (child << (2 * depth)), depth + 1,
                                  _child_triangle(triangle, child)))
                continue
            for edge in range(3):
                x, y = triangle[edge], triangle[(edge + 1) % 3]
                if aa * x[0] + bb * x[1] + cc or aa * y[0] + bb * y[1] + cc:
                    continue
                lower, upper = max(lo, min(x[axis], y[axis])), min(hi, max(x[axis], y[axis]))
                if lower < upper:
                    yield (root, path & BAD, path >> 32, depth), state, axis, lower, upper


def _root_edge(a, b):
    if a[1] == b[1] == 0:
        return 0
    if a[0] + a[1] == b[0] + b[1] == D:
        return 1
    if a[0] == b[0] == 0:
        return 2
    return None


def _parameter(edge, point):
    return point[0] if edge == 0 else point[1] if edge == 1 else D - point[1]


def _edge_point(edge, parameter):
    return (parameter, 0) if edge == 0 else (D - parameter, parameter) if edge == 1 else (0, D - parameter)


def _point_at_axis(a, b, axis, value):
    denominator = b[axis] - a[axis]
    numerators = [a[k] * denominator + (b[k] - a[k]) * (value - a[axis]) for k in range(2)]
    if any(n % denominator for n in numerators):
        raise InvalidSource('nonintegral contact endpoint')
    return tuple(n // denominator for n in numerators)


def _component(source):
    budget = source.budget
    source.seed_state()
    budget.reserve(1024)
    selected, frontier, boundary = {source.seed}, deque([source.seed]), []
    while frontier:
        budget.check()
        key = frontier.popleft()
        triangle = canonical_triangle(key)
        for edge in range(3):
            a, b = triangle[edge], triangle[(edge + 1) % 3]
            root_edge = _root_edge(a, b)
            target, mapped, flip, target_edge = key[0], False, False, None
            if root_edge is not None:
                link = source.topology(key[0], root_edge)
                if link is None:
                    continue
                target, target_edge, flip = link
                parameters = [_parameter(root_edge, point) for point in (a, b)]
                a, b = [_edge_point(target_edge, D - value if flip else value) for value in parameters]
                mapped = True
                opposite = None
            else:
                aa, bb, cc = _line(a, b)
                interior = triangle[(edge + 2) % 3]
                opposite = aa * interior[0] + bb * interior[1] + cc
            coverage = []
            try:
                for other, state, axis, lo, hi in source.touching(target, a, b, opposite):
                    budget.reserve(256)
                    coverage.append((lo, hi))
                    if state == 4:
                        if other not in selected:
                            # Includes set/deque objects, final member sort keys and slack.
                            budget.reserve(1024)
                            selected.add(other)
                            frontier.append(other)
                    else:
                        x, y = (_point_at_axis(a, b, axis, value) for value in (lo, hi))
                        if mapped:
                            parameters = [_parameter(target_edge, point) for point in (x, y)]
                            x, y = [_edge_point(root_edge, D - value if flip else value) for value in parameters]
                        # Covers raw records, sweep events, sorted output and sort workspace.
                        budget.reserve(1536)
                        boundary.append(_segment_record(key[0], x, y, target))
                axis = 0 if a[0] != b[0] else 1
                expected_lo, expected_hi = sorted((a[axis], b[axis]))
                cursor = expected_lo
                for lo, hi in sorted(coverage):
                    if lo != cursor:
                        raise InvalidSource('missing or duplicate physical contact coverage')
                    cursor = hi
                if cursor != expected_hi:
                    raise InvalidSource('incomplete physical contact coverage')
            finally:
                # Contact scratch is bounded by this edge, not the whole component.
                budget.reserved -= len(coverage) * 256
    budget.check()
    members = sorted(selected, key=canonical_order)
    normalized = _normalize_segments(boundary, budget)
    return members, normalized


def _write_stream(path, records, budget):
    digest = hashlib.sha256()
    count = 0
    with path.open('xb') as handle:
        for record in records:
            line = (json.dumps(record, separators=(',', ':')) + '\n').encode('ascii')
            budget.output(len(line))
            handle.write(line)
            digest.update(line)
            count += 1
    return count, digest.hexdigest()


def query_manifest(manifest_path, output_directory, limits=None):
    """Write complete sorted streams or an explicitly unverified failure report."""
    output = Path(output_directory).resolve()
    output.mkdir(parents=True, exist_ok=False)
    report = dict(status='unverified', complete=False, acceptance_complete=False)
    budget = None
    try:
        budget = _Budget(limits or Limits())
        with SourceSnapshot(manifest_path, _budget=budget) as source:
            members, boundary = _component(source)
            members_partial, boundary_partial = output / 'members.jsonl.partial', output / 'boundary.jsonl.partial'
            member_count, member_hash = _write_stream(members_partial, members, budget)
            boundary_count, boundary_hash = _write_stream(boundary_partial, boundary, budget)
            source.validate_unchanged()
            budget.check()
            members_path, boundary_path = output / 'members.jsonl', output / 'boundary.jsonl'
            members_partial.rename(members_path)
            boundary_partial.rename(boundary_path)
            report.update(status='verified_direct_reference', complete=True,
                members_path=str(members_path), boundary_path=str(boundary_path),
                member_count=member_count, boundary_count=boundary_count,
                members_sha256=member_hash, boundary_sha256=boundary_hash,
                source_manifest_sha256=hashlib.sha256(source.manifest_bytes).hexdigest(),
                reference_code_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                source_identity=source.manifest['source_identity'], annotation_token=source.manifest['annotation_token'],
                seed=list(source.seed), material=4, mode='same_color', clip='inactive',
                elapsed_seconds=time.monotonic() - budget.started,
                source_reserved_bytes=budget.source_bytes, conservative_reserved_bytes=budget.reserved,
                output_bytes=budget.output_bytes)
        return report
    except BaseException as error:
        report.update(error=str(error), error_type=type(error).__name__)
        raise
    finally:
        if budget:
            budget.close()
        (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


def main():
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(query_manifest(args.source, args.output)))


if __name__ == '__main__':
    main()
