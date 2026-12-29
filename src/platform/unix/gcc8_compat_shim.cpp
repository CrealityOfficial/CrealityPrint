// GCC 8 (UOS 20) compatibility shim.
//
// The vendored prebuilt CR_CLOSED libraries (libcr_km_recipe.a,
// libcr_FillTensor_library.a) were compiled with a newer GCC and reference
// std::__throw_bad_array_new_length(), which the GCC 8.3 libstdc++ shipped
// with UOS 20 does not export. The exception type itself and
// __cxa_throw_bad_array_new_length are present, so re-providing the helper
// is sufficient. Compiled into a static archive and linked into every
// target by the top-level CMakeLists when building with GCC < 9; the
// linker only pulls the member in when the symbol is actually undefined,
// so linking it unconditionally is harmless on toolchains that don't
// need it.
#include <new>

namespace std {
void __throw_bad_array_new_length()
{
    throw bad_array_new_length();
}
} // namespace std
