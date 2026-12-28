"""Offline raw-save/thumbnail evidence contracts; never launches an application."""
import copy
import json
from pathlib import Path
import struct
import tempfile
import unittest
import zipfile
import zlib

import thumbnail_save_evidence as proof

def chunk(kind, payload):
    return struct.pack('>I', len(payload))+kind+payload+struct.pack('>I', zlib.crc32(kind+payload)&0xffffffff)


def png(width=300, height=300, raw=None):
    raw = (b'\0'+b'\x10\x20\x30\xff'*width)*height if raw is None else raw
    return b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))+chunk(b'IDAT', zlib.compress(raw))+chunk(b'IEND', b'')


def state(active=False):
    channels = {name: {'annotation_hash_schema': 'fnv1a64_triangle_splitting_data_v1_le',
        'annotation_hash': 11 if name == 'paint' else 1, 'annotation_empty': name != 'paint',
        'annotation_timestamp': 2 if name == 'paint' else 1} for name in ('paint', 'seam', 'support', 'fuzzy')}
    return {'native_pid': 123, 'project_id': 60, 'snapshot_time': 5, 'painter_on': active, 'paint_on': active,
        'scene': {'frame_serial': 100, 'present_count': 50, 'presented_frame_serial': 100},
        'volumes': [{'object_id': 71, 'volume_id': 74, 'source_facets': 8_461_756,
                     'annotation_empty': False, 'annotation_token_valid': True, 'annotation_token': 818,
                     'paint_annotations': channels}],
        'painter': {'meshes': [{'residency_semantic_valid': True, 'residency_semantic': {'visible_hash': 900}}]}}


def ready(mode, sequence):
    return dict(pid='123', seq=str(sequence), ts_us=str(sequence*10), phase='gpu_paint_thumbnail_native',
        result='ready', mode=mode, volume_id='74', source_facets='8461756', annotation_timestamp='2',
        annotation_token='818', commit_revision='4', complete='1', pending='0', provisional='0',
        scene_ack_written='0', cpu_full_materialization='0', offscreen='1', source_body_indexed='1',
        native_required='1', scene_frame_serial_before='100', scene_frame_serial_after='100',
        complete_scene_frame_serial_before='100', complete_scene_frame_serial_after='100', canvas='22', context='23')


