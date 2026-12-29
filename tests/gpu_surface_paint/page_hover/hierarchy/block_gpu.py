"""Hardware block compressor; bounded raw graph inputs, never a CPU merge tree."""
import ctypes as C
import struct
import time
from pathlib import Path


class BlockGpu:
    def __init__(self, gl):
        self.gl = gl
        self.program = gl.program([(0x91B9, Path(__file__).with_name('block_build.cs').read_text())])

    def source_fixture(self, fixture, begin, count, budget=33554432, node_limit=32768, expected_error=None):
        from hierarchy.gpu import GpuCanonical
        from hierarchy.canonical import canonicalize
        from hierarchy.regions import RegionIndex
        from hierarchy.blocks import compress_forest
        import reference as ref
        gl = self.gl
        def token(record):
            return record[0] if record[1]&7 == 1 else 0x80000000 | record[2]
        groups = [[token(p[c*4:c*4+4]) for c in range(4)] for p in fixture['pages']]
        canonical, _ = GpuCanonical(gl).run(groups)
        root_tokens = [token(r) for r in fixture['roots']]
        labels = bytes(v if v <= 64 else 255 for v in root_tokens)
        mixed = b''.join(struct.pack('<2I', i, v) for i, v in enumerate(root_tokens) if v > 64)
        group_bytes = b''.join(struct.pack('<4I', *g) for g in groups)
        token_bytes = b''.join(struct.pack('<I', t) for t in canonical)
        model = RegionIndex(canonicalize(fixture))
        topology = []
        for root in range(begin, begin+count):
            row = [0xffffffff]*3+[0]+[0]*4
            for edge in range(3):
                peer, flags = fixture['topology'][root*3+edge]
                if peer != 0xffffffff:
                    row[edge] = (peer<<3)|flags
                    supplied={tuple(sorted((a,b))):w for a,b,w in fixture.get('edge_weights',[])}
                    w = supplied.get(tuple(sorted((root,peer))),min(1.,max(0.,ref.dot(model.normals[root],model.normals[peer]))))
                    row[edge+4] = struct.unpack('<I', struct.pack('<f', w))[0]
            topology.append(row)
        ncap, ecap = node_limit, node_limit*3
        sizes = [ncap*32, ecap*16, ncap*16, ncap*4, ncap*16, 32, ncap*16, count*32]
        raw = [labels, mixed, group_bytes, group_bytes, token_bytes]
        pack_bytes=ncap*32+24
        peak = sum(sizes)+pack_bytes+sum(max(16, len(v)) for v in raw)+sum(gl.buffer_sizes.values())
        if peak > budget:
            raise ValueError('source fixture GPU budget')
        textures, buffers = [], []
        active = C.WINFUNCTYPE(None, C.c_uint)(gl.gl.wglGetProcAddress(b'glActiveTexture'))
        tex_buffer = C.WINFUNCTYPE(None, C.c_uint, C.c_uint, C.c_uint)(gl.gl.wglGetProcAddress(b'glTexBuffer'))
        try:
            payloads = [bytes(s) for s in sizes]
            payloads[7] = b''.join(struct.pack('<8I', *r) for r in topology)
            for binding, data in enumerate(payloads):
                buffers.append(gl.buffer(binding, data))
            pack_handle=gl.buffer(2,bytes(pack_bytes));buffers.append(pack_handle)
            for unit, (data, fmt) in enumerate(zip(raw, (0x8232, 0x823C, 0x8236, 0x8236, 0x8236))):
                buffers.append(gl.buffer(0, data))
                tex = C.c_uint(); gl.GenTextures(1, C.byref(tex)); textures.append(tex.value)
                active(0x84C0+unit); gl.BindTexture(0x8C2A, tex.value); tex_buffer(0x8C2A, fmt, buffers[-1])
            for binding, handle in enumerate(buffers[:8]):
                gl.BindBufferBase(0x90D2, binding, handle)
            program = gl.program([(0x91B9, Path(__file__).with_name('block_source.cs').read_text())])
            gl.UseProgram(program)
            for unit, name in enumerate(('labels','mixed_roots','group_head','group_tail','canonical')):
                gl.Uniform1i(gl.GetUniformLocation(program, name.encode()), unit)
            for name, value in [('mixed_count', len(mixed)//8), ('group_count', len(groups)),
                                ('split_words', len(group_bytes)//4), ('root_begin', begin), ('root_count', count),
                                ('node_capacity', ncap), ('edge_capacity', ecap), ('phase', 0)]:
                gl.Uniform1ui(gl.GetUniformLocation(program, name.encode()), value)
            started = time.perf_counter()
            gl.DispatchCompute((count+63)//64,1,1); gl.MemoryBarrier(0x2000)
            gl.Uniform1ui(gl.GetUniformLocation(program,b'phase'),1)
            gl.DispatchCompute(1,1,1);gl.MemoryBarrier(0x2000)
            gl.Uniform1ui(gl.GetUniformLocation(program,b'phase'),2)
            gl.DispatchCompute((count+63)//64,1,1);gl.MemoryBarrier(0x2000)
            gl.Uniform1ui(gl.GetUniformLocation(program,b'phase'),3)
            gl.DispatchCompute((ncap+63)//64,1,1);gl.MemoryBarrier(0x2200);gl.Finish()
            native_ms = (time.perf_counter()-started)*1000
            n,e,error,_ = struct.unpack('<4I',gl.read(buffers[5],16))
            if expected_error is not None:
                assert error==expected_error, ('source rejection differs',error,expected_error)
                text=Path(__file__).with_name('block_build.cs').read_text().replace('#version 430','#version 430\n#define SOURCE_GRAPH')
                builder=gl.program([(0x91B9,text)]);gl.UseProgram(builder)
                gl.DispatchCompute(1,1,1);gl.MemoryBarrier(0x2200);gl.Finish()
                status=struct.unpack('<8I',gl.read(buffers[5],32))
                assert status[2]==(0x10000|expected_error), 'source rejection was dropped by compressor'
                packer=gl.program([(0x91B9,Path(__file__).with_name('block_pack.cs').read_text())])
                gl.UseProgram(packer);gl.BindBufferBase(0x90D2,2,pack_handle)
                gl.DispatchCompute((ncap+63)//64,1,1);gl.MemoryBarrier(0x2200);gl.Finish()
                assert gl.read(pack_handle,24)==bytes(24), 'failed source published a packed summary'
                return dict(source_capacity=ncap,explicit_error=status[2],partial_output_suppressed=True)
            if error:
                raise AssertionError(('source graph',error,n,e))
            keys = [(r, lo | hi<<32, d) for r,lo,hi,d in struct.iter_unpack('<4I',gl.read(buffers[6],n*16))]
            expected_keys = {c['key'] for c in model.cells if begin <= c['key'][0] < begin+count}
            assert set(keys)==expected_keys and len(keys)==len(expected_keys), 'canonical partition mismatch'
            assert [k[0] for k in keys]==sorted(k[0] for k in keys), 'source layout depends on atomic scheduling'
            ids = {key:i for i,key in enumerate(keys)}
            expected_edges = []
            for a,b,w in model.edges:
                ca,cb=model.cells[a],model.cells[b]
                if ca['key'] in ids and cb['key'] in ids and ca['state']==cb['state']:
                    x,y=sorted((ids[ca['key']],ids[cb['key']]))
                    expected_edges.append((x,y,struct.unpack('<f',struct.pack('<f',w))[0]))
            actual_edges=[(a,b,w) for a,b,w,_ in struct.iter_unpack('<2IfI',gl.read(buffers[1],e*16))]
            assert sorted(actual_edges)==sorted(expected_edges), ('logical contacts differ',actual_edges,expected_edges)
            work=list(struct.iter_unpack('<8I',gl.read(buffers[0],n*32)))
            assert all(row[7]==model.cells[model.by_key[keys[i]]]['state'] for i,row in enumerate(work)), 'source material differs'
            terminals={i for i,row in enumerate(work) if row[4]}
            expected_terminals=set()
            for owners,_,_ in model.segments:
                if len(owners)==2:
                    a,b=(model.cells[k]['key'] for k in owners)
                    if (a in ids)!=(b in ids):expected_terminals.add(ids[a] if a in ids else ids[b])
            assert terminals==expected_terminals, 'external terminals differ'
            text=Path(__file__).with_name('block_build.cs').read_text().replace('#version 430','#version 430\n#define SOURCE_GRAPH')
            builder=gl.program([(0x91B9,text)]);gl.UseProgram(builder)
            gl.DispatchCompute(1,1,1);gl.MemoryBarrier(0x2200);gl.Finish()
            kept_count,link_count,error,_,source_nodes,_,_,_=struct.unpack('<8I',gl.read(buffers[5],32))
            assert error==0 and source_nodes==n, ('source compression',error,source_nodes,n)
            work=list(struct.iter_unpack('<8I',gl.read(buffers[0],n*32)))
            kept=[i for i,row in enumerate(work) if row[6]!=0xffffffff]
            links=[(a,b,w) for a,b,w,_ in struct.iter_unpack('<2IfI',gl.read(buffers[4],link_count*16))]
            expected=compress_forest(n,expected_edges,terminals)
            assert kept==expected[0] and sorted(links)==sorted(expected[1]), 'source compressed connectivity differs'
            packer=gl.program([(0x91B9,Path(__file__).with_name('block_pack.cs').read_text())])
            gl.UseProgram(packer);gl.BindBufferBase(0x90D2,2,pack_handle)
            gl.Uniform1ui(gl.GetUniformLocation(packer,b'root_begin'),begin)
            gl.Uniform1ui(gl.GetUniformLocation(packer,b'root_count'),count)
            gl.DispatchCompute((ncap+63)//64,1,1);gl.MemoryBarrier(0x2200);gl.Finish()
            payload_bytes=24+kept_count*20+link_count*12
            packed=list(struct.unpack('<'+'I'*(payload_bytes//4),gl.read(pack_handle,payload_bytes)))
            assert packed[:6]==[1,begin,count,kept_count,link_count,payload_bytes//4], 'packed header differs'
            for slot,i in enumerate(expected[0]):
                root,path,depth=keys[i];state=model.cells[model.by_key[keys[i]]]['state']
                assert packed[6+slot*5:11+slot*5]==[root,path&0xffffffff,path>>32,depth,(state<<1)|int(i in expected_terminals)], 'packed source key/material differs'
            dense={i:p for p,i in enumerate(expected[0])}
            expected_links=sorted((dense[a],dense[b],struct.unpack('<I',struct.pack('<f',w))[0]) for a,b,w in expected[1])
            actual_links=sorted(tuple(packed[i:i+3]) for i in range(6+kept_count*5,len(packed),3))
            assert actual_links==expected_links, 'packed connectivity differs'
            return dict(source_roots=count,canonical_leaves=n,edges=e,terminals=len(terminals),
                        kept=kept_count,compressed_links=link_count,packed_bytes=payload_bytes,native_source_ms=native_ms,owned_peak_bytes=peak)
        finally:
            if textures:gl.DeleteTextures(len(textures),(C.c_uint*len(textures))(*textures))
            gl.delete_buffers(buffers)

    def run(self, count, edges, terminals, budget=33554432):
        if not 1 <= count <= 32768 or len(edges) > 98304:
            raise ValueError('bounded block input')
        ncap, ecap = count, max(1, len(edges))
        sizes = [ncap*32, ecap*16, ncap*16, ncap*4, ncap*16, 16]
        peak = sum(sizes) + sum(self.gl.buffer_sizes.values())
        if peak > budget:
            raise ValueError('block GPU budget')
        nodes = b''.join(struct.pack('<8I', 0, 0, 0, 0, int(i in terminals), 0, 0, 0) for i in range(count))
        payloads = [nodes, b''.join(struct.pack('<2IfI', a, b, w, 0) for a, b, w in edges) or bytes(16),
                    bytes(sizes[2]), bytes(sizes[3]), bytes(sizes[4]), bytes(16)]
        gl, handles = self.gl, []
        begin = time.perf_counter()
        try:
            for binding, payload in enumerate(payloads):
                handles.append(gl.buffer(binding, payload))
            upload_ms = (time.perf_counter()-begin)*1000
            gl.UseProgram(self.program)
            for name, value in [('node_count', count), ('edge_count', len(edges))]:
                gl.Uniform1ui(gl.GetUniformLocation(self.program, name.encode()), value)
            start = time.perf_counter()
            gl.DispatchCompute(1, 1, 1); gl.MemoryBarrier(0x2200); gl.Finish()
            compute_ms = (time.perf_counter()-start)*1000
            kept_count, link_count, error, forest_count = struct.unpack('<4I', gl.read(handles[5], 16))
            if error:
                raise ValueError('GPU block invalid graph: ' + str(dict(error=error, count=count,
                    forest=forest_count, nodes=list(struct.iter_unpack('<8I', gl.read(handles[0], min(sizes[0], 256)))),
                    edges=list(struct.iter_unpack('<4I', gl.read(handles[1], min(sizes[1], 128)))))))
            node_words = list(struct.iter_unpack('<8I', gl.read(handles[0], sizes[0])))
            kept = [i for i, node in enumerate(node_words) if node[6] != 0xffffffff]
            links = [(a, b, w) for a, b, w, _ in struct.iter_unpack('<2IfI', gl.read(handles[4], link_count*16))]
            assert len(kept) == kept_count
            return kept, links, dict(owned_peak_bytes=peak, upload_ms=upload_ms,
                native_wall_ms=compute_ms, forest_edges=forest_count,
                serialized_summary_bytes=24+kept_count*16+link_count*16,
                graph_input='bounded_raw_graph_fixture', gui_tested=False)
        finally:
            gl.delete_buffers(handles)
