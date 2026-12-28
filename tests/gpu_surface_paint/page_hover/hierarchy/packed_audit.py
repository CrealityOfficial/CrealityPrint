"""Independent exact comparison of bounded native packed-summary artifacts."""
from __future__ import annotations

import hashlib
import math
from pathlib import Path
import struct

MAX_BYTES = 32*1024*1024
MAX_LEDGER = 1024
MAX_ACCEPTED = 64


class MissingEvidence(ValueError):
    pass


def require(value, message):
    if not value:
        raise ValueError(message)


def integer(value, minimum=0):
    return type(value) is int and value >= minimum


def valid_bindings(bindings):
    def digest(value):
        return isinstance(value,str) and len(value) == 64 and all(c in '0123456789abcdef' for c in value)
    if not isinstance(bindings,dict) or not all(digest(bindings.get(key)) for key in
            ('source_manifest_sha256','executable_sha256','asset_sha256')):
        return False
    shaders = bindings.get('shader_sha256')
    return isinstance(shaders,dict) and set(shaders) == {
        'canonical.cs','block_source.cs','block_build.cs','block_pack.cs'} and all(digest(n) for n in shaders.values())


def decode_packed(path, expected_range=None, expected_sha256=None):
    """Read the shader's binary v1 format without using its producer/parser."""
    path = Path(path)
    require(24 <= path.stat().st_size <= MAX_BYTES, 'packed artifact size is outside the hard limit')
    with path.open('rb') as stream:
        raw = stream.read(MAX_BYTES+1)
    require(24 <= len(raw) <= MAX_BYTES and len(raw)%4 == 0, 'packed artifact has invalid byte length')
    digest = hashlib.sha256(raw).hexdigest()
    require(expected_sha256 is None or digest == expected_sha256, 'packed artifact SHA differs')
    version, begin, count, node_count, link_count, word_count = struct.unpack_from('<6I', raw)
    require(version == 1 and count > 0 and begin+count <= 8461756, 'packed artifact version/range is invalid')
    require(node_count <= 32768 and link_count <= 98304, 'packed artifact exceeds native workspace capacity')
    require(link_count <= max(node_count-1,0), 'packed forest has too many links')
    require(word_count == 6+node_count*5+link_count*3 and word_count*4 == len(raw),
            'packed artifact header/count/length differs')
    require(expected_range is None or (begin,count) == tuple(expected_range), 'packed artifact range differs')
    nodes, keys = [], set()
    for i in range(node_count):
        node = struct.unpack_from('<5I', raw, 24+i*20)
        root, low, high, depth, flags = node
        require(begin <= root < begin+count and depth <= 31 and flags >> 1 <= 64,
                'packed canonical root/depth/material is invalid')
        require((low | high << 32) < (1 << (2*depth)), 'packed canonical path has unused bits')
        key = node[:4]
        require(key not in keys, 'duplicate packed canonical key')
        keys.add(key); nodes.append(node)
    ordered = sorted(nodes)
    indices = {node[:4]: i for i,node in enumerate(ordered)}
    remap = [indices[node[:4]] for node in nodes]
    links, pairs = [], set()
    parents = list(range(node_count))
    def find(index):
        while parents[index] != index:
            parents[index] = parents[parents[index]]
            index = parents[index]
        return index
    offset = 24+node_count*20
    for i in range(link_count):
        a,b,bits = struct.unpack_from('<3I',raw,offset+i*12)
        require(a < node_count and b < node_count and a != b, 'packed link endpoint is invalid')
        require(math.isfinite(struct.unpack('<f',struct.pack('<I',bits))[0]), 'packed link weight is nonfinite')
        require(nodes[a][4] >> 1 == nodes[b][4] >> 1, 'packed link joins different materials')
        a,b = sorted((remap[a],remap[b]))
        require((a,b) not in pairs, 'duplicate packed link endpoints')
        pairs.add((a,b))
        first,second = find(a),find(b)
        require(first != second, 'packed forest contains a cycle')
        parents[first] = second
        links.append((a,b,0 if bits in (0,0x80000000) else bits))
    after = hashlib.sha256()
    length = 0
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(65536),b''):
            length += len(chunk)
            require(length <= MAX_BYTES, 'packed artifact grew beyond its hard limit')
            after.update(chunk)
    require(length == len(raw) and after.hexdigest() == digest, 'packed artifact changed while being audited')
    return dict(root_begin=begin, root_count=count, nodes=ordered, links=sorted(links),
                sha256=digest, bytes=len(raw))


