# Preset generator regression tests

From the repository root, with the generator's Python dependencies installed
(`requests`, `appdirs`, `Pillow`; Python 3.9+):

```powershell
python -m unittest discover -s tests/preset_generation -v
```

Tests use temporary directories and the committed K3 profiles. They cover mixed
legacy/native generation, four-diameter version records, unchanged native JSON,
template installation paths, catalogue alias deduplication, failed generation and
index replacement rollback, environment routing, ZIP extraction, HTTP failures,
and Windows sharing-violation retries. No network requests are made by the tests.

Generate from the development service into an independent output directory:

```powershell
python scripts/generate_creality_presets.py --env dev -n 3.0.0 --output-dir output/dev-profiles
```

Omit `--output-dir` to update `resources/profiles/Creality/` and `Creality.json`.
`--env` accepts `dev`, `pre`, and `prod`; `-e` is its short form. Without it,
`-b Dev` selects development, `Beta`/`Release` keep using production, and other
existing build types keep using preproduction. The existing engine/app version
flags (`-n`, `-v`) are unchanged; specify `-n 3.0.0` for this F039 package.

A native manifest selects the new importer regardless of the ZIP filename.
`archive_path` supplies the source file and `sub_path` determines the installed
category path. Model metadata, IDs, inheritance and parameter values are copied
without legacy conversion. The package is self-contained: missing parents/defaults,
checksum errors, duplicate entries, unsafe paths and unsupported dependencies stop
generation. Per-key types and enum definitions remain the engine's responsibility;
the Python importer does not introduce a competing parameter schema.

One native model bundle replaces all catalogue aliases for that model and emits
all declared diameter versions. Its installation receipt is written to
`Creality/.packages/<printerIntName>.json`, including the source ZIP URL used by
the client's online updater. Older packages retain their existing conversion.

Generation and index validation happen in a staged copy. The destination is
replaced only after success, and restored if publishing the index fails. If a
restore itself fails, the original directory backup is retained outside the
temporary directory. This handles ordinary errors, not power loss during publication.
