#include "render_fx.h"

#include "benthos.h"
#include "bubbles.h"
#include "drifters.h"
#include "dry_volumes.h"
#include "fauna.h"
#include "life_common.h"

#include "RE/N/NiAVObject.h"
#include "RE/P/PlayerCamera.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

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
constexpr std::uint64_t kTaaVtableId = 497712;           // CreationRendererPrivate::TemporalAA_idTech7RenderPass
constexpr std::uint64_t kDlssUpscaleVtableId = 496351;   // CreationRendererPrivate::DLSSUpscaleRenderPass
constexpr std::uint64_t kFsr2UpscaleVtableId = 497102;   // CreationRendererPrivate::FSR2UpscaleRenderPass
constexpr std::uint64_t kFsr3UpscaleVtableId = 497104;   // CreationRendererPrivate::FSR3UpscaleRenderPass
constexpr std::uint64_t kXessUpscaleVtableId = 496354;   // CreationRendererPrivate::XeSSUpscaleRenderPass
constexpr std::uint64_t kHdrCompositeVtableId = 483884;  // CreationRendererPrivate::HDRCompositeRenderPass
constexpr std::size_t kExecuteSlot = 7;
constexpr int kSceneSlot = 2;
constexpr int kDepthSlot = 6;
constexpr std::uint64_t kSceneKey = 0x1f;
constexpr std::uint64_t kDepthKey = 0x29;
constexpr UINT kRing = 64;
// the water's 52 (including lampBeam) + fishParams (4) + lifeParams (4) + camOffset (3) = 63;
// the root signature holds at most 64 DWORDs, the descriptor table takes one
constexpr UINT kFishConstants = 63;
constexpr UINT kFishSlots = 8;        // upload ring of fish instance buffers (frames in flight, generously)
constexpr UINT kFishVerts = 768;      // body 12 x 8 quads (576) + clade fins/flaps/spines/appendages (192)
constexpr UINT kFishTable = 8;        // per draw: depth, fish, probes, jellies, beings, bubbles, dryVols (SRV), results (UAV)
constexpr UINT kWaterTableSlots = 3;  // per draw: depth, scene copy, dryVols (SRV)
constexpr UINT kJellyVerts = 4320;    // bell 10 x 24 quads (1440) + 24 tentacles x 20 segments (2880)
constexpr UINT kBeingVerts = 1056;    // polyp/pen 930, hallucigenia 1008, wiwaxia 936, cucumber 792, opabinia 744
constexpr int kProbeEntries = Fauna::kMaxProbes + Drifters::kMax + Benthos::kSamples + Benthos::kSnaps;
constexpr UINT kProbeLag = 4;         // probe results are read this many frames after they were drawn
constexpr UINT kNumConstants = 52;    // 13 float4 shared with the creature passes (they copy these first)
constexpr UINT kWaterConstants = 56;  // + caus (seabed caustics), water pass only
constexpr D3D12_RESOURCE_STATES kSceneState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

using Execute = void (*)(void* pass, void* ctx, void* res, void* spare);
Execute g_origTaa = nullptr;
Execute g_origDlss = nullptr;
Execute g_origFsr2 = nullptr;
Execute g_origFsr3 = nullptr;
Execute g_origXess = nullptr;
Execute g_origHdr = nullptr;
std::atomic<ULONGLONG> g_lastTaaTick{ 0 };
std::atomic<ULONGLONG> g_lastUpscaleTick{ 0 };
Logger* g_logger = nullptr;
RenderFx::Config g_cfg;

// Live D3D12 resource states tracked from Starfield's own ResourceBarrier calls so fallback passes
// (DLSS/FSR2/FSR3/XeSS/HDRComposite when bTemporalAA_idTech7=0 & Motion Blur Off) always transition
// scene & depth from/to their exact current state.
SRWLOCK g_resStateLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> g_resStates;

bool lookupResourceState(ID3D12Resource* r, D3D12_RESOURCE_STATES& out)
{
    if (!r) return false;
    AcquireSRWLockShared(&g_resStateLock);
    const auto it = g_resStates.find(r);
    const bool found = it != g_resStates.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&g_resStateLock);
    return found;
}

D3D12_RESOURCE_STATES trackedResourceState(ID3D12Resource* r, D3D12_RESOURCE_STATES fallback)
{
    D3D12_RESOURCE_STATES st = fallback;
    return lookupResourceState(r, st) ? st : fallback;
}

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
    bool resetSeen = false;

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
    kResourceBarrier = 26,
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
        s.resetSeen = true;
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

void STDMETHODCALLTYPE hkResourceBarrier(GCL* cl, UINT n, const D3D12_RESOURCE_BARRIER* barriers)
{
    orig<void(STDMETHODCALLTYPE*)(GCL*, UINT, const D3D12_RESOURCE_BARRIER*)>(kResourceBarrier)(cl, n, barriers);
    if (!t_ours && barriers && n > 0 && n <= 128) {
        AcquireSRWLockExclusive(&g_resStateLock);
        if (g_resStates.size() > 2048) {
            g_resStates.clear();
        }
        for (UINT i = 0; i < n; ++i) {
            if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barriers[i].Transition.pResource &&
                (barriers[i].Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                 barriers[i].Transition.Subresource == 0)) {
                g_resStates[barriers[i].Transition.pResource] = barriers[i].Transition.StateAfter;
            }
        }
        ReleaseSRWLockExclusive(&g_resStateLock);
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
        { kResourceBarrier, reinterpret_cast<void*>(&hkResourceBarrier) },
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
Texture2D<float3> sceneTex : register(t1);   // a copy of the scene (refraction), when waves.w > 0
struct DryVol { float4 centerType; float4 axisXHalf; float4 axisYHalf; float4 axisZHalf; };
StructuredBuffer<DryVol> dryVols : register(t2);
SamplerState linearClamp : register(s0);
cbuffer Params : register(b0)
{
    float4 cNear;        // xyz view attenuation c (1/m), w near plane (m)
    float4 kdStr;        // xyz Kd (1/m, light coming down), w strength 0..1
    float4 inscDepth;    // xyz water colour at the camera depth, w camera depth below the surface (m)
    float4 sunDay;       // xyz direction towards the (refracted) sun, w daylight 0..1
    float4 surfGlint;    // xyz sky colour just below the surface, w glint brightness
    float4 row0;         // NiCamera worldToCam row 0 (xyz); w = volumetric lamp beam plume strength (0 = off)
    float4 row1;         // NiCamera worldToCam row 1 (xyz); w = active dry volume count (0..48)
    float4 row3;         // NiCamera worldToCam row 3 (xyz); w = 1 if camera is inside a dry hab interior
    float4 misc;         // x max distance, y time (s), z shafts 0..1, w shaft frequency (1/m)
    float4 camScreen;    // xy camera world xy (wrapped), z width, w height
    float4 misc2;        // x surface blend 0..1, y camera ok (0 = no; else 1 + shaft shadow strength), z wave steepness, w wave speed
    float4 waves;        // x wave frequency multiplier, yz wind direction (world xy), w refraction strength (0 = off)
    float4 lampBeam;     // xyz camera-relative lamp position, w lamp illumination strength on creatures (0 = off)
    float4 caus;         // seabed caustics: x strength (0 = off), y pattern frequency (1/m), z blur per metre of depth, w shadows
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

// Sunlight blocked above the water (piers, cliffs, hulls, rocks standing out), screen-space: from the point where a
// shaft enters the water (camera-relative, on the surface), step towards the sun in air and look for geometry above
// the surface in the way. Five contiguous geometric bands cover 0.58..24.5 m with no dead zones; smooth fades on
// wave-crest height, depth thickness, and viewport edges prevent popping. misc2.y = 1 + strength (0 = no camera).
float sunBlocked(float3 entry, float jitter)
{
    float strength = misc2.y - 1;
    if (strength <= 0) return 0;
    float2 sxy = sunDay.xy * 1.333;                    // back out of the water: sin(air) = 1.333 sin(water)
    float s2 = dot(sxy, sxy);
    float3 air = s2 < 0.98 ? float3(sxy, sqrt(1 - s2)) : normalize(float3(sxy, 0.14));
    float l3 = length(row3.xyz);
    float blocked = 0;
    const float reach[5] = { 0.85, 1.8, 3.8, 8.2, 17.5 };
    [unroll] for (int j = 0; j < 5; ++j)
    {
        if (blocked < 0.98)
        {
            float jStep = frac(jitter + j * 0.6180339);   // decorrelated per-band jitter (overlapping 0.58..24.5 m)
            float len = reach[j] * (0.68 + 0.72 * jStep);
            float3 q = entry + air * len;
            float w = dot(row3.xyz, q);
            if (w > 0.15 * l3)
            {
                float2 ndc = float2(dot(row0.xyz, q), dot(row1.xyz, q)) / w;
                float edge = max(abs(ndc.x), abs(ndc.y));
                if (edge < 1.0)
                {
                    int2 px = int2((ndc.x * 0.5 + 0.5) * camScreen.z, (0.5 - ndc.y * 0.5) * camScreen.w);
                    float raw = depthTex.Load(int3(px, 0));
                    if (raw > 0)
                    {
                        float zq = w / l3, zs = cNear.w / raw;
                        float dz = zq - zs;
                        float thick = 1.0 + len * 0.30;
                        if (dz > 0.12 && dz < thick)
                        {
                            float sceneZ = q.z * (zs / zq);
                            float aboveWater = smoothstep(inscDepth.w + 0.25, inscDepth.w + 0.85, sceneZ);
                            float depthFade = smoothstep(0.12, 0.35, dz) * smoothstep(thick, thick * 0.65, dz);
                            float edgeFade = smoothstep(1.0, 0.82, edge);
                            blocked = max(blocked, aboveWater * depthFade * edgeFade);
                        }
                    }
                }
            }
        }
    }
    return blocked * saturate(strength);
}

struct PSOut { float4 add : SV_Target0; float4 transmit : SV_Target1; };

bool rayDryInterval(DryVol v, float3 d, out float t0, out float t1)
{
    t0 = 0; t1 = 0;
    float3 c = v.centerType.xyz;
    float3 h = max(float3(v.axisXHalf.w, v.axisYHalf.w, v.axisZHalf.w), 0.05.xxx);
    // Cheap bounding-sphere reject before transforming into local coordinates (skips ~90% of volumes in 4 ALU ops).
    float r2 = dot(h, h);
    float proj = dot(c, d);
    float3 perp = c - d * proj;
    if (dot(perp, perp) > r2) return false;
    if (proj < 0.0 && proj * proj > r2) return false;

    float3 rel = -c;
    float3 o = float3(dot(rel, v.axisXHalf.xyz), dot(rel, v.axisYHalf.xyz), dot(rel, v.axisZHalf.xyz));
    float3 dir = float3(dot(d, v.axisXHalf.xyz), dot(d, v.axisYHalf.xyz), dot(d, v.axisZHalf.xyz));
    float shape = v.centerType.w;
    if (shape < 0.5)   // oriented box
    {
        float3 safeDir = float3(abs(dir.x) > 1e-6 ? dir.x : (dir.x >= 0 ? 1e-6 : -1e-6),
                                abs(dir.y) > 1e-6 ? dir.y : (dir.y >= 0 ? 1e-6 : -1e-6),
                                abs(dir.z) > 1e-6 ? dir.z : (dir.z >= 0 ? 1e-6 : -1e-6));
        float3 inv = 1.0 / safeDir;
        float3 a = (-h - o) * inv;
        float3 b = (h - o) * inv;
        float3 mn = min(a, b);
        float3 mx = max(a, b);
        t0 = max(max(mn.x, mn.y), mn.z);
        t1 = min(min(mx.x, mx.y), mx.z);
        return t1 > max(t0, 0.0);
    }
    if (shape < 1.5)   // vertical cylinder (round/hex habs & domes)
    {
        float z0 = -1e9, z1 = 1e9;
        if (abs(dir.z) > 1e-6)
        {
            float za = (-h.z - o.z) / dir.z;
            float zb = (h.z - o.z) / dir.z;
            z0 = min(za, zb);
            z1 = max(za, zb);
        }
        else if (abs(o.z) > h.z) return false;
        float2 u = o.xy / h.xy;
        float2 vd = dir.xy / h.xy;
        float qa = dot(vd, vd);
        float qb = dot(u, vd);
        float qc = dot(u, u) - 1.0;
        float c0 = -1e9, c1 = 1e9;
        if (qa > 1e-8)
        {
            float disc = qb * qb - qa * qc;
            if (disc < 0) return false;
            float s = sqrt(disc);
            c0 = (-qb - s) / qa;
            c1 = (-qb + s) / qa;
        }
        else if (qc > 0) return false;
        t0 = max(z0, c0);
        t1 = min(z1, c1);
        return t1 > max(t0, 0.0);
    }
    // sphere / ellipsoid
    float3 u = o / h;
    float3 vd = dir / h;
    float qa = dot(vd, vd);
    float qb = dot(u, vd);
    float qc = dot(u, u) - 1.0;
    float disc = qb * qb - qa * qc;
    if (disc < 0 || qa <= 1e-8) return false;
    float s = sqrt(disc);
    t0 = (-qb - s) / qa;
    t1 = (-qb + s) / qa;
    return t1 > max(t0, 0.0);
}

// Walk out through connected dry hab volumes starting at camera t = 0 (bridges <= 0.60 m doorway/corner seams and
// follows multi-module corridors up to 7 hops). Camera-containing volumes are sorted first on CPU, so interior pixels
// early-out on volume 0 in 1 iteration!
float dryExitDist(float3 d, float dist, int count)
{
    float tExit = 0.0;
    float stopAt = dist - 0.45;
    [loop] for (int iter = 0; iter < 7; ++iter)
    {
        float nextExit = tExit;
        [loop] for (int i = 0; i < count; ++i)
        {
            float t0, t1;
            if (rayDryInterval(dryVols[i], d, t0, t1))
            {
                if (t0 <= tExit + 0.60 && t1 > nextExit)
                {
                    nextExit = t1;
                    if (nextExit >= stopAt) return nextExit;
                }
            }
        }
        if (nextExit <= tExit + 1e-3) break;
        tExit = nextExit;
    }
    return tExit;
}

// When outside in water looking into a glass dome: if the hit point lies inside a dry volume, clamp water path at entry.
float clampOutsideDry(float3 d, float dist, int count)
{
    float best = dist;
    [loop] for (int i = 0; i < count; ++i)
    {
        float t0, t1;
        if (rayDryInterval(dryVols[i], d, t0, t1))
        {
            if (t0 > 0.0 && dist > t0 && dist <= t1 + 0.35)
                best = min(best, t0);
        }
    }
    return best;
}
)"
R"(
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
    // seabed caustics (2026-12-09): the scene point's own surface normal and pixel footprint, from screen derivatives
    // (taken here, outside any branch)
    float3 P = d * (viewZ / max(dot(d, fwd), 1e-3));          // camera-relative position of the scene point
    float3 dPx = ddx(P), dPy = ddy(P);
    float3 N = normalize(cross(dPx, dPy) + 1e-7);
    if (dot(N, d) > 0) N = -N;
    float footprint = (length(dPx.xy) + length(dPy.xy)) * caus.y;   // pattern cells per pixel

    // Dry interior / glass dome masking: if the camera is inside a submerged hab, everything inside the dry shell
    // (dist <= tStart) is untouched dry air; rays leaving through glass domes start underwater optics at tStart.
    int dryCount = (int)(row1.w + 0.5);
    bool dryCam = row3.w > 0.5 && dryCount > 0;
    float tStart = 0.0;
    float waterEnd = dist;
    if (dryCam)
    {
        tStart = dryExitDist(d, dist, dryCount);
        if (dist <= tStart + 0.45)
        {
            o.add = float4(0, 0, 0, 0);
            o.transmit = float4(1, 1, 1, 1);
            return o;
        }
    }
    else if (dryCount > 0 && raw > 0 && dist < 80.0)
    {
        waterEnd = clampOutsideDry(d, dist, dryCount);
    }

    float tSurf = d.z > 1e-4 ? h0 / d.z : 1e9;                // ray length to the surface
    bool beyondSurface = tSurf < dist + 0.3 && tSurf > tStart; // the pixel is the surface or something above it
    float path = max(min(waterEnd, tSurf) - tStart, 0.0);     // the underwater part of the ray
    float3 t = exp(-c * path);

    // in-scatter along the ray: each point is lit by the sun light reaching its depth hEntry - s*d.z:
    //   L = inscEntry * c / k * (1 - exp(-k * path)),  k = c - Kd * d.z
    float3 kd = kdStr.xyz;
    float3 inscBase = inscDepth.xyz * exp(kd * min(tStart * d.z, h0));
    float3 k = c - kd * d.z;
    float3 ek = exp(-k * path);
    float3 scatter = abs(k) > 1e-4 ? c / k * (1 - ek) : c * path;
    float3 insc = inscBase * scatter;

    // light shafts: sunlight focused by the waves into beams along the refracted sun direction. March the ray and
    // sample the focus pattern where each point's sun ray crossed the surface; nearby points weigh most.
    float3 sun = sunDay.xyz;
    float3 shaftLight = 0;
    if (misc.z > 0 && sunDay.w > 0 && sun.z > 0.05 && path > 0.05)
    {
        float span = min(path, 30.0);
        float jitter = ign(pos.xy);
        float acc = 0, wsum = 0, lit = 1;
        [loop] for (int i = 0; i < 16; ++i)
        {
            float sRel = (i + jitter) / 16 * span;
            float s = tStart + sRel;
            float3 p = d * s;                                       // relative to the camera
            float depthP = max(h0 - p.z, 0);
            float2 shift = sun.xy * (depthP / sun.z);
            float2 entry = camScreen.xy + p.xy + shift;
            float w = exp(-dot(c, 0.333.xxx) * sRel);               // fades with distance from entry
            float sharp = 1 / (1 + depthP * 0.05);                  // beams blur out with depth
            float f = focus(entry, misc.w, misc.y);
            // something above the water in the sun's way: no beams there, and a little darker than open water
            if (i <= 2 || i == 4 || i == 7 || i == 11)
                lit = 1 - sunBlocked(float3(p.xy + shift, h0), frac(jitter + i * 0.381966));
            acc += ((f - 0.2) * lit - 0.12 * (1 - lit)) * sharp * exp(-dot(kd, 0.333.xxx) * depthP) * w;
            wsum += w;
        }
        float beams = wsum > 0 ? acc / wsum : 0;
        float toward = 0.4 + 0.6 * pow(saturate(dot(d, sun)), 2);  // forward scattering: brightest looking sunward
        shaftLight = inscBase * beams * toward * misc.z * sunDay.w * 6.0 * (1 - exp(-dot(c, 0.333.xxx) * span));
    }

    // volumetric underwater lamp beam plume: 8 jittered steps along the view ray up to scene/surface depth (zero cost
    // when lamp is off or inside a dry hab). In 1st person, slightly offset the emitter right/down from the eye so
    // the cone reads with true 3D perspective; in 3rd person it originates directly at the diver's head.
    float3 beamLight = 0;
    if (!dryCam && row0.w > 0 && path > 0.28)
    {
        float3 right = normalize(row0.xyz);
        float3 camUp = normalize(row1.xyz);
        float3 origin = lampBeam.xyz;
        float fp = smoothstep(0.65, 0.30, length(origin));
        origin += (right * 0.14 - camUp * 0.12 + fwd * 0.08) * fp;
        float s0 = 0.25;
        float span = min(path, 16.0);
        float ds = (span - s0) / 8.0;
        float jitter = ign(pos.xy + float2(7.3, 13.7));
        float3 sc = clamp(c, 0.055.xxx, 0.45.xxx);
        float3 accB = 0;
        [unroll] for (int i = 0; i < 8; ++i)
        {
            float s = s0 + (i + jitter) * ds;
            float3 p = d * s;
            float3 rel = p - origin;
            float dl = max(length(rel), 0.1);
            float spot = dot(rel / dl, fwd);
            float cone = smoothstep(0.84, 0.965, spot) + 0.22 * smoothstep(0.62, 0.90, spot);
            if (cone > 1e-4)
            {
                float3 atten = exp(-c * (dl * 0.85 + s * 0.85));
                float falloff = 1.0 / (0.35 + 0.22 * dl * dl);
                float nearFade = smoothstep(0.25, 1.15, dl);
                float mote = 0.78 + 0.44 * vnoise((camScreen.xy + p.xy) * 1.4 + float2(p.z * 1.1, -misc.y * 0.18));
                accB += sc * atten * (cone * falloff * nearFade * mote * ds);
            }
        }
        float adapt = 0.45 + 0.55 * min(1.0, dot(inscDepth.xyz, 1.0.xxx) * 3.0 + 0.25);
        beamLight = accB * float3(0.92, 0.97, 1.0) * (0.28 * row0.w * adapt);
    }

    float3 add = max(insc + shaftLight + beamLight, 0);
    float3 mult = t;

    // seabed caustics: the light each point receives came through the surface at entry (along the refracted sun);
    // the wave focus pattern there (the shafts' own, finer) brightens it. Sharp in the shallows, blurring and fading
    // with depth, only on faces turned to the sun, none where something above the water shades it. A multiplier on
    // the scene (scene is R11G11B10_FLOAT: the dual-source factor is not clamped to 1).
    if (caus.x > 0 && sunDay.w > 0 && sun.z > 0.05 && !beyondSurface && raw > 0 && dist < misc.x * 0.98 &&
        waterEnd >= dist - 0.01)
    {
        float depthP = h0 - P.z;
        float facing = saturate(dot(N, sun));
        float aa = saturate(1.5 - footprint * 3);              // far / grazing: the pattern averages out
        if (depthP > 0.02 && facing > 0 && aa > 0)
        {
            float2 shift = sun.xy * (depthP / sun.z);
            float f = focus(camScreen.xy + P.xy + shift, caus.y, misc.y);
            float sharp = 1 / (1 + depthP * caus.z);
            float lit = caus.w > 0 ? 1 - sunBlocked(float3(P.xy + shift, h0), ign(pos.xy)) : 1;
            float g = caus.x * facing * sunDay.w * lit * sharp * aa * smoothstep(0.02, 0.4, depthP)
                      * exp(-dot(kd, 0.333.xxx) * depthP) * 2.5;
            mult *= 1 + g * (f - 0.15);
        }
    }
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
        float blend = misc2.x;
        if (waves.w > 0)
        {
            // refraction: what is above the surface shows through the tilted wave patch displaced (the copy of the
            // scene read at an offset along the patch's tilt, as it lies on screen), the colours split a little;
            // inside Snell's window, geometry above the water (finite depth there) replaces the flat sky colour
            float3 sx = normalize(row0.xyz), sy = normalize(row1.xyz);
            float3 tilt = n - float3(0, 0, 1);
            float2 off = float2(dot(tilt, sx), -dot(tilt, sy)) * waves.w * 0.08;
            float2 uv = pos.xy / camScreen.zw;
            float2 uvR = clamp(uv + off, 0.001, 0.999);
            float3 refr = float3(sceneTex.SampleLevel(linearClamp, uvR, 0).r,
                                 sceneTex.SampleLevel(linearClamp, clamp(uv + off * 1.04, 0.001, 0.999), 0).g,
                                 sceneTex.SampleLevel(linearClamp, clamp(uv + off * 1.08, 0.001, 0.999), 0).b);
            float rawR = depthTex.Load(int3(uvR * camScreen.zw, 0));
            float above = rawR > 0 && cNear.w / rawR < misc.x * 0.9 ? 1 : 0;   // geometry there, not the sky
            sky = lerp(sky, refr * (1 + rim + sparkle * 0.3), above);
            float3 surf = lerp(mirror, sky, win) + glint;
            add += surf * t * blend + refr * t * (1 - blend);
            mult = 0;
        }
        else
        {
            float3 surf = lerp(mirror, sky, win) + glint;
            add += surf * t * blend;
            mult = t * (1 - blend);
        }
    }

    // Dark aquatic menu theme: keep the full animated local-water effect (waves, rays, local colour) in the
    // background, while keeping 3D foreground menu objects (items, ships, planets) crisp and high-contrast.
    float menuDark = saturate(-lampBeam.w);
    if (menuDark > 0.0 && raw > 0.0 && viewZ < 5000.0)
    {
        float fg = lerp(1.0, 0.18, menuDark);
        mult = lerp(1.0.xxx, mult, fg);
        add *= fg;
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
struct DryVol { float4 centerType; float4 axisXHalf; float4 axisYHalf; float4 axisZHalf; };
StructuredBuffer<DryVol> dryVols : register(t6);
cbuffer Params : register(b0)
{
    float4 cNear;  float4 kdStr;  float4 inscDepth;  float4 sunDay;  float4 surfGlint;
    float4 row0;   float4 row1;   float4 row3;       float4 misc;    float4 camScreen;
    float4 misc2;  float4 waves;  float4 lampBeam;
    float4 fishParams;   // x brightness, y shimmer, z probe tag, w seabed shadow strength
    float4 lifeParams;   // x jelly glow, y seabed glow, z jelly brightness, w seabed brightness
    float3 camOffset;    // xyz worldToCam rows 0, 1, 3 applied to the camera position (translation)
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


// Light reaching a creature is white daylight filtered by the water above it (down = exp(-Kd * depth)): nearly
// white in the shallows, blue-green deeper. The water colour and the sky colour seen from below only set how bright
// it is, not its hue, or every creature turns blue-violet even a metre down; the distance haze adds the water colour.
float3 lightHue(float3 c, float3 down)
{
    const float3 lum = float3(0.2126, 0.7152, 0.0722);
    return down * (dot(c, lum) / max(dot(down, lum), 1e-4));
}
// The helmet light: a white spot from the diver's head along the view. Its light loses colour on the way out
// through the water; the way back to the eye is the usual fog. Up close and mid-range it reveals the vivid true
// colours that deep-water absorption hides.
float3 lampLight(float3 N, float3 wpos)
{
    if (lampBeam.w <= 0) return 0;
    float3 toL = lampBeam.xyz - wpos;
    float dl = max(length(toL), 0.05);
    float3 L = toL / dl;
    float spot = dot(-L, normalize(row3.xyz));
    float cone = smoothstep(0.72, 0.93, spot) + 0.22 * smoothstep(0.35, 0.75, spot);
    float3 reach = exp(-cNear.xyz * dl * 0.72) / (1 + 0.025 * dl * dl);
    return lampBeam.w * 4.8 * cone * reach * saturate(dot(N, L) * 0.78 + 0.22);
}
// Deep water: daylight fades (down = exp(-Kd * depth)), so life there shows by its own light. 0 above 8 m .. 1 at
// 38 m below the surface.
float deepness(float3 wpos) { return saturate((max(inscDepth.w - wpos.z, 0) - 8) / 30); }
// The water pass adds sunlight shafts along every view ray (kShader); creatures drawn after it must add the same
// shafts in front of them, or they look clearer than the seabed around them. Same pattern, same constants.
float hash(float2 p) { return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }
float vnoise(float2 p)
{
    float2 i = floor(p), f = frac(p);
    float2 u = f * f * (3 - 2 * f);
    return lerp(lerp(hash(i), hash(i + float2(1, 0)), u.x), lerp(hash(i + float2(0, 1)), hash(i + float2(1, 1)), u.x), u.y);
}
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
// Seabed caustics on creatures (2026-12-09): the water pass's own pattern at the point where this point's sunlight
// entered the surface; multiplies the direct sunlight only. The creature passes carry the caustic settings in water
// constants they never read: misc.x strength, misc2.x pattern frequency (1/m), misc2.z blur per metre of depth.
// No screen derivatives (callers branch): the pixel footprint is estimated from the distance.
float causticGain(float3 wpos)
{
    float3 sun = sunDay.xyz;
    if (misc.x <= 0 || sunDay.w <= 0 || sun.z <= 0.05) return 1;
    float depthP = inscDepth.w - wpos.z;
    if (depthP <= 0.02) return 1;
    float cells = length(wpos) * 1.4 / camScreen.w * misc2.x;   // pattern cells per pixel
    float aa = saturate(1.5 - cells * 3);
    if (aa <= 0) return 1;
    float f = focus(camScreen.xy + wpos.xy + sun.xy * (depthP / sun.z), misc2.x, misc.y);
    float g = misc.x * aa * smoothstep(0.02, 0.4, depthP) / (1 + depthP * misc2.z) * 3.0;
    return 1 + g * (f - 0.15);
}
float ign(float2 px) { return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715)))); }

