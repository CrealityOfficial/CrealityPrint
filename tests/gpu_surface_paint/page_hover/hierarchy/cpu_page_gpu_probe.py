"""Validate actual-draw TF and copied multisample observations; no acceptance grade."""
import json
import math
from pathlib import Path
import struct

from cpu_page_reference_raster import frozen_file, require, validate_oracle

SCHEMA='gpu_fill_vertex_sample_probe_v1'
STAGES=('actual_base','actual_after','reference_base','reference_after')


def validate_tf_layout(layout, expected_program):
    """Observed enumeration order never replaces exact byte offsets and stride."""
    try:
        require(layout['schema'] == 'gpu_contour_tf_layout_v1' and layout['program'] == expected_program > 0
                and layout['current_program'] == expected_program and layout['linked'] == 1
                and layout['count'] == 2 and layout['mode'] == 35980 and layout['error_before'] == 0
                and layout['query_error'] == 0 and layout['layout_query_supported'] is True
                and layout['varying_resource_count'] == 2 and layout['buffer_resource_count'] == 1, 'TF reflected program/configuration')
        for key,resources in (('legacy',False),('varyings',True)):
            rows=layout[key]
            require(len(rows) == 2 and {row['index'] for row in rows} == {0,1}
                    and {row['name'] for row in rows} == {'gl_Position','clipped'}, 'TF reflected names/duplicates')
            for row in rows:
                position=row['name'] == 'gl_Position'
                require(row['type'] == (35666 if position else 5126)
                        and row['array_size' if resources else 'size'] == 1 and row['error'] == 0, 'TF reflected type/size/error')
                if resources:
                    require(row['offset'] == (0 if position else 16) and row['buffer_index'] == 0, 'TF canonical byte offsets/buffer')
                else: require(row['length'] == len(row['name']), 'TF reflected name truncation')
        buffers=layout['buffers']
        require(len(buffers) == 1 and buffers[0]['index'] == 0 and buffers[0]['binding'] == 0
                and buffers[0]['stride'] == 20 and buffers[0]['active_variables'] == 2 and buffers[0]['error'] == 0, 'TF canonical buffer stride')
    except (KeyError,TypeError) as error:
        raise ValueError('TF layout reflection missing or malformed') from error


def validate_ssbo_binding(row):
    """Recompute the readable interval; a positive query does not prove BindRange."""
    try:
        values=[row[key] for key in ('buffer','raw_indexed_start','raw_indexed_size','storage_bytes','start','size')]
        require(all(type(value) is int and -(1<<63) <= value < 1<<63 for value in values), 'GPU source integer range')
        buffer,start,indexed,storage,effective_start,effective_size=values
        require(buffer > 0 and start >= 0 and indexed >= 0 and storage > 0 and start <= storage
                and type(row['query_error']) is int and row['query_error'] == 0
                and type(row['error_before']) is int and row['error_before'] == 0, 'GPU source range/storage query')
        if indexed == 0:
            require(start == 0, 'GPU zero-size sentinel offset')
            expected_size=storage;source='base_zero_sentinel'
        else:
            require(indexed <= storage-start, 'GPU indexed range exceeds storage')
            expected_size=indexed;source='indexed_query'
        require(effective_start == start and effective_size == expected_size and row['size_source'] == source
                and row['valid'] is True, 'GPU effective source range mismatch')
    except (KeyError,TypeError) as error:
        raise ValueError('GPU source range metadata missing or malformed') from error


def validate_structure(evidence):
    require(evidence.get('schema') == SCHEMA and evidence.get('complete') is True, 'GPU probe incomplete')
    require(evidence.get('candidate_performance_evidence') is False, 'diagnostic cannot be performance evidence')
    require(evidence['gpu_limit_bytes'] == 32 << 20 and 0 < evidence['gpu_peak_bytes'] <= 32 << 20
            and evidence['gpu_live_bytes'] == evidence['retained_reference_bytes']
            and evidence['all_transient_objects_deleted'] is True, 'GPU probe budget/release')
    require(evidence['cpu_additional_reservation_bytes'] == 8 << 20
            and evidence['cpu_joint_reservation_bytes'] == 16 << 20, 'GPU probe CPU reservation')
    retirement=evidence['retirement']
    require(retirement['valid'] is True and retirement['pending_bytes'] == 0
            and retirement['pending_objects'] == 0 and retirement['admission_blocked'] is False, 'GPU probe retirement debt')
    require(evidence['samples'] == 4 and 0 < evidence['width'] <= 8192 and 0 < evidence['height'] <= 8192, 'GPU probe extent/samples')
    x,y,w,h=evidence['roi_gl']
    require(all(type(v) is int for v in (x,y,w,h)) and min(x,y) >= 0 and min(w,h) > 0
            and x+w <= evidence['width'] and y+h <= evidence['height'], 'GPU probe ROI')
    if evidence['capture_vertices']:
        require(evidence['link_observation'] == 'instrumented_initial_link_not_prior_binary', 'TF link observation scope')
        require(evidence['tf_varyings'] == ['gl_Position','clipped'] and evidence['tf_stride_bytes'] == 20, 'TF layout')
        for name in ('actual','reference'):
            row=evidence['draws'][name]
            require(row['complete'] is True and type(row['lines']) is int and row['lines'] > 0
                    and row['primitives_written'] == row['lines'] and row['vertices'] == row['lines']*2, 'TF primitive count')
    else:
        require(evidence['link_observation'] == 'original_link_without_tf_configuration', 'TF-off link scope')
    if evidence['capture_samples']:
        for name in STAGES:
            require(name in evidence['stages'], 'missing actual sample stage')
            row=evidence['stages'][name]
            require(row['complete'] is True and row['samples'] == 4 and row['framebuffer'] == 0
                    and row['width'] == evidence['width'] and row['height'] == evidence['height']
                    and row['roi_gl'] == evidence['roi_gl'] and row['color_internal_format'] == 'RGBA8'
                    and row['depth_internal_format'] == 'DEPTH24_STENCIL8'
                    and row['sample_storage'] == 'copied_equal_samples_no_resolve'
                    and row['private_rasterized'] is False, 'actual per-sample observation unsupported')


