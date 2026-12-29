"""Audit actual production saves and offscreen GPU thumbnail scope.

PNG checks cover structure, CRCs and bounded decompression, not paint pixels.
The small active-painter compatibility workflow permits qualified CPU thumbnails.
"""
from pathlib import Path
import hashlib
import re
import struct
import zipfile
import zlib

from gate_support import sha256
from gui_gate import identity, paint_annotations, require, require_unchanged_channels
def native_records(path, pid):
    # Lazy import avoids the real Height driver -> this helper -> driver cycle.
    from large_height_gate import native_records as read_native
    return read_native(path, pid)


def protocol_index(path, pid):
    from large_height_gate import protocol_index as read_protocol
    return read_protocol(path, pid)

PNG_MEMBERS = ('Metadata/plate_1.png', 'Metadata/plate_no_light_1.png',
               'Metadata/top_1.png', 'Metadata/pick_1.png')
SAVE_SCHEMA = 'actual_gpu_thumbnail_save_offscreen_v1'


def pointer_valid(value):
    return isinstance(value, str) and bool(re.fullmatch(r'(?:0[xX][0-9a-fA-F]+|[0-9]+)', value)) and int(value, 16 if value.lower().startswith('0x') else 10) > 0


def png_structure(data, width=300, height=300):
    require(data.startswith(b'\x89PNG\r\n\x1a\n'), 'Thumbnail has no PNG signature')
    require(len(data) <= 64 << 20, 'Thumbnail PNG is unexpectedly large')
    cursor = 8; chunks = []; compressed = []; header = None
    while cursor < len(data):
        require(cursor+12 <= len(data), 'Truncated PNG chunk header')
        count = struct.unpack_from('>I', data, cursor)[0]
        kind = data[cursor+4:cursor+8]; end = cursor+12+count
        require(end <= len(data), 'Truncated PNG chunk data')
        payload = data[cursor+8:cursor+8+count]
        expected_crc = struct.unpack_from('>I', data, cursor+8+count)[0]
        require(zlib.crc32(kind+payload) & 0xffffffff == expected_crc, 'Thumbnail PNG chunk CRC differs')
        require(len(kind) == 4 and all(65 <= char <= 90 or 97 <= char <= 122 for char in kind), 'Invalid PNG chunk type')
        if not chunks:
            require(kind == b'IHDR' and count == 13, 'PNG must begin with one complete IHDR')
        if kind == b'IHDR':
            require(header is None and count == 13, 'Duplicate or malformed PNG IHDR')
            header = struct.unpack('>IIBBBBB', payload)
            require(header == (width, height, 8, 6, 0, 0, 0), 'Thumbnail dimensions or RGBA8 layout differ')
        elif kind == b'IDAT':
            require(header is not None and b'IEND' not in chunks, 'PNG IDAT ordering is invalid')
            compressed.append(payload)
        elif kind == b'IEND':
            require(count == 0 and end == len(data), 'PNG IEND is nonempty or trailing bytes remain')
        else:
            require(kind[0] & 32, 'Unsupported critical PNG chunk')
        chunks.append(kind); cursor = end
        if kind == b'IEND': break
    require(header is not None and chunks[-1:] == [b'IEND'] and compressed and any(compressed),
            'Thumbnail PNG lacks complete image data or IEND')
    expected_bytes = (width*4+1)*height
    decoder = zlib.decompressobj()
    raw = decoder.decompress(b''.join(compressed), expected_bytes+1)
    require(decoder.eof and not decoder.unconsumed_tail and not decoder.unused_data and len(raw) == expected_bytes,
            'Thumbnail PNG decompressed data length or stream termination differs')
    require(all(raw[row*(width*4+1)] <= 4 for row in range(height)), 'Thumbnail PNG scanline filter is invalid')
    return {'width': width, 'height': height, 'bit_depth': 8, 'color_type': 6,
            'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
            'chunk_crc_verified': True, 'decompressed_scanline_bytes': len(raw),
            'scope': 'PNG structure and bounded zlib/scanline validity; pixels are not decoded'}