// Sunlight blocked above the water (piers, cliffs, hulls, rocks standing out), screen-space: from the point where a
// shaft enters the water (camera-relative, on the surface), step towards the sun in air and look for geometry above
// the surface in the way. Five contiguous geometric bands cover 0.58..24.5 m with no dead zones; smooth fades on
// wave-crest height, depth thickness, and viewport edges prevent popping. misc2.y = 1 + strength (0 = no camera).
float sunBlocked(float3 entry, float jitter)
{
    float strength = misc2.y - 1;
    if (strength <= 0) return 0;
    float2 sxy = sunDay.xy * 1.333;                    // back out of the water: sin(air) = 1.333 sin(water)
    float s2 = dot(sxy, sxy);
    float3 air = s2 < 0.98 ? float3(sxy, sqrt(1 - s2)) : normalize(float3(sxy, 0.14));
    float l3 = length(row3.xyz);
    float blocked = 0;
    const float reach[5] = { 0.85, 1.8, 3.8, 8.2, 17.5 };
    [unroll] for (int j = 0; j < 5; ++j)
    {
        if (blocked < 0.98)
        {
            float jStep = frac(jitter + j * 0.6180339);   // decorrelated per-band jitter (overlapping 0.58..24.5 m)
            float len = reach[j] * (0.68 + 0.72 * jStep);
            float3 q = entry + air * len;
            float w = dot(row3.xyz, q);
            if (w > 0.15 * l3)
            {
                float2 ndc = float2(dot(row0.xyz, q), dot(row1.xyz, q)) / w;
                float edge = max(abs(ndc.x), abs(ndc.y));
                if (edge < 1.0)
                {
                    int2 px = int2((ndc.x * 0.5 + 0.5) * camScreen.z, (0.5 - ndc.y * 0.5) * camScreen.w);
                    float raw = depthTex.Load(int3(px, 0));
                    if (raw > 0)
                    {
                        float zq = w / l3, zs = cNear.w / raw;
                        float dz = zq - zs;
                        float thick = 1.0 + len * 0.30;
                        if (dz > 0.12 && dz < thick)
                        {
                            float sceneZ = q.z * (zs / zq);
                            float aboveWater = smoothstep(inscDepth.w + 0.25, inscDepth.w + 0.85, sceneZ);
                            float depthFade = smoothstep(0.12, 0.35, dz) * smoothstep(thick, thick * 0.65, dz);
                            float edgeFade = smoothstep(1.0, 0.82, edge);
                            blocked = max(blocked, aboveWater * depthFade * edgeFade);
                        }
                    }
                }
            }
        }
    }
    return blocked * saturate(strength);
}
float3 shaftsTo(float3 wpos, float2 px)
{
    float3 sun = sunDay.xyz;
    if (misc.z <= 0 || sunDay.w <= 0 || sun.z <= 0.05) return 0;
    float dist = max(length(wpos), 1e-3);
    float3 d = wpos / dist;
    float h0 = inscDepth.w;
    float3 c = cNear.xyz;
    float3 kd = kdStr.xyz;
    float span = min(dist, 30.0);
    float jitter = ign(px);
    float acc = 0, wsum = 0, lit = 1;
    [loop] for (int i = 0; i < 16; ++i)
    {
        float s = (i + jitter) / 16 * span;
        float3 p = d * s;
        float depthP = max(h0 - p.z, 0);
        float2 shift = sun.xy * (depthP / sun.z);
        float2 entry = camScreen.xy + p.xy + shift;
        float w = exp(-dot(c, 0.333.xxx) * s);
        float sharp = 1 / (1 + depthP * 0.05);
        if (i <= 2 || i == 4 || i == 7 || i == 11)
            lit = 1 - sunBlocked(float3(p.xy + shift, h0), frac(jitter + i * 0.381966));
        acc += ((focus(entry, misc.w, misc.y) - 0.2) * lit - 0.12 * (1 - lit)) * sharp *
               exp(-dot(kd, 0.333.xxx) * depthP) * w;
        wsum += w;
    }
    float beams = wsum > 0 ? acc / wsum : 0;
    float toward = 0.4 + 0.6 * pow(saturate(dot(d, sun)), 2);
    return inscDepth.xyz * beams * toward * misc.z * sunDay.w * 6.0 * (1 - exp(-dot(c, 0.333.xxx) * span)) * kdStr.w;
}
// Match the water pass's volumetric lamp plume in front of creatures so they sit naturally inside the beam (4 steps).
float3 lampPlumeTo(float3 wpos, float2 px)
{
    if (row0.w <= 0 || row3.w > 0.5) return 0;
    float dist = max(length(wpos), 1e-3);
    if (dist <= 0.28) return 0;
    float3 d = wpos / dist;
    float3 fwd = normalize(row3.xyz);
    float3 right = normalize(row0.xyz);
    float3 camUp = normalize(row1.xyz);
    float3 origin = lampBeam.xyz;
    float fp = smoothstep(0.65, 0.30, length(origin));
    origin += (right * 0.14 - camUp * 0.12 + fwd * 0.08) * fp;
    float s0 = 0.25, span = min(dist, 16.0);
    float ds = (span - s0) / 4.0;
    float jitter = ign(px + float2(7.3, 13.7));
    float3 c = cNear.xyz;
    float3 sc = clamp(c, 0.055.xxx, 0.45.xxx);
    float3 accB = 0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float s = s0 + (i + jitter) * ds;
        float3 p = d * s;
        float3 rel = p - origin;
        float dl = max(length(rel), 0.1);
        float spot = dot(rel / dl, fwd);
        float cone = smoothstep(0.84, 0.965, spot) + 0.22 * smoothstep(0.62, 0.90, spot);
        if (cone > 1e-4)
        {
            float3 atten = exp(-c * (dl * 0.85 + s * 0.85));
            float falloff = 1.0 / (0.35 + 0.22 * dl * dl);
            float nearFade = smoothstep(0.25, 1.15, dl);
            accB += sc * atten * (cone * falloff * nearFade * ds);
        }
    }
    float adapt = 0.45 + 0.55 * min(1.0, dot(inscDepth.xyz, 1.0.xxx) * 3.0 + 0.25);
    return accB * float3(0.92, 0.97, 1.0) * (0.28 * row0.w * adapt) * kdStr.w;
}

)"
R"(
// ---- swimmers (src/fauna.cpp): 5 evolutionary clades in one instanced draw (kFishVerts = 768) ----
//   0 Teleost (refined)    1 Placoderm (armored plaque fish)   2 Anomalocaris (metachronal flaps + arms + fan)
//   3 Pikaia (ribbon-fin)  4 Marella (spined arthropod)
static const uint S = 12;
static const uint R = 8;
static const uint BODY = S * R * 6;   // 576 body vertices; 576..767 = 192 appendage vertices (32 quads)
static const uint cu[6] = { 0, 1, 1, 0, 1, 0 };
static const uint cr[6] = { 0, 0, 1, 0, 1, 1 };

float fishProfile(float u)
{
    return pow(saturate(sin(3.14159 * u)), 0.58) * (1 - 0.52 * u * u);
}
float fishBend(uint plan, float u, float phase, float L)
{
    if (plan == 1)   // Placoderm: armored head carapace (u < 0.32) stays rigid; flexes behind neck joint
    {
        float flex = saturate((u - 0.32) / 0.68);
        return 0.075 * L * pow(flex, 1.5) * sin(phase - 4.8 * flex);
    }
    if (plan == 2) return 0.015 * L * u * sin(phase - 3.5 * u);            // Anomalocaris: flaps propel, trunk glides
    if (plan == 3) return 0.10 * L * (0.12 + 0.88 * u) * sin(phase - 6.8 * u);   // Pikaia: sinuous full-body S-wave
    if (plan == 4) return 0.045 * L * u * u * sin(phase - 5.0 * u);        // Marella: stiff cephalon, flexing thorax
    return 0.085 * L * (0.15 + u * u) * sin(phase - 5.4 * u);              // Teleost
}

// Helper: emit one quad vertex from 4 local corners p00, p10, p11, p01
float3 quadCorner(uint corner, float3 p00, float3 p10, float3 p11, float3 p01)
{
    uint iu = cu[corner], iv = cr[corner];
    return iv == 0 ? (iu == 0 ? p00 : p10) : (iu == 0 ? p01 : p11);
}

