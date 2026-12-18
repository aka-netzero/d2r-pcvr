// [render] split_record: see split_record.h.
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <functional>
#include <chrono>
#include <memory>
#include <deque>
#include <vector>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <reshade.hpp>
#include "MinHook.h"
#include "split_record.h"
#include "task_gpu.h"

namespace splitrec {
namespace {
using L = ID3D12GraphicsCommandList;
using reshade::api::command_list;

void (*g_log)(const char*) = nullptr;
void Say(const char* s) { if (g_log) g_log(s); }

std::atomic<bool> g_wanted{false};   // the ini's switch
std::atomic<bool> g_ready{false};    // hooks in, heaps and fence made
std::atomic<bool> g_failed{false};   // install refused: never again this session
std::atomic<int> g_pieces{4};
std::mutex g_cfgMx;
std::vector<std::string> g_tasks;

void* g_orig[80] = {};
ID3D12Device* g_dev = nullptr;

// --- descriptor copies (render targets, depth, UAV clears are read at call time) ---------------------------------------
struct Ring {
    ID3D12DescriptorHeap* heap = nullptr; UINT inc = 0, size = 0; std::atomic<uint32_t> at{0};
    bool Make(D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n) {
        D3D12_DESCRIPTOR_HEAP_DESC d{}; d.Type = t; d.NumDescriptors = n;
        if (FAILED(g_dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&heap)))) return false;
        inc = g_dev->GetDescriptorHandleIncrementSize(t); size = n; return true;
    }
    // n contiguous slots, the src range copied in; returns the first.
    D3D12_CPU_DESCRIPTOR_HANDLE Copy(D3D12_CPU_DESCRIPTOR_HANDLE src, UINT n, D3D12_DESCRIPTOR_HEAP_TYPE t) {
        uint32_t first = at.fetch_add(n) % size;
        if (first + n > size) first = 0;   // (wraps: a range never straddles the end)
        D3D12_CPU_DESCRIPTOR_HANDLE dst = heap->GetCPUDescriptorHandleForHeapStart(); dst.ptr += SIZE_T(first) * inc;
        g_dev->CopyDescriptorsSimple(n, dst, src, t);
        return dst;
    }
};
Ring g_rtv, g_dsv, g_uav;

// --- a kept list ------------------------------------------------------------------------------------------------------
// Bytes kept, grown by doubling and never cleared to zero; a Cap and its bytes are used again and again (a list
// of 3000 draws keeps a few MB: made fresh each time, that was copying while growing and freeing it after).
struct Bytes {
    uint8_t* p = nullptr; size_t n = 0, cap = 0;
    uint8_t* Add(size_t k) {
        if (n + k > cap) { size_t nc = std::max<size_t>({cap * 2, n + k, size_t(1) << 20}); p = static_cast<uint8_t*>(std::realloc(p, nc)); if (!p) std::abort(); cap = nc; }
        uint8_t* r = p + n; n += k; return r;
    }
    uint8_t* data() const { return p; }
    size_t size() const { return n; }
};
struct Cmd { uint16_t op; uint32_t at; };
struct Cap {
    L* list = nullptr;
    ID3D12PipelineState* initialPso = nullptr;
    Bytes buf;
    std::vector<Cmd> cmds;   // where each command starts, written as it is kept
    uint32_t actions = 0, commands = 0;
};
std::mutex g_capMx;
std::vector<Cap*> g_capPool;
Cap* NewCap() {
    { std::lock_guard lock(g_capMx); if (!g_capPool.empty()) { Cap* c = g_capPool.back(); g_capPool.pop_back(); return c; } }
    Cap* c = new Cap; c->cmds.reserve(16384); return c;
}
void FreeCap(Cap* c) {
    c->list = nullptr; c->initialPso = nullptr; c->buf.n = 0; c->cmds.clear(); c->actions = c->commands = 0;
    std::lock_guard lock(g_capMx);
    if (g_capPool.size() < 32) { g_capPool.push_back(c); return; }
    std::free(c->buf.p); delete c;
}
struct Hdr { uint16_t op; uint16_t pad; uint32_t size; };
// Which list each slot keeps is held apart from the Cap, so looking up never reads a Cap of another list (one
// that another thread may be freeing). A list is recorded, closed and reset on different threads by the game,
// one at a time, so a Cap is only ever touched by whichever thread holds its list right now: no per-thread
// cache (a thread's cached Cap can be freed by the thread that closes the list, and then match it again).
constexpr int Slots = 16;   // lists kept at once (each extra one goes the old way)
std::atomic<Cap*> g_slots[Slots];
std::atomic<L*> g_slotList[Slots];
std::atomic<int> g_nCap{0};

template <class T> T* Put(Cap* c, uint16_t op, size_t extra = 0) {
    const size_t at = c->buf.size(), sz = (sizeof(Hdr) + sizeof(T) + extra + 7) & ~size_t(7);
    uint8_t* b = c->buf.Add(sz);
    Hdr* h = reinterpret_cast<Hdr*>(b); h->op = op; h->pad = 0; h->size = uint32_t(sz);
    c->cmds.push_back({op, uint32_t(at)});
    ++c->commands;
    return new (b + sizeof(Hdr)) T{};
}
Cap* Find(L* s) {
    if (!g_nCap.load(std::memory_order_acquire)) return nullptr;
    for (int i = 0; i < Slots; ++i)
        if (g_slotList[i].load(std::memory_order_acquire) == s) return g_slots[i].load(std::memory_order_acquire);
    return nullptr;
}
bool Slot(Cap* c) {
    for (int i = 0; i < Slots; ++i) {
        Cap* e = nullptr;
        if (g_slots[i].compare_exchange_strong(e, c)) { g_slotList[i].store(c->list, std::memory_order_release); g_nCap.fetch_add(1); return true; }
    }
    return false;
}
void Unslot(Cap* c) {
    for (int i = 0; i < Slots; ++i)
        if (g_slots[i].load(std::memory_order_acquire) == c) {
            g_slotList[i].store(nullptr, std::memory_order_release);   // the list first: no lookup finds a slot on its way out
            g_slots[i].store(nullptr, std::memory_order_release);
            g_nCap.fetch_sub(1);
            return;
        }
}

// --- stats ------------------------------------------------------------------------------------------------------------
std::atomic<uint32_t> s_kept{0}, s_split{0}, s_whole{0}, s_flushed{0}, s_pieces{0}, s_noPool{0};
std::atomic<uint64_t> s_actions{0}, s_finishUs{0};
std::atomic<uint32_t> s_flushOp[80];
std::atomic<ULONGLONG> s_reportAt{0};

