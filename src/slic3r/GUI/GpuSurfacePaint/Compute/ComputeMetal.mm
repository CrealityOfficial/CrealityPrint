#include "ComputeBackend.hpp"
#include "ComputeProgram.hpp"
#include "ComputeLifecycle.hpp"
#include "../Policy/MacPaintSupport.hpp"
#include "../Policy/PaintPrewarm.hpp"
#include "../Policy/MetalMemoryBudget.hpp"
#include "MetalKernels.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/PaintProfiling.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#include <unistd.h>
#include <OpenGL/OpenGL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace Slic3r::GUI::paint_compute {
namespace {
// The API is used on the owning render thread with its context current. Metal
// completion handlers own allocations only; they never touch GL or State.
struct Residency {
    std::atomic<uint64_t> used{0};
    uint64_t limit = 1ull << 30;
};
struct Allocation {
    id<MTLBuffer> buffer = nil;
    size_t bytes = 0;
    uint64_t physical_bytes = 0;
    std::shared_ptr<Residency> residency;
    ~Allocation() {
        if (bytes) surface_paint_host_memory().release(bytes, SurfacePaintHostMemoryKind::Scratch);
        if (physical_bytes) residency->used.fetch_sub(physical_bytes);
    }
};
struct Buffer {
    size_t size = 0;
    std::shared_ptr<Allocation> allocation;
    id<MTLCommandBuffer> writer = nil;
    id<MTLTexture> texture = nil;
    GLenum texture_format = 0;
    bool gl_dirty = false;
    bool display_setup = false;
};
struct Range { GLuint buffer = 0; size_t offset = 0, size = 0; };
struct Program {
    const kernels::Kernel* kernel = nullptr;
    id<MTLComputePipelineState> pipeline = nil;
    std::vector<uint32_t> values;
};
struct Fence { id<MTLCommandBuffer> command = nil; GLsync gl = nullptr; };
struct PaintPipelines {
    id<MTLComputePipelineState> clear_pipeline = nil;
    std::array<id<MTLComputePipelineState>, 4> pipelines{};
};
struct State : PaintPipelines {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLCommandBuffer> command = nil, submitted = nil;
    std::vector<std::shared_ptr<Allocation>> retained;
    std::unordered_map<GLuint, Buffer> buffers;
    Buffer dummy;
    std::unordered_map<GLuint, GLuint> textures;
    std::unordered_map<GLuint, Program> programs;
    std::unordered_map<GLsync, std::unique_ptr<Fence>> fences;
    std::array<Range, 14> ranges{};
    const void* owner = nullptr;
    GLuint generic = 0, indirect = 0, program = 0;
    GLenum error = GL_NO_ERROR;
    bool probed = false, supported = false;
    uint64_t preference_probe_device = 0;
    MacPaintIssue issue = MacPaintIssue::Unknown;
    std::shared_ptr<Residency> residency = std::make_shared<Residency>();
};
// Context keys are removed when the last paint resource is released. No global
// GPU resource cache may lend a buffer/program to a different render context.
thread_local std::unordered_map<void*, std::unique_ptr<State>> contexts;
// Program names never alias a retired context when CGL reuses its address.
thread_local GLuint next_program = 0x80000000u;
State& state() {
    void* key = CGLGetCurrentContext();
    auto& ptr = contexts[key];
    if (!ptr) ptr = std::make_unique<State>();
    return *ptr;
}
void error(GLenum value) { if (state().error == GL_NO_ERROR) state().error = value; }
bool done(id<MTLCommandBuffer> command) {
    return command == nil || command.status == MTLCommandBufferStatusCompleted;
}
MacPaintIssue platform_issue() {
    // On older Macs an app update alone cannot meet the OS requirement.
    if (@available(macOS 15.0, *)) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
        return MacPaintIssue::None;
#else
        return MacPaintIssue::BuildSdk;
#endif
    }
    return MacPaintIssue::SystemVersion;
}
MTLCompileOptions* paint_compile_options() {
    MTLCompileOptions* options = [MTLCompileOptions new];
    // Divergent GLSL memoryBarrierBuffer is a device fence, not a
    // collective threadgroup barrier. MSL 3.2 supplies that exact primitive.
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
    if (@available(macOS 15.0, *)) options.languageVersion = MTLLanguageVersion3_2;
#endif
    options.fastMathEnabled = NO;
    return options;
}

// Exercise the same MSL features and highest argument slots as the paint kernels.
// A successful probe does not admit the full backend or allocate paint resources.
MacPaintIssue probe_paint_features(id<MTLDevice> device) {
    static constexpr char source[] = R"MSL(#include <metal_stdlib>
#include <metal_atomic>
using namespace metal;
kernel void paint_probe(coherent device atomic_uint* sum [[buffer(13)]],
                        constant uint& count [[buffer(25)]],
                        constant uint& bias [[buffer(30)]],
                        texture_buffer<uint> values [[texture(4)]],
                        uint i [[thread_position_in_grid]])
{
    if (i < count) {
        uint value = values.read(i).x;
        atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
        atomic_fetch_add_explicit(sum, value + bias, memory_order_relaxed);
    }
})MSL";
    NSError* failure = nil;
    auto reject = [&](MacPaintIssue issue) {
        BOOST_LOG_TRIVIAL(warning) << "phase=gpu_paint_metal_probe reason=" << mac_paint_issue_code(issue)
            << " detail=" << (failure.localizedDescription.UTF8String ?: "-");
        return issue;
    };
    id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                                  options:paint_compile_options() error:&failure];
    if (!library) return reject(MacPaintIssue::ShaderLibrary);
    id<MTLFunction> function = [library newFunctionWithName:@"paint_probe"];
    if (!function) return reject(MacPaintIssue::ShaderFunction);
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&failure];
    if (!pipeline) return reject(MacPaintIssue::Pipeline);
    if (pipeline.maxTotalThreadsPerThreadgroup < 64) return reject(MacPaintIssue::WorkgroupSize);
    return MacPaintIssue::None;
}

