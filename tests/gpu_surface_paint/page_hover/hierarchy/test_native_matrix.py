"""CPU-only aggregation controls; these records are not native/GPU evidence."""
import copy
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch


HERE = Path(__file__).resolve().parent


class NativeMatrixControls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = HERE/'run_native_matrix.py'
        cls.driver = None
        if path.is_file():
            spec = importlib.util.spec_from_file_location('native_matrix_driver', path)
            cls.driver = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(cls.driver)

    def aggregate(self, records):
        self.assertIsNotNone(self.driver, 'native matrix aggregator is not implemented')
        return self.driver.aggregate(records)

    def record(self, name='ordinary', begin=0, count=4096, mode='baseline'):
        source = dict(identity=[1, 8461756, 7], borrowed_gpu_bytes=4096,
                      cpu_source_prepare_ms=0.5, cpu_selector_prepared=False, cpu_leaf_graph_prepared=False)
        config = dict(budget_mib=32, block_roots=256, root_begin=begin, root_count=count,
                      max_blocks=64, deadline_ms=30000)
        window = dict(source_root_begin=begin, source_root_end=begin+count, next_source_root=begin+count,
                      processed_source_roots=count, block_roots=256, max_blocks=64, deadline_ms=30000,
                      complete_range=True, complete_scan=False, stop_reason='', budget_bytes=33554432,
                      owned_live_bytes=1024, owned_peak_bytes=2048, blocks=count//256,
                      native_gpu_interval_ms=1.25, scan_wall_ms=2.5, outline_generated=False,
                      acceptance_complete=False, source=source, canonical_leaves=10,
                      retained_nodes=3, compressed_links=2, serialized_summary_bytes=108)
        native = dict(schema='gpu_fill_native_window_v1', native_pid=73, gui_started=False,
                      hidden_context=True, source_facets=8461756, annotation_token=15439889346104766820,
                      annotation_unchanged=True, neighbor_input='borrowed_production_facet_topology',
                      source_origin='StoreProjection', arm_source=copy.deepcopy(source), block_window=window,
                      retirement=dict(pending_batches=0, collected_bytes=1024, deleted_buffers=16))
        bindings = dict(source_manifest_sha256='a'*64, executable_sha256='b'*64,
                        asset_sha256='c'*64, shader_sha256={name:'d'*64 for name in
                        ('canonical.cs', 'block_source.cs', 'block_build.cs', 'block_pack.cs')})
        report = dict(schema='gpu_fill_native_window_v1', status='recorded_complete_window_diagnostic',
                      acceptance_complete=False, gui_tested=False, config=config, **{key:bindings[key]
                      for key in ('source_manifest_sha256', 'executable_sha256', 'asset_sha256')})
        window['diagnostics'] = dict(mode=mode,
            cpu_ms=dict(identity=0.1,topology=0.1,upload=0.1,submit=0.1,fence_poll=0.1,readback=0.1,artifact_export=0.1),
            gpu_interval_ms=dict(canonical=0.1,count=0.1,prefix=0.1,writeleaf=0.1,adjacency=0.1,forest=0.1,pack=0.1),
            attempted=dict(blocks=16,roots=count,leaves=10,edges=2),
            accepted=dict(blocks=16,roots=count,leaves=10,edges=2),
            discarded=dict(blocks=0,roots=0,leaves=0,edges=0),
            replayed=dict(blocks=0,roots=0,leaves=0,edges=0),ledger=[])
        return dict(window=name, mode=mode, report=report, native_window=native, bindings=bindings)

    def records(self):
        return [self.record(name,begin,count,mode) for mode in ('baseline','retain_valid')
                for name,begin,count in (('ordinary',0,4096),('overflow',2689536,2048),
                                        ('fragmented',4469248,1024),('stop',4509696,1024))]

    def materialize(self,records,temp):
        for item in records:
            window=item['native_window']['block_window'];diagnostics=window['diagnostics']
            directory=Path(temp)/(item['window']+'-'+item['mode']);directory.mkdir()
            item['report']['config']['diagnostics']=dict(artifact_directory=str(directory))
            diagnostics['ledger']=[];diagnostics['final_ranges']=[]
            for begin in range(window['source_root_begin'],window['source_root_end'],256):
                path=directory/(str(begin)+'.packed')
                path.write_bytes(struct.pack('<11I',1,begin,256,1,0,11,begin,0,0,0,3))
                diagnostics['ledger'].append(dict(begin=begin,count=256,status=[1,0,0,0,1,0,44,1],
                    disposition='accepted',retained=False,artifact_file=str(path),gpu_interval_ms=[0.1]*6))
                diagnostics['final_ranges'].append([begin,256])

    def test_all_four_windows_are_required_and_never_certify_acceptance(self):
        result = self.aggregate(self.records())
        self.assertEqual(result['status'], 'recorded_complete_matrix_diagnostic')
        self.assertFalse(result['acceptance_complete'])
        self.assertFalse(result['gui_tested'])
        self.assertEqual([row['name'] for row in result['windows']],
                         ['ordinary','overflow','fragmented','stop'])
        self.assertEqual(self.aggregate(self.records()[:-1])['status'], 'failed_native_matrix_diagnostic')

    def test_bounded_partial_is_recorded_but_zero_progress_is_failed(self):
        records = self.records()
        row = records[-1]
        row['report']['status'] = 'recorded_partial_window_diagnostic'
        row['native_window']['block_window'].update(next_source_root=4509952, processed_source_roots=256,
            blocks=1, complete_range=False, stop_reason='bounded scan deadline')
        self.assertEqual(self.aggregate(records)['status'], 'recorded_partial_matrix_diagnostic')
        row['native_window']['block_window'].update(next_source_root=4509696, processed_source_roots=0, blocks=0)
        self.assertEqual(self.aggregate(records)['status'], 'failed_native_matrix_diagnostic')

    def test_failed_attempt_is_not_hidden_by_other_mode_success(self):
        records = self.records()
        failed = records[0]
        failed['report'].update(status='failed_native_window_diagnostic', error='unsupported topology')
        result = self.aggregate(records)
        self.assertEqual(result['status'], 'failed_native_matrix_diagnostic')
        self.assertEqual(len(result['windows'][0]['attempts']), 2)
        self.assertIn('unsupported topology', str(result))

    def test_duplicate_attempt_does_not_replace_an_error(self):
        records = self.records()
        failed = copy.deepcopy(records[0])
        failed['report'].update(status='failed_native_window_diagnostic', error='prior overflow')
        result = self.aggregate([failed]+records)
        self.assertEqual(result['status'], 'failed_native_matrix_diagnostic')
        self.assertEqual(len(result['windows'][0]['attempts']), 3)
        self.assertIn('prior overflow', str(result))

    def test_mixed_frozen_inputs_wrong_ranges_and_policy_are_rejected(self):
        for change in ('binding','range','budget','unknown','claimed_pass'):
            records=self.records()
            if change=='binding': records[-1]['bindings']['shader_sha256']['block_pack.cs']='f'*64
            if change=='range': records[-1]['report']['config']['root_begin']+=1
            if change=='budget': records[-1]['report']['config']['budget_mib']=64
            if change=='unknown': records[-1]['window']='other'
            if change=='claimed_pass': records[-1]['report']['acceptance_complete']=True
            with self.subTest(change=change):
                self.assertEqual(self.aggregate(records)['status'], 'failed_native_matrix_diagnostic')

    def test_missing_timing_fails_and_absent_audit_never_claims_speed(self):
        result=self.aggregate(self.records())
        self.assertIn('independent_audit',result)
        self.assertEqual(result['independent_audit']['status'],'comparison_unavailable')
        self.assertEqual(len(result['comparisons']), 4)
        self.assertTrue(all(row['status']=='comparison_unavailable' for row in result['comparisons']))
        self.assertNotIn('speedup', str(result))
        records=self.records()
        del records[0]['native_window']['block_window']['diagnostics']['cpu_ms']['topology']
        self.assertEqual(self.aggregate(records)['status'], 'failed_native_matrix_diagnostic')

    def test_comparison_reads_real_outputs_before_reporting_timings_and_avoided_work(self):
        with tempfile.TemporaryDirectory() as temp:
            records=self.records()
            self.materialize(records,temp)
            records[0]['native_window']['block_window']['diagnostics']['attempted']['blocks']=17
            records[4]['native_window']['block_window']['scan_wall_ms']=1.25
            result=self.aggregate(records)
            self.assertEqual(result['status'],'recorded_complete_matrix_diagnostic')
            comparison=result['comparisons'][0]
            self.assertEqual(comparison['status'],'same_work_verified')
            self.assertEqual(comparison['comparison_label'],'adaptive_retention')
            self.assertEqual(comparison['native_scan_wall_ratio_baseline_over_retain_valid'],2.0)
            self.assertIn('attempted_work_avoided',comparison)
            self.assertEqual(comparison['attempted_work_avoided']['blocks'],1)
            records[4]['report']['config']['diagnostics']['final_ranges']=copy.deepcopy(
                records[4]['native_window']['block_window']['diagnostics']['final_ranges'])
            self.assertEqual(self.aggregate(records)['comparisons'][0]['comparison_label'],'frozen_partition_control')
            path=Path(records[4]['native_window']['block_window']['diagnostics']['ledger'][0]['artifact_file'])
            raw=bytearray(path.read_bytes());struct.pack_into('<I',raw,40,5);path.write_bytes(raw)
            failed=self.aggregate(records)
            self.assertEqual(failed['status'],'failed_native_matrix_diagnostic')
            self.assertTrue(all(row['status']=='comparison_unavailable' for row in failed['comparisons']))

    def test_only_complete_audited_baseline_artifacts_can_pin_candidate_partition(self):
        with tempfile.TemporaryDirectory() as temp:
            records=self.records();self.materialize(records,temp)
            self.assertTrue(callable(getattr(self.driver,'completed_baseline_partition',None)),
                            'baseline partition artifact validation is not implemented')
            baseline=records[0]
            partition=self.driver.completed_baseline_partition(baseline)
            self.assertEqual(partition[0],[0,256]);self.assertEqual(partition[-1],[3840,256])
            self.assertEqual(len(partition),16)
            baseline['native_window']['block_window']['complete_range']=False
            self.assertIsNone(self.driver.completed_baseline_partition(baseline))
            baseline['native_window']['block_window']['complete_range']=True
            Path(baseline['native_window']['block_window']['diagnostics']['ledger'][0]['artifact_file']).write_bytes(b'bad')
            self.assertIsNone(self.driver.completed_baseline_partition(baseline))

    def test_failed_runner_report_is_retained_when_native_artifacts_are_missing(self):
        with tempfile.TemporaryDirectory() as temp:
            output=Path(temp)
            (output/'report.json').write_text(json.dumps(dict(status='failed_native_window_diagnostic',
                error='unsupported production topology')),encoding='utf-8')
            try:
                record=self.driver.read_attempt(output,'ordinary','baseline',dict(exit_code=1,timed_out=False))
            except (OSError,RuntimeError,KeyError) as error:
                self.fail('failed attempt evidence was discarded: '+str(error))
            self.assertEqual(record['report']['error'],'unsupported production topology')
            self.assertIn('load_error',record)

    def test_failed_runner_keeps_rejected_native_evidence_and_frozen_bindings(self):
        with tempfile.TemporaryDirectory() as temp, patch.object(self.driver.native,'ROOT',Path(temp)):
            output=Path(temp)
            subprocess.run(['git','init','--quiet',str(output)],check=True,capture_output=True)
            fixture=self.record()
            report=fixture['report']
            report.update(status='failed_native_window_diagnostic',error='diagnostic artifact open failed')
            data=fixture['native_window']
            data.update(native_state='rejected',native_error=report['error'])
            data['block_window']['diagnostics']['ledger']=[dict(begin=0,count=256,
                status=[1,0,0,0,1,0,44,1],disposition='accepted',retained=False,
                artifact_file=None,gpu_interval_ms=[0.1]*6)]
            shaders=output/'shaders';shaders.mkdir()
            for name in self.driver.native.SHADERS:
                (shaders/name).write_text(name,encoding='utf-8')
            freeze=dict(config=dict(shader_directory=str(shaders)),
                source_files=self.driver.native.source_manifest(self.driver.native.ROOT),
                bindings={str(path.resolve()):self.driver.native.sha256(path) for path in shaders.iterdir()})
            fixture['bindings']['shader_sha256']={name:freeze['bindings'][str((shaders/name).resolve())]
                                                 for name in self.driver.native.SHADERS}
            native_path=output/'native-window.json'
            native_path.write_text(json.dumps(data),encoding='utf-8')
            report['artifact_hashes']={str(native_path):self.driver.native.sha256(native_path)}
            (output/'report.json').write_text(json.dumps(report),encoding='utf-8')
            (output/'execution-freeze.json').write_text(json.dumps(freeze),encoding='utf-8')
            for failure in ('runner_exit','artifact_changed','frozen_input_changed'):
                with self.subTest(failure=failure):
                    if failure=='artifact_changed':
                        native_path.write_text(json.dumps(data)+'\n',encoding='utf-8')
                    if failure=='frozen_input_changed':
                        (shaders/self.driver.native.SHADERS[0]).write_text('changed',encoding='utf-8')
                    record=self.driver.read_attempt(output,'ordinary','baseline',
                        dict(exit_code=1 if failure=='runner_exit' else 0,timed_out=False))
                    self.assertEqual(record.get('native_window'),data)
                    self.assertEqual(record.get('bindings'),fixture['bindings'])
                    self.assertEqual(record['report']['error'],report['error'])
                    self.assertIn('load_error',record)
                    expected={'runner_exit':'runner failed','artifact_changed':'native evidence changed',
                              'frozen_input_changed':'frozen inputs changed'}[failure]
                    self.assertIn(expected,record['load_error'])
                    with self.assertRaises(RuntimeError):
                        self.driver.validate_attempt(record,0,4096)

    def test_candidate_partition_is_adaptive_by_default_and_pinned_only_by_explicit_option(self):
        with tempfile.TemporaryDirectory() as temp:
            records=self.records();self.materialize(records,temp)
            output=Path(temp)/'matrix-output';output.mkdir()
            self.assertTrue(callable(getattr(self.driver,'candidate_arguments',None)),
                            'explicit candidate partition control is not implemented')
            self.assertEqual(self.driver.candidate_arguments(records[0],output,'ordinary'),['--retain-valid'])
            self.assertEqual(list(output.iterdir()),[])
            arguments=self.driver.candidate_arguments(records[0],output,'ordinary',pin_final_partition=True)
            self.assertEqual(arguments,['--retain-valid','--final-ranges',str(output/'ordinary-final-ranges.json')])
            self.assertEqual(json.loads((output/'ordinary-final-ranges.json').read_text()),
                             [[begin,256] for begin in range(0,4096,256)])
            records[0]['native_window']['block_window']['complete_range']=False
            self.assertEqual(self.driver.candidate_arguments(records[0],output,'partial',
                             pin_final_partition=True),['--retain-valid'])


if __name__ == '__main__':
    unittest.main()