// --- the calls, as kept ------------------------------------------------------------------------------------------------
#define T(i) reinterpret_cast<decltype(&O##i)>(g_orig[i])
enum Op : uint16_t {
    DrawI = 12, DrawIdx = 13, Disp = 14, CopyBuf = 15, CopyTex = 16, CopyRes = 17, Resolve = 19, Topo = 20, Vp = 21, Sc = 22,
    Blend = 23, Stencil = 24, Pso = 25, Barrier = 26, Heaps = 28, CRS = 29, GRS = 30, CTable = 31, GTable = 32, CConst1 = 33,
    GConst1 = 34, CConsts = 35, GConsts = 36, CCbv = 37, GCbv = 38, CSrv = 39, GSrv = 40, CUav = 41, GUav = 42, IB = 43, VB = 44,
    RT = 46, ClrDS = 47, ClrRT = 48, ClrUU = 49, ClrUF = 50, Discard = 51, EndQ = 53, ResolveQ = 54, ExecInd = 59, DBounds = 62,
    SRate = 77, SRImage = 78,
};
struct PDraw { UINT a, b, c, d; };
struct PDrawIdx { UINT a, b, c; INT d; UINT e; };
struct PDisp { UINT x, y, z; };
struct PCopyBuf { ID3D12Resource* dst; UINT64 dOff; ID3D12Resource* src; UINT64 sOff; UINT64 n; };
struct PCopyTex { D3D12_TEXTURE_COPY_LOCATION dst; UINT x, y, z; D3D12_TEXTURE_COPY_LOCATION src; bool hasBox; D3D12_BOX box; };
struct PCopyRes { ID3D12Resource* dst; ID3D12Resource* src; };
struct PResolve { ID3D12Resource* dst; UINT dSub; ID3D12Resource* src; UINT sSub; DXGI_FORMAT fmt; };
struct PU { UINT v; };
struct PVp { UINT n; D3D12_VIEWPORT v[16]; };
struct PSc { UINT n; D3D12_RECT r[16]; };
struct PBlend { bool has; FLOAT f[4]; };
struct PPtr { void* p; };
struct PBarrier { UINT n; };   // + n barriers
struct PHeaps { UINT n; ID3D12DescriptorHeap* h[2]; };
struct PTable { UINT i; D3D12_GPU_DESCRIPTOR_HANDLE h; };
struct PConst1 { UINT i, v, off; };
struct PConsts { UINT i, n, off; };   // + n dwords
struct PVa { UINT i; D3D12_GPU_VIRTUAL_ADDRESS va; };
struct PIB { bool has; D3D12_INDEX_BUFFER_VIEW v; };
struct PVB { UINT start, n; bool has; D3D12_VERTEX_BUFFER_VIEW v[32]; };
struct PRT { UINT n; BOOL single; D3D12_CPU_DESCRIPTOR_HANDLE rt[8]; bool hasDs; D3D12_CPU_DESCRIPTOR_HANDLE ds; };
struct PClrDS { D3D12_CPU_DESCRIPTOR_HANDLE h; D3D12_CLEAR_FLAGS f; FLOAT d; UINT8 s; UINT n; D3D12_RECT r[16]; };
struct PClrRT { D3D12_CPU_DESCRIPTOR_HANDLE h; FLOAT c[4]; UINT n; D3D12_RECT r[16]; };
struct PClrU { D3D12_GPU_DESCRIPTOR_HANDLE g; D3D12_CPU_DESCRIPTOR_HANDLE c; ID3D12Resource* res; UINT v[4]; UINT n; D3D12_RECT r[16]; };
struct PDiscard { ID3D12Resource* res; bool has; UINT first, num, nr; D3D12_RECT r[16]; };
struct PQ { ID3D12QueryHeap* h; D3D12_QUERY_TYPE t; UINT i; };
struct PResolveQ { ID3D12QueryHeap* h; D3D12_QUERY_TYPE t; UINT start, n; ID3D12Resource* dst; UINT64 off; };
struct PExec { ID3D12CommandSignature* sig; UINT max; ID3D12Resource* args; UINT64 aOff; ID3D12Resource* count; UINT64 cOff; };
struct PDB { FLOAT a, b; };
struct PSR { D3D12_SHADING_RATE r; bool has; D3D12_SHADING_RATE_COMBINER c[2]; };

