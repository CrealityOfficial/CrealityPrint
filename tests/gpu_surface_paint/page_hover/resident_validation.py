"""Hardware correctness tests for production lookup + resident hover traversal."""
from pathlib import Path
import argparse
import ctypes as C
import hashlib
import json
import struct
import sys
import time
from gl_context import Context
from production_shader import lookup_source, SOURCE
import reference as ref
from run import pack, decoded_edges

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent/'verification'))
from gate_support import gpu_exclusive, active_gui_processes, write_json


def api(gl,name,restype,args):
    return C.WINFUNCTYPE(restype,*args)(gl.gl.wglGetProcAddress(('gl'+name).encode()))


class Resident:
    def __init__(self,gl):
        self.gl=gl
        self.program=gl.program([(0x91B9,'#version 430\n'+lookup_source()+(HERE/'resident_hover.cs').read_text())])
        self.active=api(gl,'ActiveTexture',None,[C.c_uint])
        self.texbuffer=api(gl,'TexBuffer',None,[C.c_uint,C.c_uint,C.c_uint])
        self.textures=[]
        self.fragment_program=None
        self.fragment_objects=None

    def u(self,name,value,unsigned=False):
        gl=self.gl;loc=gl.GetUniformLocation(self.program,name.encode())
        (gl.Uniform1ui if unsigned else gl.Uniform1i)(loc,value)

    def tbo(self,name,unit,words):
        gl=self.gl;buffer=gl.buffer(0,pack([words]));texture=C.c_uint()
        gl.GenTextures(1,C.byref(texture));self.textures.append(texture.value)
        self.active(0x84C0+unit);gl.BindTexture(0x8C2A,texture.value);self.texbuffer(0x8C2A,0x8236,buffer)
        self.u(name,unit)
        return buffer

    def run(self,fixture,seed=0,bary=(.1875,.1875),capacity=8192,clip=None,seed_only=False,raw_edges=False,stream=False):
        gl=self.gl;gl.release_buffers()
        if self.textures:gl.DeleteTextures(len(self.textures),(C.c_uint*len(self.textures))(*self.textures));self.textures=[]
        gl.UseProgram(self.program)
        roots=fixture['roots'];pages=fixture['pages'];topcap=64;hashcap=32768;edgecap=32768
        streamed_roots = [[*r[:2],1+4096*r[2],r[3]] if r[1]&7==3 else r for r in roots] if stream else roots
        self.tbo('persistent_hierarchy_root_buffer',0,[v for r in streamed_roots for v in r])
        self.tbo('persistent_hierarchy_child_buffer',1,[v for p in pages for v in p[:16]] or [0]*16)
        self.tbo('persistent_hierarchy_slot_buffer',2,[v for p in pages for v in p[16:]] or [0]*4)
        self.u('persistent_hierarchy_preview_enabled',1);self.u('persistent_hierarchy_root_count',len(roots))
        self.u('persistent_hierarchy_page_capacity',len(pages));self.u('persistent_hierarchy_cow_override_enabled',0)
        self.u('persistent_hierarchy_cow_parent_override_enabled',0);self.u('gpu_paint_compact_mixed_draw',0)
        topology=[[0]*4 for _ in range(topcap)]
        for f in range(len(roots)):
            h=f;h^=h>>16;h=(h*0x7feb352d)&0xffffffff;h^=h>>15;h=(h*0x846ca68b)&0xffffffff;h^=h>>16
            h=(h%(topcap//8))*8
            while topology[h][0]:h+=1
            topology[h]=[f+1]+[0 if fixture['topology'][f*3+e][0]==0xffffffff else fixture['topology'][f*3+e][0]+1 for e in range(3)]
        selected=gl.buffer(0,bytes(capacity*16));gl.buffer(1,bytes(hashcap*4));edges=gl.buffer(2,bytes(edgecap*32))
        status=gl.buffer(3,struct.pack('<8I',0,0,0,0,0xffffffff,0,0,0));gl.buffer(4,pack(topology))
        gl.buffer(5,pack(fixture['vertices'],'f'));gl.buffer(6,pack(fixture['indices']));gl.buffer(7,bytes(capacity*4))
        for name,value in [('capacity',capacity),('edge_capacity',edgecap),('hash_capacity',hashcap),('topology_capacity',topcap),('seed_facet',seed),('dispatch_nodes',0 if seed_only else 128)]:self.u(name,value,True)
        gl.Uniform2f(gl.GetUniformLocation(self.program,b'seed_bary'),*bary)
        self.u('clip_active',clip is not None);gl.Uniform4f(gl.GetUniformLocation(self.program,b'clip_plane'),*(clip or [0]*4))
        demands=evictions=uploads=0
        if stream:
            # Exercise the exact production block-directory translation, with
            # only two physical slots reused for virtual pages 4096 apart.
            # This is a deterministic cache driver, not production-cache proof;
            # the owned GUI case separately borrows that actual cache.
            assert all(p[c*4+1]&7==1 for p in pages for c in range(4))
            blocks=len(pages);offset=len(roots)+blocks
            words=[0xffffffff]*(offset)+[0]*(2*81920)
            page_buffer=self.tbo('persistent_hierarchy_cow_parent_override_buffer',4,words)
            gl.BindBufferBase(0x90D2,0,selected)
            for name,value in [('persistent_hierarchy_page_capacity',1+blocks*4096),
                ('persistent_hierarchy_cow_base_page_capacity',1+blocks*4096),
                ('persistent_hierarchy_cow_parent_override_enabled',1),
                ('persistent_hierarchy_cow_parent_base_page_capacity',1),
                ('persistent_hierarchy_cow_parent_page_count',blocks*4096),
                ('persistent_hierarchy_cow_parent_page_capacity',blocks*4096),
                ('persistent_hierarchy_cow_parent_archive_block_count',blocks),
                ('persistent_hierarchy_cow_parent_root_count',0),
                ('persistent_hierarchy_cow_parent_root_capacity',0)]:self.u(name,value)
            self.u('dispatch_nodes',1,True)
            resident={};last_head=None;rotation=0
            upload=api(gl,'BufferSubData',None,[C.c_uint,C.c_ssize_t,C.c_ssize_t,C.c_void_p])
        start=time.perf_counter();rounds=0
        while True:
            rounds+=1
            if rounds>512 or time.perf_counter()-start>30:raise RuntimeError('finite resident test budget')
            gl.DispatchCompute(1,1,1);gl.MemoryBarrier(0x2200)
            s=struct.unpack('<8I',gl.read(status,32))
            if s[3] or (s[7] and (seed_only or s[0]==s[1])):break
            if stream and last_head!=s[1]:
                # A competing draw can evict every unpinned block after a
                # complete leaf. Keep the in-progress leaf's dependencies only.
                evictions+=len(resident);resident.clear();last_head=s[1]
                words[len(roots):offset]=[0xffffffff]*blocks
                rotation=1-rotation
                payload=pack([words]);gl.BindBuffer(0x90D2,page_buffer)
                upload(0x90D2,0,len(payload),C.create_string_buffer(payload))
            if s[4]!=0xffffffff:
                if not stream:break
                assert s[4]<len(roots),('unexpected topology demand',s)
                assert s[0]!=s[1] or not s[7], 'missing Page must not publish Ready'
                demands+=1
                block=roots[s[4]][2]
                if block not in resident:
                    assert len(resident)<2,'per-leaf dependency exceeds two test slots'
                    slot=next(i for i in (rotation,1-rotation) if i not in resident.values())
                    resident[block]=slot;words[len(roots)+block]=slot
                    begin=offset+slot*81920;words[begin:begin+20]=pages[block];uploads+=20*4
                payload=pack([words]);gl.BindBuffer(0x90D2,page_buffer)
                upload(0x90D2,0,len(payload),C.create_string_buffer(payload))
        gl.check()
        keys=list(struct.iter_unpack('<4I',gl.read(selected,min(s[0],capacity)*16)))
        raw=list(struct.iter_unpack('<8I',gl.read(edges,min(s[2],edgecap)*32)))
        # Original independent oracle uses a 2^16 lattice. All numerical cases
        # below have <=16 levels; require exact conversion, never round it.
        converted=[]
        for e in raw:
            if raw_edges:
                converted.append(e)
                continue
            assert all(v%32768==0 for v in e[2:5]),'edge not representable on oracle lattice'
            converted.append((e[0],e[1],e[2]//32768,e[3]//32768,e[4]//32768,*e[5:]))
        return s,keys,converted,dict(dispatches=rounds,query_wall_ms=(time.perf_counter()-start)*1000,
                                    page_demands=demands,page_evictions=evictions,page_payload_upload_bytes=uploads)

    def close(self):
        if self.textures:self.gl.DeleteTextures(len(self.textures),(C.c_uint*len(self.textures))(*self.textures))
        if self.fragment_objects:
            fbo,tex,vao=self.fragment_objects
            self.gl.DeleteFramebuffers(1,C.byref(fbo));self.gl.DeleteTextures(1,C.byref(tex));self.gl.DeleteVertexArrays(1,C.byref(vao))

    def fragment_lookup(self,fixture,seed,bary,compact=False):
        """Execute actual production lookup in a fragment stage as the renderer does.

        The same binary32 barycentric input is compared to compute. This does not
        claim MSAA centroid interpolation equals a CPU raycast at a pixel centre.
        """
        gl=self.gl
        if self.fragment_program is None:
            self.fragment_program=gl.program([
                (0x8B31,'#version 430\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.-1.,0.,1.);}'),
                (0x8B30,'#version 430\n'+lookup_source()+'''\nuniform int facet;uniform vec2 point;
layout(location=0) out uvec4 result;
void main(){uint state,depth;vec3 b;query_path=uvec2(0u);
bool ok=query_lookup_leaf(facet,vec3(1.-point.x-point.y,point),state,depth,b);
result=uvec4(ok?state:0xffffffffu,depth,query_path);}
''')])
            fbo,tex,vao=C.c_uint(),C.c_uint(),C.c_uint()
            gl.GenFramebuffers(1,C.byref(fbo));gl.GenTextures(1,C.byref(tex));gl.GenVertexArrays(1,C.byref(vao))
            self.fragment_objects=(fbo,tex,vao)
            gl.BindTexture(0x0DE1,tex.value);gl.TexImage2D(0x0DE1,0,0x8D70,1,1,0,0x8D99,0x1405,None)
            gl.BindFramebuffer(0x8D40,fbo.value);gl.FramebufferTexture2D(0x8D40,0x8CE0,0x0DE1,tex.value,0)
            assert gl.CheckFramebufferStatus(0x8D40)==0x8CD5
        saved=self.program
        try:
            self.program=self.fragment_program;gl.UseProgram(self.program)
            for name,value in [('persistent_hierarchy_root_buffer',0),('persistent_hierarchy_child_buffer',1),
                               ('persistent_hierarchy_slot_buffer',2),('persistent_hierarchy_preview_enabled',1),
                               ('persistent_hierarchy_root_count',len(fixture['roots'])),
                               ('persistent_hierarchy_page_capacity',len(fixture['pages'])),('facet',seed),
                               ('gpu_paint_compact_mixed_draw',int(compact))]:self.u(name,value)
            gl.Uniform2f(gl.GetUniformLocation(self.program,b'point'),*bary)
            if compact:
                def token(node):return node[0] if node[1]&7==1 else 0x80000000|node[2]
                groups=[token(p[c*4:c*4+4]) for p in fixture['pages'] for c in range(4)]
                split=len(groups)//2
                self.tbo('gpu_paint_compact_group_buffer',3,groups[:split] or [0])
                self.tbo('gpu_paint_compact_group_tail_buffer',4,groups[split:] or [0])
                self.u('gpu_paint_compact_group_count',len(fixture['pages']))
                self.u('gpu_paint_compact_group_split_words',split)
                self.u('gpu_paint_compact_root_token',token(fixture['roots'][seed]),True)
            fbo,_,vao=self.fragment_objects
            gl.BindFramebuffer(0x8D40,fbo.value);gl.Viewport(0,0,1,1);gl.Disable(0x0B71);gl.BindVertexArray(vao.value)
            gl.DrawArrays(4,0,3);result=(C.c_uint*4)();gl.ReadPixels(0,0,1,1,0x8D99,0x1405,result);gl.check()
            return tuple(result)
        finally:self.program=saved;gl.BindFramebuffer(0x8D40,0)


def main(query_class=Resident):
    parser=argparse.ArgumentParser();parser.add_argument('--output',required=True,type=Path)
    parser.add_argument('--brush',type=Path);parser.add_argument('--height',type=Path);args=parser.parse_args()
    assert not args.output.exists();args.output.mkdir(parents=True)
    report={'status':'failed','acceptance_complete':False,'cases':[],
            'production_shader_sha256':hashlib.sha256(SOURCE.read_bytes()).hexdigest()}
    inputs=[SOURCE]+[p for p in HERE.glob('*') if p.suffix in ('.py','.cs','.vs','.hpp','.ipp')]
    inputs += [p for p in (args.brush,args.height) if p]
    report['input_hashes']={str(p.resolve()):hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}
    try:
        with gpu_exclusive():
            assert not active_gui_processes(),'existing user GUI'
            with Context() as gl:
                report['renderer']=gl.renderer;q=query_class(gl)
                try:
                    def check(name,fixture,seed=0,bary=(.1875,.1875),clip=None,stream=False):
                        assert all(float(v).is_integer() for row in fixture['vertices'] for v in row)
                        fixture['vertices']=[[int(v) for v in row] for row in fixture['vertices']]
                        s,keys,edges,metrics=q.run(fixture,seed,bary,clip=clip,stream=stream)
                        assert s[3]==0 and s[4]==0xffffffff and s[7] and s[0]==s[1],(name,s)
                        expected,boundary,_=ref.component(fixture,seed,bary,clip=clip)
                        actual={(k[0],k[1]+(k[2]<<32),k[3]) for k in keys}
                        assert actual==expected and len(keys)==len(expected),name+': selected logical leaves differ'
                        assert ref.normalize(decoded_edges(fixture,edges))==boundary,name+': boundary differs'
                        if stream:assert metrics['page_demands']>2 and metrics['page_evictions']>2,metrics
                        row=dict(name=name,selected=s[0],edges=s[2],**metrics);report['cases'].append(row);print(row,flush=True)
                    check('uniform_cross_root',ref.fixture([2,2,2]))
                    check('disconnected',ref.fixture([2,2,2]),2)
                    check('coarse_fine_rotated',ref.fixture([[0,2,[2,0,2,2],2],[2,0,2,2],2]),0,(.625,.125))
                    check('paged_demand_eviction_resume',ref.fixture([[2,2,2,2],[2,2,2,2],0]),stream=True)
                    check('clipped',ref.fixture([2,2,2]),clip=(1,1,0,-2))
                    if args.brush:check('production_brush',json.loads(args.brush.read_text()),0,(.45,.45))
                    if args.height:
                        f=json.loads(args.height.read_text())
                        check('production_height_drag',f,0,(.413,.127));check('production_height_band',f,0,(.213,.511));check('production_background',f,0,(.137,.273))
                    s,*_=q.run(ref.fixture([2,2,2]),capacity=1)
                    assert s[3]&4,'queue exhaustion must reject'
                    report['cases'].append({'name':'queue_exhaustion','errors':s[3]})
                    tie=ref.fixture([[1,2,3,4],0,0])
                    for bary,state in (((.5,0),1),((0,.5),1),((.5,.5),2),((0,1),3)):
                        s,keys,*_=q.run(tie,bary=bary,seed_only=True)
                        assert s[3]==0 and s[5]==state,('production boundary tie',bary,s)
                        fragment=q.fragment_lookup(tie,0,bary)
                        assert fragment==(state,s[6],keys[0][1],keys[0][2]),('fragment/compute mismatch',bary,fragment,s)
                        compact=q.fragment_lookup(tie,0,bary,compact=True)
                        assert compact[:2]==fragment[:2],('compact/Page mismatch',bary,compact,fragment)
                    report['cases'].append({'name':'production_half_boundary_ties','samples':4})
                    report['cases'].append({'name':'real_fragment_compute_compact_ties','samples':4})
                    deep=ref.fixture([0,0,0]);deep['roots'][0]=[255,3,0,1];deep['pages']=[]
                    for depth in range(31):
                        child=[7,1,0xffffffff,0] if depth==30 else [255,3,depth+1,1]
                        deep['pages'].append(child+[0,1,0xffffffff,0]*3+[0xffffffff,1,3,0])
                    s,keys,*_=q.run(deep,bary=(0,0),seed_only=True)
                    assert s[3]==0 and s[5:7]==(7,31) and keys==[(0,0,0,31)],('depth31',s,keys)
                    report['cases'].append({'name':'production_depth31','depth':31})
                    s,keys,edges,_=q.run(deep,bary=(0,0),raw_edges=True)
                    assert s[3]==0 and s[0]==1 and s[2]==3 and keys==[(0,0,0,31)]
                    assert {tuple(e[:5]) for e in edges}=={(0,0,0,0,1),(0,1,0,0,1),(0,2,1,0,1)},edges
                    report['cases'].append({'name':'depth31_exact_unit_boundaries','edges':3})
                    deep['pages'][30][17]=2
                    s,*_=q.run(deep,bary=(0,0),seed_only=True)
                    assert s[3]!=0 and not s[7],('stale generation',s)
                    report['cases'].append({'name':'generation_reject','errors':s[3]})
                    deep['pages'][30][17]=1
                    for p in deep['pages']:
                        p[:8]=p[4:8]+p[:4]
                    s,keys,*_=q.run(deep,bary=(1,0),seed_only=True)
                    assert s[3]==0 and s[5:7]==(7,31) and keys==[(0,0x55555555,0x15555555,31)],('high path bits',s,keys)
                    assert q.fragment_lookup(deep,0,(1,0))==(7,31,0x55555555,0x15555555)
                    assert q.fragment_lookup(deep,0,(1,0),compact=True)[:2]==(7,31)
                    report['cases'].append({'name':'depth31_high_path_bits','path':[0x55555555,0x15555555]})
                    if hasattr(q,'extra_checks'):q.extra_checks(report)
                    report['status']='passed_component_only'
                finally:q.close()
    except Exception as error:
        report['error']=repr(error);raise
    finally:
        report['inputs_unchanged']=all(hashlib.sha256(p.read_bytes()).hexdigest()==report['input_hashes'][str(p.resolve())] for p in inputs)
        if not report['inputs_unchanged']:report['status']='failed'
        write_json(args.output/'report.json',report)
    return 0 if report['status']=='passed_component_only' else 1


if __name__=='__main__':raise SystemExit(main())
