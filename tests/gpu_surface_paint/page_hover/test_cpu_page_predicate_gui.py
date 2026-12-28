"""Input, exact geometry and current-parameter evidence regressions."""
import unittest
from types import SimpleNamespace
import cpu_page_predicate_gui as driver


class FullBoundaryComparison(unittest.TestCase):
    def test_collinear_adjacent_segments_merge_without_erasing_geometry(self):
        edges = [((0, 0, 0), (.5, 0, 0)), ((1, 0, 0), (.5, 0, 0)),
                 ((0, 1, 0), (1, 1, 0))]
        scale = 1 << 20
        self.assertEqual(driver.normalize_world_edges(edges),
            [((0, 0, 0), (scale, 0, 0)), ((0, scale, 0), (scale, scale, 0))])


class RealWheelTransport(unittest.TestCase):
    def test_ctrl_wheel_uses_real_owned_mouse_dispatch_and_post_handler_values(self):
        calls = []
        before = dict(mode='edge_detection', angle_degrees=30., clip_ratio=.5)
        after = dict(mode='edge_detection', angle_degrees=31., clip_ratio=.5)
        dispatch = dict(schema='native_wx_mouse_dispatch_v1', event='wheel', native_pid=73,
            x=900, y=500, rotation=120, delta=120, control=True, alt=False, shift=False,
            owned=True, owned_event=True, wheel_axis='vertical', started_us=100, finished_us=110,
            fill_parameters_before=before, fill_parameters_after=after)
        def op(name, **arguments):
            calls.append((name, arguments))
            return dict(mouse_dispatch=dispatch, activity=dict(painter=after))
        result = driver.send_wheel(SimpleNamespace(op=op, process=SimpleNamespace(pid=73)), 900, 500, 120, control=True)
        self.assertEqual(calls, [('mouse', dict(event='wheel', x=900, y=500, rotation=120, delta=120,
            control=True, alt=False, shift=False, owned=True, observation='activity'))])
        self.assertEqual(result['dispatch'], dispatch)
        self.assertEqual(result['parameters'], after)

    def test_foreign_unowned_wrong_clock_or_deferred_numeric_receipt_cannot_pass(self):
        import copy
        before=dict(mode='edge_detection',angle_degrees=30.,clip_ratio=.5)
        after=dict(before,angle_degrees=31.)
        dispatch=dict(schema='native_wx_mouse_dispatch_v1',event='wheel',native_pid=73,
            x=900,y=500,rotation=120,delta=120,control=True,alt=False,shift=False,
            owned=True,owned_event=True,wheel_axis='vertical',started_us=100,finished_us=110,
            fill_parameters_before=before,fill_parameters_after=after)
        for mutation in ({'native_pid':74},{'owned_event':False},{'rotation':240},
                         {'control':False},{'started_us':111}):
            changed=dict(dispatch,**mutation)
            app=SimpleNamespace(process=SimpleNamespace(pid=73),op=lambda *a,**k:
                dict(mouse_dispatch=changed,activity=dict(painter=after)))
            with self.subTest(mutation=mutation),self.assertRaises(RuntimeError):
                driver.send_wheel(app,900,500,120,control=True)
        app=SimpleNamespace(process=SimpleNamespace(pid=73),op=lambda *a,**k:
            dict(mouse_dispatch=dispatch,activity=dict(painter=before)))
        with self.assertRaises(RuntimeError):driver.send_wheel(app,900,500,120,control=True)

    def test_zero_multiple_notches_or_nonboolean_modifiers_are_rejected(self):
        for rotation, control in ((0, False), (240, False), (-240, False), (True, False), (120, 1)):
            with self.subTest(rotation=rotation, control=control), self.assertRaises(RuntimeError):
                driver.send_wheel(SimpleNamespace(), 900, 500, rotation, control=control)