// The original functions' types (O<index>), for T(i).
// (types only: never defined)
HRESULT STDMETHODCALLTYPE O10(L*, ID3D12CommandAllocator*, ID3D12PipelineState*);
void STDMETHODCALLTYPE O12(L*, UINT, UINT, UINT, UINT);
void STDMETHODCALLTYPE O13(L*, UINT, UINT, UINT, INT, UINT);
void STDMETHODCALLTYPE O14(L*, UINT, UINT, UINT);
void STDMETHODCALLTYPE O15(L*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
void STDMETHODCALLTYPE O16(L*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
void STDMETHODCALLTYPE O17(L*, ID3D12Resource*, ID3D12Resource*);
void STDMETHODCALLTYPE O19(L*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
void STDMETHODCALLTYPE O20(L*, D3D12_PRIMITIVE_TOPOLOGY);
void STDMETHODCALLTYPE O21(L*, UINT, const D3D12_VIEWPORT*);
void STDMETHODCALLTYPE O22(L*, UINT, const D3D12_RECT*);
void STDMETHODCALLTYPE O23(L*, const FLOAT*);
void STDMETHODCALLTYPE O24(L*, UINT);
void STDMETHODCALLTYPE O25(L*, ID3D12PipelineState*);
void STDMETHODCALLTYPE O26(L*, UINT, const D3D12_RESOURCE_BARRIER*);
void STDMETHODCALLTYPE O28(L*, UINT, ID3D12DescriptorHeap* const*);
void STDMETHODCALLTYPE O29(L*, ID3D12RootSignature*);
void STDMETHODCALLTYPE O31(L*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
void STDMETHODCALLTYPE O33(L*, UINT, UINT, UINT);
void STDMETHODCALLTYPE O35(L*, UINT, UINT, const void*, UINT);
void STDMETHODCALLTYPE O37(L*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
void STDMETHODCALLTYPE O43(L*, const D3D12_INDEX_BUFFER_VIEW*);
void STDMETHODCALLTYPE O44(L*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
void STDMETHODCALLTYPE O46(L*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
void STDMETHODCALLTYPE O47(L*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
void STDMETHODCALLTYPE O48(L*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
void STDMETHODCALLTYPE O49(L*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const UINT*, UINT, const D3D12_RECT*);
void STDMETHODCALLTYPE O50(L*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const FLOAT*, UINT, const D3D12_RECT*);
void STDMETHODCALLTYPE O51(L*, ID3D12Resource*, const D3D12_DISCARD_REGION*);
void STDMETHODCALLTYPE O53(L*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT);
void STDMETHODCALLTYPE O54(L*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource*, UINT64);
void STDMETHODCALLTYPE O59(L*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
void STDMETHODCALLTYPE O62(L*, FLOAT, FLOAT);
void STDMETHODCALLTYPE O77(L*, D3D12_SHADING_RATE, const D3D12_SHADING_RATE_COMBINER*);
void STDMETHODCALLTYPE O78(L*, ID3D12Resource*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(L*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(L*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using MarkerFn = void(STDMETHODCALLTYPE*)(L*, UINT, const void*, UINT);
using EndEventFn = void(STDMETHODCALLTYPE*)(L*);

// One kept call sent to the driver (the original function, past our hooks).
void PlayOne(L* l, uint16_t op, const uint8_t* p) {
    switch (op) {
    case DrawI: { auto& a = *reinterpret_cast<const PDraw*>(p); T(12)(l, a.a, a.b, a.c, a.d); break; }
    case DrawIdx: { auto& a = *reinterpret_cast<const PDrawIdx*>(p); T(13)(l, a.a, a.b, a.c, a.d, a.e); break; }
    case Disp: { auto& a = *reinterpret_cast<const PDisp*>(p); T(14)(l, a.x, a.y, a.z); break; }
    case CopyBuf: { auto& a = *reinterpret_cast<const PCopyBuf*>(p); T(15)(l, a.dst, a.dOff, a.src, a.sOff, a.n); break; }
    case CopyTex: { auto& a = *reinterpret_cast<const PCopyTex*>(p); T(16)(l, &a.dst, a.x, a.y, a.z, &a.src, a.hasBox ? &a.box : nullptr); break; }
    case CopyRes: { auto& a = *reinterpret_cast<const PCopyRes*>(p); T(17)(l, a.dst, a.src); break; }
    case Resolve: { auto& a = *reinterpret_cast<const PResolve*>(p); T(19)(l, a.dst, a.dSub, a.src, a.sSub, a.fmt); break; }
    case Topo: T(20)(l, D3D12_PRIMITIVE_TOPOLOGY(reinterpret_cast<const PU*>(p)->v)); break;
    case Vp: { auto& a = *reinterpret_cast<const PVp*>(p); T(21)(l, a.n, a.v); break; }
    case Sc: { auto& a = *reinterpret_cast<const PSc*>(p); T(22)(l, a.n, a.r); break; }
    case Blend: { auto& a = *reinterpret_cast<const PBlend*>(p); T(23)(l, a.has ? a.f : nullptr); break; }
    case Stencil: T(24)(l, reinterpret_cast<const PU*>(p)->v); break;
    case Pso: T(25)(l, static_cast<ID3D12PipelineState*>(reinterpret_cast<const PPtr*>(p)->p)); break;
    case Barrier: { auto& a = *reinterpret_cast<const PBarrier*>(p); T(26)(l, a.n, reinterpret_cast<const D3D12_RESOURCE_BARRIER*>(p + sizeof(PBarrier))); break; }
    case Heaps: { auto& a = *reinterpret_cast<const PHeaps*>(p); T(28)(l, a.n, a.h); break; }
    case CRS: case GRS: reinterpret_cast<decltype(&O29)>(g_orig[op])(l, static_cast<ID3D12RootSignature*>(reinterpret_cast<const PPtr*>(p)->p)); break;
    case CTable: case GTable: { auto& a = *reinterpret_cast<const PTable*>(p); reinterpret_cast<decltype(&O31)>(g_orig[op])(l, a.i, a.h); break; }
    case CConst1: case GConst1: { auto& a = *reinterpret_cast<const PConst1*>(p); reinterpret_cast<decltype(&O33)>(g_orig[op])(l, a.i, a.v, a.off); break; }
    case CConsts: case GConsts: { auto& a = *reinterpret_cast<const PConsts*>(p); reinterpret_cast<decltype(&O35)>(g_orig[op])(l, a.i, a.n, p + sizeof(PConsts), a.off); break; }
    case CCbv: case GCbv: case CSrv: case GSrv: case CUav: case GUav: { auto& a = *reinterpret_cast<const PVa*>(p); reinterpret_cast<decltype(&O37)>(g_orig[op])(l, a.i, a.va); break; }
    case IB: { auto& a = *reinterpret_cast<const PIB*>(p); T(43)(l, a.has ? &a.v : nullptr); break; }
    case VB: { auto& a = *reinterpret_cast<const PVB*>(p); T(44)(l, a.start, a.n, a.has ? a.v : nullptr); break; }
    case RT: { auto& a = *reinterpret_cast<const PRT*>(p); T(46)(l, a.n, a.n ? a.rt : nullptr, a.single, a.hasDs ? &a.ds : nullptr); break; }
    case ClrDS: { auto& a = *reinterpret_cast<const PClrDS*>(p); T(47)(l, a.h, a.f, a.d, a.s, a.n, a.n ? a.r : nullptr); break; }
    case ClrRT: { auto& a = *reinterpret_cast<const PClrRT*>(p); T(48)(l, a.h, a.c, a.n, a.n ? a.r : nullptr); break; }
    case ClrUU: { auto& a = *reinterpret_cast<const PClrU*>(p); T(49)(l, a.g, a.c, a.res, a.v, a.n, a.n ? a.r : nullptr); break; }
    case ClrUF: { auto& a = *reinterpret_cast<const PClrU*>(p); T(50)(l, a.g, a.c, a.res, reinterpret_cast<const FLOAT*>(a.v), a.n, a.n ? a.r : nullptr); break; }
    case Discard: { auto& a = *reinterpret_cast<const PDiscard*>(p);
        D3D12_DISCARD_REGION r{a.nr, a.nr ? a.r : nullptr, a.first, a.num}; T(51)(l, a.res, a.has ? &r : nullptr); break; }
    case EndQ: { auto& a = *reinterpret_cast<const PQ*>(p); T(53)(l, a.h, a.t, a.i); break; }
    case ResolveQ: { auto& a = *reinterpret_cast<const PResolveQ*>(p); T(54)(l, a.h, a.t, a.start, a.n, a.dst, a.off); break; }
    case ExecInd: { auto& a = *reinterpret_cast<const PExec*>(p); T(59)(l, a.sig, a.max, a.args, a.aOff, a.count, a.cOff); break; }
    case DBounds: { auto& a = *reinterpret_cast<const PDB*>(p); T(62)(l, a.a, a.b); break; }
    case SRate: { auto& a = *reinterpret_cast<const PSR*>(p); T(77)(l, a.r, a.has ? a.c : nullptr); break; }
    case SRImage: T(78)(l, static_cast<ID3D12Resource*>(reinterpret_cast<const PPtr*>(p)->p)); break;
    default: break;
    }
}
bool IsAction(uint16_t op) {
    switch (op) {
    case DrawI: case DrawIdx: case Disp: case ExecInd: case CopyBuf: case CopyTex: case CopyRes: case Resolve: case ClrDS: case ClrRT:
    case ClrUU: case ClrUF: return true;
    default: return false;
    }
}

// --- the state a piece starts with --------------------------------------------------------------------------------------
struct Root { uint8_t kind = 0; uint64_t v = 0; uint64_t mask = 0; uint32_t c[64]; };   // kind: 1 table, 2 cbv, 3 srv, 4 uav, 5 constants
struct State {
    UINT nHeaps = 0; ID3D12DescriptorHeap* heaps[2]{};
    ID3D12RootSignature* rs[2]{};   // compute, graphics
    Root root[2][64];
    ID3D12PipelineState* pso = nullptr;
    bool hasTopo = false; UINT topo = 0;
    uint32_t vbMask = 0; D3D12_VERTEX_BUFFER_VIEW vb[32]{};
    bool hasIb = false, ibSet = false; D3D12_INDEX_BUFFER_VIEW ib{};
    bool hasRt = false; PRT rt{};
    PVp vp{}; PSc sc{};
    bool hasBlend = false; PBlend blend{};
    bool hasStencil = false; UINT stencil = 0;
    bool hasDb = false; PDB db{};
    bool hasSr = false; PSR sr{};
    bool hasSri = false; ID3D12Resource* sri = nullptr;
};
void Apply(State& s, uint16_t op, const uint8_t* p) {
    switch (op) {
    case Topo: s.hasTopo = true; s.topo = reinterpret_cast<const PU*>(p)->v; break;
    case Vp: s.vp = *reinterpret_cast<const PVp*>(p); break;
    case Sc: s.sc = *reinterpret_cast<const PSc*>(p); break;
    case Blend: s.hasBlend = true; s.blend = *reinterpret_cast<const PBlend*>(p); break;
    case Stencil: s.hasStencil = true; s.stencil = reinterpret_cast<const PU*>(p)->v; break;
    case Pso: s.pso = static_cast<ID3D12PipelineState*>(reinterpret_cast<const PPtr*>(p)->p); break;
    case Heaps: { auto& a = *reinterpret_cast<const PHeaps*>(p); s.nHeaps = a.n; s.heaps[0] = a.h[0]; s.heaps[1] = a.h[1]; break; }
    case CRS: case GRS: {
        auto* rs = static_cast<ID3D12RootSignature*>(reinterpret_cast<const PPtr*>(p)->p); const int k = op == GRS;
        if (rs != s.rs[k]) for (auto& r : s.root[k]) { r.kind = 0; r.mask = 0; }   // a new root signature: no arguments yet
        s.rs[k] = rs; break; }
    case CTable: case GTable: { auto& a = *reinterpret_cast<const PTable*>(p); if (a.i < 64) { auto& r = s.root[op == GTable][a.i]; r.kind = 1; r.v = a.h.ptr; } break; }
    case CConst1: case GConst1: { auto& a = *reinterpret_cast<const PConst1*>(p);
        if (a.i < 64 && a.off < 64) { auto& r = s.root[op == GConst1][a.i]; if (r.kind != 5) r.mask = 0; r.kind = 5; r.c[a.off] = a.v; r.mask |= 1ull << a.off; } break; }
    case CConsts: case GConsts: { auto& a = *reinterpret_cast<const PConsts*>(p);
        if (a.i < 64) { auto& r = s.root[op == GConsts][a.i]; if (r.kind != 5) r.mask = 0; r.kind = 5;
            const uint32_t* d = reinterpret_cast<const uint32_t*>(p + sizeof(PConsts));
            for (UINT k = 0; k < a.n && a.off + k < 64; ++k) { r.c[a.off + k] = d[k]; r.mask |= 1ull << (a.off + k); } } break; }
    case CCbv: case GCbv: case CSrv: case GSrv: case CUav: case GUav: { auto& a = *reinterpret_cast<const PVa*>(p);
        if (a.i < 64) { auto& r = s.root[op % 2 == 0][a.i]; r.kind = uint8_t(op <= GCbv ? 2 : op <= GSrv ? 3 : 4); r.v = a.va; } break; }
    case IB: { auto& a = *reinterpret_cast<const PIB*>(p); s.ibSet = true; s.hasIb = a.has; s.ib = a.v; break; }
    case VB: { auto& a = *reinterpret_cast<const PVB*>(p);
        for (UINT k = 0; k < a.n && a.start + k < 32; ++k) { const UINT slot = a.start + k;
            if (a.has) { s.vb[slot] = a.v[k]; s.vbMask |= 1u << slot; } else { s.vb[slot] = {}; s.vbMask |= 1u << slot; } } break; }
    case RT: s.hasRt = true; s.rt = *reinterpret_cast<const PRT*>(p); break;
    case DBounds: s.hasDb = true; s.db = *reinterpret_cast<const PDB*>(p); break;
    case SRate: s.hasSr = true; s.sr = *reinterpret_cast<const PSR*>(p); break;
    case SRImage: s.hasSri = true; s.sri = static_cast<ID3D12Resource*>(reinterpret_cast<const PPtr*>(p)->p); break;
    default: break;
    }
}
// A fresh list of ours brought to the state s.
void Prologue(L* l, const State& s) {
    if (s.nHeaps) T(28)(l, s.nHeaps, s.heaps);
    for (int k = 0; k < 2; ++k) {
        if (!s.rs[k]) continue;
        reinterpret_cast<decltype(&O29)>(g_orig[k ? GRS : CRS])(l, s.rs[k]);
        for (UINT i = 0; i < 64; ++i) {
            const Root& r = s.root[k][i];
            switch (r.kind) {
            case 1: reinterpret_cast<decltype(&O31)>(g_orig[k ? GTable : CTable])(l, i, D3D12_GPU_DESCRIPTOR_HANDLE{r.v}); break;
            case 2: reinterpret_cast<decltype(&O37)>(g_orig[k ? GCbv : CCbv])(l, i, r.v); break;
            case 3: reinterpret_cast<decltype(&O37)>(g_orig[k ? GSrv : CSrv])(l, i, r.v); break;
            case 4: reinterpret_cast<decltype(&O37)>(g_orig[k ? GUav : CUav])(l, i, r.v); break;
            case 5: for (UINT d = 0; d < 64; ++d) if (r.mask >> d & 1) reinterpret_cast<decltype(&O33)>(g_orig[k ? GConst1 : CConst1])(l, i, r.c[d], d); break;
            default: break;
            }
        }
    }
    if (s.pso) T(25)(l, s.pso);
    if (s.hasTopo) T(20)(l, D3D12_PRIMITIVE_TOPOLOGY(s.topo));
    for (UINT k = 0; k < 32; ++k) if (s.vbMask >> k & 1) T(44)(l, k, 1, &s.vb[k]);
    if (s.ibSet) T(43)(l, s.hasIb ? &s.ib : nullptr);
    if (s.hasRt) T(46)(l, s.rt.n, s.rt.n ? s.rt.rt : nullptr, s.rt.single, s.rt.hasDs ? &s.rt.ds : nullptr);
    if (s.vp.n) T(21)(l, s.vp.n, s.vp.v);
    if (s.sc.n) T(22)(l, s.sc.n, s.sc.r);
    if (s.hasBlend) T(23)(l, s.blend.has ? s.blend.f : nullptr);
    if (s.hasStencil) T(24)(l, s.stencil);
    if (s.hasDb) T(62)(l, s.db.a, s.db.b);
    if (s.hasSr) T(77)(l, s.sr.r, s.sr.has ? s.sr.c : nullptr);
    if (s.hasSri) T(78)(l, s.sri);
}

// --- our lists ----------------------------------------------------------------------------------------------------------
struct Extra { ID3D12CommandAllocator* a = nullptr; L* l = nullptr; uint64_t fence = 0; bool busy = false; };
std::mutex g_poolMx;
std::vector<Extra*> g_pool;
std::unordered_map<void*, std::vector<Extra*>> g_attached;   // a game list -> ours, run after it
std::atomic<int> g_nAttached{0};
ID3D12Fence* g_fence = nullptr;
std::atomic<uint64_t> g_fenceNext{0};

Extra* Acquire() {
    std::lock_guard lock(g_poolMx);
    const uint64_t done = g_fence->GetCompletedValue();
    Extra* e = nullptr;
    for (Extra* x : g_pool) if (!x->busy && x->fence <= done) { e = x; break; }
    if (!e) {
        if (g_pool.size() >= 96) return nullptr;
        e = new Extra;
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&e->a))) ||
            FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->a, nullptr, IID_PPV_ARGS(&e->l)))) { delete e; return nullptr; }
        reinterpret_cast<CloseFn>(g_orig[9])(e->l);   // made open: closed, so every use starts with a reset
        g_pool.push_back(e);
    }
    e->busy = true;
    e->a->Reset();
    reinterpret_cast<ResetFn>(g_orig[10])(e->l, e->a, nullptr);
    return e;
}
void Detach(void* game) {
    if (!g_nAttached.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_poolMx);
    auto it = g_attached.find(game);
    if (it == g_attached.end()) return;
    for (Extra* e : it->second) e->busy = false;   // free once its fence is done (never sent: at once)
    g_attached.erase(it); g_nAttached.fetch_sub(1);
}

// --- workers ------------------------------------------------------------------------------------------------------------
std::mutex g_jobMx; std::condition_variable g_jobCv; std::deque<std::function<void()>> g_jobs;
std::vector<std::thread*> g_workers;
void Worker() {
    for (;;) {
        std::function<void()> job;
        { std::unique_lock lock(g_jobMx); g_jobCv.wait(lock, [] { return !g_jobs.empty(); }); job = std::move(g_jobs.front()); g_jobs.pop_front(); }
        job();
    }
}

// --- sending a kept list ----------------------------------------------------------------------------------------------
void PlayRange(L* l, const Cap* c, const std::vector<Cmd>& cmds, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i) PlayOne(l, cmds[i].op, c->buf.data() + cmds[i].at + sizeof(Hdr));
}
// Everything kept so far into the game's list, in order; the list goes on the old way.
void Flush(Cap* c, int why) {
    Unslot(c);
    const auto& cmds = c->cmds;
    PlayRange(c->list, c, cmds, 0, cmds.size());
    s_flushed.fetch_add(1, std::memory_order_relaxed);
    if (why >= 0 && why < 80) s_flushOp[why].fetch_add(1, std::memory_order_relaxed);
    FreeCap(c);
}
void Report() {
    const ULONGLONG now = GetTickCount64(), at = s_reportAt.load();
    if (now < at) return;
    ULONGLONG want = at; if (!s_reportAt.compare_exchange_strong(want, now + 10000)) return;
    if (!at) return;
    const uint32_t kept = s_kept.exchange(0), split = s_split.exchange(0), whole = s_whole.exchange(0), flushed = s_flushed.exchange(0),
                   pieces = s_pieces.exchange(0), noPool = s_noPool.exchange(0);
    const uint64_t actions = s_actions.exchange(0), us = s_finishUs.exchange(0);
    std::string why;
    for (int i = 0; i < 80; ++i) if (const uint32_t n = s_flushOp[i].exchange(0)) { char b[32]; std::snprintf(b, sizeof b, " op%d x%u", i, n); why += b; }
    char line[400];
    std::snprintf(line, sizeof line, "Frame split record: ten seconds: %u lists kept, %u cut into %.1f pieces (%.0f draws each list), %u sent whole (short), "
                  "%u went the old way part-way%s%s, %u without a list of ours; closing a kept list %.3f ms",
                  kept, split, split ? double(pieces) / split : 0.0, kept ? double(actions) / kept : 0.0, whole, flushed,
                  why.empty() ? "" : " -", why.c_str(), noPool, kept ? us / 1000.0 / kept : 0.0);
    Say(line);
}
HRESULT Finish(Cap* c) {
    Unslot(c);
    const auto t0 = std::chrono::steady_clock::now();
    const auto& cmds = c->cmds;
    const int want = std::clamp(g_pieces.load(), 2, 8);
    int pieces = c->actions >= uint32_t(want) * 24 ? want : 1;
    std::vector<Extra*> extras;
    for (int k = 1; k < pieces; ++k) { Extra* e = Acquire(); if (!e) { s_noPool.fetch_add(1); break; } extras.push_back(e); }
    if (int(extras.size()) + 1 < pieces) {   // short of lists: all of it the old way
        std::lock_guard lock(g_poolMx); for (Extra* e : extras) { reinterpret_cast<CloseFn>(g_orig[9])(e->l); e->busy = false; }
        extras.clear(); pieces = 1;
    }
    s_kept.fetch_add(1, std::memory_order_relaxed); s_actions.fetch_add(c->actions, std::memory_order_relaxed);
    if (pieces == 1) {
        PlayRange(c->list, c, cmds, 0, cmds.size());
        s_whole.fetch_add(1, std::memory_order_relaxed);
    } else {
        // Cut at draws: piece k starts at the action that brings the count past k/pieces of all, with the state
        // the commands before it set.
        std::vector<size_t> cut{0};
        std::vector<State>* states = new std::vector<State>(pieces);
        State s; s.pso = c->initialPso;
        uint32_t seen = 0; int next = 1;
        for (size_t i = 0; i < cmds.size(); ++i) {
            if (IsAction(cmds[i].op)) {
                if (next < pieces && seen >= uint64_t(c->actions) * next / pieces) { cut.push_back(i); (*states)[next] = s; ++next; }
                ++seen;
            }
            Apply(s, cmds[i].op, c->buf.data() + cmds[i].at + sizeof(Hdr));
        }
        while (int(cut.size()) < pieces) { cut.push_back(cmds.size()); (*states)[cut.size() - 1] = s; }
        cut.push_back(cmds.size());
        // (Shared, so a worker that finishes last never touches what the closing thread has already let go.)
        struct Done { std::mutex m; std::condition_variable cv; int left = 0; };
        auto done = std::make_shared<Done>(); done->left = pieces - 1;
        for (int k = 1; k < pieces; ++k) {
            L* l = extras[k - 1]->l; const size_t from = cut[k], to = cut[k + 1]; const State* st = &(*states)[k];
            const std::vector<Cmd>* pc = &cmds;
            std::function<void()> job = [l, from, to, st, c, pc, done] {
                Prologue(l, *st);
                PlayRange(l, c, *pc, from, to);
                reinterpret_cast<CloseFn>(g_orig[9])(l);
                std::lock_guard lock(done->m);
                if (--done->left == 0) done->cv.notify_all();
            };
            { std::lock_guard lock(g_jobMx); g_jobs.push_back(std::move(job)); }
            g_jobCv.notify_one();
        }
        PlayRange(c->list, c, cmds, 0, cut[1]);   // the first piece into the game's own list, meanwhile
        { std::unique_lock lock(done->m); done->cv.wait(lock, [&] { return done->left == 0; }); }
        delete states;
        {
            std::lock_guard lock(g_poolMx);
            auto& v = g_attached[c->list];
            if (v.empty()) g_nAttached.fetch_add(1);
            for (Extra* e : extras) v.push_back(e);
        }
        s_split.fetch_add(1, std::memory_order_relaxed); s_pieces.fetch_add(uint32_t(pieces), std::memory_order_relaxed);
    }
    L* game = c->list;
    FreeCap(c);
    s_finishUs.fetch_add(uint64_t(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    Report();
    return reinterpret_cast<CloseFn>(g_orig[9])(game);
}

// --- the hooks --------------------------------------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE HClose(L* s) { if (Cap* c = Find(s)) return Finish(c); return reinterpret_cast<CloseFn>(g_orig[9])(s); }
thread_local bool t_forceKeep = false;   // tests: every list this thread resets is kept
bool TaskWanted() {
    if (t_forceKeep) return true;
    const char* name = taskgpu::CurrentTaskName();
    if (!name || !*name) return false;
    std::lock_guard lock(g_cfgMx);
    for (const auto& t : g_tasks) if (t == name) return true;
    return false;
}
HRESULT STDMETHODCALLTYPE HReset(L* s, ID3D12CommandAllocator* a, ID3D12PipelineState* pso) {
    if (Cap* c = Find(s)) { Unslot(c); FreeCap(c); }   // reset while kept (never closed): what was kept is dropped, as Reset drops it
    Detach(s);
    const HRESULT hr = reinterpret_cast<ResetFn>(g_orig[10])(s, a, pso);
    if (SUCCEEDED(hr) && g_ready.load(std::memory_order_relaxed) && g_wanted.load(std::memory_order_relaxed) && s->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT && TaskWanted()) {
        Cap* c = NewCap(); c->list = s; c->initialPso = pso;
        if (!Slot(c)) FreeCap(c);
    }
    return hr;
}
#define KEEP(i, P, extra) if (Cap* c = Find(s)) { P* p = Put<P>(c, i, extra);
#define DONE(i, act, ...) if (act) ++c->actions; (void)p; return; } reinterpret_cast<decltype(&O##i)>(g_orig[i])(s, __VA_ARGS__);
void STDMETHODCALLTYPE H12(L* s, UINT a, UINT b, UINT c_, UINT d) { KEEP(12, PDraw, 0) *p = {a, b, c_, d}; DONE(12, true, a, b, c_, d) }
void STDMETHODCALLTYPE H13(L* s, UINT a, UINT b, UINT c_, INT d, UINT e) { KEEP(13, PDrawIdx, 0) *p = {a, b, c_, d, e}; DONE(13, true, a, b, c_, d, e) }
void STDMETHODCALLTYPE H14(L* s, UINT x, UINT y, UINT z) { KEEP(14, PDisp, 0) *p = {x, y, z}; DONE(14, true, x, y, z) }
void STDMETHODCALLTYPE H15(L* s, ID3D12Resource* d, UINT64 dO, ID3D12Resource* r, UINT64 sO, UINT64 n) { KEEP(15, PCopyBuf, 0) *p = {d, dO, r, sO, n}; DONE(15, true, d, dO, r, sO, n) }
void STDMETHODCALLTYPE H16(L* s, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* r, const D3D12_BOX* b) {
    KEEP(16, PCopyTex, 0) p->dst = *d; p->x = x; p->y = y; p->z = z; p->src = *r; p->hasBox = b != nullptr; if (b) p->box = *b; DONE(16, true, d, x, y, z, r, b) }
void STDMETHODCALLTYPE H17(L* s, ID3D12Resource* d, ID3D12Resource* r) { KEEP(17, PCopyRes, 0) *p = {d, r}; DONE(17, true, d, r) }
void STDMETHODCALLTYPE H19(L* s, ID3D12Resource* d, UINT dS, ID3D12Resource* r, UINT sS, DXGI_FORMAT f) { KEEP(19, PResolve, 0) *p = {d, dS, r, sS, f}; DONE(19, true, d, dS, r, sS, f) }
void STDMETHODCALLTYPE H20(L* s, D3D12_PRIMITIVE_TOPOLOGY t) { KEEP(20, PU, 0) p->v = UINT(t); DONE(20, false, t) }
void STDMETHODCALLTYPE H21(L* s, UINT n, const D3D12_VIEWPORT* v) {
    if (n > 16) { if (Cap* c = Find(s)) Flush(c, 21); return T(21)(s, n, v); }
    KEEP(21, PVp, 0) p->n = n; for (UINT k = 0; k < n; ++k) p->v[k] = v[k]; DONE(21, false, n, v) }
void STDMETHODCALLTYPE H22(L* s, UINT n, const D3D12_RECT* r) {
    if (n > 16) { if (Cap* c = Find(s)) Flush(c, 22); return T(22)(s, n, r); }
    KEEP(22, PSc, 0) p->n = n; for (UINT k = 0; k < n; ++k) p->r[k] = r[k]; DONE(22, false, n, r) }
void STDMETHODCALLTYPE H23(L* s, const FLOAT* f) { KEEP(23, PBlend, 0) p->has = f != nullptr; if (f) std::memcpy(p->f, f, sizeof p->f); DONE(23, false, f) }
void STDMETHODCALLTYPE H24(L* s, UINT v) { KEEP(24, PU, 0) p->v = v; DONE(24, false, v) }
void STDMETHODCALLTYPE H25(L* s, ID3D12PipelineState* v) { KEEP(25, PPtr, 0) p->p = v; DONE(25, false, v) }
void STDMETHODCALLTYPE H26(L* s, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    bool split = false; for (UINT k = 0; k < n; ++k) if (b[k].Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) split = true;
    if (split) { if (Cap* c = Find(s)) Flush(c, 26); return T(26)(s, n, b); }
    KEEP(26, PBarrier, sizeof(D3D12_RESOURCE_BARRIER) * n) p->n = n; std::memcpy(reinterpret_cast<uint8_t*>(p) + sizeof(PBarrier), b, sizeof(D3D12_RESOURCE_BARRIER) * n); DONE(26, false, n, b) }
void STDMETHODCALLTYPE H28(L* s, UINT n, ID3D12DescriptorHeap* const* h) {
    if (n > 2) { if (Cap* c = Find(s)) Flush(c, 28); return T(28)(s, n, h); }
    KEEP(28, PHeaps, 0) p->n = n; for (UINT k = 0; k < n; ++k) p->h[k] = h[k]; DONE(28, false, n, h) }
#define ROOTSIG(i) void STDMETHODCALLTYPE H##i(L* s, ID3D12RootSignature* r) { if (Cap* c = Find(s)) { Put<PPtr>(c, i)->p = r; return; } reinterpret_cast<decltype(&O29)>(g_orig[i])(s, r); }
ROOTSIG(29) ROOTSIG(30)
#define TABLE(i) void STDMETHODCALLTYPE H##i(L* s, UINT x, D3D12_GPU_DESCRIPTOR_HANDLE h) { if (Cap* c = Find(s)) { *Put<PTable>(c, i) = {x, h}; return; } reinterpret_cast<decltype(&O31)>(g_orig[i])(s, x, h); }
TABLE(31) TABLE(32)
#define CONST1(i) void STDMETHODCALLTYPE H##i(L* s, UINT x, UINT v, UINT o) { if (Cap* c = Find(s)) { *Put<PConst1>(c, i) = {x, v, o}; return; } reinterpret_cast<decltype(&O33)>(g_orig[i])(s, x, v, o); }
CONST1(33) CONST1(34)
#define CONSTS(i) void STDMETHODCALLTYPE H##i(L* s, UINT x, UINT n, const void* d, UINT o) { if (Cap* c = Find(s)) { \
    PConsts* p = Put<PConsts>(c, i, size_t(n) * 4); *p = {x, n, o}; std::memcpy(reinterpret_cast<uint8_t*>(p) + sizeof(PConsts), d, size_t(n) * 4); return; } \
    reinterpret_cast<decltype(&O35)>(g_orig[i])(s, x, n, d, o); }
CONSTS(35) CONSTS(36)
#define VA(i) void STDMETHODCALLTYPE H##i(L* s, UINT x, D3D12_GPU_VIRTUAL_ADDRESS v) { if (Cap* c = Find(s)) { *Put<PVa>(c, i) = {x, v}; return; } reinterpret_cast<decltype(&O37)>(g_orig[i])(s, x, v); }
VA(37) VA(38) VA(39) VA(40) VA(41) VA(42)
void STDMETHODCALLTYPE H43(L* s, const D3D12_INDEX_BUFFER_VIEW* v) { KEEP(43, PIB, 0) p->has = v != nullptr; if (v) p->v = *v; DONE(43, false, v) }
void STDMETHODCALLTYPE H44(L* s, UINT st, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    if (n > 32 || st + n > 32) { if (Cap* c = Find(s)) Flush(c, 44); return T(44)(s, st, n, v); }
    KEEP(44, PVB, 0) p->start = st; p->n = n; p->has = v != nullptr; if (v) for (UINT k = 0; k < n; ++k) p->v[k] = v[k]; DONE(44, false, st, n, v) }
void STDMETHODCALLTYPE H46(L* s, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    if (n > 8) { if (Cap* c = Find(s)) Flush(c, 46); return T(46)(s, n, rt, single, ds); }
    KEEP(46, PRT, 0)
        p->n = n; p->single = single;
        if (n && rt) {
            if (single) p->rt[0] = g_rtv.Copy(rt[0], n, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            else for (UINT k = 0; k < n; ++k) p->rt[k] = g_rtv.Copy(rt[k], 1, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        } else p->n = 0;
        p->hasDs = ds != nullptr; if (ds) p->ds = g_dsv.Copy(*ds, 1, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    DONE(46, false, n, rt, single, ds) }
void STDMETHODCALLTYPE H47(L* s, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 st, UINT n, const D3D12_RECT* r) {
    if (n > 16) { if (Cap* c = Find(s)) Flush(c, 47); return T(47)(s, h, f, d, st, n, r); }
    KEEP(47, PClrDS, 0) p->h = g_dsv.Copy(h, 1, D3D12_DESCRIPTOR_HEAP_TYPE_DSV); p->f = f; p->d = d; p->s = st; p->n = r ? n : 0; for (UINT k = 0; k < p->n; ++k) p->r[k] = r[k]; DONE(47, true, h, f, d, st, n, r) }
void STDMETHODCALLTYPE H48(L* s, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* col, UINT n, const D3D12_RECT* r) {
    if (n > 16) { if (Cap* c = Find(s)) Flush(c, 48); return T(48)(s, h, col, n, r); }
    KEEP(48, PClrRT, 0) p->h = g_rtv.Copy(h, 1, D3D12_DESCRIPTOR_HEAP_TYPE_RTV); std::memcpy(p->c, col, sizeof p->c); p->n = r ? n : 0; for (UINT k = 0; k < p->n; ++k) p->r[k] = r[k]; DONE(48, true, h, col, n, r) }
void STDMETHODCALLTYPE H49(L* s, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* res, const UINT* v, UINT n, const D3D12_RECT* r) {
    if (n > 16) { if (Cap* c = Find(s)) Flush(c, 49); return T(49)(s, g, h, res, v, n, r); }
    KEEP(49, PClrU, 0) p->g = g; p->c = g_uav.Copy(h, 1, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); p->res = res; std::memcpy(p->v, v, sizeof p->v); p->n = r ? n : 0; for (UINT k = 0; k < p->n; ++k) p->r[k] = r[k]; DONE(49, true, g, h, res, v, n, r) }
void STDMETHODCALLTYPE H50(L* s, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* res, const FLOAT* v, UINT n, const D3D12_RECT* r) {
    if (n > 16) { if (Cap* c = Find(s)) Flush(c, 50); return T(50)(s, g, h, res, v, n, r); }
    KEEP(50, PClrU, 0) p->g = g; p->c = g_uav.Copy(h, 1, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); p->res = res; std::memcpy(p->v, v, sizeof p->v); p->n = r ? n : 0; for (UINT k = 0; k < p->n; ++k) p->r[k] = r[k]; DONE(50, true, g, h, res, v, n, r) }
void STDMETHODCALLTYPE H51(L* s, ID3D12Resource* res, const D3D12_DISCARD_REGION* r) {
    if (r && r->NumRects > 16) { if (Cap* c = Find(s)) Flush(c, 51); return T(51)(s, res, r); }
    KEEP(51, PDiscard, 0) p->res = res; p->has = r != nullptr; if (r) { p->first = r->FirstSubresource; p->num = r->NumSubresources; p->nr = r->pRects ? r->NumRects : 0; for (UINT k = 0; k < p->nr; ++k) p->r[k] = r->pRects[k]; } DONE(51, false, res, r) }
void STDMETHODCALLTYPE H53(L* s, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) {
    if (t != D3D12_QUERY_TYPE_TIMESTAMP) { if (Cap* c = Find(s)) Flush(c, 53); return T(53)(s, h, t, i); }
    KEEP(53, PQ, 0) *p = {h, t, i}; DONE(53, false, h, t, i) }
void STDMETHODCALLTYPE H54(L* s, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT st, UINT n, ID3D12Resource* d, UINT64 o) { KEEP(54, PResolveQ, 0) *p = {h, t, st, n, d, o}; DONE(54, false, h, t, st, n, d, o) }
void STDMETHODCALLTYPE H59(L* s, ID3D12CommandSignature* sig, UINT m, ID3D12Resource* a, UINT64 ao, ID3D12Resource* cnt, UINT64 co) { KEEP(59, PExec, 0) *p = {sig, m, a, ao, cnt, co}; DONE(59, true, sig, m, a, ao, cnt, co) }
void STDMETHODCALLTYPE H62(L* s, FLOAT a, FLOAT b) { KEEP(62, PDB, 0) *p = {a, b}; DONE(62, false, a, b) }
void STDMETHODCALLTYPE H77(L* s, D3D12_SHADING_RATE r, const D3D12_SHADING_RATE_COMBINER* cmb) {
    KEEP(77, PSR, 0) p->r = r; p->has = cmb != nullptr; if (cmb) { p->c[0] = cmb[0]; p->c[1] = cmb[1]; } DONE(77, false, r, cmb) }
void STDMETHODCALLTYPE H78(L* s, ID3D12Resource* r) { KEEP(78, PPtr, 0) p->p = r; DONE(78, false, r) }
// Profiler markers on a kept list are left out (they nest per list; a cut would break them).
void STDMETHODCALLTYPE H56(L* s, UINT m, const void* d, UINT n) { if (Find(s)) return; reinterpret_cast<MarkerFn>(g_orig[56])(s, m, d, n); }
void STDMETHODCALLTYPE H57(L* s, UINT m, const void* d, UINT n) { if (Find(s)) return; reinterpret_cast<MarkerFn>(g_orig[57])(s, m, d, n); }
void STDMETHODCALLTYPE H58(L* s) { if (Find(s)) return; reinterpret_cast<EndEventFn>(g_orig[58])(s); }
// Calls not kept: what was kept goes to the game's list first, then this call, and the list goes on the old way.
// (Integer and pointer arguments only: each passes in a register or an 8-byte stack slot as it came.)
template <int I, int N> struct Pass;
using U = uint64_t;
template <int I> struct Pass<I, 0> { static void STDMETHODCALLTYPE H(L* s) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*)>(g_orig[I])(s); } };
template <int I> struct Pass<I, 1> { static void STDMETHODCALLTYPE H(L* s, U a) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*, U)>(g_orig[I])(s, a); } };
template <int I> struct Pass<I, 2> { static void STDMETHODCALLTYPE H(L* s, U a, U b) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*, U, U)>(g_orig[I])(s, a, b); } };
template <int I> struct Pass<I, 3> { static void STDMETHODCALLTYPE H(L* s, U a, U b, U c_) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*, U, U, U)>(g_orig[I])(s, a, b, c_); } };
template <int I> struct Pass<I, 4> { static void STDMETHODCALLTYPE H(L* s, U a, U b, U c_, U d) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*, U, U, U, U)>(g_orig[I])(s, a, b, c_, d); } };
template <int I> struct Pass<I, 6> { static void STDMETHODCALLTYPE H(L* s, U a, U b, U c_, U d, U e, U f) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*, U, U, U, U, U, U)>(g_orig[I])(s, a, b, c_, d, e, f); } };
template <int I> struct Pass<I, 7> { static void STDMETHODCALLTYPE H(L* s, U a, U b, U c_, U d, U e, U f, U g) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*, U, U, U, U, U, U, U)>(g_orig[I])(s, a, b, c_, d, e, f, g); } };
template <int I> struct Pass<I, 8> { static void STDMETHODCALLTYPE H(L* s, U a, U b, U c_, U d, U e, U f, U g, U h) { if (Cap* c = Find(s)) Flush(c, I); reinterpret_cast<void(STDMETHODCALLTYPE*)(L*, U, U, U, U, U, U, U, U)>(g_orig[I])(s, a, b, c_, d, e, f, g, h); } };

