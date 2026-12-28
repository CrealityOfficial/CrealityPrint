"""Use the serial oracle kernel's exact geometry walker with a new scheduler."""
from pathlib import Path

HERE = Path(__file__).resolve().parent


def source():
    serial = (HERE / 'resident_hover.cs').read_text(encoding='utf-8')
    geometry = serial[serial.index('struct Tri {'):serial.index('void enqueue(')]
    neighbors = serial[serial.index('uvec4 topology('):serial.index('void main(){')]
    template = (HERE / 'parallel_hover.cs').read_text(encoding='utf-8')
    assert template.count('// EXACT_GEOMETRY') == template.count('// EXACT_NEIGHBORS') == 1
    return template.replace('// EXACT_GEOMETRY', geometry).replace('// EXACT_NEIGHBORS', neighbors)
