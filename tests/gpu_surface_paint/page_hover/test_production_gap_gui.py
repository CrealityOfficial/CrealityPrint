"""Offline contract checks, never substitutes for the owned production GUI run."""
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch
from types import SimpleNamespace
from array import array
from contextlib import ExitStack
from PIL import Image

import production_gap_gui as driver


def ready(**changes):
    return dict(dict(production=True, attached=True, state='ready', threshold=.2,
        source_commit_revision=1, request=3, analysis_builds=1, analysis_reuses=0,
        scanned_roots=4, small_components=2, candidate_cells=4, host_peak_bytes=8192,
        page_reads=1, analysis_ms=1., plan_ms=.1, preview_draws=2, preview_generation=3, error=''), **changes)


def wheel(*, control=True, **changes):
    before = dict(mode='gap', gap_area=.2, clip_ratio=0., angle_degrees=30.)
    after = dict(before, **({'gap_area':.4} if control else {'clip_ratio':.01}))
    value = dict(schema='native_wx_mouse_dispatch_v1', clock='steady_clock_us',
        native_pid=41, event='wheel', x=700, y=300, rotation=120, delta=120,
        wheel_axis='vertical', alt=not control, control=control, shift=False,
        owned=True, owned_event=True, started_us=10, finished_us=12,
        fill_parameters_before=before, fill_parameters_after=after)
    value.update(changes)
    return dict(mouse_dispatch=value, activity=dict(painter=after))


def state(materialized=False):
    return dict(painter=dict(selectors=[dict(source_geometry_deferred=not materialized,
        paint_state_deferred=not materialized)], meshes=[dict(residency_semantic_valid=True,
        residency_semantic=dict(version=2, roots=4, nodes=2, default_state=0,
            structure_hash=11, visible_hash=12))]))


def wireframe_key(before=False, **changes):
    value=dict(schema='native_wx_key_dispatch_v1',clock='steady_clock_us',native_pid=41,
        event='press',key='return',alt=True,shift=True,control=False,owned=True,owned_event=True,
        started_us=10,finished_us=12,wireframe_before=before,wireframe_after=not before)
    value.update(changes)
    return dict(key_dispatch=value)


def model_images():
    original=Image.new('RGBA',(640,4),(0,255,0,255))
    changed=original.copy();changed.paste((0,0,0,255),(620,0,640,4))
    depth=array('f',[1.]*(640*4))
    for y in range(4):
        for x in range(620,640):depth[y*640+x]=.5
    return ({},original,depth.tobytes()),({},changed,depth.tobytes())


def commit_profile():
    return '\n'.join((
        'pid=41 seq=1 phase=gpu_paint_region_queue operation=2 result=accepted queue_id=7',
        'clock=steady_us pid=41 seq=2 ts_us=100 phase=gpu_paint_queue result=sealed queue_id=7',
        'clock=steady_us pid=41 seq=3 ts_us=110 phase=gpu_paint_queue result=executing queue_id=7 stroke_id=9',
        'clock=steady_us pid=41 seq=4 ts_us=120 phase=gpu_paint_paged_store_draw mesh_idx=0 loaded_blocks=3 uploaded_bytes=64 staged_bytes=64 page_prepare_us=20 block_load_cpu_us=10',
        'clock=steady_us pid=41 seq=5 ts_us=140 phase=gpu_paint_render_frame mesh_idx=0 render_count=2 render_path=page',
        'clock=steady_us pid=41 seq=6 ts_us=300 phase=gpu_paint_queue result=committed queue_id=7 stroke_id=9'))


