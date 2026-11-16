#include "render_probe.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <windows.h>
#include <d3d12.h>

// Layout (1.16.244, research/out/rp_hdrcomp/decomp.txt, FUN_142986050):
//   execute(pass, ctx, res): ctx+0x138 -> +0x120 = command context, whose +0x60 is the ID3D12GraphicsCommandList
//   (vfunc 12 DrawInstanced(3,1,0,0), 77/78 RSSetShadingRate*).
//   res[0] -> small vector: int at +8 (>= 0: heap, pointer at +0x10; else inline at +0x10) of 0x20-byte handles
//   {u32 a, u32 b, u32 c, ...}; slots used: 0x00 (input), 0x20, 0x40, 0x60, 0x80 (render target).
//   res[1] = registry: u32 count at +8, array at +0x10, stride 0xd8; key u64 at +0xb8, u32 at +0xc0; object at +0xc8.
//   Object: +0x14 width, +0x18 height, +0x58 binding handle.
namespace
{
constexpr std::uint64_t kHdrCompositeVtableId = 483884;
constexpr std::size_t kExecuteSlot = 7;
constexpr int kMaxDumps = 6;
constexpr int kMaxCaptures = 4;

using Execute = void (*)(void* pass, void* ctx, void* res, void* spare);

struct Hooked
{
    const char* name;
    std::uint64_t id;
    std::uintptr_t vtable = 0;
    Execute original = nullptr;
};

// Candidate passes around the end of lighting / before and after the upscaler (vtable Address Library IDs).
Hooked g_passes[] = {
    { "HDRComposite", 483884 },          { "VolumetricLightingApply", 484526 }, { "PostEffectPreUpscale", 497507 },
    { "DLSSProduceInputs", 497096 },     { "DLSSUpscale", 496351 },             { "FSR2ProduceInputs", 497100 },
    { "FSR2Upscale", 497102 },           { "FSR3Upscale", 497104 },             { "XeSSProduceInputs", 497107 },
    { "XeSSUpscale", 496354 },           { "TemporalAA_idTech7", 497712 },      { "DeferredComposite", 497030 },
    { "WaterRender", 497488 },           { "WaterPrepare", 497486 },            { "DepthPrepass", 497062 },
    { "MotionBlur", 497494 },            { "DepthOfFieldComposite", 497620 },   { "CompositeMomentBasedOIT", 484854 },
    { "UnsortedForwardBlendedPostMBOIT", 496441 }, { "ThinDeferredLighting", 496932 }, { "SkyLighting", 497386 },
    { "FullScreenColor_Bloom", 497699 }, { "PostSharpen", 497708 },             { "ScaleformComposite", 497272 },
    { "UI", 497421 },                    { "DistortionOutput", 497077 },        { "LensFlareDraw", 496157 },
    { "AtmosphericScattering", 495996 }, { "TiledDeferredLightingProcessLights", 497413 },
    { "CompositeHalfResOITParticles", 484850 }, { "RefractionMask", 496424 },
};

Logger* g_logger = nullptr;
std::atomic<int> g_calls{ 0 };
int g_dumps = 0;
bool g_insertDown = false;
std::atomic<int> g_captureState{ 0 };   // 0 idle, 1 armed (starts at next HDRComposite), 2 capturing
std::atomic<int> g_captureSeq{ 0 };
int g_captures = 0;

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

std::string moduleOf(std::uint64_t addr)
{
    HMODULE mod = nullptr;
    if (!addr || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     reinterpret_cast<LPCWSTR>(addr), &mod)) {
        return {};
    }
    char path[MAX_PATH]{};
    GetModuleFileNameA(mod, path, MAX_PATH);
    const char* base = std::strrchr(path, '\\');
    char buf[MAX_PATH + 32];
    std::snprintf(buf, sizeof(buf), "%s+0x%llx", base ? base + 1 : path,
                  static_cast<unsigned long long>(addr - reinterpret_cast<std::uint64_t>(mod)));
    return buf;
}

bool isD3dModule(std::uint64_t vtable)
{
    std::string m = moduleOf(vtable);
    for (auto& c : m) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return m.rfind("d3d12", 0) == 0;
}

struct ResInfo
{
    bool ok = false;
    D3D12_RESOURCE_DESC desc{};
    char name[96]{};
};

