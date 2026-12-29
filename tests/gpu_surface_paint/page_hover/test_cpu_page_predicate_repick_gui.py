"""Keep the layered raycast fixture closed and separated."""
from collections import defaultdict
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from types import SimpleNamespace
from cpu_page_predicate_gui import write_cube
from cpu_page_predicate_repick_gui import write_layered_cube,reset_owned_project


class LayeredFixture(unittest.TestCase):
    def test_actual_reset_protocol_has_result_code_not_ret(self):
        calls=[]
        def request(command,payload,timeout):
            calls.append((command,payload,timeout))
            return dict(code=0,payload=dict(result_code=5103,skip_confirm=True,silent=True))
        reset_owned_project(SimpleNamespace(request=request))
        self.assertEqual(calls,[('reset_project',dict(skip_confirm=True,silent=True),120)])
        for reply in (dict(code=1,payload=dict(result_code=5103,skip_confirm=True,silent=True)),
                      dict(code=0,payload=dict(result_code=5101,skip_confirm=True,silent=True)),
                      dict(code=0,payload=dict(result_code=5103,skip_confirm=False,silent=True))):
            with self.subTest(reply=reply),self.assertRaises(RuntimeError):
                reset_owned_project(SimpleNamespace(request=lambda *args,**kwargs:reply))

    def test_two_closed_disconnected_twelve_facet_shells_and_clear_gap(self):
        with TemporaryDirectory() as tmp:
            path=Path(tmp)/'layered.stl';write_layered_cube(path,write_cube)
            vertices=[tuple(map(float,line.split()[1:])) for line in path.read_text().splitlines()
                      if line.startswith('vertex ')]
        self.assertEqual(len(vertices),72)
        faces=[vertices[i:i+3] for i in range(0,len(vertices),3)]
        edges=defaultdict(list)
        for i,face in enumerate(faces):
            for j in range(3):edges[tuple(sorted((face[j],face[(j+1)%3])))].append(i)
        self.assertTrue(all(len(value)==2 for value in edges.values()))
        peers=defaultdict(set)
        for pair in edges.values():peers[pair[0]].add(pair[1]);peers[pair[1]].add(pair[0])
        unseen=set(range(24));components=[]
        while unseen:
            pending=[unseen.pop()];component=set(pending)
            while pending:
                for peer in peers[pending.pop()]-component:
                    component.add(peer);unseen.remove(peer);pending.append(peer)
            components.append(component)
        self.assertEqual(sorted(map(len,components)),[12,12])
        self.assertEqual(sorted(set(v[1] for v in vertices)),[-1.,1.,3.,5.])