def _identity(row, expected):
    observed=dict(row['identity']);frame=observed.pop('frame_serial')
    require(type(frame) is int and frame > 0 and observed == expected, 'GPU probe stale draw/stage identity')
    return frame


def _float_bits(values):
    return list(struct.unpack('<'+'I'*len(values),struct.pack('<'+'f'*len(values),*values)))


def _validate_draw(row, expected, capture_vertices, reference, count):
    frame=_identity(row,expected)
    require(row['complete'] is True and row['program'] > 0 and row['vao'] > 0
            and row['lines'] == count and row['vertices'] == count*2
            and row['tf_capture'] is capture_vertices and row['clip_active'] is expected['clip_active'], 'GPU draw binding/count')
    for key,uniform in (('view_model','view_model_matrix'),('projection','projection_matrix'),('clip_plane','clip_plane')):
        require(row['uniform_bits'][uniform] == _float_bits(expected[key]), 'GPU draw actual uniform bits')
    bindings=row['ssbo'];require([v['binding'] for v in bindings] == [2,5,6], 'GPU draw indexed bindings')
    for binding in bindings:validate_ssbo_binding(binding)
    files=[]
    if reference:
        require(row['vertex_attrib0']['buffer'] > 0 and row['vertex_attrib0']['stride'] == 12
                and row['vertex_attrib0']['size'] == 3 and row['vertex_attrib0']['offset'] == 0, 'GPU reference vertex binding')
    else:
        require(bindings[0]['size'] == count*32, 'GPU DrawEdge storage count')
        files.append(frozen_file(row['draw_edges_path'],count*32))
        with Path(row['draw_edges_path']).open('rb') as stream:
            for _ in range(count):
                edge=struct.unpack('<8I',stream.read(32))
                require(edge[0] < 8461756 and edge[1] <= 2 and edge[2] <= 1 << 31
                        and 0 <= edge[3] < edge[4] <= 1 << 31 and edge[5:] == (0,0,0), 'actual DrawEdge schema')
        roots=row['roi_source_root_count'];require(type(roots) is int and 0 < roots <= 8192 and row['roi_source_record_bytes'] == 52, 'ROI source root bound')
        files.append(frozen_file(row['roi_source_roots_path'],roots*52));seen=set()
        with Path(row['roi_source_roots_path']).open('rb') as stream:
            for _ in range(roots):
                raw=stream.read(52);ids=struct.unpack('<4I',raw[:16]);points=struct.unpack('<9f',raw[16:])
                require(ids[0] < 8461756 and ids[0] not in seen and all(math.isfinite(x) for x in points), 'actual ROI source record')
                require(ids[0]*12+12 <= bindings[2]['size'] and all(v*12+12 <= bindings[1]['size'] for v in ids[1:]), 'actual source index bounds')
                seen.add(ids[0])
    if capture_vertices:
        require(isinstance(row.get('tf_reflection'),dict), 'actual TF byte layout proof absent')
        validate_tf_layout(row['tf_reflection'],row['program'])
        require(row['tf_stride_bytes'] == 20 and row['tf_bytes'] == count*40
                and row['primitives_written'] == count, 'actual TF storage/count')
        files.append(frozen_file(row['tf_path'],count*40))
        with Path(row['tf_path']).open('rb') as stream:
            for _ in range(count):
                require(all(math.isfinite(v) for v in struct.unpack('<10f',stream.read(40))), 'nonfinite actual post-VS output')
    return frame,files