class SaveFixture(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(); self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name); self.protocol = self.root/'protocol.jsonl'; self.profile = self.root/'paint.profile.log'
        self.project = self.root/'height-saved.3mf'
        self.before = state(); self.after = copy.deepcopy(self.before)
        self.rows = [dict(pid='123', seq='101', ts_us='1010', phase='gpu_paint_test_save', result='started', request_id='r2'),
                     dict(pid='123', seq='102', ts_us='1020', phase='gpu_paint_legacy_projection_barrier', result='accepted', consumer='save'),
                     ready('lit', 103), ready('ban_light', 104), ready('lit', 105),
                     dict(pid='123', seq='106', ts_us='1060', phase='gpu_paint_test_save', result='complete', request_id='r2', save_result='0')]
        self.binding = dict(schema=proof.SAVE_SCHEMA, before_request_id='r1', save_request_id='r2',
                            native_after_seq=100, native_through_seq=106)
        with zipfile.ZipFile(self.project, 'w') as archive:
            archive.writestr('3D/3dmodel.model', '<model/>')
            for name in proof.PNG_MEMBERS: archive.writestr(name, png())

    def write(self, extra=None):
        rows = []
        for identity, op, current in (('r1', 'state', self.before), ('r2', 'save', self.after)):
            payload = dict(op=op, native_pid=123, request_id=identity)
            if op == 'save': payload['path'] = str(self.project)
            rows.append({'kind': 'request', 'value': {'command': 'gpu_paint_test', 'payload': payload}})
            if extra and op == 'save': rows.append(extra)
            response = dict(native_pid=123, request_id=identity, state=current)
            if op == 'save': response.update(save_result=0, saved_path=str(self.project))
            rows.append({'kind': 'response', 'value': {'command': 'cmd_respone', 'payload': {'code': 0, 'payload': response}}})
        self.protocol.write_text('\n'.join(json.dumps(row) for row in rows)+'\n', encoding='utf-8')
        self.profile.write_text('\n'.join(' '.join(f'{key}={value}' for key, value in row.items()) for row in self.rows), encoding='utf-8')

    def audit(self):
        self.write()
        return proof.audit_gpu_thumbnail_save(self.protocol, self.profile, 123, self.binding, self.project)

    def test_real_protocol_and_both_native_modes_validate_complete_archive(self):
        value = self.audit()
        self.assertEqual(set(value['png_members']), set(proof.PNG_MEMBERS))
        self.assertEqual(value['commit_revision'], 4)

    def test_missing_ban_light_is_rejected(self):
        self.rows.pop(3)
        with self.assertRaises(RuntimeError): self.audit()

    def test_blocked_or_cpu_cached_fallback_cannot_certify_large_gpu_save(self):
        for result in ('blocked', 'cpu_cached_fallback'):
            self.rows[2]['result'] = result
            with self.subTest(result=result), self.assertRaises(RuntimeError): self.audit()

    def test_pending_provisional_or_incomplete_native_thumbnail_is_rejected(self):
        for key, value in (('complete', '0'), ('pending', '1'), ('provisional', '1'), ('native_required', '0')):
            old = self.rows[2][key]; self.rows[2][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError): self.audit()
            self.rows[2][key] = old

    def test_wrong_current_volume_source_epoch_token_is_rejected(self):
        for key in ('volume_id', 'source_facets', 'annotation_timestamp', 'annotation_token'):
            old = self.rows[2][key]; self.rows[2][key] = '999'
            with self.subTest(key=key), self.assertRaises(RuntimeError): self.audit()
            self.rows[2][key] = old

    def test_context_canvas_and_revision_must_match_across_modes(self):
        for key in ('context', 'canvas', 'commit_revision'):
            old = self.rows[2][key]; self.rows[2][key] = '999'
            with self.subTest(key=key), self.assertRaises(RuntimeError): self.audit()
            self.rows[2][key] = old

    def test_missing_or_zero_native_context_cannot_certify_gpu_render(self):
        for value in ('0', '0x000000000000', '', 'unknown'):
            self.rows[2]['context'] = value
            with self.subTest(value=value), self.assertRaises(RuntimeError): self.audit()

    def test_scene_ack_or_complete_frame_advance_is_rejected(self):
        for key in ('scene_ack_written', 'scene_frame_serial_after', 'complete_scene_frame_serial_after'):
            old = self.rows[2][key]; self.rows[2][key] = '101'
            with self.subTest(key=key), self.assertRaises(RuntimeError): self.audit()
            self.rows[2][key] = old

    def test_between_request_onscreen_progress_is_diagnostic_with_strict_offscreen_scopes(self):
        self.after['scene'].update(frame_serial=101, present_count=51, presented_frame_serial=101)
        # A real ordinary frame can precede the started marker while its
        # internal complete proof remains unchanged during every thumbnail.
        self.rows.insert(0, dict(pid='123', seq='100', ts_us='1000',
                                phase='gpu_paint_scene_presentation', result='complete'))
        for row in self.rows:
            if row.get('phase') == 'gpu_paint_thumbnail_native':
                row['scene_frame_serial_before'] = row['scene_frame_serial_after'] = '101'
        value = self.audit()
        self.assertNotEqual(value['scene_before'], value['scene_after'])
        self.assertIn('diagnostic', value['scene_observation_scope'])

    def test_native_presentation_complete_inside_save_is_rejected(self):
        self.rows.append(dict(pid='123', seq='103', phase='gpu_paint_scene_presentation', result='complete'))
        with self.assertRaises(RuntimeError): self.audit()

    def test_legacy_get_facets_cache_expansion_is_rejected(self):
        for boundary in ('cache_rebuild_before', 'cache_rebuild_cleared', 'facets_ready'):
            self.rows.append(dict(pid='123', seq='103', phase='gpu_paint_scene_legacy_memory', boundary=boundary))
            with self.subTest(boundary=boundary), self.assertRaises(RuntimeError): self.audit()
            self.rows.pop()

    def test_full_cpu_store_materialization_is_rejected(self):
        for key in ('cpu_full_materialization', 'full_store_materialized_nodes', 'legacy_plan_materialized_nodes'):
            self.rows.append(dict(pid='123', seq='103', phase='other', **{key: '1'}))
            with self.subTest(key=key), self.assertRaises(RuntimeError): self.audit()
            self.rows.pop()

    def test_wrong_pid_or_seq_window_cannot_supply_thumbnail_evidence(self):
        self.rows[2]['pid'] = '999'
        with self.assertRaises(RuntimeError): self.audit()
        self.rows[2]['pid'] = '123'; self.binding['native_through_seq'] = 103
        with self.assertRaises(RuntimeError): self.audit()

    def test_missing_save_response_cannot_pass(self):
        self.write(); rows = self.protocol.read_text(encoding='utf-8').splitlines(); self.protocol.write_text('\n'.join(rows[:-1]), encoding='utf-8')
        with self.assertRaises(RuntimeError): proof.audit_gpu_thumbnail_save(self.protocol, self.profile, 123, self.binding, self.project)

    def test_other_mutating_command_is_rejected(self):
        self.write(extra={'kind': 'request', 'value': {'command': 'gpu_paint_test', 'payload': {
            'native_pid': 123, 'request_id': 'rx', 'op': 'gizmo', 'target': 'none'}}})
        with self.assertRaises(RuntimeError): proof.audit_gpu_thumbnail_save(self.protocol, self.profile, 123, self.binding, self.project)

    def test_active_painter_save_retains_exact_page_without_new_scenario(self):
        fixture, _ = public_save_fixture(False); self.addCleanup(fixture.doCleanups)
        result = proof.audit_active_painter_save(fixture.protocol, fixture.profile, 123, fixture.binding, fixture.project)
        self.assertEqual(result['page_identity'], [900])

    def test_active_save_requires_real_reentry_and_exact_page(self):
        for change in ('close', 'page'):
            fixture, rows = public_save_fixture(True); self.addCleanup(fixture.doCleanups)
            restored = rows[-1]['value']['payload']['payload']['state']
            if change == 'close': restored['painter_on'] = False
            else: restored['painter']['meshes'][0]['residency_semantic']['visible_hash'] = 901
            fixture.protocol.write_text('\n'.join(json.dumps(row) for row in rows)+'\n', encoding='utf-8')
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                proof.audit_active_painter_save(fixture.protocol, fixture.profile, 123, fixture.binding, fixture.project)

    def test_active_save_cannot_change_other_channel(self):
        fixture, rows = public_save_fixture(False); self.addCleanup(fixture.doCleanups)
        rows[3]['value']['payload']['payload']['state']['volumes'][0]['paint_annotations']['seam']['annotation_hash'] = 999
        fixture.protocol.write_text('\n'.join(json.dumps(row) for row in rows)+'\n', encoding='utf-8')
        with self.assertRaises(RuntimeError):
            proof.audit_active_painter_save(fixture.protocol, fixture.profile, 123, fixture.binding, fixture.project)

    def test_missing_failed_duplicate_or_other_request_producer_markers_are_rejected(self):
        original = copy.deepcopy(self.rows)
        for mode in ('missing', 'failed', 'duplicate', 'request'):
            self.rows = copy.deepcopy(original)
            if mode == 'missing': self.rows.pop()
            elif mode == 'failed': self.rows[-1]['result'] = 'failed'
            elif mode == 'duplicate': self.rows.append(dict(self.rows[-1]))
            else: self.rows[-1]['request_id'] = 'other'
            with self.subTest(mode=mode), self.assertRaises(RuntimeError): self.audit()

    def test_marker_scope_cannot_be_cropped_to_hide_late_legacy_rebuild(self):
        self.rows.insert(-1, dict(pid='123', seq='104', phase='gpu_paint_scene_legacy_memory', boundary='cache_rebuild_before'))
        self.binding['native_through_seq'] = 104
        with self.assertRaises(RuntimeError): self.audit()
        self.binding['native_through_seq'] = 106
        with self.assertRaises(RuntimeError): self.audit()

    def test_reversed_or_nonzero_result_save_markers_are_rejected(self):
        self.rows[-1]['ts_us'] = '1000'
        with self.assertRaises(RuntimeError): self.audit()
        self.rows[-1]['ts_us'] = '1060'; self.rows[-1]['save_result'] = '1'
        with self.assertRaises(RuntimeError): self.audit()

    def test_baseline_response_cannot_be_moved_after_the_save_request(self):
        self.write()
        rows = self.protocol.read_text(encoding='utf-8').splitlines()
        rows[1], rows[2] = rows[2], rows[1]
        self.protocol.write_text('\n'.join(rows)+'\n', encoding='utf-8')
        with self.assertRaises(RuntimeError): proof.audit_gpu_thumbnail_save(self.protocol, self.profile, 123, self.binding, self.project)


