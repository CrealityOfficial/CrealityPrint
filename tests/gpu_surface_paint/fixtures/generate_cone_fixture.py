"""Regenerate the compiled exact binary32 cone fixture from its original STL.

Usage: python tests/gpu_surface_paint/fixtures/generate_cone_fixture.py
The compiled fixture avoids machine-dependent runtime file filtering.
"""
import hashlib
from pathlib import Path
import struct

fixture = Path(__file__).resolve().parent
data = (fixture / "cone_single_color.stl").read_bytes()
facet_count = struct.unpack_from("<I", data, 80)[0]
assert len(data) == 84 + facet_count * 50 and facet_count == 720
assert hashlib.sha256(data).hexdigest().upper() == "C66F72CFECF995A68EFED68925FB70391F8B5DC7BED131DC1B5506EE7BBBF1C0"
vertices, indices, mapping = [], [], {}
for facet in range(facet_count):
    coordinates = struct.unpack_from("<12fH", data, 84 + facet * 50)[3:12]
    face = []
    for corner in range(3):
        point = tuple(coordinates[corner * 3:corner * 3 + 3])
        bits = struct.pack("<3f", *point)
        if bits not in mapping:
            mapping[bits] = len(vertices)
            vertices.append(point)
        face.append(mapping[bits])
    indices.append(face)
assert len(vertices) == 362
lines = [
    "// Exact binary32 vertices and original facet order from cone_single_color.stl.",
    "// Source SHA256: " + hashlib.sha256(data).hexdigest().upper(),
    "// Compiled fixture avoids platform file-filter differences during GL tests.",
    "#ifndef GPU_PAINT_TEST_CONE_SINGLE_COLOR_HPP",
    "#define GPU_PAINT_TEST_CONE_SINGLE_COLOR_HPP",
    '#include "libslic3r/TriangleMesh.hpp"',
    "inline Slic3r::TriangleMesh gpu_paint_test_cone_single_color_mesh()",
    "{", "    ::indexed_triangle_set source;", "    source.vertices = {",
]
lines += ["        {" + ", ".join(value.hex() + "f" for value in point) + "}," for point in vertices]
lines += ["    };", "    source.indices = {"]
lines += ["        {" + ", ".join(map(str, face)) + "}," for face in indices]
lines += ["    };", "    source.properties.resize(source.indices.size());\n    return Slic3r::TriangleMesh(source);", "}", "#endif", ""]
(fixture / "cone_single_color.hpp").write_text("\n".join(lines), encoding="utf-8", newline="\n")