bool queryResourceRaw(std::uint64_t obj, D3D12_RESOURCE_DESC& desc, wchar_t* wname, UINT& wsize)
{
    __try {
        auto* unk = reinterpret_cast<IUnknown*>(obj);
        ID3D12Resource* res = nullptr;
        if (FAILED(unk->QueryInterface(__uuidof(ID3D12Resource), reinterpret_cast<void**>(&res))) || !res) {
            return false;
        }
        desc = res->GetDesc();
        if (FAILED(res->GetPrivateData(WKPDID_D3DDebugObjectNameW, &wsize, wname))) {
            wsize = 0;
        }
        res->Release();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

ResInfo queryResource(std::uint64_t obj)
{
    ResInfo info;
    if (!obj || !isD3dModule(q(obj))) {
        return info;
    }
    wchar_t wname[96]{};
    UINT wsize = sizeof(wname) - sizeof(wchar_t);
    if (!queryResourceRaw(obj, info.desc, wname, wsize)) {
        return info;
    }
    info.ok = true;
    WideCharToMultiByte(CP_UTF8, 0, wname, -1, info.name, sizeof(info.name) - 1, nullptr, nullptr);
    return info;
}

std::string describe(const ResInfo& r)
{
    char buf[256];
    std::snprintf(buf, sizeof(buf), "dim %d %llux%u x%u mips %u fmt %d flags 0x%x name '%s'",
                  static_cast<int>(r.desc.Dimension), static_cast<unsigned long long>(r.desc.Width), r.desc.Height,
                  r.desc.DepthOrArraySize, r.desc.MipLevels, static_cast<int>(r.desc.Format),
                  static_cast<unsigned>(r.desc.Flags), r.name);
    return buf;
}

// Look for D3D12 resources in an engine object: direct pointers in its first 0x100 bytes, and one level deeper.
std::string findResources(std::uint64_t obj)
{
    std::string out;
    for (std::uint64_t off = 0; off < 0x100; off += 8) {
        const std::uint64_t p = q(obj + off);
        if (p < 0x10000) {
            continue;
        }
        ResInfo r = queryResource(p);
        char buf[64];
        if (r.ok) {
            std::snprintf(buf, sizeof(buf), " [+0x%llx] ", static_cast<unsigned long long>(off));
            out += buf + describe(r);
            continue;
        }
        if (off < 0x80) {
            for (std::uint64_t off2 = 0; off2 < 0x80; off2 += 8) {
                const std::uint64_t p2 = q(p + off2);
                if (p2 < 0x10000) {
                    continue;
                }
                ResInfo r2 = queryResource(p2);
                if (r2.ok) {
                    std::snprintf(buf, sizeof(buf), " [+0x%llx->+0x%llx] ", static_cast<unsigned long long>(off),
                                  static_cast<unsigned long long>(off2));
                    out += buf + describe(r2);
                }
            }
        }
    }
    return out;
}

std::string hexRow(std::uint64_t addr, int qwords)
{
    std::string s;
    char buf[24];
    for (int i = 0; i < qwords; ++i) {
        std::snprintf(buf, sizeof(buf), " %llx", static_cast<unsigned long long>(q(addr + 8 * i)));
        s += buf;
    }
    return s;
}

void dump(void* pass, void* ctx, void* res)
{
    char buf[512];
    const std::uint64_t c = reinterpret_cast<std::uint64_t>(ctx);
    const std::uint64_t r = reinterpret_cast<std::uint64_t>(res);
    const std::uint64_t cmdCtx = q(q(c + 0x138) + 0x120);
    const std::uint64_t cmdList = q(cmdCtx + 0x60);
    std::snprintf(buf, sizeof(buf), "[rprobe] dump %d call %d: pass %p ctx %p res %p cmdctx %llx cmdlist %llx vt %s",
                  g_dumps, g_calls.load(), pass, ctx, res, static_cast<unsigned long long>(cmdCtx),
                  static_cast<unsigned long long>(cmdList), moduleOf(q(cmdList)).c_str());
    g_logger->info(buf);
    g_logger->info("[rprobe] ctx+0x100.. :" + hexRow(c + 0x100, 10) + " | cmdctx:" + hexRow(cmdCtx, 16));

    // The pass's own handles.
    const std::uint64_t vec = q(r);
    const std::uint64_t handles = static_cast<std::int32_t>(d(vec + 8)) >= 0 ? q(vec + 0x10) : vec + 0x10;
    const std::uint64_t reg = q(r + 8);
    const std::uint32_t count = d(reg + 8);
    const std::uint64_t arr = q(reg + 0x10);
    for (int slot = 0; slot <= 0x80; slot += 0x20) {
        const std::uint64_t h = handles + slot;
        const std::uint64_t key = q(h);
        const std::uint32_t key2 = d(h + 8);
        std::uint64_t obj = 0;
        for (std::uint32_t i = 0; i < count && i < 4096; ++i) {
            const std::uint64_t e = arr + 0xd8ull * i;
            if (q(e + 0xb8) == key && d(e + 0xc0) == key2) {
                obj = q(e + 0xc8);
                break;
            }
        }
        std::snprintf(buf, sizeof(buf), "[rprobe] pass slot 0x%02x key %llx/%x obj %llx w %u h %u :", slot,
                      static_cast<unsigned long long>(key), key2, static_cast<unsigned long long>(obj), d(obj + 0x14),
                      d(obj + 0x18));
        g_logger->info(buf + hexRow(obj, 16) + " |" + findResources(obj));
    }

    std::snprintf(buf, sizeof(buf), "[rprobe] registry %llx count %u", static_cast<unsigned long long>(reg), count);
    g_logger->info(buf);
    for (std::uint32_t i = 0; i < count && i < 4096; ++i) {
        const std::uint64_t e = arr + 0xd8ull * i;
        const std::uint64_t obj = q(e + 0xc8);
        std::snprintf(buf, sizeof(buf), "[rprobe] reg %3u key %llx/%x obj %llx w %u h %u vt %s :", i,
                      static_cast<unsigned long long>(q(e + 0xb8)), d(e + 0xc0), static_cast<unsigned long long>(obj),
                      d(obj + 0x14), d(obj + 0x18), moduleOf(q(obj)).c_str());
        g_logger->info(buf + findResources(obj));
    }
}

// --- command-list probe: barriers / descriptor heaps on the watched resources during a capture ---
// ID3D12GraphicsCommandList vtable: 26 ResourceBarrier, 28 SetDescriptorHeaps (the list is Streamline's proxy).
using ResourceBarrierFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
ResourceBarrierFn g_origBarrier = nullptr;
SetHeapsFn g_origSetHeaps = nullptr;
std::atomic<std::uint64_t> g_patchedVtable{ 0 };
std::atomic<std::uint64_t> g_watch[3]{};   // scene (0x1f), depth (0x29), TAA out (0x6e) ID3D12Resource*
const char* const kWatchNames[3] = { "scene1f", "depth29", "taa6e" };
std::atomic<int> g_heapLogs{ 0 };
std::atomic<int> g_barrierCalls{ 0 };
std::atomic<int> g_barrierLogs{ 0 };
thread_local const char* t_pass = nullptr;

void STDMETHODCALLTYPE hookBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    if (g_captureState.load() == 2 && b) {
        ++g_barrierCalls;
        for (UINT i = 0; i < n; ++i) {
            const std::uint64_t res = b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION
                                          ? reinterpret_cast<std::uint64_t>(b[i].Transition.pResource)
                                      : b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV
                                          ? reinterpret_cast<std::uint64_t>(b[i].UAV.pResource)
                                          : reinterpret_cast<std::uint64_t>(b[i].Aliasing.pResourceAfter);
            const char* tag = nullptr;
            if (res && b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && g_barrierLogs.load() < 400) {
                const ResInfo ri = queryResource(res);
                if (ri.ok && ri.desc.Height >= 720 &&
                    (ri.desc.Format == DXGI_FORMAT_R11G11B10_FLOAT || ri.desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS)) {
                    tag = ri.desc.Format == DXGI_FORMAT_R11G11B10_FLOAT ? "hdr" : "depth";
                }
            }
            if (tag) {
                ++g_barrierLogs;
                char buf[256];
                std::snprintf(buf, sizeof(buf),
                              "[rprobe] barrier seq %d tid %lu pass %s cl %p %s %llx sub %x 0x%x -> 0x%x flags %x",
                              g_captureSeq.load(), GetCurrentThreadId(), t_pass ? t_pass : "-", static_cast<void*>(cl), tag,
                              static_cast<unsigned long long>(res), b[i].Transition.Subresource,
                              static_cast<unsigned>(b[i].Transition.StateBefore),
                              static_cast<unsigned>(b[i].Transition.StateAfter), static_cast<unsigned>(b[i].Flags));
                g_logger->info(buf);
            }
            for (int w = 0; w < 3; ++w) {
                if (res && res == g_watch[w].load()) {
                    char buf[256];
                    std::snprintf(buf, sizeof(buf),
                                  "[rprobe] barrier seq %d tid %lu pass %s cl %p %s type %d sub %x 0x%x -> 0x%x flags %x",
                                  g_captureSeq.load(), GetCurrentThreadId(), t_pass ? t_pass : "-", static_cast<void*>(cl),
                                  kWatchNames[w], static_cast<int>(b[i].Type), b[i].Transition.Subresource,
                                  static_cast<unsigned>(b[i].Transition.StateBefore),
                                  static_cast<unsigned>(b[i].Transition.StateAfter), static_cast<unsigned>(b[i].Flags));
                    g_logger->info(buf);
                }
            }
        }
    }
    g_origBarrier(cl, n, b);
}

void STDMETHODCALLTYPE hookSetHeaps(ID3D12GraphicsCommandList* cl, UINT n, ID3D12DescriptorHeap* const* heaps)
{
    if (heaps && g_heapLogs.fetch_add(1) < 24) {   // first 24 calls after load, and per capture
        std::string line = "[rprobe] heaps tid " + std::to_string(GetCurrentThreadId()) + " pass " +
                           (t_pass ? t_pass : "-");
        for (UINT i = 0; i < n; ++i) {
            char buf[128];
            const D3D12_DESCRIPTOR_HEAP_DESC desc = heaps[i]->GetDesc();
            std::snprintf(buf, sizeof(buf), " | %p type %d num %u flags %x", static_cast<void*>(heaps[i]),
                          static_cast<int>(desc.Type), desc.NumDescriptors, static_cast<unsigned>(desc.Flags));
            line += buf;
        }
        g_logger->info(line);
    }
    g_origSetHeaps(cl, n, heaps);
}

void patchCommandList(std::uint64_t cmdList)
{
    const std::uint64_t vt = q(cmdList);
    std::uint64_t expected = 0;
    if (!vt || !g_patchedVtable.compare_exchange_strong(expected, vt)) {
        return;
    }
    auto* slots = reinterpret_cast<std::uint64_t*>(vt);
    DWORD old = 0;
    if (!VirtualProtect(slots + 26, 3 * sizeof(std::uint64_t), PAGE_EXECUTE_READWRITE, &old)) {
        g_logger->warn("[rprobe] cannot unprotect the command list vtable");
        return;
    }
    g_origBarrier = reinterpret_cast<ResourceBarrierFn>(slots[26]);
    g_origSetHeaps = reinterpret_cast<SetHeapsFn>(slots[28]);
    slots[26] = reinterpret_cast<std::uint64_t>(&hookBarrier);
    slots[28] = reinterpret_cast<std::uint64_t>(&hookSetHeaps);
    VirtualProtect(slots + 26, 3 * sizeof(std::uint64_t), old, &old);
    g_logger->info("[rprobe] command list vtable " + moduleOf(vt) + " patched (ResourceBarrier, SetDescriptorHeaps)");
}

// Resolve the watched resources by registry key (first match on the 64-bit key).
void resolveWatch(void* res)
{
    const std::uint64_t reg = q(reinterpret_cast<std::uint64_t>(res) + 8);
    const std::uint32_t count = d(reg + 8);
    const std::uint64_t arr = q(reg + 0x10);
    const std::uint64_t keys[3] = { 0x1f, 0x29, 0x6e };
    for (int w = 0; w < 3; ++w) {
        g_watch[w] = 0;
        for (std::uint32_t i = 0; i < count && i < 4096; ++i) {
            const std::uint64_t e = arr + 0xd8ull * i;
            if (q(e + 0xb8) == keys[w]) {
                g_watch[w] = q(q(q(e + 0xc8) + 0x58) + 0x38);
                break;
            }
        }
        char buf[96];
        std::snprintf(buf, sizeof(buf), "[rprobe] watch %s = %llx", kWatchNames[w],
                      static_cast<unsigned long long>(g_watch[w].load()));
        g_logger->info(buf);
    }
}

Hooked* findHooked(void* pass)
{
    const std::uint64_t vt = q(reinterpret_cast<std::uint64_t>(pass));
    for (auto& h : g_passes) {
        if (h.vtable == vt) {
            return &h;
        }
    }
    return nullptr;
}

// One line per pass during a capture: its resource handles resolved to D3D12 descs.
void capturePass(const Hooked& h, void* res)
{
    const std::uint64_t r = reinterpret_cast<std::uint64_t>(res);
    const std::uint64_t vec = q(r);
    const std::uint64_t handles = static_cast<std::int32_t>(d(vec + 8)) >= 0 ? q(vec + 0x10) : vec + 0x10;
    const std::uint64_t reg = q(r + 8);
    const std::uint32_t count = d(reg + 8);
    const std::uint64_t arr = q(reg + 0x10);
    char buf[256];
    std::snprintf(buf, sizeof(buf), "[rprobe] cap %d seq %d tid %lu %s:", g_captures, ++g_captureSeq,
                  GetCurrentThreadId(), h.name);
    std::string line = buf;
    for (int slot = 0; slot < 24; ++slot) {
        const std::uint64_t key = q(handles + 0x20ull * slot);
        const std::uint32_t key2 = d(handles + 0x20ull * slot + 8);
        if (!key) {
            continue;
        }
        for (std::uint32_t i = 0; i < count && i < 4096; ++i) {
            const std::uint64_t e = arr + 0xd8ull * i;
            if (q(e + 0xb8) == key && d(e + 0xc0) == key2) {
                const std::uint64_t d3d = q(q(q(e + 0xc8) + 0x58) + 0x38);
                const ResInfo ri = queryResource(d3d);
                std::snprintf(buf, sizeof(buf), " | s%d %llx @%llx %ux%u fmt %d fl %x", slot,
                              static_cast<unsigned long long>(key), static_cast<unsigned long long>(d3d),
                              static_cast<unsigned>(ri.desc.Width),
                              ri.desc.Height, static_cast<int>(ri.desc.Format), static_cast<unsigned>(ri.desc.Flags));
                line += buf;
                break;
            }
        }
    }
    g_logger->info(line);
}

void hookExecute(void* pass, void* ctx, void* res, void* spare)
{
    Hooked* h = findHooked(pass);
    if (!h) {
        return;   // only hooked vtables call us
    }
    if (!g_patchedVtable.load()) {
        const std::uint64_t cmdList = q(q(q(reinterpret_cast<std::uint64_t>(ctx) + 0x138) + 0x120) + 0x60);
        if (cmdList) {
            patchCommandList(cmdList);
        }
    }
    if (h->id == kHdrCompositeVtableId) {
        const int calls = ++g_calls;
        const bool insert = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
        const bool pressed = insert && !g_insertDown;
        g_insertDown = insert;
        if (g_dumps < kMaxDumps && (calls == 600 || pressed)) {
            ++g_dumps;
            dump(pass, ctx, res);
        }
        const int state = g_captureState.load();
        if (state == 2) {
            capturePass(*h, res);
            g_captureState = 0;
            g_logger->info("[rprobe] capture end (" + std::to_string(g_barrierCalls.load()) + " ResourceBarrier calls)");
        } else if (state == 1) {
            g_captureSeq = 0;
            g_heapLogs = 0;
            g_barrierCalls = 0;
            g_barrierLogs = 0;
            resolveWatch(res);
            g_captureState = 2;
            g_logger->info("[rprobe] capture start (passes between two HDRComposite calls)");
        }
        if (pressed && g_captures < kMaxCaptures && g_captureState.load() == 0) {
            ++g_captures;
            g_captureState = 1;
        }
    } else if (g_captureState.load() == 2) {
        capturePass(*h, res);
    }
    const char* outer = t_pass;
    t_pass = h->name;
    h->original(pass, ctx, res, spare);
    t_pass = outer;
}
}

bool RenderProbe::install(Logger& logger)
{
    g_logger = &logger;
    int hooked = 0;
    for (auto& h : g_passes) {
        try {
            REL::Relocation<std::uintptr_t> vtable{ REL::ID(h.id) };
            h.vtable = vtable.address();
            h.original = reinterpret_cast<Execute>(vtable.write_vfunc(kExecuteSlot, &hookExecute));
            ++hooked;
        } catch (const std::exception& e) {
            h.vtable = 0;
            logger.warn(std::string("[rprobe] ") + h.name + " not hooked: " + e.what());
        }
    }
    logger.info("[rprobe] " + std::to_string(hooked) +
                " render passes hooked (dump at call 600 and on Insert; Insert also captures one frame of passes).");
    return hooked > 0;
}