VSOut VS(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    Fish f = fishes[iid];
    uint plan = min((uint)floor(f.belly.w), 4u);
    float L = f.pos.w;
    float H0 = f.shape.x * L * 0.5;
    float phase = f.dir.w;
    float3 lp = 0, ln = float3(0, 1, 0);
    float u = 0, fin = 0;
    bool degen = false;

    if (vid < BODY)
    {
        uint quad = vid / 6, corner = vid % 6;
        uint s = quad / R, r = quad % R;
        u = (s + cu[corner]) / (float)S;
        float th = (r + cr[corner]) / (float)R * 6.28318;
        float ct = cos(th), st = sin(th);
        float b = fishBend(plan, u, phase, L);
        if (plan == 1)   // Placoderm: broad flattened horseshoe cephalic shield + dorsal ridge + tapering trunk
        {
            float shield = exp(-pow((u - 0.19) / 0.17, 2));
            float bh = H0 * pow(saturate(sin(3.14159 * u)), 0.52) * (1 - 0.58 * u * u);
            float w = bh * (0.62 + 1.55 * shield);
            float z = bh * (st < 0 ? st * 0.55 : st * (1.18 + 0.25 * shield));
            if (st > 0.7) z += 0.018 * L * ((st - 0.7) / 0.3) * (1 - 0.6 * u);
            lp = float3(L * (0.5 - u), w * ct + b, z);
            ln = normalize(float3(u < 0.2 ? (0.2 - u) * max(bh, w) * 6 : 0, max(bh, 1e-4) * ct, max(w, 1e-4) * st) + 1e-6);
        }
        else if (plan == 2)   // Anomalocaris: flattened segmented oval trunk with subtle vertical pitch ripple
        {
            float env = pow(saturate(sin(3.14159 * u)), 0.52);
            float seg = 1 + 0.05 * sin(u * f.shape.w * 6.28318) * (1 - abs(2 * u - 1));
            float w = 0.115 * L * env * seg;
            float h = 0.055 * L * env * seg;
            float zw = 0.014 * L * sin(phase - 4.5 * u) * u;
            lp = float3(L * (0.46 - u * 0.88), w * ct + b, h * st + zw);
            ln = normalize(float3(u < 0.15 ? (0.15 - u) * w * 6 : 0, max(h, 1e-4) * ct, max(w, 1e-4) * st) + 1e-6);
        }
        else if (plan == 3)   // Pikaia: slender laterally compressed lancelet blade
        {
            float env = pow(saturate(sin(3.14159 * u)), 0.52);
            float h = H0 * env * (1 - 0.35 * u);
            float w = h * f.shape.y;
            lp = float3(L * (0.5 - u), w * ct + b, h * st);
            ln = normalize(float3(u < 0.18 ? (0.18 - u) * h * 6 : 0, max(h, 1e-4) * ct, max(w, 1e-4) * st) + 1e-6);
        }
        else if (plan == 4)   // Marella: arched segmented cephalic shield tapering into narrow thorax
        {
            float head = exp(-pow((u - 0.16) / 0.16, 2));
            float cap = pow(saturate(sin(3.14159 * u)), 0.45);
            float seg = 1 + 0.08 * sin(u * f.shape.w * 6.28318);
            float w = L * cap * (0.04 + 0.17 * head + 0.09 * (1 - u) * seg) * (1 - 0.72 * pow(u, 2.2));
            float h = L * cap * (0.045 + 0.04 * head) * (1 - 0.62 * u) * seg;
            float z = h * (st < 0 ? 0.35 * st : st * 1.15);
            lp = float3(L * (0.45 - u * 0.90), w * ct + b, z);
            ln = normalize(float3(u < 0.18 ? (0.18 - u) * w * 5 : 0, max(h, 1e-4) * ct, max(w, 1e-4) * st) + 1e-6);
        }
        else   // Teleost: classic countershaded streamlined profile (closed smooth nose)
        {
            float h = H0 * fishProfile(u);
            float w = h * f.shape.y;
            lp = float3(L * (0.5 - u), w * ct + b, h * st);
            float nose = u < 0.2 ? (0.2 - u) / 0.2 * max(h, w) * 1.5 : 0;
            ln = normalize(float3(nose, max(h, 1e-4) * ct, max(w, 1e-4) * st) + 1e-6);
        }
    }
    else
    {
        fin = 1;
        uint k = vid - BODY;
        uint q = k / 6, corner = k % 6;
        float tl = f.shape.z * L;
        float x0 = -0.5 * L;
        if (plan == 0)   // Teleost: forked/lunate tail (2 quads), dorsal (1), anal (1), pectorals (2) = 6 quads
        {
            if (q < 2)
            {
                float sgn = q == 0 ? 1 : -1;
                float b0 = fishBend(0, 1.0, phase, L), b1 = fishBend(0, 1.18, phase, L), b2 = fishBend(0, 1.38, phase, L);
                lp = quadCorner(corner,
                                float3(x0, b0, 0),
                                float3(x0 - tl * 0.55, b1, 0),
                                float3(x0 - tl, b2, sgn * 0.78 * tl),
                                float3(x0 - tl * 0.24, b1, sgn * 0.26 * tl));
                u = 1.15;
            }
            else if (q == 2)   // dorsal fin
            {
                float b0 = fishBend(0, 0.28, phase, L), b1 = fishBend(0, 0.68, phase, L);
                lp = quadCorner(corner,
                                float3(L * 0.22, b0, H0 * fishProfile(0.28)),
                                float3(L * -0.18, b1, H0 * fishProfile(0.68)),
                                float3(L * -0.08, b1, H0 * fishProfile(0.58) + 0.42 * tl),
                                float3(L * 0.14, b0, H0 * fishProfile(0.36) + 0.50 * tl));
                u = 0.48;
            }
            else if (q == 3)   // anal fin
            {
                float b0 = fishBend(0, 0.58, phase, L), b1 = fishBend(0, 0.80, phase, L);
                lp = quadCorner(corner,
                                float3(L * -0.08, b0, -H0 * fishProfile(0.58)),
                                float3(L * -0.30, b1, -H0 * fishProfile(0.80)),
                                float3(L * -0.24, b1, -H0 * fishProfile(0.74) - 0.26 * tl),
                                float3(L * -0.12, b0, -H0 * fishProfile(0.62) - 0.22 * tl));
                u = 0.68;
            }
            else if (q < 6)    // paired pectoral fins
            {
                float sgn = q == 4 ? 1 : -1;
                float u0 = 0.26, b0 = fishBend(0, u0, phase, L), b1 = fishBend(0, u0 + 0.16, phase, L);
                float w0 = H0 * fishProfile(u0) * f.shape.y * 0.85;
                lp = quadCorner(corner,
                                float3(L * (0.5 - u0), sgn * w0 + b0, -0.35 * H0),
                                float3(L * (0.5 - u0 - 0.12), sgn * w0 + b1, -0.25 * H0),
                                float3(L * (0.5 - u0 - 0.22), sgn * (w0 + 0.16 * L) + b1, -0.45 * H0),
                                float3(L * (0.5 - u0 - 0.12), sgn * (w0 + 0.24 * L) + b0, -0.58 * H0));
                ln = float3(0, 0, 1);
                u = 0.34;
            }
            else degen = true;
        }
        else if (plan == 1)   // Placoderm: asymmetric heterocercal tail (2), dorsal crest (1), armored pectoral spines (2)
        {
            if (q == 0)   // long swept upper heterocercal lobe
            {
                float b0 = fishBend(1, 0.95, phase, L), b1 = fishBend(1, 1.12, phase, L), b2 = fishBend(1, 1.38, phase, L);
                lp = quadCorner(corner,
                                float3(x0 + 0.03 * L, b0, 0.01 * L),
                                float3(x0 - tl * 0.35, b1, -0.02 * tl),
                                float3(x0 - tl * 0.78, b2, 0.16 * tl),
                                float3(x0 - tl * 1.15, b2, 0.54 * tl));
                u = 1.2;
            }
            else if (q == 1)   // smaller lower lobe
            {
                float b0 = fishBend(1, 0.96, phase, L), b1 = fishBend(1, 1.15, phase, L);
                lp = quadCorner(corner,
                                float3(x0 + 0.02 * L, b0, -0.01 * L),
                                float3(x0 - tl * 0.35, b1, -0.02 * tl),
                                float3(x0 - tl * 0.52, b1, -0.34 * tl),
                                float3(x0 - tl * 0.18, b0, -0.22 * tl));
                u = 1.15;
            }
            else if (q == 2)   // low armored dorsal plate crest
            {
                float b0 = fishBend(1, 0.44, phase, L), b1 = fishBend(1, 0.72, phase, L);
                lp = quadCorner(corner,
                                float3(L * 0.06, b0, H0 * 0.85),
                                float3(L * -0.22, b1, H0 * 0.52),
                                float3(L * -0.18, b1, H0 * 0.52 + 0.065 * L),
                                float3(L * 0.00, b0, H0 * 0.85 + 0.075 * L));
                u = 0.56;
                fin = 0;   // shade with armor plates
            }
            else if (q < 5)   // rigid Bothriolepis swept armored pectoral spines
            {
                float sgn = q == 3 ? 1 : -1;
                lp = quadCorner(corner,
                                float3(L * 0.26, sgn * 0.12 * L, -0.02 * L),
                                float3(L * 0.14, sgn * 0.10 * L, -0.03 * L),
                                float3(L * -0.02, sgn * 0.29 * L, -0.055 * L),
                                float3(L * 0.12, sgn * 0.24 * L, -0.025 * L));
                ln = float3(0, 0, 1);
                u = 0.32;
                fin = 0;   // armored
            }
            else degen = true;
        }
        else if (plan == 2)   // Anomalocaris: 18 lateral metachronal flaps, 5 tail fan blades, 8 arm segs, 1 eye pair = 32 quads
)"
R"(
        {
            if (q < 18)
            {
                float sgn = (q % 2) == 0 ? 1 : -1;
                uint fl = q / 2;   // 0..8 front to back
                float u0 = 0.18 + fl * 0.072, u1 = u0 + 0.095;
                float env = sin(3.14159 * (fl + 1) / 10.0);
                float span = (0.14 + 0.17 * env) * L;
                // Metachronal wave running head-to-tail along the overlapping flaps!
                float w0 = sin(phase * 0.85 - fl * 0.72) * 0.052 * L * env;
                float w1 = sin(phase * 0.85 - (fl + 0.8) * 0.72) * 0.052 * L * env;
                float yr = 0.085 * L * pow(saturate(sin(3.14159 * u0)), 0.52);
                lp = quadCorner(corner,
                                float3(L * (0.46 - u0 * 0.88), sgn * yr, 0),
                                float3(L * (0.46 - u1 * 0.88), sgn * yr * 0.95, 0),
                                float3(L * (0.46 - (u1 + 0.03) * 0.88), sgn * (yr + span * 0.92), w1),
                                float3(L * (0.46 - (u0 + 0.02) * 0.88), sgn * (yr + span), w0));
                ln = normalize(float3(0, -sgn * 0.2, 1));
                u = u0;
            }
            else if (q < 23)   // 5-blade trilobed tail fan
            {
                int bIdx = (int)(q - 18) - 2;   // -2 .. +2
                float ang = bIdx * 0.40;
                float al = ang - 0.18, ar = ang + 0.18;
                float rf = (abs(bIdx) == 1 ? 0.25 : 0.21) * L;
                float dz = abs(bIdx) * 0.022 * L;
                float xt = L * (0.46 - 0.88);
                lp = quadCorner(corner,
                                float3(xt + 0.02 * L, 0, 0),
                                float3(xt - rf * cos(al), rf * sin(al), dz),
                                float3(xt - rf * 1.08 * cos(ang), rf * 1.08 * sin(ang), dz * 1.2),
                                float3(xt - rf * cos(ar), rf * sin(ar), dz));
                ln = float3(0, 0, 1);
                u = 1.05;
            }
            else if (q < 31)   // twin curved segmented frontal grasping appendages (4 segments each)
            {
                uint arm = (q - 23) / 4, seg = (q - 23) % 4;
                float sgn = arm == 0 ? 1 : -1;
                float s0 = seg * 0.25, s1 = (seg + 1) * 0.25;
                float curl = 0.15 * sin(phase * 0.35);
                float3 c0 = float3(0.45 * L + 0.16 * L * sin(s0 * (2.0 + curl)),
                                   sgn * (0.045 * L + 0.025 * L * sin(s0 * 2.4)),
                                   -0.01 * L - 0.10 * L * pow(s0, 1.7));
                float3 c1 = float3(0.45 * L + 0.16 * L * sin(s1 * (2.0 + curl)),
                                   sgn * (0.045 * L + 0.025 * L * sin(s1 * 2.4)),
                                   -0.01 * L - 0.10 * L * pow(s1, 1.7));
                float r0 = 0.022 * L * (1 - 0.65 * s0), r1 = 0.022 * L * (1 - 0.65 * s1);
                lp = quadCorner(corner,
                                c0 + float3(0, 0, r0), c1 + float3(0, 0, r1),
                                c1 - float3(0, 0, r1), c0 - float3(0, 0, r0));
                ln = float3(0, sgn, 0.3);
                u = 0.05;
                fin = 0;   // chitin shaded
            }
            else   // stalked eyes (q == 31, two triangles = left & right eye stalks)
            {
                float sgn = corner < 3 ? 1 : -1;
                uint c = corner % 3;
                float3 ec = float3(0.39 * L, sgn * 0.105 * L, 0.036 * L);
                float er = 0.024 * L;
                float3 offs[3] = { float3(er, 0, 0), float3(-er, 0, er), float3(-er, 0, -er) };
                lp = ec + offs[c];
                ln = float3(0, sgn, 0.5);
                u = 0.02;
                fin = 2;   // dark glossy eye marker
            }
        }
        else if (plan == 3)   // Pikaia: continuous dorsal + ventral fin-folds (24 quads) + twin head antennae (8 quads)
        {
            if (q < 24)
            {
                float sgn = q < 12 ? 1 : -1;
                uint sg = q % 12;
                float u0 = sg / 12.0, u1 = (sg + 1) / 12.0;
                float b0 = fishBend(3, u0, phase, L), b1 = fishBend(3, u1, phase, L);
                float h0 = H0 * pow(saturate(sin(3.14159 * u0)), 0.52) * (1 - 0.35 * u0);
                float h1 = H0 * pow(saturate(sin(3.14159 * u1)), 0.52) * (1 - 0.35 * u1);
                float fh0 = (0.042 + 0.055 * sin(3.14159 * u0)) * L * (0.25 + 0.75 * u0);
                float fh1 = (0.042 + 0.055 * sin(3.14159 * u1)) * L * (0.25 + 0.75 * u1);
                float rw0 = 0.016 * L * sin(phase - 8.2 * u0), rw1 = 0.016 * L * sin(phase - 8.2 * u1);
                lp = quadCorner(corner,
                                float3(L * (0.5 - u0), b0, sgn * h0 * 0.9),
                                float3(L * (0.5 - u1), b1, sgn * h1 * 0.9),
                                float3(L * (0.5 - u1), b1 + rw1, sgn * (h1 + fh1)),
                                float3(L * (0.5 - u0), b0 + rw0, sgn * (h0 + fh0)));
                u = 0.5 * (u0 + u1);
            }
            else if (q < 32)   // twin sweeping head antennae (4 segments each)
            {
                uint ant = (q - 24) / 4, sg = (q - 24) % 4;
                float sgn = ant == 0 ? 1 : -1;
                float s0 = sg * 0.25, s1 = (sg + 1) * 0.25;
                float b0 = fishBend(3, 0, phase, L);
                float3 p0 = float3(0.48 * L + 0.14 * L * s0 - 0.05 * L * s0 * s0,
                                   b0 + sgn * (0.012 * L + 0.11 * L * pow(s0, 1.3)),
                                   0.02 * L + 0.05 * L * sin(s0 * 2.2));
                float3 p1 = float3(0.48 * L + 0.14 * L * s1 - 0.05 * L * s1 * s1,
                                   b0 + sgn * (0.012 * L + 0.11 * L * pow(s1, 1.3)),
                                   0.02 * L + 0.05 * L * sin(s1 * 2.2));
                float r0 = 0.009 * L * (1 - 0.75 * s0), r1 = 0.009 * L * (1 - 0.75 * s1);
                lp = quadCorner(corner,
                                p0 + float3(0, 0, r0), p1 + float3(0, 0, r1),
                                p1 - float3(0, 0, r1), p0 - float3(0, 0, r0));
                u = 0.02;
            }
            else degen = true;
        }
        else   // Marella: 4 long curved swept-back cephalic spines (6 segs each = 24 quads) + split telson (2 quads)
        {
            if (q < 24)
            {
                uint spIdx = q / 6, sg = q % 6;
                float sgn = (spIdx % 2) == 0 ? 1 : -1;
                bool upper = spIdx >= 2;
                float spread = upper ? 0.24 : 0.34;
                float lift = upper ? 0.13 : 0.05;
                float slen = upper ? 0.64 : 0.78;
                float s0 = sg / 6.0, s1 = (sg + 1) / 6.0;
                float3 p0 = float3(0.36 * L - slen * L * s0, sgn * (0.06 * L + spread * L * sin(s0 * 1.9)),
                                   0.02 * L + lift * L * sin(s0 * 2.1));
                float3 p1 = float3(0.36 * L - slen * L * s1, sgn * (0.06 * L + spread * L * sin(s1 * 1.9)),
                                   0.02 * L + lift * L * sin(s1 * 2.1));
                float r0 = 0.017 * L * (1 - 0.82 * s0), r1 = 0.017 * L * (1 - 0.82 * s1);
                lp = quadCorner(corner,
                                p0 + float3(0, 0, r0), p1 + float3(0, 0, r1),
                                p1 - float3(0, 0, r1), p0 - float3(0, 0, r0));
                ln = float3(0, sgn * 0.4, 0.9);
                u = s0;
            }
            else if (q < 26)   // split telson fork
            {
                float sgn = q == 24 ? 1 : -1;
                float xt = -0.45 * L;
                float b0 = fishBend(4, 1.0, phase, L), b1 = fishBend(4, 1.22, phase, L);
                lp = quadCorner(corner,
                                float3(xt + 0.02 * L, b0, 0),
                                float3(xt - 0.06 * L, b0 + sgn * 0.02 * L, 0),
                                float3(xt - 0.24 * L, b1 + sgn * 0.12 * L, 0),
                                float3(xt - 0.20 * L, b1 + sgn * 0.16 * L, 0.01 * L));
                ln = float3(0, 0, 1);
                u = 1.1;
            }
            else degen = true;
        }
    }
    VSOut o;
    if (degen)
    {
        o.pos = float4(0, 0, 0, 1);
        o.wpos = 0; o.n = float3(0, 0, 1); o.u = 0; o.id = iid; o.fin = 0;
        return o;
    }
    float3 fw = f.dir.xyz;
    float3 side = cross(float3(0, 0, 1), fw);
    side = length(side) < 1e-3 ? float3(0, 1, 0) : normalize(side);
    float3 up = cross(fw, side);
    float3 wr = f.pos.xyz + fw * lp.x + side * lp.y + up * lp.z;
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
)"
R"(
bool pointInAnyDry(float3 p)
{
    int count = (int)(row1.w + 0.5);
    if (count <= 0) return false;
    [loop] for (int i = 0; i < count; ++i)
    {
        DryVol v = dryVols[i];
        float3 d = p - v.centerType.xyz;
        float3 h = max(float3(v.axisXHalf.w, v.axisYHalf.w, v.axisZHalf.w), 0.05.xxx);
        if (dot(d, d) > dot(h, h)) continue;
        float3 l = float3(dot(d, v.axisXHalf.xyz), dot(d, v.axisYHalf.xyz), dot(d, v.axisZHalf.xyz));
        if (v.centerType.w < 0.5)
        {
            if (abs(l.x) <= h.x && abs(l.y) <= h.y && abs(l.z) <= h.z) return true;
        }
        else if (v.centerType.w < 1.5)
        {
            float2 u = l.xy / h.xy;
            if (abs(l.z) <= h.z && dot(u, u) <= 1.0) return true;
        }
        else
        {
            float3 u = l / h;
            if (dot(u, u) <= 1.0) return true;
        }
    }
    return false;
}

bool rayDryIntervalF(DryVol v, float3 d, out float t0, out float t1)
{
    t0 = 0; t1 = 0;
    float3 c = v.centerType.xyz;
    float3 h = max(float3(v.axisXHalf.w, v.axisYHalf.w, v.axisZHalf.w), 0.05.xxx);
    float r2 = dot(h, h);
    float proj = dot(c, d);
    float3 perp = c - d * proj;
    if (dot(perp, perp) > r2) return false;
    if (proj < 0.0 && proj * proj > r2) return false;

    float3 rel = -c;
    float3 o = float3(dot(rel, v.axisXHalf.xyz), dot(rel, v.axisYHalf.xyz), dot(rel, v.axisZHalf.xyz));
    float3 dir = float3(dot(d, v.axisXHalf.xyz), dot(d, v.axisYHalf.xyz), dot(d, v.axisZHalf.xyz));
    if (v.centerType.w < 0.5)
    {
        float3 sd = float3(abs(dir.x) > 1e-6 ? dir.x : (dir.x >= 0 ? 1e-6 : -1e-6),
                           abs(dir.y) > 1e-6 ? dir.y : (dir.y >= 0 ? 1e-6 : -1e-6),
                           abs(dir.z) > 1e-6 ? dir.z : (dir.z >= 0 ? 1e-6 : -1e-6));
        float3 inv = 1.0 / sd;
        float3 a = (-h - o) * inv, b = (h - o) * inv;
        float3 mn = min(a, b), mx = max(a, b);
        t0 = max(max(mn.x, mn.y), mn.z);
        t1 = min(min(mx.x, mx.y), mx.z);
        return t1 > max(t0, 0.0);
    }
    if (v.centerType.w < 1.5)
    {
        float z0 = -1e9, z1 = 1e9;
        if (abs(dir.z) > 1e-6) { float za = (-h.z - o.z) / dir.z, zb = (h.z - o.z) / dir.z; z0 = min(za, zb); z1 = max(za, zb); }
        else if (abs(o.z) > h.z) return false;
        float2 u = o.xy / h.xy, vd = dir.xy / h.xy;
        float qa = dot(vd, vd), qb = dot(u, vd), qc = dot(u, u) - 1.0;
        float c0 = -1e9, c1 = 1e9;
        if (qa > 1e-8) { float disc = qb * qb - qa * qc; if (disc < 0) return false; float s = sqrt(disc); c0 = (-qb - s) / qa; c1 = (-qb + s) / qa; }
        else if (qc > 0) return false;
        t0 = max(z0, c0); t1 = min(z1, c1);
        return t1 > max(t0, 0.0);
    }
    float3 u = o / h, vd = dir / h;
    float qa = dot(vd, vd), qb = dot(u, vd), qc = dot(u, u) - 1.0;
    float disc = qb * qb - qa * qc;
    if (disc < 0 || qa <= 1e-8) return false;
    float s = sqrt(disc);
    t0 = (-qb - s) / qa; t1 = (-qb + s) / qa;
    return t1 > max(t0, 0.0);
}

float dryStartDistF(float3 wpos, float dist)
{
    int count = (int)(row1.w + 0.5);
    if (row3.w < 0.5 || count <= 0) return 0.0;
    float3 d = wpos / max(dist, 1e-4);
    float tExit = 0.0;
    float stopAt = dist - 0.05;
    [loop] for (int iter = 0; iter < 7; ++iter)
    {
        float nextExit = tExit;
        [loop] for (int i = 0; i < count; ++i)
        {
            float t0, t1;
            if (rayDryIntervalF(dryVols[i], d, t0, t1))
            {
                if (t0 <= tExit + 0.60 && t1 > nextExit)
                {
                    nextExit = t1;
                    if (nextExit >= stopAt) return nextExit;
                }
            }
        }
        if (nextExit <= tExit + 1e-3) break;
        tExit = nextExit;
    }
    return tExit;
}

float4 PS(VSOut i) : SV_Target
{
    float raw = depthTex.Load(int3(i.pos.xy, 0));
    if (i.pos.z < raw) discard;   // behind the scene
    if (pointInAnyDry(i.wpos)) discard;   // never clip inside a dry hab
    Fish f = fishes[i.id];
    uint plan = min((uint)floor(f.belly.w), 4u);
    float seed = frac(f.belly.w);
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

    float top = saturate(0.5 + 0.8 * dot(N, float3(0, 0, 1)));
    float3 albedo = lerp(f.belly.rgb, f.back.rgb, top);
    if (i.fin > 1.5)   // glossy dark eye (Anomalocaris)
    {
        albedo = float3(0.03, 0.05, 0.06);
    }
    else if (plan == 1)   // Placoderm: polygonal bony armor plates / suture lines on head & trunk
    {
        if (i.fin > 0.5) albedo = lerp(f.back.rgb, f.belly.rgb, 0.35) * 0.85;
        else
        {
            float2 pg = float2(i.u * f.shape.w, top * 5.0);
            float2 cell = floor(pg), fc = frac(pg);
            // staggered hexagonal/polygonal plate sutures
            float stagger = (frac(cell.y * 0.5) > 0.25) ? 0.5 : 0.0;
            float2 fp = frac(pg + float2(stagger, 0)) - 0.5;
            float edge = max(abs(fp.x), abs(fp.y) * 0.85 + abs(fp.x) * 0.35);
            float suture = smoothstep(0.39, 0.48, edge);
            albedo *= lerp(1.06, 0.38, suture * (i.u < 0.42 ? 1.0 : 0.65));
            // subtle dark dorsal eye orbits near u ~ 0.14
            float eye = smoothstep(0.055, 0.025, length(float2(i.u - 0.14, top - 0.72)));
            albedo = lerp(albedo, float3(0.04, 0.04, 0.04), eye * 0.85);
        }
    }
    else if (plan == 2)   // Anomalocaris: segmented chitin trunk bands + translucent warm-edged flaps
    {
        if (i.fin > 0.5) albedo = lerp(f.belly.rgb, f.back.rgb, 0.45);
        else
        {
            float band = smoothstep(-0.2, 0.5, sin(i.u * f.shape.w * 6.28318));
            albedo *= lerp(0.55, 1.1, band);
        }
    }
    else if (plan == 3)   // Pikaia: delicate chevron myomere segments + opalescent translucent fin-fold
    {
        if (i.fin > 0.5) albedo = lerp(f.belly.rgb, float3(0.75, 0.96, 0.95), 0.35);
        else
        {
            float chev = sin((i.u + abs(top - 0.5) * 0.35) * f.shape.w * 6.28318);
            albedo *= lerp(0.62, 1.08, smoothstep(-0.2, 0.5, chev));
        }
    }
    else if (plan == 4)   // Marella: segmented armored carapace + bright spines
    {
        if (i.fin > 0.5) albedo = lerp(f.belly.rgb, f.back.rgb, 0.25) * 1.1;
        else
        {
            float seg = smoothstep(-0.3, 0.4, sin(i.u * f.shape.w * 6.28318));
            albedo *= lerp(0.48, 1.08, seg);
        }
    }
    else   // Teleost: countershaded body + optional bars
    {
        if (i.fin > 0.5) albedo = lerp(f.back.rgb, f.belly.rgb, 0.3) * 0.85;
        else if (f.shape.w > 0)
        {
            float st = frac(i.u * f.shape.w + seed * 7);
            albedo *= lerp(1, 0.45, smoothstep(0.35, 0.45, st) * smoothstep(0.75, 0.65, st) * top);
        }
    }
    float3 ambient = lightHue(inscDepth.xyz * 0.5 + skyBelow * 0.12 * down * saturate(N.z * 0.5 + 0.5), down);
    float3 diffuse = lightHue(skyBelow * 0.35 * down, down) * saturate(dot(N, sun)) * day * causticGain(i.wpos);
    float3 col = albedo * (ambient + diffuse + lampLight(N, i.wpos)) * fishParams.x;

    // iridescent scales / metallic chitin sheen (flashes in sunlight AND under the diver's helmet lamp!)
    float ndv = saturate(dot(N, V));
    float3 film = 0.5 + 0.5 * cos(6.28318 * ((1 - ndv) * 1.6 + seed + float3(0, 0.33, 0.67)));
    float3 r = reflect(-V, N);
    float spec = pow(saturate(dot(r, sun)), 30) * day * 3 + pow(saturate(r.z), 4) * 0.25;
    float iridGain = (plan == 4 || plan == 3) ? 1.25 : (plan == 1 ? 0.55 : 1.0);
    col += film * (skyBelow * down * spec + inscDepth.xyz * pow(1 - ndv, 3) * 0.6 +
                   lampLight(N, i.wpos) * pow(1 - ndv, 2) * 0.35) * f.back.w * fishParams.y * iridGain *
           (i.fin > 0.5 && plan != 3 ? 0.35 : 1.0);

    // deep water: many species carry bioluminescent photophores along the flank (or glowing fin margin for Pikaia)
    float deep = deepness(i.wpos);
    if (deep > 0 && i.fin < 0.5 && seed > 0.30)
    {
        float dots = smoothstep(0.22, 0.08, abs(frac(i.u * (8 + 6 * seed)) - 0.5));
        float row = smoothstep(0.14, 0.04, abs(top - 0.32)) * step(0.12, i.u) * step(i.u, 0.92);
        float3 photo = lerp(float3(0.35, 0.85, 1.0), saturate(f.belly.rgb * 1.5), 0.35);
        col += photo * dots * row * deep * 1.6;
    }

    // the water between the eye (or glass dome exit) and the fish (as the water pass)
    float tStart = dryStartDistF(i.wpos, d);
    if (d <= tStart + 0.05) discard;
    float dw = max(d - tStart, 1e-3);
    float3 c = cNear.xyz;
    float3 T = exp(-c * dw);
    float3 k = c - kd * (i.wpos.z / d);
    float3 inscBase = inscDepth.xyz * exp(kd * min(tStart * (i.wpos.z / d), inscDepth.w));
    float3 scatter = abs(k) > 1e-4 ? c / k * (1 - exp(-k * dw)) : c * dw;
    float3 fogged = col * T + inscBase * scatter;
    return float4(max(lerp(col, fogged, kdStr.w) + shaftsTo(i.wpos, i.pos.xy) + lampPlumeTo(i.wpos, i.pos.xy), 0), 1);
}

)"
R"(
// ---- shared by jellies and seabed beings ----
struct Jelly { float4 pos; float4 axis; float4 vel; float4 tint; float4 glow; float4 shape; float4 form; };
struct Being { float4 pos; float4 up; float4 fwd; float4 colA; float4 colB; float4 shape; };
StructuredBuffer<Jelly> jellies : register(t3);
StructuredBuffer<Being> beings : register(t4);

struct LifeOut
{
    float4 pos : SV_Position;
    float3 wpos : TEXCOORD0;
    float3 n : TEXCOORD1;
    float2 uv : TEXCOORD2;
    nointerpolation uint id : TEXCOORD3;
    nointerpolation uint part : TEXCOORD4;
    float ao : TEXCOORD5;      // contact shading (1 = open)
};

float4 clipOf(float3 wr)
{
    return float4(dot(row0.xyz, wr) + camOffset.x, dot(row1.xyz, wr) + camOffset.y, cNear.w * length(row3.xyz),
                  dot(row3.xyz, wr) + camOffset.z);
}
// behind the scene by more than tolerance metres (reverse-Z: view z = near / depth)
bool behindScene(float4 sv, float tolerance)
{
    float raw = depthTex.Load(int3(sv.xy, 0));
    if (raw <= 0) return false;
    return cNear.w / max(sv.z, 1e-9) > cNear.w / raw + tolerance;
}
float3 litBy(float3 N, float3 wpos, float3 albedo)
{
    float depthBelow = max(inscDepth.w - wpos.z, 0);
    float3 down = exp(-kdStr.xyz * depthBelow);
    float3 sky = surfGlint.xyz;
    float3 ambient = lightHue(inscDepth.xyz * 0.5 + sky * 0.12 * down * saturate(N.z * 0.5 + 0.5), down);
    float3 diffuse = lightHue(sky * 0.35 * down, down) * saturate(dot(N, sunDay.xyz)) * sunDay.w * causticGain(wpos);
    return albedo * (ambient + diffuse + lampLight(N, wpos));
}
float3 foggedAt(float3 col, float3 wpos, float d, float tStart)
{
    float dw = max(d - tStart, 0.0);
    float3 c = cNear.xyz;
    float3 T = exp(-c * dw);
    float3 k = c - kdStr.xyz * (wpos.z / d);
    float3 inscBase = inscDepth.xyz * exp(kdStr.xyz * min(tStart * (wpos.z / d), inscDepth.w));
    float3 sc = abs(k) > 1e-4 ? c / k * (1 - exp(-k * dw)) : c * dw;
    return lerp(col, col * T + inscBase * sc, kdStr.w);
}
float nightGlow() { return 1 - 0.75 * sunDay.w; }
// bioluminescence: strong at night, and in deep water by day too
float glowLevel(float3 wpos) { return max(nightGlow(), 0.25 + 0.75 * deepness(wpos)); }
void basis(float3 up, out float3 s1, out float3 s2)
{
    float3 ref = abs(up.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0);
    s1 = normalize(cross(up, ref));
    s2 = cross(up, s1);
}
// a ribbon's sideways direction: across its tangent, facing the camera
float3 ribbonSide(float3 wr, float3 tangent)
{
    float3 sd = cross(tangent, normalize(wr));
    float l = length(sd);
    return l > 1e-5 ? sd / l : float3(0, 0, 1);
}
LifeOut degenerate(uint iid)
{
    LifeOut o;
    o.pos = float4(0, 0, 0, 1);
    o.wpos = 0;
    o.n = float3(0, 0, 1);
    o.uv = 0;
    o.id = iid;
    o.part = 0;
    o.ao = 1;
    return o;
}
float hash2(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }
)"
R"(
// ---- jellies (src/drifters.cpp): blended, premultiplied; body plans as drifters.h Plan ----
static const uint JB_R = 10;
static const uint JB_S = 24;
static const uint JBELL = JB_R * JB_S * 6;
static const uint JT_M = 20;

