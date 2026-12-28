"""Parallel hardware runner; uses exactly the existing resident correctness suite."""
from resident_validation import *
from parallel_shader import source
from compact_lookup import source as compact_lookup_source


class Parallel(Resident):
    def extra_checks(self,report):
        # Exact membership, not merely the same material ID.
        f=ref.fixture([[2,2,2,2],[2,2,2,2],2])
        s,keys,edges,m=self.run(f,hash_capacity=8,local_steps=1)
        assert s[3]==0 and s[0]==s[1]==8 and len(set(keys))==8
        assert m['hash_deferrals']>0 and m['max_active_workers']>1
        assert self.probe(0,(.1875,.1875))==1
        assert self.probe(1,(.1875,.1875))==1
        assert self.probe(2,(.1875,.1875))==0
        report['cases'].append(dict(name='collision_deferral_and_exact_membership',**m))
        s,*_=self.run(f,hash_capacity=4)
        assert s[3]&4,('hash overflow',s)
        report['cases'].append(dict(name='parallel_hash_overflow',errors=s[3]))
        s,*_=self.run(f,edge_capacity=1)
        assert s[3]&8,('edge overflow',s)
        report['cases'].append(dict(name='parallel_edge_overflow',errors=s[3]))
        s,keys,edges,m=self.run(f,stream=True,local_steps=1)
        assert s[0]==s[1]==8 and s[3]==0 and m['max_batched_requests']>1
        report['cases'].append(dict(name='batched_missing_roots',**m))
        deep=ref.fixture([0,0,7]);deep['roots'][0]=[0,3,0,1];deep['pages']=[]
        for depth in range(31):
            child=[7,1,0xffffffff,0] if depth==30 else [0,3,depth+1,1]
            deep['pages'].append([0,1,0xffffffff,0]+child+[0,1,0xffffffff,0]*2+[0xffffffff,1,3,0])
        s,keys,*_=self.run(deep,bary=(1,0),raw_edges=True)
        assert s[0]==s[1]==1 and s[3]==0 and keys==[(0,0x55555555,0x15555555,31)]
        assert self.probe(0,(1,0))==1 and self.probe(0,(0,0))==0 and self.probe(2,(1,0))==0
        report['cases'].append(dict(name='depth31_exact_cached_membership'))
        self.compact_checks(report)

    def compact_checks(self,report):
        for name,f,clip in [('uniform',ref.fixture([[2,2,2,2],[2,2,2,2],2]),None),
                       ('mixed',ref.fixture([[2,[2,2,0,2],2,2],[2,2,0,2],2]),None),
                       ('clipped',ref.fixture([[2,2,2,2],[2,2,2,2],2]),(1,1,0,-2))]:
            s,keys,edges,m=self.run(f,compact=True,clip=clip)
            assert s[3]==0 and s[0]==s[1]
            expected,boundary,_=ref.component(f,0,(.1875,.1875),clip=clip)
            actual={(k[0],k[1]+(k[2]<<32),k[3]) for k in keys}
            assert actual==expected
            assert ref.normalize(decoded_edges(f,edges))==boundary
            assert self.probe(0,(.1875,.1875))==1 and self.probe(2,(.1875,.1875))==0
            report['cases'].append(dict(name='compact_canonical_'+name,logical_cells=s[0],exact_leaves=len(actual),**m))
        tie=ref.fixture([[1,2,3,4],0,0])
        for bary in ((.5,0),(0,.5),(.5,.5),(0,1)):
            s,keys,*_=self.run(tie,bary=bary,seed_only=True,compact=True)
            fragment=self.fragment_lookup(tie,0,bary,compact=True)
            assert s[3]==0 and fragment[:2]==s[5:7]
            raw=self.fragment_lookup(tie,0,bary)
            assert raw==(s[5],s[6],keys[0][1],keys[0][2])
        report['cases'].append(dict(name='borrowed_compact_formal_fragment_ties',samples=4))
        deep=ref.fixture([0,0,7]);deep['roots'][0]=[0,3,0,1];deep['pages']=[]
        for depth in range(31):
            child=[7,1,0xffffffff,0] if depth==30 else [0,3,depth+1,1]
            deep['pages'].append([0,1,0xffffffff,0]+child+[0,1,0xffffffff,0]*2+[0xffffffff,1,3,0])
        s,keys,*_=self.run(deep,bary=(1,0),raw_edges=True,compact=True)
        assert s[3]==0 and keys==[(0,0x55555555,0x15555555,31)] and self.probe(0,(1,0))==1
        assert self.fragment_lookup(deep,0,(1,0),compact=True)[:2]==(7,31)
        report['cases'].append(dict(name='borrowed_compact_depth31_membership'))

    def __init__(self,gl):
        super().__init__(gl)
        self.program=gl.program([(0x91B9,'#version 430\n'+compact_lookup_source()+source())])

    def put(self,buffer,offset,data):
        self.gl.BindBuffer(0x90D2,buffer)
        self.upload(0x90D2,offset,len(data),C.create_string_buffer(data))

    def probe(self,seed,bary):
        assert self.last_status[3]==0 and self.last_status[0]==self.last_status[1]
        gl=self.gl;gl.UseProgram(self.program)
        self.u('query_mode',1,True);self.u('known_count',self.last_status[0],True);self.u('seed_facet',seed,True)
        gl.Uniform2f(gl.GetUniformLocation(self.program,b'seed_bary'),*bary)
        gl.DispatchCompute(1,1,1);gl.MemoryBarrier(0x2200)
        words=struct.unpack('<16I',gl.read(self.workspace,64));gl.check()
        return words[3]

    def run(self,fixture,seed=0,bary=(.1875,.1875),capacity=8192,clip=None,seed_only=False,raw_edges=False,stream=False,hash_capacity=32768,edge_capacity=32768,batch=128,local_steps=8,compact=False):
        gl=self.gl;gl.release_buffers()
        if self.textures:gl.DeleteTextures(len(self.textures),(C.c_uint*len(self.textures))(*self.textures));self.textures=[]
        gl.UseProgram(self.program)
        roots=fixture['roots'];pages=fixture['pages'];topcap=64;hashcap=hash_capacity;edgecap=edge_capacity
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
        gl.buffer(5,pack(fixture['vertices'],'f'));gl.buffer(6,pack(fixture['indices']));self.workspace=gl.buffer(7,bytes((capacity+528+32768)*4))
        for name,value in [('capacity',capacity),('edge_capacity',edgecap),('hash_capacity',hashcap),('topology_capacity',topcap),('seed_facet',seed),('dispatch_nodes',0 if seed_only else 128)]:self.u(name,value,True)
        gl.Uniform2f(gl.GetUniformLocation(self.program,b'seed_bary'),*bary)
        self.u('local_steps',local_steps,True)
        self.u('clip_active',clip is not None);gl.Uniform4f(gl.GetUniformLocation(self.program,b'clip_plane'),*(clip or [0]*4))
        self.u('hover_compact_enabled',False)
        self.u('hover_compact_hash_capacity',32768,True)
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
            batch=min(batch,4)
            resident={};last_head=None;rotation=0
            upload=api(gl,'BufferSubData',None,[C.c_uint,C.c_ssize_t,C.c_ssize_t,C.c_void_p])
        self.upload=api(gl,'BufferSubData',None,[C.c_uint,C.c_ssize_t,C.c_ssize_t,C.c_void_p])
        if compact:
            groups=[];memo={}
            def encode(node):
                if node[1]&7==1:return node[0]
                page=pages[node[2]];children=tuple(encode(page[i*4:i*4+4]) for i in range(4))
                if children not in memo:memo[children]=len(groups)//4;groups.extend(children)
                return 0x80000000|memo[children]
            tokens=[encode(root) for root in roots]
            labels=[token if token<65 else 255 for token in tokens]
            mixed=[(i,token) for i,token in enumerate(tokens) if token>=0x80000000]
            self.tbo('hover_compact_labels',5,labels)
            mixed_buffer=self.tbo('hover_compact_roots',6,[v for pair in reversed(mixed) for v in pair])
            self.texbuffer(0x8C2A,0x823C,mixed_buffer)
            split=(len(groups)//8)*4
            self.tbo('gpu_paint_compact_group_buffer',7,groups[:split] or [0]*4)
            self.tbo('gpu_paint_compact_group_tail_buffer',8,groups[split:] or [0]*4)
            for name,value in [('gpu_paint_compact_group_count',len(groups)//4),('gpu_paint_compact_group_split_words',split)]:self.u(name,value)
            self.u('hover_compact_enabled',True);self.u('hover_compact_root_count',len(mixed),True)
            self.u('persistent_hierarchy_page_capacity',len(groups)//4)
            gl.BindBufferBase(0x90D2,0,selected)
            self.u('query_mode',2,True);gl.DispatchCompute(max(1,(len(mixed)+63)//64),1,1);gl.MemoryBarrier(0x2200)
            assert struct.unpack('<16I',gl.read(self.workspace,64))[7]==0,'compact index failed'
        start=time.perf_counter();rounds=0;cursor=0;s=(0,0,0,0,0xffffffff,0,0,0)
        max_workers=max_requests=deferrals=local_processed=0
        while True:
            rounds+=1
            if rounds>4096 or time.perf_counter()-start>30:raise RuntimeError('finite resident test budget')
            end=min(s[0],cursor+batch)
            for name,value in [('known_count',s[0]),('work_begin',cursor),('work_end',end),('query_mode',0)]:self.u(name,value,True)
            self.put(status,16,struct.pack('<I',0xffffffff));self.put(self.workspace,0,bytes(64))
            gl.DispatchCompute(max(1,(end-cursor+63)//64),1,1);gl.MemoryBarrier(0x2200)
            header=struct.unpack('<16I',gl.read(self.workspace,64))
            max_workers=max(max_workers,header[1]);deferrals+=header[2];local_processed+=header[5]
            raw_requests=struct.unpack('<528I',gl.read(self.workspace,528*4))
            requests=sorted({(raw_requests[16+i*2],raw_requests[17+i*2]) for i in range(min(header[0],256))})
            max_requests=max(max_requests,len(requests))
            s=struct.unpack('<8I',gl.read(status,32))
            if s[3] or (s[7] and (seed_only or s[0]==s[1])):break
            cursor=min(s[4],end) if s[4]!=0xffffffff else end
            if stream and last_head!=cursor:
                # A competing draw can evict every unpinned block after a
                # complete leaf. Keep the in-progress leaf's dependencies only.
                evictions+=len(resident);resident.clear();last_head=cursor
                words[len(roots):offset]=[0xffffffff]*blocks
                rotation=1-rotation
                payload=pack([words]);gl.BindBuffer(0x90D2,page_buffer)
                upload(0x90D2,0,len(payload),C.create_string_buffer(payload))
            for _,root in requests:
                if not stream:raise RuntimeError('unexpected all-resident demand: '+str(requests))
                assert root<len(roots),('unexpected topology demand',s,requests)
                assert s[0]!=s[1] or not s[7], 'missing Page must not publish Ready'
                demands+=1;block=roots[root][2]
                if block not in resident:
                    assert len(resident)<2,'per-leaf dependency exceeds two test slots'
                    slot=next(i for i in (rotation,1-rotation) if i not in resident.values())
                    resident[block]=slot;words[len(roots)+block]=slot
                    begin=offset+slot*81920;words[begin:begin+20]=pages[block];uploads+=20*4
            if stream and requests:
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
        self.last_status=s
        return s,keys,converted,dict(local_processed=local_processed,max_active_workers=max_workers,max_batched_requests=max_requests,hash_deferrals=deferrals,dispatches=rounds,query_wall_ms=(time.perf_counter()-start)*1000,
                                    page_demands=demands,page_evictions=evictions,page_payload_upload_bytes=uploads)



if __name__=='__main__':
    raise SystemExit(main(Parallel))
