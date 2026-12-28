"""Offline module schema, source coverage and timing-boundary contracts."""
import contextlib
import io
import json
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock
import module_contract_sources as sources
import common
import fingerprint
import performance
import main


class LayerModuleContracts(unittest.TestCase):
    def test_cached_prepare_gets_an_input_only_when_infill_really_restarts(self):
        cpp = (sources.ROOT/'src/libslic3r/PrintObject.cpp').read_bytes().decode('latin-1')
        infill = cpp.split('void PrintObject::infill()', 1)[1].split('void PrintObject::ironing()', 1)[0]
        call = 'Diagnostics::fingerprint_prepared_infill_if_needed(*this, m_typed_slices);'
        self.assertEqual(1, infill.count(call))
        self.assertLess(infill.index('if (this->set_started(posInfill))'), infill.index(call))
        self.assertLess(infill.index(call), infill.index('tbb::parallel_for'))
        helper = (sources.ROOT/'src/libslic3r/Diagnostics/LayerModuleFingerprint.cpp').read_text(encoding='utf-8')
        helper = helper.split('void fingerprint_prepared_infill_if_needed(', 1)[1].split('void fingerprint_layer_module(', 1)[0]
        self.assertLess(helper.index('has_open_module_boundary'), helper.index('layer_module_digest'))
        self.assertIn('prepared-infill-input-v1', helper)

    def test_repository_wall_and_infill_baselines_cover_declared_cases(self):
        pack = Path(__file__).resolve().parent/'develop-case-packs'
        if not any((pack/'baselines').glob('*.module-baseline.json')):
            self.skipTest('模块基线尚未建立；跳过基线覆盖检查，不代表正确性回归通过')
        manifest = json.loads((pack/'manifest.json').read_text(encoding='utf-8'))
        for case in manifest['cases']:
            path = pack/'baselines'/(case['name']+'.module-baseline.json')
            self.assertTrue(path.is_file(), f'模块基线覆盖不完整：{path.name}')
            document = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual(case['input'], document['input'])
            self.assertEqual(case.get('plate', 0), document['plate'])
            self.assertEqual(case.get('args', []), document['args'])
            for module in ('wall', 'infill'):
                if module not in case.get('modules', []):
                    continue
                entry = fingerprint.select_module_baseline(document, module)
                scopes = []
                for direction in ('input', 'output'):
                    report = entry[direction+'_fingerprints']
                    fingerprint.fingerprint_map(report)
                    scopes.append(sorted(
                        (plate['plate_id'], sample.get('object_id'), sample['sample_id'], sample['sequence_index'])
                        for plate in report['plates'] for item in plate['fingerprints']
                        for sample in item['samples']))
                self.assertTrue(scopes[0], (case['name'], module))
                self.assertEqual(scopes[0], scopes[1], (case['name'], module))

    def test_reviewed_config_read_closure_has_no_missing_keys(self):
        cpp = (sources.ROOT/'src/libslic3r/Diagnostics/LayerModuleFingerprint.cpp').read_text(encoding='utf-8')
        for module in ('wall','infill'):
            section = cpp.split('// BEGIN '+module+' config keys',1)[1].split('// END '+module+' config keys',1)[0]
            observed = set(re.findall(r'"([a-z][a-z0-9_]*)"', section))
            self.assertEqual(set(sources.config_keys(module)), observed, module+' config dependency contract needs review')
            self.assertNotIn('machine_start_gcode', observed)
            self.assertNotIn('before_layer_change_gcode', observed)
        self.assertNotIn('serialize_custom_entries', cpp)
        self.assertNotIn('signature_for(', cpp)
        self.assertNotIn('mesh_ptr().get()', cpp)
        self.assertIn('uses_native_single_filament_skin(*object.print())', cpp)
        self.assertNotIn('no_wipe_tower_single_filament_skin_disabled', cpp)
        self.assertIn('infill-contract-v2', cpp)

    def test_all_module_commands_accept_wall_and_infill(self):
        for module in ('wall','infill'):
            for command in ('module-test','module-record','performance-test','performance-record'):
                parsed = main.create_parser().parse_args([command,'--module',module])
                self.assertEqual(module, parsed.module)

    def test_three_module_entries_merge_without_overwriting_support(self):
        def snapshot(module):
            def report(direction):
                return dict(schema_version=1, plates=[dict(plate_id=1, fingerprints=[
                    dict(path=f'module.{module}.{direction}', fingerprint=module+'-'+direction)])])
            return dict(schema=1, case='fixture', input='fixture.3mf', input_sha256='same', plate=1,
                        args=[], module=module, input_fingerprints=report('input'), output_fingerprints=report('output'))
        baseline = fingerprint.merge_module_baseline(None, snapshot('support'))
        support = baseline['modules']['support']
        for module in ('wall','infill'):
            baseline = fingerprint.merge_module_baseline(baseline, snapshot(module))
        self.assertEqual({'wall','infill','support'}, set(baseline['modules']))
        self.assertEqual(support, baseline['modules']['support'])

    def phase(self, name, intervals):
        return dict(path='path.infill.'+name, samples=[dict(start_ns=a, elapsed_ns=b-a, plate_id=p, object_id=o)
                    for a,b,p,o in intervals])

    def test_infill_total_unions_intervals_excluding_gaps_and_overlap(self):
        metrics = [self.phase('prepare',[(0,10,1,0),(5,15,1,1)]),
                   self.phase('generate',[(30,40,1,0),(35,50,1,1)]),
                   self.phase('ironing',[(100,110,1,0),(105,115,1,1)]),
                   self.phase('rebuild',[(200,205,1,0),(300,305,1,0)])]
        total = performance.infill_phase_measurement(metrics)
        self.assertEqual(60, total['span_ns']) # 15 + 20 + 15 + 5 + 5, not first-to-last 305.
        self.assertEqual(75, total['sum_ns'])
        self.assertEqual(8, total['call_count'])
        self.assertEqual('phase_interval_union', total['aggregation'])

    def test_incomplete_object_or_phase_does_not_fabricate_a_total(self):
        metrics = [self.phase('prepare',[(0,10,1,0)]), self.phase('generate',[(30,40,1,0)])]
        self.assertIsNone(performance.infill_phase_measurement(metrics))
        metrics.append(self.phase('ironing',[(100,110,1,1)]))
        self.assertIsNone(performance.infill_phase_measurement(metrics))

    def test_union_is_independent_per_plate(self):
        metrics = [self.phase(name,[(start,start+10,1,0),(start,start+10,2,0)])
                   for name,start in [('prepare',0),('generate',30),('ironing',100)]]
        self.assertEqual(60, performance.infill_phase_measurement(metrics)['span_ns'])


if __name__ == '__main__':
    unittest.main()
