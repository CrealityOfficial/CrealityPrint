"""Strict, streaming validation of the independent same-framebuffer contour pair.

This is a post-endpoint correctness observation, never a candidate draw receipt.
No color-neighborhood dilation or missing-pixel allowance is used.
"""
import hashlib
import json
import math
from pathlib import Path
import struct

MAGIC = 0x00323346524f5043
ORACLE_SCHEMA = 'gpu_fill_production_selector_boundary_f32_v1'
CANDIDATE_BOUNDARY_SCHEMA = 'gpu_fill_candidate_boundary_selector_f32_v1'
RASTER_SCHEMA = 'gpu_fill_same_framebuffer_reference_v1'
MAX_EDGES = (32 << 20) // 24


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def validate_failed_reference_suppression(receipt, draw_receipts):
    """Validate the native post-draw fault observation, never performance proof."""
    require(receipt.get('complete') is False and receipt.get('state') == 'failed'
            and receipt.get('fault_after_reference_draw') is True
            and receipt.get('error') == 'injected failure after independent reference draw',
            'actual post-reference-draw fault evidence absent')
    frame=receipt.get('suppressed_frame_serial')
    require(type(frame) is int and frame > 0 and receipt.get('candidate_receipt_suppressed') is True
            and receipt.get('reference_frame') is True
            and receipt.get('candidate_performance_evidence') is False, 'reference fault suppression absent')
    require(bool(draw_receipts) and all(type(row.get('frame_serial')) is int for row in draw_receipts)
            and not any(row['frame_serial'] == frame for row in draw_receipts),
            'reference fault frame polluted candidate receipt')
    # The reference frame must still lie within the bounded witness inventory;
    # an arbitrarily later receipt ring cannot prove its absence.
    require(len(draw_receipts) <= 8 and min(row['frame_serial'] for row in draw_receipts) < frame,
            'reference fault outside candidate witness window')
    return dict(complete=True,suppressed_frame_serial=frame,candidate_receipt_pollution=False,
                candidate_performance_evidence=False,acceptance_complete=False)


def fnv(data, value=14695981039346656037):
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return value


def frozen_file(path, size=None):
    path = Path(path)
    require(path.is_absolute() and path.is_file() and not path.is_symlink(), 'reference artifact path')
    if size is not None:
        require(path.stat().st_size == size, 'reference artifact length')
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(65536), b''):
            digest.update(block)
    return dict(path=str(path), bytes=path.stat().st_size, sha256=digest.hexdigest())


def oracle_provenance(manifest):
    candidate=manifest.get('schema') == CANDIDATE_BOUNDARY_SCHEMA
    require(manifest.get('candidate_members_consumed') is False and
            manifest.get('float_source') == 'production_selector_vertices', 'selector geometry provenance')
    if candidate:
        require(manifest.get('production_selector_oracle') is False and
                manifest.get('candidate_boundary_consumed') is True and
                manifest.get('independent_membership') is False, 'candidate boundary provenance')
        roots=manifest.get('root_count')
        require(type(roots) is int and 0 < roots < 0xffffffff, 'candidate source root count')
    else:
        require(manifest.get('schema') == ORACLE_SCHEMA and manifest.get('production_selector_oracle') is True
                and manifest.get('candidate_boundary_consumed',False) is False,
                'independent oracle provenance')
        roots=8461756
    return dict(candidate_boundary_consumed=candidate, independent_membership=not candidate,
                root_count=roots, evidence_scope='selector_endpoint_raster' if candidate else 'independent_selector_boundary_raster')