float pulseC(float ph, float duty)
{
    ph = frac(ph);
    return (duty > 0 && ph < duty) ? sin(3.14159 * ph / duty) : 0;
}

// a point of the bell surface relative to the bell top: u 0 top .. 1 rim, th around the axis, c contraction
float3 bellAt(Jelly j, uint plan, float u, float th, float c, float3 up, float3 s1, float3 s2)
{
    float R = j.pos.w, H = j.shape.x * R, t = misc.y, seed = frac(j.shape.w), det = j.form.w;
    float3 radial = s1 * cos(th) + s2 * sin(th);
    float a = u * 1.5708;
    float rho = R * sin(a), z = H * cos(a) - H;
    if (plan == 0)   // classic bell: a rim wavy with the tentacles
        rho *= 1 + 0.04 * sin(th * max(j.shape.y, 4)) * u;
    else if (plan == 1)   // phantom: a broad rim undulating slowly
        rho *= 1 + 0.06 * sin(th * 3 + t * 0.4) * u * u;
    else if (plan == 2)   // bag: past the equator (the opening narrows), shifting folds, a cinching irregular mouth
    {
        a = u * 1.95;
        rho = R * sin(a);
        z = (H * cos(a) - H) / 1.37;
        rho *= 1 + 0.07 * sin(th * 5 + det * 20 + t * 0.25 + u * 3) * u;
        float w = smoothstep(0.7, 1.0, u);
        float cinch = 0.5 + 0.5 * sin(t * 0.15 + det * 30);
        rho *= 1 - w * (0.3 * cinch + 0.12 * (sin(th * 2 + det * 9) + sin(th * 3 + t * 0.2)));
    }
    else if (plan == 3)   // crown: the centre raised above a groove, a scalloped rim
    {
        z += H * 0.35 * smoothstep(0.6, 0.42, u);
        rho *= 1 + 0.09 * abs(sin(th * max(j.shape.y, 4) * 0.5)) * smoothstep(0.7, 1.0, u);
    }
    else if (plan == 4)   // box: rounded top, straight sides, a square cross-section (corners at 45 degrees)
    {
        rho = R * sqrt(saturate(u * 3)) * (1 - 0.08 * u);
        z = -H * u;
        rho *= lerp(1, 0.82 / max(abs(cos(th)), abs(sin(th))), 0.8);
    }
    else if (plan == 5)   // cauliflower: a thick cap, lobed underneath
        rho *= 1 + 0.05 * sin(th * 8) * u;
    else if (plan == 7)   // comb jelly: a closed oval, two broad lobes at the mouth end
    {
        a = u * 3.14159;
        float lw = smoothstep(0.55, 1.0, u);
        float lobe = cos(th) * cos(th);
        rho = R * (sin(a) * (1 - 0.3 * lw) + 0.55 * lw * lobe * (1 - 0.5 * lw) * (1 + 0.1 * sin(t * 2 + seed * 9)));
        z = H * cos(a) - H;
    }
    if (plan != 7)
    {
        rho *= 1 - 0.22 * c * u;
        z *= 1 + 0.12 * c;
    }
    return radial * rho + up * z;
}

float3 bellNormal(Jelly j, uint plan, float u, float th, float c, float3 up, float3 s1, float3 s2, float3 p)
{
    float u0 = max(u, 0.03);
    float3 a = bellAt(j, plan, u0, th, c, up, s1, s2);
    float3 du = bellAt(j, plan, u0 + 0.01, th, c, up, s1, s2) - a;
    float3 dt = bellAt(j, plan, u0, th + 0.02, c, up, s1, s2) - a;
    float3 n = cross(du, dt);
    float l = length(n);
    if (l < 1e-9) return up;
    n /= l;
    return dot(n, p + up * j.shape.x * j.pos.w * 0.7) < 0 ? -n : n;
}

// siphonophore stem, s 0 (behind the last swimming bell) .. 1 (the far end): bends with the travel and the current
float3 stemAt(Jelly j, float s, float3 up, float3 s1, float3 s2)
{
    float R = j.pos.w, L = j.shape.z * R, t = misc.y, seed = frac(j.shape.w);
    float3 start = -up * (j.form.w * 1.7 * R);
    return start - up * L * s - j.vel.xyz * L * s * s * 1.5 +
           (s1 * sin(t * 0.7 - s * 5 + seed * 9) + s2 * cos(t * 0.5 - s * 4 + seed * 5)) * 0.05 * L * s;
}

// tentacle / arm / curtain / stem point; width (m), side: a fixed ribbon direction (0: facing the camera); part:
// 1 tentacle, 2 siphonophore cluster, 3 phantom curtain, 4 cauliflower arm
float3 tentacleAt(Jelly j, uint plan, uint t, float s, float c, float3 up, float3 s1, float3 s2,
                  out float width, out float3 side, out uint part)
{
    float R = j.pos.w, H = j.shape.x * R, Lt = j.shape.z * R, n = max(j.shape.y, 1), tm = misc.y;
    float seed = frac(j.shape.w), ph = j.form.y, duty = j.form.z;
    float3 vel = j.vel.xyz;
    // Gravity-blended trail direction: tentacles droop gracefully downward when a jelly leans or turns downward
    // instead of sticking upward out of the water surface.
    float3 trail = normalize(lerp(-up, float3(0, 0, -1), 0.55 * s));
    float3 hang = normalize(float3(trail.xy, min(trail.z, -0.25)));
    float sw = sin(tm * 1.4 - s * 6.0 + t * 1.7 + seed * 10) + 0.32 * sin(tm * 2.5 - s * 11.5 + t * 3.1);
    float sw2 = cos(tm * 1.15 - s * 5.2 + t * 1.3 + seed * 7) + 0.30 * cos(tm * 2.1 - s * 9.8 + t * 2.3);
    float3 sway = (s1 * sw + s2 * sw2) * pow(s, 1.35);
    side = 0;
    part = 1;
    width = R * 0.045 * (1 - 0.65 * s);
    if (plan == 1)   // four wide curtains from the centre, a delayed wave running down each after a pulse
    {
        float th = (t + 0.5) / 4 * 6.28318 + seed;
        float3 radial = s1 * cos(th) + s2 * sin(th);
        float3 tang = cross(up, radial);
        float wave = sin(6.28318 * (ph - s * 1.15)) + 0.3 * sin(6.28318 * (ph * 2 - s * 2.3));
        width = R * (0.34 - 0.14 * s);
        float tw = s * 2.4 + t * 1.3 + sin(tm * 0.5 + t) * 0.35;
        side = tang * cos(tw) + radial * sin(tw);
        part = 3;
        return radial * R * 0.15 - up * H * 0.7 + hang * Lt * s - vel * Lt * s * s * 0.8 + radial * R * 0.55 * s +
               tang * wave * 0.1 * Lt * pow(s, 1.2) + sway * 0.05 * Lt;
    }
    if (plan == 4)   // a bundle of cords at each corner, trailing gracefully
    {
        uint per = max((uint)(n / 4), 1u), corner = t % 4, k = t / 4;
        float th = 0.7854 + 1.5708 * corner + (k - (per - 1) * 0.5) * 0.12;
        width = R * 0.032 * (1 - 0.5 * s);
        return bellAt(j, plan, 1, th, c, up, s1, s2) + hang * Lt * s - vel * Lt * s * s * 0.8 + sway * 0.055 * Lt;
    }
    if (plan == 5)   // a compact cluster of frilled oral arms, lagging behind the pulse and opening a little
    {
        float th = (t + 0.5) / n * 6.28318 + seed * 3;
        float3 radial = s1 * cos(th) + s2 * sin(th);
        float cl = pulseC(ph - 0.15, duty);
        width = R * 0.19 * (1 - 0.32 * s) * (1 + 0.2 * sin(s * 18 + t));
        part = 4;
        return radial * R * 0.25 - up * H * 0.9 + hang * Lt * s + radial * R * 0.3 * s * (0.6 + 0.8 * cl) +
               sway * 0.045 * Lt - vel * Lt * s * s * 0.5;
    }
    if (plan == 6)   // the stem, then beaded zooid strands dangling from it
    {
        if (t == 0)
        {
            width = 0.0025;
            return stemAt(j, s, up, s1, s2);
        }
        float fracPos = (t - 0.5) / max(n - 1, 1);
        float Lc = R * (2.6 + 1.4 * sin(fracPos * 3.14159));
        width = R * 0.52 * (1 - 0.42 * s);
        part = 2;
        return stemAt(j, fracPos, up, s1, s2) + float3(0, 0, -1) * Lc * s + sway * 0.14 * Lc;
    }
    if (plan == 7)   // two long fishing tentacles from the flanks
    {
        float th = t * 3.14159 + 1.5708;
        float3 radial = s1 * cos(th) + s2 * sin(th);
        width = 0.0032 * (1 - 0.5 * s);
        return bellAt(j, plan, 0.45, th, c, up, s1, s2) + radial * Lt * 0.25 * s + trail * Lt * 0.4 * s -
               vel * Lt * s * s + sway * 0.1 * Lt;
    }
    // classic bell and crown: marginal tentacles from the rim (a crown's first one a very long filament)
    float th = (t + 0.5) / n * 6.28318;
    float3 radial = s1 * cos(th) + s2 * sin(th);
    float L = (plan == 3 && t == 0) ? Lt * 12 : Lt * (0.8 + 0.35 * hash2(float2(t, seed * 19)));
    if (plan == 3 && t == 0) width = R * 0.024 * (1 - 0.5 * s);
    float pulseWave = sin(6.28318 * (ph - s * 1.1)) * 0.04 * L * pow(s, 1.3);
    return bellAt(j, plan, 1, th, c, up, s1, s2) + hang * L * s - vel * L * s * s * 0.8 + sway * 0.11 * L +
           radial * (R * 0.16 * s + pulseWave);
}

)"
R"(
LifeOut VSJelly(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    Jelly j = jellies[iid];
    uint plan = (uint)(j.form.x + 0.5);
    float R = j.pos.w, c = j.axis.w;
    float3 up = normalize(j.axis.xyz), s1, s2;
    basis(up, s1, s2);
    LifeOut o;
    o.id = iid;
    o.ao = 1;
    float3 lp, n;
    if (vid < JBELL)
    {
        uint quad = vid / 6, corner = vid % 6;
        float u, th;
        float3 off = 0;
        if (plan == 6)   // a few small swimming bells in a row, the contraction running back through them
        {
            if (quad >= 240) return degenerate(iid);
            uint b = quad / 60, rr = (quad % 60) / 12, sg = quad % 12;
            if (b >= (uint)(j.form.w + 0.5)) return degenerate(iid);
            u = (rr + cu[corner]) / 5.0;
            th = (sg + cr[corner]) / 12.0 * 6.28318;
            c = pulseC(j.form.y - b * 0.18, j.form.z);
            off = -up * (b * 1.7 * R);
        }
        else
        {
            uint r = quad / JB_S, sg = quad % JB_S;
            u = (r + cu[corner]) / (float)JB_R;
            th = (sg + cr[corner]) / (float)JB_S * 6.28318;
        }
        lp = off + bellAt(j, plan, u, th, c, up, s1, s2);
        n = bellNormal(j, plan, u, th, c, up, s1, s2, lp - off);
        o.uv = float2(u, th);
        o.part = 0;
    }
    else
    {
        uint k = vid - JBELL;
        uint t = k / (JT_M * 6), m = (k % (JT_M * 6)) / 6, corner = k % 6;
        if (t >= (uint)j.shape.y) return degenerate(iid);
        float s = (m + cu[corner]) / (float)JT_M;
        float sgn = cr[corner] ? 1 : -1;
        float width, width1;
        float3 side, side1;
        uint part, part1;
        float3 p0 = tentacleAt(j, plan, t, s, c, up, s1, s2, width, side, part);
        float3 p1 = tentacleAt(j, plan, t, s + 0.025, c, up, s1, s2, width1, side1, part1);
        float3 tangent = normalize(p1 - p0 + 1e-6);
        float w = max(max(width, 0.0025), length(j.pos.xyz + p0) * 0.0009);
        float3 sd;
        if (dot(side, side) > 0.5)
        {
            sd = normalize(side - tangent * dot(side, tangent) + 1e-6);
            n = normalize(cross(sd, tangent) + sd * sgn * 0.35);
        }
        else
        {
            sd = ribbonSide(j.pos.xyz + p0, tangent);
            n = normalize(-normalize(j.pos.xyz + p0) + sd * sgn * 0.85);   // soft cylindrical normal across filament
        }
        lp = p0 + sd * w * sgn;
        o.uv = float2(s, t);
        o.ao = sgn;   // across-ribbon coordinate -1..+1 for silky/ruffled/beaded alpha in PSJelly
        o.part = part;
    }
    float3 wr = j.pos.xyz + lp;
    // Never let any bell or tentacle vertex poke above the water surface (surface Z in camera-relative coords is inscDepth.w).
    wr.z = min(wr.z, inscDepth.w - 0.08);
    o.wpos = wr;
    o.n = n;
    o.pos = clipOf(wr);
    return o;
}

float4 PSJelly(LifeOut i) : SV_Target
{
    if (behindScene(i.pos, 0.0) || pointInAnyDry(i.wpos)) discard;
    float jDist = max(length(i.wpos), 1e-3);
    float tStart = dryStartDistF(i.wpos, jDist);
    if (jDist <= tStart + 0.05) discard;
    Jelly j = jellies[i.id];
    uint plan = (uint)(j.form.x + 0.5);
    float d = max(length(i.wpos), 1e-3);
    float3 V = -i.wpos / d;
    float3 N = normalize(i.n);
    if (dot(N, V) < 0) N = -N;
    float ndv = saturate(dot(N, V));
    float fres = pow(1 - ndv, 2);
    float3 col = litBy(N, i.wpos, j.tint.rgb) * lifeParams.z;
    float glowAmt = j.glow.w * lifeParams.x * glowLevel(i.wpos) * (0.4 + 0.6 * j.axis.w);
    float op = j.tint.w, u = i.uv.x, th = i.uv.y, tm = misc.y, ph = frac(j.form.y);
    float alpha;
    if (i.part == 0)
    {
        alpha = op * (0.35 + 0.65 * fres);   // the body face-on too, not only its rim
        col += j.glow.rgb * glowAmt * (0.25 + 0.75 * u) * 0.5;
        if (plan == 1)   // phantom: a dense, dark bell
            alpha = op * (0.45 + 0.5 * fres);
        else if (plan == 2)   // bag: a branching network of canals over a nearly clear sac
        {
            float sn = frac(j.shape.w) * 20;
            float c1 = 1 - smoothstep(0.0, 0.05, abs(sin(th * 6 + sin(u * 7 + sn) * 0.6)));
            float c2 = (1 - smoothstep(0.0, 0.04, abs(sin(th * 13 + sin(u * 11 + sn) * 1.1 + 1.3)))) *
                       smoothstep(0.35, 0.6, u);
            float canal = max(c1, c2 * 0.7) * step(0.03, u);
            col += (j.tint.rgb * 0.8 + j.glow.rgb * glowAmt * 0.6) * canal;
            alpha = op * (0.25 + 0.6 * fres) + canal * 0.3;
        }
        else if (plan == 3)   // crown: a dark opaque crown; after each pulse a ring of light runs around it
        {
            float band = exp(-pow((u - 0.52) / 0.05, 2));
            float run = pow(0.5 + 0.5 * cos(th - ph * 6.28318 * 3), 8) * exp(-ph * 4);
            col += j.glow.rgb * band * (0.15 + 2.5 * run) * j.glow.w * lifeParams.x * (0.5 + glowLevel(i.wpos));
            if (u < 0.52) alpha = max(alpha, op * 0.75);
            alpha = max(alpha, band * run * 0.8);
        }
        else if (plan == 4)   // box: clear faces, lit corner ridges
        {
            float ridge = pow(abs(sin(2 * th)), 16);
            alpha = op * (0.2 + 0.45 * fres) + ridge * 0.45 * op;
            col += j.glow.rgb * glowAmt * ridge * 0.8 + j.tint.rgb * ridge * 0.4;
        }
        else if (plan == 5)   // cauliflower: a thick cap, sometimes spotted
        {
            alpha = op * (0.45 + 0.5 * fres);
            if (j.form.w > 0.5)
            {
                float2 g = float2(u * 7, th / 6.28318 * 16);
                float sp = step(0.55, hash2(floor(g))) * smoothstep(0.32, 0.18, length(frac(g) - 0.5));
                col = lerp(col, litBy(N, i.wpos, 0.9.xxx) * lifeParams.z, sp * 0.7);
                alpha = max(alpha, sp * 0.9);
            }
        }
        else if (plan == 6)
            alpha = op * (0.4 + 0.6 * fres);
        if (j.shape.w >= 10)   // comb bands: rainbow light running down eight meridians
        {
            float band = smoothstep(0.95, 1.0, abs(sin(th * 4))) * step(0.08, u) * step(u, 0.95);
            float k = plan == 7 ? ndv * 2 : 0;   // comb jellies: the colours shift with the viewing angle
            float3 rainbow = 0.5 + 0.5 * cos(6.28318 * (u * 2 - tm * 1.5 + k + float3(0, 0.33, 0.67)));
            float glint = 1;
            if (plan == 7)   // the beating comb plates: short glints running along the rows
                glint = 0.4 + 2.0 * pow(0.5 + 0.5 * sin(u * 40 - tm * 10 + th), 6) * (0.3 + 1.5 * pow(1 - ndv, 1.5));
            col += rainbow * band * (0.3 + dot(inscDepth.xyz, 0.33)) * glint;
            alpha = max(alpha, band * 0.6);
        }
    }
    else
    {
        // Soft organic cross-ribbon profiles (i.ao = -1..+1 across ribbon; u = 0 root .. 1 tip): eliminates blocky strips
        float v = i.ao, av = abs(v);
        float tipFade = smoothstep(1.0, 0.58, u);
        if (i.part == 2)   // siphonophore zooid clusters: delicate strung glowing beads instead of solid rectangles
        {
            float beadR = 0.24 + 0.68 * (0.5 + 0.5 * sin(u * 26.0 + th * 3.1));
            float bead = smoothstep(beadR + 0.14, beadR - 0.18, av);
            float core = exp(-2.5 * v * v);
            alpha = op * 0.88 * bead * tipFade;
            col += j.glow.rgb * (glowAmt * (1.2 + 0.9 * core) + 0.12);
        }
        else if (i.part == 3 || i.part == 4)   // phantom curtains & cauliflower oral arms: lacy ruffled margins
        {
            float lim = 0.68 + 0.24 * sin(u * 28.0 + th * 2.3 - tm * 1.4) + 0.08 * sin(u * 53.0 + th * 4.1);
            float edge = smoothstep(lim + 0.12, lim - 0.26, av);
            float rib = 0.55 + 0.45 * exp(-4.0 * v * v);
            alpha = op * (i.part == 3 ? 0.85 : 0.90) * edge * rib * tipFade;
            col += j.glow.rgb * glowAmt * (i.part == 3 ? 0.15 + 0.25 * rib : 0.35 * rib);
        }
        else   // hair-fine marginal tentacles / box cords / fishing filaments: silky Gaussian cylinder
        {
            float cyl = exp(-3.4 * v * v);
            alpha = op * 0.72 * cyl * tipFade;
            col += j.glow.rgb * glowAmt * (0.35 + 0.45 * cyl);
        }
    }
    alpha = min(alpha, 0.92) * saturate(j.vel.w);   // never fully opaque
    col = max(foggedAt(col, i.wpos, jDist, tStart) + shaftsTo(i.wpos, i.pos.xy) + lampPlumeTo(i.wpos, i.pos.xy), 0);
    return float4(col * alpha, alpha);
}
)"
R"(
// ---- seabed beings (src/benthos.cpp): opaque ----
static const uint BCOL = 180;   // column 3 rings x 10 sides
static const uint BDISC = 30;   // oral disc 10 triangles
static const uint BT_M = 5;     // tentacle segments
static const uint SARM = 48;    // starfish arm: 4 segments x 2 slopes
static const uint CTUBE = 576;  // cucumber body 12 x 8 quads (576) + 12 feeding tentacles (216) = 792
static const uint HTUBE = 360;  // hallucigenia trunk 10 x 6 quads (360) + 16 spines (288) + 16 legs (288) + 6 front (72) = 1008
static const uint WTUBE = 600;  // wiwaxia dome 10 x 10 quads (600) + 14 curved saber blades (336) = 936
static const uint OTUBE = 480;  // opabinia trunk 10 x 8 quads (480) + 22 lobes (132) + tail (24) + proboscis (48) + 5 eyes (60) = 744

float3 polypColumn(Being b, float3 up, float3 f, float3 sd, float u, float th, float H, float rc, float3 bend, float sink)
{
    float pen = b.fwd.w > 0.5 ? 1 : 0;
    float3 radial = f * cos(th) + sd * sin(th);
    return -up * sink + up * H * u + bend * u * u + radial * rc * (1 + 0.15 * sin(u * 3.14159)) * (1 - 0.5 * u * pen);
}

float3 polypTentacle(Being b, float3 up, float3 f, float3 sd, uint tt, float s, float H, float rc, float3 bend,
                     float sink, float e)
{
    float t = misc.y, S = b.pos.w;
    if (b.fwd.w < 0.5)   // anemone crown
    {
        float th = (tt + 0.5) / b.shape.y * 6.28318 + (tt % 2) * 0.2;
        float3 radial = f * cos(th) + sd * sin(th);
        float3 root = -up * sink + up * H + bend + radial * rc * 0.85;
        float a = 0.9 + (tt % 2) * 0.35;
        float3 dir = normalize(radial * cos(a) + up * sin(a));
        float Lt = b.shape.z * S * pow(e, 1.5);
        float3 sway = (f * sin(t * 0.9 + tt * 1.3 + s * 2.5) + sd * cos(t * 0.7 + tt * 0.9)) * 0.25 * Lt * s * s;
        return root + dir * Lt * s - up * Lt * 0.3 * s * s + sway;
    }
    // sea pen: paired leaves up the stalk
    float hk = 0.35 + 0.65 * (tt / max(b.shape.y - 1, 1));
    float3 stalk = -up * sink + up * H * hk + bend * hk * hk;
    float sign = (tt % 2) ? 1 : -1;
    float phi = sign * 1.5708 + tt * 0.15;
    float3 outward = f * cos(phi) + sd * sin(phi);
    float Lp = b.shape.z * S * (1 - 0.5 * hk) * e;
    float3 sway = (f * sin(t * 0.8 + tt * 0.7) + sd * cos(t * 0.6 + tt)) * 0.08 * Lp * s;
    return stalk + outward * Lp * s + up * Lp * 0.45 * s + sway;
}

