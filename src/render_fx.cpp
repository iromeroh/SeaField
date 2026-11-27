#include "render_fx.h"

#include "fauna.h"

#include "RE/N/NiAVObject.h"
#include "RE/P/PlayerCamera.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>

// Engine side (1.16.244, research/FINDINGS.md "Render graph"):
//   execute(pass, ctx, res): command list = *(*(*(ctx + 0x138) + 0x120) + 0x60) (Streamline proxy).
//   res[0] -> handle vector (0x20 per handle), res[1] -> registry (count +8, array +0x10 stride 0xd8, key +0xb8/+0xc0,
//   object +0xc8; ID3D12Resource = *(*(object + 0x58) + 0x38)). TemporalAA handles: slot 2 = scene 0x1f,
//   slot 6 = depth 0x29. At TemporalAA execute the graph has put both in 0xC0 (shader resource).
namespace
{
constexpr std::uint64_t kTaaVtableId = 497712;   // CreationRendererPrivate::TemporalAA_idTech7RenderPass
constexpr std::size_t kExecuteSlot = 7;
constexpr int kSceneSlot = 2;
constexpr int kDepthSlot = 6;
constexpr UINT kRing = 64;
constexpr UINT kFishConstants = 56;   // the water's 48 + fishParams + camOffset
constexpr UINT kFishSlots = 8;        // upload ring of fish instance buffers (frames in flight, generously)
constexpr UINT kFishVerts = 489;      // body 10 x 8 quads (480) + forked tail (6) + dorsal fin (3)
constexpr UINT kFishTable = 4;        // descriptors per fish draw: depth, fish, probes (SRV), results (UAV)
constexpr UINT kProbeLag = 4;         // probe results are read this many frames after they were drawn
constexpr UINT kNumConstants = 48;   // 12 float4, see the shader cbuffer   // descriptor ring (frames in flight x draws per frame, generously)
constexpr D3D12_RESOURCE_STATES kSceneState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

using Execute = void (*)(void* pass, void* ctx, void* res, void* spare);
Execute g_origTaa = nullptr;
Logger* g_logger = nullptr;
RenderFx::Config g_cfg;

struct Shared
{
    RenderFx::WaterView view;
    ULONGLONG tick = 0;
};
std::mutex g_paramMutex;
Shared g_params;

// ---------------------------------------------------------------------------------------------------------------
// guarded reads
bool readQ(const void* p, std::uint64_t& out)
{
    __try {
        out = *static_cast<const volatile std::uint64_t*>(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool readD(const void* p, std::uint32_t& out)
{
    __try {
        out = *static_cast<const volatile std::uint32_t*>(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::uint64_t q(std::uint64_t addr)
{
    std::uint64_t v = 0;
    return addr && readQ(reinterpret_cast<const void*>(addr), v) ? v : 0;
}

std::uint32_t d(std::uint64_t addr)
{
    std::uint32_t v = 0;
    return addr && readD(reinterpret_cast<const void*>(addr), v) ? v : 0;
}

// The ID3D12Resource behind one of the pass's handle slots, or null.
ID3D12Resource* passResource(void* res, int slot, std::uint64_t* keyOut)
{
    const std::uint64_t r = reinterpret_cast<std::uint64_t>(res);
    const std::uint64_t vec = q(r);
    const std::uint64_t handles = static_cast<std::int32_t>(d(vec + 8)) >= 0 ? q(vec + 0x10) : vec + 0x10;
    const std::uint64_t key = q(handles + 0x20ull * slot);
    const std::uint32_t key2 = d(handles + 0x20ull * slot + 8);
    const std::uint64_t reg = q(r + 8);
    const std::uint32_t count = d(reg + 8);
    const std::uint64_t arr = q(reg + 0x10);
    if (keyOut) {
        *keyOut = key;
    }
    for (std::uint32_t i = 0; key && i < count && i < 4096; ++i) {
        const std::uint64_t e = arr + 0xd8ull * i;
        if (q(e + 0xb8) == key && d(e + 0xc0) == key2) {
            return reinterpret_cast<ID3D12Resource*>(q(q(q(e + 0xc8) + 0x58) + 0x38));
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------------------------------------------
// Graphics state tracking on the command list (the engine may cache state; we put back everything we change).
constexpr int kMaxRootParams = 16;
constexpr int kMaxRootConstants = 64;

struct RootArg
{
    std::uint8_t kind = 0;   // 0 unset, 1 table, 2 cbv, 3 srv, 4 uav, 5 constants
    std::uint64_t value = 0;
    std::uint32_t constants[kMaxRootConstants]{};
    std::uint32_t numConstants = 0;
};

struct TrackedState
{
    ID3D12GraphicsCommandList* cl = nullptr;
    ULONGLONG used = 0;
    ID3D12PipelineState* pso = nullptr;
    ID3D12RootSignature* graphicsRoot = nullptr;
    RootArg args[kMaxRootParams];
    bool argsOverflow = false;
    ID3D12DescriptorHeap* heaps[2]{};
    UINT numHeaps = 0;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VIEWPORT viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT numViewports = 0;
    D3D12_RECT scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT numScissors = 0;
    bool rtSet = false;
    UINT numRts = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rts[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    BOOL rtsSingle = FALSE;
    bool hasDsv = false;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};

    void clear(ID3D12GraphicsCommandList* list)
    {
        *this = TrackedState{};
        cl = list;
    }
};

constexpr int kStatesPerThread = 4;
thread_local TrackedState t_states[kStatesPerThread];
thread_local ULONGLONG t_clock = 0;
thread_local bool t_ours = false;   // our own calls are not tracked

TrackedState& stateFor(ID3D12GraphicsCommandList* cl)
{
    TrackedState* oldest = &t_states[0];
    for (auto& s : t_states) {
        if (s.cl == cl) {
            s.used = ++t_clock;
            return s;
        }
        if (s.used < oldest->used) {
            oldest = &s;
        }
    }
    oldest->clear(cl);
    oldest->used = ++t_clock;
    return *oldest;
}

TrackedState* findState(ID3D12GraphicsCommandList* cl)
{
    for (auto& s : t_states) {
        if (s.cl == cl) {
            return &s;
        }
    }
    return nullptr;
}

// vtable slots of ID3D12GraphicsCommandList
enum Slot : int
{
    kReset = 10,
    kClearState = 11,
    kTopology = 20,
    kViewports = 21,
    kScissors = 22,
    kSetPso = 25,
    kSetHeaps = 28,
    kGfxRootSig = 30,
    kGfxTable = 32,
    kGfxConstant = 34,
    kGfxConstants = 36,
    kGfxCbv = 38,
    kGfxSrv = 40,
    kGfxUav = 42,
    kRenderTargets = 46,
    kSlotCount = 47,
};
void* g_orig[kSlotCount]{};
std::atomic<std::uint64_t> g_patchedVtable{ 0 };

template <class F>
F orig(int slot)
{
    return reinterpret_cast<F>(g_orig[slot]);
}

using GCL = ID3D12GraphicsCommandList;

HRESULT STDMETHODCALLTYPE hkReset(GCL* cl, ID3D12CommandAllocator* a, ID3D12PipelineState* pso)
{
    const HRESULT hr = orig<HRESULT(STDMETHODCALLTYPE*)(GCL*, ID3D12CommandAllocator*, ID3D12PipelineState*)>(kReset)(cl, a, pso);
    if (!t_ours) {
        TrackedState& s = stateFor(cl);
        s.clear(cl);
        s.pso = pso;
    }
    return hr;
}

void STDMETHODCALLTYPE hkClearState(GCL* cl, ID3D12PipelineState* pso)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, ID3D12PipelineState*)>(kClearState)(cl, pso);
    if (!t_ours) {
        TrackedState& s = stateFor(cl);
        s.clear(cl);   // ClearState also unbinds the descriptor heaps
        s.pso = pso;
    }
}

void STDMETHODCALLTYPE hkTopology(GCL* cl, D3D12_PRIMITIVE_TOPOLOGY t)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, D3D12_PRIMITIVE_TOPOLOGY)>(kTopology)(cl, t);
    if (!t_ours) {
        stateFor(cl).topology = t;
    }
}

void STDMETHODCALLTYPE hkViewports(GCL* cl, UINT n, const D3D12_VIEWPORT* v)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, const D3D12_VIEWPORT*)>(kViewports)(cl, n, v);
    if (!t_ours && v) {
        TrackedState& s = stateFor(cl);
        s.numViewports = (std::min)(n, static_cast<UINT>(std::size(s.viewports)));
        std::memcpy(s.viewports, v, sizeof(D3D12_VIEWPORT) * s.numViewports);
    }
}

void STDMETHODCALLTYPE hkScissors(GCL* cl, UINT n, const D3D12_RECT* r)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, const D3D12_RECT*)>(kScissors)(cl, n, r);
    if (!t_ours && r) {
        TrackedState& s = stateFor(cl);
        s.numScissors = (std::min)(n, static_cast<UINT>(std::size(s.scissors)));
        std::memcpy(s.scissors, r, sizeof(D3D12_RECT) * s.numScissors);
    }
}

void STDMETHODCALLTYPE hkSetPso(GCL* cl, ID3D12PipelineState* pso)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, ID3D12PipelineState*)>(kSetPso)(cl, pso);
    if (!t_ours) {
        stateFor(cl).pso = pso;
    }
}