template<class Reject>
bool compile_pipelines(id<MTLDevice> device, PaintPipelines& s, const Reject& reject) {
    MTLCompileOptions* options = paint_compile_options();
    for (size_t i = 0; i < s.pipelines.size(); ++i) {
        NSError* failure = nil;
        const auto& kernel = kernels::all[i];
        id<MTLLibrary> library = [device newLibraryWithSource:
            [NSString stringWithUTF8String:kernel.source] options:options error:&failure];
        if (!library) return reject(MacPaintIssue::ShaderLibrary, kernel.name, failure);
        id<MTLFunction> function = [library newFunctionWithName:@"main0"];
        if (!function) return reject(MacPaintIssue::ShaderFunction, kernel.name);
        s.pipelines[i] = [device newComputePipelineStateWithFunction:function error:&failure];
        if (!s.pipelines[i]) return reject(MacPaintIssue::Pipeline, kernel.name, failure);
        if (s.pipelines[i].maxTotalThreadsPerThreadgroup < 64)
            return reject(MacPaintIssue::WorkgroupSize, kernel.name);
    }
    const char* clear_source = "#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void clear_words(device uint* dst [[buffer(0)]], constant uint4& p [[buffer(1)]],"
        " uint i [[thread_position_in_grid]]) { if(i<p.y) dst[p.x+i]=p.z; }";
    NSError* failure = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:clear_source]
        options:options error:&failure];
    id<MTLFunction> clear = [library newFunctionWithName:@"clear_words"];
    if (clear) s.clear_pipeline = [device newComputePipelineStateWithFunction:clear error:&failure];
    if (!s.clear_pipeline) return reject(MacPaintIssue::ClearPipeline, "clear_words", failure);
    return true;
}

