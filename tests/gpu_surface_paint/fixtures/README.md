# GPU paint regression fixtures

## cone_multicolor_root_193.paint

Exact `paint_color` string from source facet 193 in `3D/Objects/object_1.model` of the user-provided cone multicolor 3MF. A trailing LF is added for a portable text fixture. The original 3MF and its project settings are not copied into the repository.

- Original source: `D:\tmp2\GPU涂抹bug排查\锥体_多色.3mf`
- Original 3MF SHA-256: `2f75f87924e1e1620707c4815da1b025e36141d1f67db008ac53e253f643162d`
- Paint string SHA-256, excluding the trailing LF: `d1763be3e788186c338603e0a1899c5f71361151d922c1c1ed0a90b99ef9fe17`
- Paint string length: 118,437 hexadecimal nibbles.
- Source/canonical nodes: 85,569; maximum cell depth: 13.
- Original source mesh: 722 facets; this fixture retains only one painted root.

The focused `gpu_paint_cone_multicolor_entry` case loads this persisted string through the production `FacetsAnnotation::set_triangle_from_string` API. It covers annotation decoding, the input-derived work bound, exact Store/Page bootstrap, and atomic rejection under an explicitly requested 65,536-node limit. It is not a full 3MF/GUI import test. The complete-entry suite also covers an independent large-root import → Page edit → native close flow.