void STDMETHODCALLTYPE hkSetHeaps(GCL* cl, UINT n, ID3D12DescriptorHeap* const* heaps)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, ID3D12DescriptorHeap* const*)>(kSetHeaps)(cl, n, heaps);
    if (!t_ours && heaps) {
        TrackedState& s = stateFor(cl);
        s.numHeaps = (std::min)(n, 2u);
        for (UINT i = 0; i < s.numHeaps; ++i) {
            s.heaps[i] = heaps[i];
        }
    }
}

void STDMETHODCALLTYPE hkGfxRootSig(GCL* cl, ID3D12RootSignature* root)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, ID3D12RootSignature*)>(kGfxRootSig)(cl, root);
    if (!t_ours) {
        TrackedState& s = stateFor(cl);
        if (s.graphicsRoot != root) {
            for (auto& a : s.args) {
                a = RootArg{};   // a new root signature clears the bindings
            }
            s.argsOverflow = false;
        }
        s.graphicsRoot = root;
    }
}

RootArg* argFor(GCL* cl, UINT index)
{
    TrackedState& s = stateFor(cl);
    if (index >= kMaxRootParams) {
        s.argsOverflow = true;
        return nullptr;
    }
    return &s.args[index];
}

void STDMETHODCALLTYPE hkGfxTable(GCL* cl, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>(kGfxTable)(cl, i, h);
    if (!t_ours) {
        if (RootArg* a = argFor(cl, i)) {
            a->kind = 1;
            a->value = h.ptr;
        }
    }
}

void STDMETHODCALLTYPE hkGfxConstant(GCL* cl, UINT i, UINT value, UINT offset)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, UINT, UINT)>(kGfxConstant)(cl, i, value, offset);
    if (!t_ours) {
        RootArg* a = argFor(cl, i);
        if (a && offset < kMaxRootConstants) {
            a->kind = 5;
            a->constants[offset] = value;
            a->numConstants = (std::max)(a->numConstants, offset + 1);
        } else {
            stateFor(cl).argsOverflow = true;
        }
    }
}

void STDMETHODCALLTYPE hkGfxConstants(GCL* cl, UINT i, UINT num, const void* data, UINT offset)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, UINT, const void*, UINT)>(kGfxConstants)(cl, i, num, data, offset);
    if (!t_ours) {
        RootArg* a = argFor(cl, i);
        if (a && data && offset + num <= kMaxRootConstants) {
            a->kind = 5;
            std::memcpy(a->constants + offset, data, 4ull * num);
            a->numConstants = (std::max)(a->numConstants, offset + num);
        } else {
            stateFor(cl).argsOverflow = true;
        }
    }
}

template <int SlotV, std::uint8_t Kind>
void STDMETHODCALLTYPE hkGfxView(GCL* cl, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(SlotV)(cl, i, va);
    if (!t_ours) {
        if (RootArg* a = argFor(cl, i)) {
            a->kind = Kind;
            a->value = va;
        }
    }
}

void STDMETHODCALLTYPE hkRenderTargets(GCL* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                                        const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                  const D3D12_CPU_DESCRIPTOR_HANDLE*)>(kRenderTargets)(cl, n, rts, single, dsv);
    if (!t_ours) {
        TrackedState& s = stateFor(cl);
        s.rtSet = true;
        s.numRts = (std::min)(n, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        s.rtsSingle = single;
        const UINT copies = single ? (s.numRts ? 1u : 0u) : s.numRts;
        for (UINT k = 0; k < copies && rts; ++k) {
            s.rts[k] = rts[k];
        }
        s.hasDsv = dsv != nullptr;
        if (dsv) {
            s.dsv = *dsv;
        }
    }
}

bool patchCommandList(std::uint64_t cmdList)
{
    const std::uint64_t vt = q(cmdList);
    std::uint64_t expected = 0;
    if (!vt || !g_patchedVtable.compare_exchange_strong(expected, vt)) {
        return g_patchedVtable.load() == vt;
    }
    auto* slots = reinterpret_cast<std::uint64_t*>(vt);
    const std::pair<int, void*> hooks[] = {
        { kReset, reinterpret_cast<void*>(&hkReset) },
        { kClearState, reinterpret_cast<void*>(&hkClearState) },
        { kTopology, reinterpret_cast<void*>(&hkTopology) },
        { kViewports, reinterpret_cast<void*>(&hkViewports) },
        { kScissors, reinterpret_cast<void*>(&hkScissors) },
        { kSetPso, reinterpret_cast<void*>(&hkSetPso) },
        { kSetHeaps, reinterpret_cast<void*>(&hkSetHeaps) },
        { kGfxRootSig, reinterpret_cast<void*>(&hkGfxRootSig) },
        { kGfxTable, reinterpret_cast<void*>(&hkGfxTable) },
        { kGfxConstant, reinterpret_cast<void*>(&hkGfxConstant) },
        { kGfxConstants, reinterpret_cast<void*>(&hkGfxConstants) },
        { kGfxCbv, reinterpret_cast<void*>(&hkGfxView<kGfxCbv, 2>) },
        { kGfxSrv, reinterpret_cast<void*>(&hkGfxView<kGfxSrv, 3>) },
        { kGfxUav, reinterpret_cast<void*>(&hkGfxView<kGfxUav, 4>) },
        { kRenderTargets, reinterpret_cast<void*>(&hkRenderTargets) },
    };
    DWORD old = 0;
    if (!VirtualProtect(slots, kSlotCount * sizeof(std::uint64_t), PAGE_EXECUTE_READWRITE, &old)) {
        g_logger->error("[shader] cannot unprotect the command list vtable");
        return false;
    }
    for (const auto& [slot, fn] : hooks) {
        g_orig[slot] = reinterpret_cast<void*>(slots[slot]);
    }
    for (const auto& [slot, fn] : hooks) {
        slots[slot] = reinterpret_cast<std::uint64_t>(fn);
    }
    VirtualProtect(slots, kSlotCount * sizeof(std::uint64_t), old, &old);
    g_logger->info("[shader] command list state tracking installed");
    return true;
}