bool ensure_device() {
    if (!CGLGetCurrentContext() || !glGetString || !glGetString(GL_VERSION)) return false;
    auto& s = state();
    if (s.probed) return s.supported;
    s.probed = true;
    const auto reject = [&](MacPaintIssue issue, const char* shader = nullptr, NSError* error = nil) {
        s.issue = issue;
        const char* detail = error.localizedDescription.UTF8String;
        const auto os = NSProcessInfo.processInfo.operatingSystemVersion;
        BOOST_LOG_TRIVIAL(warning) << "phase=gpu_paint_metal_capability supported=0 reason="
            << mac_paint_issue_code(issue) << " sdk=" << __MAC_OS_X_VERSION_MAX_ALLOWED
            << " macos=" << os.majorVersion << '.' << os.minorVersion << '.' << os.patchVersion
            << " shader=" << (shader ? shader : "-") << " detail=" << (detail ? detail : "-");
        if (shader) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_metal_compile result=rejected shader=" << shader
                    << " reason=" << (detail ? detail : mac_paint_issue_code(issue));
            });
        }
        return false;
    };
    if (const auto issue = platform_issue(); issue != MacPaintIssue::None) return reject(issue);
    @autoreleasepool {
        s.device = MTLCreateSystemDefaultDevice();
        if (!s.device) return reject(MacPaintIssue::NoDevice);
        s.queue = [s.device newCommandQueue];
        if (!s.queue) return reject(MacPaintIssue::CommandQueue);
        if (!GLAD_GL_VERSION_3_2) return reject(MacPaintIssue::OpenGLVersion);
        if (!compile_pipelines(s.device, s, reject)) return false;
        if (s.device.maxBufferLength < (1u << 20)) return reject(MacPaintIssue::BufferLength);
        s.issue = MacPaintIssue::None;
        s.supported = true;
    }
    return s.supported;
}
std::shared_ptr<Allocation> allocate(size_t bytes, bool mirror = true) {
    if (!ensure_device() || bytes == 0 || bytes > state().device.maxBufferLength) {
        error(GL_OUT_OF_MEMORY); return {};
    }
    // A later R32Uint texture-buffer view needs an aligned row. Keep logical
    // buffer/texture lengths unchanged and charge the real padded allocation.
    const size_t alignment = std::max<size_t>(1, [state().device
        minimumTextureBufferAlignmentForPixelFormat:MTLPixelFormatR32Uint]);
    const size_t padding = (alignment - bytes % alignment) % alignment;
    if (padding > state().device.maxBufferLength - bytes) { error(GL_OUT_OF_MEMORY); return {}; }
    const size_t allocated_bytes = bytes + padding;
    try {
        auto a = std::make_shared<Allocation>();
        // Mirrored buffers charge logical GL bytes plus padded Metal bytes.
        // Staging has only Metal bytes; retirement stays charged after delete.
        a->residency = state().residency;
        const uint64_t charge = uint64_t(allocated_bytes) + (mirror ? bytes : 0u);
        const uint64_t used = a->residency->used.load();
        if (used > a->residency->limit || charge > a->residency->limit - used) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_metal_allocate result=rejected reason=physical_budget"
                    << " requested_bytes=" << bytes << " mirror=" << mirror
                    << " charge_bytes=" << charge << " used_bytes=" << used
                    << " limit_bytes=" << a->residency->limit;
            });
            error(GL_OUT_OF_MEMORY); return {};
        }
        a->residency->used.fetch_add(charge);
        a->physical_bytes = charge;
        surface_paint_host_memory().acquire(allocated_bytes, SurfacePaintHostMemoryKind::Scratch);
        a->bytes = allocated_bytes;
        a->buffer = [state().device newBufferWithLength:allocated_bytes options:MTLResourceStorageModeShared];
        if (!a->buffer) { error(GL_OUT_OF_MEMORY); return {}; }
        return a;
    } catch (const std::bad_alloc&) { error(GL_OUT_OF_MEMORY); return {}; }
}
id<MTLCommandBuffer> command() {
    auto& s = state();
    if (!s.command && ensure_device()) s.command = [s.queue commandBuffer];
    if (!s.command) error(GL_OUT_OF_MEMORY);
    return s.command;
}
void retain(const std::shared_ptr<Allocation>& a) { state().retained.push_back(a); }
void submit_state(State& s) {
    if (!s.command) return;
    // The ledger lease must live as long as Metal's retained buffer, including
    // cancellation/deletion before completion. Captures never access GL state.
    auto owners = std::make_shared<std::vector<std::shared_ptr<Allocation>>>(std::move(s.retained));
    [s.command addCompletedHandler:^(id<MTLCommandBuffer>) { (void)owners; }];
    [s.command commit];
    s.submitted = s.command;
    s.command = nil;
    s.retained.clear();
}
void submit() { submit_state(state()); }
GLuint bound(GLenum target) {
    if (target == GL_SHADER_STORAGE_BUFFER) return state().generic;
    if (target == GL_DISPATCH_INDIRECT_BUFFER) return state().indirect;
    GLint name = 0;
    GLenum query = target == GL_ARRAY_BUFFER ? GL_ARRAY_BUFFER_BINDING :
        target == GL_ELEMENT_ARRAY_BUFFER ? GL_ELEMENT_ARRAY_BUFFER_BINDING :
        target == GL_TEXTURE_BUFFER ? GL_TEXTURE_BUFFER_BINDING : target;
    glGetIntegerv(query, &name); // COPY_READ/WRITE binding enums equal target.
    return GLuint(name);
}
struct BufferScope {
    GLint previous = 0;
    explicit BufferScope(GLuint name) {
        glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &previous);
        glBindBuffer(GL_COPY_WRITE_BUFFER, name);
    }
    ~BufferScope() { glBindBuffer(GL_COPY_WRITE_BUFFER, GLuint(previous)); }
};
Buffer* find_buffer(GLuint name) {
    auto& buffers = state().buffers;
    auto it = buffers.find(name);
    if (it == buffers.end()) {
        if (!name || !glIsBuffer(name)) { error(GL_INVALID_OPERATION); return nullptr; }
        BufferScope scope(name);
        GLint64 size = 0;
        glGetBufferParameteri64v(GL_COPY_WRITE_BUFFER, GL_BUFFER_SIZE, &size);
        if (size <= 0) { error(GL_INVALID_OPERATION); return nullptr; }
        it = buffers.emplace(name, Buffer{}).first;
        it->second.size = size_t(size);
    }
    return &it->second;
}
Buffer* metal_buffer(GLuint name) {
    Buffer* b = find_buffer(name);
    if (!b) return nullptr;
    if (!b->allocation) {
        auto a = allocate(b->size);
        if (!a) return nullptr;
        BufferScope scope(name);
        // One-time import of a CPU/GL-authored input, never a working frontier
        // or a GPU-produced Page. Subsequent commands stay on the Metal queue.
        glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, GLsizeiptr(b->size), a->buffer.contents);
        const GLenum e = glGetError();
        if (e != GL_NO_ERROR) { error(e); return nullptr; }
        b->allocation = std::move(a);
    }
    return b;
}
bool range(const Buffer* b, GLintptr offset, GLsizeiptr bytes) {
    if (!b || offset < 0 || bytes < 0 || size_t(offset) > b->size || size_t(bytes) > b->size - size_t(offset)) {
        error(GL_INVALID_VALUE); return false;
    }
    return true;
}
void written(Buffer& b) {
    b.writer = state().command; b.gl_dirty = true; b.texture = nil; b.display_setup = false;
}
bool sync_gl(GLuint name) {
    Buffer* b = find_buffer(name);
    if (!b) return false;
    if (!b->gl_dirty) return true;
    if (!done(b->writer) && b->display_setup) {
        // Cold archive directory construction is an immediate display API in
        // the existing renderer, with no outer READY poll. Complete that setup
        // before exposing its GL mirror. Stroke/frontier writers never take
        // this path: those must already have passed their publication fence.
        submit();
        [b->writer waitUntilCompleted];
    }
    if (!done(b->writer)) { error(GL_INVALID_OPERATION); return false; }
    BufferScope scope(name);
    // Shared Metal storage is already CPU-visible after completion. This is a
    // display upload, not an authority reconstruction or a GPU wait.
    glBufferSubData(GL_COPY_WRITE_BUFFER, 0, GLsizeiptr(b->size), b->allocation->buffer.contents);
    const GLenum e = glGetError();
    if (e != GL_NO_ERROR) { error(e); return false; }
    b->gl_dirty = false;
    return true;
}
Program* program(GLuint name) {
    auto it = state().programs.find(name);
    return it == state().programs.end() ? nullptr : &it->second;
}
Buffer* dummy_buffer() {
    auto& b = state().dummy;
    if (!b.allocation) {
        b.allocation = allocate(256, false);
        if (!b.allocation) return nullptr;
        b.size = 256;
        b.texture_format = GL_R32UI;
        std::memset(b.allocation->buffer.contents, 0, b.size);
    }
    return &b;
}
}

void register_context_owner(const void* owner) {
    if (owner && CGLGetCurrentContext()) state().owner = owner;
}
void context_destroyed(const void* owner) {
    if (!owner) return;
    for (auto it = contexts.begin(); it != contexts.end();) {
        if (it->second->owner != owner) { ++it; continue; }
        // GL names/fences have already died with the actual GL context. Metal
        // retains in-flight allocations independently until command completion.
        submit_state(*it->second);
        it = contexts.erase(it);
    }
}
// The compiler can crash or hang inside a driver. Only the helper process
// touches Metal here. Normal admission still owns its context and pipelines.
int run_metal_prewarm() {
    @autoreleasepool {
        if (platform_issue() != MacPaintIssue::None) return 1;
        alarm(30);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || device.maxBufferLength < (1u << 20)) return 1;
        PaintPipelines temporary;
        const auto reject = [](MacPaintIssue issue, const char* name, NSError* error = nil) {
            NSLog(@"gpu_paint_metal_prewarm failed shader=%s reason=%s error=%@",
                  name, mac_paint_issue_code(issue), error);
            return false;
        };
        const auto start = NSProcessInfo.processInfo.systemUptime;
        if (!compile_pipelines(device, temporary, reject)) return 1;
        NSLog(@"gpu_paint_metal_prewarm ready ms=%.2f",
              (NSProcessInfo.processInfo.systemUptime - start) * 1000.);
        return 0;
    }
}

