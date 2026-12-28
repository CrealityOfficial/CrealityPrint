import copy
import unittest
import json
import tempfile
from pathlib import Path

import pipeline_evidence as evidence


def ready():
    names=('preflight','shader_read','buffer_create_bind','buffer_data','bindings','fence_create_flush','wait_loop')
    costs=dict(schema='cpu_contour_upload_costs_v1',enabled=True,complete=True,capture_vertices=False,
               begin_us=170,end_us=190,clock_reads=20,wait_polls=2,already_signaled=0,condition_satisfied=1,
               timeouts=1,wait_failed=0,last_wait_status=0x911c)
    costs.update({name:dict(calls=1,ns=1000) for name in names})
    costs['shader']=dict(clock_reads=8,setup=dict(calls=3,ns=1000),compile=dict(calls=2,ns=2000),link=dict(calls=1,ns=1000))
    costs.update(wait_guard=dict(calls=2,ns=100),wait_call=dict(calls=2,ns=700))
    costs['exclusive_phase_sum_ns']=11000
    timeline=dict(enabled=True,request=5,parameter_generation=3,session_id=7,outcome='drawn',request_us=100,
                  submit_us=110,worker_start_us=120,worker_finish_us=150,publish_us=155,gui_poll_us=160,
                  upload_begin_us=165,upload_end_us=195,first_draw_us=200)
    ring=dict(records=[copy.deepcopy(timeline)],total=1,overwritten=0,capacity=16)
    return dict(request=5,parameter_generation=3,edges=1,pipeline_diagnostics=True,capture_vertices=False,
                upload_costs=costs,pipeline_timeline=timeline,worker_history=ring,
                pipeline_history=dict(records=[],total=0,overwritten=0,capacity=16))


class PipelineEvidence(unittest.TestCase):
    def test_disjoint_costs_and_request_gaps_keep_wait_children_separate(self):
        result=evidence.validate_pipeline(ready(),expected_capture=False)
        self.assertEqual(result['exclusive_phase_sum_ns'],11000)
        self.assertEqual(result['upload_wall_us'],20)
        self.assertEqual(result['worker_to_gui_us'],10)
        self.assertEqual(result['submit_to_start_us'],10)
        self.assertFalse(result['gui_fps_measured'])

    def test_corrupt_costs_identity_clock_order_and_missing_records_reject(self):
        mutations=[('pipeline_timeline',dict(request=4)),('pipeline_timeline',dict(worker_start_us=151)),
                   ('upload_costs',dict(complete=False)),('upload_costs',dict(exclusive_phase_sum_ns=11800)),
                   ('upload_costs',dict(wait_polls=1)),('upload_costs',dict(wait_failed=1)),
                   ('upload_costs',dict(last_wait_status=0x911b)),('worker_history',dict(overwritten=1)),
                   ('worker_history',dict(records=[])),('pipeline_history',dict(capacity=32))]
        for field,changes in mutations:
            value=ready();value[field].update(changes)
            with self.subTest(field=field,changes=changes),self.assertRaises(ValueError):
                evidence.validate_pipeline(value,expected_capture=False)
        value=ready();value['upload_costs']['wait_call']['ns']=2000
        with self.assertRaises(ValueError):evidence.validate_pipeline(value,expected_capture=False)

    def test_vertex_linkage_flag_cannot_drift(self):
        value=ready()
        with self.assertRaises(ValueError):evidence.validate_pipeline(value,expected_capture=True)
        value['capture_vertices']=True;value['upload_costs']['capture_vertices']=True
        evidence.validate_pipeline(value,expected_capture=True)

    def test_default_summary_does_not_pretend_to_export_all_gui_records(self):
        value=ready();value['pipeline_history']=dict(total=19,overwritten=3,capacity=16,details_in_default_observation=False)
        evidence.validate_pipeline(value,expected_capture=False)
        del value['pipeline_history']['details_in_default_observation']
        with self.assertRaises(ValueError):evidence.validate_pipeline(value,expected_capture=False)

    def test_compact_worker_history_preserves_column_and_current_request_identity(self):
        value=ready();row=value['pipeline_timeline']
        columns=['request','parameter_generation','session_id','request_us','submit_us','worker_start_us',
                 'worker_finish_us','publish_us','outcome']
        value['worker_history'].update(columns=columns,records=[[row[key] for key in columns]])
        evidence.validate_pipeline(value,expected_capture=False)
        value['worker_history']['columns']=columns[::-1]
        with self.assertRaises(ValueError):evidence.validate_pipeline(value,expected_capture=False)

    def test_closed_protocol_deduplicates_requests_but_rejects_cost_drift(self):
        state=ready();state.update(ready=True,mode='edge_detection',angle_degrees=30.,clip_ratio=0.)
        def reply(value):return json.dumps(dict(kind='response',value=dict(payload=dict(payload=dict(page_hover=value)))))+'\n'
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'protocol.jsonl';path.write_text(reply(state)*2,encoding='utf-8')
            rows=evidence.collect_protocol(path,expected_capture=False)
            self.assertEqual(len(rows),1)
            result=evidence.summarize(rows)
            self.assertEqual(result['groups']['edge_detection']['median']['publish_to_gui_us'],5)
            self.assertFalse(result['gui_fps_measured'])
            changed=copy.deepcopy(state);changed['pipeline_timeline']['first_draw_us']+=1
            path.write_text(reply(state)+reply(changed),encoding='utf-8')
            with self.assertRaises(ValueError):evidence.collect_protocol(path,expected_capture=False)


if __name__=='__main__':unittest.main()