void restore(GCL* cl, const TrackedState& s)
{
    if (s.numHeaps) {
        cl->SetDescriptorHeaps(s.numHeaps, s.heaps);
    }
    if (s.pso) {
        cl->SetPipelineState(s.pso);
    }
    if (s.graphicsRoot) {
        cl->SetGraphicsRootSignature(s.graphicsRoot);
        for (UINT i = 0; i < kMaxRootParams; ++i) {
            const RootArg& a = s.args[i];
            switch (a.kind) {
            case 1: cl->SetGraphicsRootDescriptorTable(i, D3D12_GPU_DESCRIPTOR_HANDLE{ a.value }); break;
            case 2: cl->SetGraphicsRootConstantBufferView(i, a.value); break;
            case 3: cl->SetGraphicsRootShaderResourceView(i, a.value); break;
            case 4: cl->SetGraphicsRootUnorderedAccessView(i, a.value); break;
            case 5: cl->SetGraphicsRoot32BitConstants(i, a.numConstants, a.constants, 0); break;
            default: break;
            }
        }
    }
    if (s.topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) {
        cl->IASetPrimitiveTopology(s.topology);
    }
    if (s.numViewports) {
        cl->RSSetViewports(s.numViewports, s.viewports);
    }
    if (s.numScissors) {
        cl->RSSetScissorRects(s.numScissors, s.scissors);
    }
    if (s.rtSet) {
        cl->OMSetRenderTargets(s.numRts, s.numRts ? s.rts : nullptr, s.rtsSingle, s.hasDsv ? &s.dsv : nullptr);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// The world camera: an NiCamera (vtable ID 498033) found near PlayerCamera::cameraRoot (its children, its parent's
// children), cached and re-validated by vtable every frame. (Address Library 887308, CommonLib's commented
// Main::WorldRoot, is a static registration object in 1.16.244, not the scene graph.) NiCamera: world translate
// +0xB0, worldToCam 4x4 (rows) +0x180, NiFrustum +0x1C0 {left, right, top, bottom, near, far}.
// Screen x = row0.p / row3.p, y = row1.p / row3.p (+1 top).
struct CameraData
{
    bool ok = false;
    float r0[4]{}, r1[4]{}, r3[4]{};
    float pos[3]{};
    float nearPlane = 0.0f;
};

bool readFloats(std::uint64_t addr, float* out, int n)
{
    __try {
        for (int i = 0; i < n; ++i) {
            out[i] = reinterpret_cast<const volatile float*>(addr)[i];
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool inImage(std::uint64_t a)
{
    static std::uint64_t base = 0, end = 0;
    if (!base) {
        base = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        end = base + nt->OptionalHeader.SizeOfImage;
    }
    return a >= base && a < end;
}

// Breadth-first over pointers and small pointer arrays in Ni objects, up to 3 levels, looking for the vtable.
std::uint64_t searchCamera(std::uint64_t start, std::uint64_t vtable)
{
    std::uint64_t level[64]{ start };
    int count = 1;
    for (int depth = 0; depth < 3 && count; ++depth) {
        std::uint64_t next[64]{};
        int nextCount = 0;
        for (int n = 0; n < count; ++n) {
            const std::uint64_t node = level[n];
            for (std::uint64_t off = 0x38; off < 0x200; off += 8) {
                const std::uint64_t ptr = q(node + off);
                if (ptr < 0x10000 || inImage(ptr)) {
                    continue;
                }
                if (q(ptr) == vtable) {
                    return ptr;
                }
                for (int k = 0; k < 16; ++k) {   // as an array of object pointers
                    const std::uint64_t child = q(ptr + 8ull * k);
                    if (child < 0x10000 || inImage(child)) {
                        continue;
                    }
                    const std::uint64_t vt = q(child);
                    if (vt == vtable) {
                        return child;
                    }
                    if (inImage(vt) && nextCount < 64) {
                        next[nextCount++] = child;
                    }
                }
            }
        }
        std::memcpy(level, next, sizeof(next));
        count = nextCount;
    }
    return 0;
}

CameraData readCamera()
{
    static std::uint64_t cameraVtable = 0;
    static std::uint64_t camera = 0;
    static ULONGLONG lastSearch = 0;
    static int searches = 0;
    CameraData c;
    if (!cameraVtable) {
        try {
            cameraVtable = REL::Relocation<std::uintptr_t>{ REL::ID(498033) }.address();
        } catch (...) {
            return c;
        }
    }
    if (!camera || q(camera) != cameraVtable) {
        camera = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - lastSearch < 1000) {
            return c;
        }
        lastSearch = now;
        auto* player = RE::PlayerCamera::GetSingleton();
        const std::uint64_t root = player ? reinterpret_cast<std::uint64_t>(player->cameraRoot.get()) : 0;
        if (root) {
            camera = searchCamera(root, cameraVtable);
            if (!camera) {
                camera = searchCamera(q(root + 0x38), cameraVtable);   // the root's parent
            }
        }
        if (searches++ < 5) {
            char line[160];
            std::snprintf(line, sizeof(line), "[shader] camera search from root %llx: %s %llx",
                          static_cast<unsigned long long>(root), camera ? "found" : "not found",
                          static_cast<unsigned long long>(camera));
            g_logger->info(line);
        }
        if (!camera) {
            return c;
        }
    }
    float m[16]{};
    float fr[6]{};
    if (!readFloats(camera + 0x180, m, 16) || !readFloats(camera + 0x1C0, fr, 6) || !readFloats(camera + 0xB0, c.pos, 3)) {
        return c;
    }
    std::memcpy(c.r0, m, 16);
    std::memcpy(c.r1, m + 4, 16);
    std::memcpy(c.r3, m + 12, 16);
    const float n3 = std::sqrt(c.r3[0] * c.r3[0] + c.r3[1] * c.r3[1] + c.r3[2] * c.r3[2]);
    c.ok = std::isfinite(n3) && n3 > 1e-6f;
    c.nearPlane = (fr[4] > 0.001f && fr[4] < 10.0f && fr[5] > fr[4]) ? fr[4] : 0.0f;
    static bool logged = false;
    if (!logged) {
        logged = true;
        char line[400];
        std::snprintf(line, sizeof(line),
                      "[shader] camera %llx pos (%.1f %.1f %.1f) frustum l%.4f r%.4f t%.4f b%.4f n%.4f f%.1f | row0 %.3f %.3f %.3f %.3f "
                      "| row1 %.3f %.3f %.3f %.3f | row3 %.3f %.3f %.3f %.3f",
                      static_cast<unsigned long long>(camera), c.pos[0], c.pos[1], c.pos[2], fr[0], fr[1], fr[2], fr[3],
                      fr[4], fr[5], c.r0[0], c.r0[1], c.r0[2], c.r0[3], c.r1[0], c.r1[1], c.r1[2], c.r1[3], c.r3[0],
                      c.r3[1], c.r3[2], c.r3[3]);
        g_logger->info(line);
    }
    return c;
}

// ---------------------------------------------------------------------------------------------------------------
// Our pipeline
const char kShader[] = R"(
Texture2D<float> depthTex : register(t0);
cbuffer Params : register(b0)
{
    float4 cNear;        // xyz view attenuation c (1/m), w near plane (m)
    float4 kdStr;        // xyz Kd (1/m, light coming down), w strength 0..1
    float4 inscDepth;    // xyz water colour at the camera depth, w camera depth below the surface (m)
    float4 sunDay;       // xyz direction towards the (refracted) sun, w daylight 0..1
    float4 surfGlint;    // xyz sky colour just below the surface, w glint brightness
    float4 row0;         // NiCamera worldToCam rows (xyz used)
    float4 row1;
    float4 row3;
    float4 misc;         // x max distance, y time (s), z shafts 0..1, w shaft frequency (1/m)
    float4 camScreen;    // xy camera world xy (wrapped), z width, w height
    float4 misc2;        // x surface blend 0..1, y camera ok (0/1), z wave steepness, w wave speed
    float4 waves;        // x wave frequency multiplier, yz wind direction (world xy), w unused
};

float4 VS(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float hash(float2 p) { return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }
float vnoise(float2 p)
{
    float2 i = floor(p), f = frac(p);
    float2 u = f * f * (3 - 2 * f);
    return lerp(lerp(hash(i), hash(i + float2(1, 0)), u.x), lerp(hash(i + float2(0, 1)), hash(i + float2(1, 1)), u.x), u.y);
}
// wave-focused light: thin bright ridges where two drifting noises sum to 1 (mean ~0.2). p is world xy (m), freq the
// pattern frequency (1/m). The two noises travel at the world velocities of waveHeight's swell and ripples, so the
// light the waves focus moves with them (downwind, at the weather's wind speed).
float focus(float2 p, float freq, float t)
{
    float2 w = waves.yz;
    float2 across = float2(-w.y, w.x);
    float2 swell = w * (0.35 * misc2.w / (0.9 * waves.x));
    float2 ripple = (w * 0.8 + across * 0.3) * (0.6 * misc2.w / (2.3 * waves.x));
    float a = vnoise((p - swell * t) * freq);
    float b = vnoise((p - ripple * t) * freq * 1.7);
    float r = 1 - abs(a + b - 1);
    return r * r * r * r;
}
// two noise octaves drifting downwind (waves.yz), the small ripples faster and slightly across the wind
float waveHeight(float2 p, float t)
{
    float2 w = waves.yz;
    float2 across = float2(-w.y, w.x);
    float sp = misc2.w;
    p *= waves.x;
    return vnoise(p * 0.9 - w * t * 0.35 * sp) + 0.5 * vnoise(p * 2.3 - (w * 0.8 + across * 0.3) * t * 0.6 * sp);
}
// surface normal (z up) of the animated waves at world xy p
float3 waveNormal(float2 p, float t, float amp)
{
    const float e = 0.05;
    float h = waveHeight(p, t);
    float2 g = float2(waveHeight(p + float2(e, 0), t) - h, waveHeight(p + float2(0, e), t) - h) / e;
    return normalize(float3(-g * amp, 1));
}
// per-pixel offset in 0..1 (interleaved gradient noise), so the shaft march bands differ per pixel and TAA smooths them
float ign(float2 px) { return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715)))); }

struct PSOut { float4 add : SV_Target0; float4 transmit : SV_Target1; };

PSOut PS(float4 pos : SV_Position)
{
    PSOut o;
    float raw = depthTex.Load(int3(pos.xy, 0));
    float viewZ = raw > 0 ? cNear.w / raw : 1e9;
    float3 c = cNear.xyz;
    float strength = kdStr.w;

    if (misc2.y < 0.5)   // no camera: distance fade only (view depth as distance)
    {
        float dist = min(viewZ, misc.x);
        float3 t = lerp(1.0.xxx, exp(-c * dist), strength);
        o.add = float4(inscDepth.xyz * (1 - t), 0);
        o.transmit = float4(t, 1);
        return o;
    }

    // world ray of this pixel
    float2 ndc = float2(pos.x / camScreen.z * 2 - 1, 1 - pos.y / camScreen.w * 2);
    float3 a = row0.xyz - ndc.x * row3.xyz;
    float3 b = row1.xyz - ndc.y * row3.xyz;
    float3 d = normalize(cross(a, b));
    float3 fwd = normalize(row3.xyz);
    if (dot(d, fwd) < 0) d = -d;
    float dist = min(viewZ / max(dot(d, fwd), 1e-3), misc.x);

    float h0 = inscDepth.w;                                   // camera depth below the surface
    float tSurf = d.z > 1e-4 ? h0 / d.z : 1e9;                // ray length to the surface
    bool beyondSurface = tSurf < dist + 0.3;                  // the pixel is the surface or something above it
    float path = min(dist, tSurf);                            // the underwater part of the ray
    float3 t = exp(-c * path);

    // in-scatter along the ray: each point is lit by the sun light reaching its depth h0 - s*d.z:
    //   L = insc * c / k * (1 - exp(-k * path)),  k = c - Kd * d.z   (insc = level at the camera depth)
    float3 kd = kdStr.xyz;
    float3 k = c - kd * d.z;
    float3 ek = exp(-k * path);
    float3 scatter = abs(k) > 1e-4 ? c / k * (1 - ek) : c * path;
    float3 insc = inscDepth.xyz * scatter;

    // light shafts: sunlight focused by the waves into beams along the refracted sun direction. March the ray and
    // sample the focus pattern where each point's sun ray crossed the surface; nearby points weigh most.
    float3 sun = sunDay.xyz;
    float3 shaftLight = 0;
    if (misc.z > 0 && sunDay.w > 0 && sun.z > 0.05)
    {
        float span = min(path, 30.0);
        float jitter = ign(pos.xy);
        float acc = 0, wsum = 0;
        [loop] for (int i = 0; i < 16; ++i)
        {
            float s = (i + jitter) / 16 * span;
            float3 p = d * s;                                       // relative to the camera
            float depthP = max(h0 - p.z, 0);
            float2 entry = camScreen.xy + p.xy + sun.xy * (depthP / sun.z);
            float w = exp(-dot(c, 0.333.xxx) * s);                  // fades with distance from the eye
            float sharp = 1 / (1 + depthP * 0.05);                  // beams blur out with depth
            float f = focus(entry, misc.w, misc.y);
            acc += (f - 0.2) * sharp * exp(-dot(kd, 0.333.xxx) * depthP) * w;
            wsum += w;
        }
        float beams = wsum > 0 ? acc / wsum : 0;
        float toward = 0.4 + 0.6 * pow(saturate(dot(d, sun)), 2);  // forward scattering: brightest looking sunward
        shaftLight = inscDepth.xyz * beams * toward * misc.z * sunDay.w * 6.0 * (1 - exp(-dot(c, 0.333.xxx) * span));
    }

    float3 add = max(insc + shaftLight, 0);
    float3 mult = t;
    if (beyondSurface)
    {
        // the surface from below: animated waves tilt it; within the critical angle (48.6 degrees from the local
        // normal) it shows the sky (Snell's window), brightest at the rim; outside, the deep water mirrored
        float2 hit = camScreen.xy + d.xy * tSurf;
        float3 n = waveNormal(hit, misc.y, misc2.z);
        float cosN = dot(d, n);
        float win = smoothstep(0.645, 0.675, cosN);
        float rim = exp(-pow((cosN - 0.665) / 0.02, 2)) * 0.6;
        float3 sunW = normalize(sun + (n - float3(0, 0, 1)) * 0.75);   // the sun as seen through the tilted patch
        float sd = saturate(dot(d, sunW));
        float glint = (pow(sd, 900) + 0.08 * pow(sd, 40)) * surfGlint.w * sunDay.w * win;
        float sparkle = focus(hit, 1.3, misc.y) * 0.8;         // wave-focused bright filaments
        float3 sky = surfGlint.xyz * (1 + rim + sparkle);
        float3 mirror = inscDepth.xyz * (0.45 + 0.4 * sparkle);
        float3 surf = lerp(mirror, sky, win) + glint;
        float blend = misc2.x;
        add += surf * t * blend;
        mult = t * (1 - blend);
    }

    mult = lerp(1.0.xxx, mult, strength);
    add *= strength;
    o.add = float4(add, 0);
    o.transmit = float4(mult, 1);
    return o;
}
)";