float3 starArm(Being b, float3 up, float3 dir, float3 perp, uint a, float s)
{
    float t = misc.y, R = b.pos.w, ph = b.shape.w;
    float armLen = R * (0.85 + 0.15 * sin(ph * 0.3 + a));
    float lift = R * 0.08 * b.shape.z * s * s * (0.5 + 0.5 * sin(t * 0.5 + a * 1.3 + ph));
    float wig = 0.05 * R * s * s * sin(t * 0.3 + a * 2);
    return dir * (R * 0.2 + armLen * 0.8 * s) + up * (lift + 0.01 * R) + perp * wig;
}

float3 cucumberSpine(Being b, float3 up, float3 f, float3 sd, float s, float r)
{
    float L = b.pos.w * (0.75 + 0.25 * b.up.w) * (1 + 0.12 * sin(b.shape.w * 1.2));
    return f * L * (s - 0.5) + up * r * 0.8 + sd * sin(s * 3 + b.shape.w * 0.5) * 0.05 * L;
}
float cucumberRadius(Being b, float s)
{
    float ext = 0.75 + 0.25 * b.up.w;
    return b.shape.x * b.pos.w * pow(sin(3.14159 * (0.1 + 0.8 * s)), 0.5) * (1 + 0.15 * sin(s * 12 - b.shape.w * 1.2)) / ext;
}

LifeOut VSBeing(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    Being b = beings[iid];
    uint kind = (uint)(b.fwd.w + 0.5);
    float e = b.up.w, S = b.pos.w, t = misc.y, ph = b.shape.w;
    float3 up = normalize(b.up.xyz);
    float3 f = b.fwd.xyz - up * dot(b.fwd.xyz, up);
    f = length(f) > 1e-4 ? normalize(f) : cross(up, float3(0, 1, 0));
    float3 sd = cross(up, f);
    LifeOut o = degenerate(iid);
    float3 lp = 0, n = float3(0, 0, 1);
    if (kind <= 1)
    {
        float H = S * (0.12 + 0.88 * e);
        float sink = (1 - e) * 0.25 * S + 0.03 * S;   // set into the seabed; pulled down into the sand
        float rc = b.shape.x * S * (kind == 0 ? 1 + 0.4 * (1 - e) : 1);
        float3 bend = (f * sin(t * 0.6 + ph * 0.37) + sd * cos(t * 0.45 + ph * 0.53)) * 0.06 * H * e * (kind == 1 ? 2 : 1);
        if (vid < BCOL)
        {
            uint quad = vid / 6, corner = vid % 6;
            uint r = quad / 10, sg = quad % 10;
            float u = (r + cu[corner]) / 3.0, th = (sg + cr[corner]) / 10.0 * 6.28318;
            lp = polypColumn(b, up, f, sd, u, th, H, rc, bend, sink);
            n = f * cos(th) + sd * sin(th);
            o.uv = float2(u, th);
            o.ao = 0.35 + 0.65 * smoothstep(0.0, 0.6, u);   // dark where it meets the seabed
        }
        else if (vid < BCOL + BDISC)
        {
            uint k = (vid - BCOL) / 3, c = (vid - BCOL) % 3;
            float th = (k + (c == 2 ? 1 : 0)) / 10.0 * 6.28318;
            lp = c == 0 ? -up * sink + up * H + bend : polypColumn(b, up, f, sd, 1, th, H, rc, bend, sink);
            n = up;
            o.uv = float2(1, 0);
            o.part = 2;
            o.ao = c == 0 ? 0.6 : 0.9;   // the mouth sits in the shade of the crown
        }
        else
        {
            uint k = vid - BCOL - BDISC;
            uint tt = k / (BT_M * 6), m = (k % (BT_M * 6)) / 6, corner = k % 6;
            if (tt >= (uint)b.shape.y || e < 0.02) return degenerate(iid);
            float s = (m + cu[corner]) / (float)BT_M;
            float side = cr[corner] ? 1 : -1;
            float3 p0 = polypTentacle(b, up, f, sd, tt, s, H, rc, bend, sink, e);
            float3 p1 = polypTentacle(b, up, f, sd, tt, s + 0.05, H, rc, bend, sink, e);
            float w = kind == 1 ? b.shape.z * S * 0.18 * (sin(3.14159 * s) + 0.2) * e : max(rc * 0.18 * (1 - 0.7 * s), 0.0015);
            float3 rs = ribbonSide(b.pos.xyz + p0, normalize(p1 - p0 + 1e-6));
            lp = p0 + rs * max(max(w, 0.0015), length(b.pos.xyz + p0) * 0.0007) * side;
            n = normalize(-normalize(b.pos.xyz + p0) + rs * side * 1.2);   // round across its width, not flat
            o.uv = float2(s, tt);
            o.part = 1;
            o.ao = 0.7 + 0.3 * s;
        }
    }
    else if (kind == 2)   // starfish: a central disc and ridged arms lying on the seabed
    {
        float R = S;
        if (vid < 36)
        {
            uint k = vid / 3, c = vid % 3;
            float th = (k + (c == 2 ? 1 : 0)) / 12.0 * 6.28318;
            lp = c == 0 ? up * R * b.shape.x * 0.5 : (f * cos(th) + sd * sin(th)) * R * 0.3 + up * R * b.shape.x * 0.25;
            n = c == 0 ? up : normalize(up + (f * cos(th) + sd * sin(th)) * 0.6);
            o.uv = float2(0, th);
        }
        else
        {
            uint k = vid - 36;
            uint a = k / SARM, q = k % SARM;
            if (a >= (uint)b.shape.y || vid >= 36 + 11 * SARM) return degenerate(iid);
            uint seg = q / 12, face = (q % 12) / 6, corner = q % 6;
            float phi = a / b.shape.y * 6.28318;
            float3 dir = f * cos(phi) + sd * sin(phi);
            float3 perp = cross(up, dir);
            float s = (seg + cu[corner]) / 4.0;
            float ee = cr[corner];            // 0 ridge .. 1 edge
            float sideSign = face == 0 ? -1 : 1;
            float w = b.shape.x * R * (1 - 0.85 * s) * 0.5;
            float th = w * 0.6;
            lp = starArm(b, up, dir, perp, a, s) + perp * sideSign * w * ee + up * th * (1 - ee);
            n = normalize(up * w + perp * sideSign * th);
            o.uv = float2(s, ee + a * 2);
            o.ao = lerp(1.0, 0.5, ee);   // the arm's edge meets the seabed
        }
    }
    else if (kind == 3)   // enriched sea cucumber: ridged warty body + dorsal papillae + feeding tentacles
    {
        if (vid < CTUBE)
        {
            uint quad = vid / 6, corner = vid % 6;
            uint sg = quad / 8, sdn = quad % 8;
            float s = (sg + cu[corner]) / 12.0, th = (sdn + cr[corner]) / 8.0 * 6.28318;
            float r = cucumberRadius(b, s);
            float sth = sin(th);
            // bolder dorsal papillae bumps along the upper back
            float ridge = 1 + 0.24 * max(0.0, sth) * (0.5 + 0.5 * sin(s * 26.0 + b.colB.w * 12));
            float3 radial = sd * cos(th) + up * sth * (sth < 0 ? 0.35 : ridge);
            lp = cucumberSpine(b, up, f, sd, s, r) + radial * r;
            n = normalize(sd * cos(th) + up * sth);
            o.uv = float2(s, th);
            o.ao = 0.3 + 0.7 * saturate(0.55 + 0.6 * sth);
        }
        else
        {
            uint k = vid - CTUBE;
            uint tt = k / 18, m = (k % 18) / 6, corner = k % 6;
            if (tt >= (uint)b.shape.y || tt >= 12) return degenerate(iid);
            float s = (m + cu[corner]) / 3.0;
            float side = cr[corner] ? 1 : -1;
            float phi = tt / b.shape.y * 6.28318;
            float rf = cucumberRadius(b, 0.95);
            float3 ring = sd * cos(phi) + up * sin(phi);
            float3 root = cucumberSpine(b, up, f, sd, 1, rf) + ring * rf * 0.7;
            float3 dir = normalize(f + ring * 0.8);
            float Lt = b.shape.x * S * 1.25 * e;
            float3 sway = sd * sin(t * 2 + tt) * 0.1 * Lt * s;
            float3 p0 = root + dir * Lt * s + sway;
            float3 p1 = root + dir * Lt * (s + 0.05) + sway;
            float3 rs = ribbonSide(b.pos.xyz + p0, normalize(p1 - p0 + 1e-6));
            lp = p0 + rs * max(max(rf * 0.13 * (1 - 0.6 * s), 0.0015), length(b.pos.xyz + p0) * 0.0007) * side;
            n = normalize(-normalize(b.pos.xyz + p0) + rs * side * 1.2);
            o.uv = float2(s, tt);
            o.part = 1;
        }
    }
    else if (kind == 4)   // Hallucigenia: raised lobopodian trunk + tall V-arched dorsal spines + alternating walking legs
)"
R"(
    {
        float zBase = S * 0.23;
        if (vid < HTUBE)
        {
            uint quad = vid / 6, corner = vid % 6;
            uint sg = quad / 6, sdn = quad % 6;
            float u = (sg + cu[corner]) / 10.0, th = (sdn + cr[corner]) / 6.0 * 6.28318;
            float head = 1.4 * exp(-pow((u - 0.07) / 0.07, 2));
            float rad = b.shape.x * S * pow(saturate(sin(3.14159 * u)), 0.45) * (1 + 0.45 * head);
            float3 cpos = f * S * (0.48 - u * 0.96) + sd * (0.03 * S * sin(u * 5 + ph * 1.6)) +
                          up * (zBase + 0.03 * S * sin(u * 3.14159));
            lp = cpos + (sd * cos(th) + up * sin(th)) * rad;
            n = normalize(sd * cos(th) + up * sin(th));
            o.uv = float2(u, th);
            o.ao = 0.6 + 0.4 * saturate(0.5 + 0.5 * sin(th));
        }
        else if (vid < HTUBE + 288)   // 16 tall curved dorsal spines (up to 8 pairs, 3 segments each)
        {
            uint k = vid - HTUBE;
            uint sp = k / 18, m = (k % 18) / 6, corner = k % 6;
            uint pairIdx = sp / 2;
            if (pairIdx >= (uint)b.shape.y || pairIdx >= 8) return degenerate(iid);
            float sgn = (sp % 2) == 0 ? 1 : -1;
            float u = 0.16 + pairIdx * 0.092;
            float env = (0.72 + 0.35 * sin(3.14159 * pairIdx / max(b.shape.y - 1, 1))) * b.shape.z;
            float3 root = f * S * (0.48 - u * 0.96) + sd * (0.03 * S * sin(u * 5 + ph * 1.6)) +
                          up * (zBase + 0.03 * S * sin(u * 3.14159) + b.shape.x * S * 0.5);
            float s = (m + cu[corner]) / 3.0;
            float side = cr[corner] ? 1 : -1;
            float3 p0 = root + f * (-0.05 * S * s * s) + sd * (sgn * (0.015 * S + 0.11 * S * s * env)) +
                        up * (0.22 * S * s * env - 0.025 * S * s * s);
            float3 p1 = root + f * (-0.05 * S * (s + 0.06) * (s + 0.06)) +
                        sd * (sgn * (0.015 * S + 0.11 * S * (s + 0.06) * env)) +
                        up * (0.22 * S * (s + 0.06) * env - 0.025 * S * (s + 0.06) * (s + 0.06));
            float3 rs = ribbonSide(b.pos.xyz + p0, normalize(p1 - p0 + 1e-6));
            float w = max(S * 0.012 * (1 - 0.8 * s), length(b.pos.xyz + p0) * 0.0007);
            lp = p0 + rs * w * side;
            n = normalize(-normalize(b.pos.xyz + p0) + rs * side * 1.1);
            o.uv = float2(s, sp);
            o.part = 1;   // contrasting ivory/gold dorsal spines (with faint tip glow)
        }
        else if (vid < HTUBE + 576)   // 16 alternating walking lobopod stilt-legs (3 segments each)
        {
            uint k = vid - HTUBE - 288;
            uint lg = k / 18, m = (k % 18) / 6, corner = k % 6;
            uint pairIdx = lg / 2;
            if (pairIdx >= (uint)b.shape.y || pairIdx >= 8) return degenerate(iid);
            float sgn = (lg % 2) == 0 ? 1 : -1;
            float u = 0.16 + pairIdx * 0.092;
            float3 root = f * S * (0.48 - u * 0.96) + sd * (0.03 * S * sin(u * 5 + ph * 1.6)) +
                          up * (zBase + 0.02 * S * sin(u * 3.14159));
            float stride = 0.045 * S * sin(ph * 3.2 - pairIdx * 1.15 + (sgn > 0 ? 0 : 3.14159));
            float lift = max(0.0, cos(ph * 3.2 - pairIdx * 1.15 + (sgn > 0 ? 0 : 3.14159))) * 0.025 * S;
            float s = (m + cu[corner]) / 3.0;
            float side = cr[corner] ? 1 : -1;
            float3 p0 = root + f * (stride * s) + sd * (sgn * (0.018 * S + 0.065 * S * s)) - up * ((zBase - lift) * s);
            float3 p1 = root + f * (stride * (s + 0.06)) + sd * (sgn * (0.018 * S + 0.065 * S * (s + 0.06))) -
                        up * ((zBase - lift) * (s + 0.06));
            float3 rs = ribbonSide(b.pos.xyz + p0, normalize(p1 - p0 + 1e-6));
            float w = max(S * 0.010 * (1 - 0.5 * s), length(b.pos.xyz + p0) * 0.0007);
            lp = p0 + rs * w * side;
            n = normalize(-normalize(b.pos.xyz + p0) + rs * side * 1.1);
            o.uv = float2(s, lg);
            o.part = 2;   // legs
            o.ao = lerp(0.9, 0.4, s);
        }
        else if (vid < HTUBE + 648)   // 6 front feeding tentacles under head (2 segments each)
        {
            uint k = vid - HTUBE - 576;
            uint ft = k / 12, m = (k % 12) / 6, corner = k % 6;
            float sgn = (ft % 2) == 0 ? 1 : -1;
            uint rIdx = ft / 2;
            float3 root = f * (0.41 * S) + up * zBase;
            float s = (m + cu[corner]) / 2.0;
            float side = cr[corner] ? 1 : -1;
            float sw = 0.015 * S * sin(t * 2.5 + ft * 1.4);
            float3 p0 = root + f * (0.04 * S * s + rIdx * 0.012 * S) + sd * (sgn * (0.012 * S + 0.04 * S * s) + sw) -
                        up * (0.12 * S * s);
            float3 p1 = p0 + f * 0.01 * S - up * 0.02 * S;
            float3 rs = ribbonSide(b.pos.xyz + p0, normalize(p1 - p0 + 1e-6));
            lp = p0 + rs * max(S * 0.006 * (1 - 0.6 * s), length(b.pos.xyz + p0) * 0.0006) * side;
            n = normalize(-normalize(b.pos.xyz + p0) + rs * side);
            o.uv = float2(s, ft);
            o.part = 2;
        }
        else return degenerate(iid);
    }
    else if (kind == 5)   // Wiwaxia: domed oval iridescent scale-armored slug + twin rows of sweeping saber blades
    {
        if (vid < WTUBE)
        {
            uint quad = vid / 6, corner = vid % 6;
            uint sg = quad / 10, sdn = quad % 10;
            float u = (sg + cu[corner]) / 10.0, th = (sdn + cr[corner]) / 10.0 * 6.28318;
            float env = pow(saturate(sin(3.14159 * u)), 0.55);
            float w = b.shape.x * S * env;
            float h = b.shape.x * 0.72 * S * env;
            float sth = sin(th);
            float z = sth < 0 ? max(0.002, h * (0.18 + 0.18 * sth)) : h * (0.18 + 0.85 * sth);
            lp = f * S * (0.5 - u) + sd * (w * cos(th)) + up * z;
            n = normalize(sd * cos(th) * 0.8 + up * max(sth, 0.1));
            o.uv = float2(u, th);
            o.ao = 0.35 + 0.65 * saturate(0.45 + 0.7 * sth);
        }
        else if (vid < WTUBE + 336)   // up to 14 sweeping saber-like dorsal blades (7 pairs, 4 segments each)
        {
            uint k = vid - WTUBE;
            uint sb = k / 24, m = (k % 24) / 6, corner = k % 6;
            uint pairIdx = sb / 2;
            if (pairIdx >= (uint)b.shape.y || pairIdx >= 7) return degenerate(iid);
            float sgn = (sb % 2) == 0 ? 1 : -1;
            float u = 0.16 + pairIdx * 0.11;
            float env = pow(saturate(sin(3.14159 * u)), 0.55) * b.shape.z;
            float s = (m + cu[corner]) / 4.0;
            float side = cr[corner] ? 1 : -1;
            float sw = 0.015 * S * sin(t * 1.4 + pairIdx * 0.9) * s;
            float3 p0 = f * (S * (0.5 - u) - 0.08 * S * pow(s, 1.5)) +
                        sd * (sgn * (0.12 * S * env + 0.24 * S * s * env) + sw) +
                        up * (0.16 * S * env + 0.34 * S * env * sin(s * 1.45));
            float s2 = s + 0.05;
            float3 p1 = f * (S * (0.5 - u) - 0.08 * S * pow(s2, 1.5)) +
                        sd * (sgn * (0.12 * S * env + 0.24 * S * s2 * env) + sw) +
                        up * (0.16 * S * env + 0.34 * S * env * sin(s2 * 1.45));
            float3 rs = ribbonSide(b.pos.xyz + p0, normalize(p1 - p0 + 1e-6));
            float w = max(S * 0.022 * (1 - 0.85 * s), length(b.pos.xyz + p0) * 0.0008);
            lp = p0 + rs * w * side;
            n = normalize(-normalize(b.pos.xyz + p0) + rs * side * 1.2);
            o.uv = float2(s, sb);
            o.part = 1;   // iridescent bronze/gold saber blades
        }
        else return degenerate(iid);
    }
    else                  // Opabinia (kind == 6): segmented bottom-skimmer + 11 lobe pairs + V-tail + proboscis + 5 eyes
    {
        float zHov = S * 0.13 + 0.015 * S * sin(ph * 1.8);
        if (vid < OTUBE)
        {
            uint quad = vid / 6, corner = vid % 6;
            uint sg = quad / 8, sdn = quad % 8;
            float u = (sg + cu[corner]) / 10.0, th = (sdn + cr[corner]) / 8.0 * 6.28318;
            float env = pow(saturate(sin(3.14159 * u)), 0.52);
            float seg = 1 + 0.06 * sin(u * 13.0 * 6.28318);
            float w = b.shape.x * S * env * seg;
            float h = b.shape.x * 0.58 * S * env * seg;
            lp = f * S * (0.45 - u * 0.90) + sd * (w * cos(th)) + up * (zHov + h * sin(th));
            n = normalize(sd * cos(th) * 0.7 + up * sin(th));
            o.uv = float2(u, th);
            o.ao = 0.45 + 0.55 * saturate(0.5 + 0.5 * sin(th));
        }
        else if (vid < OTUBE + 132)   // 22 lateral swimming lobes (11 pairs) undulating in a metachronal wave
        {
            uint k = vid - OTUBE;
            uint lb = k / 6, corner = k % 6;
            uint pairIdx = lb / 2;
            if (pairIdx >= (uint)b.shape.y || pairIdx >= 11) return degenerate(iid);
            float sgn = (lb % 2) == 0 ? 1 : -1;
            float u0 = 0.14 + pairIdx * 0.066, u1 = u0 + 0.078;
            float env = sin(3.14159 * (pairIdx + 1) / 12.0);
            float span = (0.11 + 0.11 * env) * S;
            float dz = 0.028 * S * sin(ph * 4.0 - pairIdx * 0.85);
            float yr = b.shape.x * S * 0.78 * pow(saturate(sin(3.14159 * u0)), 0.5);
            float3 p00 = f * S * (0.45 - u0 * 0.90) + sd * (sgn * yr) + up * (zHov - 0.01 * S);
            float3 p10 = f * S * (0.45 - u1 * 0.90) + sd * (sgn * yr * 0.95) + up * (zHov - 0.01 * S);
            float3 p11 = f * S * (0.45 - (u1 + 0.02) * 0.90) + sd * (sgn * (yr + span * 0.9)) + up * (zHov - 0.025 * S + dz);
            float3 p01 = f * S * (0.45 - (u0 + 0.01) * 0.90) + sd * (sgn * (yr + span)) + up * (zHov - 0.025 * S + dz);
            lp = quadCorner(corner, p00, p10, p11, p01);
            n = up;
            o.uv = float2(u0, lb);
            o.part = 1;
        }
        else if (vid < OTUBE + 156)   // upturned V-tail fan (4 blades)
        {
            uint k = vid - OTUBE - 132;
            uint bl = k / 6, corner = k % 6;
            float sgn = (bl % 2) == 0 ? 1 : -1;
            float ang = (bl < 2 ? 0.38 : 0.78);
            float rl = (bl < 2 ? 0.20 : 0.17) * S;
            float3 root = f * (-0.43 * S) + up * zHov;
            float3 p1 = root + f * (-rl * cos(ang)) + sd * (sgn * rl * sin(ang)) + up * (0.09 * S);
            float3 p2 = root + f * (-rl * 0.85 * cos(ang + 0.28)) + sd * (sgn * rl * 0.85 * sin(ang + 0.28)) + up * (0.06 * S);
            float3 p3 = root + f * (-rl * 0.35 * cos(ang + 0.14)) + sd * (sgn * rl * 0.35 * sin(ang + 0.14)) + up * (0.03 * S);
            lp = quadCorner(corner, root, p1, p2, p3);
            n = up;
            o.uv = float2(1, bl);
            o.part = 1;
        }
        else if (vid < OTUBE + 204)   // flexible curving frontal grasping proboscis (6 segs) + twin claw tips (2 quads)
        {
            uint k = vid - OTUBE - 156;
            uint sg = k / 6, corner = k % 6;
            float reach = 0.26 * S * b.shape.z;
            float swp = 0.04 * S * sin(ph * 2.2);
            if (sg < 6)
            {
                float s = (sg + cu[corner]) / 6.0;
                float side = cr[corner] ? 1 : -1;
                float3 p0 = f * (0.43 * S + reach * s) + sd * (swp * s + 0.025 * S * sin(s * 3.2)) +
                            up * (zHov - 0.01 * S - 0.09 * S * pow(s, 1.5) + 0.04 * S * sin(s * 2.8));
                float s2 = s + 0.05;
                float3 p1 = f * (0.43 * S + reach * s2) + sd * (swp * s2 + 0.025 * S * sin(s2 * 3.2)) +
                            up * (zHov - 0.01 * S - 0.09 * S * pow(s2, 1.5) + 0.04 * S * sin(s2 * 2.8));
                float3 rs = ribbonSide(b.pos.xyz + p0, normalize(p1 - p0 + 1e-6));
                lp = p0 + rs * max(S * 0.016 * (1 - 0.45 * s), length(b.pos.xyz + p0) * 0.0007) * side;
                n = normalize(-normalize(b.pos.xyz + p0) + rs * side);
                o.uv = float2(s, 0);
                o.part = 0;
            }
            else   // twin tiny grasping pincer jaws at tip of proboscis
            {
                float sgn = sg == 6 ? 1 : -1;
                float3 tip = f * (0.43 * S + reach) + sd * (swp + 0.025 * S * sin(3.2)) + up * (zHov - 0.10 * S + 0.04 * S * sin(2.8));
                float3 c0 = tip;
                float3 c1 = tip + f * (0.04 * S) + sd * (sgn * 0.025 * S);
                float3 c2 = tip + f * (0.05 * S) + sd * (sgn * 0.008 * S) - up * (0.01 * S);
                float3 c3 = tip + f * (0.015 * S) - up * (0.01 * S);
                lp = quadCorner(corner, c0, c1, c2, c3);
                n = up;
                o.uv = float2(1, 0);
                o.part = 1;
            }
        }
        else if (vid < OTUBE + 264)   // 5 iconic stalked dark eyes across the head (12 verts each = 2 crossed quads)
        {
            uint k = vid - OTUBE - 204;
            uint eye = k / 12, q2 = (k % 12) / 6, corner = k % 6;
            static const float ex[5] = { 0.37, 0.40, 0.41, 0.40, 0.37 };
            static const float ey[5] = { -0.06, -0.03, 0.0, 0.03, 0.06 };
            static const float ez[5] = { 0.055, 0.064, 0.068, 0.064, 0.055 };
            float3 ec = f * (ex[eye] * S) + sd * (ey[eye] * S) + up * (zHov + ez[eye] * S);
            float er = 0.014 * S;
            float3 ax = q2 == 0 ? f : sd;
            lp = ec + ax * ((cu[corner] ? 1 : -1) * er) + up * ((cr[corner] ? 1 : -1) * er);
            n = up;
            o.uv = float2(0, 0);
            o.part = 3;   // glossy black eye marker
        }
        else return degenerate(iid);
    }
    float3 wr = b.pos.xyz + lp;
    o.wpos = wr;
    o.n = n;
    o.pos = clipOf(wr);
    return o;
}
)"
R"(
float4 PSBeing(LifeOut i) : SV_Target
{
    // drawn into the game's own depth buffer with the hardware depth test (no depth reads here)
    if (pointInAnyDry(i.wpos)) discard;
    float bDist = max(length(i.wpos), 1e-3);
    float tStart = dryStartDistF(i.wpos, bDist);
    if (bDist <= tStart + 0.05) discard;
    Being b = beings[i.id];
    uint kind = (uint)(b.fwd.w + 0.5);
    float d = max(length(i.wpos), 1e-3);
    float3 V = -i.wpos / d;
    float3 N = normalize(i.n);
    if (dot(N, V) < 0) N = -N;
    float3 albedo = b.colA.rgb;
    float3 glow = 0;
    float night = glowLevel(i.wpos) * lifeParams.y * b.colA.w;
    if (kind <= 1)
    {
        if (i.part == 0) albedo = lerp(b.colA.rgb * 0.6, b.colA.rgb, i.uv.x);
        else if (i.part == 2) albedo = lerp(b.colA.rgb, b.colB.rgb, 0.5);
        else
        {
            albedo = lerp(b.colB.rgb, saturate(b.colB.rgb * 1.3 + 0.1), i.uv.x);
            glow = b.colB.rgb * smoothstep(0.65, 1, i.uv.x) * night * (0.6 + 0.4 * sin(misc.y * 2 + b.colB.w * 20 + i.uv.y));
        }
    }
    else if (kind == 2)
    {
        float dots = step(0.8, hash2(floor(float2(i.uv.x * 14, i.uv.y * 4)) + b.colB.w * 13));
        albedo = lerp(b.colA.rgb, b.colB.rgb, dots * 0.8) * lerp(1.15, 0.85, frac(i.uv.y));
    }
    else if (kind == 4)   // Hallucigenia: segmented worm trunk + bright ivory/gold dorsal spines (subtle tip glow)
    {
        if (i.part == 1)
        {
            albedo = lerp(b.colB.rgb * 0.85, saturate(b.colB.rgb * 1.2 + 0.08), i.uv.x);
            glow = b.colB.rgb * smoothstep(0.6, 1.0, i.uv.x) * night * 0.55;
        }
        else if (i.part == 2)
            albedo = lerp(b.colA.rgb, b.colB.rgb, 0.35);
        else
        {
            float ring = smoothstep(-0.2, 0.5, sin(i.uv.x * 52.0));
            albedo = lerp(b.colA.rgb, lerp(b.colA.rgb, b.colB.rgb, 0.55), ring * 0.65);
        }
    }
    else if (kind == 5)   // Wiwaxia: imbricated overlapping sclerite scales + thin-film diffraction iridescence!
    {
        float ndv = saturate(dot(N, V));
        float3 irid = 0.5 + 0.5 * cos(6.28318 * ((1 - ndv) * 1.9 + b.colB.w + float3(0, 0.33, 0.67)));
        if (i.part == 1)
        {
            albedo = lerp(b.colB.rgb, lerp(b.colB.rgb, irid, 0.45), i.uv.x);
            glow = b.colB.rgb * smoothstep(0.7, 1.0, i.uv.x) * night * 0.35;
        }
        else
        {
            // overlapping diamond/leaf sclerite tile pattern
            float2 sg = float2(i.uv.x * 16.0, i.uv.y / 6.28318 * 14.0);
            float2 sc = floor(sg);
            float stag = frac(sc.y * 0.5) > 0.25 ? 0.5 : 0.0;
            float2 sf = frac(sg + float2(stag, 0)) - 0.5;
            float tile = smoothstep(0.48, 0.18, length(sf * float2(1.0, 1.25)));
            albedo = lerp(b.colA.rgb * 0.55, lerp(b.colA.rgb, b.colB.rgb, 0.35), tile);
            albedo = lerp(albedo, irid * 0.85 + albedo * 0.35, pow(1 - ndv, 1.5) * 0.55);
        }
    }
    else if (kind == 6)   // Opabinia: segmented amber/teal trunk + contrasting swimming lobes + 5 glossy dark eyes
    {
        if (i.part == 3) albedo = float3(0.02, 0.03, 0.04);
        else if (i.part == 1)
        {
            albedo = b.colB.rgb;
            glow = b.colB.rgb * night * 0.25;
        }
        else
        {
            float seg = smoothstep(-0.25, 0.45, sin(i.uv.x * 13.0 * 6.28318));
            albedo = lerp(b.colA.rgb * 0.55, lerp(b.colA.rgb, b.colB.rgb, 0.35), seg);
        }
    }
    else if (i.part == 1)
    {
        albedo = b.colB.rgb;   // sea cucumber feeding tentacles (faint glow at depth)
        glow = b.colB.rgb * smoothstep(0.5, 1.0, i.uv.x) * night * 0.45;
    }
    else
    {
        // body: uv.x 0..1 along it, uv.y the angle around it (radians; underside where sin < 0)
        float along = i.uv.x, around = i.uv.y / 6.28318;
        // the species' pattern, from its colours (the same for every member): spots, lengthwise stripes or rings
        float sp = frac(dot(b.colB.rgb, float3(12.9898, 78.233, 37.719)) * 43.758);
        uint pat = (uint)(sp * 2.999);
        float pattern;
        if (pat == 0)   // irregular round spots, each animal its own layout
        {
            float2 g = float2(along * 11, around * 7);
            float2 cell = floor(g), fc = frac(g);
            float2 ctr = 0.25 + 0.5 * float2(hash2(cell + b.colB.w * 17), hash2(cell + b.colB.w * 17 + 5.3));
            float rr = 0.14 + 0.18 * hash2(cell + 9.1);
            pattern = smoothstep(rr, rr * 0.55, length(fc - ctr)) * step(0.3, hash2(cell + 2.7));
        }
        else if (pat == 1)   // stripes along the body, gently wavy
        {
            float st = sin(around * 6.28318 * (4 + floor(sp * 7) % 3) + sin(along * 9 + sp * 30) * 0.35);
            pattern = smoothstep(0.15, 0.55, st);
        }
        else   // light and dark rings around the body
        {
            float rg = sin(along * (16 + 10 * frac(sp * 7)) + sin(around * 6.28318 + sp * 20) * 0.25);
            pattern = smoothstep(-0.25, 0.35, rg);
        }
        albedo = lerp(b.colA.rgb, b.colB.rgb, pattern * 0.85);
        // warts: round raised bumps (bump-mapped through the screen-space derivatives), paler at their tips
        float2 gw = float2(along * 20, around * 10);
        float2 cw = floor(gw), fw = frac(gw);
        float2 cWart = 0.3 + 0.4 * float2(hash2(cw + b.colB.w * 3), hash2(cw + b.colB.w * 3 + 1.7));
        float wart = smoothstep(0.32, 0.0, length(fw - cWart)) * step(0.45, hash2(cw + 4.4));
        float3 dpx = ddx(i.wpos), dpy = ddy(i.wpos);
        float hx = ddx(wart), hy = ddy(wart);
        float3 r1 = cross(dpy, N), r2 = cross(N, dpx);
        float det = dot(dpx, r1);
        if (abs(det) > 1e-12) N = normalize(N - 0.004 * (hx * r1 + hy * r2) / det * sign(det));
        albedo *= 1 + 0.25 * wart;
        // the underside, resting on the seabed, is paler
        albedo = lerp(albedo, albedo * 0.6 + 0.2, saturate(-sin(i.uv.y)) * 0.5);
    }
    float depthBelow = max(inscDepth.w - i.wpos.z, 0);
    float3 down = exp(-kdStr.xyz * depthBelow);
    float3 col = litBy(N, i.wpos, albedo * i.ao) * lifeParams.w + glow;
    // a wet sheen (sunlight + diver's headlamp specular so deep benthic critters glisten when lit!)
    float3 r = reflect(-V, N);
    float3 lamp = lampLight(N, i.wpos);
    float sheen = kind == 5 ? 0.65 : 0.35;
    col += (surfGlint.xyz * down * (pow(saturate(dot(r, sunDay.xyz)), 40) * sunDay.w * 0.5 +
                                    pow(1 - saturate(dot(N, V)), 4) * 0.08) +
            lamp * pow(1 - saturate(dot(N, V)), 2.5) * sheen) * i.ao;
    if (i.part == 1)
        col += b.colB.rgb * surfGlint.xyz * down * pow(saturate(dot(-V, sunDay.xyz)), 3) * sunDay.w * 0.35;
    return float4(max(foggedAt(col, i.wpos, bDist, tStart) + shaftsTo(i.wpos, i.pos.xy) + lampPlumeTo(i.wpos, i.pos.xy), 0), 1);
}
)"
R"(
// Land probes (fauna.cpp buildProbes): one point per probe on the top pixel row; each reads the scene depth where its
// world point projects and reports whether the point lies behind a surface (inside land, a rock, a hull).
// Entries with w = 1 are seabed samples (benthos.cpp): a screen point whose depth gives a world position and normal.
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

