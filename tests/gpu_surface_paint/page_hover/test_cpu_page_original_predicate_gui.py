"""Large original-model evidence: bounded exact records and honest qualification."""
import copy
import json
from pathlib import Path
import struct
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

import cpu_page_original_predicate_gui as driver
import cpu_page_predicate_gui as small


def query():
    from test_cpu_page_gui import ready_state
    value = ready_state()
    value.update(predicates=True, shared_geometry=True, mode='same_color', angle_degrees=-1.,
        clip_ratio=0., clip_plane=[0., 0., 0., 0.], clip_active=False, parameter_generation=1)
    return value


def complete_checks():
    result={name:dict(pixel_visibility_qualified=True,cold_3s_target_met=True)
            for name in ('same_color','ctrl_low','ctrl_high','alt_low','alt_high')}
    result.update(empty_hit=dict(kind='inactive',stale_white_pixels=0,paint_unchanged=True),
                  zero_clip_recovery=dict(query=dict(selected=137147,edges=56345)))
    return result


class LargeEvidence(unittest.TestCase):
    def test_functional_classification_requires_all300_events_but_preserves_timing_misses(self):
        checks=complete_checks()
        streams={f'{modifier}_{hz}hz':dict(events=hz*5,requested_hz=hz,requested_seconds=5.,
                    cadence_target_met=False,warm_100ms_target_met=False)
                 for modifier in ('ctrl','alt') for hz in (10,20)}
        self.assertTrue(driver.functional_evidence_complete(checks,streams,True,True))
        self.assertFalse(driver.functional_evidence_complete(checks,streams,False,True))
        skipped={name:dict(row,events=0,status='incomplete') for name,row in streams.items()}
        self.assertFalse(driver.functional_evidence_complete(checks,skipped,True,True))
        for name in streams:
            partial=copy.deepcopy(streams);partial[name]['events']-=1
            self.assertFalse(driver.functional_evidence_complete(checks,partial,True,True))
        missing=dict(streams);missing.pop('alt_20hz')
        self.assertFalse(driver.functional_evidence_complete(checks,missing,True,True))
        for name in complete_checks():
            missing_case=complete_checks();missing_case.pop(name)
            self.assertFalse(driver.functional_evidence_complete(missing_case,streams,True,True))

    def test_cold_target_miss_cannot_be_hidden_by_passing_warm_streams(self):
        streams={f'{modifier}_{hz}hz':dict(cadence_target_met=True,warm_100ms_target_met=True)
                 for modifier in ('ctrl','alt') for hz in (10,20)}
        checks=dict(same_color=dict(cold_3s_target_met=True),ctrl_low=dict(cold_3s_target_met=False))
        targets=driver.timing_targets(checks,streams)
        self.assertFalse(targets['cold_3s_targets_met'])
        self.assertTrue(targets['continuous_targets_met'])
        self.assertFalse(targets['targets_met'])
        checks['ctrl_low']['cold_3s_target_met']=True
        self.assertTrue(driver.timing_targets(checks,streams)['targets_met'])
        self.assertFalse(driver.timing_targets({},streams)['targets_met'])

    def test_requested_raster_reference_cannot_be_omitted_from_stage_grade(self):
        checks=complete_checks()
        streams={f'{modifier}_{hz}hz':dict(events=hz*5,requested_hz=hz,requested_seconds=5.,
                    cadence_target_met=True,warm_100ms_target_met=True)
                 for modifier in ('ctrl','alt') for hz in (10,20)}
        for complete in (False,True):
            options=dict(strict_raster_required=True,strict_raster_complete=complete)
            self.assertEqual(driver.functional_evidence_complete(checks,streams,True,True,**options),complete)
            self.assertEqual(driver.timing_targets(checks,streams,**options)['targets_met'],complete)

    def test_late_failure_revokes_prior_stage_qualification(self):
        value=dict(status='passed_stage_only',functional_passed=True,targets_met=True,correctness_qualified=True,
                   performance_qualified=True,acceptance_complete=True)
        driver.revoke_qualification(value)
        self.assertTrue(all(value[key] is False for key in ('functional_passed','targets_met','correctness_qualified',
                        'performance_qualified','acceptance_complete')))

    def test_raster_budget_refusal_keeps_no_proof_and_restores_normal_frame(self):
        calls=[];app=SimpleNamespace(op=lambda name,**args:calls.append((name,args)))
        result=driver.strict_raster_case(app,query(),Path('out/new'),{},dict(reference_calls=driver.MAX_REFERENCE_CALLS))
        self.assertFalse(result['complete']);self.assertIn('budget',result['error'])
        self.assertEqual(calls,[('render',dict(observation='activity'))])

    def test_failed_reference_draw_must_be_a_skipped_candidate_frame(self):
        receipt=dict(state='failed',complete=False,error='injected failure after reference draw',
                     candidate_receipt_suppressed=True,suppressed_frame_serial=71)
        state=dict(reference_skip_receipts=[[71,3,8,8]])
        driver.validate_reference_fault(receipt,state,3)
        for change in (dict(reference_skip_receipts=[]),dict(reference_skip_receipts=[[71,3,8,9]]),
                       dict(reference_skip_receipts=[[71,4,8,8]])):
            with self.assertRaises(RuntimeError):driver.validate_reference_fault(receipt,change,3)
        with self.assertRaises(RuntimeError):driver.validate_reference_fault(dict(receipt,complete=True),state,3)

    def test_large_validator_keeps_small_caps_and_production_memory_limits(self):
        value = query()
        self.assertIs(driver.validate_ready(value), value)
        with self.assertRaises(RuntimeError): small.validate_ready(value)
        for change in (dict(selected=262145, processed=262145), dict(edges=131073, drawn_edges=131073),
                       dict(host_peak_bytes=128*1024*1024+1), dict(source_content_peak_bytes=16*1024*1024+1)):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                driver.validate_ready(dict(value, **change))

    def test_cached_ready_requires_live_bounded_session_and_complete_graph(self):
        value=dict(query(),reuse_graph=True,cache_ready=True,cache_builds=1,cache_queries=2,
                   cache_bytes=32038936,session_peak_bytes=80000000,session_live_bytes=50000000,
                   session_pending=False,session_live_leases=1,session_cancelled=1,session_fallbacks=0)
        self.assertIs(driver.validate_ready(value),value)
        for change in (dict(cache_ready=False),dict(cache_builds=0),dict(cache_queries=0),dict(cache_bytes=32*1024*1024+1),
                       dict(session_peak_bytes=128*1024*1024+1),dict(session_live_bytes=80000001),
                       dict(session_live_leases=0),dict(session_pending=True),dict(cache_bytes=True)):
            with self.subTest(change=change),self.assertRaises(RuntimeError):driver.validate_ready(dict(value,**change))

    def test_requested_reuse_mode_cannot_disappear_after_arm(self):
        token=driver.EXPECTED_REUSE.set(True)
        try:
            for value in (query(),dict(query(),reuse_graph=False)):
                with self.assertRaises(RuntimeError):driver.validate_ready(value)
        finally:driver.EXPECTED_REUSE.reset(token)

    def test_actual_stream_profile_absence_is_missing_evidence(self):
        self.assertEqual(driver.stream_profile(SimpleNamespace(),[],Path('out'),'fake'),{})
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(RuntimeError,'profile'):
                driver.stream_profile(SimpleNamespace(directory=Path(directory)),[],Path(directory),'real')

    def test_cached_gui_close_requires_actual_worker_scope_and_lease_release(self):
        state=dict(release=dict(cpu_session=dict(session_closed=True,session_valid=True,session_live_bytes=0,
                   session_peak_bytes=80000000,session_live_leases=0,cache_bytes=0)))
        driver.validate_session_release(state,True)
        for key,value in dict(session_closed=False,session_valid=False,session_live_bytes=1,
                              session_peak_bytes=134217729,session_live_leases=1,cache_bytes=1).items():
            changed=copy.deepcopy(state);changed['release']['cpu_session'][key]=value
            with self.subTest(key=key),self.assertRaises(RuntimeError):driver.validate_session_release(changed,True)
        driver.validate_session_release({},False)
        with self.assertRaises(RuntimeError):driver.validate_session_release({},True)

    def test_exact_uv_segments_merge_without_world_quantization_and_keep_duplicates(self):
        d = 1 << 31
        whole = [[5, 0, 0, d, 0, 6]]
        split = [[5, 0, 0, d//2, 0, 6], [5, d, 0, d//2, 0, 6]]
        self.assertEqual(driver.normalize_segments(whole), driver.normalize_segments(split))
        self.assertNotEqual(driver.normalize_segments(whole), driver.normalize_segments(whole*2))
        self.assertNotEqual(driver.normalize_segments(whole), driver.normalize_segments([[5, 0, 0, d, 0, 7]]))
        for bad in ([5, 0, 0, 0, 0, 6], [5, 0, 0, d+1, 0, 6], [5, True, 0, d, 0, 6],
                    [5, 0, 0, d, 1, 6], [8461756, 0, 0, d, 0, 6]):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError): driver.normalize_segments([bad])

    def test_full_comparison_rejects_partial_stale_or_unclosed_oracle(self):
        d = 1 << 31
        state = query(); state.update(selected=1, processed=1, edges=1, drawn_edges=1)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); candidate = root/'candidate'; oracle_dir = root/'oracle'
            candidate.mkdir(); oracle_dir.mkdir()
            (candidate/'members.bin').write_bytes(struct.pack('<4I', 5, 0, 0, 0))
            (candidate/'boundary.bin').write_bytes(struct.pack('<8I', 5, 0, 0, 0, 0, 0, d, 6))
            (oracle_dir/'members.jsonl').write_text('[5,0,0,0]\n', encoding='ascii')
            (oracle_dir/'segments.jsonl').write_text(json.dumps([5, 0, 0, d, 0, 6])+'\n', encoding='ascii')
            identity = {key:state[key] for key in small.PARAMETERS+('request','seed_key','source_commit_revision','source_mesh_revision')}
            identity.update(complete=True, coordinate_space='source_local', member_count=1, boundary_count=1, material=4)
            exported = dict(identity, members_path=str(candidate/'members.bin'), boundary_path=str(candidate/'boundary.bin'),
                            gpu_payload_audited=True, contour_gpu_bytes=32)
            oracle = dict(identity, members_path=str(oracle_dir/'members.jsonl'), boundary_segments_path=str(oracle_dir/'segments.jsonl'),
                          production_selector_oracle=True, candidate_members_consumed=False, baseline_closure_verified=True,
                          live_selector_materialized=False, coordinate_space='source_root_barycentric_u31')
            result = driver.compare_oracle(exported, oracle, state, candidate, oracle_dir)
            self.assertTrue(result['all_records_equal'])
            for change in (dict(request=2),dict(baseline_closure_verified=False),dict(complete=False),
                           dict(candidate_members_consumed=True),dict(member_count=2),dict(clip_ratio=.1)):
                with self.subTest(change=change), self.assertRaises(RuntimeError):
                    driver.compare_oracle(exported, dict(oracle, **change), state, candidate, oracle_dir)
            (oracle_dir/'members.jsonl').write_text('[6,0,0,0]\n', encoding='ascii')
            with self.assertRaises(RuntimeError): driver.compare_oracle(exported, oracle, state, candidate, oracle_dir)

    def test_reference_admission_failure_keeps_candidate_evidence_unqualified(self):
        calls=[]
        def op(name, **arguments):
            calls.append(arguments)
            if arguments['action']=='export': return dict(page_hover=dict(complete=True))
            raise RuntimeError('regional oracle Host admission')
        app=SimpleNamespace(op=op)
        with tempfile.TemporaryDirectory() as directory:
            result=driver.export_oracle(app,query(),Path(directory)/'case',dict(members_path='pinned-members',boundary_path='pinned-boundary'))
        self.assertFalse(result['correctness_qualified'])
        self.assertEqual(result['reference_status'],'incomplete')
        self.assertIn('Host admission',result['reference_error'])
        self.assertEqual(calls[-1]['action'],'large_predicate_oracle')
        self.assertEqual(calls[-1]['reference_members'],'pinned-members')
        self.assertNotIn('candidate_members',calls[-1])

    def test_incomplete_native_reference_without_paths_stays_unqualified(self):
        def op(name, **arguments):
            return dict(page_hover=dict(complete=False, reference_error='regional limit', reference_evidence=dict(admitted=False)))
        with tempfile.TemporaryDirectory() as directory:
            result=driver.export_oracle(SimpleNamespace(op=op),query(),Path(directory)/'case',dict(members_path='m',boundary_path='b'))
        self.assertEqual(result['reference_error'],'regional limit')
        self.assertFalse(result['correctness_qualified'])
        self.assertNotIn('comparison',result)

    def test_changed_pair_requires_all_record_reference_and_distinct_members(self):
        low=dict(correctness_qualified=True,comparison=dict(members_sha256='a'))
        high=dict(correctness_qualified=True,comparison=dict(members_sha256='b'))
        self.assertTrue(driver.changing_pair(low,high))
        self.assertFalse(driver.changing_pair(low,dict(high,correctness_qualified=False)))
        self.assertFalse(driver.changing_pair(low,low))

    def test_independent_reference_pair_survives_visual_failure_for_stream_semantic_checks(self):
        low=dict(correctness_qualified=False,reference_correctness_qualified=True,comparison=dict(members_sha256='a'))
        high=dict(correctness_qualified=False,reference_correctness_qualified=True,comparison=dict(members_sha256='b'))
        self.assertTrue(driver.reference_changing_pair(low,high))
        self.assertFalse(driver.changing_pair(low,high))
        self.assertFalse(driver.reference_changing_pair(low,dict(high,reference_correctness_qualified=False)))
        self.assertFalse(driver.reference_changing_pair(low,low))

    def test_tiny_first_pair_cannot_qualify_discovery_visibility(self):
        low=dict(pixel_visibility_qualified=False,pixels=dict(new_white_pixels=6),candidate_digest=dict(members_sha256='a'))
        high=dict(pixel_visibility_qualified=False,pixels=dict(new_white_pixels=10),candidate_digest=dict(members_sha256='b'))
        self.assertFalse(driver.visibly_changing_pair(low,high))
        high['pixel_visibility_qualified']=True
        self.assertFalse(driver.visibly_changing_pair(low,high))
        low['pixel_visibility_qualified']=True
        self.assertTrue(driver.visibly_changing_pair(low,high))
        self.assertFalse(driver.visibly_changing_pair(low,low))

    def test_wrong_material_visibility_failure_is_retained_as_unqualified_diagnostic(self):
        from PIL import Image
        from array import array
        image=Image.new('RGB',(900,300),(0,100,200));drawn=image.copy()
        for x in range(700,731):drawn.putpixel((x,150),(255,255,255))
        depth=(array('f',[.5])*270000).tobytes();report={};snapshots=dict(before='raw-before',after='raw-after')
        result=driver.contour_pixels(image,drawn,depth,depth,'alt-low',snapshots,report)
        self.assertFalse(result['pixel_visibility_qualified'])
        self.assertEqual(result['pixels']['new_white_pixels'],31)
        self.assertEqual(result['visibility_failure_kind'],'outside_seeded_material')
        self.assertEqual(report['findings'][0]['snapshots'],snapshots)
        self.assertIn('31 pixels',report['findings'][0]['error'])
        low=dict(result,candidate_digest=dict(members_sha256='a'))
        high=dict(result,candidate_digest=dict(members_sha256='b'))
        self.assertTrue(driver.diagnostic_changing_pair(low,high))
        self.assertFalse(driver.visibly_changing_pair(low,high))
        for x in range(701,731):drawn.putpixel((x,150),(0,100,200))
        tiny=driver.contour_pixels(image,drawn,depth,depth,'tiny',snapshots,report)
        self.assertFalse(driver.diagnostic_changing_pair(dict(tiny,candidate_digest=dict(members_sha256='a')),high))
        with self.assertRaises(RuntimeError):
            driver.contour_pixels(image,drawn,depth,b'bad-depth','bad-depth',snapshots,report)
        with patch.object(driver,'visible_contour',side_effect=AssertionError('unrelated assertion')):
            with self.assertRaisesRegex(AssertionError,'unrelated assertion'):
                driver.contour_pixels(image,drawn,depth,depth,'unknown',snapshots,report)

    def test_any_retained_pixel_finding_blocks_functional_and_overall_target_promotion(self):
        checks=dict(same_color=dict(pixel_visibility_qualified=True,cold_3s_target_met=True))
        streams={f'{modifier}_{hz}hz':dict(events=hz*5,requested_hz=hz,requested_seconds=5.,
                    cadence_target_met=True,warm_100ms_target_met=True)
                 for modifier in ('ctrl','alt') for hz in (10,20)}
        findings=[dict(kind='strict_pixel_visibility_failure',error='2 wrong-material pixels')]
        self.assertFalse(driver.functional_evidence_complete(checks,streams,True,True,findings=findings))
        targets=driver.timing_targets(checks,streams,findings=findings)
        self.assertTrue(targets['cold_3s_targets_met'])
        self.assertTrue(targets['continuous_targets_met'])
        self.assertFalse(targets['targets_met'])

    def test_control_discovery_prefers30_degrees_and_skips_a_changed_but_tiny_pair(self):
        angles=[]; current=[30]
        app=SimpleNamespace(deadline=1000.,op=lambda *a,**k:dict(activity=dict(painter=dict(
            mode='edge_detection',angle_degrees=float(current[0]),clip_ratio=0.))))
        def set_angle(app,point,angle): current[0]=angle;angles.append(angle)
        def wheel(app,x,y,rotation,**kwargs):
            current[0]+=1 if rotation>0 else -1;angles.append(current[0])
            return dict(parameters=dict(mode='edge_detection',angle_degrees=float(current[0]),clip_ratio=0.),activity={})
        def probe(app,point,parameters,output,name):
            return dict(kind='ready',actual_parameters=parameters,candidate_digest=str(current[0]),seed_inside_original_component=True)
        report=dict(pair_search=dict(control=[]))
        with patch.object(driver.time,'monotonic',return_value=0.),patch.object(driver,'set_angle',side_effect=set_angle),\
             patch.object(driver.small,'send_wheel',side_effect=wheel),patch.object(driver.small,'stationary_input'),\
             patch.object(driver,'probe',side_effect=probe),patch.object(driver,'visibility_precheck',side_effect=[False,True]):
            pair=driver.find_control_pair(app,dict(x=900,y=500),{},Path('unused'),{}, {},report)
        self.assertEqual(angles,[30,31,32])
        self.assertEqual([row['actual_parameters']['angle_degrees'] for row in pair],[31.,32.])
        self.assertEqual(len(report['pair_search']['control']),3)

    def test_visibility_precheck_uses_no_reference_calls_or_accepted_semantic_cases(self):
        low=dict(pixel_visibility_qualified=True,pixels=dict(new_white_pixels=31),candidate_digest=dict(members_sha256='a'))
        high=dict(pixel_visibility_qualified=True,pixels=dict(new_white_pixels=32),candidate_digest=dict(members_sha256='b'))
        report=dict(semantic_cases={},reference_calls=1); record={}
        with patch.object(driver.small,'send_wheel',return_value=dict(activity={})),\
             patch.object(driver.small,'stationary_input'),patch.object(driver,'semantic_case',side_effect=[low,high]) as semantic:
            self.assertTrue(driver.visibility_precheck(None,dict(x=900,y=500),{},Path('unused'),'check',{}, {},report,'alt',record))
        self.assertTrue(all(call.kwargs['qualify'] is False for call in semantic.call_args_list))
        self.assertFalse(record['candidate_visibility_precheck']['oracle_requested'])
        self.assertEqual(report,dict(semantic_cases={},reference_calls=1))

    def test_wheel_transition_cannot_republish_previous_ready_generation(self):
        before=query(); event=dict(parameters=dict(mode='edge_detection',angle_degrees=90.,clip_ratio=0.))
        after=dict(before,request=4,current_request=4,parameter_generation=2,mode='edge_detection',angle_degrees=90.,cancelled=1)
        before['cancelled']=0
        driver.validate_transition(before,after,event)
        for change in (dict(request=3),dict(parameter_generation=1),dict(cancelled=0),dict(angle_degrees=89.)):
            with self.subTest(change=change),self.assertRaises(RuntimeError):
                driver.validate_transition(before,dict(after,**change),event)

    def test_gui01_waiting_without_work_advances_request_without_counting_a_worker_cancellation(self):
        # GUI01 Ctrl20Hz event72: the previous contour was retiring before any new worker existed.
        before=query(); before.update(state='waiting_source_setup',ready=False,dirty=True,source_current=False,
            request=157,current_request=157,parameter_generation=141,cancelled=148,angle_degrees=3.,mode='edge_detection',seed_key=None,
            selected=0,processed=0,edges=0,drawn_edges=0,gpu_outline_buffer=0,gpu_outline_bytes=0,draws=441)
        after=query(); after.update(request=158,current_request=158,parameter_generation=142,cancelled=148,angle_degrees=4.,
            mode='edge_detection',selected=36,processed=36,edges=36,drawn_edges=36,gpu_outline_buffer=63)
        event=dict(parameters=dict(mode='edge_detection',angle_degrees=4.,clip_ratio=0.))
        driver.validate_transition(before,after,event)
        for change in (dict(state='ready',ready=True),dict(state='pending'),dict(selected=1),dict(processed=1),
                       dict(edges=1),dict(drawn_edges=1),dict(gpu_outline_buffer=1),dict(gpu_outline_bytes=32),
                       dict(seed_key=[1046698,0,0,0]),dict(source_current=True)):
            with self.subTest(before_change=change),self.assertRaises(RuntimeError):
                driver.validate_transition(dict(before,**change),after,event)
        for change in (dict(request=157),dict(parameter_generation=141),dict(current_request=157),
                       dict(source_current=False),dict(angle_degrees=3.)):
            with self.subTest(after_change=change),self.assertRaises(RuntimeError):
                driver.validate_transition(before,dict(after,**change),event)

    def test_stationary_empty_hit_keeps_old_scalars_without_certifying_an_old_ready_query(self):
        before=query(); event=dict(parameters=dict(mode='same_color',angle_degrees=-1.,clip_ratio=.21))
        inactive=dict(before,ready=False,state='inactive',drawn_edges=0)
        driver.validate_transition(before,inactive,event)
        with self.assertRaises(RuntimeError): driver.validate_transition(before,dict(inactive,drawn_edges=4),event)

    def test_interrupted_stream_keeps_partial_rows_without_claiming_a_shorter_pass(self):
        def interrupted(app,point,hz,modifier,output,name,signatures,rows,start):
            rows.append(dict(index=0,current=False,event_us=1,drawn_us=1))
            raise RuntimeError('query rejected')
        with tempfile.TemporaryDirectory() as directory,patch.object(driver,'_stream',side_effect=interrupted):
            output=Path(directory)
            with self.assertRaisesRegex(RuntimeError,'query rejected'):
                driver.stream(None,None,20,'control',output,'ctrl',[])
            saved=json.loads((output/'ctrl-stream.json').read_text())
            self.assertEqual(len(saved),1)
            self.assertFalse(saved[0]['current'])

    def test_large_white_scope_stays_explicit_without_raising_small_fixture_limit(self):
        from PIL import Image
        from test_cpu_page_predicate_gui import ModelProjectionWhiteScope
        state=ModelProjectionWhiteScope().state(); state['volumes'][0]['source_facets']=8461756
        image=Image.new('RGB',(1600,1000))
        with self.assertRaises(RuntimeError): small.source_projection_receipt(state,image)
        self.assertEqual(driver.source_projection_receipt(state,image)['source_facets'],8461756)

    def test_full_stream_requires_actual_current_receipt_but_keeps_reference_qualification_separate(self):
        clock=[0.]; state=query(); state.update(mode='edge_detection',angle_degrees=30.,cancelled=0,selected=1,processed=1,edges=1,drawn_edges=1)
        point=dict(x=900,y=500); event_clock=[0]
        def activity():
            return dict(schema='gpu_paint_input_activity_v1',native_pid=73,scene=dict(frame_serial=state['draws']),
                ui=dict(input=dict(mouse_pos=point,mouse_down_0=False,want_capture_mouse=False)))
        def op(name,**arguments):
            clock[0]+=.001
            if name=='render':
                state['draws']+=1
                state['draw_receipts']=[dict(frame_serial=state['draws'],draws=state['draws'],contour_buffer=state['gpu_outline_buffer'],
                    drawn_us=event_clock[0]+20000,**{key:state[key] for key in ('request','parameter_generation','angle_degrees','clip_ratio',
                    'clip_plane','clip_active','selected','edges','drawn_edges','seed_key','source_mesh_revision','source_commit_revision',
                    'borrowed_position_buffer','borrowed_index_buffer')})]
            return dict(page_hover=copy.deepcopy(state),activity=activity())
        def wheel(app,x,y,rotation,**arguments):
            state['angle_degrees']+=1 if rotation>0 else -1
            for key in ('request','current_request','parameter_generation','cancelled'): state[key]+=1
            event_clock[0]=round(clock[0]*1000000)+10000
            return dict(parameters=small.ui_parameters(state),activity=activity(),
                        dispatch=dict(started_us=event_clock[0],finished_us=event_clock[0]+5000))
        with tempfile.TemporaryDirectory() as directory,patch.object(driver.time,'monotonic',side_effect=lambda:clock[0]),\
             patch.object(driver.time,'sleep',side_effect=lambda delay:clock.__setitem__(0,clock[0]+delay)),\
             patch.object(small,'send_wheel',side_effect=wheel):
            result=driver.stream(SimpleNamespace(op=op,process=SimpleNamespace(pid=73)),point,10,'control',Path(directory),'full',[])
            rows=json.loads((Path(directory)/'full-stream.json').read_text())
        self.assertEqual(result['events'],50)
        self.assertEqual(result['missed_current_updates'],0)
        self.assertTrue(result['warm_100ms_target_met'])
        self.assertFalse(result['independently_qualified_pair'])
        self.assertTrue(all(row['current'] and row['correctness_qualified'] is False for row in rows))
        # RPC clocks are wall intervals for the individual commands, separate
        # from the native handler-to-draw receipts used by grade_stream.
        self.assertTrue(all(row['render_rpc_ms'] and row['state_rpc_ms'] for row in rows))
        self.assertTrue(all(abs(value-1.)<1e-6 for row in rows
                            for field in ('render_rpc_ms','state_rpc_ms') for value in row[field]))

    def test_cached_arm_is_explicit_and_never_silently_uses_uncached_engine(self):
        calls=[]
        app=SimpleNamespace(op=lambda name,**args:(calls.append((name,args)) or dict(page_hover=dict(
            armed=True,predicates=True,reuse_graph=args.get('reuse',False)))))
        driver.arm_engine(app,Path('shaders'),False)
        self.assertFalse(calls[-1][1]['reuse'])
        driver.arm_engine(app,Path('shaders'),True)
        self.assertTrue(calls[-1][1]['reuse'])
        stale=SimpleNamespace(op=lambda *a,**k:dict(page_hover=dict(armed=True,predicates=True,reuse_graph=False)))
        with self.assertRaises(RuntimeError):driver.arm_engine(stale,Path('shaders'),True)

    def test_pipeline_and_vertex_capture_arm_flags_are_explicit_and_bound(self):
        calls=[]
        def op(name,**args):
            calls.append(args)
            return dict(page_hover=dict(armed=True,predicates=True,reuse_graph=True,
                pipeline_diagnostics=args.get('pipeline_diagnostics',False),capture_vertices=args.get('capture_vertices',False)))
        driver.arm_engine(SimpleNamespace(op=op),Path('shaders'),True,pipeline_costs=True,capture_vertices=True)
        self.assertTrue(calls[-1]['pipeline_diagnostics']);self.assertTrue(calls[-1]['capture_vertices'])
        stale=SimpleNamespace(op=lambda *a,**k:dict(page_hover=dict(armed=True,predicates=True,reuse_graph=True,
                         pipeline_diagnostics=False,capture_vertices=False)))
        with self.assertRaises(RuntimeError):
            driver.arm_engine(stale,Path('shaders'),True,pipeline_costs=True,capture_vertices=True)

    def test_live_profile_excludes_uncommitted_tail_but_rejects_complete_malformed_record(self):
        complete=('clock=steady_us pid=73 ts_us=120 phase=gpu_paint_render_frame mesh_idx=0 '
                  'render_count=1 render_path=large_exact_committed_cached_background '
                  'hover_cache_hit=1 draw_calls=0 submitted_vertices=0 model_body_draw=0\n')
        # Even an independently parseable record is uncommitted until newline.
        tail=complete.replace('render_count=1','render_count=2').rstrip('\n').encode('utf-8')
        rows=[dict(event_us=100,handler_finished_us=110,drawn_us=100,current=False)]
        real_attribution=driver.attribute_frames
        with tempfile.TemporaryDirectory() as directory:
            output=Path(directory);profile=output/'paint.profile.log'
            app=SimpleNamespace(directory=output,process=SimpleNamespace(pid=73),
                op=lambda *a,**k:dict(activity=dict(observed_us=200)))
            profile.write_bytes(complete.encode('utf-8')+tail)
            with patch.object(driver,'attribute_frames',wraps=real_attribution) as observed:
                summary=driver.stream_profile(app,rows,output,'tail')
            self.assertEqual(observed.call_args.args[0],complete)
            self.assertEqual(summary['uncommitted_profile_tail_bytes'],len(tail))
            self.assertFalse(summary['profile_reads_in_timing'])
            evidence=json.loads(Path(summary['profile_path']).read_text())
            self.assertEqual(evidence['events'][0]['render_counts'],[1])
            self.assertEqual(evidence['attributed_frame_count'],1)

            # Once committed, a bad related line must reach the strict parser;
            # trimming must not become a generic skip-malformed-record policy.
            malformed='phase=gpu_paint_render_frame clock=steady_us pid=73\n'
            profile.write_bytes((complete+malformed).encode('utf-8')+tail)
            with patch.object(driver,'attribute_frames',wraps=real_attribution) as observed:
                with self.assertRaises(ValueError):
                    driver.stream_profile(app,rows,output,'malformed')
            self.assertEqual(observed.call_args.args[0],complete+malformed)
            self.assertFalse((output/'malformed-profile.json').exists())


if __name__ == '__main__': unittest.main()