class PredicateEvidence(unittest.TestCase):
    def state(self):
        from test_cpu_page_gui import ready_state
        state = ready_state()
        state.update(selected=11, processed=11, edges=4, drawn_edges=4, predicates=True,
            shared_geometry=True, mode='edge_detection', angle_degrees=90., clip_ratio=0.,
            clip_plane=[0., 0., 0., 0.], clip_active=False, parameter_generation=7)
        return state

    def test_dynamic_fixture_members_are_complete_without_fixed_original_counts(self):
        state = self.state()
        self.assertIs(driver.validate_ready(state), state)
        for key, value in [('processed', 10), ('predicates', False), ('shared_geometry', False),
                           ('clip_ratio', 2.), ('parameter_generation', 0), ('drawn_edges', 3)]:
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                driver.validate_ready(dict(state, **{key:value}))

    def test_swap_binds_exact_current_predicates_despite_an_autonomous_later_frame(self):
        import copy
        from test_cpu_page_gui import painter_swap, target
        before, after = self.state(), self.state()
        after['draws'] = 3
        row = dict(frame_serial=209, draws=2, contour_buffer=4, drawn_us=1200,
            **{key:after[key] for key in ('request','source_mesh_revision','source_commit_revision',
                'borrowed_position_buffer','borrowed_index_buffer','seed_key','selected','edges','drawn_edges',
                'angle_degrees','clip_ratio','clip_plane','clip_active','parameter_generation')})
        after['draw_receipts'] = [row]
        def envelope(state, frame):
            return dict(page_hover=state, activity=dict(schema='gpu_paint_input_activity_v1', native_pid=36120,
                        scene=dict(frame_serial=frame)))
        snapshot = dict(snapshot=dict(n1_observation=painter_swap()),
            activity=dict(schema='gpu_paint_input_activity_v1',native_pid=36120,scene=dict(frame_serial=209)))
        args = (envelope(before,208), snapshot, envelope(after,210), target(),36120,before)
        self.assertEqual(driver.validate_predicate_witness(*args)[2], row)
        for key, value in [('angle_degrees',89.), ('clip_ratio',.01), ('parameter_generation',6),
                           ('clip_plane',[1.,0.,0.,0.]), ('selected',10),('drawn_us',0),('contour_buffer',8)]:
            changed = copy.deepcopy(args); changed[2]['page_hover']['draw_receipts'][0][key]=value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                driver.validate_predicate_witness(*changed)

    def test_stationary_stream_grades_full_seconds_and_does_not_hide_slow_draws(self):
        rows = [dict(event_us=i*100000, drawn_us=i*100000+30000, current=True) for i in range(50)]
        result = driver.grade_stream(rows, 10, 5.)
        self.assertTrue(result['warm_100ms_target_met'])
        self.assertTrue(result['cadence_target_met'])
        self.assertEqual(result['current_complete_per_full_second'], [10]*5)
        rows[8]['drawn_us'] += 300000
        self.assertFalse(driver.grade_stream(rows,10,5.)['warm_100ms_target_met'])
        rows[8]['current'] = False
        self.assertFalse(driver.grade_stream(rows,10,5.)['cadence_target_met'])

class IndependentOracle(unittest.TestCase):
    def test_all_members_and_world_boundaries_must_equal_independent_production_selector(self):
        import json, struct, tempfile
        from pathlib import Path
        query=PredicateEvidence().state()
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); candidate=root/'candidate'; oracle=root/'oracle';candidate.mkdir();oracle.mkdir()
            keys=[[i,0,0,0] for i in range(11)]
            edges=[[[0.,0.,0.],[1.,0.,0.]],[[0.,1.,0.],[1.,1.,0.]]]
            (candidate/'members.bin').write_bytes(b''.join(struct.pack('<4I',*key) for key in keys))
            for directory,name,data in ((candidate,'edges.jsonl',[[[0.,0.,0.],[.5,0.,0.]],[[.5,0.,0.],[1.,0.,0.]],[[0.,1.,0.],[.5,1.,0.]],[[.5,1.,0.],[1.,1.,0.]]]),(oracle,'edges.jsonl',edges),
                                        (oracle,'members.jsonl',keys)):
                (directory/name).write_text(''.join(json.dumps(row)+'\n' for row in data),encoding='ascii')
            identity={key:query[key] for key in driver.PARAMETERS+('request','source_commit_revision','source_mesh_revision','seed_key')}
            identity.update(complete=True,material=4,coordinate_space='source_local',member_count=11)
            exported=dict(identity,members_path=str(candidate/'members.bin'),world_boundary_path=str(candidate/'edges.jsonl'),
                boundary_count=4,contour_gpu_bytes=128,gpu_payload_audited=True)
            reference=dict(identity,members_path=str(oracle/'members.jsonl'),boundary_path=str(oracle/'edges.jsonl'),
                boundary_count=2,production_selector_oracle=True,candidate_members_consumed=False,live_selector_materialized=False)
            result=driver.compare_oracle(exported,reference,query,candidate,oracle)
            self.assertTrue(result['all_records_equal'])
            (oracle/'members.jsonl').write_text(''.join(json.dumps(row)+'\n' for row in keys[:-1]+[[99,0,0,0]]),encoding='ascii')
            with self.assertRaises(RuntimeError): driver.compare_oracle(exported,reference,query,candidate,oracle)

    def test_duplicate_overlap_nonfinite_and_off_dyadic_evidence_is_rejected(self):
        invalid=[[[[0,0,0],[1,0,0]],[[.5,0,0],[2,0,0]]],
                 [[[0,0,0],[0,0,0]]], [[[0,0,0],[float('inf'),0,0]]], [[[0,0,0],[.1,0,0]]]]
        for edges in invalid:
            with self.subTest(edges=edges),self.assertRaises(RuntimeError):driver.normalize_world_edges(edges)