// ---------------------------------------------------------------------------------------------------------------
// Fish (src/fauna.cpp): one instanced draw, the body built in the vertex shader from the vertex index (no mesh), the
// swimming a travelling wave along the body. Lit by the same water model, fogged by its own distance, depth-tested
// against the scene by hand (reverse-Z: larger = nearer) and against other fish with our own depth buffer.
const char kFishShader[] = R"(
Texture2D<float> depthTex : register(t0);
struct Fish { float4 pos; float4 dir; float4 back; float4 belly; float4 shape; };
StructuredBuffer<Fish> fishes : register(t1);
cbuffer Params : register(b0)
{
    float4 cNear;  float4 kdStr;  float4 inscDepth;  float4 sunDay;  float4 surfGlint;
    float4 row0;   float4 row1;   float4 row3;       float4 misc;    float4 camScreen;
    float4 misc2;  float4 waves;
    float4 fishParams;   // x brightness, y shimmer
    float4 camOffset;    // worldToCam rows 0, 1, 3 applied to the camera position (translation part)
};

struct VSOut
{
    float4 pos : SV_Position;
    float3 wpos : TEXCOORD0;   // camera-relative
    float3 n : TEXCOORD1;
    float u : TEXCOORD2;       // 0 nose .. 1 tail base (> 1 tail fin)
    nointerpolation uint id : TEXCOORD3;
    float fin : TEXCOORD4;
};

static const uint S = 10;
static const uint R = 8;
static const uint BODY = S * R * 6;
static const uint cu[6] = { 0, 1, 1, 0, 1, 0 };
static const uint cr[6] = { 0, 0, 1, 0, 1, 1 };

float profile(float u)
{
    float a = 0.05 + 0.92 * u;
    return pow(saturate(sin(3.14159 * a)), 0.6) * (1 - 0.55 * u * u) + 0.04;
}
float bend(float u, float phase, float L) { return 0.09 * L * (0.15 + u * u) * sin(phase - 5.5 * u); }

