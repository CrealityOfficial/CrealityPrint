#pragma once

namespace Slic3r::GUI::paint_compute {
// Called by the context owner on its render thread. The first call requires
// the native context current; the second follows actual context destruction
// and must not call GL. Never use pointer replacement as proof of destruction.
#ifdef __APPLE__
void register_context_owner(const void* owner);
void context_destroyed(const void* owner);
#else
inline void register_context_owner(const void*) {}
inline void context_destroyed(const void*) {}
#endif
}
