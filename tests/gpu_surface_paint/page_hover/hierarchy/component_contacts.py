"""Assemble the contact kernel from immutable production geometry/token helpers."""
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
HELPERS = ('child', 'append', 'triangle', 'token', 'child_token', 'corner',
           'axis_of', 'coord', 'along', 'root_edge', 'parameter', 'edge_point', 'before')


def function_text(source, name):
    """Extract the complete original GLSL function; reject ambiguous definitions."""
    matches = list(re.finditer(r'^\w+\s+' + re.escape(name) + r'\s*\([^;]*?\)\s*\{', source, re.M))
    if len(matches) != 1:
        raise ValueError(f'expected one source helper: {name}')
    start = matches[0].start()
    depth = 1
    end = matches[0].end()
    while depth and end < len(source):
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    if depth:
        raise ValueError(f'unclosed source helper: {name}')
    return source[start:end]


def shader_source():
    source = (HERE/'block_source.cs').read_text(encoding='utf-8')
    body = (HERE/'component_contacts.cs').read_text(encoding='utf-8')
    helpers = '\n'.join(function_text(source, name) for name in HELPERS)
    return body.replace('// SHARED_BLOCK_SOURCE_HELPERS', helpers)