// The queue: a game list with pieces of ours is followed by them.
void* g_eclOrig = nullptr;
using EclFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
void STDMETHODCALLTYPE HEcl(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (!g_nAttached.load(std::memory_order_acquire)) return reinterpret_cast<EclFn>(g_eclOrig)(q, n, lists);
    std::vector<ID3D12CommandList*> all; all.reserve(n + 16);
    std::vector<Extra*> sent;
    {
        std::lock_guard lock(g_poolMx);
        for (UINT i = 0; i < n; ++i) {
            all.push_back(lists[i]);
            auto it = g_attached.find(lists[i]);
            if (it != g_attached.end()) for (Extra* e : it->second) { all.push_back(e->l); sent.push_back(e); }
        }
    }
    reinterpret_cast<EclFn>(g_eclOrig)(q, UINT(all.size()), all.data());
    if (!sent.empty()) {
        const uint64_t v = g_fenceNext.fetch_add(1) + 1;
        q->Signal(g_fence, v);
        std::lock_guard lock(g_poolMx);
        for (Extra* e : sent) e->fence = std::max(e->fence, v);
    }
}

// --- install -----------------------------------------------------------------------------------------------------------
std::mutex g_installMx;
struct HookDef { int i; void* fn; };
bool Install(ID3D12GraphicsCommandList* any, ID3D12CommandQueue* queue) {
    std::lock_guard lock(g_installMx);
    if (g_ready.load() || g_failed.load()) return g_ready.load();
    auto fail = [](const char* why) { g_failed = true; char line[300]; std::snprintf(line, sizeof line, "Frame split record: not in - %s; lists are recorded the old way", why); Say(line); return false; };
    ID3D12GraphicsCommandList6* l6 = nullptr;
    if (FAILED(any->QueryInterface(IID_PPV_ARGS(&l6)))) return fail("the runtime's command list is older than ID3D12GraphicsCommandList6");
    void** vt = *reinterpret_cast<void***>(l6); l6->Release();
    if (FAILED(any->GetDevice(IID_PPV_ARGS(&g_dev)))) return fail("no device");
    if (!g_rtv.Make(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4096) || !g_dsv.Make(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1024) ||
        !g_uav.Make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1024) || FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))))
        return fail("descriptor heaps or the fence could not be made");
    const HookDef defs[] = {
        {9, (void*)&HClose}, {10, (void*)&HReset}, {11, (void*)&Pass<11, 1>::H}, {12, (void*)&H12}, {13, (void*)&H13}, {14, (void*)&H14},
        {15, (void*)&H15}, {16, (void*)&H16}, {17, (void*)&H17}, {18, (void*)&Pass<18, 6>::H}, {19, (void*)&H19}, {20, (void*)&H20},
        {21, (void*)&H21}, {22, (void*)&H22}, {23, (void*)&H23}, {24, (void*)&H24}, {25, (void*)&H25}, {26, (void*)&H26},
        {27, (void*)&Pass<27, 1>::H}, {28, (void*)&H28}, {29, (void*)&H29}, {30, (void*)&H30}, {31, (void*)&H31}, {32, (void*)&H32},
        {33, (void*)&H33}, {34, (void*)&H34}, {35, (void*)&H35}, {36, (void*)&H36}, {37, (void*)&H37}, {38, (void*)&H38},
        {39, (void*)&H39}, {40, (void*)&H40}, {41, (void*)&H41}, {42, (void*)&H42}, {43, (void*)&H43}, {44, (void*)&H44},
        {45, (void*)&Pass<45, 3>::H}, {46, (void*)&H46}, {47, (void*)&H47}, {48, (void*)&H48}, {49, (void*)&H49}, {50, (void*)&H50},
        {51, (void*)&H51}, {52, (void*)&Pass<52, 3>::H}, {53, (void*)&H53}, {54, (void*)&H54}, {55, (void*)&Pass<55, 3>::H},
        {56, (void*)&H56}, {57, (void*)&H57}, {58, (void*)&H58}, {59, (void*)&H59}, {60, (void*)&Pass<60, 7>::H}, {61, (void*)&Pass<61, 7>::H},
        {62, (void*)&H62}, {63, (void*)&Pass<63, 3>::H}, {64, (void*)&Pass<64, 8>::H}, {65, (void*)&Pass<65, 1>::H}, {66, (void*)&Pass<66, 3>::H},
        {67, (void*)&Pass<67, 1>::H}, {68, (void*)&Pass<68, 4>::H}, {69, (void*)&Pass<69, 0>::H}, {70, (void*)&Pass<70, 3>::H},
        {71, (void*)&Pass<71, 3>::H}, {72, (void*)&Pass<72, 3>::H}, {73, (void*)&Pass<73, 3>::H}, {74, (void*)&Pass<74, 3>::H},
        {75, (void*)&Pass<75, 1>::H}, {76, (void*)&Pass<76, 1>::H}, {77, (void*)&H77}, {78, (void*)&H78}, {79, (void*)&Pass<79, 3>::H},
    };
    // Every slot its own function: two slots on one function could not be told apart.
    std::vector<void*> targets;
    for (const auto& d : defs) targets.push_back(vt[d.i]);
    void* ecl = (*reinterpret_cast<void***>(queue))[10];
    targets.push_back(ecl);
    { auto sorted = targets; std::sort(sorted.begin(), sorted.end());
      if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) return fail("two command list functions share one body in this runtime"); }
    std::vector<void*> made;
    auto undo = [&] { for (void* t : made) MH_RemoveHook(t); };
    for (const auto& d : defs) {
        if (MH_CreateHook(vt[d.i], d.fn, &g_orig[d.i]) != MH_OK) { undo(); char b[120]; std::snprintf(b, sizeof b, "the hook on command list function %d was refused (another hook there?)", d.i); return fail(b); }
        made.push_back(vt[d.i]);
    }
    if (MH_CreateHook(ecl, (void*)&HEcl, &g_eclOrig) != MH_OK) { undo(); return fail("the hook on the queue's ExecuteCommandLists was refused (another hook there?)"); }
    made.push_back(ecl);
    for (void* t : made) MH_QueueEnableHook(t);
    if (MH_ApplyQueued() != MH_OK) { undo(); return fail("the hooks could not be switched on"); }
    for (int k = 0; k < 7; ++k) g_workers.push_back(new std::thread(Worker));
    g_ready = true;
    Say("Frame split record: in - 72 command list functions and the queue's ExecuteCommandLists hooked; lists reset inside the named render tasks are cut into pieces and recorded on several threads");
    return true;
}

