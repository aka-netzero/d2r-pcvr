// split_record on a real D3D12 device: a list of 600 draws (pipelines, blend, viewports, root constants, a root CBV, a
// descriptor table, vertex and index buffers, a clear, a barrier and a copy) recorded the old way and through the
// splitter must give the same picture, bit for bit; a list it may not split (a render pass) must too.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>
#include <thread>
#include <chrono>
#include <mutex>
#include <functional>
#include <condition_variable>
#include "MinHook.h"
#include "split_record.h"

namespace taskgpu { const char* CurrentTaskName() noexcept { return nullptr; } }

#define CHECK(x) do { if (FAILED(x)) { std::printf("split record test: %s failed at line %d\n", #x, __LINE__); std::exit(1); } } while (0)

static const char* kShader = R"(
cbuffer Consts : register(b0) { float2 offset; float colorIndex; float scale; float4 tint; };
cbuffer Colors : register(b1) { float4 colors[8]; };
StructuredBuffer<float2> shifts : register(t0);
struct VsOut { float4 pos : SV_Position; float4 col : COLOR; };
VsOut VS(float2 p : POSITION, uint inst : SV_InstanceID) {
    VsOut o; float2 q = p * scale + offset + shifts[inst % 4];
    o.pos = float4(q, 0, 1); o.col = colors[uint(colorIndex) % 8] * tint; return o;
}
float4 PS(VsOut i) : SV_Target { return i.col; }
)";

struct Gpu {
    ID3D12Device* dev = nullptr; ID3D12CommandQueue* q = nullptr; ID3D12Fence* fence = nullptr; UINT64 fv = 0;
    ID3D12RootSignature* rs = nullptr; ID3D12PipelineState* psoA = nullptr; ID3D12PipelineState* psoB = nullptr;
    ID3D12Resource *rt = nullptr, *readback = nullptr, *vb = nullptr, *ib = nullptr, *cb = nullptr, *sb = nullptr;
    ID3D12DescriptorHeap *rtvHeap = nullptr, *srvHeap = nullptr;
    void Wait() { CHECK(q->Signal(fence, ++fv)); HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr); fence->SetEventOnCompletion(fv, e); WaitForSingleObject(e, 10000); CloseHandle(e); }
};
static ID3D12Resource* Buffer(ID3D12Device* d, D3D12_HEAP_TYPE t, UINT64 size, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = t;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = size; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr; CHECK(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r))); return r;
}
static void Fill(ID3D12Resource* r, const void* data, size_t n) { void* p = nullptr; CHECK(r->Map(0, nullptr, &p)); std::memcpy(p, data, n); r->Unmap(0, nullptr); }
constexpr UINT W = 256, H = 256;