def public_save_fixture(deferred=True):
    fixture = SaveFixture(methodName='test_active_painter_save_retains_exact_page_without_new_scenario')
    fixture.setUp()
    before = state(True); before['snapshot_time'] = 5
    after = state(not deferred); after['snapshot_time'] = 6 if deferred else 5
    restored = copy.deepcopy(after); restored.update(painter_on=True, paint_on=True)
    fixture.before, fixture.after = before, after
    fixture.rows = [dict(pid='123', seq='90', ts_us='900', phase='gpu_paint_test_save_action',
                         result='requested', request_id='r2', project_id='60', source_snapshot_time='5')]+(
        [dict(pid='123', seq='95', ts_us='950', phase='gpu_paint_gizmo_action', result='resumed',
              project_id='60', logical_gizmo_closed='1')] if deferred else [])+[
        dict(pid='123', seq='100', ts_us='1000', phase='gpu_paint_test_save_action', result='admitted',
             request_id='r2', project_id='60', deferred=str(int(deferred)), logical_gizmo_closed=str(int(deferred)))]+fixture.rows
    rows = []
    def pair(request_id, op, observed, **extra):
        payload = dict(native_pid=123, request_id=request_id, op=op, **extra)
        rows.append({'kind': 'request', 'value': {'command': 'gpu_paint_test', 'payload': payload}})
        reply = dict(native_pid=123, request_id=request_id, state=observed)
        if op == 'save': reply.update(save_result=0, saved_path=str(fixture.project), normal_save_action=True, save_action_deferred=deferred)
        rows.append({'kind': 'response', 'value': {'command': 'cmd_respone', 'payload': {'code': 0, 'payload': reply}}})
    pair('r1', 'state', before)
    pair('r2', 'save', after, path=str(fixture.project), normal_save_action=True)
    if deferred:
        pair('r3', 'select_all', after); pair('r4', 'render', after)
        pair('r5', 'gizmo', restored, target='paint')
        pair('r6', 'view', restored, direction='front', fit='selection')
        pair('r7', 'state', restored)
        restored_id = 'r7'
    else:
        pair('r3', 'state', restored); restored_id = 'r3'
    fixture.protocol.write_text('\n'.join(json.dumps(row) for row in rows)+'\n', encoding='utf-8')
    fixture.profile.write_text('\n'.join(' '.join(f'{key}={value}' for key, value in row.items()) for row in fixture.rows), encoding='utf-8')
    fixture.binding.update(schema='actual_painter_initiated_save_public_action_v2', native_after_seq=89, restored_request_id=restored_id)
    return fixture, rows