void prewarm_metal_pipelines() {
    if (platform_issue() != MacPaintIssue::None) return;
    @autoreleasepool {
        NSBundle* app = NSBundle.mainBundle;
        NSFileManager* files = NSFileManager.defaultManager;
        NSURL* cache = [files URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
        if (!cache || !app.executableURL) return;
        NSString* key = [NSString stringWithFormat:@"CrealityPrint-metal-%@-%@-%@.failed",
            [app objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
            [app objectForInfoDictionaryKey:@"CFBundleVersion"],
            NSProcessInfo.processInfo.operatingSystemVersionString];
        NSURL* marker = [cache URLByAppendingPathComponent:key];
        if ([files fileExistsAtPath:marker.path] || !paint_prewarm.begin()) return;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            @autoreleasepool {
                NSTask* task = [NSTask new];
                task.executableURL = app.executableURL;
                task.arguments = @[@"--prewarm-metal-paint"];
                task.qualityOfService = NSQualityOfServiceUtility;
                void (^complete)(bool, int) = ^(bool success, int status) {
                    if (!paint_prewarm.finish(success)) return;
                    if (!success) {
                        [NSData.data writeToURL:marker atomically:YES];
                        NSLog(@"gpu_paint_metal_prewarm fallback=cpu status=%d", status);
                    }
                    dispatch_async(dispatch_get_main_queue(), ^{ CFRunLoopWakeUp(CFRunLoopGetMain()); });
                };
                task.terminationHandler = ^(NSTask* finished) {
                    complete(finished.terminationReason == NSTaskTerminationReasonExit &&
                             finished.terminationStatus == 0, finished.terminationStatus);
                };
                NSError* error = nil;
                if (![task launchAndReturnError:&error]) {
                    NSLog(@"gpu_paint_metal_prewarm launch failed %@", error);
                    complete(true, 0);
                    return;
                }
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC),
                               dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                    if (task.running) {
                        complete(false, 124);
                        [task terminate];
                    }
                });
            }
        });
    }
}

