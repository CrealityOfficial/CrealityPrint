# FillTensor and K-M recipe static libraries

[CR_Close_library build #18](http://172.20.180.14:8081/job/CR_Close_library/18/artifact/artifacts/)
built revision `3a768c39b8305f073668c816843b7f3e7be6b690` on `master`.
All five platforms use the matching FillTensor and K-M archives and public headers.
The K-M library includes measured-recipe prediction, official pure-color fitting,
and Hyper PLA skin recommendations with CIEDE2000 color evaluation.

The slicer's
`resources/filament_mixing/base_color_spectra.json` keeps the four Hyper PLA
Translucent CMYW bases in `entries` so double-wall mixing can read their
measured Lab values and transmission distances. Their catalog metadata comes
from the matching Jenkins records in `additional_materials`.

Both macOS architectures target macOS 11.3. The K-M recipe library reads
base colors without importing the libc++ basic_filebuf constructor.

The Linux libraries use position-independent code for `liborcaservice.so`.
Both Linux x86_64 archives were rebuilt from the same revision as build #18
on Ubuntu 20.04 with Clang 10 in Release mode. Link the tests with
`-DCMAKE_EXE_LINKER_FLAGS=-pthread`. All ten tests passed. Whole-archive
shared-library probes with `-Wl,-z,defs` required at most GLIBC_2.29 and
GLIBCXX_3.4.26 across the two libraries.

| Platform | Directory under each library's `lib/` | FillTensor SHA-256 | K-M recipe SHA-256 |
| --- | --- | --- | --- |
| windows-x64 | `win64` | `186d5f4c02ce505cd8f951fb7b54f01341e53fcadae38a0f81eda7a7411baa5e` | `b96705b5ff12addf743bb5eceb082b7c1c6b69e338c5c8437d6b26cdf5e272e5` |
| linux-x86_64 | `linux/x86_64` | `49ccfda7865f0ba5ffe8f97bcbeeaf2528fed2d0c07dfd92b324abdb1167f55f` | `71388375147532e1b0633eb83e5670aa1e3f3147f89a09c52a057aea80399cb1` |
| linux-arm64 | `linux/arm64` | `2abcd90227d9f66ce9bf2f9351eab5a1db9462053ec3e03295ea18eb4ce7650f` | `8c5f422860c3a8bf53edd9d111abd5b2a37161f82f8fb19524fba603611d328b` |
| macos-arm64 | `mac/arm64` | `015869e58df0cf7a448b322f62568a777fed8258583efeb509289e07a50ad7cd` | `ffbc1da1569f034759949dc7c88314c032f46e2dccee7b7cbf638ca6f5d1607d` |
| macos-x86_64 | `mac/x86_64` | `0eecdd64751407807ae3b38d8ee867ba33515ec46f5a462f9d9287416820783e` | `30e0f5ff9b16096cb165d1351e54f784332b1aa9ba6843d0f92f014c3574c0ed` |

Build `dep_CR_FILLTENSOR` and `dep_CR_KM_RECIPE` to install the headers and archives
into the dependency prefix. Windows static consumers use `CR_FILLTENSOR_STATIC_DEFINE`
and `CR_CLOSE_STATIC_DEFINE`, respectively. On macOS, build the dependencies separately
for each target in `CMAKE_OSX_ARCHITECTURES`.