ID3D12CommandQueue* g_queue = nullptr;
void OnQueue(reshade::api::command_queue* q, reshade::api::command_list*) {
    if (g_queue || !q || (q->get_type() & reshade::api::command_queue_type::graphics) == 0) return;
    g_queue = reinterpret_cast<ID3D12CommandQueue*>(q->get_native());
}
void OnReset(command_list* cl) {
    if (g_ready.load(std::memory_order_relaxed) || g_failed.load(std::memory_order_relaxed) || !g_wanted.load(std::memory_order_relaxed) || !g_queue) return;
    if (cl->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    Install(reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()), g_queue);
}
}  // namespace

void Configure(bool on, int pieces, const char* tasks, void (*log)(const char*)) {
    if (log) g_log = log;
    g_pieces = std::clamp(pieces, 2, 8);
    {
        std::lock_guard lock(g_cfgMx);
        g_tasks.clear();
        std::string s = tasks ? tasks : "";
        for (size_t at = 0; at <= s.size();) {
            size_t bar = s.find('|', at); if (bar == std::string::npos) bar = s.size();
            std::string n = s.substr(at, bar - at);
            while (!n.empty() && n.front() == ' ') n.erase(n.begin());
            while (!n.empty() && n.back() == ' ') n.pop_back();
            if (!n.empty()) g_tasks.push_back(n);
            at = bar + 1;
        }
    }
    const bool was = g_wanted.exchange(on);
    if (on != was) { char line[300]; std::snprintf(line, sizeof line, "Frame split record: %s (%d pieces)", on ? "on" : "off", g_pieces.load()); Say(line); }
}
namespace test {
bool Install(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue) { return splitrec::Install(list, queue); }
void ForceKeep(bool on) { t_forceKeep = on; }
uint32_t Splits() { return s_split.load(); }
uint32_t Flushed() { return s_flushed.load(); }
}  // namespace test
void Register() {
    reshade::register_event<reshade::addon_event::execute_command_list>(&OnQueue);
    reshade::register_event<reshade::addon_event::reset_command_list>(&OnReset);
}
}  // namespace splitrec