float3 rayAt(int2 px, out bool valid)
{
    float raw = depthTex.Load(int3(px, 0));
    valid = raw > 0;
    float2 ndc = float2((px.x + 0.5) / camScreen.z * 2 - 1, 1 - (px.y + 0.5) / camScreen.w * 2);
    float3 a = row0.xyz - ndc.x * row3.xyz;
    float3 b = row1.xyz - ndc.y * row3.xyz;
    float3 d = normalize(cross(a, b));
    float3 fwd = normalize(row3.xyz);
    if (dot(d, fwd) < 0) d = -d;
    float viewZ = valid ? cNear.w / raw : 1e6;
    return d * viewZ / max(dot(d, fwd), 1e-3);
}

// Ground, not the tip of a plant or a thin leaf: the depth 8 px around the point stays near the plane through it
// (a seaweed tip has open water or the seabed metres behind it there). User, 2026-12-04: polyps on plant tips.
bool groundLike(int2 px, float3 p0, float3 nrm)
{
    const int2 offs[4] = { int2(8, 0), int2(-8, 0), int2(0, 8), int2(0, -8) };
    [unroll] for (int k = 0; k < 4; ++k)
    {
        bool v;
        float3 q = rayAt(clamp(px + offs[k], int2(0, 0), int2(camScreen.zw) - 1), v);
        if (!v) return false;
        float3 dq = q - p0;
        float l = length(dq);
        if (l > 3 || abs(dot(dq, nrm)) > 0.05 + 0.25 * l) return false;
    }
    return true;
}

void PSProbe(ProbeOut i)
{
    // (rayAt is defined above; the sample branch below and the ground fit use it)
    float4 entry = probes[i.id];
    if (entry.w > 0.5)   // seabed sample: world position and an up-facing normal, or w = -1
    {
        int2 px = int2((entry.x * 0.5 + 0.5) * camScreen.z, (0.5 - entry.y * 0.5) * camScreen.w);
        px = clamp(px, int2(0, 0), int2(camScreen.zw) - 4);
        bool v0, v1, v2;
        float3 p0 = rayAt(px, v0), p1 = rayAt(px + int2(3, 0), v1), p2 = rayAt(px + int2(0, 3), v2);
        float3 nrm = normalize(cross(p1 - p0, p2 - p0) + 1e-9);
        if (dot(nrm, -p0) < 0) nrm = -nrm;   // the side facing the camera
        bool ok = v0 && v1 && v2 && nrm.z > 0.5 && length(p1 - p0) < 1 && length(p2 - p0) < 1 && groundLike(px, p0, nrm);
        float packed = floor((nrm.x * 0.5 + 0.5) * 1023 + 0.5) * 1024 + floor((nrm.y * 0.5 + 0.5) * 1023 + 0.5);
        results[i.id] = float4(p0, ok ? packed : -1);
        return;
    }
    float3 p = entry.xyz;
    float dist = max(length(p), 1e-3);
    float4 r = float4(0, 0, entry.w > 1.5 ? -1 : dist, fishParams.z);   // unknown unless it projects on screen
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
            if (entry.w > 1.5)   // ground fit: the seabed's normal where the ray meets it (z: packed, or -1)
            {
                bool v0, v1, v2;
                float3 q0 = rayAt(px, v0), q1 = rayAt(px + int2(3, 0), v1), q2 = rayAt(px + int2(0, 3), v2);
                float3 nrm = normalize(cross(q1 - q0, q2 - q0) + 1e-9);
                if (dot(nrm, -q0) < 0) nrm = -nrm;
                bool ok = v0 && v1 && v2 && nrm.z > 0.3 && length(q1 - q0) < 1 && length(q2 - q0) < 1 &&
                          groundLike(px, q0, nrm);
                r.z = ok ? floor((nrm.x * 0.5 + 0.5) * 1023 + 0.5) * 1024 + floor((nrm.y * 0.5 + 0.5) * 1023 + 0.5) : -1;
            }
        }
    }
    results[i.id] = r;
}
)"
R"(
// ---- seabed shadows (before the beings): each being darkens the seabed it hides from the sun ----
// A ground-aligned quad per being covers its shadow; each pixel takes the seabed point from the scene depth and
// tests whether its ray towards the (refracted) sun passes the being's rough shape: a capsule standing up (polyps,
// sea pens), a flat disc (starfish) or a capsule lying along the body (sea cucumbers). Soft with distance, weighted
// by the direct sunlight at that depth, faded by the water in front; plus a little contact darkening at the base.
// Multiplicative blend: the output is the factor the scene keeps.
struct ShadowOut { float4 pos : SV_Position; nointerpolation uint id : TEXCOORD0; };

void beingCapsule(Being b, out float3 a, out float3 t, out float r)
{
    uint kind = (uint)(b.fwd.w + 0.5);
    float S = b.pos.w, e = saturate(b.up.w);
    float3 up = normalize(b.up.xyz);
    float3 f = b.fwd.xyz - up * dot(b.fwd.xyz, up);
    f = length(f) > 1e-4 ? normalize(f) : cross(up, float3(0, 1, 0));
    a = b.pos.xyz;
    if (kind == 0) { t = a + up * S * (0.3 + 0.7 * e); r = S * (0.2 + 0.25 * e); }
    else if (kind == 1) { t = a + up * S * (0.3 + 0.7 * e); r = S * 0.12; }
    else if (kind == 2) { t = a + up * S * 0.05; r = S * 0.75; }
    else if (kind == 4)   // Hallucigenia: raised horizontal trunk + spines
    {
        a = b.pos.xyz + up * (S * 0.26) - f * (S * 0.45);
        t = b.pos.xyz + up * (S * 0.26) + f * (S * 0.45);
        r = S * 0.14;
    }
    else if (kind == 5)   // Wiwaxia: domed oval body
    {
        float rc = b.shape.x * S;
        a = b.pos.xyz + up * (rc * 0.65) - f * (S * 0.35);
        t = b.pos.xyz + up * (rc * 0.65) + f * (S * 0.35);
        r = rc * 1.1;
    }
    else if (kind == 6)   // Opabinia: hovering segmented swimmer
    {
        a = b.pos.xyz + up * (S * 0.14) - f * (S * 0.45);
        t = b.pos.xyz + up * (S * 0.14) + f * (S * 0.45);
        r = S * 0.15;
    }
    else
    {
        float rc = b.shape.x * S;
        a = b.pos.xyz + up * rc * 0.8 - f * S * 0.5;
        t = b.pos.xyz + up * rc * 0.8 + f * S * 0.5;
        r = rc;
    }
}

ShadowOut VSShadow(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    Being b = beings[iid];
    float3 a, t;
    float r;
    beingCapsule(b, a, t, r);
    float3 up = normalize(b.up.xyz), s1, s2;
    basis(up, s1, s2);
    float3 sun = normalize(sunDay.xyz);
    float3 away = -(sun - up * dot(sun, up));                  // the shadow falls this way along the ground
    float h = max(dot(a - b.pos.xyz, up), dot(t - b.pos.xyz, up)) + r;
    float reach = min(h * length(away) / max(dot(sun, up), 0.25), 4 * h + r);
    float3 dir = length(away) > 1e-4 ? normalize(away) : s1;
    float3 c = b.pos.xyz + dir * reach * 0.5;
    float half1 = reach * 0.5 + r * 2 + length(t - a) * 0.5 + 0.05;
    float3 side = cross(up, dir);
    const float2 corners[6] = { float2(-1, -1), float2(1, -1), float2(1, 1), float2(-1, -1), float2(1, 1), float2(-1, 1) };
    float2 k = corners[vid % 6];
    float3 w = c + dir * k.x * half1 + side * k.y * half1 + up * 0.02;
    ShadowOut o;
    o.pos = clipOf(w);
    o.id = iid;
    return o;
}

// closest distance between the ray p + d * u (u >= 0) and the segment a..t; tRay: u at that point
float raySegment(float3 p, float3 d, float3 a, float3 t, out float tRay)
{
    float3 e = t - a, w0 = p - a;
    float aa = dot(d, d), bb = dot(d, e), cc = dot(e, e), dd = dot(d, w0), ee = dot(e, w0);
    float den = aa * cc - bb * bb;
    float sc = den > 1e-8 ? (bb * ee - cc * dd) / den : 0;
    float tc = den > 1e-8 ? (aa * ee - bb * dd) / den : (cc > 1e-8 ? ee / cc : 0);
    tc = saturate(tc);
    sc = max(sc, 0);
    sc = max((dot(a + e * tc - p, d)) / max(aa, 1e-8), 0);
    tRay = sc;
    float3 q = a + e * tc, pr = p + d * sc;
    return length(q - pr);
}

float4 PSShadow(ShadowOut i) : SV_Target
{
    bool valid;
    float3 p = rayAt(int2(i.pos.xy), valid);
    if (!valid || pointInAnyDry(p)) return 1;
    Being b = beings[i.id];
    float3 a, t;
    float r;
    beingCapsule(b, a, t, r);
    float3 base = b.pos.xyz;
    float near = length(p - base);
    float h = length(t - a) + r;
    if (near > 6 * h + 4 * r + 0.5) return 1;           // the pixel shows something else (in front, far behind)
    float3 sun = normalize(sunDay.xyz);
    // cast shadow: the sun ray from the seabed point passes through the shape (softer the farther it travels)
    float u;
    float dist = raySegment(p, sun, a, t, u);
    float soft = r * 0.6 + 0.06 * u;
    float cast = smoothstep(r + soft, r - soft * 0.5, dist) * step(0.02, u);
    float depthP = max(inscDepth.w - p.z, 0);
    float direct = sunDay.w * saturate(dot(exp(-kdStr.xyz * depthP), 0.333.xxx) * 1.3);
    // contact darkening right at the base (ambient light blocked by the being)
    float contact = smoothstep(r * 2.2 + 0.05, r * 0.5, length(p - lerp(a, t, 0.1)));
    float s = max(cast * 0.6 * direct, contact * 0.35) * fishParams.w;
    s *= dot(exp(-cNear.xyz * length(p)), 0.333.xxx) * kdStr.w + (1 - kdStr.w);   // the water in front hides it
    return float4((1 - s).xxx, 1);
}
)"
R"(
// ---- underwater bubbles (src/bubbles.cpp): camera-facing refracting spheres, premultiplied blend ----
struct Bubble { float4 pos; float4 vel; float4 misc; };
StructuredBuffer<Bubble> bubbles : register(t5);

struct BubbleOut
{
    float4 pos : SV_Position;
    float3 wpos : TEXCOORD0;
    float2 uv : TEXCOORD1;
    float3 params : TEXCOORD2;   // x alpha, y brightness, z radius
};

BubbleOut VSBubble(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    static const float2 kQuad[6] = {
        float2(-1, -1), float2(1, -1), float2(1, 1),
        float2(-1, -1), float2(1, 1),  float2(-1, 1)
    };
    Bubble b = bubbles[iid];
    BubbleOut o;
    float dist = length(b.pos.xyz);
    float r = b.pos.w;
    if (r <= 0 || b.vel.w <= 0 || dist < 0.08)
    {
        o.pos = float4(0, 0, 0, 1);
        o.wpos = 0;
        o.uv = 0;
        o.params = 0;
        return o;
    }
    float2 q = kQuad[vid % 6];
    float3 camRight = normalize(row0.xyz);
    float3 camUp = normalize(row1.xyz);
    // Keep very small distant bubbles from flickering sub-pixel; conserve energy by scaling alpha.
    float rVis = max(r, dist * 0.0014);
    float subPx = saturate(r / max(rVis, 1e-5));
    // Rising air bubbles flatten slightly horizontally and wobble gently as they ascend.
    float wobble = sin(b.misc.z * 2.1 + b.misc.x * 19.0) * saturate(r * 35.0);
    float rx = rVis * (1.06 + 0.07 * wobble);
    float ry = rVis * (0.94 - 0.07 * wobble);
    float3 wr = b.pos.xyz + camRight * (q.x * rx) + camUp * (q.y * ry);
    o.pos = clipOf(wr);
    o.wpos = wr;
    o.uv = q;
    o.params = float3(b.vel.w * subPx, b.misc.w, r);
    return o;
}