def validate_oracle(manifest_path, identity, loaded_hashes=None):
    manifest_path = Path(manifest_path)
    frozen_file(manifest_path)
    require(manifest_path.stat().st_size <= 8192, 'oracle manifest bound')
    manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
    provenance=oracle_provenance(manifest)
    if loaded_hashes is not None:
        require(loaded_hashes == (manifest['root_uv_fnv'],manifest['float_fnv']), 'loaded oracle hash differs')
    for key,value in manifest['identity'].items():
        require(key in identity and identity[key] == value, 'oracle identity: '+key)
    for key in ('request','parameter_generation','source_mesh_revision','source_commit_revision',
                'seed_key','material','angle_degrees','clip_active','clip_plane'):
        require(key in manifest['identity'], 'oracle identity missing: '+key)
    count=manifest['count'];require(type(count) is int and 0 < count <= MAX_EDGES, 'oracle edge bound')
    binary=Path(manifest['binary_path']);uv_path=Path(manifest['root_uv_path'])
    evidence=[frozen_file(manifest_path),frozen_file(binary,96+72*count),frozen_file(uv_path)]
    require(uv_path.stat().st_size <= count*256, 'oracle UV stream bound')
    uv_hash=float_hash=14695981039346656037
    with binary.open('rb') as stream,uv_path.open('r',encoding='utf-8') as uv_stream:
        header=struct.unpack('<12Q',stream.read(96))
        expected=(MAGIC,1,96,72,count,*[identity[k] for k in ('request','parameter_generation',
                   'source_mesh_revision','source_commit_revision')])
        require(header[:9] == expected and header[11] == 0, 'oracle binary header identity')
        for _ in range(count):
            record=stream.read(72);uv=struct.unpack('<6q',record[:48]);points=struct.unpack('<6f',record[48:])
            line=uv_stream.readline(1024);require(line.endswith('\n'), 'oracle UV record bound')
            require(list(uv) == json.loads(line), 'oracle root UV order differs')
            require(0 <= uv[0] < provenance['root_count'] and
                    (0 <= uv[5] < provenance['root_count'] or uv[5] == 0xffffffff), 'oracle root bound')
            require(all(0 <= x <= 1 << 31 for x in uv[1:5]) and uv[1]+uv[2] <= 1 << 31
                    and uv[3]+uv[4] <= 1 << 31 and uv[1:3] != uv[3:5], 'oracle UV geometry')
            require(all(math.isfinite(x) for x in points), 'oracle float nonfinite')
            uv_hash=fnv(record[:48],uv_hash);float_hash=fnv(record[48:],float_hash)
        require(uv_stream.read(1) == '', 'oracle extra UV rows')
    require(header[9] == uv_hash and header[10] == float_hash
            and manifest['root_uv_fnv'] == f'{uv_hash:016x}'
            and manifest['float_fnv'] == f'{float_hash:016x}', 'oracle binary hash')
    return evidence


def compare_reference_raster(receipt, expected_identity):
    require(receipt.get('schema') == RASTER_SCHEMA, 'reference raster schema')
    for flag in ('complete','independent_geometry','same_actual_framebuffer','base_equal',
                 'depth_unchanged','state_equal','candidate_receipt_suppressed','reference_frame'):
        require(receipt.get(flag) is True, 'reference raster incomplete: '+flag)
    require(receipt['identity'] == expected_identity, 'reference raster current identity differs')
    require(0 < receipt['actual_frame'] < receipt['reference_frame_serial'], 'reference frame order')
    width,height=receipt['width'],receipt['height']
    require(type(width) is int and type(height) is int and 0 < width <= 8192 and 0 < height <= 8192,
            'reference dimensions')
    require(expected_identity['viewport'] == [0,0,width,height], 'reference viewport')
    evidence=validate_oracle(receipt['oracle_manifest_path'],expected_identity,
                             (receipt['oracle_root_uv_fnv'],receipt['oracle_float_fnv']))
    names=('base_rgba','actual_rgba','reference_rgba','base_depth','actual_depth',
           'reference_depth','reference_base_rgba','reference_base_depth')
    files={name:Path(receipt['files'][name]) for name in names}
    require(len(set(files.values())) == len(names), 'reference artifact aliases')
    evidence.extend(frozen_file(path,width*height*4) for path in files.values())
    streams={name:path.open('rb') for name,path in files.items()}
    expected_count=actual_count=extras=missing=color_mismatches=0
    try:
        for offset in range(0,width*height,16384):
            length=min(16384,width*height-offset)*4
            block={name:stream.read(length) for name,stream in streams.items()}
            require(block['base_rgba'] == block['reference_base_rgba'], 'reference base RGBA changed')
            require(block['base_depth'] == block['reference_base_depth'] == block['actual_depth']
                    == block['reference_depth'], 'reference depth changed')
            for p in range(0,length,4):
                base=block['base_rgba'][p:p+4];actual=block['actual_rgba'][p:p+4]
                reference=block['reference_rgba'][p:p+4]
                expected=reference != base and min(reference[:3]) >= 220
                observed=actual != base and min(actual[:3]) >= 220
                expected_count+=expected;actual_count+=observed
                extras+=observed and not expected;missing+=expected and not observed
                color_mismatches+=actual != reference
    finally:
        for stream in streams.values(): stream.close()
    require(expected_count > 0, 'reference white pixel observation empty')
    require(not (extras or missing or color_mismatches),
            f'reference pixel mismatch: missing={missing}, extras={extras}, RGBA={color_mismatches}')
    provenance=oracle_provenance(json.loads(Path(receipt['oracle_manifest_path']).read_text(encoding='utf-8')))
    return dict(complete=True, strict_geometry_raster=True, expected_white_pixels=expected_count,
                actual_white_pixels=actual_count, missing_pixels=missing, extra_pixels=extras,
                rgba_mismatches=color_mismatches, artifacts=evidence,
                candidate_performance_evidence=False, acceptance_complete=False, **provenance)