def tiny_commit_profile():
    return '\n'.join((
        'clock=steady_us pid=41 seq=1 ts_us=100 phase=gpu_paint_queue result=sealed queue_id=7',
        'clock=steady_us pid=41 seq=2 ts_us=105 phase=gpu_paint_region_queue operation=2 result=accepted queue_id=7',
        'clock=steady_us pid=41 seq=3 ts_us=110 phase=gpu_paint_queue result=executing queue_id=7 stroke_id=9',
        'clock=steady_us pid=41 seq=4 ts_us=120 phase=gpu_paint_paged_store_draw mesh_idx=0 stroke_id=9 result=submitted source_facets=4 batches=1 roots_submitted=4 render_count=337 loaded_blocks=3 uploaded_bytes=64 staged_bytes=64 page_prepare_us=20 block_load_cpu_us=10 consumer_poll_failed=0',
        'clock=steady_us pid=41 seq=5 ts_us=140 phase=gpu_paint_live_frame_route mesh_idx=0 stroke_id=9 route_frame=1 gpu_render_count=337 cpu_render_count=0 rendered_with_gpu=1 provisional_display=0 selected_source=working renderer_path_state=gpu working_failed=0 capacity_blocked=0 hierarchy_fault_latched=0 exact_legacy_baseline_rendered=0',
        'clock=steady_us pid=41 seq=6 ts_us=200 phase=gpu_paint_paged_store_draw mesh_idx=0 stroke_id=0 result=submitted source_facets=4 batches=1 roots_submitted=4 render_count=338 loaded_blocks=2 uploaded_bytes=32 staged_bytes=32 page_prepare_us=8 block_load_cpu_us=4 consumer_poll_failed=0',
        'clock=steady_us pid=41 seq=7 ts_us=300 phase=gpu_paint_queue result=committed queue_id=7 stroke_id=9'))


def large_cost_record(**changes):
    row=dict(phase='gpu_paint_page_gap_costs',result='complete',pid=41,seq=20,ts_us=200,
        request=3,source_commit_revision=1,threshold=.2,
        clock='steady_us',analysis_ms=100.,roots=8461756,leaves=81250915,enumerated_nodes=105513968,
        enumeration_batches=9000000,enumeration_reloads=120,contact_frames=300,contact_seek_steps=180,
        page_reads=12,memo_hits=20,memo_entries=16,authority_calls=64,check_calls=640,host_peak_bytes=20000000)
    row.update(changes)
    return ' '.join(f'{key}={value}' for key,value in row.items())