VSOut VS(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    Fish f = fishes[iid];
    float L = f.pos.w;
    float H0 = f.shape.x * L * 0.5;
    float phase = f.dir.w;
    float3 lp, ln;
    float u, fin = 0;
    if (vid < BODY)
    {
        uint quad = vid / 6, corner = vid % 6;
        uint s = quad / R, r = quad % R;
        u = (s + cu[corner]) / (float)S;
        float th = (r + cr[corner]) / (float)R * 6.28318;
        float h = H0 * profile(u);
        float w = h * f.shape.y;
        lp = float3(L * (0.5 - u), w * cos(th) + bend(u, phase, L), h * sin(th));
        float nose = u < 0.2 ? (0.2 - u) / 0.2 * max(h, w) * 1.5 : 0;
        ln = normalize(float3(nose, h * cos(th), w * sin(th)) + 1e-6);
    }
    else
    {
        fin = 1;
        uint k = vid - BODY;
        float tl = f.shape.z * L;
        float x0 = -0.5 * L;
        if (k < 6)   // forked tail: (centre, upper tip, notch), (centre, notch, lower tip)
        {
            uint c = k % 3;
            float2 pts[6] = { float2(0, 0), float2(tl, 0.75 * tl), float2(0.55 * tl, 0),
                              float2(0, 0), float2(0.55 * tl, 0), float2(tl, -0.75 * tl) };
            float2 q = pts[k];
            u = 1 + q.x / max(L, 1e-3) * 1.4;
            lp = float3(x0 - q.x, bend(u, phase, L), q.y);
        }
        else         // dorsal fin
        {
            uint c = k - 6;
            float us[3] = { 0.3, 0.62, 0.36 };
            u = us[c];
            float top = H0 * profile(u) + (c == 2 ? f.shape.z * L * 0.45 : 0);
            lp = float3(L * (0.5 - u), bend(u, phase, L), top);
        }
        ln = float3(0, 1, 0);
    }
    float3 fw = f.dir.xyz;
    float3 side = cross(float3(0, 0, 1), fw);
    side = length(side) < 1e-3 ? float3(0, 1, 0) : normalize(side);
    float3 up = cross(fw, side);
    float3 wr = f.pos.xyz + fw * lp.x + side * lp.y + up * lp.z;
    VSOut o;
    o.wpos = wr;
    o.n = fw * ln.x + side * ln.y + up * ln.z;
    o.u = u;
    o.id = iid;
    o.fin = fin;
    float w = dot(row3.xyz, wr) + camOffset.z;
    // depth = near / view z, as the engine's reverse-Z buffer (w = |row3| * view z)
    o.pos = float4(dot(row0.xyz, wr) + camOffset.x, dot(row1.xyz, wr) + camOffset.y, cNear.w * length(row3.xyz), w);
    return o;
}

float4 PS(VSOut i) : SV_Target
{
    float raw = depthTex.Load(int3(i.pos.xy, 0));
    if (i.pos.z < raw) discard;   // behind the scene
    Fish f = fishes[i.id];
    float d = max(length(i.wpos), 1e-3);
    float3 V = -i.wpos / d;
    float3 N = normalize(i.n);
    if (dot(N, V) < 0) N = -N;
    float3 kd = kdStr.xyz;
    float depthBelow = max(inscDepth.w - i.wpos.z, 0);
    float3 down = exp(-kd * depthBelow);       // daylight reaching the fish
    float day = sunDay.w;
    float3 sun = sunDay.xyz;
    float3 skyBelow = surfGlint.xyz;

    // countershaded body (dark back, light belly), optional bars, plainer fins
    float top = saturate(0.5 + 0.8 * dot(N, float3(0, 0, 1)));
    float3 albedo = lerp(f.belly.rgb, f.back.rgb, top);
    if (i.fin > 0.5) albedo = lerp(f.back.rgb, f.belly.rgb, 0.3) * 0.8;
    else if (f.shape.w > 0)
    {
        float st = frac(i.u * f.shape.w + f.belly.w * 7);
        albedo *= lerp(1, 0.45, smoothstep(0.35, 0.45, st) * smoothstep(0.75, 0.65, st) * top);
    }
    float3 ambient = inscDepth.xyz * 0.5 + skyBelow * 0.12 * down * saturate(N.z * 0.5 + 0.5);
    float3 diffuse = skyBelow * 0.35 * down * saturate(dot(N, sun)) * day;
    float3 col = albedo * (ambient + diffuse) * fishParams.x;

    // iridescent scales: a thin-film hue that shifts with the viewing angle, flashing where the flank mirrors the
    // sun or the bright surface
    float ndv = saturate(dot(N, V));
    float3 film = 0.5 + 0.5 * cos(6.28318 * ((1 - ndv) * 1.6 + f.belly.w + float3(0, 0.33, 0.67)));
    float3 r = reflect(-V, N);
    float spec = pow(saturate(dot(r, sun)), 30) * day * 3 + pow(saturate(r.z), 4) * 0.25;
    col += film * (skyBelow * down * spec + inscDepth.xyz * pow(1 - ndv, 3) * 0.6) * f.back.w * fishParams.y *
           (i.fin > 0.5 ? 0.3 : 1.0);

    // the water between the eye and the fish (as the water pass)
    float3 c = cNear.xyz;
    float3 T = exp(-c * d);
    float3 k = c - kd * (i.wpos.z / d);
    float3 scatter = abs(k) > 1e-4 ? c / k * (1 - exp(-k * d)) : c * d;
    float3 fogged = col * T + inscDepth.xyz * scatter;
    return float4(lerp(col, fogged, kdStr.w), 1);
}

// Land probes (fauna.cpp buildProbes): one point per probe on the top pixel row; each reads the scene depth where its
// world point projects and reports whether the point lies behind a surface (inside land, a rock, a hull).
StructuredBuffer<float4> probes : register(t2);
RWStructuredBuffer<float4> results : register(u0);
struct ProbeOut { float4 pos : SV_Position; nointerpolation uint id : TEXCOORD0; };

ProbeOut VSProbe(uint vid : SV_VertexID)
{
    ProbeOut o;
    o.pos = float4((vid + 0.5) / camScreen.z * 2 - 1, 1 - 1 / camScreen.w, 0.5, 1);
    o.id = vid;
    return o;
}

void PSProbe(ProbeOut i)
{
    float3 p = probes[i.id].xyz;
    float dist = max(length(p), 1e-3);
    float4 r = float4(0, 0, dist, fishParams.z);   // unknown unless it projects on screen
    float rowLen = length(row3.xyz);
    float w = dot(row3.xyz, p) + camOffset.z;
    if (w > cNear.w * rowLen)
    {
        float2 ndc = float2(dot(row0.xyz, p) + camOffset.x, dot(row1.xyz, p) + camOffset.y) / w;
        if (all(abs(ndc) < 0.98))
        {
            int2 px = int2((ndc.x * 0.5 + 0.5) * camScreen.z, (0.5 - ndc.y * 0.5) * camScreen.w);
            float raw = depthTex.Load(int3(px, 0));
            float viewZ = raw > 0 ? cNear.w / raw : 1e6;
            float sceneDist = min(viewZ / max(dot(p / dist, row3.xyz / rowLen), 1e-3), 1e6);
            r.x = dist > sceneDist + 0.3 ? 2 : 1;
            r.y = sceneDist;
        }
    }
    results[i.id] = r;
}
)";

struct Gpu
{
    bool failed = false;
    bool ready = false;
    ID3D12Device* device = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* srvHeap = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    UINT srvStride = 0;
    UINT rtvStride = 0;
    UINT ring = 0;
    ID3DBlob* vs = nullptr;
    ID3DBlob* ps = nullptr;
    // fish
    bool fishFailed = false;
    bool fishReady = false;
    ID3DBlob* fishVs = nullptr;
    ID3DBlob* fishPs = nullptr;
    ID3DBlob* probeVs = nullptr;
    ID3DBlob* probePs = nullptr;
    ID3D12PipelineState* probePso = nullptr;
    ID3D12Resource* probeUpload = nullptr;
    std::uint8_t* probeMapped = nullptr;
    ID3D12Resource* probeResults = nullptr;   // GPU-written (UAV), copied into probeReadback each frame
    ID3D12Resource* probeReadback = nullptr;
    const std::uint8_t* readbackMapped = nullptr;
    std::uint32_t probeTag[kFishSlots]{};
    int probeCount[kFishSlots]{};
    ID3D12RootSignature* fishRoot = nullptr;
    ID3D12PipelineState* fishPso = nullptr;
    ID3D12Resource* fishUpload = nullptr;
    std::uint8_t* fishMapped = nullptr;
    UINT fishRing = 0;
    ID3D12DescriptorHeap* dsvHeap = nullptr;
    ID3D12Resource* fishDepth = nullptr;
    UINT64 fishDepthW = 0;
    UINT fishDepthH = 0;
    struct Retired { ID3D12Resource* r = nullptr; UINT64 frame = 0; } retired[8];
    UINT64 fishFrame = 0;
};
Gpu g_gpu;
std::mutex g_gpuMutex;