class PublicSaveContracts(unittest.TestCase):
    def fixture(self, deferred=True):
        result = public_save_fixture(deferred); self.addCleanup(result[0].doCleanups)
        return result

    def audit(self, fixture):
        return proof.audit_active_painter_save(fixture.protocol, fixture.profile, 123, fixture.binding, fixture.project)

    def rewrite(self, fixture, rows):
        fixture.protocol.write_text('\n'.join(json.dumps(row) for row in rows)+'\n', encoding='utf-8')

    def test_real_deferred_save_closes_then_reenters_exact_page(self):
        fixture, _ = self.fixture()
        receipt = self.audit(fixture)
        self.assertFalse(receipt['painter_after_save_on'])
        self.assertEqual(receipt['page_identity'], [900])
        self.assertEqual(receipt['reentry_request_ids'], ['r5'])

    def test_actual_public_save_receipt_is_exact_after_persistence(self):
        for deferred in (False, True):
            fixture, _ = self.fixture(deferred)
            actual = self.audit(fixture)
            path = fixture.root/'save-receipt.json'
            path.write_text(json.dumps(actual), encoding='utf-8')
            with self.subTest(deferred=deferred):
                self.assertEqual(actual, json.loads(path.read_text(encoding='utf-8')))

    def test_immediate_admitted_public_save_may_preserve_open_painter(self):
        fixture, _ = self.fixture(False)
        receipt = self.audit(fixture)
        self.assertTrue(receipt['painter_after_save_on'])
        self.assertEqual(receipt['reentry_request_ids'], [])

    def test_pending_without_actual_native_complete_is_never_success(self):
        fixture, _ = self.fixture()
        fixture.profile.write_text('\n'.join(' '.join(f'{key}={value}' for key, value in row.items()) for row in fixture.rows[:-1]), encoding='utf-8')
        with self.assertRaises(RuntimeError): self.audit(fixture)

    def test_direct_export_cannot_replace_public_save_preflight(self):
        fixture, rows = self.fixture()
        rows[2]['value']['payload'].pop('normal_save_action'); self.rewrite(fixture, rows)
        with self.assertRaises(RuntimeError): self.audit(fixture)

    def test_deferred_without_actual_production_resume_is_rejected(self):
        fixture, _ = self.fixture()
        fixture.profile.write_text('\n'.join(' '.join(f'{key}={value}' for key, value in row.items())
            for row in fixture.rows if row.get('phase') != 'gpu_paint_gizmo_action'), encoding='utf-8')
        with self.assertRaises(RuntimeError): self.audit(fixture)

    def test_reentry_wrong_page_or_annotation_is_rejected(self):
        for field in ('page', 'annotation'):
            fixture, rows = self.fixture()
            value = rows[-1]['value']['payload']['payload']['state']
            if field == 'page': value['painter']['meshes'][0]['residency_semantic']['visible_hash'] = 999
            else: value['volumes'][0]['paint_annotations']['paint']['annotation_hash'] = 999
            self.rewrite(fixture, rows)
            with self.subTest(field=field), self.assertRaises(RuntimeError): self.audit(fixture)

    def test_wrong_snapshot_or_scope_public_receipt_is_rejected(self):
        fixture, _ = self.fixture()
        fixture.rows[0]['source_snapshot_time'] = '999'
        fixture.profile.write_text('\n'.join(' '.join(f'{key}={value}' for key, value in row.items()) for row in fixture.rows), encoding='utf-8')
        with self.assertRaises(RuntimeError): self.audit(fixture)