static void Setup(Gpu& g) {
    IDXGIFactory4* f = nullptr; CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&f)));
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev)))) break;
        a->Release(); a = nullptr;
    }
    if (!g.dev) { CHECK(f->EnumWarpAdapter(IID_PPV_ARGS(&a))); CHECK(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev))); }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; CHECK(g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.q)));
    CHECK(g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)));
    // root signature: 8 constants (b0), a root CBV (b1), a table of one SRV (t0)
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER ps[3]{};
    ps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; ps[0].Constants = {0, 0, 8};
    ps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; ps[1].Descriptor = {1, 0};
    ps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; ps[2].DescriptorTable = {1, &range};
    D3D12_ROOT_SIGNATURE_DESC rsd{3, ps, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ID3DBlob *blob = nullptr, *err = nullptr;
    CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    CHECK(g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.rs)));
    ID3DBlob *vs = nullptr, *pso = nullptr;
    if (FAILED(D3DCompile(kShader, std::strlen(kShader), "t", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, &err)) ||
        FAILED(D3DCompile(kShader, std::strlen(kShader), "t", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &pso, &err))) {
        std::printf("split record test: shader: %s\n", err ? (const char*)err->GetBufferPointer() : "?"); std::exit(1);
    }
    D3D12_INPUT_ELEMENT_DESC il{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.rs; pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()}; pd.PS = {pso->GetBufferPointer(), pso->GetBufferSize()};
    pd.InputLayout = {&il, 1}; pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.SampleDesc.Count = 1; pd.SampleMask = ~0u;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pd.RasterizerState.DepthClipEnable = TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    CHECK(g.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g.psoA)));
    auto& b = pd.BlendState.RenderTarget[0];
    b.BlendEnable = TRUE; b.SrcBlend = D3D12_BLEND_BLEND_FACTOR; b.DestBlend = D3D12_BLEND_INV_BLEND_FACTOR; b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlendAlpha = D3D12_BLEND_ZERO; b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    CHECK(g.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g.psoB)));
    // the target and where it is read back
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = W; td.Height = H; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    CHECK(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g.rt)));
    g.readback = Buffer(g.dev, D3D12_HEAP_TYPE_READBACK, W * H * 4, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CHECK(g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtvHeap)));
    g.dev->CreateRenderTargetView(g.rt, nullptr, g.rtvHeap->GetCPUDescriptorHandleForHeapStart());
    // buffers: a quad, its indices, 8 colors, 4 shifts (an SRV in a shader-visible heap)
    const float quad[] = {-1, -1, 1, -1, 1, 1, -1, 1}; const uint16_t idx[] = {0, 1, 2, 0, 2, 3};
    g.vb = Buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof quad, D3D12_RESOURCE_STATE_GENERIC_READ); Fill(g.vb, quad, sizeof quad);
    g.ib = Buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof idx, D3D12_RESOURCE_STATE_GENERIC_READ); Fill(g.ib, idx, sizeof idx);
    float colors[32]; for (int i = 0; i < 32; ++i) colors[i] = float((i * 37) % 11) / 10.f;
    g.cb = Buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ); Fill(g.cb, colors, sizeof colors);
    const float shifts[] = {0, 0, .02f, -.03f, -.04f, .01f, .03f, .05f};
    g.sb = Buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof shifts, D3D12_RESOURCE_STATE_GENERIC_READ); Fill(g.sb, shifts, sizeof shifts);
    D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CHECK(g.dev->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g.srvHeap)));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format = DXGI_FORMAT_UNKNOWN; srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Buffer.NumElements = 4; srv.Buffer.StructureByteStride = 8;
    g.dev->CreateShaderResourceView(g.sb, &srv, g.srvHeap->GetCPUDescriptorHandleForHeapStart());
}

static size_t Diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) { size_t n = 0; for (size_t i = 0; i < a.size(); ++i) n += a[i] != b[i]; return n; }