def saved_pngs(project):
    with zipfile.ZipFile(project) as archive:
        names = archive.namelist()
        require(len(names) == len(set(names)), 'Saved 3MF contains duplicate ZIP member names')
        require(archive.testzip() is None, 'Actual saved 3MF ZIP CRC failed')
        require(any(name.lower().endswith('.model') for name in names), 'Saved 3MF lacks its actual model member')
        output = {}
        for name in PNG_MEMBERS:
            require(name in names, 'Saved 3MF lacks a required thumbnail: '+name)
            item = archive.getinfo(name)
            require(0 < item.file_size <= 64 << 20, 'Saved thumbnail member is empty or too large')
            output[name] = png_structure(archive.read(name))
    return output


def response_position(rows, request_id):
    found = []
    for index, row in enumerate(rows):
        if row.get('kind') != 'response': continue
        value = row.get('value', {})
        if value.get('command') != 'cmd_respone': continue
        payload = value.get('payload', {})
        if isinstance(payload, dict) and isinstance(payload.get('payload'), dict) and payload['payload'].get('request_id') == request_id:
            found.append(index)
    require(len(found) == 1, 'Actual save has no unique response')
    return found[0]


def save_raw(protocol, pid, binding, project):
    requests, responses, positions, rows = protocol_index(protocol, pid)
    before_id, save_id = binding['before_request_id'], binding['save_request_id']
    require(all(key in requests and key in responses for key in (before_id, save_id)), 'Save request/state replies are missing')
    require(requests[before_id].get('op') == 'state' and requests[save_id].get('op') == 'save' and
            positions[before_id] < positions[save_id] and
            Path(requests[save_id]['path']).resolve() == Path(project).resolve(), 'Save evidence is not the actual production save request')
    before, after = responses[before_id].get('state'), responses[save_id].get('state')
    require(isinstance(before, dict) and isinstance(after, dict) and
            before.get('native_pid') == pid and after.get('native_pid') == pid, 'Save states belong to another process')
    require(responses[save_id].get('save_result') == 0 and
            Path(responses[save_id]['saved_path']).resolve() == Path(project).resolve(), 'Production save did not finish this archive')
    end = response_position(rows, save_id)
    require(positions[before_id] < response_position(rows, before_id) < positions[save_id] < end,
            'Raw baseline/save request responses are reordered')
    for row in rows[positions[before_id]:end+1]:
        if row.get('kind') != 'request': continue
        value = row.get('value', {}); payload = value.get('payload', {})
        require(value.get('command') == 'gpu_paint_test' and
                (payload.get('op') in ('state', 'render') or payload.get('request_id') == save_id),
                'A different mutating operation intervened in the save window')
    require(before['project_id'] == after['project_id'], 'Save changed the source project')
    return before, after


def save_producer_window(profile, pid, binding):
    rows = native_records(profile, pid)
    markers = [row for row in rows if row.get('phase') == 'gpu_paint_test_save' and
               row.get('request_id') == binding['save_request_id']]
    require(len(markers) == 2, 'Actual production save requires one native started/complete request pair')
    markers.sort(key=lambda row: int(row['seq']))
    started, complete = markers
    require(started.get('result') == 'started' and complete.get('result') == 'complete' and
            complete.get('save_result') == '0' and int(started['seq']) < int(complete['seq']) and
            int(started['ts_us']) < int(complete['ts_us']), 'Actual production save failed or has invalid native producer order')
    lower, upper = binding['native_after_seq'], binding['native_through_seq']
    require(type(lower) is int and type(upper) is int and 0 <= lower < int(started['seq']) <
            int(complete['seq']) <= upper, 'Save producer markers escape their actual sampled sequence envelope')
    selected = [row for row in rows if int(started['seq']) < int(row['seq']) < int(complete['seq'])]
    return selected, {'schema': 'test_mode_actual_save_producer_scope_v1',
                      'request_id': binding['save_request_id'], 'started': started, 'complete': complete,
                      'elapsed_us': int(complete['ts_us'])-int(started['ts_us'])}