def active_save_fixture(directory, pid):
    """Raw public-action fixture reused by GUI report contracts; never app evidence."""
    fixture, rows = public_save_fixture(True)
    try:
        directory.mkdir()
        for path in fixture.root.iterdir():
            target = 'active-saved.3mf' if path.name == 'height-saved.3mf' else path.name
            (directory/target).write_bytes(path.read_bytes())
        for row in rows:
            payload = row['value']['payload']
            if row['kind'] == 'request':
                payload['native_pid'] = pid
                if payload['op'] == 'save': payload['path'] = str(directory/'active-saved.3mf')
            else:
                response = payload['payload']; response['native_pid'] = pid
                response['state']['native_pid'] = pid
                if 'saved_path' in response: response['saved_path'] = str(directory/'active-saved.3mf')
        (directory/'protocol.jsonl').write_text('\n'.join(json.dumps(row) for row in rows)+'\n', encoding='utf-8')
        for row in fixture.rows: row['pid'] = str(pid)
        (directory/'paint.profile.log').write_text('\n'.join(' '.join(f'{key}={value}' for key, value in row.items())
            for row in fixture.rows), encoding='utf-8')
        return proof.audit_active_painter_save(directory/'protocol.jsonl', directory/'paint.profile.log', pid,
            fixture.binding, directory/'active-saved.3mf')
    finally:
        fixture.doCleanups()


class PngContracts(unittest.TestCase):
    def test_valid_rgba_structure_and_scanline_size(self):
        self.assertEqual(proof.png_structure(png())['decompressed_scanline_bytes'], 360300)

    def test_signature_crc_truncation_and_trailing_bytes_are_rejected(self):
        good = png()
        values = [b'bad'+good[3:], good[:30]+bytes([good[30]^1])+good[31:], good[:-1], good+b'x']
        for value in values:
            with self.subTest(length=len(value)), self.assertRaises(RuntimeError): proof.png_structure(value)

    def test_wrong_dimensions_and_invalid_filter_are_rejected(self):
        with self.assertRaises(RuntimeError): proof.png_structure(png(299, 300))
        with self.assertRaises(RuntimeError): proof.png_structure(png(raw=(b'\x05'+b'\0'*1200)*300))

    def test_truncated_or_excessive_zlib_payload_is_rejected(self):
        for raw in (b'\0'*360299, b'\0'*360301):
            with self.subTest(length=len(raw)), self.assertRaises(RuntimeError): proof.png_structure(png(raw=raw))

    def test_duplicate_ihdr_and_missing_iend_are_rejected(self):
        good = png(); ihdr = good[8:33]
        for value in (good[:33]+ihdr+good[33:], good[:-12]):
            with self.assertRaises(RuntimeError): proof.png_structure(value)

    def test_saved_3mf_requires_all_four_nonempty_valid_members(self):
        with tempfile.TemporaryDirectory() as name:
            path = Path(name)/'project.3mf'
            for missing in proof.PNG_MEMBERS:
                with zipfile.ZipFile(path, 'w') as archive:
                    archive.writestr('3D/model.model', '<model/>')
                    for member in proof.PNG_MEMBERS:
                        if member != missing: archive.writestr(member, png())
                with self.subTest(missing=missing), self.assertRaises(RuntimeError): proof.saved_pngs(path)


if __name__ == '__main__': unittest.main(verbosity=2)