class HonestEventTiming(unittest.TestCase):
    def test_native_handler_time_is_part_of_event_latency(self):
        clock=driver.wheel_clocks(dict(started_us=100,finished_us=250100))
        self.assertEqual(clock['event_us'],100)
        self.assertEqual(clock['handler_ms'],250.)
        rows=[dict(event_us=i*100000,drawn_us=i*100000+250000,current=True) for i in range(50)]
        self.assertFalse(driver.grade_stream(rows,10,5.,5.2)['warm_100ms_target_met'])

    def test_displayed_current_update_counts_use_actual_draw_times(self):
        rows=[dict(event_us=i*100000,drawn_us=i*100000+500000,current=True) for i in range(50)]
        result=driver.grade_stream(rows,10,5.,5.)
        self.assertEqual(result['current_complete_per_full_second'],[5,10,10,10,10])
        self.assertFalse(result['cadence_target_met'])

    def test_stationary_input_rejects_ui_capture_motion_and_held_button(self):
        import copy
        activity=dict(ui=dict(input=dict(mouse_pos=dict(x=900.,y=500.),mouse_down_0=False,want_capture_mouse=False)))
        driver.stationary_input(activity,dict(x=900,y=500))
        for key,value in [('mouse_down_0',True),('want_capture_mouse',True),('mouse_pos',dict(x=901.,y=500.))]:
            changed=copy.deepcopy(activity);changed['ui']['input'][key]=value
            with self.subTest(key=key),self.assertRaises(RuntimeError):
                driver.stationary_input(changed,dict(x=900,y=500))

    def test_stretched_five_second_count_loop_cannot_pass_rate(self):
        rows=[dict(event_us=i*105000,drawn_us=i*105000+1000,current=True) for i in range(50)]
        self.assertFalse(driver.grade_stream(rows,10,5.,5.2)['cadence_target_met'])

    def test_draw_must_match_a_fully_qualified_parameter_and_roi_signature(self):
        state=PredicateEvidence().state()
        signature=driver.query_signature(state)
        self.assertIs(driver.qualified_query(state,[signature]),signature)
        for key,value in [('selected',10),('angle_degrees',89.),('clip_ratio',.01),('seed_key',[8,0,0,0])]:
            with self.subTest(key=key),self.assertRaises(RuntimeError):
                driver.qualified_query(dict(state,**{key:value}),[signature])


class InteriorBlueFixture(unittest.TestCase):
    def test_generated_cube_has_two_mm_side_and_circle_clearance(self):
        import tempfile
        from pathlib import Path
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/'cube.stl';driver.write_cube(path)
            points=[tuple(map(float,line.split()[1:])) for line in path.read_text().splitlines() if line.startswith('vertex ')]
            self.assertEqual([max(p[k] for p in points)-min(p[k] for p in points) for k in range(3)],[2.,2.,2.])
        self.assertGreater(driver.interior_brush_clearance(2.),.4)
        with self.assertRaises(RuntimeError):driver.interior_brush_clearance(1.)

    def test_actual_mmu_circle_minimum_is_validated_by_clearance_instead_of_base_class_constant(self):
        # GUI02 real post-slider activity; MmuSegmentation overrides the base0.4 minimum.
        observed=dict(cursor_radius=0.10000000149011612)
        geometry=driver.patch_brush_geometry(2.,observed['cursor_radius'])
        self.assertEqual(geometry['actual_cursor_radius'],observed['cursor_radius'])
        self.assertGreater(geometry['source_triangle_interior_distance'],observed['cursor_radius'])
        for radius in (0.,-.1,float('nan'),True,.5):
            with self.subTest(radius=radius),self.assertRaises(RuntimeError):
                driver.patch_brush_geometry(2.,radius)

    def test_whole_triangle_blue_silhouette_is_rejected_but_interior_patch_passes(self):
        from array import array
        from PIL import Image,ImageDraw
        image=Image.new('RGB',(900,300),'#333333');draw=ImageDraw.Draw(image)
        draw.rectangle((620,50,860,250),fill='#FF8800');draw.ellipse((700,110,760,170),fill='#0066FF')
        depth=array('f',[1.]*(900*300))
        for y in range(50,251):
            for x in range(620,861):depth[(299-y)*900+x]=.5
        self.assertGreater(driver.require_interior_blue_patch(image,depth.tobytes())['blue_pixels'],30)
        draw.polygon([(620,250),(860,50),(860,250)],fill='#0066FF')
        with self.assertRaises(RuntimeError):driver.require_interior_blue_patch(image,depth.tobytes())