def audit_gpu_thumbnail_save(protocol, profile, pid, binding, project, *, expected_source_facets=8_461_756):
    require(type(expected_source_facets) is int and 0 < expected_source_facets <= 0xffffffff,
            'Expected source facets must be a positive uint32 integer')
    require(binding.get('schema') == SAVE_SCHEMA, 'Missing real GPU thumbnail save binding')
    before, after = save_raw(protocol, pid, binding, project)
    require(before.get('painter_on') is False and after.get('painter_on') is False,
            'Large saved-thumbnail oracle requires the ordinary Scene after painter exit')
    # These IPC observations straddle two GUI callbacks. A queued real onscreen
    # frame may run after the baseline reply and before the save starts. They
    # diagnose presentation progress; native producer/draw scopes below enforce
    # that the actual synchronous save and each offscreen draw write no ACK.
    require(before['volumes'] == after['volumes'], 'Thumbnail save changed published paint content/source scope')
    require(len(before['volumes']) == 1, 'Large thumbnail fixture requires one exact source volume')
    volume = before['volumes'][0]
    require(volume['source_facets'] == expected_source_facets and not volume['annotation_empty'] and
            volume['annotation_token_valid'], 'Large thumbnail save lacks current published source annotation')
    rows, producer = save_producer_window(profile, pid, binding)
    barriers = [row for row in rows if row.get('phase') == 'gpu_paint_legacy_projection_barrier' and row.get('consumer') == 'save']
    require(len(barriers) == 1 and barriers[0].get('result') == 'accepted', 'Actual save hierarchy-consumer admission is missing')
    require(not any(row.get('phase') == 'gpu_paint_scene_legacy_memory' and
                    row.get('boundary') in ('cache_rebuild_before', 'cache_rebuild_cleared', 'facets_ready') for row in rows),
            'Large GPU thumbnail save entered legacy get_facets/cache expansion')
    require(not any(row.get('phase') == 'gpu_paint_scene_presentation' and row.get('result') == 'complete' for row in rows),
            'Offscreen thumbnails wrote an ordinary Scene presentation ACK')
    for row in rows:
        for key in ('cpu_full_materialization', 'full_store_materialized_nodes', 'legacy_plan_materialized_nodes'):
            require(key not in row or row[key] == '0', 'Thumbnail save materialized a full CPU hierarchy: '+key)
    thumbnail = [row for row in rows if row.get('phase') == 'gpu_paint_thumbnail_native']
    require(thumbnail and all(row.get('result') == 'ready' for row in thumbnail),
            'Required large GPU thumbnail was blocked or used cached CPU fallback')
    require({row.get('mode') for row in thumbnail} == {'lit', 'ban_light'}, 'Missing ordinary or ban-light GPU thumbnail render')
    require(sum(row['mode'] == 'lit' for row in thumbnail) >= 2,
            'Saved front and top thumbnails require their actual complete lit GPU draws')
    contexts = set(); revisions = set(); proofs = []
    for row in thumbnail:
        expected = {'volume_id': volume['volume_id'], 'source_facets': volume['source_facets'],
                    'annotation_timestamp': volume['paint_annotations']['paint']['annotation_timestamp'],
                    'annotation_token': volume['annotation_token'], 'complete': 1, 'pending': 0,
                    'provisional': 0, 'scene_ack_written': 0, 'cpu_full_materialization': 0,
                    'offscreen': 1, 'source_body_indexed': 1, 'native_required': 1}
        require(all(row.get(key) == str(value) for key, value in expected.items()), 'Thumbnail complete/current GPU scope is invalid')
        require(int(barriers[0]['seq']) < int(row['seq']), 'Thumbnail event predates the actual save admission')
        for prefix in ('scene_frame_serial', 'complete_scene_frame_serial'):
            require(row.get(prefix+'_before') is not None and row.get(prefix+'_before') == row.get(prefix+'_after'),
                    'Offscreen thumbnail changed '+prefix)
        require(pointer_valid(row.get('canvas')) and pointer_valid(row.get('context')),
                'Thumbnail has no actual canvas/context scope')
        require(int(row.get('commit_revision', 0)) > 0, 'Thumbnail has no committed Page revision')
        contexts.add((row['canvas'], row['context'])); revisions.add(row['commit_revision']); proofs.append(row)
    require(len(contexts) == 1 and len(revisions) == 1, 'Save thumbnails used inconsistent canvas/context or committed revision')
    return {'schema': SAVE_SCHEMA, 'native_pid': pid, 'request_binding': dict(binding),
            'project_id': before['project_id'], 'volume_id': volume['volume_id'], 'source_facets': volume['source_facets'],
            'annotation_timestamp': volume['paint_annotations']['paint']['annotation_timestamp'],
            'annotation_token': volume['annotation_token'], 'commit_revision': int(next(iter(revisions))),
            'scene_before': before['scene'], 'scene_after': after['scene'], 'native_thumbnail_rows': proofs,
            'scene_observation_scope': 'Cross-request presentation progress is diagnostic; native save/draw ACK scopes remain strict',
            'producer_scope': producer, 'save_admission': barriers[0],
            'saved_project_sha256': sha256(project), 'png_members': saved_pngs(project)}