// The frame, in three parts (so two threads can share one list the way the game does): the start after a reset,
// draws [from, to), and the end up to Close.
static void Begin(Gpu& g, ID3D12GraphicsCommandList* l) {
    ID3D12DescriptorHeap* heaps[] = {g.srvHeap};
    l->SetDescriptorHeaps(1, heaps);
    l->SetGraphicsRootSignature(g.rs);
    l->SetGraphicsRootConstantBufferView(1, g.cb->GetGPUVirtualAddress());
    l->SetGraphicsRootDescriptorTable(2, g.srvHeap->GetGPUDescriptorHandleForHeapStart());
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const float clear[] = {.1f, .2f, .3f, 1};
    l->ClearRenderTargetView(rtv, clear, 0, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(W), float(H), 0, 1}; D3D12_RECT sc{0, 0, LONG(W), LONG(H)};
    l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sc);
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VERTEX_BUFFER_VIEW vbv{g.vb->GetGPUVirtualAddress(), 32, 8}; l->IASetVertexBuffers(0, 1, &vbv);
    D3D12_INDEX_BUFFER_VIEW ibv{g.ib->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R16_UINT}; l->IASetIndexBuffer(&ibv);
}
static void Draws(Gpu& g, ID3D12GraphicsCommandList* l, bool renderPass, int from, int to) {
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    if (from == 300) { D3D12_VIEWPORT v2{16, 8, float(W) - 40, float(H) - 20, 0, 1}; D3D12_RECT s2{4, 4, LONG(W) - 30, LONG(H) - 2}; l->RSSetViewports(1, &v2); l->RSSetScissorRects(1, &s2); }
    for (int i = from; i < to; ++i) {
        if (i % 75 == 0) l->SetPipelineState((i / 75) % 2 ? g.psoB : g.psoA);
        if (i % 50 == 25) { const float bf[] = {float(i % 7) / 7, .5f, .25f, 1}; l->OMSetBlendFactor(bf); }
        if (i == 300 && from != 300) { D3D12_VIEWPORT v2{16, 8, float(W) - 40, float(H) - 20, 0, 1}; D3D12_RECT s2{4, 4, LONG(W) - 30, LONG(H) - 2}; l->RSSetViewports(1, &v2); l->RSSetScissorRects(1, &s2); }
        if (renderPass && i == 450) {   // a call it does not keep: what was kept goes first, then the list the old way
            D3D12_RENDER_PASS_RENDER_TARGET_DESC rp{}; rp.cpuDescriptor = rtv;
            rp.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE; rp.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
            ID3D12GraphicsCommandList4* l4 = nullptr; CHECK(l->QueryInterface(IID_PPV_ARGS(&l4)));
            l4->BeginRenderPass(1, &rp, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
            l4->DrawIndexedInstanced(6, 1, 0, 0, 0);
            l4->EndRenderPass(); l4->Release();
            l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        }
        const float c[8] = {float((i * 13) % 40) / 20.f - 1, float((i * 29) % 40) / 20.f - 1, float(i % 8), .03f + float(i % 5) * .01f,
                            1, float(i % 3) / 2, 1, 1};
        l->SetGraphicsRoot32BitConstants(0, 8, c, 0);
        if (i % 9 == 4) l->SetGraphicsRoot32BitConstant(0, *reinterpret_cast<const UINT*>(&c[3]) ^ 0x8000u, 3);
        l->DrawIndexedInstanced(6, 1 + i % 3, 0, 0, i % 4);
    }
}
static void End(Gpu& g, ID3D12GraphicsCommandList* l) {
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = g.rt;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    l->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = g.readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, W * 4};
    src.pResource = g.rt; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter); l->ResourceBarrier(1, &b);
    CHECK(l->Close());
}
static std::vector<uint8_t> Run(Gpu& g, ID3D12GraphicsCommandList* l) {
    ID3D12CommandList* ls[] = {l}; g.q->ExecuteCommandLists(1, ls);
    g.Wait();
    std::vector<uint8_t> px(W * H * 4);
    void* p = nullptr; CHECK(g.readback->Map(0, nullptr, &p)); std::memcpy(px.data(), p, px.size()); g.readback->Unmap(0, nullptr);
    return px;
}
static double g_recordUs = 0; static int g_records = 0;   // recording time (start to Close), for the speed line
// One list of its own, recorded on this thread, run, read back.
static std::vector<uint8_t> Draw(Gpu& g, bool renderPass) {
    ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* l = nullptr;
    CHECK(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    CHECK(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&l)));
    CHECK(l->Close());
    CHECK(l->Reset(al, g.psoA));   // (the reset the splitter keeps the list at)
    const auto t0 = std::chrono::steady_clock::now();
    Begin(g, l); Draws(g, l, renderPass, 0, 600); End(g, l);
    g_recordUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); ++g_records;
    auto px = Run(g, l);
    l->Release(); al->Release();
    return px;
}
// A thread that lives through the whole test and runs what it is given, one thing at a time.
struct Lane {
    std::mutex m; std::condition_variable cv; std::function<void()> job; bool quit = false; std::thread t;
    Lane() : t([this] { for (;;) { std::unique_lock k(m); cv.wait(k, [this] { return job || quit; }); if (!job) return; job(); job = nullptr; cv.notify_all(); } }) {}
    void Do(std::function<void()> f) { std::unique_lock k(m); job = std::move(f); cv.notify_all(); cv.wait(k, [this] { return !job; }); }
    ~Lane() { { std::lock_guard k(m); quit = true; } cv.notify_all(); t.join(); }
};
// As the game does: one list used frame after frame, reset and started on one thread, finished and closed on
// another, and the two threads trading places every frame (so each starts a list the other closed last time).
static bool Shared(Gpu& g, const std::vector<uint8_t>& want) {
    ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* l = nullptr;
    CHECK(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    CHECK(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&l)));
    CHECK(l->Close());
    Lane lanes[2];
    for (Lane& x : lanes) x.Do([] { splitrec::test::ForceKeep(true); });
    const uint32_t splits0 = splitrec::test::Splits();
    bool ok = true;
    for (int round = 0; round < 40 && ok; ++round) {
        lanes[round % 2].Do([&] { CHECK(al->Reset()); CHECK(l->Reset(al, g.psoA)); Begin(g, l); Draws(g, l, false, 0, 300); });
        lanes[(round + 1) % 2].Do([&] { Draws(g, l, false, 300, 600); End(g, l); });
        const auto px = Run(g, l);
        if (const size_t d = Diff(want, px)) { std::printf("split record test: FAILED - a list shared by two threads drew a picture that differs in %zu bytes (round %d)\n", d, round); ok = false; }
    }
    if (ok && splitrec::test::Splits() - splits0 < 40) { std::printf("split record test: FAILED - %u of 40 shared-list frames were split\n", splitrec::test::Splits() - splits0); ok = false; }
    for (Lane& x : lanes) x.Do([] { splitrec::test::ForceKeep(false); });
    l->Release(); al->Release();
    return ok;
}