class ProductionNoHit(unittest.TestCase):
    def test_clipped_odd_hit_uses_actual_ui_parameters_without_certifying_old_query_fields(self):
        frame=[100]
        parameters=dict(mode='edge_detection',angle_degrees=90.,clip_ratio=.25)
        old=dict(state='inactive',ready=False,armed=True,request=8,clip_ratio=.21)
        def op(name,**args):
            frame[0]+=1
            return dict(page_hover=old,activity=dict(schema='gpu_paint_input_activity_v1',native_pid=73,
                painter=parameters,scene=dict(frame_serial=frame[0])))
        result=driver.wait_outcome(SimpleNamespace(op=op,process=SimpleNamespace(pid=73)),parameters)
        self.assertEqual(result['kind'],'inactive')
        self.assertEqual(result['actual_parameters'],parameters)
        self.assertEqual(result['query']['clip_ratio'],.21)

    def test_fully_clipped_background_still_detects_a_ghost_white_contour(self):
        from PIL import Image
        before=Image.new('RGB',(900,300),'#333333');after=before.copy();after.putpixel((750,150),(255,255,255))
        self.assertEqual(driver.new_white_pixels(before,after),1)

    def test_rejected_engine_is_not_misclassified_as_expected_empty_hit(self):
        parameters=dict(mode='edge_detection',angle_degrees=90.,clip_ratio=.25)
        def op(name,**args):
            return dict(page_hover=dict(state='rejected',ready=False,armed=True,error='bad'),
                activity=dict(schema='gpu_paint_input_activity_v1',native_pid=73,painter=parameters,scene=dict(frame_serial=100)))
        with self.assertRaises(RuntimeError):
            driver.wait_outcome(SimpleNamespace(op=op,process=SimpleNamespace(pid=73)),parameters)


class ModelProjectionWhiteScope(unittest.TestCase):
    def state(self):
        return dict(native_pid=73,project_id=7,object_count=1,selection_empty=False,
            canvas=dict(render_width=1600,render_height=1000),
            camera=dict(view=[1.]*16,projection=[2.]*16,viewport=[0,0,1600,1000]),
            volumes=[dict(volume_id=74,source_facets=24)],
            scene_volumes=[dict(n1_target=dict(project='0000000000000007',volume='000000000000004a'))],
            selection_projected_corners=[[370.3,893.2],[1164.7,893.2],[371.1,892.4],[1163.9,892.4],
                [370.3,98.8],[1164.7,98.8],[371.1,99.6],[1163.9,99.6]])

    def test_background_ghost_inside_model_projection_counts_but_outside_hud_does_not(self):
        from PIL import Image
        before=Image.new('RGB',(1600,1000),'#333333');after=before.copy()
        after.putpixel((1490,856),(255,255,255))
        scope=driver.source_projection_receipt(self.state(),before)
        self.assertEqual(scope['bounds'],[600,90,1174,903])
        self.assertEqual(driver.new_white_pixels(before,after,scope['bounds']),0)
        after.putpixel((1168,895),(255,255,255))  # Background within the8px contour footprint margin.
        self.assertEqual(driver.new_white_pixels(before,after,scope['bounds']),1)
        changed=self.state();changed['project_id']=8
        with self.assertRaises(RuntimeError):driver.source_projection_receipt(changed,before)

    def test_missing_nonfinite_foreign_or_unbounded_geometry_is_rejected(self):
        from PIL import Image
        import copy
        for key,value in [('selection_empty',True),('selection_projected_corners',[[1.,2.]]),
                          ('project_id',True),('volumes',[dict(volume_id=74,source_facets=2049)])]:
            changed=copy.deepcopy(self.state());changed[key]=value
            with self.subTest(key=key),self.assertRaises(RuntimeError):
                driver.source_projection_receipt(changed,Image.new('RGB',(1600,1000)))


if __name__=='__main__':
    unittest.main()