class GapEvidenceTests(unittest.TestCase):
    def test_ready_requires_complete_current_bounded_production_analysis(self):
        self.assertEqual(driver.validate_ready(ready(), .2, 4)['candidate_cells'], 4)
        for change in (dict(state='pending'), dict(production=False), dict(attached=False),
                       dict(error='cancelled'), dict(scanned_roots=3), dict(request=True),
                       dict(source_commit_revision=0), dict(host_peak_bytes=128*1024*1024+1),
                       dict(threshold=.4), dict(analysis_ms=float('nan')),
                       dict(preview_draws=0),dict(preview_generation=2)):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                driver.validate_ready(ready(**change), .2, 4)

    def test_zero_threshold_is_allowed_without_global_scan(self):
        self.assertEqual(driver.validate_ready(ready(threshold=0., scanned_roots=0,
            candidate_cells=0, small_components=0, analysis_builds=0), 0., 4)['candidate_cells'], 0)

    def test_real_wheel_checks_modifier_actual_parameter_and_painter(self):
        for control in (True, False):
            self.assertEqual(driver.validate_wheel(wheel(control=control), 41, (700,300), 120,
                                                  control=control)['rotation'],120)
        for change in (dict(native_pid=42), dict(owned_event=False), dict(alt=True),
                       dict(finished_us=9), dict(fill_parameters_after=dict(mode='gap',gap_area=.3,
                            clip_ratio=0.,angle_degrees=30.))):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                driver.validate_wheel(wheel(**change),41,(700,300),120,control=True)

    def test_clip_cannot_change_threshold_or_fill_angle(self):
        for field,value in (('gap_area',.4),('angle_degrees',31.)):
            reply=wheel(control=False);reply['mouse_dispatch']['fill_parameters_after'][field]=value
            with self.assertRaises(RuntimeError):
                driver.validate_wheel(reply,41,(700,300),120,control=False)

    def test_profile_rejects_legacy_materialization_and_wrong_pid_does_not_count(self):
        for phase in ('gpu_paint_fill_exact_prepare','gpu_paint_hierarchy_legacy_selector_preflight',
                      'gpu_paint_test_page_fill'):
            with self.assertRaises(RuntimeError):driver.validate_profile(f'pid=41 phase={phase}',41)
            self.assertEqual(driver.validate_profile(f'pid=42 phase={phase}',41),[])

    def test_dependency_failure_keeps_raw_actual_state(self):
        app=SimpleNamespace(state=Mock(return_value=state(True)),process=SimpleNamespace(pid=41))
        report={}
        with patch.object(driver,'click_item'),patch.object(driver,'profile_text',return_value=''),self.assertRaises(RuntimeError):
            driver.dependency_check(app,report)
        self.assertEqual(report['gap_dependency_state'],state(True))

    def test_fixture_is_closed_and_real_archive_encodes_the_two_colors(self):
        with tempfile.TemporaryDirectory() as directory:
            fixture=Path(directory)/'gap.3mf'
            driver.write_fixture(fixture)
            observed=driver.read_fixture_states(fixture)
            self.assertEqual(observed['states'],[0,0,2,2])
            self.assertEqual(observed['triangles'],4)
            self.assertLess(max(observed['component_areas']),.2)
            self.assertGreater(min(observed['component_areas']),0.)
            self.assertTrue(observed['closed_reciprocal'])

    def test_saved_swap_is_verified_per_source_face_not_only_counts(self):
        source=dict(states=[0,0,2,2],triangles=4,component_areas=[.1,.12],closed_reciprocal=True)
        correct=dict(source,states=[2,2,0,0])
        self.assertTrue(driver.verify_swap(source,correct)['all_roots_swapped'])
        for states in ([0,0,2,2],[2,0,2,0],[0,0,0,0],[2,2,0]):
            with self.assertRaises(RuntimeError):driver.verify_swap(source,dict(correct,states=states))

    def test_polling_uses_activity_and_one_full_checkpoint(self):
        values=iter([ready(state='pending'),ready()])
        def op(name,**args):
            self.assertEqual(args,dict(observation='activity'))
            return dict(page_gap=next(values)) if name=='page_gap' else dict(activity=dict(
                painter=dict(failed=False),notifications=[]))
        app=SimpleNamespace(op=Mock(side_effect=op),state=Mock(return_value=state()),deadline=float('inf'))
        with patch.object(driver.time,'sleep'):
            self.assertEqual(driver.wait_ready(app,.2,4)['candidate_cells'],4)
        app.state.assert_called_once_with()

    def test_cpu_ready_waits_for_the_current_actual_gpu_draw(self):
        values=iter([ready(preview_draws=0,preview_generation=0),ready(preview_generation=2),ready()])
        def op(name,**args):
            return dict(page_gap=next(values)) if name=='page_gap' else dict(activity=dict(
                painter=dict(failed=False),notifications=[]))
        app=SimpleNamespace(op=Mock(side_effect=op),state=Mock(return_value=state()),deadline=float('inf'))
        with patch.object(driver.time,'sleep'):
            self.assertEqual(driver.wait_ready(app,.2,4)['preview_generation'],3)
        self.assertEqual(sum(call.args==('page_gap',) for call in app.op.call_args_list),3)

    def test_preview_requires_model_color_change_at_identical_depth(self):
        original=Image.new('RGBA',(640,4),(0,255,0,255))
        changed=original.copy();changed.paste((0,0,255,255),(620,0,640,4))
        depth=array('f',[1.]*(640*4))
        for y in range(4):
            for x in range(620,640):depth[y*640+x]=.5
        raw=depth.tobytes()
        result=driver.preview_image_evidence(({},original,raw),({},changed,raw))
        self.assertEqual(result['model_rgba_changed_pixels'],80)
        ui_only=original.copy();ui_only.paste((0,0,255,255),(0,0,100,4))
        with self.assertRaises(RuntimeError):
            driver.preview_image_evidence(({},original,raw),({},ui_only,raw))
        depth[-1]=.4
        with self.assertRaises(RuntimeError):
            driver.preview_image_evidence(({},original,raw),({},changed,depth.tobytes()))

    def test_wireframe_key_requires_owned_real_shortcut_and_actual_toggle(self):
        for before in (False,True):
            self.assertEqual(driver.validate_wireframe_key(wireframe_key(before),41,before)['wireframe_after'],not before)
        for change in (dict(native_pid=42),dict(owned_event=False),dict(alt=False),dict(control=True),
                       dict(shift=False),dict(key='space'),dict(event='state'),dict(finished_us=9),
                       dict(wireframe_before=True),dict(wireframe_after=False),dict(wireframe_after=1)):
            with self.subTest(change=change),self.assertRaises(RuntimeError):
                driver.validate_wireframe_key(wireframe_key(**change),41,False)

    def test_wireframe_cycle_uses_actual_keys_preserves_page_and_records_both_images(self):
        off,on=model_images();report={}
        app=SimpleNamespace(op=Mock(side_effect=[wireframe_key(),wireframe_key(True)]),
            process=SimpleNamespace(pid=41),state=Mock(return_value=state()))
        with patch.object(driver,'capture',side_effect=[off,on,off]),patch.object(driver,'wait_ready',
                side_effect=[ready(preview_draws=3),ready(preview_draws=4)]):
            driver.wireframe_cycle(app,Path('owned'),report,4,ready())
        self.assertEqual(len(report['wireframe']['toggles']),2)
        self.assertTrue(report['wireframe']['complete_page_unchanged'])
        self.assertEqual([item['image']['model_rgba_changed_pixels'] for item in report['wireframe']['toggles']],[80,80])
        self.assertEqual(app.state.call_count,3)
        for call in app.op.call_args_list:
            self.assertEqual(call.args,('key',))
            self.assertEqual(call.kwargs,dict(event='press',key='return',alt=True,shift=True,control=False,
                owned=True,observation='activity'))

    def test_wireframe_rejects_changed_gap_classification_page_or_stale_draw(self):
        off,on=model_images()
        for change in (dict(request=4,preview_generation=4),dict(analysis_builds=2),dict(candidate_cells=3),
                       dict(source_commit_revision=2),dict(preview_draws=2)):
            app=SimpleNamespace(op=Mock(return_value=wireframe_key()),process=SimpleNamespace(pid=41),
                state=Mock(return_value=state()))
            with self.subTest(change=change),patch.object(driver,'capture',side_effect=[off,on]),\
                    patch.object(driver,'wait_ready',return_value=ready(**dict(dict(preview_draws=3),**change))),self.assertRaises(RuntimeError):
                driver.wireframe_cycle(app,Path('owned'),{},4,ready())
        changed=state();changed['painter']['meshes'][0]['residency_semantic']['visible_hash']=13
        app=SimpleNamespace(op=Mock(return_value=wireframe_key()),process=SimpleNamespace(pid=41),
            state=Mock(side_effect=[state(),changed]))
        with patch.object(driver,'capture',side_effect=[off,on]),patch.object(driver,'wait_ready',
                return_value=ready(preview_draws=3)),self.assertRaises(RuntimeError):
            driver.wireframe_cycle(app,Path('owned'),{},4,ready())

    def test_wireframe_requires_observable_model_change_not_only_toggle_flag(self):
        off,_=model_images()
        app=SimpleNamespace(op=Mock(return_value=wireframe_key()),process=SimpleNamespace(pid=41),
            state=Mock(return_value=state()))
        with patch.object(driver,'capture',return_value=off),patch.object(driver,'wait_ready',
                return_value=ready(preview_draws=3)),self.assertRaises(RuntimeError):
            driver.wireframe_cycle(app,Path('owned'),{},4,ready())

    def test_perform_verifies_actual_queue_window_and_both_complete_history_values(self):
        before=state();after=state();after['painter']['meshes'][0]['residency_semantic']['visible_hash']=13
        app=SimpleNamespace(process=SimpleNamespace(pid=41),sequence=8)
        live=SimpleNamespace(op=Mock(),wait_settled=Mock(side_effect=[after,before,after]))
        profile=commit_profile()
        report={}
        with patch.object(driver,'click_item') as click,patch.object(driver,'profile_text',side_effect=['',profile,profile,profile]),\
                patch.object(driver,'wait_ready',return_value=ready(source_commit_revision=2)):
            result=driver.perform_gap(app,live,report,driver.page_value(before),8461756,ready())
        click.assert_called_once_with(app,'gap.perform')
        self.assertEqual(result,driver.page_value(after))
        self.assertEqual([call.args[1] for call in live.op.call_args_list],['undo','redo'])
        self.assertTrue(report['history']['gap']['undo_complete_page_equal'])
        self.assertTrue(report['history']['gap']['redo_complete_page_equal'])
        self.assertEqual(report['perform_native_work']['loaded_blocks'],3)
        self.assertEqual(report['perform_native_work']['uploaded_bytes'],64)
        self.assertEqual(report['perform_native_work']['elapsed_us'],200)

    def test_perform_rejects_no_change_duplicate_queue_incomplete_window_or_bad_history(self):
        before=state();after=state();after['painter']['meshes'][0]['residency_semantic']['visible_hash']=13
        source=ready();profile=commit_profile()
        cases=(('no_change',[before],profile),('duplicate_queue',[after],profile+'\n'+profile.splitlines()[0]),
            ('missing_commit',[after],'\n'.join(profile.splitlines()[:-1])),
            ('wrong_undo',[after,after],profile),('wrong_redo',[after,before,before],profile),
            ('paused',[after],profile+'\npid=41 seq=7 phase=gpu_paint_queue result=paused'))
        for name,states,text in cases:
            app=SimpleNamespace(process=SimpleNamespace(pid=41),sequence=8)
            live=SimpleNamespace(op=Mock(),wait_settled=Mock(side_effect=states))
            with self.subTest(name=name),patch.object(driver,'click_item'),\
                    patch.object(driver,'profile_text',side_effect=['',text,text,text]),\
                    patch.object(driver,'wait_ready',return_value=ready(source_commit_revision=2)),\
                    self.assertRaises((RuntimeError,ValueError)):
                driver.perform_gap(app,live,{},driver.page_value(before),8461756,source)

    def test_tiny_native_work_conserves_stroke_and_idle_totals_without_sampled_frames(self):
        text=tiny_commit_profile()
        with self.assertRaises(ValueError):driver.parse_commit_window(text,queue_id=7,native_pid=41)
        result=driver.parse_tiny_commit_work(text,queue_id=7,native_pid=41)
        self.assertEqual(result['schema'],'gpu_gap_tiny_commit_work_v1')
        self.assertEqual(result['paged_draw_records'],2)
        self.assertEqual(result['actual_route_records'],1)
        self.assertEqual(result['loaded_blocks'],5)
        self.assertEqual(result['uploaded_bytes'],96)
        self.assertEqual(result['elapsed_us'],200)
        self.assertEqual(result['stroke_work']['loaded_blocks'],3)
        self.assertEqual(result['idle_work']['loaded_blocks'],2)
        for key in ('loaded_blocks','uploaded_bytes','staged_bytes','page_prepare_us','block_load_cpu_us'):
            self.assertEqual(result[key],result['stroke_work'][key]+result['idle_work'][key])
        for key in ('gui_fps_measured','gui_latency_measured','event_causality_proven','acceptance_complete'):
            self.assertIs(result[key],False)
        self.assertNotIn('frame_counts',result)

    def test_tiny_native_receipt_rejects_wrong_identity_fault_missing_work_and_bad_order(self):
        text=tiny_commit_profile();lines=text.splitlines()
        bad=[text.replace('pid=41','pid=42'),text.replace('clock=steady_us','clock=wall'),
             '\n'.join(lines[:-1]),text+'\n'+lines[-1],text+'\n'+lines[0],
             '\n'.join(reversed(lines)),text.replace('ts_us=300','ts_us=115'),
             text.replace('seq=5','seq=4'),text.replace('stroke_id=9 route_frame','stroke_id=8 route_frame'),
             text.replace('stroke_id=9 result=submitted','stroke_id=8 result=submitted'),
             text.replace('source_facets=4','source_facets=8461756'),
             text.replace('rendered_with_gpu=1','rendered_with_gpu=0'),
             text.replace('hierarchy_fault_latched=0','hierarchy_fault_latched=1'),
             text.replace('working_failed=0','working_failed=1'),text.replace('consumer_poll_failed=0','consumer_poll_failed=1'),
             text.replace('capacity_blocked=0','capacity_blocked=1'),text.replace('provisional_display=0','provisional_display=1'),
             text.replace('renderer_path_state=gpu','renderer_path_state=cpu'),
             text.replace('exact_legacy_baseline_rendered=0','exact_legacy_baseline_rendered=1'),
             text.replace('uploaded_bytes=64','uploaded_bytes=-1'),text.replace('staged_bytes=64',''),
             text.replace('block_load_cpu_us=10','block_load_cpu_us=21'),
             text.replace('gpu_render_count=337','gpu_render_count=99'),
             '\n'.join(line for line in lines if 'phase=gpu_paint_paged_store_draw' not in line),
             '\n'.join(line for line in lines if 'phase=gpu_paint_live_frame_route' not in line),
             text.replace('loaded_blocks=3','loaded_blocks=3 loaded_blocks=4'),
             text.replace('result=committed queue_id=7 stroke_id=9','result=committed queue_id=7 stroke_id=8')]
        for index,value in enumerate(bad):
            with self.subTest(index=index),self.assertRaises((RuntimeError,ValueError)):
                driver.parse_tiny_commit_work(value,queue_id=7,native_pid=41)

    def test_tiny_and_large_perform_choose_separate_receipt_parsers(self):
        before=state();after=state();after['painter']['meshes'][0]['residency_semantic']['visible_hash']=13
        for facets,text,other in ((4,tiny_commit_profile(),'parse_commit_window'),
                                (8461756,commit_profile(),'parse_tiny_commit_work')):
            app=SimpleNamespace(process=SimpleNamespace(pid=41),sequence=8)
            live=SimpleNamespace(op=Mock(),wait_settled=Mock(side_effect=[after,before,after]))
            with self.subTest(facets=facets),patch.object(driver,'click_item'),\
                    patch.object(driver,'profile_text',side_effect=['',text,text,text]),\
                    patch.object(driver,'wait_ready',return_value=ready(source_commit_revision=2)),\
                    patch.object(driver,other,side_effect=AssertionError('wrong evidence parser')):
                report={};driver.perform_gap(app,live,report,driver.page_value(before),facets,ready())
                self.assertEqual(report['perform_native_work']['schema'],
                    'gpu_gap_tiny_commit_work_v1' if facets==4 else 'gpu_page_fill_upload_window_v1')

    def test_large_scale_keeps_folded_nodes_and_computes_only_a_canonical_leaf_lower_bound(self):
        result=driver.large_page_scale(dict(roots=8461756,nodes=105513964))
        self.assertEqual(result['canonical_folded_nodes'],105513964)
        self.assertEqual(result['canonical_leaf_lower_bound'],81250912)
        self.assertIs(result['physical_leaf_count_inferred'],False)
        for value in (dict(roots=4,nodes=8),dict(roots=8461756,nodes=105513965),
                      dict(roots=8461756,nodes=True),dict(roots=8461756,nodes=4)):
            with self.assertRaises(RuntimeError):driver.large_page_scale(value)

    def test_large_cost_receipt_keeps_actual_counts_without_equating_physical_and_folded(self):
        result=driver.parse_large_gap_costs(large_cost_record(pid=42)+'\n'+large_cost_record(),41,[ready()])
        self.assertTrue(result['complete'])
        self.assertEqual(len(result['records']),1)
        self.assertEqual(result['records'][0]['leaves'],81250915)
        self.assertEqual(result['records'][0]['enumeration_reloads'],120)
        self.assertEqual(result['records'][0]['authority_calls'],64)
        for text in ('',large_cost_record(result='incomplete'),large_cost_record(pid=42),
                     large_cost_record().replace(' enumeration_reloads=120',''),
                     large_cost_record().replace(' source_commit_revision=1',''),
                     large_cost_record(request=4),large_cost_record(source_commit_revision=2),large_cost_record(threshold=.4),
                     large_cost_record().replace('memo_entries=16','memo_entries=16 memo_entries=0'),
                     large_cost_record(host_peak_bytes=128*1024*1024+1),large_cost_record(roots=4),
                     large_cost_record(page_reads=-1),large_cost_record(analysis_ms='nan')):
            with self.subTest(text=text),self.assertRaises(RuntimeError):driver.parse_large_gap_costs(text,41,[ready()])
        matched=driver.parse_large_gap_costs(large_cost_record(request=4,seq=19)+'\n'+large_cost_record(),41,[ready()])
        self.assertEqual(len(matched['unmatched_complete_records']),1)

    def test_large_perform_rejects_nonlarge_or_dependency_only_before_any_action(self):
        for large,dependency_only in ((False,False),(True,True)):
            app=Mock()
            with self.assertRaises(RuntimeError):
                driver.exercise(app,Path('owned'),{},large=large,dependency_only=dependency_only,perform_large=True)
            self.assertEqual(app.mock_calls,[])

    def test_large_perform_is_explicit_and_empty_candidates_are_not_commit_success(self):
        for requested,candidates in ((False,4),(True,4),(True,0)):
            with self.subTest(requested=requested,candidates=candidates),ExitStack() as stack:
                off,on=model_images();report={};counter=0
                def next_plan(app,threshold,facets):
                    nonlocal counter
                    counter+=1
                    return ready(threshold=threshold,request=counter,preview_generation=counter,
                        analysis_reuses=counter,scanned_roots=facets,candidate_cells=candidates)
                large_state=state();large_state['painter']['meshes'][0]['residency_semantic'].update(
                    roots=8461756,nodes=105513964)
                app=SimpleNamespace(op=Mock(),process=SimpleNamespace(pid=41),state=Mock(return_value=large_state),settled=Mock(return_value=dict(
                    volumes=[dict(source_facets=8461756,annotation_empty=False)])))
                for name,value in dict(enter_tool=Mock(return_value=state()),dependency_check=Mock(),
                        wait_ready=Mock(side_effect=next_plan),foreground_point=Mock(return_value=((700,300),off)),
                        wheel=Mock(),capture=Mock(return_value=on),alt_clip=Mock(),wireframe_cycle=Mock(),
                        click_item=Mock(),observation=Mock(side_effect=[ready(request=2,preview_generation=2,
                            analysis_reuses=2,scanned_roots=8461756,candidate_cells=candidates)]+
                            [dict(state='inactive')]*3),perform_gap=Mock(return_value=('changed',)),
                        profile_text=Mock(return_value=large_cost_record(request=2)),validate_profile=Mock(return_value=[])).items():
                    stack.enter_context(patch.object(driver,name,value))
                driver.exercise(app,Path('owned'),report,large=True,perform_large=requested)
                self.assertEqual(driver.perform_gap.call_count,int(requested and candidates>0))
                self.assertFalse(report['performance_qualified'])
                self.assertEqual(report['large_commit']['status'],
                    'passed' if requested and candidates else 'skipped')
                self.assertEqual(report['large_commit']['commit_verified'],bool(requested and candidates))
                self.assertEqual(report['baseline_page_value'][0]['nodes'],105513964)
                self.assertEqual(report['large_page_scale']['canonical_leaf_lower_bound'],81250912)
                self.assertTrue(report['large_analysis_costs']['complete'])
                app.op.assert_any_call('select_all')
                self.assertFalse(any(call.args==('save',) for call in app.op.call_args_list))


if __name__=='__main__':unittest.main()
