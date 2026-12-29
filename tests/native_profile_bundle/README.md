# Native profile package installation

Build the isolated tests with the project's dependency prefix (OpenSSL):

```powershell
cmake -S tests/native_profile_bundle -B out/native-profile-bundle -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=<dependency-prefix>
cmake --build out/native-profile-bundle
ctest --test-dir out/native-profile-bundle --output-on-failure
```

Set `NATIVE_PROFILE_PACKAGE_DIR` to an extracted copy of F039 package
`1796131936809` to also exercise its 171 entries against the repository's full
Creality index. The executable accepts a third optional argument containing the
pre-import `Creality.json` and `Creality/` files to exercise migration of the 43
obsolete K3 intermediate templates; unrelated files come from the current vendor
directory. Tests write only to a temporary directory.

Coverage includes checksums, unsafe/duplicate paths, format and capability
rejection, inheritance cycles/missing parents, default/compatibility references,
shared-template load order, scoped index replacement, four nozzle receipts,
idempotence, and injected failures after every file/index/receipt mutation.
`ProfileFileTransaction` is the same implementation used by the GUI installer.

The isolated target does not link the slicing engine. When compiling this test
source against the application's current Config.cpp and PrintConfig.cpp, define
`NATIVE_PROFILE_ENGINE_TESTS` to additionally run the production native parameter
validator, including scalar/vector mismatches, invalid enums and unknown keys.

The GUI dispatches archives with `manifest.json` to the native installer before
the legacy converter. It stores the installed manifest and source URL at
`system/Creality/.packages/<printerIntName>.json`. A first install derives model
ownership from the installed vendor index and inheritance graph; shared ancestors
are excluded. Later installs use that receipt. Incoming system files replace the
contents at their package paths even when the prior receipt or index omits them.
Only exclusively owned obsolete paths are removed. Retained presets must still
resolve their inherited templates.

The native branch supports self-contained v2 bundles. Nonempty external template,
graphical asset or pinned builtin-resource dependencies are explicitly rejected.
`package_version` is recorded separately from `showVersion`; update notifications
compare the package source URL because the display version can reset when migrating
from old packages. An added nozzle protects the entire model from automatic updates.

Files, vendor index, display versions and ownership receipts share one rollback
transaction. This protects against handled installation failures; it is not a
power-loss journal. The GUI reloads presets only after the transaction commits.
