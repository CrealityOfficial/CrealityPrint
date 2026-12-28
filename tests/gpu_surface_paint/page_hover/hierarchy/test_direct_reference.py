"""Real compact snapshot regressions for the independent component reference."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import tracemalloc
import unittest

try:
    from hierarchy import direct_reference as direct
except ImportError:
    direct = None

D = 1 << 31
BAD = 0xffffffff


def snapshot(directory, trees, links=(), seed=(0, 0, 0, 0), mixed_reverse=False):
    directory = Path(directory)
    groups, mixed, labels = [], [], []
    def token(tree):
        if isinstance(tree, int):
            return tree
        index = len(groups)
        groups.append(None)
        groups[index] = [token(value) for value in tree]
        return 0x80000000 | index
    for root, tree in enumerate(trees):
        value = token(tree)
        labels.append(value if value <= 64 else 255)
        if value > 64:
            mixed.append((root, value))
    if mixed_reverse:
        mixed.reverse()
    topology = [[BAD, 255 | (1 << 16)] for _ in range(3 * len(trees))]
    for root, edge, neighbor, neighbor_edge, flip in links:
        topology[3 * root + edge] = [neighbor, neighbor_edge | (int(flip) << 8) | (2 << 16)]
        topology[3 * neighbor + neighbor_edge] = [root, edge | (int(flip) << 8) | (2 << 16)]
    blobs = {'labels': bytes(labels), 'mixed_roots': b''.join(struct.pack('<II', *v) for v in mixed),
             'groups': b''.join(struct.pack('<4I', *v) for v in groups),
             'topology': b''.join(struct.pack('<II', *v) for v in topology)}
    manifest = dict(schema='gpu_fill_component_source_v1', source_facets=len(trees),
        group_count=len(groups), mixed_count=len(mixed), annotation_token=17,
        source_identity='fixture-production-compact', seed=list(seed), material=4,
        mode='same_color', clip='inactive', files={})
    for name, blob in blobs.items():
        path = directory / (name + '.bin')
        path.write_bytes(blob)
        manifest['files'][name] = dict(path=path.name, bytes=len(blob), sha256=hashlib.sha256(blob).hexdigest())
    path = directory / 'source.json'
    path.write_text(json.dumps(manifest))
    return path


def rewrite_manifest(path, mutate):
    value = json.loads(path.read_text())
    mutate(value)
    path.write_text(json.dumps(value))


def replace_blob(path, name, blob):
    value = json.loads(path.read_text())
    (path.parent / value['files'][name]['path']).write_bytes(blob)
    value['files'][name].update(bytes=len(blob), sha256=hashlib.sha256(blob).hexdigest())
    path.write_text(json.dumps(value))


class DirectReferenceTests(unittest.TestCase):
    def setUp(self):
        self.assertIsNotNone(direct, 'independent direct reference is not implemented')
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)

    def run_snapshot(self, trees, **kwargs):
        manifest = snapshot(self.directory, trees, **kwargs)
        report = direct.query_manifest(manifest, self.directory / 'answer')
        members = [tuple(json.loads(line)) for line in Path(report['members_path']).read_text().splitlines()]
        boundary = [tuple(json.loads(line)) for line in Path(report['boundary_path']).read_text().splitlines()]
        self.assertTrue(report['complete'])
        self.assertEqual(report['status'], 'verified_direct_reference')
        return members, boundary

    def test_open_root_has_no_material_contour(self):
        members, boundary = self.run_snapshot([4])
        self.assertEqual(members, [(0, 0, 0, 0)])
        self.assertEqual(boundary, [])

    def test_internal_island_does_not_select_disconnected_same_color(self):
        members, boundary = self.run_snapshot([[4, 4, 4, 2]], seed=(0, 0, 0, 1))
        self.assertEqual(members, [(0, 0, 0, 1)])
        self.assertEqual(boundary, [(0, 1, 1, -D//2, 0, 0, D//2, 0)])

    def test_center_reaches_corners_and_uniform_subtree_folds(self):
        members, boundary = self.run_snapshot([[[4, 4, 4, 4], 4, 2, 4]], seed=(0, 3, 0, 1))
        self.assertEqual(members, [(0, 3, 0, 1), (0, 1, 0, 1), (0, 0, 0, 1)])
        self.assertEqual(len(boundary), 1)

    def test_mixed_depth_reversed_neighbor_and_unordered_mixed_records(self):
        members, boundary = self.run_snapshot([[4, 2, 4, 4], [4, 4, [2, 4, 4, 4], 4]],
            links=[(0, 2, 1, 0, True)], mixed_reverse=True, seed=(0, 0, 0, 1))
        self.assertIn((1, 0, 0, 1), members)
        self.assertIn((1, 2 | (1 << 2), 0, 2), members)
        self.assertEqual(len(members), 9)
        self.assertTrue(boundary)

    def test_alternate_root_path_selects_both_sides_without_seam(self):
        members, boundary = self.run_snapshot([4, 4, 4],
            links=[(0, 0, 1, 0, True), (0, 1, 2, 0, False), (1, 1, 2, 1, True)])
        self.assertEqual(members, [(0, 0, 0, 0), (1, 0, 0, 0), (2, 0, 0, 0)])
        self.assertEqual(boundary, [])

    def test_disconnected_coincident_surface_identity_and_multiplicity(self):
        members, boundary = self.run_snapshot([[4, 2, 2, 2], [4, 2, 2, 2]], seed=(0, 0, 0, 1))
        self.assertEqual(members, [(0, 0, 0, 1)])
        logical = [(0, 0, 0, 1, 1, 0, D, 0), (1, 0, 0, 1, 1, 0, D, 1)]
        normalized = direct.normalize_boundary_records(logical)
        self.assertEqual({r[0] for r in normalized}, {0, 1})
        self.assertEqual(len(direct.normalize_boundary_records(logical + logical)), 4)

    def test_nested_boundary_multiplicity_does_not_amplify_output(self):
        logical = [(0, 0, 0, 0, 0, offset, D - offset, 1)
                   for offset in range(20)]
        normalized = direct.normalize_boundary_records(logical)
        self.assertEqual(len(normalized), len(logical))
        self.assertEqual(normalized, [(0, 0, 1, 0, 0, offset, D - offset, 1)
                                      for offset in range(20)])

    def test_boundary_retains_neighbor_identity_and_neighbor_partition(self):
        first = (0, 0, 0, 0, 0, 0, D // 2, 1)
        second = (0, 0, 0, 0, 0, D // 2, D, 2)
        wrong = first[:-1] + (999,)
        self.assertNotEqual(direct.normalize_boundary_records([first]),
                            direct.normalize_boundary_records([wrong]))
        self.assertEqual(direct.normalize_boundary_records([first, second]),
                         [(0, 0, 1, 0, 0, 0, D // 2, 1),
                          (0, 0, 1, 0, 0, D // 2, D, 2)])

    def test_external_different_color_uses_selected_root_coordinates(self):
        members, boundary = self.run_snapshot([4, 2], links=[(0, 1, 1, 2, True)])
        self.assertEqual(members, [(0, 0, 0, 0)])
        self.assertEqual(boundary, [(0, 1, 1, -D, 0, 0, D, 1)])

    def test_cyclic_group_rejected(self):
        path = snapshot(self.directory, [[4, 2, 2, 2]])
        replace_blob(path, 'groups', struct.pack('<4I', 0x80000000, 2, 2, 2))
        with self.assertRaisesRegex(direct.InvalidSource, 'cycle'):
            direct.query_manifest(path, self.directory / 'answer')

    def test_out_of_range_group_and_wrong_mode_rejected(self):
        path = snapshot(self.directory, [[4, 2, 2, 2]])
        replace_blob(path, 'groups', struct.pack('<4I', 0x80000001, 2, 2, 2))
        with self.assertRaisesRegex(direct.InvalidSource, 'group token'):
            direct.query_manifest(path, self.directory / 'missing-group')
        path = snapshot(self.directory, [4])
        rewrite_manifest(path, lambda value: value.update(mode='angle'))
        with self.assertRaises(direct.UnsupportedRequest):
            direct.query_manifest(path, self.directory / 'wrong-mode')

    def test_depth31_high_path_word_and_rotated_child_geometry(self):
        tree, path = 4, 0
        for level in range(31):
            tree = [2, 2, tree, 2]
            path |= 2 << (2 * level)
        members, boundary = self.run_snapshot([tree], seed=(0, path & BAD, path >> 32, 31))
        self.assertEqual(members, [(0, path & BAD, path >> 32, 31)])
        # Child 2 rotates its local corners; repeated 2 is not a fixed root corner.
        self.assertEqual(direct.canonical_triangle(members[0]),
                         ((306783379, 1227133513), (306783378, 1227133514), (306783378, 1227133513)))
        self.assertEqual(boundary, [(0, 0, 1, -1227133513, 0, 306783378, 306783379, 0),
                                    (0, 1, 0, -306783378, 1, 1227133513, 1227133514, 0),
                                    (0, 1, 1, -1533916892, 0, 306783378, 306783379, 0)])

    def test_noncanonical_seed_and_excess_depth_rejected(self):
        path = snapshot(self.directory, [[4, 4, 4, 4]], seed=(0, 0, 0, 1))
        with self.assertRaisesRegex(direct.InvalidSource, 'canonical leaf'):
            direct.query_manifest(path, self.directory / 'noncanonical')
        tree = 4
        for _ in range(32):
            tree = [tree, 2, 2, 2]
        path = snapshot(self.directory, [tree])
        with self.assertRaisesRegex(direct.InvalidSource, 'depth'):
            direct.query_manifest(path, self.directory / 'depth')

    def test_invalid_token_rejected_only_when_root_demanded(self):
        path = snapshot(self.directory, [4, 255])
        self.assertTrue(direct.query_manifest(path, self.directory / 'first')['complete'])
        rewrite_manifest(path, lambda value: value.update(seed=[1, 0, 0, 0]))
        with self.assertRaises(direct.InvalidSource):
            direct.query_manifest(path, self.directory / 'second')

    def test_missing_topology_and_unsupported_traversed_edge_rejected(self):
        path = snapshot(self.directory, [4])
        replace_blob(path, 'topology', b'')
        with self.assertRaisesRegex(direct.InvalidSource, 'topology'):
            direct.query_manifest(path, self.directory / 'missing')
        path = snapshot(self.directory, [4])
        replace_blob(path, 'topology', struct.pack('<II', BAD, 255 | (16 << 16)) * 3)
        with self.assertRaisesRegex(direct.InvalidSource, 'unsupported'):
            direct.query_manifest(path, self.directory / 'unsupported')

    def test_source_hash_mutation_rejected(self):
        path = snapshot(self.directory, [4])
        (self.directory / 'labels.bin').write_bytes(bytes([2]))
        with self.assertRaises(direct.SourceChanged):
            direct.query_manifest(path, self.directory / 'answer')

    def test_full_tuple_source_identity_is_bound_and_retained(self):
        path = snapshot(self.directory, [4])
        identity = ["mesh-sha", 17, 3, 66, 1024]
        rewrite_manifest(path, lambda value: value.update(source_identity=identity))
        report = direct.query_manifest(path, self.directory / 'answer')
        self.assertEqual(report['source_identity'], identity)

    def test_failure_does_not_leak_global_memory_tracing(self):
        path = snapshot(self.directory, [4])
        tracing = tracemalloc.is_tracing()
        with self.assertRaises(direct.ReferenceLimitExceeded):
            direct.query_manifest(path, self.directory / 'answer', direct.Limits(memory_bytes=1))
        self.assertEqual(tracemalloc.is_tracing(), tracing)

    def test_mutation_after_mapping_and_manifest_supersession_rejected(self):
        path = snapshot(self.directory, [4])
        with direct.SourceSnapshot(path) as source:
            with (self.directory / 'labels.bin').open('r+b') as handle:
                handle.write(bytes([2]))
            with self.assertRaises(direct.SourceChanged):
                source.validate_unchanged()
        path = snapshot(self.directory, [4])
        with direct.SourceSnapshot(path) as source:
            rewrite_manifest(path, lambda value: value.update(annotation_token=18))
            with self.assertRaises(direct.SourceChanged):
                source.validate_unchanged()

    def test_memory_deadline_and_output_limits_are_unverified(self):
        path = snapshot(self.directory, [4])
        for name, limits in [('memory', direct.Limits(memory_bytes=1)),
                             ('deadline', direct.Limits(seconds=0)),
                             ('output', direct.Limits(output_bytes=1))]:
            with self.subTest(name=name), self.assertRaises(direct.ReferenceLimitExceeded):
                direct.query_manifest(path, self.directory / name, limits=limits)
            report = json.loads((self.directory / name / 'report.json').read_text())
            self.assertFalse(report['complete'])
            self.assertEqual(report['status'], 'unverified')
            self.assertFalse((self.directory / name / 'members.jsonl').exists())
            self.assertFalse((self.directory / name / 'boundary.jsonl').exists())

    def test_existing_production_selector_capture_when_available(self):
        # Optional recorded production evidence; never launches a selector/GPU.
        capture = Path(__file__).resolve().parents[4] / 'out/block-production-oracle-final'
        if not (capture / 'selector.json').exists():
            self.skipTest('recorded production selector capture is unavailable')
        import reference as ref
        from hierarchy.canonical import canonicalize
        fixture = json.loads((capture / 'brush-page.json').read_text())
        exported = json.loads((capture / 'selector.json').read_text())
        canonical = canonicalize(fixture)
        leaves = ref.leaves(canonical)
        def geometry(root, vertices):
            return root, tuple(sorted(tuple(round(c * ref.D) for c in point) for point in vertices))
        by_geometry = {(cell['key'][0], tuple(sorted(cell['world']))): cell['key'] for cell in leaves}
        exported_keys = [by_geometry[geometry(cell['root'], cell['vertices'])] for cell in exported['cells']]
        for number, case in enumerate(exported['cases']):
            if case['angle'] != -1 or case['clip'] is not None:
                continue
            # Relabel equality classes only: the original capture has states 0/2.
            material = exported['cells'][case['seed']]['state']
            def tree(node):
                if node[1] & 7 == 1:
                    return 4 if node[0] == material else 2
                page = fixture['pages'][node[2]]
                return [tree(page[4 * c:4 * c + 4]) for c in range(4)]
            seed = exported_keys[case['seed']]
            directory = self.directory / str(number)
            directory.mkdir()
            links = [(root, edge, record[0], record[1] & 3, bool(record[1] & 4))
                     for root in range(len(fixture['roots'])) for edge in range(3)
                     for record in [fixture['topology'][3 * root + edge]]
                     if record[0] != BAD and root < record[0]]
            path = snapshot(directory, [tree(node) for node in fixture['roots']], links,
                            seed=(seed[0], seed[1] & BAD, seed[1] >> 32, seed[2]))
            report = direct.query_manifest(path, directory / 'answer')
            members = [json.loads(line) for line in Path(report['members_path']).read_text().splitlines()]
            self.assertEqual({(r, lo | hi << 32, depth) for r, lo, hi, depth in members},
                             {exported_keys[index] for index in case['selected']})
            actual_segments = []
            for line in Path(report['boundary_path']).read_text().splitlines():
                root, aa, bb, cc, axis, lo, hi, other_root = json.loads(line)
                vertices = [fixture['vertices'][v] for v in fixture['indices'][root]]
                def point(value):
                    x, y = (value, (-aa * value - cc) // bb) if axis == 0 else ((-bb * value - cc) // aa, value)
                    return tuple(round((vertices[0][k] * (D - x - y) + vertices[1][k] * x +
                                        vertices[2][k] * y) * ref.D / D) for k in range(3))
                actual_segments.append((point(lo), point(hi)))
            expected_segments = [(tuple(round(v * ref.D) for v in a), tuple(round(v * ref.D) for v in b))
                                 for a, b in case['boundary']]
            self.assertEqual(ref.normalize(actual_segments), ref.normalize(expected_segments))


if __name__ == '__main__':
    unittest.main()
