"""Offline rejection and coordinate checks. Never starts an app or GL context."""
from collections import deque
import io
import json
from pathlib import Path
import tempfile
import time
from types import SimpleNamespace
import unittest
import zipfile

import run_cabbage_gpu as runner
from gui_gate import Protocol


class RunnerChecks(unittest.TestCase):
    def envelope_app(self, code):
        payload = dict(completion='submitted; poll read-only state for actual settlement',
                       native_pid=55, request_id='r00001', state=dict(native_pid=55, notifications=[]))
        envelope = dict(code=code, error='OK' if code == 0 else 'actual operation rejected', payload=payload)
        class Channel:
            def sendall(self, data):
                self.sent = data

            def recv(self, size):
                return ('cmd_respone;'+json.dumps(envelope)).encode('utf-8')
        app = runner.CabbageApplication.__new__(runner.CabbageApplication)
        app.process = SimpleNamespace(pid=55, poll=lambda: None)
        app.sampler = SimpleNamespace(memory_guard_failure=None)
        app.cancel_file, app.deadline, app.closing = None, time.monotonic()+5, False
        app.report, app.sequence = {}, 0
        app.channel, app.decoder, app.pending, app.transcript = Channel(), Protocol(), deque(), io.StringIO()
        return app, payload

    def test_actual_success_envelope_has_outer_code_and_no_payload_ret(self):
        app, expected = self.envelope_app(0)
        self.assertNotIn('ret', expected)
        self.assertEqual(app.op('state'), expected)
        self.assertEqual(app.last_request_id, 'r00001')
        self.assertTrue(app.channel.sent.startswith(b'gpu_paint_test;'))

    def test_actual_error_envelope_still_rejects_outer_failure(self):
        app, _ = self.envelope_app(1)
        with self.assertRaisesRegex(RuntimeError, 'GUI command failed: actual operation rejected'):
            app.op('state')

    def inputs(self, root):
        original, converted, report = root/'菜狗.3mf', root/'converted.3mf', root/'conversion.json'
        for path, body in ((original, 'original'), (converted, 'converted')):
            with zipfile.ZipFile(path, 'w') as archive:
                archive.writestr('3D/3dmodel.model', body)
        value = dict(status='passed_component_scope', original=str(original), converted=str(converted),
                     original_file_preserved=True, converted_reload_verified=True,
                     actual_gui=False, actual_gpu=False, acceptance_complete=False, tolerance_mm=.1,
                     volumes=[dict(object_index=0, volume_index=0, original_import=dict(accepted=False),
                                   converted_import=dict(accepted=True))])
        report.write_text(json.dumps(value), encoding='utf-8')
        return original, converted, report, value

    def test_binds_preserved_original_and_separate_staged_input(self):
        with tempfile.TemporaryDirectory() as directory:
            original, converted, report, _ = self.inputs(Path(directory).resolve())
            binding = runner.validate_inputs(original, converted, report, runner.sha256(original))
            self.assertEqual(binding['selected_object_index'], 0)
            self.assertFalse(binding['staged_input_is_original'])
            self.assertEqual(len(binding['file_sha256']), 3)

    def test_rejects_wrong_original_sha(self):
        with tempfile.TemporaryDirectory() as directory:
            original, converted, report, _ = self.inputs(Path(directory).resolve())
            with self.assertRaisesRegex(RuntimeError, 'pinned bytes'):
                runner.validate_inputs(original, converted, report, '0'*64)

    def test_explicit_object_index_binds_reported_rejected_object(self):
        with tempfile.TemporaryDirectory() as directory:
            original, converted, report, value = self.inputs(Path(directory).resolve())
            value['volumes'].append(dict(object_index=3, volume_index=0, original_import=dict(accepted=False),
                                         converted_import=dict(accepted=True)))
            report.write_text(json.dumps(value), encoding='utf-8')
            binding = runner.validate_inputs(original, converted, report, runner.sha256(original), object_index=3)
            self.assertEqual(binding['selected_object_index'], 3)
            self.assertEqual(binding['rejected_object_indices'], [0, 3])
            for index in (-1, 2, True):
                with self.assertRaisesRegex(RuntimeError, 'object index'):
                    runner.validate_inputs(original, converted, report, runner.sha256(original), object_index=index)

    def test_default_object_zero_must_be_in_rejected_inventory(self):
        with tempfile.TemporaryDirectory() as directory:
            original, converted, report, value = self.inputs(Path(directory).resolve())
            value['volumes'][0]['object_index'] = 3
            report.write_text(json.dumps(value), encoding='utf-8')
            with self.assertRaisesRegex(RuntimeError, 'object index'):
                runner.validate_inputs(original, converted, report, runner.sha256(original))

    def test_rejects_report_for_other_staging_path(self):
        with tempfile.TemporaryDirectory() as directory:
            original, converted, report, value = self.inputs(Path(directory).resolve())
            value['converted'] = str(converted.with_name('other.3mf'))
            report.write_text(json.dumps(value), encoding='utf-8')
            with self.assertRaisesRegex(RuntimeError, 'exact original/staged'):
                runner.validate_inputs(original, converted, report, runner.sha256(original))

    def test_rejects_unaccepted_converted_volume_and_unchanged_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            original, converted, report, value = self.inputs(Path(directory).resolve())
            value['volumes'][0]['converted_import']['accepted'] = False
            report.write_text(json.dumps(value), encoding='utf-8')
            with self.assertRaisesRegex(RuntimeError, 'strict import'):
                runner.validate_inputs(original, converted, report, runner.sha256(original))
            converted.write_bytes(original.read_bytes())
            with self.assertRaisesRegex(RuntimeError, 'unchanged original bytes'):
                runner.validate_inputs(original, converted, report, runner.sha256(original))

    def state(self):
        return dict(canvas=dict(client_width=1000, client_height=800, render_width=2000, render_height=1600),
                    selection_projected_corners=[[200, 200], [1800, 200], [250, 1400], [1700, 1400],
                                                 [300, 300], [1600, 300], [400, 1300], [1500, 1300]],
                    ui=dict(rects={'tool.sphere': dict(right=420, visible=True)}))

    def test_candidates_use_projection_and_real_panel_in_client_coordinates(self):
        points = runner.candidate_points(self.state(), painting=True)
        self.assertEqual(len(points), 25)
        self.assertTrue(all(432 < x < 900 and 100 < y < 700 for x, y in points))

    def test_brush_refuses_missing_projection_and_hidden_surface(self):
        state = self.state(); state.pop('selection_projected_corners')
        with self.assertRaisesRegex(RuntimeError, 'projection is unavailable'):
            runner.candidate_points(state, painting=True)
        state = self.state(); state['ui']['rects']['tool.sphere']['right'] = 980
        with self.assertRaisesRegex(RuntimeError, 'hidden'):
            runner.candidate_points(state, painting=True)

    def test_selected_mesh_must_bind_one_scene_object(self):
        state = dict(painter=dict(meshes=[dict(volume_id=17)]),
                     volumes=[dict(volume_id=17, object_id=15)],
                     scene_volumes=[dict(object_index=2, n1_target=dict(object='000f', volume='0011'))])
        self.assertEqual(runner.selected_object(state), (2, {17}))
        state['painter']['meshes'].append(dict(volume_id=19))
        state['volumes'].append(dict(volume_id=19, object_id=18))
        with self.assertRaisesRegex(RuntimeError, 'exactly one selected object'):
            runner.selected_object(state)

    def page_state(self):
        return dict(painter=dict(last_stroke=dict(stroke_id=7), meshes=[dict(
            residency_semantic_valid=True, residency_semantic=dict(visible_hash=123))]))

    def test_native_receipt_binds_pid_stroke_hash_and_zero_fallback(self):
        with tempfile.TemporaryDirectory() as directory:
            profile = Path(directory)/'profile.log'
            rows = ('pid=5 phase=gpu_paint_page_native_authority_commit result=ready stroke_id=7 '
                    'semantic_visible_hash=123 cpu_vectors_mutated=0\n'
                    'pid=5 phase=stroke_summary stroke_id=7 gpu_commit_route=page_native '
                    'gpu_fallback_count=0 gpu_commit_fallback_count=0\n')
            profile.write_text(rows, encoding='utf-8')
            self.assertEqual(runner.native_page_receipt(profile, 5, self.page_state())['stroke_id'], 7)
            for bad in (rows.replace('semantic_visible_hash=123', 'semantic_visible_hash=999'),
                        rows.replace('gpu_fallback_count=0', 'gpu_fallback_count=1'),
                        rows+'pid=5 phase=gpu_paint_queue result=cpu_fallback\n'):
                profile.write_text(bad, encoding='utf-8')
                with self.assertRaises(RuntimeError):
                    runner.native_page_receipt(profile, 5, self.page_state())

    def test_native_receipt_rejects_other_process(self):
        with tempfile.TemporaryDirectory() as directory:
            profile = Path(directory)/'profile.log'
            profile.write_text('pid=9 phase=gpu_paint_page_native_authority_commit result=ready stroke_id=7\n')
            with self.assertRaisesRegex(RuntimeError, 'unique Page commit'):
                runner.native_page_receipt(profile, 5, self.page_state())

    def test_cleanup_failure_does_not_hide_business_failure(self):
        class BrokenApp:
            def close(self):
                raise RuntimeError('owned app close failed')
        with tempfile.TemporaryDirectory() as directory:
            row = dict(status='failed', error='first business failure')
            runner.finish_case(BrokenApp(), Path(directory), row)
            self.assertEqual(row['error'], 'first business failure')
            self.assertEqual(row['cleanup_error'], 'owned app close failed')

    def test_original_receipt_requires_actual_fallback_admission(self):
        with tempfile.TemporaryDirectory() as directory:
            profile = Path(directory)/'profile.log'
            summary = 'pid=5 phase=stroke_summary stroke_id=7 gpu_commit_route=none\n'
            state = dict(painter=dict(last_stroke=dict(stroke_id=7, support_reason='pipeline_unavailable')))
            profile.write_text(summary+'pid=5 phase=gpu_paint_page_baseline_admission result=frozen\n')
            with self.assertRaisesRegex(RuntimeError, 'baseline admission/fallback trace'):
                runner.native_original_receipt(profile, 5, state)
            profile.write_text(summary+'pid=5 phase=gpu_paint_entry_import result=cpu_fallback mesh_idx=0\n')
            receipt = runner.native_original_receipt(profile, 5, state)
            self.assertEqual(receipt['baseline_admission'][0]['result'], 'cpu_fallback')

    def test_runtime_binding_requires_main_slicer_dll(self):
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory)/'CrealityPrint.exe'
            executable.write_bytes(b'launcher')
            with self.assertRaisesRegex(RuntimeError, 'CrealityPrint_Slicer.dll'):
                runner.runtime_binary_manifest(executable)

    def test_runtime_binding_rejects_changed_main_dll_and_inventory(self):
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory)/'CrealityPrint.exe'
            main = executable.with_name('CrealityPrint_Slicer.dll')
            helper = executable.with_name('CrealityPrint_Helper.dll')
            executable.write_bytes(b'launcher'); main.write_bytes(b'paint logic'); helper.write_bytes(b'helper')
            binding = runner.runtime_binary_manifest(executable)
            self.assertEqual(set(binding), {str(p.resolve()) for p in (executable, main, helper)})
            self.assertEqual(runner.runtime_binary_manifest(executable, expected=binding), binding)
            main.write_bytes(b'changed paint logic')
            with self.assertRaisesRegex(RuntimeError, 'Runtime application binaries changed'):
                runner.runtime_binary_manifest(executable, expected=binding)
            main.write_bytes(b'paint logic'); helper.unlink()
            with self.assertRaisesRegex(RuntimeError, 'Runtime application binaries changed'):
                runner.runtime_binary_manifest(executable, expected=binding)


if __name__ == '__main__':
    unittest.main()