bool available() { return ensure_device(); }
bool platform_supported() { return platform_issue() == MacPaintIssue::None; }
MacPaintIssue metal_preference_issue() {
    auto* context = CGLGetCurrentContext();
    if (!context || !glGetString || !glGetString(GL_VERSION)) return MacPaintIssue::NoContext;
    // Reuse real admission failures, including shader and pipeline errors.
    const auto it = contexts.find(context);
    if (it != contexts.end() && it->second->probed) return it->second->issue;
    if (const auto issue = platform_issue(); issue != MacPaintIssue::None) return issue;
    if (!GLAD_GL_VERSION_3_2) return MacPaintIssue::OpenGLVersion;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return MacPaintIssue::NoDevice;
        if (device.maxBufferLength < (1u << 20)) return MacPaintIssue::BufferLength;
        // Only cache success on a registered context. Retry transient compiler failures.
        State* owner = it != contexts.end() && it->second->owner ? it->second.get() : nullptr;
        const uint64_t device_id = device.registryID;
        if (owner && device_id && owner->preference_probe_device == device_id) return MacPaintIssue::None;
        const auto issue = probe_paint_features(device);
        if (owner && issue == MacPaintIssue::None) owner->preference_probe_device = device_id;
        return issue;
    }
}
const char* backend_name() { return "metal"; }
void set_physical_memory_limit(uint64_t bytes) { state().residency->limit = bytes; }
MetalMemorySnapshot metal_memory_snapshot() {
    MetalMemorySnapshot snapshot;
    if (!CGLGetCurrentContext()) return snapshot;
    const auto& s = state();
    snapshot.used = s.residency->used.load();
    snapshot.limit = s.residency->limit;
    if (@available(macOS 10.15, *)) {
        if (s.supported && s.device.hasUnifiedMemory) {
            snapshot.working_set = s.device.recommendedMaxWorkingSetSize;
            snapshot.allocated = s.device.currentAllocatedSize;
        }
    }
    return snapshot;
}
uint64_t unified_memory_headroom() {
    if (!CGLGetCurrentContext()) return 0;
    const auto& s = state();
    if (@available(macOS 10.15, *)) {
        if (s.supported && s.device.hasUnifiedMemory) {
            // Includes padded Metal allocations, GL mirrors and in-flight
            // leases. This is a policy ceiling, not a VRAM measurement.
            const auto& ledger = *s.residency;
            const auto used = ledger.used.load();
            return used < ledger.limit ? ledger.limit - used : 0;
        }
    }
    return 0;
}
GLenum GetError() {
    auto& s = state();
    if (s.error != GL_NO_ERROR) { const GLenum e = s.error; s.error = GL_NO_ERROR; return e; }
    return glGetError();
}
void BindBuffer(GLenum target, GLuint buffer) {
    if (target == GL_SHADER_STORAGE_BUFFER) state().generic = buffer;
    else if (target == GL_DISPATCH_INDIRECT_BUFFER) state().indirect = buffer;
    else glBindBuffer(target, buffer);
}
void BufferData(GLenum target, GLsizeiptr bytes, const void* data, GLenum usage) {
    const GLuint name = bound(target);
    if (!name || bytes < 0) { error(GL_INVALID_VALUE); return; }
    auto& s = state();
    const auto it = s.buffers.find(name);
    const bool mirrored = target == GL_SHADER_STORAGE_BUFFER || target == GL_DISPATCH_INDIRECT_BUFFER ||
        (it != s.buffers.end() && it->second.allocation);
    std::shared_ptr<Allocation> a;
    if (mirrored && bytes) {
        a = allocate(size_t(bytes));
        if (!a) return; // Preserve the previous buffer on admission failure.
        if (data) std::memcpy(a->buffer.contents, data, size_t(bytes));
    }
    BufferScope scope(name);
    glBufferData(GL_COPY_WRITE_BUFFER, bytes, data, usage);
    const GLenum e = glGetError();
    if (e != GL_NO_ERROR) { error(e); return; }
    Buffer replacement;
    replacement.size = size_t(bytes);
    replacement.allocation = std::move(a);
    s.buffers[name] = std::move(replacement);
}
void BufferSubData(GLenum target, GLintptr offset, GLsizeiptr bytes, const void* data) {
    const GLuint name = bound(target);
    Buffer* b = find_buffer(name);
    if (!range(b, offset, bytes) || !bytes) return;
    if (!data) { error(GL_INVALID_VALUE); return; }
    if (b->allocation) {
        // A CPU-authored display patch is immediately visible to GL, just as
        // on the GL backend. The queued Metal copy must not hide that frame.
        // Earlier GPU-authored data may be imported only after completion.
        bool gl_current = !b->gl_dirty;
        if (!gl_current && (done(b->writer) || b->display_setup)) gl_current = sync_gl(name);
        // Every encoded reader and writer retains its Allocation through
        // command completion. Only the render thread can add a new reader.
        // A fresh/idle shared buffer therefore needs no second full-size copy.
        if (gl_current && done(b->writer) && b->allocation.use_count() == 1) {
            std::memcpy(static_cast<uint8_t*>(b->allocation->buffer.contents) + offset, data, size_t(bytes));
            b->gl_dirty = true; // A failed mirror patch still needs a full sync.
        } else {
            // Order this patch after all queued reads (including history views).
            auto staging = allocate(size_t(bytes), false);
            if (!staging || !command()) return;
            std::memcpy(staging->buffer.contents, data, size_t(bytes));
            auto blit = [state().command blitCommandEncoder];
            [blit copyFromBuffer:staging->buffer sourceOffset:0 toBuffer:b->allocation->buffer
                destinationOffset:size_t(offset) size:size_t(bytes)];
            [blit endEncoding];
            retain(staging); retain(b->allocation); written(*b);
        }
        if (gl_current) {
            BufferScope scope(name);
            glBufferSubData(GL_COPY_WRITE_BUFFER, offset, bytes, data);
            const GLenum e = glGetError();
            if (e != GL_NO_ERROR) error(e);
            else b->gl_dirty = false;
        }
    } else {
        BufferScope scope(name);
        glBufferSubData(GL_COPY_WRITE_BUFFER, offset, bytes, data);
    }
}
void GetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr bytes, void* data) {
    Buffer* b = find_buffer(bound(target));
    if (!range(b, offset, bytes) || !bytes) return;
    if (!data) { error(GL_INVALID_VALUE); return; }
    if (b->allocation) {
        // Explicit legacy readback API may block; the production async Page
        // path reaches here only AFTER its zero-timeout fence has completed.
        submit();
        if (b->writer && !done(b->writer)) [b->writer waitUntilCompleted];
        if (!done(b->writer)) { error(GL_INVALID_OPERATION); return; }
        std::memcpy(data, static_cast<const uint8_t*>(b->allocation->buffer.contents) + offset, size_t(bytes));
    } else {
        BufferScope scope(bound(target));
        glGetBufferSubData(GL_COPY_WRITE_BUFFER, offset, bytes, data);
    }
}
void CopyBufferSubData(GLenum read, GLenum write, GLintptr ro, GLintptr wo, GLsizeiptr bytes) {
    const GLuint source = bound(read), destination = bound(write);
    Buffer *src = metal_buffer(source), *dst = metal_buffer(destination);
    if (!range(src, ro, bytes) || !range(dst, wo, bytes) || !bytes) return;
    if (source == destination && size_t(ro) < size_t(wo) + size_t(bytes) && size_t(wo) < size_t(ro) + size_t(bytes)) {
        error(GL_INVALID_VALUE); return;
    }
    if ((ro | wo | bytes) & 3) { error(GL_INVALID_VALUE); return; }
    if (!command()) return;
    auto blit = [state().command blitCommandEncoder];
    [blit copyFromBuffer:src->allocation->buffer sourceOffset:size_t(ro)
        toBuffer:dst->allocation->buffer destinationOffset:size_t(wo) size:size_t(bytes)];
    [blit endEncoding];
    retain(src->allocation); retain(dst->allocation); written(*dst);
}
void ClearBufferSubData(GLenum target, GLenum internalformat, GLintptr offset, GLsizeiptr bytes,
    GLenum format, GLenum type, const void* data) {
    Buffer* b = metal_buffer(bound(target));
    if (!range(b, offset, bytes) || !bytes) return;
    if (internalformat != GL_R32UI || format != GL_RED_INTEGER || type != GL_UNSIGNED_INT ||
        ((offset | bytes) & 3) || size_t(bytes) / 4 > UINT32_MAX || size_t(offset) / 4 > UINT32_MAX) {
        error(GL_INVALID_VALUE); return;
    }
    if (!command()) return;
    const uint32_t params[4] = {uint32_t(offset / 4), uint32_t(bytes / 4), data ? *static_cast<const uint32_t*>(data) : 0u, 0u};
    auto encoder = [state().command computeCommandEncoder];
    [encoder setComputePipelineState:state().clear_pipeline];
    [encoder setBuffer:b->allocation->buffer offset:0 atIndex:0];
    [encoder setBytes:params length:sizeof(params) atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake((params[1] + uint64_t(63)) / 64, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];
    retain(b->allocation); written(*b);
}
void ClearBufferData(GLenum target, GLenum internalformat, GLenum format, GLenum type, const void* data) {
    Buffer* b = find_buffer(bound(target));
    if (b) ClearBufferSubData(target, internalformat, 0, GLsizeiptr(b->size), format, type, data);
}
void DeleteBuffers(GLsizei count, const GLuint* buffers) {
    auto& s = state();
    for (GLsizei i = 0; i < count; ++i) {
        s.buffers.erase(buffers[i]);
        if (s.generic == buffers[i]) s.generic = 0;
        if (s.indirect == buffers[i]) s.indirect = 0;
        for (auto& r : s.ranges) if (r.buffer == buffers[i]) r = {};
        for (auto& t : s.textures) if (t.second == buffers[i]) t.second = 0;
    }
    glDeleteBuffers(count, buffers);
    submit(); // Cancelled work still completes and releases its own leases.
}
void BindBufferRange(GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr bytes) {
    if (target != GL_SHADER_STORAGE_BUFFER) { glBindBufferRange(target, index, buffer, offset, bytes); return; }
    if (index >= state().ranges.size() || offset < 0 || bytes < 0 || (offset & 255)) { error(GL_INVALID_VALUE); return; }
    state().ranges[index] = {buffer, size_t(offset), size_t(bytes)};
    state().generic = buffer;
}
void BindBufferBase(GLenum target, GLuint index, GLuint buffer) {
    if (target != GL_SHADER_STORAGE_BUFFER) { glBindBufferBase(target, index, buffer); return; }
    if (index >= state().ranges.size()) { error(GL_INVALID_VALUE); return; }
    state().ranges[index] = {buffer, 0, 0};
    state().generic = buffer;
}
void GetBufferParameteri64v(GLenum target, GLenum pname, GLint64* value) {
    if (target == GL_SHADER_STORAGE_BUFFER || target == GL_DISPATCH_INDIRECT_BUFFER) {
        Buffer* b = find_buffer(bound(target));
        if (!b || pname != GL_BUFFER_SIZE) { error(GL_INVALID_ENUM); return; }
        *value = GLint64(b->size);
    } else glGetBufferParameteri64v(target, pname, value);
}
void GetBufferParameteriv(GLenum target, GLenum pname, GLint* value) {
    if (target == GL_SHADER_STORAGE_BUFFER || target == GL_DISPATCH_INDIRECT_BUFFER) {
        GLint64 result = 0; GetBufferParameteri64v(target, pname, &result); *value = GLint(result);
    } else glGetBufferParameteriv(target, pname, value);
}
void GetIntegerv(GLenum pname, GLint* value) {
    auto& s = state();
    switch (pname) {
    case GL_SHADER_STORAGE_BUFFER_BINDING: *value = GLint(s.generic); return;
    case GL_DISPATCH_INDIRECT_BUFFER_BINDING: *value = GLint(s.indirect); return;
    case GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS:
    case GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS: *value = 14; return;
    case GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT: *value = 256; return;
    case GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS: *value = 64; return;
    case GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS: *value = 5; return;
    case GL_CURRENT_PROGRAM: if (s.program) { *value = GLint(s.program); return; } break;
    default: break;
    }
    glGetIntegerv(pname, value);
}
void GetInteger64v(GLenum pname, GLint64* value) {
    if (pname == GL_MAX_SHADER_STORAGE_BLOCK_SIZE) {
        *value = ensure_device() ? GLint64(std::min<uint64_t>(state().device.maxBufferLength, INT32_MAX)) : 0;
    } else glGetInteger64v(pname, value);
}
void GetIntegeri_v(GLenum pname, GLuint index, GLint* value) {
    if (pname == GL_MAX_COMPUTE_WORK_GROUP_COUNT && index < 3) { *value = 65535; return; }
    if (pname == GL_MAX_COMPUTE_WORK_GROUP_SIZE && index < 3) { *value = index ? 1 : 64; return; }
    if (pname == GL_SHADER_STORAGE_BUFFER_BINDING && index < state().ranges.size()) {
        *value = GLint(state().ranges[index].buffer); return;
    }
    glGetIntegeri_v(pname, index, value);
}
void GetInteger64i_v(GLenum pname, GLuint index, GLint64* value) {
    if (index < state().ranges.size()) {
        const auto& r = state().ranges[index];
        if (pname == GL_SHADER_STORAGE_BUFFER_START) { *value = GLint64(r.offset); return; }
        if (pname == GL_SHADER_STORAGE_BUFFER_SIZE) { *value = GLint64(r.size); return; }
    }
    glGetInteger64i_v(pname, index, value);
}
void UseProgram(GLuint name) {
    if (program(name)) { state().program = name; glUseProgram(0); }
    else { state().program = 0; glUseProgram(name); }
}
GLint GetUniformLocation(GLuint name, const GLchar* uniform) {
    if (auto* p = program(name)) {
        for (size_t i = 0; i < p->kernel->uniform_count; ++i)
            if (std::strcmp(uniform, p->kernel->uniforms[i].name) == 0) return GLint(i);
        return -1;
    }
    return glGetUniformLocation(name, uniform);
}
void GetUniformuiv(GLuint name, GLint location, GLuint* value) {
    if (auto* p = program(name)) {
        if (location < 0 || size_t(location) >= p->values.size()) { error(GL_INVALID_OPERATION); return; }
        *value = p->values[size_t(location)];
    } else glGetUniformuiv(name, location, value);
}
void Uniform1ui(GLint location, GLuint value) {
    if (auto* p = program(state().program)) {
        if (location == -1) return;
        if (location < 0 || size_t(location) >= p->values.size()) { error(GL_INVALID_OPERATION); return; }
        p->values[size_t(location)] = value;
    } else glUniform1ui(location, value);
}
void Uniform1i(GLint location, GLint value) {
    if (program(state().program)) Uniform1ui(location, GLuint(value));
    else glUniform1i(location, value);
}
GLuint GetProgramResourceIndex(GLuint name, GLenum type, const GLchar* block) {
    if (auto* p = program(name)) {
        if (type != GL_SHADER_STORAGE_BLOCK) { error(GL_INVALID_ENUM); return GL_INVALID_INDEX; }
        for (size_t i = 0; i < p->kernel->binding_count; ++i)
            if (std::strcmp(p->kernel->bindings[i].name, block) == 0) return GLuint(i);
        return GL_INVALID_INDEX;
    }
    return glGetProgramResourceIndex(name, type, block);
}
void GetProgramResourceiv(GLuint name, GLenum type, GLuint index, GLsizei count,
    const GLenum* properties, GLsizei capacity, GLsizei* length, GLint* values) {
    if (auto* p = program(name)) {
        if (type != GL_SHADER_STORAGE_BLOCK || index >= p->kernel->binding_count || count < 0 || capacity < count) {
            error(GL_INVALID_VALUE); return;
        }
        for (GLsizei i = 0; i < count; ++i) {
            if (properties[i] != GL_BUFFER_DATA_SIZE) { error(GL_INVALID_ENUM); return; }
            values[i] = GLint(p->kernel->bindings[index].minimum_bytes);
        }
        if (length) *length = count;
    } else glGetProgramResourceiv(name, type, index, count, properties, capacity, length, values);
}
namespace {
// Encode each dispatch in a separate encoder. Metal's tracked resources and
// one serial command queue provide the inter-dispatch memory dependencies.
void dispatch(GLuint x, GLuint y, GLuint z, GLintptr indirect_offset) {
    auto& s = state();
    auto* p = program(s.program);
    if (!p || !command()) { error(GL_INVALID_OPERATION); return; }
    if (x > 65535 || y > 65535 || z > 65535) { error(GL_INVALID_VALUE); return; }
    std::array<Buffer*, 14> storage{};
    std::array<uint32_t, 31> sizes{};
    std::array<Buffer*, 5> textures{};
    std::array<uint8_t, 256> uniforms{};
    if (p->kernel->uniform_bytes > uniforms.size()) { error(GL_INVALID_OPERATION); return; }
    for (size_t i = 0; i < p->kernel->binding_count; ++i) {
        const auto& binding = p->kernel->bindings[i];
        const auto& r = s.ranges[binding.slot];
        // OpenGL permits inactive runtime-array bindings to be zero. Metal
        // validation requires a bound resource even on an untaken branch.
        // A zero array length is retained in SPIRV-Cross's size constants.
        auto* b = r.buffer ? metal_buffer(r.buffer) : dummy_buffer();
        if (!b || r.offset > b->size) { error(GL_INVALID_OPERATION); return; }
        const size_t bytes = r.buffer ? (r.size ? r.size : b->size - r.offset) : 0;
        if ((r.buffer && bytes < binding.minimum_bytes) || bytes > b->size - r.offset || bytes > UINT32_MAX) {
            error(GL_INVALID_OPERATION); return;
        }
        storage[binding.slot] = b;
        sizes[binding.slot] = uint32_t(bytes);
    }
    GLint active = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    for (size_t i = 0; i < p->kernel->uniform_count; ++i) {
        const auto& u = p->kernel->uniforms[i];
        if (u.offset >= 0) {
            std::memcpy(uniforms.data() + u.offset, &p->values[i], 4);
        } else {
            glActiveTexture(GL_TEXTURE0 + p->values[i]);
            GLint texture = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_BUFFER, &texture);
            glActiveTexture(GLenum(active));
            auto it = s.textures.find(GLuint(texture));
            auto* b = it == s.textures.end() || !it->second ? dummy_buffer() : metal_buffer(it->second);
            if (!b) return;
            if (!b->texture) {
                // All production compute TBOs use R32UI. Rendering TBOs retain
                // their original GL formats; no reinterpretation of geometry.
                if (b->texture_format != GL_R32UI || (b->size & 3)) { error(GL_INVALID_OPERATION); return; }
                MTLTextureDescriptor* descriptor = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:
                    MTLPixelFormatR32Uint width:b->size / 4 resourceOptions:MTLResourceStorageModeShared
                    usage:MTLTextureUsageShaderRead];
                b->texture = [b->allocation->buffer newTextureWithDescriptor:descriptor offset:0 bytesPerRow:b->allocation->bytes];
                if (!b->texture) { error(GL_OUT_OF_MEMORY); return; }
            }
            textures[size_t(u.texture)] = b;
        }
    }
    Buffer* indirect = nullptr;
    if (indirect_offset >= 0) {
        indirect = metal_buffer(s.indirect);
        if (!range(indirect, indirect_offset, 12) || (indirect_offset & 3)) return;
    }
    auto encoder = [s.command computeCommandEncoder];
    if (!encoder) { error(GL_OUT_OF_MEMORY); return; }
    [encoder setComputePipelineState:p->pipeline];
    for (size_t i = 0; i < storage.size(); ++i) if (storage[i]) {
        [encoder setBuffer:storage[i]->allocation->buffer offset:s.ranges[i].offset atIndex:i];
        retain(storage[i]->allocation);
    }
    for (size_t i = 0; i < textures.size(); ++i) if (textures[i]) {
        [encoder setTexture:textures[i]->texture atIndex:i]; retain(textures[i]->allocation);
    }
    [encoder setBytes:sizes.data() length:sizeof(sizes) atIndex:25];
    [encoder setBytes:uniforms.data() length:p->kernel->uniform_bytes atIndex:30];
    if (indirect) {
        retain(indirect->allocation);
        [encoder dispatchThreadgroupsWithIndirectBuffer:indirect->allocation->buffer
            indirectBufferOffset:size_t(indirect_offset) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    } else if (x && y && z) {
        [encoder dispatchThreadgroups:MTLSizeMake(x, y, z) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
    [encoder endEncoding];
    for (size_t i = 0; i < p->kernel->binding_count; ++i) {
        const auto& binding = p->kernel->bindings[i];
        if (binding.writable) {
            written(*storage[binding.slot]);
            if (std::strstr(p->kernel->name, "persistent_hierarchy_work") != nullptr) {
                const GLint mode = GetUniformLocation(s.program, "u_mode");
                const uint32_t value = mode >= 0 ? p->values[size_t(mode)] : UINT32_MAX;
                storage[binding.slot]->display_setup = value == 12u || value == 13u;
            }
        }
    }
}
}
void DispatchCompute(GLuint x, GLuint y, GLuint z) { dispatch(x, y, z, -1); }
void DispatchComputeIndirect(GLintptr offset) {
    if (offset < 0) { error(GL_INVALID_VALUE); return; }
    dispatch(0, 0, 0, offset);
}
void MemoryBarrier(GLbitfield) {
    // Encoders are ended at every operation. Tracked resources on the same
    // command queue provide ordering without CPU waits or a global GPU stall.
}
GLsync FenceSync(GLenum condition, GLbitfield flags) {
    if (condition != GL_SYNC_GPU_COMMANDS_COMPLETE || flags) { error(GL_INVALID_VALUE); return nullptr; }
    submit();
    auto fence = std::make_unique<Fence>();
    fence->command = state().submitted;
    fence->gl = glFenceSync(condition, flags);
    if (!fence->gl) return nullptr;
    auto key = reinterpret_cast<GLsync>(fence.get());
    state().fences.emplace(key, std::move(fence));
    return key;
}
GLenum ClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    auto& s = state();
    auto it = s.fences.find(sync);
    if (it == s.fences.end()) return glClientWaitSync(sync, flags, timeout);
    auto& fence = *it->second;
    if (flags & GL_SYNC_FLUSH_COMMANDS_BIT) { submit(); glFlush(); }
    if (fence.command && fence.command.status == MTLCommandBufferStatusError) return GL_WAIT_FAILED;
    // Deliberately never turn a timeout into a Metal wait. Existing GUI polling
    // owns scheduling/deadlines and must remain responsive during cancellation.
    if (!done(fence.command)) return GL_TIMEOUT_EXPIRED;
    return glClientWaitSync(fence.gl, flags, timeout);
}
void DeleteSync(GLsync sync) {
    auto& fences = state().fences;
    auto it = fences.find(sync);
    if (it == fences.end()) { glDeleteSync(sync); return; }
    glDeleteSync(it->second->gl);
    fences.erase(it);
}
void Flush() { submit(); glFlush(); }
void TexBuffer(GLenum target, GLenum format, GLuint buffer) {
    GLint texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_BUFFER, &texture);
    if (target != GL_TEXTURE_BUFFER || !texture) { error(GL_INVALID_OPERATION); return; }
    glTexBuffer(target, format, buffer);
    state().textures[GLuint(texture)] = buffer;
    if (buffer) {
        auto* b = find_buffer(buffer);
        if (b) { b->texture_format = format; b->texture = nil; }
    }
}
void DeleteTextures(GLsizei count, const GLuint* textures) {
    for (GLsizei i = 0; i < count; ++i) state().textures.erase(textures[i]);
    glDeleteTextures(count, textures);
}
bool prepare_render() {
    GLint active = 0, units = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    // glActiveTexture addresses the combined unit range. The per-fragment
    // sampler count can be smaller than the parent hierarchy's unit index.
    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
    bool ready = true;
    for (GLint i = 0; i < units && ready; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        GLint texture = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_BUFFER, &texture);
        auto it = state().textures.find(GLuint(texture));
        if (it != state().textures.end() && it->second) ready = sync_gl(it->second);
    }
    glActiveTexture(GLenum(active));
    return ready;
}
template<class Draw>
static void draw_paint(Draw draw) {
    if (!prepare_render()) return;
    GLboolean mask[4]{};
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    if (mask[0] || mask[1] || mask[2] || mask[3]) return draw();
    GLint samples = 0;
    glGetIntegerv(GL_SAMPLES, &samples);
    if (samples <= 1) return draw();

    // On Apple Silicon, compiling the MSAA paint shader with all color
    // channels masked can fall back to a software pipeline which counts
    // discarded fragments as lookup failures. Keep the color output live
    // with a zero blend constant. Literal ZERO/ONE triggers the same issue.
    const GLboolean blend = glIsEnabled(GL_BLEND);
    GLint src_rgb, dst_rgb, src_alpha, dst_alpha, eq_rgb, eq_alpha;
    GLfloat color[4];
    glGetIntegerv(GL_BLEND_SRC_RGB, &src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &src_alpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dst_alpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &eq_rgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eq_alpha);
    glGetFloatv(GL_BLEND_COLOR, color);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendColor(0, 0, 0, 0);
    glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA);
    draw();
    glBlendFuncSeparate(src_rgb, dst_rgb, src_alpha, dst_alpha);
    glBlendColor(color[0], color[1], color[2], color[3]);
    glBlendEquationSeparate(eq_rgb, eq_alpha);
    if (!blend) glDisable(GL_BLEND);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
}
void DrawArrays(GLenum mode, GLint first, GLsizei count) {
    draw_paint([&] { glDrawArrays(mode, first, count); });
}
void DrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    draw_paint([&] { glDrawElements(mode, count, type, indices); });
}
void MultiDrawArrays(GLenum mode, const GLint* first, const GLsizei* count, GLsizei drawcount) {
    draw_paint([&] { glMultiDrawArrays(mode, first, count, drawcount); });
}
} // namespace Slic3r::GUI::paint_compute

