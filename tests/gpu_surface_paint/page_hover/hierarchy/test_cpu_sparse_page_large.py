"""Large-cost parser regressions; no GL or original asset needed."""
import copy
import unittest
import run_cpu_sparse_page as driver


def metrics():
    costs={key: 1 for key in driver.COST_FIELDS};costs['page_calls']=0
    rows=[dict(name=name,complete=True,cpu_selection_ms=2.0,host_peak_bytes=4096,
        source_provenance=3,member_count=1,boundary_count=0,page_reads=0,
        seed=[1141818,0,0,0] if name!='new_stroke' else [0,0,0,0],material=5 if name=='new_stroke' else 4,
        registered_groups=0,cursor_cache_peak_bytes=0,costs=costs if name=='profiled' else None)
        for name in ('baseline','profiled','new_stroke')]
    return dict(schema='gpu_fill_current_page_large_cost_v1',status='recorded_complete',
        endpoint=driver.ENDPOINT,acceptance_complete=False,gui_tested=False,
        full_snapshot_prepared=False,original_annotation_retained=True,wire_roots_disjoint=True,
        material5_previously_unused=True,history_transactions=1,semantic_identity_changed=True,
        source_provenance=3,canonical_nodes=99472248,facets=8461756,vertices=4244886,
        annotation_token=15439889346104766820,queries=rows,work_prefix_drained=True,
        wire_segments=3,work_applied_segments=3,work_update_serial=1)


class LargeCostParser(unittest.TestCase):
    def test_complete_is_diagnostic_only(self):
        result=driver.validate_large_metrics(metrics())
        self.assertTrue(result['selection_complete'])
        self.assertFalse(result['correctness_qualified']) # needs closed all-record comparison
        self.assertFalse(result['performance_qualified'])
        self.assertFalse(result['acceptance_complete'])

    def test_timeout_retains_cost_but_cannot_qualify_correctness(self):
        data=metrics();data['status']='recorded_incomplete'
        data['queries'][1].update(complete=False,error='CPU sparse Page request deadline',member_count=0,boundary_count=0)
        result=driver.validate_large_metrics(data)
        self.assertFalse(result['selection_complete'])
        self.assertFalse(result['correctness_qualified'])
        self.assertEqual(result['status'],'recorded_incomplete')
        data['status']='recorded_complete'
        with self.assertRaises(RuntimeError):driver.validate_large_metrics(data)

    def test_missing_proof_profile_and_bad_scope_fail(self):
        for key,value in [('wire_roots_disjoint',False),('full_snapshot_prepared',True),
                          ('original_annotation_retained',False),('material5_previously_unused',False),
                          ('history_transactions',0),('source_provenance',2),('canonical_nodes',1),
                          ('acceptance_complete',True),('work_prefix_drained',False),
                          ('work_applied_segments',0),('work_applied_segments',2),('work_update_serial',0)]:
            data=metrics();data[key]=value
            with self.subTest(key=key),self.assertRaises(RuntimeError):driver.validate_large_metrics(data)
        for change in ('missing','negative','partial'):
            data=metrics()
            if change=='missing': del data['queries'][1]['costs'][driver.COST_FIELDS[0]]
            if change=='negative': data['queries'][1]['costs'][driver.COST_FIELDS[0]]=-1
            if change=='partial': data['queries'].pop()
            with self.subTest(change=change),self.assertRaises(RuntimeError):driver.validate_large_metrics(data)

    def test_large_mode_explicit_and_bounded(self):
        args=driver.parse_args(['--build-dir','.','--output','out/new','--large-cost'])
        self.assertTrue(args.large_cost)
        self.assertEqual(driver.LARGE_TIMEOUT_MS,900000)
        self.assertFalse(driver.parse_args(['--build-dir','.','--output','out/new']).large_cost)

if __name__=='__main__':unittest.main()