def actual_gpu_thumbnail_save(app, directory, project, *, expected_source_facets=8_461_756):
    """Observe the existing real save phase without changing product state."""
    require(type(expected_source_facets) is int and 0 < expected_source_facets <= 0xffffffff,
            'Expected source facets must be a positive uint32 integer')
    app.state(); before_id = app.last_request_id
    profile = Path(directory)/'paint.profile.log'
    lower = max((int(row['seq']) for row in native_records(profile, app.process.pid)), default=0)
    app.op('save', path=str(project)); save_id = app.last_request_id
    upper = max((int(row['seq']) for row in native_records(profile, app.process.pid)), default=0)
    binding = {'schema': SAVE_SCHEMA, 'before_request_id': before_id, 'save_request_id': save_id,
               'native_after_seq': lower, 'native_through_seq': upper}
    return audit_gpu_thumbnail_save(Path(directory)/'protocol.jsonl', profile, app.process.pid, binding, project,
                                    expected_source_facets=expected_source_facets)


def actual_active_painter_save(app, directory, project):
    """Request public Save from a fresh painted Page, then inspect its real result."""
    before = app.state(); before_id = f'r{app.sequence:05d}'
    require(before['painter_on'] and before['paint_on'], 'Save was not initiated from the actual painter')
    expected = identity(before)
    profile = Path(directory)/'paint.profile.log'
    lower = max((int(row['seq']) for row in native_records(profile, app.process.pid)), default=0)
    # The single reply arrives only after the production continuation actually
    # exports the archive. No -1 retry or mutating polling substitutes for Save.
    reply = app.op('save', path=str(project), normal_save_action=True)
    save_id = f'r{app.sequence:05d}'
    after = reply['state']
    if not after.get('painter_on'):
        app.enter()
    else:
        app.settled(paint=True)
    restored = app.state(); restored_id = f'r{app.sequence:05d}'
    require(identity(restored) == expected, 'Painter-initiated Save/reentry changed committed painting')
    upper = max((int(row['seq']) for row in native_records(profile, app.process.pid)), default=0)
    binding = {'schema': 'actual_painter_initiated_save_public_action_v2',
               'before_request_id': before_id, 'save_request_id': save_id,
               'restored_request_id': restored_id, 'native_after_seq': lower, 'native_through_seq': upper}
    return audit_active_painter_save(Path(directory)/'protocol.jsonl', profile, app.process.pid, binding, project)


