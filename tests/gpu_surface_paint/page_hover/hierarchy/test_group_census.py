import contextlib
import io
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

from hierarchy import run_group_census as census

class CensusTests(unittest.TestCase):
    def test_standalone_census_shader_import_without_pythonpath(self):
        import sys
        env = dict(os.environ); env.pop('PYTHONPATH', None)
        program = ('import sys; sys.path.insert(0, '+repr(str(census.HERE))+'); '
                   'import run_group_census; from complete_group_census import shader_source; '
                   'assert shader_source().startswith("#version 430")')
        result = subprocess.run([sys.executable, '-c', program], cwd=census.native.ROOT,
                                env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_parser_bounds_and_coexistence(self):
        base = ['--build-dir', '.', '--output', 'out/test']
        self.assertEqual(census.parse_args(base).budget_mib, 32)
        self.assertEqual(census.parse_args(base + ['--coexist-with-pid', '22180']).coexist_with_pid, 22180)
        for args in (['--budget-mib', '33'], ['--deadline-ms', '180001'], ['--coexist-with-pid', '0']):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit): census.parse_args(base + args)

    def test_range_manifest_deduplicates_roots_and_covers_whole_blocks(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/'members.jsonl'
            path.write_text('[0,0,0,0]\n[255,1,0,0]\n[256,0,0,0]\n[513,0,0,0]\n', encoding='ascii')
            self.assertEqual(census.member_blocks(path, 1000), [0, 256, 512])
            path.write_text('[1000,0,0,0]\n', encoding='ascii')
            with self.assertRaises(RuntimeError): census.member_blocks(path, 1000)

    def test_config_rejects_invalid_numeric_fields_and_stale_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); shaders=root/'shaders'; shaders.mkdir()
            for name in census.SHADERS: (shaders/name).write_text('shader')
            ranges=root/'ranges.json'; ranges.write_text('{}')
            config=dict(schema=census.SCHEMA,shader_directory=str(shaders),output=str(root/'native-group-census.json'),
                        ranges_manifest=str(ranges),budget_mib=32,deadline_ms=60000,block_roots=256,
                        material=4,mode='same_color',clip='inactive')
            census.validate_config(config)
            for key,value in [('budget_mib',True),('deadline_ms',180001),('block_roots',True),('material',True),('clip','active'),('extra',1)]:
                with self.subTest(key=key), self.assertRaises(RuntimeError): census.validate_config(dict(config,**{key:value}))
            Path(config['output']).write_text('{}')
            with self.assertRaises(RuntimeError): census.validate_config(config)

    def test_budget_model_counts_aligned_blocks_and_labels_model_only(self):
        row=dict(nodes=10,groups=1,members=2,frontiers=3,boundaries=4,raw_bytes=356,span_bytes=512)
        result=census.capacity_assessment([row], 256, 1000)
        self.assertEqual(result['candidate_cache_bytes'],512)
        self.assertEqual(result['budgets']['32']['total_bytes'],1512)
        self.assertTrue(result['budgets']['32']['fits'])
        self.assertEqual(result['evidence'], 'modeled_complete_group_cache_not_allocated')
        row['span_bytes']=356
        with self.assertRaises(RuntimeError): census.capacity_assessment([row],256,1000)

    def test_native_counts_must_agree_with_rows(self):
        row=dict(begin=0,count=256,nodes=10,edges=5,groups=1,members=2,frontiers=3,boundaries=4,ports=0,raw_bytes=356,span_bytes=512)
        c=dict(oracle_guided_capacity_only=True,complete=True,errors=0,requested_ranges=1,completed_ranges=1,
               budget_bytes=32*1024*1024,owned_live_bytes=0,owned_peak_bytes=0,elapsed_ms=1,
               rows=[row],totals_counts={k:row[k] for k in ('nodes','edges','groups','members','frontiers','boundaries','ports','raw_bytes','span_bytes')},stop_reason='')
        data=dict(schema=census.SCHEMA,native_pid=73,gui_started=False,hidden_context=True,source_facets=census.native.FACETS,
                  annotation_token=census.TOKEN,annotation_unchanged=True,source_origin='StoreProjection',native_error='',
                  arm_source={'identity':[1]},census=c,retirement={'pending_batches':0,'collected_bytes':0,'deleted_buffers':0})
        census.validate_native(data,dict(budget_mib=32),73,[[0,256]])
        c['totals_counts']['members']=1
        with self.assertRaises(RuntimeError): census.validate_native(data,dict(budget_mib=32),73,[[0,256]])

    def test_external_gui_policy_is_shared_and_refuses_unexpected_process(self):
        from unittest.mock import patch
        with patch.object(census.native,'active_gui_processes',return_value=[{'Id':22180}]):
            with self.assertRaises(census.component.GuiPolicyError): census.component.verify_gui_policy(None)

    def test_actual_native_parser_without_gl(self):
        executable=os.environ.get('GPU_FILL_NATIVE_PROBE')
        if not executable: self.skipTest('set GPU_FILL_NATIVE_PROBE after building the probe')
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); shaders=root/'shaders'; shaders.mkdir()
            for name in census.SHADERS: (shaders/name).write_text('shader')
            ranges=root/'ranges.json'; ranges.write_text('{}')
            config=dict(schema=census.SCHEMA,shader_directory=str(shaders),output=str(root/'native-group-census.json'),
                        ranges_manifest=str(ranges),budget_mib=32,deadline_ms=60000,block_roots=256,
                        material=4,mode='same_color',clip='inactive')
            path=root/'config.json'
            env=census.native.runtime_environment(Path(os.environ['GPU_FILL_NATIVE_BUILD']),root/'profile.log')
            def invoke(raw):
                path.write_text(raw,encoding='utf8')
                return subprocess.run([executable,'--group-census-config-check',str(path)],env=env,cwd=root,capture_output=True,text=True,timeout=30)
            self.assertEqual(invoke(json.dumps(config)).returncode,0)
            for invalid in (dict(config,budget_mib=True),dict(config,deadline_ms=180001),dict(config,material=3),dict(config,extra=1)):
                self.assertEqual(invoke(json.dumps(invalid)).returncode,2)
            self.assertEqual(invoke(json.dumps(config)[:-1]+',"material":4}').returncode,2)

    def test_preserves_failed_worker_and_native_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/'worker-report.json').write_text(json.dumps({'error':'timeout'}))
            (root/'native-group-census.json').write_text(json.dumps({'census':{'complete':False}}))
            report = {}; census.preserve_worker_evidence(report, root)
            self.assertEqual(report['worker_error'], 'timeout')
            self.assertFalse(report['native_group_census']['census']['complete'])

if __name__ == '__main__': unittest.main()