def collect_mode(record):
    window = record['native_window']['block_window']
    diagnostics = window['diagnostics']
    ledger = diagnostics['ledger']
    require(isinstance(ledger,list) and len(ledger) <= MAX_LEDGER, 'diagnostic ledger exceeds its hard metadata limit')
    directory = record.get('report',{}).get('config',{}).get('diagnostics',{}).get('artifact_directory')
    if not directory or not Path(directory).is_dir():
        raise MissingEvidence('diagnostic artifact directory is missing')
    directory = Path(directory).resolve()
    accepted, discarded, artifacts = [], [], []
    missing = []
    for row in ledger:
        begin,count,status = row['begin'],row['count'],row['status']
        require(integer(begin) and integer(count,1) and begin+count <= 8461756 and
                isinstance(status,list) and len(status) == 8 and all(integer(n) for n in status),
                'diagnostic ledger range/status is malformed')
        disposition = row['disposition']
        require(disposition in ('accepted','discarded','failed','replayed') and type(row['retained']) is bool,
                'diagnostic ledger disposition is malformed')
        if disposition == 'failed':
            require(status[2] != 0, 'failed diagnostic row has successful status')
            continue
        require(status[2] == 0, 'successful diagnostic row has an error status')
        if not row.get('artifact_file'):
            missing.append('successful '+disposition+' artifact is missing')
            continue
        path = Path(row['artifact_file'])
        require(path.is_absolute(), 'packed artifact path must be absolute')
        path = path.resolve()
        require(path.is_relative_to(directory) and path != directory,
                'packed artifact path escapes the isolated diagnostic directory')
        if not path.is_file():
            missing.append('packed artifact file is missing: '+str(path))
            continue
        decoded = decode_packed(path,(begin,count),row.get('artifact_sha256',row.get('sha256')))
        require(len(decoded['nodes']) == status[0] and len(decoded['links']) == status[1] and
                decoded['bytes'] == status[6], 'packed artifact differs from actual status counters')
        receipt = dict(begin=begin,count=count,path=str(path),sha256=decoded['sha256'],bytes=decoded['bytes'],
                       nodes=len(decoded['nodes']),links=len(decoded['links']))
        artifacts.append(receipt)
        if disposition in ('accepted','replayed'):
            accepted.append(receipt)
        elif disposition == 'discarded':
            discarded.append(receipt)
    require(len(accepted) <= MAX_ACCEPTED, 'accepted artifacts exceed the bounded block limit')
    final_ranges = diagnostics.get('final_ranges')
    actual_ranges = [[row['begin'],row['count']] for row in accepted]
    if final_ranges != actual_ranges:
        missing.append('final partition differs from accepted/replayed artifacts')
    begin,next_root,processed = window['source_root_begin'],window['next_source_root'],window['processed_source_roots']
    require(integer(begin) and integer(next_root) and integer(processed) and next_root-begin == processed,
            'diagnostic processed root coverage is inconsistent')
    cursor = begin
    for item in accepted:
        if item['begin'] != cursor:
            missing.append('accepted artifacts do not form contiguous processed coverage')
            break
        cursor += item['count']
    if cursor != next_root or processed == 0 or not accepted:
        missing.append('accepted artifacts do not cover positive processed work')
    identity = window['source']['identity']
    require(isinstance(identity,list) and bool(identity) and all(integer(n) for n in identity),
            'borrowed source identity is malformed')
    return dict(identity=identity,coverage=[begin,next_root],partition=actual_ranges,accepted=accepted,
                discarded=discarded,artifacts=artifacts,missing=missing,
                discarded_artifacts=len(discarded),accepted_artifacts=len(accepted))


def audit_matrix(records):
    """Compare all supplied mode pairs from actual files, never supplied output digests."""
    result = dict(status='same_work_verified',bindings=None,windows={})
    source_identity = None
    groups = {}
    for record in records:
        groups.setdefault(record.get('window'),[]).append(record)
    failed,unavailable = False,False
    for name,attempts in groups.items():
        row = dict(same_work=False,reasons=[])
        result['windows'][name] = row
        try:
            modes = {}
            for mode in ('baseline','retain_valid'):
                selected = [item for item in attempts if item.get('mode') == mode]
                if len(selected) != 1:
                    row['reasons'].append('exactly one '+mode+' attempt is required')
                    continue
                record = selected[0]
                if result['bindings'] is None:
                    result['bindings'] = record.get('bindings')
                if not valid_bindings(record.get('bindings')) or record['bindings'] != result['bindings']:
                    row['reasons'].append('frozen source/asset/executable/shader bindings differ')
                modes[mode] = collect_mode(record)
                if source_identity is None:
                    source_identity = modes[mode]['identity']
                if modes[mode]['identity'] != source_identity:
                    row['reasons'].append('borrowed production source identity differs across matrix')
                row[mode] = modes[mode]
                row['reasons'].extend(modes[mode]['missing'])
            if len(modes) == 2:
                baseline,candidate = modes['baseline'],modes['retain_valid']
                if baseline['identity'] != candidate['identity']:
                    row['reasons'].append('borrowed production source identities differ')
                if baseline['coverage'] != candidate['coverage'] or baseline['partition'] != candidate['partition']:
                    row['reasons'].append('processed coverage or final partition differs')
                if not row['reasons']:
                    for old,new in zip(baseline['accepted'],candidate['accepted']):
                        left = decode_packed(old['path'],(old['begin'],old['count']),old['sha256'])
                        right = decode_packed(new['path'],(new['begin'],new['count']),new['sha256'])
                        require(left['nodes'] == right['nodes'] and left['links'] == right['links'],
                                'same partition has different canonical nodes/materials/terminals/weighted links')
                    row['same_work'] = True
            unavailable |= not row['same_work']
        except MissingEvidence as error:
            row['reasons'].append(str(error));unavailable=True
        except (OSError,KeyError,TypeError,ValueError) as error:
            row['reasons'].append(str(error));failed=True
    if failed:
        result['status'] = 'failed_output_audit'
    elif unavailable or not groups:
        result['status'] = 'comparison_unavailable'
    return result
