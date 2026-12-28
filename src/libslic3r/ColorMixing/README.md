# Orca ImageMap color mixers

This directory contains the color-mixing backends used by the local
`OrcaSlicer-ImageMap` reference implementation. The implementation and lookup
table are kept as separate build inputs so `ColorSolver` can retain its small,
stable public API.

- `pigment-painter/` is distributed under GPL-3.0; see `COPYING`.
- `prusa-fdm-mixer/` is distributed under the MIT license; see `LICENSE`.

The upstream source and lookup-table payloads were copied byte-for-byte from
the Windows reference tree (Git may normalize source line endings on other
platforms). The adapter that matches Orca's weight sanitization and 8-bit
Prusa input/output quantization lives in `../ColorSolver.cpp`.

Windows reference-tree SHA-256 values:

- `pigment_painter_mixer.cpp`: `591AC572BF926EAC663D9520E7E22C7CC13DAE9B93AB03FFEFB6561F5C69E44A`
- `lut_wide.png.c`: `2A0D097867A1824311CADBAEA8553717A81937923E3395B7D22D97647513BE83`
- `prusa_fdm_mixer.cpp`: `FF0EAD62FE8EC7E8AF34FE25E24427ECA6251F4D25A14E4ED84AD1EDEB770F0C`