int main() {
    Gpu g; Setup(g);
    const auto before = Draw(g, false), beforeRp = Draw(g, true);
    size_t lit = 0; for (size_t i = 0; i < before.size(); i += 4) lit += before[i] != before[0] || before[i + 1] != before[1];
    if (lit < 1000) { std::printf("split record test: the picture has too little drawn (%zu pixels) to compare\n", lit); return 1; }
    if (MH_Initialize() != MH_OK) { std::puts("split record test: MinHook"); return 1; }
    splitrec::Configure(true, 4, "", [](const char* s) { std::printf("  %s\n", s); });
    {   // the hooks go in on a list of this device
        ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* l = nullptr;
        CHECK(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
        CHECK(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&l)));
        if (!splitrec::test::Install(l, g.q)) { std::puts("split record test: install failed"); return 1; }
        l->Close(); l->Release(); al->Release();
    }
    const auto passed = Draw(g, false);   // hooked, not kept: straight through
    splitrec::test::ForceKeep(true);
    const uint32_t splits0 = splitrec::test::Splits();
    std::vector<uint8_t> split;
    for (int round = 0; round < 5; ++round) {   // and again, on lists of ours used before
        split = Draw(g, false);
        if (const size_t d = Diff(before, split)) { std::printf("split record test: FAILED - split picture differs in %zu bytes (round %d)\n", d, round); return 1; }
    }
    const uint32_t splits = splitrec::test::Splits() - splits0, flushed0 = splitrec::test::Flushed();
    const auto rp = Draw(g, true);
    const uint32_t flushed = splitrec::test::Flushed() - flushed0;
    splitrec::test::ForceKeep(false);
    if (!Shared(g, before)) return 1;
    {   // speed: recording the same list straight through and split (more draws, so the split pays)
        auto time = [&](bool keep) { splitrec::test::ForceKeep(keep); g_recordUs = 0; g_records = 0; for (int k = 0; k < 40; ++k) Draw(g, false); splitrec::test::ForceKeep(false); return g_recordUs / g_records; };
        time(true);   // (warm: lists of ours and kept bytes made)
        const double straight = time(false), split4 = time(true);
        std::printf("split record test: speed - recording 600 draws to Close: %.0f us straight, %.0f us split into 4\n", straight, split4);
    }
    if (const size_t d = Diff(before, passed)) { std::printf("split record test: FAILED - passed-through picture differs in %zu bytes\n", d); return 1; }
    if (splits < 5) { std::printf("split record test: FAILED - %u of 5 lists were split\n", splits); return 1; }
    if (const size_t d = Diff(beforeRp, rp)) { std::printf("split record test: FAILED - picture with a render pass differs in %zu bytes\n", d); return 1; }
    if (flushed != 1) { std::printf("split record test: FAILED - the render pass sent %u lists the old way, not 1\n", flushed); return 1; }
    std::printf("split record test: 600 draws, %zu pixels drawn: the same bytes recorded the old way, passed through, split into 4 (5 times), sent the old way part-way at a render pass, and split 40 times on a list two threads take turns with\n", lit);
    return 0;
}