def audit_active_painter_save(protocol, profile, pid, binding, project):
    require(binding.get('schema') == 'actual_painter_initiated_save_public_action_v2', 'Missing public painter-initiated Save binding')
    before, after = save_raw(protocol, pid, binding, project)
    _, producer = save_producer_window(profile, pid, binding)
    requests, responses, positions, raw = protocol_index(protocol, pid)
    save_id = binding['save_request_id']; restored_id = binding['restored_request_id']
    require(requests[save_id].get('normal_save_action') is True and
            responses[save_id].get('normal_save_action') is True, 'Save bypassed the production public-action preflight')
    require(before.get('painter_on') is True and before.get('paint_on') is True, 'Save was not actually initiated while painting')
    require(restored_id in requests and restored_id in responses and requests[restored_id].get('op') == 'state' and
            positions[save_id] < positions[restored_id], 'Saved painting has no later actual reentry observation')
    restored = responses[restored_id].get('state')
    require(isinstance(restored, dict) and restored.get('native_pid') == pid and
            restored.get('painter_on') is True and restored.get('paint_on') is True,
            'Actual Save/reentry did not restore the paint gizmo')
    save_response = response_position(raw, save_id)
    reentries = []
    for row in raw[save_response+1:positions[restored_id]+1]:
        if row.get('kind') != 'request': continue
        value = row.get('value', {}); payload = value.get('payload', {})
        permitted = payload.get('op') in ('state', 'render', 'select_all') or (
            payload.get('op') == 'view' and payload.get('direction') == 'front' and payload.get('fit') == 'selection') or (
            payload.get('op') == 'gizmo' and payload.get('target') == 'paint')
        require(value.get('command') == 'gpu_paint_test' and permitted,
                'Another mutation intervened between actual Save and semantic reentry')
        if payload.get('op') == 'gizmo': reentries.append(payload['request_id'])
    if not after.get('painter_on'):
        require(len(reentries) == 1, 'Public Save closed the painter without one real toolbar reentry')
    require(identity(before) == identity(restored), 'Public painter-initiated Save/reentry changed the exact Page value')
    require_unchanged_channels(paint_annotations(before), paint_annotations(after), 'paint')
    require(paint_annotations(after) == paint_annotations(restored), 'Reentry changed actual published annotation contents')
    require(any(not row[2] for row in paint_annotations(after)['paint']), 'Public Save failed to publish nonempty painting')
    scope = lambda state: (state['project_id'], [(row['object_id'], row['volume_id'], row['source_facets']) for row in state['volumes']])
    require(scope(before) == scope(after) == scope(restored), 'Public Save/reentry changed source geometry scope')
    rows = native_records(profile, pid)
    actions = [row for row in rows if row.get('phase') == 'gpu_paint_test_save_action' and row.get('request_id') == save_id]
    requested = [row for row in actions if row.get('result') == 'requested']
    admitted = [row for row in actions if row.get('result') == 'admitted']
    require(len(requested) == len(admitted) == 1 and len(actions) == 2, 'Public Save has no unique native request/admission pair')
    first, ready = requested[0], admitted[0]
    require(all(row.get('project_id') == str(before['project_id']) for row in actions) and
            first.get('source_snapshot_time') == str(before['snapshot_time']) and
            binding['native_after_seq'] < int(first['seq']) < int(ready['seq']) < int(producer['started']['seq']),
            'Native public Save action does not match its raw project/snapshot/request ordering')
    deferred = responses[save_id].get('save_action_deferred')
    require(type(deferred) is bool and ready.get('deferred') == str(int(deferred)) and
            ready.get('logical_gizmo_closed') == str(int(not after.get('painter_on'))),
            'Actual public Save disposition differs from its native continuation')
    resumed = [row for row in rows if int(first['seq']) < int(row['seq']) < int(ready['seq']) and
               row.get('phase') == 'gpu_paint_gizmo_action' and row.get('result') == 'resumed' and
               row.get('project_id') == str(before['project_id']) and row.get('logical_gizmo_closed') == '1']
    if deferred:
        require(not after.get('painter_on') and len(resumed) == 1,
                'Deferred public Save did not complete its real normal close/publication continuation')
    else:
        require(not resumed, 'Immediate Save unexpectedly claims a deferred continuation')
    return {'schema': binding['schema'], 'native_pid': pid, 'request_binding': dict(binding),
            'page_identity': identity(restored), 'saved_project': str(project), 'saved_sha256': sha256(project),
            'producer_scope': producer, 'public_action_scope': {'requested': first, 'admitted': ready, 'resumed': resumed},
            'painter_after_save_on': after.get('painter_on'),
            'published_annotations': {channel: [list(record) for record in records]
                                      for channel, records in paint_annotations(after).items()},
            'reentry_request_ids': reentries, 'png_members': saved_pngs(project)}
