"""Small real raster files exercise the strict fill-reuse comparison boundary."""
from array import array
import copy
from pathlib import Path
import tempfile
import unittest

from compare_page_fill_reuse import compare


class PageFillReuseComparison(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)
        self.rgba = bytes([20, 40, 60, 255, 80, 100, 120, 255,
                           1, 2, 3, 255, 4, 5, 6, 255])
        self.depth = [0.25, 0.5, 1.0, 1.0]
        self.reference = self.report('reference')
        self.candidate = self.report('candidate')

    def report(self, name, *, rgba=None, depth=None):
        color = self.directory / (name + '.rgba')
        z = self.directory / (name + '.depth')
        color.write_bytes(self.rgba if rgba is None else rgba)
        z.write_bytes(array('f', self.depth if depth is None else depth).tobytes())
        return dict(asset_sha256='1'*64, executable_sha256='2'*64, slicer_sha256='3'*64,
                    shader_sha256='4'*64, point=dict(x=1000, y=622, source=dict(root=1046698)),
                    actual_commit_undo_redo_passed=True, same_color_noop_passed=True,
                    terminal_snapshot=dict(width=2, height=2, row_origin='bottom_left',
                        rgba_path=str(color), depth_path=str(z)))

    def reject(self, reference=None, candidate=None):
        with self.assertRaises(ValueError):
            compare(self.reference if reference is None else reference,
                    self.candidate if candidate is None else candidate)

    def test_exact_foreground_passes_and_background_rgba_is_outside_color_scope(self):
        rgba = bytearray(self.rgba)
        rgba[8:] = bytes([255] * 8)
        result = compare(self.reference, self.report('different-background', rgba=rgba))
        self.assertEqual(result['foreground_pixels'], 2)
        self.assertEqual(result['foreground_rgba_changed_pixels'], 0)
        self.assertEqual(result['depth_changed_pixels'], 0)
        self.assertFalse(result['acceptance_complete'])

    def test_changed_foreground_including_alpha_is_rejected(self):
        for offset in (0, 5, 7):
            with self.subTest(offset=offset):
                rgba = bytearray(self.rgba)
                rgba[offset] ^= 1
                self.reject(candidate=self.report('foreground-' + str(offset), rgba=rgba))

    def test_depth_difference_on_foreground_or_background_is_rejected(self):
        for index in range(4):
            with self.subTest(index=index):
                depth = self.depth[:]
                depth[index] -= 0.1
                self.reject(candidate=self.report('changed-depth-' + str(index), depth=depth))

    def test_existing_depth_epsilon_is_retained(self):
        depth = self.depth[:]
        depth[0] += 1.e-6
        result = compare(self.reference, self.report('epsilon', depth=depth))
        self.assertEqual(result['depth_changed_pixels'], 0)
        self.assertGreater(result['depth_max_abs_difference'], 0)

    def test_nonfinite_depth_in_either_endpoint_is_rejected(self):
        for index in (0, 3):
            for value in (float('nan'), float('inf'), -float('inf')):
                depth = self.depth[:]
                depth[index] = value
                invalid = self.report('nonfinite', depth=depth)
                with self.subTest(index=index, value=value, side='candidate'):
                    self.reject(candidate=invalid)
                with self.subTest(index=index, value=value, side='reference'):
                    self.reject(reference=invalid)

    def test_out_of_range_normalized_depth_is_rejected_even_when_equal(self):
        for value in (-0.1, 1.1):
            depth = self.depth[:]
            depth[0] = value
            first = self.report('invalid-depth-a', depth=depth)
            second = self.report('invalid-depth-b', depth=depth)
            with self.subTest(value=value):
                self.reject(first, second)

    def test_truncated_color_and_depth_files_are_rejected(self):
        for field, payload in (('rgba_path', b'x' * 15), ('depth_path', b'x' * 12), ('depth_path', b'x' * 15)):
            wrong = copy.deepcopy(self.candidate)
            Path(wrong['terminal_snapshot'][field]).write_bytes(payload)
            with self.subTest(field=field, size=len(payload)):
                self.reject(candidate=wrong)
            self.candidate = self.report('candidate')

    def test_canvas_shape_mismatch_is_rejected_even_when_pixel_counts_match(self):
        wrong = copy.deepcopy(self.candidate)
        wrong['terminal_snapshot'].update(width=4, height=1)
        self.reject(candidate=wrong)

    def test_nonpositive_or_boolean_dimensions_cannot_validate_real_raster(self):
        for width, height in ((-2, -2), (True, 4), (4, True)):
            first, second = copy.deepcopy(self.reference), copy.deepcopy(self.candidate)
            first['terminal_snapshot'].update(width=width, height=height)
            second['terminal_snapshot'].update(width=width, height=height)
            with self.subTest(width=width, height=height):
                self.reject(first, second)

    def test_mismatched_provenance_is_rejected(self):
        for key in ('asset_sha256', 'executable_sha256', 'slicer_sha256', 'shader_sha256', 'point'):
            wrong = copy.deepcopy(self.candidate)
            wrong[key] = dict(x=1001, y=622) if key == 'point' else '5'*64
            with self.subTest(key=key):
                self.reject(candidate=wrong)

    def test_missing_provenance_in_both_reports_does_not_prove_same_input(self):
        for key in ('asset_sha256', 'executable_sha256', 'slicer_sha256', 'shader_sha256', 'point'):
            first, second = copy.deepcopy(self.reference), copy.deepcopy(self.candidate)
            first.pop(key)
            second.pop(key)
            with self.subTest(key=key):
                self.reject(first, second)

    def test_invalid_same_digest_in_both_reports_is_rejected(self):
        for digest in (None, '', 'invalid', 'g'*64):
            first, second = copy.deepcopy(self.reference), copy.deepcopy(self.candidate)
            first['asset_sha256'] = second['asset_sha256'] = digest
            with self.subTest(digest=digest):
                self.reject(first, second)

    def test_incomplete_behavior_in_either_endpoint_is_rejected(self):
        for key in ('actual_commit_undo_redo_passed', 'same_color_noop_passed'):
            for value in (False, None):
                first, second = copy.deepcopy(self.reference), copy.deepcopy(self.candidate)
                first[key] = value
                with self.subTest(key=key, side='reference', value=value):
                    self.reject(first, second)
                first[key], second[key] = True, value
                with self.subTest(key=key, side='candidate', value=value):
                    self.reject(first, second)

    def test_truthy_string_is_not_a_completed_behavior_receipt(self):
        for key in ('actual_commit_undo_redo_passed', 'same_color_noop_passed'):
            wrong = copy.deepcopy(self.candidate)
            wrong[key] = 'false'
            with self.subTest(key=key):
                self.reject(candidate=wrong)

    def test_empty_foreground_does_not_award_a_background_only_pass(self):
        self.reject(self.report('empty-a', depth=[1.] * 4), self.report('empty-b', depth=[1.] * 4))


if __name__ == '__main__':
    unittest.main()