def validate_gpu_probe(evidence, expected_identity, oracle_manifest, output_directory):
    """Return complete DATA observations, with correctness/performance always false."""
    validate_structure(evidence)
    directory=Path(evidence['directory'])
    require(directory.is_absolute() and directory.is_dir() and not directory.is_symlink(), 'GPU probe owned directory')
    artifacts=validate_oracle(oracle_manifest,expected_identity)
    manifest=json.loads(Path(oracle_manifest).read_text(encoding='utf-8'));count=manifest['count']
    frames={}
    for name in ('actual','reference'):
        row=evidence['draws'][name];frames[name],files=_validate_draw(row,expected_identity,evidence['capture_vertices'],name=='reference',count)
        artifacts.extend(files)
        require(all(Path(row['path']).parent.resolve() == directory.resolve() for row in files), 'GPU draw artifact escapes owned directory')
    require(frames['actual'] < frames['reference'], 'GPU probe frame order')
    require(evidence['draws']['reference']['reference_binary_path'] == manifest['binary_path'], 'GPU reference row source differs')
    for index in (1,2):
        require(evidence['draws']['actual']['ssbo'][index] == evidence['draws']['reference']['ssbo'][index], 'GPU borrowed source changed between frames')
    result=dict(complete=True,diagnostic_data_complete=True,correctness_qualified=False,
                candidate_performance_evidence=False,acceptance_complete=False,artifacts=artifacts)
    if not evidence['capture_samples']:
        for item in artifacts:require(frozen_file(item['path'],item['bytes']) == item, 'GPU probe artifact changed while validating')
        return result
    roi=evidence['roi_gl'];sample_bytes=roi[2]*roi[3]*4*16;streams={}
    try:
        for name in STAGES:
            row=evidence['stages'][name]
            require(_identity(row,expected_identity) == frames['actual' if name.startswith('actual') else 'reference'], 'GPU sample stage frame differs')
            require(row['sample_file_bytes'] == sample_bytes and row['words_per_sample'] == 4
                    and row['private_full_extent'] is True and row['private_fixed_sample_locations'] is True, 'GPU sample file layout')
            for aspect in ('depth','color'):
                path=row[aspect+'_path'];require(Path(path).parent.resolve() == directory.resolve(), 'GPU sample artifact escapes owned directory')
                artifacts.append(frozen_file(path,sample_bytes));streams[(name,aspect)]=Path(path).open('rb')
        require(len({str(Path(evidence['stages'][n][a+'_path']).resolve()) for n in STAGES for a in ('depth','color')}) == 8,
                'GPU sample artifacts alias')
        output=Path(output_directory);require(output.is_absolute() and not output.exists(), 'GPU sample analysis output must be fresh')
        output.mkdir(parents=False)
        path=output/'sample-color-change-masks.jsonl'
        base_color_equal=base_depth_equal=actual_depth_equal=reference_depth_equal=True
        different_masks=actual_changes=reference_changes=unobservable_white=0
        with path.open('w',encoding='utf-8') as masks:
            for pixel in range(roi[2]*roi[3]):
                block={key:stream.read(64) for key,stream in streams.items()}
                base_color_equal &= block[('actual_base','color')] == block[('reference_base','color')]
                base_depth_equal &= block[('actual_base','depth')] == block[('reference_base','depth')]
                actual_depth_equal &= block[('actual_base','depth')] == block[('actual_after','depth')]
                reference_depth_equal &= block[('reference_base','depth')] == block[('reference_after','depth')]
                flags={}
                for draw in ('actual','reference'):
                    changed=unknown=0
                    for sample in range(4):
                        first=block[(draw+'_base','color')][sample*16:(sample+1)*16]
                        last=block[(draw+'_after','color')][sample*16:(sample+1)*16]
                        changed |= (first != last) << sample
                        values=struct.unpack('<4f',first)
                        unknown |= (values[:3] == (1.,1.,1.)) << sample
                    flags[draw]=changed;flags[draw+'_white_base_unknown']=unknown
                for (stage,aspect),raw in block.items():
                    for sample in range(4):
                        values=struct.unpack('<4f',raw[sample*16:(sample+1)*16])
                        require(all(math.isfinite(v) and 0 <= v <= 1 for v in values), 'GPU sample value outside normalized range')
                        if aspect=='depth':require(raw[sample*16+4:(sample+1)*16] == bytes(12), 'GPU depth padding/layout differs')
                different_masks+=flags['actual'] != flags['reference']
                actual_changes+=flags['actual'].bit_count();reference_changes+=flags['reference'].bit_count()
                unobservable_white+=flags['actual_white_base_unknown'].bit_count()+flags['reference_white_base_unknown'].bit_count()
                if flags['actual'] or flags['reference']:
                    masks.write(json.dumps(dict(pixel_gl=[roi[0]+pixel%roi[2],roi[1]+pixel//roi[2]],
                        pixel_top_left=[roi[0]+pixel%roi[2],evidence['height']-1-roi[1]-pixel//roi[2]],sample_color_changed_mask=flags))+'\n')
        result.update(sample_base_color_equal=base_color_equal,sample_base_depth_equal=base_depth_equal,
                      actual_sample_depth_unchanged=actual_depth_equal,reference_sample_depth_unchanged=reference_depth_equal,
                      pixels_with_different_color_write_masks=different_masks,actual_changed_samples=actual_changes,
                      reference_changed_samples=reference_changes,unobservable_white_base_samples=unobservable_white,
                      sample_color_changed_masks_path=str(path),coverage_semantics=evidence['coverage_semantics'])
        artifacts.append(frozen_file(path))
    finally:
        for stream in streams.values():stream.close()
    for item in artifacts:require(frozen_file(item['path'],item['bytes']) == item, 'GPU probe artifact changed while validating')
    return result