float4 PSBubble(BubbleOut i) : SV_Target
{
    float r2 = dot(i.uv, i.uv);
    if (r2 > 1.0 || i.params.x <= 0.001) discard;
    if (behindScene(i.pos, i.params.z + 0.03) || pointInAnyDry(i.wpos)) discard;
    float bubDist = max(length(i.wpos), 1e-3);
    float tStart = dryStartDistF(i.wpos, bubDist);
    if (bubDist <= tStart + 0.05) discard;
    float nz = sqrt(max(1.0 - r2, 0.0));
    float edge = smoothstep(1.0, 0.72, r2);
    float3 viewDir = normalize(i.wpos);
    float3 N = normalize(normalize(row0.xyz) * i.uv.x + normalize(row1.xyz) * i.uv.y - viewDir * nz);
    // Air-in-water total internal reflection gives a crisp silvery rim and a near-clear center.
    float fres = pow(1.0 - saturate(nz), 2.3);
    float bottomGlint = pow(saturate(-N.z), 2.8) * (1.0 - fres) * 0.30;
    float depthBelow = max(inscDepth.w - i.wpos.z, 0.0);
    float3 down = exp(-kdStr.xyz * depthBelow);
    float3 skyCol = lightHue(surfGlint.xyz * down, down);
    float3 env = inscDepth.xyz * 0.9 + skyCol * (0.30 + 0.50 * saturate(N.z * 0.5 + 0.5));
    float3 H = normalize(sunDay.xyz - viewDir);
    float sunSpec = pow(saturate(dot(N, H)), 40.0) * sunDay.w * causticGain(i.wpos);
    float3 sunCol = lightHue(surfGlint.xyz * down, down) * (2.2 * sunSpec);
    float3 lampDiff = lampLight(N, i.wpos);
    float3 lampSpec = 0;
    if (lampBeam.w > 0)
    {
        float3 toL = lampBeam.xyz - i.wpos;
        float dl = max(length(toL), 0.05);
        float3 L = toL / dl;
        float3 Hl = normalize(L - viewDir);
        float spot = dot(-L, normalize(row3.xyz));
        float cone = smoothstep(0.72, 0.93, spot) + 0.22 * smoothstep(0.35, 0.75, spot);
        float3 reach = exp(-cNear.xyz * dl * 0.72) / (1.0 + 0.025 * dl * dl);
        lampSpec = lampBeam.w * 7.0 * cone * reach * pow(saturate(dot(N, Hl)), 36.0);
    }
    float3 shellTint = lerp(env, float3(0.90, 0.97, 1.0) * (0.20 + 0.95 * dot(skyCol + inscDepth.xyz, 0.333)), 0.55);
    float3 col = (shellTint * (0.35 + 0.95 * fres + bottomGlint) + sunCol + lampDiff * (0.35 + 0.75 * fres) + lampSpec) *
                 i.params.y;
    float specBoost = saturate(sunSpec * 0.75 + dot(lampSpec, 0.333) * 0.55);
    float alpha = saturate((0.06 + 0.60 * fres + bottomGlint * 0.50 + specBoost) * edge * i.params.x);
    col = max(foggedAt(col, i.wpos, bubDist, tStart) + shaftsTo(i.wpos, i.pos.xy) + lampPlumeTo(i.wpos, i.pos.xy), 0.0);
    return float4(col * alpha, alpha);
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
    ID3DBlob* jellyVs = nullptr;
    ID3DBlob* jellyPs = nullptr;
    ID3DBlob* beingVs = nullptr;
    ID3DBlob* beingPs = nullptr;
    ID3D12PipelineState* jellyPso = nullptr;
    ID3D12PipelineState* beingPso = nullptr;
    ID3D12PipelineState* shadowPso = nullptr;
    ID3DBlob* shadowVs = nullptr;
    ID3DBlob* shadowPs = nullptr;
    ID3DBlob* bubbleVs = nullptr;
    ID3DBlob* bubblePs = nullptr;
    ID3D12PipelineState* bubblePso = nullptr;
    ID3D12Resource* bubbleUpload = nullptr;
    std::uint8_t* bubbleMapped = nullptr;
    ID3D12Resource* dryUpload = nullptr;
    std::uint8_t* dryMapped = nullptr;
    ID3D12Resource* jellyUpload = nullptr;
    std::uint8_t* jellyMapped = nullptr;
    ID3D12Resource* beingUpload = nullptr;
    std::uint8_t* beingMapped = nullptr;
    int probeSplit[kFishSlots][4]{};     // fish probes, jelly probes, seabed samples, ground snaps
    float probeCam[kFishSlots][3]{};     // camera position when they were drawn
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
    ID3D12Resource* sceneCopy = nullptr;   // refraction: the scene before the water pass (PIXEL_SHADER_RESOURCE)
    UINT64 sceneCopyW = 0;
    UINT sceneCopyH = 0;
    UINT64 fishFrame = 0;
};
Gpu g_gpu;
std::mutex g_gpuMutex;

bool compileShaders()
{
    ID3DBlob* errors = nullptr;
    const auto compile = [&](const char* entry, const char* target, ID3DBlob** out) {
        const HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, "SeaFieldWater", nullptr, nullptr, entry, target,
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
    if (Fauna::config().enabled || Drifters::config().enabled || Benthos::config().enabled || Bubbles::config().enabled) {
        const auto fish = [&](const char* entry, const char* target, ID3DBlob** out) {
            const HRESULT hr = D3DCompile(kFishShader, sizeof(kFishShader) - 1, "SeaFieldFish", nullptr, nullptr,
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
                             fish("VSProbe", "vs_5_0", &g_gpu.probeVs) && fish("PSProbe", "ps_5_0", &g_gpu.probePs) &&
                             fish("VSJelly", "vs_5_0", &g_gpu.jellyVs) && fish("PSJelly", "ps_5_0", &g_gpu.jellyPs) &&
                             fish("VSBeing", "vs_5_0", &g_gpu.beingVs) && fish("PSBeing", "ps_5_0", &g_gpu.beingPs) &&
                             fish("VSShadow", "vs_5_0", &g_gpu.shadowVs) && fish("PSShadow", "ps_5_0", &g_gpu.shadowPs) &&
                             fish("VSBubble", "vs_5_0", &g_gpu.bubbleVs) && fish("PSBubble", "ps_5_0", &g_gpu.bubblePs));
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
    D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 };   // t0 depth, t1 scene copy, t2 dryVols
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = { 0, 0, kWaterConstants };
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = { 1, &range };
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs{ 2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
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

    // slots 0..kRing-1: unused (formerly the water's depth); kRing + kFishTable * slot: the fish table (fauna);
    // kWaterTable + kWaterTableSlots * slot: the water's table (depth, scene copy, dry volumes)
    D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * (1 + kWaterTableSlots + kFishTable),
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    D3D12_DESCRIPTOR_HEAP_DESC rd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRing, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (FAILED(g_gpu.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                                                  reinterpret_cast<void**>(&g_gpu.srvHeap))) ||
        FAILED(g_gpu.device->CreateDescriptorHeap(&rd, __uuidof(ID3D12DescriptorHeap),
                                                  reinterpret_cast<void**>(&g_gpu.rtvHeap)))) {
        g_logger->error("[shader] CreateDescriptorHeap failed");
        return false;
    }
    // Upload ring for nearby dry hab volumes (used by both the water pass and the creature pass).
    {
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC dd{};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        dd.Width = static_cast<UINT64>(kFishSlots) * DryVolumes::kMaxGpu * sizeof(DryVolumes::GpuVolume);
        dd.Height = 1;
        dd.DepthOrArraySize = 1;
        dd.MipLevels = 1;
        dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_gpu.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd,
                                                         D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                         __uuidof(ID3D12Resource),
                                                         reinterpret_cast<void**>(&g_gpu.dryUpload))) ||
            FAILED(g_gpu.dryUpload->Map(0, nullptr, reinterpret_cast<void**>(&g_gpu.dryMapped)))) {
            g_logger->error("[shader] dry volume upload buffer failed");
            return false;
        }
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
    const D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7, 0, 0, 0 },
                                               { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 7 } };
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
    // seabed beings: as the fish (opaque, our depth); jellies: premultiplied blend, depth test without writes
    D3D12_GRAPHICS_PIPELINE_STATE_DESC bp = pd;
    bp.VS = { g_gpu.beingVs->GetBufferPointer(), g_gpu.beingVs->GetBufferSize() };
    bp.PS = { g_gpu.beingPs->GetBufferPointer(), g_gpu.beingPs->GetBufferSize() };
    // into the game's depth buffer (D32S8), so TAA reprojects them and fish/jellies/probes see them as scene
    bp.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC jp = pd;
    jp.VS = { g_gpu.jellyVs->GetBufferPointer(), g_gpu.jellyVs->GetBufferSize() };
    jp.PS = { g_gpu.jellyPs->GetBufferPointer(), g_gpu.jellyPs->GetBufferSize() };
    auto& jb = jp.BlendState.RenderTarget[0];
    jb.BlendEnable = TRUE;
    jb.SrcBlend = D3D12_BLEND_ONE;
    jb.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    jb.BlendOp = D3D12_BLEND_OP_ADD;
    jb.SrcBlendAlpha = D3D12_BLEND_ZERO;
    jb.DestBlendAlpha = D3D12_BLEND_ONE;
    jb.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    jb.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                               D3D12_COLOR_WRITE_ENABLE_BLUE;
    jp.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    // seabed shadows: multiply the scene by the factor the pixel keeps; no depth
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sp = pd;
    sp.VS = { g_gpu.shadowVs->GetBufferPointer(), g_gpu.shadowVs->GetBufferSize() };
    sp.PS = { g_gpu.shadowPs->GetBufferPointer(), g_gpu.shadowPs->GetBufferSize() };
    auto& sb = sp.BlendState.RenderTarget[0];
    sb.BlendEnable = TRUE;
    sb.SrcBlend = D3D12_BLEND_ZERO;
    sb.DestBlend = D3D12_BLEND_SRC_COLOR;
    sb.BlendOp = D3D12_BLEND_OP_ADD;
    sb.SrcBlendAlpha = D3D12_BLEND_ZERO;
    sb.DestBlendAlpha = D3D12_BLEND_ONE;
    sb.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    sb.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                               D3D12_COLOR_WRITE_ENABLE_BLUE;
    sp.DepthStencilState.DepthEnable = FALSE;
    sp.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(dev->CreateGraphicsPipelineState(&sp, __uuidof(ID3D12PipelineState),
                                                reinterpret_cast<void**>(&g_gpu.shadowPso)))) {
        g_logger->error("[fauna] seabed shadow pipeline failed");
        return false;
    }
    if (FAILED(dev->CreateGraphicsPipelineState(&bp, __uuidof(ID3D12PipelineState),
                                                reinterpret_cast<void**>(&g_gpu.beingPso))) ||
        FAILED(dev->CreateGraphicsPipelineState(&jp, __uuidof(ID3D12PipelineState),
                                                reinterpret_cast<void**>(&g_gpu.jellyPso)))) {
        g_logger->error("[fauna] jelly / seabed pipelines failed");
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC bubp = jp;
    bubp.VS = { g_gpu.bubbleVs->GetBufferPointer(), g_gpu.bubbleVs->GetBufferSize() };
    bubp.PS = { g_gpu.bubblePs->GetBufferPointer(), g_gpu.bubblePs->GetBufferSize() };
    if (FAILED(dev->CreateGraphicsPipelineState(&bubp, __uuidof(ID3D12PipelineState),
                                                reinterpret_cast<void**>(&g_gpu.bubblePso)))) {
        g_logger->error("[fauna] bubble pipeline failed");
        return false;
    }
    const UINT64 probeBytes = static_cast<UINT64>(kProbeEntries) * 16;
    if (!buffer(D3D12_HEAP_TYPE_UPLOAD, static_cast<UINT64>(kFishSlots) * Drifters::kMax * sizeof(Drifters::Instance),
                D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &g_gpu.jellyUpload) ||
        !buffer(D3D12_HEAP_TYPE_UPLOAD, static_cast<UINT64>(kFishSlots) * Benthos::kMax * sizeof(Benthos::Instance),
                D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &g_gpu.beingUpload) ||
        !buffer(D3D12_HEAP_TYPE_UPLOAD, static_cast<UINT64>(kFishSlots) * Bubbles::kMax * sizeof(Bubbles::Instance),
                D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &g_gpu.bubbleUpload) ||
        FAILED(g_gpu.jellyUpload->Map(0, nullptr, reinterpret_cast<void**>(&g_gpu.jellyMapped))) ||
        FAILED(g_gpu.beingUpload->Map(0, nullptr, reinterpret_cast<void**>(&g_gpu.beingMapped))) ||
        FAILED(g_gpu.bubbleUpload->Map(0, nullptr, reinterpret_cast<void**>(&g_gpu.bubbleMapped)))) {
        g_logger->error("[fauna] jelly / seabed / bubble buffers failed");
        return false;
    }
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
    D3D12_DESCRIPTOR_HEAP_DESC dh{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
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

// Refraction: a texture to copy the scene into (same description), recreated with the render size.
bool ensureSceneCopy(const D3D12_RESOURCE_DESC& sd)
{
    if (g_gpu.sceneCopy && g_gpu.sceneCopyW == sd.Width && g_gpu.sceneCopyH == sd.Height) {
        return true;
    }
    if (g_gpu.sceneCopy) {
        bool parked = false;
        for (auto& old : g_gpu.retired) {
            if (!old.r) {
                old = { g_gpu.sceneCopy, g_gpu.fishFrame };
                parked = true;
                break;
            }
        }
        if (!parked) return false;
        g_gpu.sceneCopy = nullptr;
    }
    D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC td = sd;
    td.Alignment = 0;
    td.MipLevels = 1;
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(g_gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
                                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                     __uuidof(ID3D12Resource),
                                                     reinterpret_cast<void**>(&g_gpu.sceneCopy)))) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            g_logger->warn("[shader] scene copy for refraction failed: refraction off");
        }
        g_gpu.sceneCopy = nullptr;
        return false;
    }
    g_gpu.sceneCopyW = sd.Width;
    g_gpu.sceneCopyH = sd.Height;
    return true;
}

// Called inside drawWater, with the scene bound as our render target and our descriptor heap set.
// Fish (opaque), seabed beings (opaque), jellies (blended), then the probe points whose results come back later.
float lifeScale(float life)
{
    const Fauna::Config& fc = Fauna::config();
    if (!fc.livingPlanetsOnly) return 1.0f;
    if (life >= 0.0f) return life;
    return fc.unknownPlanets ? 1.0f : 0.0f;
}

void srvBuffer(ID3D12Resource* buffer, UINT64 first, UINT count, UINT stride, D3D12_CPU_DESCRIPTOR_HANDLE at)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.FirstElement = first;
    d.Buffer.NumElements = (std::max)(count, 1u);
    d.Buffer.StructureByteStride = stride;
    g_gpu.device->CreateShaderResourceView(buffer, &d, at);
}