bool compileShaders()
{
    ID3DBlob* errors = nullptr;
    const auto compile = [&](const char* entry, const char* target, ID3DBlob** out) {
        const HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, "PlayerDivingWater", nullptr, nullptr, entry, target,
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errors);
        if (FAILED(hr)) {
            g_logger->error(std::string("[shader] compile ") + entry + " failed: " +
                            (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?"));
            if (errors) {
                errors->Release();
            }
            return false;
        }
        return true;
    };
    if (!(compile("VS", "vs_5_0", &g_gpu.vs) && compile("PS", "ps_5_0", &g_gpu.ps))) {
        return false;
    }
    if (Fauna::config().enabled) {
        const auto fish = [&](const char* entry, const char* target, ID3DBlob** out) {
            const HRESULT hr = D3DCompile(kFishShader, sizeof(kFishShader) - 1, "PlayerDivingFish", nullptr, nullptr,
                                          entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errors);
            if (FAILED(hr)) {
                g_logger->error(std::string("[fauna] compile ") + entry + " failed: " +
                                (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?"));
                if (errors) {
                    errors->Release();
                    errors = nullptr;
                }
                return false;
            }
            return true;
        };
        g_gpu.fishFailed = !(fish("VS", "vs_5_0", &g_gpu.fishVs) && fish("PS", "ps_5_0", &g_gpu.fishPs) &&
                             fish("VSProbe", "vs_5_0", &g_gpu.probeVs) && fish("PSProbe", "ps_5_0", &g_gpu.probePs));
    } else {
        g_gpu.fishFailed = true;
    }
    return true;
}

bool createPipeline(GCL* cl)
{
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&g_gpu.device)))) {
        g_logger->error("[shader] GetDevice failed");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = { 0, 0, kNumConstants };
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = { 1, &range };
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs{ 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))) {
        g_logger->error("[shader] root signature serialize failed");
        return false;
    }
    const HRESULT hrRoot = g_gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                             __uuidof(ID3D12RootSignature),
                                                             reinterpret_cast<void**>(&g_gpu.root));
    blob->Release();
    if (FAILED(hrRoot)) {
        g_logger->error("[shader] CreateRootSignature failed");
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_gpu.root;
    pd.VS = { g_gpu.vs->GetBufferPointer(), g_gpu.vs->GetBufferSize() };
    pd.PS = { g_gpu.ps->GetBufferPointer(), g_gpu.ps->GetBufferSize() };
    auto& bt = pd.BlendState.RenderTarget[0];
    bt.BlendEnable = TRUE;
    bt.SrcBlend = D3D12_BLEND_ONE;
    bt.DestBlend = D3D12_BLEND_SRC1_COLOR;   // scene * T + inscatter * (1 - T)
    bt.BlendOp = D3D12_BLEND_OP_ADD;
    bt.SrcBlendAlpha = D3D12_BLEND_ZERO;
    bt.DestBlendAlpha = D3D12_BLEND_ONE;
    bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    bt.LogicOp = D3D12_LOGIC_OP_NOOP;
    bt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                               D3D12_COLOR_WRITE_ENABLE_BLUE;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = FALSE;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
    pd.SampleDesc.Count = 1;
    if (FAILED(g_gpu.device->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState),
                                                         reinterpret_cast<void**>(&g_gpu.pso)))) {
        g_logger->error("[shader] CreateGraphicsPipelineState failed");
        return false;
    }

    // slots 0..kRing-1: the water's depth SRV; kRing + kFishTable * slot: the fish table (fauna)
    D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * (1 + kFishTable),
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    D3D12_DESCRIPTOR_HEAP_DESC rd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRing, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (FAILED(g_gpu.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                                                  reinterpret_cast<void**>(&g_gpu.srvHeap))) ||
        FAILED(g_gpu.device->CreateDescriptorHeap(&rd, __uuidof(ID3D12DescriptorHeap),
                                                  reinterpret_cast<void**>(&g_gpu.rtvHeap)))) {
        g_logger->error("[shader] CreateDescriptorHeap failed");
        return false;
    }
    g_gpu.srvStride = g_gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_gpu.rtvStride = g_gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_logger->info("[shader] pipeline ready");
    return true;
}

void transition(GCL* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to);

bool createFishPipeline()
{
    ID3D12Device* dev = g_gpu.device;
    const D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 },
                                               { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3 } };
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = { 0, 0, kFishConstants };
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = { 2, ranges };
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs{ 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))) {
        g_logger->error("[fauna] root signature serialize failed");
        return false;
    }
    const HRESULT hrRoot = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                    __uuidof(ID3D12RootSignature),
                                                    reinterpret_cast<void**>(&g_gpu.fishRoot));
    blob->Release();
    if (FAILED(hrRoot)) {
        g_logger->error("[fauna] CreateRootSignature failed");
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_gpu.fishRoot;
    pd.VS = { g_gpu.fishVs->GetBufferPointer(), g_gpu.fishVs->GetBufferSize() };
    pd.PS = { g_gpu.fishPs->GetBufferPointer(), g_gpu.fishPs->GetBufferSize() };
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;   // reverse-Z
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
    pd.SampleDesc.Count = 1;
    if (FAILED(dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState),
                                                reinterpret_cast<void**>(&g_gpu.fishPso)))) {
        g_logger->error("[fauna] CreateGraphicsPipelineState failed");
        return false;
    }
    // probe pipeline: points on the top pixel row, no colour or depth writes, results through the UAV
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pp = pd;
    pp.VS = { g_gpu.probeVs->GetBufferPointer(), g_gpu.probeVs->GetBufferSize() };
    pp.PS = { g_gpu.probePs->GetBufferPointer(), g_gpu.probePs->GetBufferSize() };
    pp.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
    pp.DepthStencilState.DepthEnable = FALSE;
    pp.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pp.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    if (FAILED(dev->CreateGraphicsPipelineState(&pp, __uuidof(ID3D12PipelineState),
                                                reinterpret_cast<void**>(&g_gpu.probePso)))) {
        g_logger->error("[fauna] probe pipeline failed");
        return false;
    }
    const auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                            ID3D12Resource** out) {
        D3D12_HEAP_PROPERTIES hp{ type };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(out)));
    };
    const UINT64 probeBytes = static_cast<UINT64>(Fauna::kMaxProbes) * 16;
    if (!buffer(D3D12_HEAP_TYPE_UPLOAD, probeBytes * kFishSlots, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_GENERIC_READ, &g_gpu.probeUpload) ||
        !buffer(D3D12_HEAP_TYPE_DEFAULT, probeBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON, &g_gpu.probeResults) ||
        !buffer(D3D12_HEAP_TYPE_READBACK, probeBytes * kFishSlots, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_COPY_DEST, &g_gpu.probeReadback) ||
        FAILED(g_gpu.probeUpload->Map(0, nullptr, reinterpret_cast<void**>(&g_gpu.probeMapped))) ||
        FAILED(g_gpu.probeReadback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&g_gpu.readbackMapped))))) {
        g_logger->error("[fauna] probe buffers failed");
        return false;
    }
    D3D12_HEAP_PROPERTIES upload{ D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>(kFishSlots) * Fauna::kMaxFish * sizeof(Fauna::Instance);
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                            nullptr, __uuidof(ID3D12Resource),
                                            reinterpret_cast<void**>(&g_gpu.fishUpload))) ||
        FAILED(g_gpu.fishUpload->Map(0, nullptr, reinterpret_cast<void**>(&g_gpu.fishMapped)))) {
        g_logger->error("[fauna] instance buffer failed");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC dh{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (FAILED(dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap),
                                         reinterpret_cast<void**>(&g_gpu.dsvHeap)))) {
        g_logger->error("[fauna] DSV heap failed");
        return false;
    }
    g_logger->info("[fauna] fish pipeline ready");
    return true;
}

