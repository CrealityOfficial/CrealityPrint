"""Windows hardware experiment. CPU selector/leaf graph is absent from Query.

Run explicitly; this experimental diagnostic is not an approved full-gate suite.
The independent CPU oracle is only called after candidate execution completes.
"""
import argparse
import ctypes as C
import hashlib
import json
import math
from pathlib import Path
import struct
import sys
import time

from gl_context import Context
import reference as ref

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent/'verification'))


def require(condition,message):
    if not condition:
        raise AssertionError(message)


def pack(rows,kind='I'):
    data = [x for row in rows for x in row]
    return struct.pack('<'+kind*len(data),*data)


class Query:
    """Owns a bounded immutable all-resident test snapshot, not a production cache.

    No leaf adjacency or selector input. During expansion, CPU reads exactly the
    four status words per dispatch. Labels and edges stay on GPU until test QA.
    Snapshot versions are host scheduling tokens, not a replacement Page receipt.
    """
    HARD_BYTES = 128*1024*1024

    def __init__(self,gl):
        self.gl = gl
        self.program = gl.program([(0x91B9,(HERE/'hover.cs').read_text())])
        self.published = None
        self.ready = False

    def uniform(self,name,value):
        gl = self.gl
        loc = gl.GetUniformLocation(self.program,name.encode())
        require(loc >= 0,'Missing uniform '+name)
        if name == 'seed_bary':
            gl.Uniform2f(loc,*value)
        elif name == 'clip_plane':
            gl.Uniform4f(loc,*value)
        elif name == 'clip_active':
            gl.Uniform1i(loc,value)
        elif name == 'angle_cos':
            gl.Uniform1f(loc,value)
        else:
            gl.Uniform1ui(loc,value)

    def run(self, *args, **kwargs):
        previous = getattr(self, 'output_buffers', [])
        self.pending = []
        try:
            result = self._run(*args, **kwargs)
            if self.ready:
                self.gl.delete_buffers(previous)
            else:
                self.gl.delete_buffers(self.pending)
                for i, handle in enumerate(previous):
                    self.gl.BindBufferBase(0x90D2, i if i < 9 else 10, handle)
            return result
        except BaseException:
            self.gl.delete_buffers(self.pending)
            self.ready = False
            for i, handle in enumerate(previous):
                self.gl.BindBufferBase(0x90D2, i if i < 9 else 10, handle)
            raise

    def _run(self,fixture,seed=0,bary=(.1875,.1875),capacity=8192,edge_capacity=32768,
            hash_capacity=32768,work_limit=200000,clip=None,angle=-1,
            cancel_pass=None,revision=1,current_revision=1,hard_bytes=HARD_BYTES,inject_publish_gl_error=False):
        self.ready = False
        gl = self.gl
        require(0 < capacity <= 65536 and 0 < edge_capacity <= 262144 and
                0 < hash_capacity <= 262144,'prototype output capacity limit')
        require(0 < hard_bytes <= self.HARD_BYTES,'hard budget cannot be relaxed')
        require(len(bary)==2 and all(math.isfinite(x) for x in bary),'seed barycentric finite')
        require(0 < work_limit <= 200000,'bounded per-edge traversal work')
        require(math.isfinite(angle) and -1 <= angle <= 1,'normal gate domain')
        require(clip is None or (len(clip)==4 and all(math.isfinite(x) for x in clip)),'clip plane finite')
        roots, pages = fixture['roots'], fixture['pages']
        require(len(roots)+len(pages)*4 < ref.INVALID,'physical ID arithmetic overflow')
        require(len(fixture['indices']) == len(roots),'source count mismatch')
        require(len(fixture['topology']) == 3*len(roots),'source topology count mismatch')
        require(all(len(t)==3 and all(0 <= v < len(fixture['vertices']) for v in t)
                    for t in fixture['indices']),'source index range')
        require(all(len(v)==3 and all(math.isfinite(x) for x in v) for v in fixture['vertices']),
                'source vertex finite')
        sizes = [len(roots)*16,len(pages)*80,len(fixture['topology'])*8,capacity*16,
                 hash_capacity*4,edge_capacity*32,16,len(fixture['vertices'])*12,
                 len(fixture['indices'])*12,len(pages)*8]
        self.bytes = sum(max(16,n) for n in sizes)
        retained = sum(gl.buffer_sizes.values())+gl.texture_bytes
        self.peak_bytes = retained+self.bytes
        if self.peak_bytes > hard_bytes:
            return {'status':'memory_budget','candidate_bytes':self.bytes,'peak_requested_gpu_bytes':self.peak_bytes}
        block_limit = C.c_int(); gl.GetIntegerv(0x90DE,C.byref(block_limit))
        if any(n > block_limit.value for n in sizes):
            return {'status':'capability_budget','bytes':self.bytes}
        payloads = [pack(roots),pack(pages),pack(fixture['topology']),bytes(capacity*16),
                    bytes(hash_capacity*4),bytes(edge_capacity*32),bytes(16),
                    pack(fixture['vertices'],'f'),pack(fixture['indices']),bytes(len(pages)*8)]
        buffers = self.pending
        for i, payload in enumerate(payloads):
            buffers.append(gl.buffer(i if i < 9 else 10,payload))
        gl.UseProgram(self.program)
        for name,value in dict(root_count=len(roots),page_count=len(pages),capacity=capacity,
            edge_capacity=edge_capacity,hash_capacity=hash_capacity,begin_node=0,end_node=0,
            phase=0,seed_facet=seed,seed_bary=bary,work_limit=work_limit,
            angle_cos=angle,clip_plane=clip or (0,0,0,0),clip_active=bool(clip)).items():
            self.uniform(name,value)
        start=time.perf_counter(); passes=0; begin=0
        gl.DispatchCompute(1,1,1)
        while True:
            gl.MemoryBarrier(0x2000|0x200)  # shader storage + buffer readback
            count,edges,errors,missing = struct.unpack('<4I',gl.read(buffers[6],16))
            passes += 1
            metrics = dict(count=count,edges=edges,errors=errors,missing=missing,passes=passes,
                           status_readback_bytes=passes*16,requested_gpu_bytes=self.bytes,peak_requested_gpu_bytes=self.peak_bytes,
                           wall_ms=(time.perf_counter()-start)*1000)
            if errors:
                return dict(metrics,status='gpu_rejected')
            if passes == cancel_pass:
                return dict(metrics,status='cancelled')
            if revision != current_revision:
                return dict(metrics,status='stale_revision')
            if begin == count:
                break
            if passes >= 512 or time.perf_counter()-start > 15:
                return dict(metrics,status='dispatch_budget')
            self.uniform('phase',1); self.uniform('begin_node',begin); self.uniform('end_node',count)
            gl.DispatchCompute((count-begin+63)//64,1,1); begin=count
        # Direct contour draw is legal now. Output reads below are QA only.
        if inject_publish_gl_error:
            gl.BindBuffer(0xffffffff,0)  # Test-only failure before publication.
        gl.check()
        self.ready=True
        self.output_buffers=buffers
        self.published=(revision,count,edges)
        return dict(metrics,status='ready')

    def read_for_verification(self):
        require(self.ready,'partial output must not be consumed')
        _,count,edges=self.published
        chosen=list(struct.iter_unpack('<4I',self.gl.read(self.output_buffers[3],count*16)))
        boundary=list(struct.iter_unpack('<8I',self.gl.read(self.output_buffers[5],edges*32)))
        return chosen,boundary


def decoded_edges(fixture,records):
    result=[]
    for f,axis,line,lo,hi,*_ in records:
        def point(s):
            return (line,s) if axis==0 else (s,line) if axis==1 else (s,line-s)
        result.append((ref.world(fixture,f,point(lo)),ref.world(fixture,f,point(hi))))
    return result


class Offscreen:
    SIZE=256

    def __init__(self,gl):
        self.gl=gl
        self.contour=gl.program([(0x8B31,(HERE/'contour.vs').read_text()),(0x8B30,
            '#version 430\nout vec4 color; void main(){color=vec4(1);}')])
        self.pick=gl.program([(0x8B31,(HERE/'pick.vs').read_text()),(0x8B30,
            '#version 430\nin vec2 bary; flat in uint facet; out vec4 hit;'
            'void main(){hit=vec4(float(facet+1u),bary,1);}')])
        vao=C.c_uint(); gl.GenVertexArrays(1,C.byref(vao)); gl.vaos.append(vao.value)
        gl.BindVertexArray(vao.value)
        self.fbo=C.c_uint(); gl.GenFramebuffers(1,C.byref(self.fbo)); gl.fbos.append(self.fbo.value)
        gl.BindFramebuffer(0x8D40,self.fbo.value)
        self.color=C.c_uint(); gl.GenTextures(1,C.byref(self.color)); gl.textures.append(self.color.value)
        gl.BindTexture(0x0DE1,self.color.value)
        gl.TexImage2D(0x0DE1,0,0x8814,self.SIZE,self.SIZE,0,0x1908,0x1406,None)
        gl.TexParameteri(0x0DE1,0x2801,0x2600); gl.TexParameteri(0x0DE1,0x2800,0x2600)
        gl.FramebufferTexture2D(0x8D40,0x8CE0,0x0DE1,self.color.value,0)
        depth=C.c_uint(); gl.GenTextures(1,C.byref(depth)); gl.textures.append(depth.value)
        gl.BindTexture(0x0DE1,depth.value)
        gl.TexImage2D(0x0DE1,0,0x81A6,self.SIZE,self.SIZE,0,0x1902,0x1405,None)
        gl.FramebufferTexture2D(0x8D40,0x8D00,0x0DE1,depth.value,0)
        require(gl.CheckFramebufferStatus(0x8D40)==0x8CD5,'offscreen FBO incomplete')
        gl.texture_bytes += self.SIZE*self.SIZE*20
        gl.Viewport(0,0,self.SIZE,self.SIZE)

    def start(self,program):
        self.gl.BindFramebuffer(0x8D40,self.fbo.value)
        self.gl.ClearColor(0,0,0,0); self.gl.Clear(0x4000|0x100)
        self.gl.UseProgram(program)

    def pixels(self):
        data=(C.c_float*(self.SIZE*self.SIZE*4))()
        self.gl.ReadPixels(0,0,self.SIZE,self.SIZE,0x1908,0x1406,data)
        self.gl.check()
        return list(data)

    def picking(self,fixture,expected_facet=0):
        self.start(self.pick); self.gl.Enable(0x0B71)
        self.gl.DrawArrays(4,0,len(fixture['indices'])*3)
        pixels=self.pixels(); self.gl.Disable(0x0B71)
        # Pixel center (26.5,51.5) maps strictly inside source facet 0.
        x,y=26,51; i=(y*self.SIZE+x)*4
        f,b,c,a=pixels[i:i+4]
        require(f==expected_facet+1 and a==1,'GPU source facet picking')
        expected_x=((x+.5)/self.SIZE*2-1+.875)/.25
        expected_y=((y+.5)/self.SIZE*2-1+.75)/.5
        require(abs(b-expected_x/2)<2e-6 and abs(c-expected_y/2)<2e-6,f'GPU barycentric picking actual={(b,c)} expected={(expected_x/2,expected_y/2)}')
        require(pixels[-4:]==[0,0,0,0],'background must be no-hit')
        return int(f)-1,(b,c)

    def compare(self,query,reference_edges,path):
        require(query.ready,'only complete contour may draw')
        gl=self.gl
        reference_buffer=gl.buffer(9,pack([[x/ref.D for x in p] for edge in reference_edges for p in edge],'f'))
        self.start(self.contour)
        location=gl.GetUniformLocation(self.contour,b'reference_draw')
        gl.Uniform1i(location,0); gl.DrawArrays(1,0,query.published[2]*2)
        candidate=self.pixels()
        self.start(self.contour)
        gl.Uniform1i(location,1); gl.DrawArrays(1,0,len(reference_edges)*2)
        reference=self.pixels()
        gl.delete_buffers([reference_buffer])
        def mask(p):
            return {(i%self.SIZE,i//self.SIZE) for i in range(self.SIZE*self.SIZE) if p[i*4]>.5}
        actual,expected=mask(candidate),mask(reference)
        require(len(expected)>20 and len(actual)>20,'nonempty contour pixel witness')
        # GL line endpoint partition/rasterization may shift a boundary pixel by one.
        def dilate(points):
            return {(x+dx,y+dy) for x,y in points for dx in (-1,0,1) for dy in (-1,0,1)}
        require(actual<=dilate(expected) and expected<=dilate(actual),'GPU contour pixel mismatch')
        raw=bytes(255 if (x,y) in actual else 0 for y in reversed(range(self.SIZE))
                  for x in range(self.SIZE) for _ in range(3))
        path.write_bytes(f'P6\n{self.SIZE} {self.SIZE}\n255\n'.encode()+raw)
        return dict(candidate_pixels=len(actual),reference_pixels=len(expected),tolerance_pixels=1)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--production-fixture',type=Path)
    parser.add_argument('--height-fixture',type=Path)
    parser.add_argument('--mutate-no-boundaries',action='store_true',help='negative control: must fail')
    args=parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=False)
    report={'status':'failed','acceptance_complete':False,'scope':'test-only OpenGL Page hover prototype',
            'candidate_inputs':'Page nodes, source vertices/indices and source half-edges; no CPU leaf graph','cases':[],
            'limitations':['not integrated into GUI','all-resident bounded snapshots, no streaming cache',
                'no original 8M Height8+drag hover replay','no GUI FPS or approved performance comparison',
                'depth limited to 16; production may contain deeper trees','Windows/OpenGL only', 'shared physical Page aliases rejected when touched'],
            'python_executable':sys.executable,'python_version':sys.version,
            'source_sha256':{p.name:hashlib.sha256(p.read_bytes()).hexdigest()
                for p in HERE.iterdir() if p.suffix in ('.py','.cs','.vs','.hpp')}}
    try:
        report['producer_source_sha256']=hashlib.sha256((HERE.parent/'BrushPageFillReplay.hpp').read_bytes()).hexdigest()
        # Same machine-wide lock as the acceptance entry point. Never close another app.
        from gate_support import gpu_exclusive, active_gui_processes
        require(not active_gui_processes(), "Close the existing CrealityPrint application before testing")
        with gpu_exclusive(),Context() as gl:
            report.update(renderer=gl.renderer,gl_version=gl.version)
            query=Query(gl); offscreen=Offscreen(gl)
            def verify(name,fixture,seed=0,bary=(.1875,.1875),expected_state=None,**options):
                result=query.run(fixture,seed,bary,**options)
                require(result['status']=='ready',f'{name}: {result}')
                selected,edge_records=query.read_for_verification()
                expected,edges,segments=ref.component(fixture,seed,bary,
                    clip=options.get('clip'),angle=options.get('angle',-1))
                require({tuple(c[:3]) for c in selected}==expected,f'{name}: selected leaves differ')
                require(len(selected)==len(expected),f'{name}: duplicate selected leaves')
                if expected_state is not None:
                    states={c['key']:c['state'] for c in ref.leaves(fixture)}
                    require({states[key] for key in expected}=={expected_state},f'{name}: seed material mismatch')
                if args.mutate_no_boundaries:
                    edge_records=[]
                require(ref.normalize(decoded_edges(fixture,edge_records))==edges,f'{name}: boundary differs')
                result.update(name=name,reference_leaves=len(expected))
                report['cases'].append(result)
                print(name,result,flush=True)
                return segments
            base=ref.fixture([2,2,2])
            verify('uniform_cross_root',base)
            verify('same_color_disconnected',base,2)
            tree=[0,2,[2,0,2,2],2]
            mixed=ref.fixture([tree,[2,0,2,2],2])
            segments=verify('coarse_fine_rotated_children',mixed,0,(.625,.125))
            report['offscreen']=offscreen.compare(query,segments,args.output/'contour.ppm')
            hit,bary=offscreen.picking(mixed)
            verify('gpu_picked_seed',mixed,hit,bary)
            verify('folded_source_connectivity',ref.fixture([2,2,2],fold=True))
            verify('angle_stops_fold',ref.fixture([2,2,2],fold=True),angle=.9)
            verify('clipped_neighbor',base,clip=(1,1,0,-2))
            # Deep mixed boundary against a coarse neighbor; no point-only connections.
            deep=2
            for _ in range(6):
                deep=[2,0,deep,2]
            verify('six_level_unbalanced_boundary',ref.fixture([deep,2,2]),0,(.13,.13))
            same_direction=ref.fixture([tree,[2,0,2,2],2])
            same_direction['indices'][1]=(1,2,3)
            same_direction['topology'][1]=[1,0]; same_direction['topology'][3]=[0,1]
            verify('same_direction_cross_root',same_direction,0,(.625,.125))
            for rotation_a in range(3):
                for rotation_b in range(3):
                    oriented=ref.fixture([[2,2,[2,2,2,2],2],2,2])
                    for f,rotation in enumerate((rotation_a,rotation_b)):
                        face=oriented['indices'][f]
                        oriented['indices'][f]=face[rotation:]+face[:rotation]
                    oriented['topology']=[[ref.INVALID,0] for _ in range(9)]
                    for e in range(3):
                        a=oriented['indices'][0][e]; b=oriented['indices'][0][(e+1)%3]
                        for g in range(3):
                            x=oriented['indices'][1][g]; y=oriented['indices'][1][(g+1)%3]
                            if {a,b}=={x,y}:
                                flip=4 if a==y else 0
                                oriented['topology'][e]=[1,g|flip]
                                oriented['topology'][3+g]=[0,e|flip]
                    verify(f'half_edge_rotations_{rotation_a}_{rotation_b}',oriented)
            overlapped=ref.fixture([2,2,2])
            overlapped['vertices'][4:]=[(0,0,-1),(2,0,-1),(0,2,-1)]
            verify('screen_overlap_disconnected',overlapped)
            hit,bary=offscreen.picking(overlapped,expected_facet=2)
            verify('depth_picking_frontmost_disconnected',overlapped,hit,bary)
            # A whole fixture's leaf centers exercise every root/child route.
            for number,cell in enumerate(ref.leaves(mixed)):
                bary=tuple(sum(p[k] for p in cell['bary'])/(3*ref.D) for k in range(2))
                verify('all_leaf_seed_%02d'%number,mixed,cell['key'][0],bary)
            for name,fixture,options,status,bit in (
                ('frontier_budget',base,{'capacity':1},'gpu_rejected',4),
                ('hash_budget',base,{'hash_capacity':1},'gpu_rejected',4),
                ('edge_budget',base,{'edge_capacity':1},'gpu_rejected',8),
                ('traversal_budget',mixed,{'work_limit':1},'gpu_rejected',16),
                ('cancelled',base,{'cancel_pass':2},'cancelled',0),
                ('stale_revision',base,{'revision':1,'current_revision':2},'stale_revision',0),
                ('memory_budget',base,{'hard_bytes':128},'memory_budget',0)):
                previous=query.published
                old_buffers=list(query.output_buffers)
                old_bytes=[gl.read(b,16) for b in old_buffers]
                result=query.run(fixture,**options)
                require(result['status']==status and (not bit or result['errors']&bit),f'{name}: {result}')
                require(not query.ready and query.published==previous,'failed query changed published token')
                require([gl.read(b,16) for b in old_buffers]==old_bytes,'failed candidate deleted previous GPU buffers')
                report['cases'].append(dict(result,name=name)); print(name,result,flush=True)
            import copy
            missing=copy.deepcopy(mixed); missing['pages'][0][18]=ref.INVALID
            result=query.run(missing)
            require(result['status']=='gpu_rejected' and result['errors']&2 and result['missing']==1,
                    'missing page must not become a boundary')
            report['cases'].append(dict(result,name='missing_page'))
            verify('missing_page_reloaded',mixed)
            stale=copy.deepcopy(mixed); stale['pages'][0][17]+=1
            result=query.run(stale)
            require(result['status']=='gpu_rejected' and result['errors']&1,'stale Page generation')
            report['cases'].append(dict(result,name='stale_page_generation'))
            invalid=copy.deepcopy(base); invalid['topology'][1]=[999,0]
            result=query.run(invalid,angle=.9)
            require(result['status']=='gpu_rejected' and result['errors']&1,'invalid neighbor must reject before angle reads')
            report['cases'].append(dict(result,name='invalid_neighbor'))
            clipped=query.run(base,clip=(0,0,0,1))
            require(clipped['status']=='gpu_rejected' and clipped['errors']&64,'clipped seed must not select')
            report['cases'].append(dict(clipped,name='clipped_seed'))
            depth16= [2,0,0,3]
            for _ in range(15):
                depth16=[depth16,0,0,0]
            verify('depth16_interior_seed',ref.fixture([depth16,0,0]),0,(2/(3*ref.D),2/(3*ref.D)))
            shared=ref.fixture([[2,2,2,2],2,2]); shared['roots'][1]=shared['roots'][0][:]
            result=query.run(shared)
            require(result['status']=='gpu_rejected' and result['errors']&128,'shared Page aliases must reject')
            report['cases'].append(dict(result,name='shared_page_alias'))
            shared_inside=ref.fixture([[[2,2,2,2],[2,2,2,2],2,2],2,2])
            parent=shared_inside['pages'][shared_inside['roots'][0][2]]
            parent[4:8]=parent[:4]
            result=query.run(shared_inside)
            require(result['status']=='gpu_rejected' and result['errors']&128,'same-facet Page alias must reject')
            report['cases'].append(dict(result,name='same_facet_page_alias'))
            invalid_state=ref.fixture([ref.INVALID,2,2])
            result=query.run(invalid_state)
            require(result['status']=='gpu_rejected' and result['errors']&1,'invalid material sentinel must reject')
            report['cases'].append(dict(result,name='invalid_material'))
            peak=query.run(base,hard_bytes=query.bytes+1)
            require(peak['status']=='memory_budget','budget must include retained publication and FBO')
            report['cases'].append(dict(peak,name='retained_output_peak_budget'))
            previous=query.published; old_buffers=list(query.output_buffers)
            old_bytes=[gl.read(b,16) for b in old_buffers]
            try:
                query.run(base,inject_publish_gl_error=True)
            except RuntimeError as error:
                require('GL error' in str(error),'expected injected GL failure')
            else:
                raise AssertionError('publication error injection did not fail')
            require(not query.ready and query.published==previous and
                    [gl.read(b,16) for b in old_buffers]==old_bytes,'GL failure changed previous publication')
            report['cases'].append(dict(name='publication_gl_failure',status='rejected_preserved_previous'))
            if args.production_fixture:
                fixture=json.loads(args.production_fixture.read_text())
                require(all(all(float(x).is_integer() for x in v) for v in fixture['vertices']), 'oracle expects integer mesh fixture')
                fixture['vertices']=[tuple(int(x) for x in v) for v in fixture['vertices']]
                report['production_fixture_sha256']=hashlib.sha256(args.production_fixture.read_bytes()).hexdigest()
                segments=verify('production_brush_page',fixture,0,(.45,.45),expected_state=2)
                report['production_offscreen']=offscreen.compare(query,segments,args.output/'production-contour.ppm')
                verify('production_brush_island',fixture,2,(.3,.3),expected_state=2)
            if args.height_fixture:
                fixture=json.loads(args.height_fixture.read_text())
                require(all(all(float(x).is_integer() for x in v) for v in fixture['vertices']), 'oracle expects integer mesh fixture')
                fixture['vertices']=[tuple(int(x) for x in v) for v in fixture['vertices']]
                report['height_fixture_sha256']=hashlib.sha256(args.height_fixture.read_bytes()).hexdigest()
                verify('production_height8_then_drag_orange',fixture,0,(.413,.127),expected_state=2)
                verify('production_height8_band_orange',fixture,0,(.213,.511),expected_state=2)
                verify('production_height8_background',fixture,0,(.137,.273),expected_state=0)
            gl.check()
            require(report['source_sha256']=={p.name:hashlib.sha256(p.read_bytes()).hexdigest()
                for p in HERE.iterdir() if p.suffix in ('.py','.cs','.vs','.hpp')},'prototype sources changed during run')
            report['status']='passed_prototype_only'
    except BaseException as error:
        report['error']=str(error)
        raise
    finally:
        (args.output/'report.json').write_text(json.dumps(report,indent=2)+'\n')


if __name__=='__main__':
    main()
