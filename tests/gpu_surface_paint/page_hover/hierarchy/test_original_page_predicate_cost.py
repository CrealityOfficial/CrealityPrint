import copy
import unittest
from unittest import mock
import contextlib
import json
from pathlib import Path
import tempfile
import types

import run_original_page_predicate_cost as driver


class CostPolicyTests(unittest.TestCase):
    def metrics(self):
        rows=[]
        for label,profile in driver.expected_queries('profile_first'):
            rows.append(dict(name=label,complete=True,profile_enabled=profile,local_reuse=False,
                source_provenance=1,host_peak_bytes=40_000_000,host_control_reserve_bytes=131072,
                source_content_peak_bytes=3_000_000,cache_blocks=32,validation_batch=256,
                children_memo=True,encoding_pages=1,cpu_selection_ms=1400.,source_destroy_ms=.1,
                timing_includes_source_teardown=True,member_count=137147 if label=='same_color' else 124181,
                boundary_count=56345 if label=='same_color' else 54041,
                costs={} if profile else None,query_costs={} if profile else None,predicate_costs={} if profile else None,
                reference_complete=True,reference_member_count=137147 if label=='same_color' else 124181))
            rows[-1].update(driver.query_parameters(label))
        return dict(schema=driver.SCHEMA,status='recorded_complete',phase='profile_first',source_provenance=1,
            facets=8461756,vertices=4244886,canonical_nodes=99472248,setup_excluded_from_queries=True,
            original_annotation_retained=True,acceptance_complete=False,performance_qualified=False,
            gui_tested=False,gpu_tested=False,queries=rows)

    def test_complete_profile_first(self):
        self.assertEqual(driver.validate_metrics(self.metrics())['query_count'],4)
        self.assertNotIn('correctness_qualified',driver.validate_metrics(self.metrics()))

    def test_worker_late_compare_failure_cannot_pass(self):
        with tempfile.TemporaryDirectory() as folder,contextlib.ExitStack() as stack:
            output=Path(folder);freeze=dict(output=folder,build=folder,native_command=['fake'],deadline_monotonic_s=100)
            (output/'metrics.json').write_text(json.dumps(self.metrics()))
            process=mock.Mock(pid=1);process.wait.return_value=0;process.poll.return_value=0
            sampler=mock.Mock();sampler.close.return_value={}
            stack.enter_context(mock.patch.dict('sys.modules',{'large_height_gate':types.SimpleNamespace(ProcessSampler=lambda *a:sampler)}))
            stack.enter_context(mock.patch.object(driver.subprocess,'Popen',return_value=process))
            stack.enter_context(mock.patch.object(driver,'verify_gui_policy',return_value={}))
            stack.enter_context(mock.patch.object(driver,'validate_safety'))
            stack.enter_context(mock.patch.object(driver,'artifacts',return_value={'closed':'hash'}))
            stack.enter_context(mock.patch.object(driver,'compare_all',side_effect=RuntimeError('late comparison mismatch')))
            original_read=driver.native.read_json
            stack.enter_context(mock.patch.object(driver.native,'read_json',side_effect=lambda p:freeze if Path(p).name=='freeze.json' else original_read(p)))
            for name,result in [('in_owned_job',None),('bookend',None),('remaining',10),('runtime_environment',{})]:
                stack.enter_context(mock.patch.object(driver.native,name,return_value=result))
            self.assertEqual(driver.worker(output/'freeze.json'),1)
            report=json.loads((output/'worker-report.json').read_text())
            self.assertFalse(report['correctness_qualified']);self.assertEqual(report['status'],'failed')

    def test_failed_closed_child_inputs_or_hash_cannot_pass(self):
        child=dict(schema=driver.SCHEMA,status='recorded_complete',correctness_qualified=True,natural_native_exit=True,
            native_exit_code=0,inputs_unchanged=True,artifact_hashes={'closed':'hash'},native_metrics=self.metrics(),process_safety={})
        with mock.patch.object(driver,'artifacts',return_value={'closed':'hash'}),mock.patch.object(driver,'validate_safety'),\
             mock.patch.object(driver.native,'read_json',return_value=self.metrics()):
            for key,value in [('native_exit_code',1),('inputs_unchanged',False),('artifact_hashes',{}),('correctness_qualified',False)]:
                broken=copy.deepcopy(child);broken[key]=value
                with self.assertRaises(RuntimeError):driver.validate_closed_worker(broken,Path('.'))

    def test_main_final_bookend_failure_clears_qualification(self):
        report=dict(status='recorded_complete',correctness_qualified=True)
        with mock.patch.object(driver.native,'bookend',side_effect=RuntimeError('source hash changed')):
            driver.finalize_inputs(report,{'bindings':{}})
        self.assertFalse(report['correctness_qualified']);self.assertEqual(report['status'],'failed')
        self.assertFalse(report['inputs_unchanged'])

    def test_outer_late_comparison_clears_imported_success(self):
        report=dict(status='recorded_complete',correctness_qualified=True)
        with mock.patch.object(driver,'compare_all',side_effect=RuntimeError('late record corruption')):
            with self.assertRaisesRegex(RuntimeError,'late record'):driver.verify_records(report,self.metrics(),Path('.'))
        self.assertFalse(report['correctness_qualified']);self.assertEqual(report['status'],'failed')

    def test_missing_reference_is_incomplete(self):
        data=self.metrics();data['queries'][1]['reference_complete']=False
        with self.assertRaisesRegex(RuntimeError,'reference'):driver.validate_metrics(data)

    def test_budget_and_teardown_are_binding(self):
        for key,value in [('host_peak_bytes',128*1024*1024+1),('source_content_peak_bytes',16*1024*1024+1),
                          ('timing_includes_source_teardown',False),('host_control_reserve_bytes',0)]:
            data=self.metrics();data['queries'][0][key]=value
            with self.assertRaises(RuntimeError):driver.validate_metrics(data)

    def test_matrix_and_scope_cannot_silently_change(self):
        for mutate in [lambda d:d['queries'].reverse(),lambda d:d.update(source_provenance=3),
                       lambda d:d.update(setup_excluded_from_queries=False),lambda d:d.update(performance_qualified=True)]:
            data=self.metrics();mutate(data)
            with self.assertRaises(RuntimeError):driver.validate_metrics(data)

    def test_pair_counts_are_independently_checked(self):
        data=self.metrics();data['queries'][1]['member_count']=125088
        with self.assertRaises(RuntimeError):driver.validate_metrics(data)

    def test_named_unseen_query_cannot_use_another_angle(self):
        data=self.metrics();data['queries'][1]['angle_degrees']=31.
        with self.assertRaisesRegex(RuntimeError,'parameters'):driver.validate_metrics(data)

    def test_reuse_matrix_starts_with_unwarmed_angle_and_has_unseen_states(self):
        queries=driver.expected_queries('reuse');names=[x[0] for x in queries]
        self.assertEqual(queries[0],('A_angle30_first',False))
        self.assertIn(('B_angle30_profiled',True),queries)
        self.assertIn(('D_angle30_profiled',True),queries)
        for suffix in ('angle31','angle32','angle45','angle60','clip37','clip38'):
            self.assertIn('A_'+suffix,names);self.assertIn('C_'+suffix,names)
        self.assertLess(names.index('C_angle30_firstbuild'),names.index('C_same_color'))
        self.assertIn('C_angle30_seed1654141',names)
        self.assertIn('A_angle30_seed1654141',names)
        first_reuse=driver.expected_queries('reuse','reuse_first')
        self.assertEqual(first_reuse[0],('C_angle30_firstbuild',False))
        self.assertEqual(set(first_reuse),set(queries))
        self.assertLess(first_reuse.index(('D_angle30_profiled',True)),first_reuse.index(('A_angle30_first',False)))

    def reuse_metrics(self):
        data=self.metrics();template=data['queries'][1];data['phase']='reuse';data['order']='baseline_first';data['queries']=[]
        data['source_identity']=dict(annotation_token=15439889346104766820,mesh_revision=1,domain_revision=1,commit_revision=1,
            page_visible_hash=2,page_structure_hash=3,page_logical_nodes=99472248)
        for i,(name,profile) in enumerate(driver.expected_queries('reuse')):
            row=copy.deepcopy(template);row.update(name=name,profile_enabled=profile,selection_query_ordinal=i,first_selection_in_process=i==0)
            row.update(driver.query_parameters(name))
            row['source_identity']=dict(data['source_identity'])
            row.update(costs={} if profile else None,query_costs={} if profile else None,predicate_costs={} if profile else None)
            if name.endswith('same_color'):row['member_count']=row['reference_member_count']=137147
            if name.endswith('angle31'):row['member_count']=row['reference_member_count']=125088
            if name.startswith(('C_','D_')):
                row.update(local_reuse=True,cache_binding_current=True,graph_bytes=20<<20,
                    graph_build_ms=800. if name=='C_angle30_firstbuild' else 0.,
                    graph=dict(builds=1,nodes=137147,contacts=500000,binding_checks=2,identity_checks=2,cache_bytes=20<<20,peak_cache_bytes=22<<20))
            data['queries'].append(row)
        data['candidate_lifetime_scope']=dict(closed=True,graph_destroyed_before_close=True,previous_results_retained=False,
            limit_bytes=128<<20,peak_bytes=80<<20,remaining_bytes_before_close=0)
        return data

    def test_reuse_joint_ownership_and_first_build_are_binding(self):
        self.assertEqual(driver.validate_metrics(self.reuse_metrics())['query_count'],22)
        for mutate in [lambda d:d['candidate_lifetime_scope'].update(closed=False),
                       lambda d:d['candidate_lifetime_scope'].update(remaining_bytes_before_close=1),
                       lambda d:d['candidate_lifetime_scope'].update(peak_bytes=(128<<20)+1),
                       lambda d:d['queries'][11].update(graph_build_ms=0),
                       lambda d:d['queries'][12]['graph'].update(builds=2),
                       lambda d:d['queries'][12]['source_identity'].update(commit_revision=2),
                       lambda d:d['queries'][12].update(cache_binding_current=False)]:
            data=self.reuse_metrics();mutate(data)
            with self.assertRaises(RuntimeError):driver.validate_metrics(data)


if __name__=='__main__':unittest.main()
