"""Offline rejection tests for the mixed CPU/GPU history GUI driver."""
import copy
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch
import xml.etree.ElementTree as ET
from zipfile import ZipFile

import production_mixed_backend_history_gui as driver


class MixedHistoryTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.model = driver.project(self.folder)

    def edit(self, name, edits):
        path = self.folder / name
        with ZipFile(self.model) as source, ZipFile(path, 'x') as output:
            root = ET.fromstring(source.read('3D/3dmodel.model'))
            parts = root.findall('.//{*}mesh')
            for channel, part, value in edits:
                faces = parts[part].findall('.//{*}triangle')
                faces[5].set(driver.ATTRIBUTES[channel], value)
            output.writestr('3D/3dmodel.model', ET.tostring(root))
        return path

    def test_independent_parts_and_channels(self):
        original = driver.archive_channels(self.model)
        self.assertEqual(set(original), {'paint', 'support', 'seam', 'fuzzy'})
        for target, parts in original.items():
            self.assertNotEqual(parts[0], parts[1])
            for part in (0, 1):
                after = copy.deepcopy(original)
                after[target][part] = ('changed',)
                driver.require_change(original, after, target, part)
                with self.assertRaises(RuntimeError):
                    driver.require_change(original, after, target, 1-part)
                after[target][1-part] = ('another change',)
                with self.assertRaises(RuntimeError):
                    driver.require_change(original, after, target, part)

    def test_archive_oracle_rejects_wrong_channel_missing_part_and_stale_export(self):
        original = driver.archive_channels(self.model)
        for target in driver.ATTRIBUTES:
            final = self.edit(target+'.3mf', [(target, 1, '4')])
            driver.check_archives(original, final, final, final, target, 1)
            other = self.edit(target+'-other.3mf', [(target, 0, '4')])
            wrong = self.edit(target+'-wrong.3mf', [(next(k for k in driver.ATTRIBUTES if k != target), 1, '4')])
            for paths in ((other,)*3, (wrong,)*3, (self.model,)*3,
                          (final, self.model, final), (final, final, self.model)):
                with self.assertRaises(RuntimeError):
                    driver.check_archives(original, *paths, target, 1)

    @staticmethod
    def state(left, right, timestamp=7):
        meshes = [dict(residency_semantic_valid=True, residency_semantic=dict(version=3, visible_hash=value))
                  for value in (left, right)]
        return dict(painter=dict(meshes=meshes), snapshot_time=timestamp, acceleration_enabled=True,
                    can_redo=True, application_history={})

    def test_live_hash_domains_must_match_and_published_fallback_must_be_exact(self):
        expected = driver.visible(self.state(31, 42))
        state = self.state(31, 42)
        driver.compare_view(expected, state)
        state['painter']['meshes'][0] = dict(structural_store=dict(visible_hash=31))
        with self.assertRaises(RuntimeError):
            driver.compare_view(expected, state)
        with patch.object(driver, 'annotation_content', return_value={'paint': [1, 2]}):
            comparison = driver.compare_view(expected, state, published={'paint': [1, 2]})
            self.assertEqual(comparison, ['published_annotation', ('page', 3)])
            with self.assertRaises(RuntimeError):
                driver.compare_view(expected, state, published={'paint': [1, 3]})
            with self.assertRaises(RuntimeError):
                driver.compare_view(driver.visible(self.state(31, 7)), state, published={'paint': [1, 2]})

    def test_redo_must_reach_exact_snapshot_and_value(self):
        app = Mock()
        app.state.return_value = self.state(1, 2, timestamp=3)
        expected = self.state(1, 4)
        app.settled.return_value = expected
        driver.navigate(app, 'paint', 'redo', expected, {})
        app.op.assert_called_once_with('redo')
        for invalid in (self.state(1, 4, timestamp=6), self.state(1, 2), self.state(3, 4)):
            app.settled.return_value = invalid
            with self.assertRaises(RuntimeError):
                driver.navigate(app, 'paint', 'redo', expected, {})

    def test_redo_failure_cannot_hide_save_result_or_pass_the_suite(self):
        for index in (0, 1):
            probes = [dict(status='passed'), dict(status='passed')]
            probes[index]['status'] = 'failed'
            with patch.object(driver, 'probe', side_effect=probes) as probe:
                result = driver.run(None, self.folder / str(index), self.model, 'paint', 3)
            self.assertEqual([call.kwargs['redo'] for call in probe.call_args_list], [False, True])
            self.assertEqual(result['status'], 'failed')
            self.assertEqual([result['save'], result['redo']], probes)

    def test_old_cpu_undo_or_local_undo_cannot_substitute_for_third_undo(self):
        profile = self.folder / 'profile.log'
        line = ('phase=gpu_paint_application_history_navigation result=requested direction=undo '
                'source_snapshot_time=23 target_snapshot_time=11 entering_boundaries=1 leaving_boundaries=1\n')
        profile.write_text(line, encoding='utf-8')
        driver.check_crossing(profile, 23, 11)
        for invalid in ('', line.replace('=23', '=21'), line.replace('=11', '=9'),
                        line.replace('direction=undo', 'direction=redo'),
                        line.replace('entering_boundaries=1', 'entering_boundaries=0'),
                        line.replace('leaving_boundaries=1', 'leaving_boundaries=0')):
            profile.write_text(invalid, encoding='utf-8')
            with self.assertRaises(RuntimeError):
                driver.check_crossing(profile, 23, 11)


if __name__ == '__main__':
    unittest.main()
