#include "render_fx.h"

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
constexpr UINT kRing = 64;   // descriptor ring (frames in flight x draws per frame, generously)
constexpr D3D12_RESOURCE_STATES kSceneState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

using Execute = void (*)(void* pass, void* ctx, void* res, void* spare);
Execute g_origTaa = nullptr;
Logger* g_logger = nullptr;
RenderFx::Config g_cfg;

struct Shared
{
    float strength = 0.0f;
    float kd[3]{};
    float inscatter[3]{};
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
// Our pipeline
const char kShader[] = R"(
Texture2D<float> depthTex : register(t0);
cbuffer Params : register(b0)
{
    float4 kdNear;          // xyz Kd (1/m), w near plane (m)
    float4 inscatterStr;    // xyz in-scattered water colour, w strength 0..1
    float4 misc;            // x max distance (m)
};
float4 VS(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
struct PSOut { float4 add : SV_Target0; float4 transmit : SV_Target1; };
PSOut PS(float4 pos : SV_Position)
{
    float raw = depthTex.Load(int3(pos.xy, 0));
    float dist = raw > 0 ? min(kdNear.w / raw, misc.x) : misc.x;   // reverse-Z: viewZ = near / depth
    float3 t = exp(-kdNear.xyz * dist);
    t = lerp(1.0.xxx, t, inscatterStr.w);
    PSOut o;
    o.add = float4(inscatterStr.xyz * (1 - t), 0);
    o.transmit = float4(t, 1);
    return o;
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
    return compile("VS", "vs_5_0", &g_gpu.vs) && compile("PS", "ps_5_0", &g_gpu.ps);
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
    params[0].Constants = { 0, 0, 12 };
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

    D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing,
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

bool checkFormats(ID3D12Resource* scene, ID3D12Resource* depth, D3D12_RESOURCE_DESC& sceneDesc)
{
    static ID3D12Resource* okScene = nullptr;
    static ID3D12Resource* okDepth = nullptr;
    static int warnings = 0;
    sceneDesc = scene->GetDesc();
    if (scene == okScene && depth == okDepth) {
        return true;
    }
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    const bool ok = sceneDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT && dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS &&
                    sceneDesc.Width == dd.Width && sceneDesc.Height == dd.Height &&
                    (sceneDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (ok) {
        okScene = scene;
        okDepth = depth;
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
    if (p.strength <= 0.0f || GetTickCount64() - p.tick > 500) {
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

    const float constants[12] = {
        p.kd[0] * g_cfg.distanceScale, p.kd[1] * g_cfg.distanceScale, p.kd[2] * g_cfg.distanceScale, g_cfg.nearPlane,
        p.inscatter[0] * g_cfg.inscatterScale, p.inscatter[1] * g_cfg.inscatterScale,
        p.inscatter[2] * g_cfg.inscatterScale, (std::min)(1.0f, p.strength),
        g_cfg.maxDistance, 0.0f, 0.0f, 0.0f,
    };
    const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(sd.Width), static_cast<float>(sd.Height), 0.0f, 1.0f };
    const D3D12_RECT sc{ 0, 0, static_cast<LONG>(sd.Width), static_cast<LONG>(sd.Height) };

    t_ours = true;
    transition(cl, scene, kSceneState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->SetDescriptorHeaps(1, &g_gpu.srvHeap);
    cl->SetPipelineState(g_gpu.pso);
    cl->SetGraphicsRootSignature(g_gpu.root);
    cl->SetGraphicsRoot32BitConstants(0, 12, constants, 0);
    cl->SetGraphicsRootDescriptorTable(1, srvGpu);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->DrawInstanced(3, 1, 0, 0);
    transition(cl, scene, D3D12_RESOURCE_STATE_RENDER_TARGET, kSceneState);
    restore(cl, *state);
    t_ours = false;

    static ULONGLONG lastLog = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastLog > 5000) {
        lastLog = now;
        char line[200];
        std::snprintf(line, sizeof(line), "[shader] drawing: Kd=(%.3f,%.3f,%.3f) inscatter=(%.3f,%.3f,%.3f) strength=%.2f",
                      p.kd[0], p.kd[1], p.kd[2], constants[4], constants[5], constants[6], constants[7]);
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

void RenderFx::publish(float strength, const float kd[3], const float inscatter[3])
{
    std::lock_guard lock(g_paramMutex);
    g_params.strength = strength;
    for (int i = 0; i < 3; ++i) {
        g_params.kd[i] = kd[i];
        g_params.inscatter[i] = inscatter[i];
    }
    g_params.tick = GetTickCount64();
}