// Our own depth buffer for fish against fish, at the render size; replaced ones are released 16 frames later.
bool ensureFishDepth(UINT64 w, UINT h)
{
    for (auto& old : g_gpu.retired) {
        if (old.r && g_gpu.fishFrame - old.frame > 16) {
            old.r->Release();
            old.r = nullptr;
        }
    }
    if (g_gpu.fishDepth && g_gpu.fishDepthW == w && g_gpu.fishDepthH == h) {
        return true;
    }
    if (g_gpu.fishDepth) {
        bool parked = false;
        for (auto& old : g_gpu.retired) {
            if (!old.r) {
                old = { g_gpu.fishDepth, g_gpu.fishFrame };
                parked = true;
                break;
            }
        }
        if (!parked) {
            return false;   // too many resizes at once: keep the old one alive and skip this frame
        }
        g_gpu.fishDepth = nullptr;
    }
    D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 0.0f;
    if (FAILED(g_gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
                                                     D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
                                                     __uuidof(ID3D12Resource),
                                                     reinterpret_cast<void**>(&g_gpu.fishDepth)))) {
        g_logger->error("[fauna] depth buffer failed");
        g_gpu.fishFailed = true;
        return false;
    }
    g_gpu.fishDepthW = w;
    g_gpu.fishDepthH = h;
    g_gpu.device->CreateDepthStencilView(g_gpu.fishDepth, nullptr,
                                         g_gpu.dsvHeap->GetCPUDescriptorHandleForHeapStart());
    return true;
}