void drawFish(GCL* cl, ID3D12Resource* depth, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const D3D12_RESOURCE_DESC& sd,
              UINT slot, UINT dryRing, int dryCount, const float* waterConstants, const CameraData& cam,
              const RenderFx::WaterView& v)
{
    static LARGE_INTEGER freq{}, last{};
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    const float dt = last.QuadPart ? static_cast<float>(now.QuadPart - last.QuadPart) / freq.QuadPart : 0.0f;
    last = now;
    const bool anyLife = Fauna::config().enabled || Drifters::config().enabled || Benthos::config().enabled ||
                         Bubbles::config().enabled;
    if (g_gpu.fishFailed || !cam.ok || !anyLife) {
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
    const float rl = std::sqrt(cam.r0[0] * cam.r0[0] + cam.r0[1] * cam.r0[1] + cam.r0[2] * cam.r0[2]);
    const float ul = std::sqrt(cam.r1[0] * cam.r1[0] + cam.r1[1] * cam.r1[1] + cam.r1[2] * cam.r1[2]);
    const float fwd[3] = { cam.r3[0] / fl, cam.r3[1] / fl, cam.r3[2] / fl };
    const float right[3] = { rl > 1e-6f ? cam.r0[0] / rl : 1.0f, rl > 1e-6f ? cam.r0[1] / rl : 0.0f,
                             rl > 1e-6f ? cam.r0[2] / rl : 0.0f };
    const float up[3] = { ul > 1e-6f ? cam.r1[0] / ul : 0.0f, ul > 1e-6f ? cam.r1[1] / ul : 0.0f,
                          ul > 1e-6f ? cam.r1[2] / ul : 1.0f };
    const float surfaceZ = cam.pos[2] + (std::max)(0.0f, v.cameraDepth);
    const std::uint32_t frame = g_gpu.fishRing++;
    const UINT ring = frame % kFishSlots;
    const UINT64 probeBytes = static_cast<UINT64>(kProbeEntries) * 16;
    // probes and seabed samples drawn kProbeLag frames ago (their slot is reused below, so read it first)
    {
        const UINT old = (frame + kFishSlots - kProbeLag) % kFishSlots;
        if (g_gpu.probeTag[old] && frame - g_gpu.probeTag[old] >= kProbeLag && g_gpu.probeCount[old] > 0) {
            static float results[kProbeEntries * 4];
            std::memcpy(results, g_gpu.readbackMapped + old * probeBytes, sizeof(float) * 4 * g_gpu.probeCount[old]);
            const int* split = g_gpu.probeSplit[old];
            Fauna::readProbes(results, split[0], g_gpu.probeTag[old]);
            Drifters::readProbes(results + 4 * split[0], split[1], g_gpu.probeTag[old]);
            Benthos::setPlayer(v.player, v.playerOk);
            Benthos::readSamples(results + 4 * (split[0] + split[1]), split[2], g_gpu.probeCam[old], surfaceZ);
            Bubbles::readSamples(results + 4 * (split[0] + split[1]), split[2], g_gpu.probeCam[old], surfaceZ, v.player,
                                 v.playerOk);
            Benthos::readSnaps(results + 4 * (split[0] + split[1] + split[2]), split[3], g_gpu.probeCam[old],
                               g_gpu.probeTag[old]);
        }
        g_gpu.probeTag[ring] = 0;
    }
    const float life = lifeScale(v.fauna);
    Life::worldSeed() = v.planet;   // the planet's own species
    const float hide = Life::hidingDistance(waterConstants, 30.0f);   // waterConstants[0..2] = view attenuation
    auto* fish = reinterpret_cast<Fauna::Instance*>(g_gpu.fishMapped) + static_cast<size_t>(ring) * Fauna::kMaxFish;
    auto* jelly = reinterpret_cast<Drifters::Instance*>(g_gpu.jellyMapped) + static_cast<size_t>(ring) * Drifters::kMax;
    auto* being = reinterpret_cast<Benthos::Instance*>(g_gpu.beingMapped) + static_cast<size_t>(ring) * Benthos::kMax;
    auto* bubble = reinterpret_cast<Bubbles::Instance*>(g_gpu.bubbleMapped) + static_cast<size_t>(ring) * Bubbles::kMax;
    Fauna::setVisibility(hide);
    const int fishCount = Fauna::config().enabled ? Fauna::update(cam.pos, surfaceZ, fwd, dt, v.fauna, fish, Fauna::kMaxFish) : 0;
    // Jellies require deeper water (default >= 8 m; pelagic giants >= 18 m; 0 in shallow pools like Porrima II).
    const float seabedDepth = Benthos::floorDepth();
    const int jellyCount = Drifters::update(cam.pos, surfaceZ, seabedDepth, hide, dt, life, jelly, Drifters::kMax);
    const int beingCount = Benthos::update(cam.pos, surfaceZ, dt, life, hide, being, Benthos::kMax);
    const int bubbleCount = Bubbles::update(cam.pos, right, up, fwd, surfaceZ, hide, dt, v.playerHead,
                                            v.playerHeadOk && !v.dryInterior, v.firstPerson, v.wind, v.windDir, bubble,
                                            Bubbles::kMax);

    const std::uint32_t tag = (frame & 0xFFFFFF) ? (frame & 0xFFFFFF) : 1;
    float* probeOut = reinterpret_cast<float*>(g_gpu.probeMapped + ring * probeBytes);
    const int nf = fishCount > 0 ? Fauna::buildProbes(probeOut, Fauna::kMaxProbes, tag) : 0;
    const int nj = Drifters::buildProbes(probeOut + 4 * nf, Drifters::kMax, tag);
    const int nb = Benthos::buildSamples(probeOut + 4 * (nf + nj), Benthos::kSamples, tag);
    const int ns = Benthos::buildSnaps(probeOut + 4 * (nf + nj + nb), Benthos::kSnaps, tag);
    const int probes = nf + nj + nb + ns;
    if (fishCount + jellyCount + beingCount + bubbleCount + probes <= 0) {
        return;
    }

    float constants[kFishConstants];
    std::memcpy(constants, waterConstants, sizeof(float) * kNumConstants);
    // caustics: into water slots the creature shaders never read (misc.x, misc2.x, misc2.z; see causticGain)
    constants[32] = waterConstants[52];   // strength (0 when off or toggled off live)
    constants[40] = waterConstants[53];   // pattern frequency
    constants[42] = waterConstants[54];   // blur per metre of depth
    const auto offset = [&](const float* row) {
        return static_cast<float>(static_cast<double>(row[0]) * cam.pos[0] + static_cast<double>(row[1]) * cam.pos[1] +
                                  static_cast<double>(row[2]) * cam.pos[2] + row[3]);
    };
    const float k0 = offset(cam.r0), k1 = offset(cam.r1), k3 = offset(cam.r3);
    const float extra[11] = { Fauna::config().brightness, Fauna::config().shimmer, static_cast<float>(tag),
                              Benthos::config().shadows,
                              Drifters::config().glow, Benthos::config().glow, Drifters::config().brightness,
                              Benthos::config().brightness,
                              k0, k1, k3 };
    std::memcpy(constants + kNumConstants, extra, sizeof(extra));
    static ULONGLONG lastLog = 0;
    if (GetTickCount64() - lastLog > 10000) {
        lastLog = GetTickCount64();
        int kinds[Benthos::kKinds];
        Benthos::kindCounts(kinds);
        char line[320];
        std::snprintf(line, sizeof(line),
                      "[fauna] %d fish, %d jellies, %d seabed (polyps %d, pens %d, stars %d, cucs %d, hall %d, wiw %d, "
                      "opa %d; life %.2f, hide %.0f m)",
                      fishCount, jellyCount, beingCount, kinds[0], kinds[1], kinds[2], kinds[3], kinds[4], kinds[5],
                      kinds[6], life, hide);
        g_logger->info(line);
        char placed[320];
        Benthos::placementReport(surfaceZ, placed, sizeof(placed));
        g_logger->info(placed);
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
    cpu.ptr += g_gpu.srvStride;
    srvBuffer(g_gpu.fishUpload, static_cast<UINT64>(ring) * Fauna::kMaxFish, static_cast<UINT>(fishCount),
              sizeof(Fauna::Instance), cpu);
    cpu.ptr += g_gpu.srvStride;
    srvBuffer(g_gpu.probeUpload, static_cast<UINT64>(ring) * kProbeEntries, kProbeEntries, 16, cpu);
    cpu.ptr += g_gpu.srvStride;
    srvBuffer(g_gpu.jellyUpload, static_cast<UINT64>(ring) * Drifters::kMax, static_cast<UINT>(jellyCount),
              sizeof(Drifters::Instance), cpu);
    cpu.ptr += g_gpu.srvStride;
    srvBuffer(g_gpu.beingUpload, static_cast<UINT64>(ring) * Benthos::kMax, static_cast<UINT>(beingCount),
              sizeof(Benthos::Instance), cpu);
    cpu.ptr += g_gpu.srvStride;
    srvBuffer(g_gpu.bubbleUpload, static_cast<UINT64>(ring) * Bubbles::kMax, static_cast<UINT>(bubbleCount),
              sizeof(Bubbles::Instance), cpu);
    cpu.ptr += g_gpu.srvStride;
    srvBuffer(g_gpu.dryUpload, static_cast<UINT64>(dryRing) * DryVolumes::kMaxGpu, static_cast<UINT>(dryCount),
              sizeof(DryVolumes::GpuVolume), cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC us{};
    us.Format = DXGI_FORMAT_UNKNOWN;
    us.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    us.Buffer.NumElements = kProbeEntries;
    us.Buffer.StructureByteStride = 16;
    cpu.ptr += g_gpu.srvStride;
    g_gpu.device->CreateUnorderedAccessView(g_gpu.probeResults, nullptr, &us, cpu);

    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = g_gpu.dsvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE sceneDsv = dsv;
    sceneDsv.ptr += g_gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
    cl->SetGraphicsRootSignature(g_gpu.fishRoot);
    cl->SetGraphicsRoot32BitConstants(0, kFishConstants, constants, 0);
    cl->SetGraphicsRootDescriptorTable(1, gpu);

    // 1. probes and seabed samples first: they must see the scene without our seabed beings in it
    if (probes > 0) {
        transition(cl, g_gpu.probeResults, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cl->SetPipelineState(g_gpu.probePso);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
        cl->DrawInstanced(static_cast<UINT>(probes), 1, 0, 0);
        transition(cl, g_gpu.probeResults, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyBufferRegion(g_gpu.probeReadback, ring * probeBytes, g_gpu.probeResults, 0, probes * 16ull);
        transition(cl, g_gpu.probeResults, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        g_gpu.probeTag[ring] = tag;
        g_gpu.probeCount[ring] = probes;
        g_gpu.probeSplit[ring][0] = nf;
        g_gpu.probeSplit[ring][1] = nj;
        g_gpu.probeSplit[ring][2] = nb;
        g_gpu.probeSplit[ring][3] = ns;
        for (int c = 0; c < 3; ++c) g_gpu.probeCam[ring][c] = cam.pos[c];
    }
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // 2. seabed beings into the game's own depth buffer (hardware depth test against the scene; TAA then
    //    reprojects them like scene geometry, and fish and jellies are hidden behind them)
    if (beingCount > 0 && Benthos::config().shadows > 0.0f) {   // their shadows on the seabed first
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->SetPipelineState(g_gpu.shadowPso);
        cl->DrawInstanced(6, static_cast<UINT>(beingCount), 0, 0);
    }
    if (beingCount > 0) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        g_gpu.device->CreateDepthStencilView(depth, &dv, sceneDsv);
        transition(cl, depth, kSceneState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cl->OMSetRenderTargets(1, &rtv, FALSE, &sceneDsv);
        cl->SetPipelineState(g_gpu.beingPso);
        cl->DrawInstanced(kBeingVerts, static_cast<UINT>(beingCount), 0, 0);
        transition(cl, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, kSceneState);
    }
    // 3. fish (opaque) and jellies (blended) with our own depth, tested against the scene depth by hand
    cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    if (fishCount > 0) {
        cl->SetPipelineState(g_gpu.fishPso);
        cl->DrawInstanced(kFishVerts, static_cast<UINT>(fishCount), 0, 0);
    }
    if (jellyCount > 0) {
        cl->SetPipelineState(g_gpu.jellyPso);
        cl->DrawInstanced(kJellyVerts, static_cast<UINT>(jellyCount), 0, 0);
    }
    if (bubbleCount > 0) {
        cl->SetPipelineState(g_gpu.bubblePso);
        cl->DrawInstanced(6, static_cast<UINT>(bubbleCount), 0, 0);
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
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
}

bool safeGetDesc(ID3D12Resource* r, D3D12_RESOURCE_DESC& out)
{
    if (!r) return false;
    __try {
        out = r->GetDesc();
        return out.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && out.Width > 0 && out.Height > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Locate matching pre-upscale HDR scene (R11G11B10_FLOAT, ALLOW_RENDER_TARGET) and scene depth
// (R32G8X24_TYPELESS, ALLOW_DEPTH_STENCIL, identical Width x Height) for fallback passes (DLSS/FSR2/FSR3/XeSS
// and HDRComposite). Prefers key 0x1f / SRV-state inputs so compute upscaler UAV outputs are never selected.
bool findSceneAndDepthFallback(void* res, int maxSlots, ID3D12Resource*& sceneOut, ID3D12Resource*& depthOut)
{
    sceneOut = nullptr;
    depthOut = nullptr;
    struct Cand { ID3D12Resource* res; std::uint64_t key; D3D12_RESOURCE_DESC desc; };
    Cand scenes[8]{};
    int nScenes = 0;
    Cand depths[8]{};
    int nDepths = 0;

    for (int s = 0; s < maxSlots; ++s) {
        std::uint64_t key = 0;
        ID3D12Resource* r = passResource(res, s, &key);
        D3D12_RESOURCE_DESC desc{};
        if (!safeGetDesc(r, desc)) continue;
        if (desc.Format == DXGI_FORMAT_R11G11B10_FLOAT && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
            bool dup = false;
            for (int k = 0; k < nScenes; ++k) if (scenes[k].res == r) dup = true;
            if (!dup && nScenes < 8) scenes[nScenes++] = { r, key, desc };
        } else if (desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
            bool dup = false;
            for (int k = 0; k < nDepths; ++k) if (depths[k].res == r) dup = true;
            if (!dup && nDepths < 8) depths[nDepths++] = { r, key, desc };
        }
    }

    // If depth was not among this pass's direct handles (e.g. HDRComposite), look it up in the frame registry (res[1]).
    if (nDepths == 0 && nScenes > 0) {
        const std::uint64_t rptr = reinterpret_cast<std::uint64_t>(res);
        const std::uint64_t reg = q(rptr + 8);
        const std::uint32_t count = d(reg + 8);
        const std::uint64_t arr = q(reg + 0x10);
        for (std::uint32_t i = 0; i < count && i < 4096 && nDepths < 8; ++i) {
            const std::uint64_t e = arr + 0xd8ull * i;
            const std::uint64_t key = q(e + 0xb8);
            auto* dr = reinterpret_cast<ID3D12Resource*>(q(q(q(e + 0xc8) + 0x58) + 0x38));
            D3D12_RESOURCE_DESC desc{};
            if (!safeGetDesc(dr, desc)) continue;
            if (desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
                bool dup = false;
                for (int k = 0; k < nDepths; ++k) if (depths[k].res == dr) dup = true;
                if (!dup) depths[nDepths++] = { dr, key, desc };
            }
        }
    }

    // Score matching (scene, depth) pairs: exact key 0x1f/0x29 and SRV (non-UAV) state win cleanly even at 100% DLAA.
    int bestScore = -1;
    for (int i = 0; i < nScenes; ++i) {
        for (int j = 0; j < nDepths; ++j) {
            if (scenes[i].desc.Width != depths[j].desc.Width || scenes[i].desc.Height != depths[j].desc.Height) {
                continue;
            }
            int score = 1;
            if (scenes[i].key == kSceneKey) score += 20;
            if (depths[j].key == kDepthKey) score += 10;
            D3D12_RESOURCE_STATES st = kSceneState;
            if (lookupResourceState(scenes[i].res, st)) {
                if (st & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) score -= 50;   // upscaler output, not input
                else if (st & kSceneState) score += 8;
            }
            if (score > bestScore) {
                bestScore = score;
                sceneOut = scenes[i].res;
                depthOut = depths[j].res;
            }
        }
    }
    return sceneOut != nullptr && depthOut != nullptr && bestScore > 0;
}

void drawWater(void* ctx, void* res, const char* passName, bool isFallback, int fallbackMaxSlots)
{
    Shared p;
    {
        std::lock_guard lock(g_paramMutex);
        p = g_params;
    }
    // Track state from the first frame on, so the engine's heaps and resource barriers are known when the player dives.
    auto* cl = reinterpret_cast<GCL*>(q(q(q(reinterpret_cast<std::uint64_t>(ctx) + 0x138) + 0x120) + 0x60));
    if (!cl || !patchCommandList(reinterpret_cast<std::uint64_t>(cl))) {
        return;
    }
    const RenderFx::WaterView& v = p.view;
    if (v.strength <= 0.0f || GetTickCount64() - p.tick > 500) {
        return;
    }
    TrackedState* state = findState(cl);
    if (!state || (!state->numHeaps && !state->resetSeen)) {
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
    ID3D12Resource* scene = nullptr;
    ID3D12Resource* depth = nullptr;
    if (!isFallback) {
        scene = passResource(res, kSceneSlot, nullptr);
        depth = passResource(res, kDepthSlot, nullptr);
    } else {
        if (!findSceneAndDepthFallback(res, fallbackMaxSlots, scene, depth)) {
            return;
        }
    }
    if (!scene || !depth) {
        return;
    }
    D3D12_RESOURCE_DESC sd{};
    if (!checkFormats(scene, depth, sd)) {
        return;
    }
    const D3D12_RESOURCE_STATES sceneState = trackedResourceState(scene, kSceneState);
    const D3D12_RESOURCE_STATES depthState = trackedResourceState(depth, kSceneState);
    {
        static const char* lastActivePass = nullptr;
        if (passName != lastActivePass) {
            lastActivePass = passName;
            char line[192];
            std::snprintf(line, sizeof(line), "[shader] active pass: %s%s (scene state 0x%X, depth state 0x%X)",
                          passName, isFallback ? " [fallback]" : "", static_cast<unsigned>(sceneState),
                          static_cast<unsigned>(depthState));
            g_logger->info(line);
        }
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
    const UINT waterTable = kRing * (1 + kFishTable) + kWaterTableSlots * slot;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = g_gpu.srvHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(waterTable) * g_gpu.srvStride;
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = g_gpu.srvHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(waterTable) * g_gpu.srvStride;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(slot) * g_gpu.rtvStride;

    const CameraData cam = readCamera();
    const UINT dryRing = slot % kFishSlots;
    auto* dryDst =
        reinterpret_cast<DryVolumes::GpuVolume*>(g_gpu.dryMapped) + static_cast<size_t>(dryRing) * DryVolumes::kMaxGpu;
    float camFwd[3] = { 0.0f, 1.0f, 0.0f };
    if (cam.ok) {
        const float fl = std::sqrt(cam.r3[0] * cam.r3[0] + cam.r3[1] * cam.r3[1] + cam.r3[2] * cam.r3[2]);
        if (fl > 1e-6f) {
            camFwd[0] = cam.r3[0] / fl;
            camFwd[1] = cam.r3[1] / fl;
            camFwd[2] = cam.r3[2] / fl;
        }
    }
    const int dryCount = cam.ok ? DryVolumes::snapshotForGpu(cam.pos, camFwd, dryDst, DryVolumes::kMaxGpu) : 0;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_gpu.device->CreateShaderResourceView(depth, &srv, srvCpu);
    const float mDark = std::clamp(v.menuDark, 0.0f, 1.0f);
    const bool refract = mDark < 0.5f && g_cfg.refraction > 0.0f && ensureSceneCopy(sd);
    {
        D3D12_CPU_DESCRIPTOR_HANDLE copyCpu = srvCpu;
        copyCpu.ptr += g_gpu.srvStride;
        D3D12_SHADER_RESOURCE_VIEW_DESC cs{};
        cs.Format = DXGI_FORMAT_R11G11B10_FLOAT;
        cs.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        cs.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        cs.Texture2D.MipLevels = 1;
        // without refraction the slot still needs a valid view: a null one (never read, waves.w = 0)
        g_gpu.device->CreateShaderResourceView(refract ? g_gpu.sceneCopy : nullptr, &cs, copyCpu);
        copyCpu.ptr += g_gpu.srvStride;
        srvBuffer(g_gpu.dryUpload, static_cast<UINT64>(dryRing) * DryVolumes::kMaxGpu, static_cast<UINT>(dryCount),
                  sizeof(DryVolumes::GpuVolume), copyCpu);
    }
    D3D12_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_gpu.device->CreateRenderTargetView(scene, &rv, rtv);
    const float nearPlane = cam.nearPlane > 0.0f ? cam.nearPlane : g_cfg.nearPlane;
    const float ds = g_cfg.distanceScale;
    const float gain = g_cfg.inscatterScale;
    // In dark aquatic menu mode, run the exact same animated local-water shader (waves, shafts, local water colour),
    // but darkened & soft-capped so clear bright water never hides ships or planets, and deepen cameraDepth so the
    // surface horizon sits cleanly overhead instead of cutting across the middle of the menu.
    float insc[3] = { v.inscatter[0] * gain, v.inscatter[1] * gain, v.inscatter[2] * gain };
    if (mDark > 0.0f) {
        const float peak = (std::max)({ insc[0], insc[1], insc[2], 1e-4f });
        const float targetPeak = (std::min)(peak * 0.24f, 0.26f);
        const float darkScale = targetPeak / peak;
        const float s = 1.0f + (darkScale - 1.0f) * mDark;
        for (int c = 0; c < 3; ++c) insc[c] *= s;
    }
    const float menuDepth = (std::max)(0.0f, v.cameraDepth) +
                            ((std::max)((std::max)(0.0f, v.cameraDepth), 10.0f) - (std::max)(0.0f, v.cameraDepth)) *
                                mDark;
    const float sky = g_cfg.surfaceBrightness * v.surfaceGain * v.daylight * (1.0f - 0.82f * mDark);
    const float glint = g_cfg.glint * v.surfaceGain * (1.0f - 0.88f * mDark);
    const float shafts = g_cfg.shafts * (1.0f - 0.30f * mDark);
    static LARGE_INTEGER qpcFreq{};
    if (!qpcFreq.QuadPart) QueryPerformanceFrequency(&qpcFreq);
    LARGE_INTEGER qpcNow{};
    QueryPerformanceCounter(&qpcNow);
    const float seconds = static_cast<float>(
        static_cast<double>(qpcNow.QuadPart % (qpcFreq.QuadPart * 3600)) / static_cast<double>(qpcFreq.QuadPart));
    // wind (0..1; unknown = a light breeze): bigger, faster, steeper waves
    const float wind = (v.wind >= 0.0f ? v.wind : 0.3f) * g_cfg.windEffect + (1.0f - g_cfg.windEffect) * 0.3f;
    const float size = 0.7f + 1.3f * wind;
    const float speed = g_cfg.waveSpeed * (0.6f + 1.6f * wind);
    const float steep = g_cfg.waveChop * (0.6f + 1.4f * wind);
    // The helmet light / headlamp origin (camera-relative: diver's head in 3rd person, near eye in 1st person).
    float lampPos[3] = { 0.0f, 0.0f, 0.0f };
    if (v.playerOk) {
        for (int c = 0; c < 3; ++c) lampPos[c] = v.player[c] - cam.pos[c] + (c == 2 ? 1.6f : 0.0f);
        if (lampPos[0] * lampPos[0] + lampPos[1] * lampPos[1] + lampPos[2] * lampPos[2] > 100.0f) {
            lampPos[0] = lampPos[1] = lampPos[2] = 0.0f;   // implausibly far (camera elsewhere): from the camera
        }
    }
    // seabed caustics, live mode (Numpad .): 0 as configured, 1 without shadows, 2 off
    const float caustics = (v.causticsMode == 2 ? 0.0f : g_cfg.caustics) * (1.0f - mDark);
    const float causticShadows = v.causticsMode == 0 ? g_cfg.causticsShadows : 0.0f;
    const float lampW = mDark > 0.0f ? -mDark : (v.helmetLight ? g_cfg.lamp : 0.0f);
    const float constants[kWaterConstants] = {
        v.kd[0] * ds, v.kd[1] * ds, v.kd[2] * ds, nearPlane,
        v.kd[0], v.kd[1], v.kd[2], (std::min)(1.0f, v.strength),
        insc[0], insc[1], insc[2], menuDepth,
        v.toSun[0], v.toSun[1], v.toSun[2], v.daylight,
        0.55f * sky, 0.78f * sky, 1.0f * sky, glint,
        cam.r0[0], cam.r0[1], cam.r0[2], (mDark < 0.5f && v.helmetLight) ? g_cfg.lampBeam : 0.0f,
        cam.r1[0], cam.r1[1], cam.r1[2], static_cast<float>(dryCount),
        cam.r3[0], cam.r3[1], cam.r3[2], v.dryInterior ? 1.0f : 0.0f,
        g_cfg.maxDistance, seconds, shafts, g_cfg.shaftScale,
        std::fmod(cam.pos[0], 1000.0f), std::fmod(cam.pos[1], 1000.0f), static_cast<float>(sd.Width),
        static_cast<float>(sd.Height),
        g_cfg.surfaceBlend, cam.ok ? 1.0f + (std::max)(0.0f, g_cfg.shaftShadows) : 0.0f, steep, speed,
        1.0f / (g_cfg.waveSize * size), v.windDir[0], v.windDir[1], refract ? g_cfg.refraction : 0.0f,
        lampPos[0], lampPos[1], lampPos[2], lampW,
        caustics, g_cfg.causticsScale, g_cfg.causticsBlur, causticShadows,
    };
    const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(sd.Width), static_cast<float>(sd.Height), 0.0f, 1.0f };
    const D3D12_RECT sc{ 0, 0, static_cast<LONG>(sd.Width), static_cast<LONG>(sd.Height) };

    t_ours = true;
    transition(cl, depth, depthState, kSceneState);
    if (refract) {   // the scene as it is before our pass, for the refracted view through the surface
        transition(cl, scene, sceneState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(cl, g_gpu.sceneCopy, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(g_gpu.sceneCopy, scene);
        transition(cl, g_gpu.sceneCopy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(cl, scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    } else {
        transition(cl, scene, sceneState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    cl->SetDescriptorHeaps(1, &g_gpu.srvHeap);
    cl->SetPipelineState(g_gpu.pso);
    cl->SetGraphicsRootSignature(g_gpu.root);
    cl->SetGraphicsRoot32BitConstants(0, kWaterConstants, constants, 0);
    cl->SetGraphicsRootDescriptorTable(1, srvGpu);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->DrawInstanced(3, 1, 0, 0);
    if (mDark < 0.5f) {
        drawFish(cl, depth, rtv, sd, slot, dryRing, dryCount, constants, cam, v);
    }
    transition(cl, scene, D3D12_RESOURCE_STATE_RENDER_TARGET, sceneState);
    transition(cl, depth, kSceneState, depthState);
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

void ensureTrackingOnly(void* ctx)
{
    auto* cl = reinterpret_cast<GCL*>(q(q(q(reinterpret_cast<std::uint64_t>(ctx) + 0x138) + 0x120) + 0x60));
    if (cl) {
        patchCommandList(reinterpret_cast<std::uint64_t>(cl));
    }
}

void hookTaa(void* pass, void* ctx, void* res, void* spare)
{
    g_lastTaaTick.store(GetTickCount64(), std::memory_order_relaxed);
    try {
        drawWater(ctx, res, "TemporalAA_idTech7", false, 0);
    } catch (...) {
        t_ours = false;
    }
    g_origTaa(pass, ctx, res, spare);
}

template <Execute* OrigSlot, int MaxSlots>
void hookUpscaleFallback(const char* name, void* pass, void* ctx, void* res, void* spare)
{
    const ULONGLONG now = GetTickCount64();
    g_lastUpscaleTick.store(now, std::memory_order_relaxed);
    try {
        if (now - g_lastTaaTick.load(std::memory_order_relaxed) > 250) {
            drawWater(ctx, res, name, true, MaxSlots);
        } else {
            ensureTrackingOnly(ctx);
        }
    } catch (...) {
        t_ours = false;
    }
    (*OrigSlot)(pass, ctx, res, spare);
}

void hookDlss(void* p, void* c, void* r, void* s) { hookUpscaleFallback<&g_origDlss, 5>("DLSSUpscale", p, c, r, s); }
void hookFsr2(void* p, void* c, void* r, void* s) { hookUpscaleFallback<&g_origFsr2, 5>("FSR2Upscale", p, c, r, s); }
void hookFsr3(void* p, void* c, void* r, void* s) { hookUpscaleFallback<&g_origFsr3, 5>("FSR3Upscale", p, c, r, s); }
void hookXess(void* p, void* c, void* r, void* s) { hookUpscaleFallback<&g_origXess, 4>("XeSSUpscale", p, c, r, s); }

void hookHdrComposite(void* pass, void* ctx, void* res, void* spare)
{
    const ULONGLONG now = GetTickCount64();
    try {
        if (now - g_lastTaaTick.load(std::memory_order_relaxed) > 250 &&
            now - g_lastUpscaleTick.load(std::memory_order_relaxed) > 250) {
            drawWater(ctx, res, "HDRComposite", true, 5);
        } else {
            ensureTrackingOnly(ctx);
        }
    } catch (...) {
        t_ours = false;
    }
    g_origHdr(pass, ctx, res, spare);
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
    struct FallbackDef { const char* name; std::uint64_t id; Execute* orig; Execute hook; };
    const FallbackDef fallbacks[] = {
        { "DLSSUpscale", kDlssUpscaleVtableId, &g_origDlss, &hookDlss },
        { "FSR2Upscale", kFsr2UpscaleVtableId, &g_origFsr2, &hookFsr2 },
        { "FSR3Upscale", kFsr3UpscaleVtableId, &g_origFsr3, &hookFsr3 },
        { "XeSSUpscale", kXessUpscaleVtableId, &g_origXess, &hookXess },
        { "HDRComposite", kHdrCompositeVtableId, &g_origHdr, &hookHdrComposite },
    };
    int hookedFallbacks = 0;
    for (const auto& f : fallbacks) {
        try {
            REL::Relocation<std::uintptr_t> vt{ REL::ID(f.id) };
            *f.orig = reinterpret_cast<Execute>(vt.write_vfunc(kExecuteSlot, f.hook));
            ++hookedFallbacks;
        } catch (const std::exception& e) {
            logger.warn(std::string("[shader] fallback hook ") + f.name + " skipped: " + e.what());
        }
    }
    char line[160];
    std::snprintf(line, sizeof(line),
                  "[shader] TemporalAA_idTech7 hooked (+ %d/5 fallback passes: DLSS/FSR2/FSR3/XeSS/HDRComposite).",
                  hookedFallbacks);
    logger.info(line);
    return true;
}

void RenderFx::publish(const WaterView& view)
{
    std::lock_guard lock(g_paramMutex);
    g_params.view = view;
    g_params.tick = GetTickCount64();
}