namespace Slic3r::GUI {
bool GpuPaintComputeProgram::init_from_files(const std::string& name, const ShaderFilenames& files,
    std::initializer_list<std::string_view> defines) {
    using namespace paint_compute;
    if (m_id || !available()) return false;
    const bool diagnostic = name == "gpu_surface_paint_persistent_hierarchy_work_copy_birth_v1";
    if (defines.size() != (diagnostic ? 1u : 0u) ||
        (diagnostic && *defines.begin() != "GPU_PAINT_COPY_BIRTH_DIAGNOSTIC")) return false;
    const std::string source_name = diagnostic ? "gpu_surface_paint_persistent_hierarchy_work" : name;
    for (size_t i = 0; i < files.size(); ++i) {
        if (i == size_t(EShaderType::Compute)) {
            if (files[i] != "140/surface_paint/" + source_name + ".cs") return false;
        } else if (!files[i].empty()) return false;
    }
    auto& s = state();
    for (size_t i = 0; i < s.pipelines.size(); ++i) if (name == kernels::all[i].name) {
        Program p;
        p.kernel = &kernels::all[i]; p.pipeline = s.pipelines[i];
        for (size_t u = 0; u < p.kernel->uniform_count; ++u) p.values.push_back(p.kernel->uniforms[u].initial);
        if (next_program == UINT32_MAX) return false;
        m_id = next_program++;
        m_context = CGLGetCurrentContext();
        s.programs.emplace(m_id, std::move(p));
        return true;
    }
    return false;
}
GpuPaintComputeProgram::~GpuPaintComputeProgram() {
    using namespace paint_compute;
    auto it = contexts.find(m_context);
    if (it != contexts.end()) {
        auto& s = *it->second;
        s.programs.erase(m_id);
        if (s.program == m_id) s.program = 0;
        // Destruction follows the explicit GL resource lifecycle. Pending
        // commands retain their own allocations independently of this cache.
        if (s.programs.empty() && s.buffers.empty() && s.fences.empty() && !s.command && !s.owner)
            contexts.erase(it);
    }
}
} // namespace Slic3r::GUI