// Called inside drawWater, with the scene bound as our render target and our descriptor heap set.
void drawFish(GCL* cl, ID3D12Resource* depth, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const D3D12_RESOURCE_DESC& sd,
              UINT slot, const float* waterConstants, const CameraData& cam, const RenderFx::WaterView& v)
{
    static LARGE_INTEGER freq{}, last{};
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    const float dt = last.QuadPart ? static_cast<float>(now.QuadPart - last.QuadPart) / freq.QuadPart : 0.0f;
    last = now;
    if (g_gpu.fishFailed || !cam.ok || !Fauna::config().enabled) {
        return;
    }
    if (!g_gpu.fishReady) {
        g_gpu.fishReady = createFishPipeline();
        g_gpu.fishFailed = !g_gpu.fishReady;
        if (!g_gpu.fishReady) return;
    }
    ++g_gpu.fishFrame;
    if (!ensureFishDepth(sd.Width, sd.Height)) {
        return;
    }
    const float fl = std::sqrt(cam.r3[0] * cam.r3[0] + cam.r3[1] * cam.r3[1] + cam.r3[2] * cam.r3[2]);
    const float fwd[3] = { cam.r3[0] / fl, cam.r3[1] / fl, cam.r3[2] / fl };
    const float surfaceZ = cam.pos[2] + (std::max)(0.0f, v.cameraDepth);
    const std::uint32_t frame = g_gpu.fishRing++;
    const UINT ring = frame % kFishSlots;
    const UINT64 probeBytes = static_cast<UINT64>(Fauna::kMaxProbes) * 16;
    // land probes drawn kProbeLag frames ago (their slot is reused below, so read it first)
    {
        const UINT old = (frame + kFishSlots - kProbeLag) % kFishSlots;
        if (g_gpu.probeTag[old] && frame - g_gpu.probeTag[old] >= kProbeLag && g_gpu.probeCount[old] > 0) {
            float results[Fauna::kMaxProbes * 4];
            std::memcpy(results, g_gpu.readbackMapped + old * probeBytes, sizeof(float) * 4 * g_gpu.probeCount[old]);
            Fauna::readProbes(results, g_gpu.probeCount[old], g_gpu.probeTag[old]);
        }
        g_gpu.probeTag[ring] = 0;
    }
    auto* instances = reinterpret_cast<Fauna::Instance*>(g_gpu.fishMapped) + static_cast<size_t>(ring) * Fauna::kMaxFish;
    const int count = Fauna::update(cam.pos, surfaceZ, fwd, dt, v.fauna, instances, Fauna::kMaxFish);
    if (count <= 0) {
        return;
    }
    const std::uint32_t tag = (frame & 0xFFFFFF) ? (frame & 0xFFFFFF) : 1;
    const int probes = Fauna::buildProbes(reinterpret_cast<float*>(g_gpu.probeMapped + ring * probeBytes),
                                          Fauna::kMaxProbes, tag);
    float constants[kFishConstants];
    std::memcpy(constants, waterConstants, sizeof(float) * kNumConstants);
    const auto offset = [&](const float* row) {
        return static_cast<float>(static_cast<double>(row[0]) * cam.pos[0] + static_cast<double>(row[1]) * cam.pos[1] +
                                  static_cast<double>(row[2]) * cam.pos[2] + row[3]);
    };
    const float k0 = offset(cam.r0), k1 = offset(cam.r1), k3 = offset(cam.r3);
    const float extra[8] = { Fauna::config().brightness, Fauna::config().shimmer, static_cast<float>(tag), 0.0f,
                             k0, k1, k3, 0.0f };
    std::memcpy(constants + kNumConstants, extra, sizeof(extra));
    static bool logged = false;
    if (!logged) {
        logged = true;
        char line[200];
        std::snprintf(line, sizeof(line), "[fauna] drawing %d fish; camera offsets %.4f %.4f %.4f (expected ~0)", count,
                      k0, k1, k3);
        g_logger->info(line);
    }

    const UINT base = kRing + slot * kFishTable;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_gpu.srvHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * g_gpu.srvStride;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_gpu.srvHeap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(base) * g_gpu.srvStride;
    D3D12_SHADER_RESOURCE_VIEW_DESC ds{};
    ds.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    ds.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    ds.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    ds.Texture2D.MipLevels = 1;
    g_gpu.device->CreateShaderResourceView(depth, &ds, cpu);
    D3D12_SHADER_RESOURCE_VIEW_DESC fs{};
    fs.Format = DXGI_FORMAT_UNKNOWN;
    fs.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    fs.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    fs.Buffer.FirstElement = static_cast<UINT64>(ring) * Fauna::kMaxFish;
    fs.Buffer.NumElements = static_cast<UINT>(count);
    fs.Buffer.StructureByteStride = sizeof(Fauna::Instance);
    cpu.ptr += g_gpu.srvStride;
    g_gpu.device->CreateShaderResourceView(g_gpu.fishUpload, &fs, cpu);
    D3D12_SHADER_RESOURCE_VIEW_DESC ps{};
    ps.Format = DXGI_FORMAT_UNKNOWN;
    ps.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    ps.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    ps.Buffer.FirstElement = static_cast<UINT64>(ring) * Fauna::kMaxProbes;
    ps.Buffer.NumElements = Fauna::kMaxProbes;
    ps.Buffer.StructureByteStride = 16;
    cpu.ptr += g_gpu.srvStride;
    g_gpu.device->CreateShaderResourceView(g_gpu.probeUpload, &ps, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC us{};
    us.Format = DXGI_FORMAT_UNKNOWN;
    us.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    us.Buffer.NumElements = Fauna::kMaxProbes;
    us.Buffer.StructureByteStride = 16;
    cpu.ptr += g_gpu.srvStride;
    g_gpu.device->CreateUnorderedAccessView(g_gpu.probeResults, nullptr, &us, cpu);

    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = g_gpu.dsvHeap->GetCPUDescriptorHandleForHeapStart();
    cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
    cl->SetPipelineState(g_gpu.fishPso);
    cl->SetGraphicsRootSignature(g_gpu.fishRoot);
    cl->SetGraphicsRoot32BitConstants(0, kFishConstants, constants, 0);
    cl->SetGraphicsRootDescriptorTable(1, gpu);
    cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    cl->DrawInstanced(kFishVerts, static_cast<UINT>(count), 0, 0);

    if (probes > 0) {
        transition(cl, g_gpu.probeResults, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->SetPipelineState(g_gpu.probePso);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
        cl->DrawInstanced(static_cast<UINT>(probes), 1, 0, 0);
        transition(cl, g_gpu.probeResults, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyBufferRegion(g_gpu.probeReadback, ring * probeBytes, g_gpu.probeResults, 0, probes * 16ull);
        transition(cl, g_gpu.probeResults, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        g_gpu.probeTag[ring] = tag;
        g_gpu.probeCount[ring] = probes;
    }
}

bool checkFormats(ID3D12Resource* scene, ID3D12Resource* depth, D3D12_RESOURCE_DESC& sceneDesc)
{
    // Checked every frame (GetDesc is cheap; freed buffers' addresses get reused). The game alternates two scene
    // buffers and recreates them at each new render size (dynamic resolution, upscalers; 2026-11-26 log), so the
    // last few accepted pairs are remembered only to log each pair once.
    struct Pair { ID3D12Resource* scene; ID3D12Resource* depth; UINT64 width; UINT height; };
    static Pair logged[4]{};
    static unsigned next = 0;
    static int warnings = 0;
    sceneDesc = scene->GetDesc();
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    const bool ok = sceneDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT && dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS &&
                    sceneDesc.Width == dd.Width && sceneDesc.Height == dd.Height &&
                    (sceneDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (ok) {
        for (const Pair& pair : logged) {
            if (pair.scene == scene && pair.depth == depth && pair.width == dd.Width && pair.height == dd.Height) {
                return true;
            }
        }
        logged[next++ % 4] = { scene, depth, dd.Width, dd.Height };
        char line[160];
        std::snprintf(line, sizeof(line), "[shader] scene %p / depth %p %llux%u accepted", static_cast<void*>(scene),
                      static_cast<void*>(depth), static_cast<unsigned long long>(dd.Width), dd.Height);
        g_logger->info(line);
    } else if (warnings++ < 5) {
        char line[200];
        std::snprintf(line, sizeof(line), "[shader] unexpected inputs: scene fmt %d %llux%u flags %x, depth fmt %d",
                      static_cast<int>(sceneDesc.Format), static_cast<unsigned long long>(sceneDesc.Width),
                      sceneDesc.Height, static_cast<unsigned>(sceneDesc.Flags), static_cast<int>(dd.Format));
        g_logger->warn(line);
    }
    return ok;
}

void transition(GCL* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
}

void drawWater(void* ctx, void* res)
{
    Shared p;
    {
        std::lock_guard lock(g_paramMutex);
        p = g_params;
    }
    // Track state from the first frame on, so the engine's heaps are known when the player dives.
    auto* cl = reinterpret_cast<GCL*>(q(q(q(reinterpret_cast<std::uint64_t>(ctx) + 0x138) + 0x120) + 0x60));
    if (!cl || !patchCommandList(reinterpret_cast<std::uint64_t>(cl))) {
        return;
    }
    const RenderFx::WaterView& v = p.view;
    if (v.strength <= 0.0f || GetTickCount64() - p.tick > 500) {
        return;
    }
    TrackedState* state = findState(cl);
    if (!state || !state->numHeaps) {
        return;   // we could not put the engine's descriptor heaps back: skip this frame
    }
    if (state->argsOverflow) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            g_logger->warn("[shader] engine root arguments beyond what we track: skipping");
        }
        return;
    }
    ID3D12Resource* scene = passResource(res, kSceneSlot, nullptr);
    ID3D12Resource* depth = passResource(res, kDepthSlot, nullptr);
    if (!scene || !depth) {
        return;
    }
    D3D12_RESOURCE_DESC sd{};
    if (!checkFormats(scene, depth, sd)) {
        return;
    }
    {
        std::lock_guard lock(g_gpuMutex);
        if (g_gpu.failed) {
            return;
        }
        if (!g_gpu.ready) {
            g_gpu.ready = createPipeline(cl);
            g_gpu.failed = !g_gpu.ready;
            if (!g_gpu.ready) {
                return;
            }
        }
    }
    const UINT slot = g_gpu.ring++ % kRing;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = g_gpu.srvHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(slot) * g_gpu.srvStride;
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = g_gpu.srvHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(slot) * g_gpu.srvStride;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(slot) * g_gpu.rtvStride;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_gpu.device->CreateShaderResourceView(depth, &srv, srvCpu);
    D3D12_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_gpu.device->CreateRenderTargetView(scene, &rv, rtv);

    const CameraData cam = readCamera();
    const float nearPlane = cam.nearPlane > 0.0f ? cam.nearPlane : g_cfg.nearPlane;
    const float ds = g_cfg.distanceScale;
    const float gain = g_cfg.inscatterScale;
    const float sky = g_cfg.surfaceBrightness * v.surfaceGain * v.daylight;
    const float seconds = static_cast<float>(GetTickCount64() % 3600000ull) / 1000.0f;
    // wind (0..1; unknown = a light breeze): bigger, faster, steeper waves
    const float wind = (v.wind >= 0.0f ? v.wind : 0.3f) * g_cfg.windEffect + (1.0f - g_cfg.windEffect) * 0.3f;
    const float size = 0.7f + 1.3f * wind;
    const float speed = g_cfg.waveSpeed * (0.6f + 1.6f * wind);
    const float steep = g_cfg.waveChop * (0.6f + 1.4f * wind);
    const float constants[kNumConstants] = {
        v.kd[0] * ds, v.kd[1] * ds, v.kd[2] * ds, nearPlane,
        v.kd[0], v.kd[1], v.kd[2], (std::min)(1.0f, v.strength),
        v.inscatter[0] * gain, v.inscatter[1] * gain, v.inscatter[2] * gain, (std::max)(0.0f, v.cameraDepth),
        v.toSun[0], v.toSun[1], v.toSun[2], v.daylight,
        0.55f * sky, 0.78f * sky, 1.0f * sky, g_cfg.glint * v.surfaceGain,
        cam.r0[0], cam.r0[1], cam.r0[2], cam.r0[3],
        cam.r1[0], cam.r1[1], cam.r1[2], cam.r1[3],
        cam.r3[0], cam.r3[1], cam.r3[2], cam.r3[3],
        g_cfg.maxDistance, seconds, g_cfg.shafts, g_cfg.shaftScale,
        std::fmod(cam.pos[0], 1000.0f), std::fmod(cam.pos[1], 1000.0f), static_cast<float>(sd.Width),
        static_cast<float>(sd.Height),
        g_cfg.surfaceBlend, cam.ok ? 1.0f : 0.0f, steep, speed,
        1.0f / (g_cfg.waveSize * size), v.windDir[0], v.windDir[1], 0.0f,
    };
    const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(sd.Width), static_cast<float>(sd.Height), 0.0f, 1.0f };
    const D3D12_RECT sc{ 0, 0, static_cast<LONG>(sd.Width), static_cast<LONG>(sd.Height) };

    t_ours = true;
    transition(cl, scene, kSceneState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->SetDescriptorHeaps(1, &g_gpu.srvHeap);
    cl->SetPipelineState(g_gpu.pso);
    cl->SetGraphicsRootSignature(g_gpu.root);
    cl->SetGraphicsRoot32BitConstants(0, kNumConstants, constants, 0);
    cl->SetGraphicsRootDescriptorTable(1, srvGpu);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->DrawInstanced(3, 1, 0, 0);
    drawFish(cl, depth, rtv, sd, slot, constants, cam, v);
    transition(cl, scene, D3D12_RESOURCE_STATE_RENDER_TARGET, kSceneState);
    restore(cl, *state);
    t_ours = false;

    static ULONGLONG lastLog = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastLog > 5000) {
        lastLog = now;
        char line[300];
        std::snprintf(line, sizeof(line),
                      "[shader] drawing: depth %.1f m, insc (%.3f %.3f %.3f), sun (%.2f %.2f %.2f) day %.2f sky %.2f "
                      "near %.4f camera %s",
                      v.cameraDepth, constants[8], constants[9], constants[10], v.toSun[0], v.toSun[1], v.toSun[2],
                      v.daylight, sky, nearPlane, cam.ok ? "ok" : "missing");
        g_logger->info(line);
    }
}

void hookTaa(void* pass, void* ctx, void* res, void* spare)
{
    try {
        drawWater(ctx, res);
    } catch (...) {
        t_ours = false;
    }
    g_origTaa(pass, ctx, res, spare);
}
}

bool RenderFx::install(Logger& logger, const Config& config)
{
    g_logger = &logger;
    g_cfg = config;
    if (!config.enabled) {
        logger.info("[shader] disabled in the INI");
        return false;
    }
    if (!compileShaders()) {
        return false;
    }
    try {
        REL::Relocation<std::uintptr_t> vtable{ REL::ID(kTaaVtableId) };
        g_origTaa = reinterpret_cast<Execute>(vtable.write_vfunc(kExecuteSlot, &hookTaa));
    } catch (const std::exception& e) {
        logger.error(std::string("[shader] TemporalAA hook failed: ") + e.what());
        return false;
    }
    logger.info("[shader] TemporalAA_idTech7 execute hooked (underwater absorption).");
    return true;
}

void RenderFx::publish(const WaterView& view)
{
    std::lock_guard lock(g_paramMutex);
    g_params.view = view;
    g_params.tick = GetTickCount64();
}
