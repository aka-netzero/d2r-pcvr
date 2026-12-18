// [debug] task_gpu: see task_gpu.h.
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>
#include <new>
#include <map>
#include <vector>
#include <algorithm>
#include <string>
#include <cstdio>
#include <cstring>
#include <reshade.hpp>
#include "MinHook.h"
#include "memory.h"
#include "task_gpu.h"

namespace taskgpu {
namespace {
using Microsoft::WRL::ComPtr;
using namespace reshade::api;

constexpr uint32_t Slots = 4096;        // lists in flight: two timestamps each
constexpr uint32_t Lag = 8;             // pairs before a list's timestamps are read
constexpr int MaxTasks = 32;
constexpr int OutsideTasks = 30;     // a list recorded during an eye pass, but not inside one of the game's render tasks
constexpr int BetweenPasses = 31;    // a list recorded outside both eye passes: counted under the eye that went last

void (*logger)(const char*) = nullptr;
void Say(const char* s) { if (logger) logger(s); }

std::atomic<bool> active{false};        // a capture runs: lists are timed
std::atomic<bool> trackTasks{false};    // the render task each thread is in is kept (split_record: CurrentTaskName)
std::atomic<bool> listTagging{false};   // Replay on: each list's render task is kept (EnableListTasks)
std::mutex listTaskMutex;
std::unordered_map<const void*, uint64_t> listTask;   // a native list -> the render tasks that recorded in it since its reset (bit 63: outside any)
std::vector<std::string> skipNames;
thread_local const void* t_taskList = nullptr;
thread_local uint64_t t_taskBit = 0;   // what t_taskList was last marked with
std::unordered_map<const void*, bool> listDraws;   // a native list -> it draws (a draw call, indirect or not)
thread_local const void* t_drawList = nullptr;
std::vector<std::string> keepNames;   // [stereo] replay_keep_state: tasks whose UAV state the replay must not step
std::unordered_map<uint64_t, uint32_t> keepRes;   // a resource such a task wrote by UAV -> its last state (D3D12 bits)
uint32_t D3dState(resource_usage u) {
    const uint32_t v = uint32_t(u);
    if (!v || (v & 0x80000000u)) return 0;   // undefined, general, present: COMMON
    return (v & 0x3FFFu) | ((v & 0x8000u) ? 0x1u : 0u);   // ReShade's bits are D3D12's; a constant buffer is 0x1
}
std::map<std::string, std::pair<uint32_t, uint32_t>> skipSeen;   // skipped task -> (lists left out, lists kept: they draw)
void MarkDraw(command_list* cl) {
    if (!listTagging.load(std::memory_order_relaxed)) return;
    const void* l = reinterpret_cast<const void*>(cl->get_native());
    if (!l || l == t_drawList) return;
    t_drawList = l;
    std::lock_guard lock(listTaskMutex);
    listDraws[l] = true;
}
std::atomic<int> eyeNow{-1}, lastEye{0};
thread_local int t_task = -1;

// The GPU side, made from the first timed list's device.
std::mutex setupMutex;
ComPtr<ID3D12QueryHeap> heap;
ComPtr<ID3D12Resource> readback;
const uint64_t* stamps = nullptr;       // the readback buffer, mapped for good
double msPerTick = 0;
std::atomic<bool> ready{false}, failed{false};

struct SlotInfo { std::atomic<uint32_t> state{0}; uint32_t pair = 0; int8_t task = -1; int8_t eye = -1; std::atomic<int8_t> queue{-1}; ID3D12GraphicsCommandList* list = nullptr; };
// Every timed span by the queue it ran on (direct 0, compute 2), for how busy the GPU really was: [queue] start, end ticks.
std::vector<std::pair<uint64_t, uint64_t>> spans[3];
SlotInfo info[Slots];                   // state: 0 free, 1 started, 2 closed (resolve recorded)
std::atomic<uint32_t> nextSlot{0};
std::atomic<uint32_t> pairNow{0};

std::mutex listMutex;
std::unordered_map<ID3D12GraphicsCommandList*, uint32_t> open;   // a list between its Reset and Close -> slot
std::unordered_map<ID3D12GraphicsCommandList*, uint32_t> closedTagged;   // closed with timestamps, not yet seen submitted

char names[MaxTasks][64] = {};
// The sums: [eye][task] in ms, and lists.
double sumMs[2][MaxTasks] = {}; uint32_t lists[2][MaxTasks] = {};
uint32_t pairsCaptured = 0, remaining = 0;
std::atomic<uint32_t> drain{0}, dropped{0};
std::atomic<uint32_t> nReset{0}, nNoEye{0}, nType{0}, nStart{0}, nCloseCalls{0}, nCloseMatched{0}, nOk{0}, nZero{0}, nBad{0}, nStale{0};
std::atomic<uint32_t> nExecAll{0}, nExecTagged{0}, nExecQ[4]{}, nZeroA{0}, nZeroB{0}, nReclosed{0};

using CloseFn = HRESULT (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
CloseFn originalClose = nullptr;
std::atomic<bool> closeHooked{false};

// --- The steps inside a timed list ([debug] task_gpu_steps; local, 2026-12-18) ---------------------------------------
// task_gpu says how long each render task's lists ran on the GPU; this says what inside them took the time. A timed
// list is cut into steps at each change of render targets, render pass, barrier, or compute shader, with a timestamp
// at each cut. A step is described by what it drew into (the first target's size and format, a depth buffer), how many
// draws and dispatches (and thread groups) it ran, and the shader of its first draw or dispatch: a hash of the pixel
// shader (else the vertex shader) or the compute shader. [debug] shader_dump writes each shader the game makes once,
// as logs\shaders\<hash>.<ps|vs|cs>, to read with dxc -dumpbin. The timestamps between steps keep the GPU from
// overlapping them: the capture runs a little slower, and each step is timed nearly as if alone.
namespace steps {
constexpr uint32_t PerSlot = 64;   // timestamps a list: the start, then one at the end of each step
std::atomic<bool> wanted{false}, dump{false}, ready{false}, failed{false};
ComPtr<ID3D12QueryHeap> heap;
ComPtr<ID3D12Resource> readback;
struct Step { uint64_t shader = 0; uint32_t w = 0, h = 0, draws = 0, dispatches = 0; uint64_t groups = 0; uint16_t fmt = 0; uint8_t rts = 0; char stage = 0; bool depth = false; };
struct Book {
    uint32_t n = 0;                                    // timestamps written; step k ends at timestamp k+1
    Step cur;                                          // the step being recorded
    uint32_t tw = 0, th = 0; uint16_t tfmt = 0; uint8_t trts = 0; bool tdepth = false;   // the targets bound now
    uint64_t gfx = 0, cs = 0;                          // the pipelines bound now
    Step s[PerSlot];
};
Book* book = nullptr;   // one per slot, made with the heap
struct Shader { uint64_t hash = 0; char stage = 0; };
std::shared_mutex shMx;
std::unordered_map<uint64_t, Shader> shaderOf;   // a pipeline handle -> its shader
std::atomic<uint32_t> pipelinesSeen{0}, shadersDumped{0};
std::mutex dumpMx;
std::unordered_set<uint64_t> dumpedHashes;
std::wstring dumpDir;

uint64_t Fnv(const void* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= static_cast<const uint8_t*>(p)[i]; h *= 1099511628211ull; }
    return h;
}
std::wstring LogsFolder() {
    HMODULE self = nullptr; wchar_t path[MAX_PATH]{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&LogsFolder), &self)) return {};
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    std::wstring folder(path, n);
    for (int up = 0; up < 2; ++up) { const auto cut = folder.find_last_of(L"\\/"); if (cut == std::wstring::npos) return {}; folder.resize(cut); }
    return folder + L"\\logs";
}
// Every pipeline the game makes: its pixel (else vertex) or compute shader's hash; with [debug] shader_dump, the shader.
void OnInitPipeline(device*, pipeline_layout, uint32_t count, const pipeline_subobject* objects, pipeline p) {
    Shader found; const shader_desc* code = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        const auto t = objects[i].type;
        const char stage = t == pipeline_subobject_type::compute_shader ? 'c' : t == pipeline_subobject_type::pixel_shader ? 'p' : t == pipeline_subobject_type::vertex_shader ? 'v' : 0;
        if (!stage || !objects[i].data || !objects[i].count) continue;
        const auto* d = static_cast<const shader_desc*>(objects[i].data);
        if (!d->code || !d->code_size) continue;
        if (found.stage && !(found.stage == 'v' && stage == 'p')) continue;   // the pixel shader names a draw better than its vertex shader
        found = {Fnv(d->code, d->code_size), stage}; code = d;
    }
    if (!found.stage || !p.handle) return;
    pipelinesSeen.fetch_add(1, std::memory_order_relaxed);
    { std::unique_lock lock(shMx); shaderOf[p.handle] = found; }
    if (!dump.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(dumpMx);
    if (!dumpedHashes.insert(found.hash).second) return;
    if (dumpDir.empty()) { dumpDir = LogsFolder(); if (dumpDir.empty()) return; dumpDir += L"\\shaders"; CreateDirectoryW(dumpDir.c_str(), nullptr); }
    wchar_t name[64]; std::swprintf(name, 64, L"\\%016llx.%cs", (unsigned long long)found.hash, wchar_t(found.stage));
    const std::wstring file = dumpDir + name;
    if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES) return;   // from an earlier session
    if (FILE* f = _wfopen(file.c_str(), L"wb")) { fwrite(code->code, 1, code->code_size, f); fclose(f); shadersDumped.fetch_add(1, std::memory_order_relaxed); }
}
Shader ShaderOf(uint64_t pipe) {
    if (!pipe) return {};
    std::shared_lock lock(shMx);
    const auto it = shaderOf.find(pipe);
    return it == shaderOf.end() ? Shader{} : it->second;
}
std::mutex setupMx;
bool Setup(ID3D12Device* device) {
    if (ready.load()) return true;
    std::lock_guard lock(setupMx);
    if (ready.load()) return true;
    if (failed.load()) return false;
    D3D12_QUERY_HEAP_DESC q{}; q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; q.Count = Slots * PerSlot;
    bool ok = SUCCEEDED(device->CreateQueryHeap(&q, IID_PPV_ARGS(&heap)));
    if (ok) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = uint64_t(Slots) * PerSlot * sizeof(uint64_t);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ok = SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    }
    if (ok) book = new (std::nothrow) Book[Slots];
    if (!ok || !book) { failed = true; Say("Frame task GPU steps: could not make the step timestamps (query heap or readback): no step times"); return false; }
    ready = true;
    return true;
}
bool Work(const Step& s) { return s.draws || s.dispatches; }
// The step so far ends here (if it did anything): its timestamp, and a new step with the same targets. A full list
// keeps adding to its last step; the last timestamp is kept for the Close.
void Cut(ID3D12GraphicsCommandList* list, uint32_t slot, bool atClose) {
    Book& b = book[slot];
    if (!Work(b.cur) || b.n == 0 || b.n >= PerSlot || (!atClose && b.n >= PerSlot - 1)) return;
    list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * PerSlot + b.n);
    b.s[b.n - 1] = b.cur; ++b.n; b.cur = {};
}
void Begin(ID3D12GraphicsCommandList* list, uint32_t slot) {
    if (!wanted.load(std::memory_order_relaxed)) return;
    if (!ready.load()) {
        ComPtr<ID3D12Device> device;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !Setup(device.Get())) return;
    }
    Book& b = book[slot];
    b.n = 0; b.cur = {}; b.tw = b.th = 0; b.tfmt = 0; b.trts = 0; b.tdepth = false; b.gfx = b.cs = 0;
    list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * PerSlot); b.n = 1;
}
// At the list's Close, before its slot is marked closed: the last step's end, and the stamps resolved in the list.
void Close(ID3D12GraphicsCommandList* list, uint32_t slot) {
    if (!ready.load() || !book) return;
    Book& b = book[slot];
    if (!b.n) return;
    Cut(list, slot, true);
    list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * PerSlot, b.n, readback.Get(), uint64_t(slot) * PerSlot * sizeof(uint64_t));
}
bool On(uint32_t slot) { return slot != UINT32_MAX && ready.load(std::memory_order_relaxed) && book && book[slot].n; }
void Targets(command_list* cl, uint32_t slot, resource_view rtv, uint32_t count, bool depth) {
    if (!On(slot)) return;
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native());
    Cut(list, slot, false);
    Book& b = book[slot];
    b.tw = b.th = 0; b.tfmt = 0; b.trts = uint8_t(count); b.tdepth = depth;
    if (count && rtv.handle) {
        device* dev = cl->get_device();
        const resource r = dev->get_resource_from_view(rtv);
        if (r.handle) { const resource_desc d = dev->get_resource_desc(r); if (d.type != resource_type::buffer) { b.tw = d.texture.width; b.th = d.texture.height; b.tfmt = uint16_t(d.texture.format); } }
    }
}
void Work(command_list* cl, uint32_t slot, bool compute, uint64_t groups) {
    if (!On(slot)) return;
    Book& b = book[slot];
    if (!Work(b.cur)) {
        b.cur.w = b.tw; b.cur.h = b.th; b.cur.fmt = b.tfmt; b.cur.rts = b.trts; b.cur.depth = b.tdepth;
        const Shader s = ShaderOf(compute ? b.cs : b.gfx);
        b.cur.shader = s.hash; b.cur.stage = s.stage ? s.stage : compute ? 'c' : 'p';
    }
    if (compute) { ++b.cur.dispatches; b.cur.groups += groups; } else ++b.cur.draws;
}
void Pipeline(command_list* cl, uint32_t slot, pipeline_stage stages, pipeline p) {
    if (!On(slot)) return;
    Book& b = book[slot];
    // D3D12's SetPipelineState comes with every stage set: what the pipeline is, its own shader says.
    const Shader s = ShaderOf(p.handle);
    const bool compute = s.stage ? s.stage == 'c' : (uint32_t(stages) & uint32_t(pipeline_stage::all_graphics)) == 0;
    if (compute) {
        if (p.handle != b.cs && b.cur.dispatches) Cut(reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()), slot, false);
        b.cs = p.handle;
    } else b.gfx = p.handle;
}
void Barrier(command_list* cl, uint32_t slot) {
    if (On(slot)) Cut(reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()), slot, false);
}
// The sums, by what a step is: its task, the targets, the kind of work and the shader.
struct Agg { double ms[2] = {}; uint32_t n[2] = {}; uint64_t draws = 0, dispatches = 0, groups = 0; uint32_t firstAt = UINT32_MAX; };
std::map<std::string, Agg> sums;
uint32_t stepsRead = 0, stepsBad = 0;
void Reset() { sums.clear(); stepsRead = stepsBad = 0; }
void Harvest(uint32_t slot, int task, int eye, const char* taskName) {
    if (!ready.load() || !book) return;
    Book& b = book[slot];
    if (b.n < 2) { b.n = 0; return; }
    void* fresh = nullptr; const SIZE_T at = SIZE_T(slot) * PerSlot * sizeof(uint64_t);
    D3D12_RANGE range{at, at + b.n * sizeof(uint64_t)}, none{0, 0};
    if (FAILED(readback->Map(0, &range, &fresh)) || !fresh) { b.n = 0; return; }
    const uint64_t* st = static_cast<const uint64_t*>(fresh) + size_t(slot) * PerSlot;
    for (uint32_t k = 0; k + 1 < b.n; ++k) {
        const Step& s = b.s[k];
        if (!st[k] || st[k + 1] < st[k] || double(st[k + 1] - st[k]) * msPerTick > 100.0) { ++stepsBad; continue; }
        char key[200];
        std::snprintf(key, sizeof key, "%-28.28s | %s %4ux%-4u fmt %3u%s%s | %cs %016llx", taskName, s.dispatches ? "compute" : "draw   ",
                      s.w, s.h, unsigned(s.fmt), s.rts > 1 ? " +MRT" : "    ", s.depth ? " +depth" : "       ", s.stage ? s.stage : '?', (unsigned long long)s.shader);
        Agg& a = sums[key];
        a.ms[eye] += double(st[k + 1] - st[k]) * msPerTick; ++a.n[eye];
        a.draws += s.draws; a.dispatches += s.dispatches; a.groups += s.groups; a.firstAt = std::min(a.firstAt, k);
        ++stepsRead;
    }
    readback->Unmap(0, &none);
    b.n = 0;
    (void)task;
}
void Report(uint32_t pairs) {
    char line[400];
    std::snprintf(line, sizeof line, "Frame task GPU steps: %u steps read, %u bad; %zu kinds; pipelines with a known shader %u, shaders written %u%s",
                  stepsRead, stepsBad, sums.size(), pipelinesSeen.load(), shadersDumped.load(), dump.load() ? " (logs\\shaders)" : "");
    Say(line);
    if (!pairs) return;
    std::vector<std::pair<double, const std::string*>> v;
    for (const auto& [k, a] : sums) v.emplace_back(a.ms[0] + a.ms[1], &k);
    std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    Say("Frame task GPU steps: ms a pair (left, right) | a step's count a pair | draws, dispatches (thread groups) a step | task | what | shader");
    int shown = 0;
    for (const auto& [ms, k] : v) {
        if (++shown > 70 || ms / pairs < 0.01) break;
        const Agg& a = sums[*k];
        const double steps = double(a.n[0] + a.n[1]);
        std::snprintf(line, sizeof line, "Frame task GPU steps: %6.3f (%5.3f, %5.3f) | %5.1f | %7.1f, %5.1f (%9.0f) | %s | first at step %u",
                      ms / pairs, a.ms[0] / pairs, a.ms[1] / pairs, steps / pairs, steps ? a.draws / steps : 0, steps ? a.dispatches / steps : 0,
                      steps ? double(a.groups) / steps : 0, k->c_str(), a.firstAt);
        Say(line);
    }
}
}  // namespace steps

bool Setup(ID3D12GraphicsCommandList* list) {
    if (ready.load()) return true;
    if (failed.load()) return false;
    std::lock_guard lock(setupMutex);
    if (ready.load()) return true;
    ComPtr<ID3D12Device> device;
    bool ok = SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device)));
    D3D12_QUERY_HEAP_DESC q{}; q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; q.Count = Slots * 2 + 2;
    if (ok) ok = SUCCEEDED(device->CreateQueryHeap(&q, IID_PPV_ARGS(&heap)));
    if (ok) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = (Slots * 2 + 2) * sizeof(uint64_t);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ok = SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    }
    void* mapped = nullptr;
    if (ok) ok = SUCCEEDED(readback->Map(0, nullptr, &mapped));
    if (ok) {   // the tick rate: a direct queue of our own, asked once
        ComPtr<ID3D12CommandQueue> queue; D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        UINT64 frequency = 0;
        ok = SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) && SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && frequency;
        if (ok) msPerTick = 1000.0 / double(frequency);
        if (ok) {   // self-test: two timestamps on our own queue, resolved to the readback buffer and waited for
            ComPtr<ID3D12CommandAllocator> alloc; ComPtr<ID3D12GraphicsCommandList> test; ComPtr<ID3D12Fence> fence;
            bool t = SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
                     SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&test))) &&
                     SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
            if (t) {
                test->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, Slots * 2);
                test->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, Slots * 2 + 1);
                test->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, Slots * 2, 2, readback.Get(), uint64_t(Slots) * 2 * sizeof(uint64_t));
                t = SUCCEEDED(test->Close());
            }
            if (t) { ID3D12CommandList* l[] = {test.Get()}; queue->ExecuteCommandLists(1, l); t = SUCCEEDED(queue->Signal(fence.Get(), 1)); }
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (t && ev && fence->GetCompletedValue() < 1 && SUCCEEDED(fence->SetEventOnCompletion(1, ev))) WaitForSingleObject(ev, 2000);
            if (ev) CloseHandle(ev);
            const uint64_t* s = static_cast<const uint64_t*>(mapped) + Slots * 2;
            char line[200]; std::snprintf(line, sizeof line, "Frame task GPU: self-test on our own queue: %s - timestamps %llu, %llu", t ? "ran" : "could not run",
                (unsigned long long)s[0], (unsigned long long)s[1]); Say(line);
        }
    }
    if (ok) {   // the list's Close: the end timestamp goes in just before it
        void** table = *reinterpret_cast<void***>(list);
        void* close = table[9];   // IUnknown 3, ID3D12Object 4, GetDevice, GetType, then Close
        const MH_STATUS created = MH_CreateHook(close, reinterpret_cast<void*>(+[](ID3D12GraphicsCommandList* self) -> HRESULT {
            if (active.load(std::memory_order_relaxed) || drain.load(std::memory_order_relaxed)) {
                nCloseCalls.fetch_add(1, std::memory_order_relaxed);
                uint32_t slot = UINT32_MAX;
                { std::lock_guard lock(listMutex); auto it = open.find(self); if (it != open.end()) { slot = it->second; open.erase(it); if (!closedTagged.emplace(self, slot).second) { ++nReclosed; closedTagged[self] = slot; } } }
                if (slot != UINT32_MAX) {
                    self->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
                    self->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, readback.Get(), uint64_t(slot) * 2 * sizeof(uint64_t));
                    steps::Close(self, slot);
                    info[slot].state.store(2, std::memory_order_release); nCloseMatched.fetch_add(1, std::memory_order_relaxed);
                }
            }
            return originalClose(self);
        }), reinterpret_cast<void**>(&originalClose));
        // (Already created means another hook of ours holds Close, [render] split_record: its trampoline is not
        // ours to call, and originalClose would stay empty - no times rather than a call through nothing.)
        ok = created == MH_OK && MH_EnableHook(close) == MH_OK;
        if (created == MH_ERROR_ALREADY_CREATED) Say("Frame task GPU: the list's Close is hooked already ([render] split_record on this session): set split_record = 0 and restart for task GPU times");
        closeHooked = ok;
    }
    if (!ok) { failed = true; Say("Frame task GPU: could not set up the GPU timestamps (query heap, readback or the list's Close hook): no task GPU times"); return false; }
    stamps = static_cast<const uint64_t*>(mapped);
    ready = true;
    char line[160]; std::snprintf(line, sizeof line, "Frame task GPU: timestamps ready (%u lists in flight, %.3f ns a tick)", Slots, msPerTick * 1e6); Say(line);
    return true;
}

// A list a render task resets, or first records into (the game may reset its lists on the draw thread before the
// tasks run): its start timestamp, once until it is closed. The thread's last tagged list is remembered, so the
// many draws after the first cost one compare.
thread_local ID3D12GraphicsCommandList* t_tagged = nullptr;
thread_local uint32_t t_slot = UINT32_MAX;   // t_tagged's slot, if it is timed (the steps inside it: steps::)
// The slot of the list being recorded, if it is timed (UINT32_MAX if not).
uint32_t Tag(command_list* cl, bool reset) {
    if (listTagging.load(std::memory_order_relaxed)) {   // Replay: which render tasks record in the list (once per list and task)
        const void* l = cl->get_native() ? reinterpret_cast<const void*>(cl->get_native()) : nullptr;
        const uint64_t bit = t_task >= 0 && t_task < OutsideTasks ? 1ull << t_task : 1ull << 63;
        if (l && (l != t_taskList || bit != t_taskBit)) { t_taskList = l; t_taskBit = bit; std::lock_guard lock(listTaskMutex); listTask[l] |= bit; }
    }
    if (!active.load(std::memory_order_relaxed) || failed.load()) return UINT32_MAX;
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native());
    if (!list) return UINT32_MAX;
    if (!reset && list == t_tagged) {   // the thread's last list: still open under the slot it had? (closed, or moved on: look again)
        if (t_slot == UINT32_MAX || (info[t_slot].list == list && info[t_slot].state.load(std::memory_order_acquire) == 1)) return t_slot;
    }
    t_tagged = list; t_slot = UINT32_MAX;
    if (!reset) { std::lock_guard lock(listMutex); if (const auto it = open.find(list); it != open.end()) return t_slot = it->second; }   // tagged already (by another thread's draw)
    nReset.fetch_add(1, std::memory_order_relaxed);
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) { nType.fetch_add(1); return UINT32_MAX; }
    if (!Setup(list)) return UINT32_MAX;
    int eye = eyeNow.load(std::memory_order_relaxed);
    int bucket = t_task >= 0 ? t_task : OutsideTasks;
    if (eye < 0) { nNoEye.fetch_add(1); eye = lastEye.load(std::memory_order_relaxed); bucket = BetweenPasses; }
    uint32_t slot = nextSlot.fetch_add(1) % Slots;
    uint32_t expected = 0;
    if (!info[slot].state.compare_exchange_strong(expected, 1)) { ++dropped; return UINT32_MAX; }   // still in flight: skip this list
    info[slot].pair = pairNow.load(); info[slot].task = int8_t(bucket); info[slot].eye = int8_t(eye); info[slot].queue.store(-1); info[slot].list = list;
    { std::lock_guard lock(listMutex); open[list] = slot; }
    list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2); nStart.fetch_add(1);
    steps::Begin(list, slot);
    return t_slot = slot;
}

// ReShade calls this BEFORE the list's Reset (reshade_events.hpp): a stamp written here lands in the old contents and
// is wiped. So the start stamp waits for the list's first command after it (Tag from the events below).
void OnReset(command_list* cl) {
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native());
    if (list == t_tagged) { t_tagged = nullptr; t_slot = UINT32_MAX; }
    if (list == t_taskList) t_taskList = nullptr;
    if (list == t_drawList) t_drawList = nullptr;
    if (listTagging.load(std::memory_order_relaxed)) { std::lock_guard lock(listTaskMutex); listTask.erase(list); listDraws.erase(list); }   // reused: not that task's any more
}
// --- What each pass carries over to the next ([debug] task_gpu; local, 2026-12-17) ---------------------------------
// For Replay (vr/stereo_replay.h): running the left pass's lists again for the right eye is safe for work that only
// draws, not for work whose results a later pass reads (a temporal history, a simulation's state). From the game's
// barriers, clears and copies: per pass and resource, which render task touched it first and how. A first touch that
// reads (a barrier into a read state, or read-and-write) a resource an earlier pass wrote is carried-over state; so is
// one left in a read state since an earlier pass that wrote it (it may be read with no barrier at all, then rewritten).
// Recording order across threads is not GPU order; within a pass the render tasks are ordered by their index.
namespace carry {
constexpr uint8_t R = 1, W = 2;
struct First { uint8_t kind = 0, all = 0; bool oldReadable = false; };   // kind: the first touch; all: every touch
struct ResInfo { int lastWritePass = -1; int lastWriter = -1; std::string desc; uint32_t passes = 0, written = 0; };
std::mutex mx;
int pass = 0;   // the eye pass now (SetEye counts them)
std::map<std::pair<uint64_t, int>, First> now;   // (resource, task) -> its first touch in this pass
std::unordered_map<uint64_t, ResInfo> infos;
std::map<std::string, uint32_t> found;          // what was seen -> passes
uint32_t passesSeen = 0;
int Order(int task) { return task < OutsideTasks ? task : task == OutsideTasks ? 50 : 60; }
bool Reads(resource_usage u) {
    return (uint32_t(u) & (uint32_t(resource_usage::shader_resource) | uint32_t(resource_usage::depth_stencil_read) |
            uint32_t(resource_usage::copy_source) | uint32_t(resource_usage::resolve_source) | uint32_t(resource_usage::indirect_argument) |
            uint32_t(resource_usage::constant_buffer) | uint32_t(resource_usage::vertex_buffer) | uint32_t(resource_usage::index_buffer))) != 0 &&
           !(uint32_t(u) & 0x80000000u);
}
bool Writes(resource_usage u) {
    return (uint32_t(u) & (uint32_t(resource_usage::render_target) | uint32_t(resource_usage::depth_stencil_write) |
            uint32_t(resource_usage::unordered_access) | uint32_t(resource_usage::copy_dest) | uint32_t(resource_usage::resolve_dest))) != 0 &&
           !(uint32_t(u) & 0x80000000u);
}
std::string Describe(device* dev, resource r) {
    const resource_desc d = dev->get_resource_desc(r);
    char s[96];
    if (d.type == resource_type::buffer) std::snprintf(s, sizeof s, "buffer %llu bytes", (unsigned long long)d.buffer.size);
    else std::snprintf(s, sizeof s, "texture %ux%u fmt %u%s", d.texture.width, d.texture.height, unsigned(d.texture.format),
                       d.texture.depth_or_layers > 1 ? " (layers)" : "");
    return s;
}
int CurrentTask() {
    if (t_task >= 0) return t_task;
    return eyeNow.load(std::memory_order_relaxed) >= 0 ? OutsideTasks : BetweenPasses;
}
// kind: R, W or R|W (a UAV, read and written); oldReadable: the state it came from was a read one.
void Touch(command_list* cl, resource r, uint8_t kind, bool oldReadable) {
    if (!active.load(std::memory_order_relaxed) || !r.handle) return;
    const int task = CurrentTask();
    std::lock_guard lock(mx);
    auto& f = now[{r.handle, task}];
    if (!f.kind) { f.kind = kind; f.oldReadable = oldReadable; }   // the first touch decides
    f.all |= kind;
    auto& info = infos[r.handle];
    if (info.desc.empty()) info.desc = Describe(cl->get_device(), r);
}
const char* Name(int task) { return task >= 0 && task < MaxTasks && names[task][0] ? names[task] : "?"; }
// The pass just drawn: what it found carried over, then what it wrote.
void EndPass() {
    std::lock_guard lock(mx);
    if (now.empty()) { ++pass; return; }
    ++passesSeen;
    // Per resource: the first task (by order) and its first touch, any writer, the last writer.
    struct Agg { int first = -1; First f; int lastWriter = -1; bool any = false, wrote = false; };
    std::unordered_map<uint64_t, Agg> by;
    for (const auto& [key, f] : now) {
        Agg& a = by[key.first];
        const int t = key.second;
        if (!a.any || Order(t) < Order(a.first)) { a.first = t; a.f = f; }
        a.any = true;
        if (f.all & W) { a.wrote = true; if (a.lastWriter < 0 || Order(t) > Order(a.lastWriter)) a.lastWriter = t; }
    }
    for (const auto& [res, a] : by) {
        ResInfo& info = infos[res];
        ++info.passes;
        if (info.lastWritePass >= 0 && info.lastWritePass < pass) {
            const char* how = (a.f.kind & R) && (a.f.kind & W) ? "read-written first (UAV)" : (a.f.kind & R) ? "read first" :
                              a.f.oldReadable ? "left readable, then rewritten" : nullptr;
            if (how) {
                char key[300];
                std::snprintf(key, sizeof key, "%s: first %s <- written by %s, %d pass(es) before (%s) | %s",
                              how, Name(a.first), Name(info.lastWriter), pass - info.lastWritePass,
                              pass - info.lastWritePass == 1 ? "the other eye" : pass - info.lastWritePass == 2 ? "this eye, last pair" : "older",
                              info.desc.c_str());
                ++found[key];
            }
        }
        if (a.wrote) { info.lastWritePass = pass; info.lastWriter = a.lastWriter; ++info.written; }
    }
    now.clear();
    ++pass;
}
void Reset() { std::lock_guard lock(mx); now.clear(); infos.clear(); found.clear(); pass = 0; passesSeen = 0; }
void Report() {
    std::lock_guard lock(mx);
    char line[400];
    std::snprintf(line, sizeof line, "Frame task state: %u eye passes; what a pass found from an earlier one (passes seen; the most first):", passesSeen);
    Say(line);
    std::vector<std::pair<uint32_t, std::string>> v;
    for (const auto& [k, n] : found) v.emplace_back(n, k);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    int shown = 0;
    for (const auto& [n, k] : v) {
        if (n * 10 < passesSeen) continue;   // under one pass in ten: noise (loading, a menu)
        if (++shown > 60) break;
        std::snprintf(line, sizeof line, "Frame task state: %5u  %s", n, k.c_str());
        Say(line);
    }
    std::snprintf(line, sizeof line, "Frame task state: %d kind(s) shown, %zu found in all, %zu resources touched", shown, v.size(), infos.size());
    Say(line);
}
}  // namespace carry

void OnDestroy(device*, resource r) {
    if (!listTagging.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(listTaskMutex);
    keepRes.erase(r.handle);
}
void OnBarrier(command_list* cl, uint32_t count, const resource* rs, const resource_usage* olds, const resource_usage* news) {
    steps::Barrier(cl, Tag(cl, false));
    if (listTagging.load(std::memory_order_relaxed)) {
        const bool keepTask = t_task >= 0 && t_task < OutsideTasks && names[t_task][0];
        std::lock_guard lock(listTaskMutex);
        bool mine = false;
        if (keepTask) for (const auto& n : keepNames) if (n == names[t_task]) { mine = true; break; }
        for (uint32_t i = 0; i < count; ++i) {
            if (!rs[i].handle) continue;
            auto it = keepRes.find(rs[i].handle);
            if (it != keepRes.end()) it->second = D3dState(news[i]);
            else if (mine && (uint32_t(news[i]) & uint32_t(resource_usage::unordered_access)) && !(uint32_t(news[i]) & 0x80000000u))
                keepRes.emplace(rs[i].handle, D3dState(news[i]));
        }
    }
    if (!active.load(std::memory_order_relaxed)) return;
    for (uint32_t i = 0; i < count; ++i) {
        const resource_usage o = olds[i], n = news[i];
        const bool uav = (uint32_t(n) & uint32_t(resource_usage::unordered_access)) != 0;
        const uint8_t kind = uav ? uint8_t(carry::R | carry::W) : carry::Writes(n) ? carry::W : carry::Reads(n) ? carry::R : 0;
        if (kind) carry::Touch(cl, rs[i], kind, carry::Reads(o) && !carry::Writes(o));
    }
}
void OnTargets(command_list* cl, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    steps::Targets(cl, Tag(cl, false), count && rtvs ? rtvs[0] : resource_view{0}, count, dsv.handle != 0);
}
bool OnClearDepth(command_list* cl, resource_view v, const float*, const uint8_t*, uint32_t rects, const rect*) {
    Tag(cl, false);
    if (active.load(std::memory_order_relaxed) && !rects) carry::Touch(cl, cl->get_device()->get_resource_from_view(v), carry::W, false);
    return false;
}
bool OnClearColor(command_list* cl, resource_view v, const float*, uint32_t rects, const rect*) {
    Tag(cl, false);
    if (active.load(std::memory_order_relaxed) && !rects) carry::Touch(cl, cl->get_device()->get_resource_from_view(v), carry::W, false);
    return false;
}
bool OnCopy(command_list* cl, resource src, resource dst) {
    Tag(cl, false);
    if (active.load(std::memory_order_relaxed)) { carry::Touch(cl, src, carry::R, false); carry::Touch(cl, dst, carry::W, false); }
    return false;
}
void OnExecute(command_queue* q, command_list* cl) {
    if (!active.load(std::memory_order_relaxed) && !drain.load(std::memory_order_relaxed)) return;
    nExecAll.fetch_add(1, std::memory_order_relaxed);
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native());
    uint32_t slot = UINT32_MAX;
    { std::lock_guard lock(listMutex); auto it = closedTagged.find(list); if (it != closedTagged.end()) { slot = it->second; closedTagged.erase(it); } }
    if (slot == UINT32_MAX) return;
    ++nExecTagged;
    const uint32_t t = uint32_t(reinterpret_cast<ID3D12CommandQueue*>(q->get_native())->GetDesc().Type);
    ++nExecQ[t < 4 ? t : 3];
    info[slot].queue.store(int8_t(t), std::memory_order_relaxed);
}
void OnPipeline(command_list* cl, pipeline_stage stages, pipeline p) { steps::Pipeline(cl, Tag(cl, false), stages, p); }
bool OnBeginPass(command_list* cl, uint32_t count, const render_pass_render_target_desc* rts, const render_pass_depth_stencil_desc* ds, render_pass_flags) {
    steps::Targets(cl, Tag(cl, false), count && rts ? rts[0].view : resource_view{0}, count, ds && ds->view.handle);
    return false;
}
bool OnDraw(command_list* cl, uint32_t, uint32_t, uint32_t, uint32_t) { steps::Work(cl, Tag(cl, false), false, 0); MarkDraw(cl); return false; }
bool OnDrawIndexed(command_list* cl, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) { steps::Work(cl, Tag(cl, false), false, 0); MarkDraw(cl); return false; }
bool OnIndirect(command_list* cl, indirect_command type, resource, uint64_t, uint32_t, uint32_t) {
    steps::Work(cl, Tag(cl, false), type == indirect_command::dispatch, 0);
    if (type != indirect_command::dispatch) MarkDraw(cl);   // unknown (ExecuteIndirect's) counts as a draw: kept
    return false;
}
bool OnDispatch(command_list* cl, uint32_t x, uint32_t y, uint32_t z) { steps::Work(cl, Tag(cl, false), true, uint64_t(x) * y * z); return false; }

void Harvest(bool all) {
    if (!ready.load()) return;
    const uint32_t now = pairNow.load();
    void* fresh = nullptr; D3D12_RANGE whole{0, SIZE_T(Slots) * 2 * sizeof(uint64_t)}, none{0, 0};
    if (FAILED(readback->Map(0, &whole, &fresh)) || !fresh) return;   // re-mapped each read: the CPU sees what the GPU wrote
    const uint64_t* stamps = static_cast<const uint64_t*>(fresh);
    struct Unmap { ID3D12Resource* r; D3D12_RANGE* n; ~Unmap() { r->Unmap(0, n); } } unmap{readback.Get(), &none};
    for (uint32_t s = 0; s < Slots; ++s) {
        SlotInfo& i = info[s];
        const uint32_t st = i.state.load(std::memory_order_acquire);
        if (!st || (!all && now - i.pair < Lag)) continue;
        if (st == 2 && i.task >= 0 && i.task < MaxTasks && (i.eye == 0 || i.eye == 1)) {
            const uint64_t a = stamps[s * 2], b = stamps[s * 2 + 1];
            if (a && b > a && double(b - a) * msPerTick < 200.0) {
                sumMs[i.eye][i.task] += double(b - a) * msPerTick; ++lists[i.eye][i.task]; ++nOk;
                const int q = i.queue.load(std::memory_order_relaxed);
                if (q == 0 || q == 2) spans[q].emplace_back(a, b);
                steps::Harvest(s, i.task, i.eye, names[i.task][0] ? names[i.task] : "?");
            }
            else if (!a || !b) { ++nZero; if (!a) ++nZeroA; if (!b) ++nZeroB; } else ++nBad;
        }
        if (st == 1 && now - i.pair > 4 * Lag) ++nStale;
        if (st == 2 || now - i.pair > 4 * Lag) i.state.store(0, std::memory_order_release);   // read, or never closed
    }
}

void Report() {
    char line[300];
    std::snprintf(line, sizeof line, "Frame task GPU: %u pairs; GPU ms a pair from the start to the end of each task's lists (spans on other queues overlap); %u lists not timed (ring full)",
                  pairsCaptured, dropped.load());
    Say(line);
    std::snprintf(line, sizeof line, "Frame task GPU: lists reset in a task %u (copy/bundle %u, between passes %u), timed %u; Close calls %u, matched %u; read %u ok, %u zero, %u bad, %u never closed",
                  nReset.load(), nType.load(), nNoEye.load(), nStart.load(), nCloseCalls.load(), nCloseMatched.load(), nOk.load(), nZero.load(), nBad.load(), nStale.load());
    Say(line);
    std::snprintf(line, sizeof line, "Frame task GPU: lists submitted %u, of them timed %u (direct %u, bundle %u, compute %u, copy %u); timed lists closed twice before a submit %u; zero start %u, zero end %u; still unsubmitted %zu",
                  nExecAll.load(), nExecTagged.load(), nExecQ[0].load(), nExecQ[1].load(), nExecQ[2].load(), nExecQ[3].load(), nReclosed.load(), nZeroA.load(), nZeroB.load(), closedTagged.size());
    Say(line);
    std::vector<int> order;
    for (int t = 0; t < MaxTasks; ++t) if (lists[0][t] || lists[1][t]) order.push_back(t);
    std::sort(order.begin(), order.end(), [](int a, int b) { return sumMs[0][a] + sumMs[1][a] > sumMs[0][b] + sumMs[1][b]; });
    double total[2] = {};
    for (int t : order) {
        const double l = pairsCaptured ? sumMs[0][t] / pairsCaptured : 0, r = pairsCaptured ? sumMs[1][t] / pairsCaptured : 0;
        total[0] += l; total[1] += r;
        std::snprintf(line, sizeof line, "Frame task GPU: %-44s left %6.3f ms (%4.1f lists)  right %6.3f ms (%4.1f lists)  left-right %+6.3f",
                      names[t][0] ? names[t] : ("task " + std::to_string(t)).c_str(), l, pairsCaptured ? double(lists[0][t]) / pairsCaptured : 0,
                      r, pairsCaptured ? double(lists[1][t]) / pairsCaptured : 0, l - r);
        Say(line);
    }
    std::snprintf(line, sizeof line, "Frame task GPU: sum of the spans: left %.3f ms, right %.3f ms a pair", total[0], total[1]);
    Say(line);
    // How busy the GPU was with the game's lists: the union of the spans on each queue, against the time from the first
    // span's start to the last one's end. What is not covered is the GPU idle, or busy with work the game did not
    // submit through its own queues (this mod's compositor copies, SteamVR, the headset's video encoder).
    uint64_t first = UINT64_MAX, last = 0; double busy[3] = {};
    std::vector<std::pair<uint64_t, uint64_t>> all;
    for (int q : {0, 2}) {
        auto& v = spans[q];
        std::sort(v.begin(), v.end());
        uint64_t s = 0, e = 0;
        for (const auto& p : v) {
            if (p.first > e) { if (e) busy[q] += double(e - s) * msPerTick; s = p.first; e = p.second; } else if (p.second > e) e = p.second;
            first = std::min(first, p.first); last = std::max(last, p.second);
        }
        if (e) busy[q] += double(e - s) * msPerTick;
        all.insert(all.end(), v.begin(), v.end());
    }
    std::sort(all.begin(), all.end());
    double either = 0; { uint64_t s = 0, e = 0; for (const auto& p : all) { if (p.first > e) { if (e) either += double(e - s) * msPerTick; s = p.first; e = p.second; } else if (p.second > e) e = p.second; } if (e) either += double(e - s) * msPerTick; }
    if (last > first && pairsCaptured) {
        const double wall = double(last - first) * msPerTick, perPair = wall / pairsCaptured;
        std::snprintf(line, sizeof line, "Frame task GPU: busy with the game's lists: direct queue %.2f ms a pair, compute %.2f, either %.2f, of %.2f ms a pair (%.0f%%); the rest (%.2f ms) the GPU was idle or on work outside the game's queues",
                      busy[0] / pairsCaptured, busy[2] / pairsCaptured, either / pairsCaptured, perPair, 100.0 * either / wall, perPair - either / pairsCaptured);
        Say(line);
    }
    // The gaps on the direct queue, by size: many small ones are the GPU waiting on the CPU between lists; one large
    // one a pair is a wait for something else (the CPU's frame, the headset).
    {
        auto& v = spans[0];
        uint64_t e = 0; double gapMs[5] = {}; uint32_t gapN[5] = {};
        const double edges[4] = {0.05, 0.5, 2.0, 5.0};
        for (const auto& p : v) {
            if (e && p.first > e) {
                const double g = double(p.first - e) * msPerTick; int k = 0; while (k < 4 && g >= edges[k]) ++k;
                gapMs[k] += g; ++gapN[k];
            }
            e = std::max(e, p.second);
        }
        const double n = pairsCaptured ? double(pairsCaptured) : 1.0;
        std::snprintf(line, sizeof line, "Frame task GPU: direct-queue gaps a pair (count, ms): <0.05 ms %.1f/%.2f | 0.05-0.5 %.1f/%.2f | 0.5-2 %.1f/%.2f | 2-5 %.1f/%.2f | >5 %.1f/%.2f",
                      gapN[0] / n, gapMs[0] / n, gapN[1] / n, gapMs[1] / n, gapN[2] / n, gapMs[2] / n, gapN[3] / n, gapMs[3] / n, gapN[4] / n, gapMs[4] / n);
        Say(line);
    }
}
std::once_flag registered;
}  // namespace

void Register(void (*log)(const char*)) {
    logger = log;
    Say("Frame local build: " __DATE__ " " __TIME__ " (matched with other builds by [d2rl] match, vr/pcvr_netmatch.toml)");
    std::call_once(registered, [] {
        reshade::register_event<reshade::addon_event::reset_command_list>(&OnReset);
        reshade::register_event<reshade::addon_event::execute_command_list>(&OnExecute);
        reshade::register_event<reshade::addon_event::bind_pipeline>(&OnPipeline);
        reshade::register_event<reshade::addon_event::begin_render_pass>(&OnBeginPass);
        reshade::register_event<reshade::addon_event::draw>(&OnDraw);
        reshade::register_event<reshade::addon_event::draw_indexed>(&OnDrawIndexed);
        reshade::register_event<reshade::addon_event::dispatch>(&OnDispatch);
        reshade::register_event<reshade::addon_event::destroy_resource>(&OnDestroy);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(&OnIndirect);
        reshade::register_event<reshade::addon_event::barrier>(&OnBarrier);
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&OnTargets);
        reshade::register_event<reshade::addon_event::clear_depth_stencil_view>(&OnClearDepth);
        reshade::register_event<reshade::addon_event::clear_render_target_view>(&OnClearColor);
        reshade::register_event<reshade::addon_event::copy_resource>(&OnCopy);
        reshade::register_event<reshade::addon_event::init_pipeline>(&steps::OnInitPipeline);
    });
    // The settings may have been read before there was a log to say so.
    if (steps::wanted.load()) Say(steps::dump.load() ? "Frame task GPU steps: on ([debug] task_gpu_steps=1), shaders to logs\\shaders" : "Frame task GPU steps: on ([debug] task_gpu_steps=1)");
}
void Request(unsigned request, unsigned pairs) {
    static unsigned last = 0;
    if (request == last) return;
    last = request;
    if (!request) { active = false; return; }
    std::memset(sumMs, 0, sizeof sumMs); std::memset(lists, 0, sizeof lists);
    for (auto& v : spans) v.clear();
    carry::Reset(); steps::Reset();
    std::strcpy(names[OutsideTasks], "(eye pass, outside the render tasks)");
    std::strcpy(names[BetweenPasses], "(outside the eye passes, after this eye)");
    pairsCaptured = 0; dropped = 0; remaining = pairs ? pairs : 360; drain = 0;
    for (auto* c : {&nReset, &nNoEye, &nType, &nStart, &nCloseCalls, &nCloseMatched, &nOk, &nZero, &nBad, &nStale, &nExecAll, &nExecTagged, &nExecQ[0], &nExecQ[1], &nExecQ[2], &nExecQ[3], &nZeroA, &nZeroB, &nReclosed}) c->store(0);
    active = true;
    char line[160]; std::snprintf(line, sizeof line, "Frame task GPU: capture of %u pairs asked ([debug] task_gpu=%u); the render task hooks must be in ([debug] draw_sampler)", remaining, request);
    Say(line);
}
void SetSteps(bool on, bool dumpShaders) {
    if (steps::wanted.exchange(on) != on) Say(on ? "Frame task GPU steps: on ([debug] task_gpu_steps=1) - each capture also times the steps inside the lists" : "Frame task GPU steps: off");
    if (steps::dump.exchange(dumpShaders) != dumpShaders && dumpShaders) Say("Frame task GPU steps: shaders the game makes from now on are written to logs\\shaders ([debug] shader_dump=1)");
}
bool Active() noexcept { return active.load(std::memory_order_relaxed) || listTagging.load(std::memory_order_relaxed) || trackTasks.load(std::memory_order_relaxed); }
void TrackTasks() noexcept { trackTasks = true; }
const char* CurrentTaskName() noexcept { return t_task >= 0 && t_task < OutsideTasks && names[t_task][0] ? names[t_task] : nullptr; }
void TaskEnter(uint8_t index, uint64_t namePointer) noexcept {
    if (index >= OutsideTasks) { t_task = -1; return; }
    t_task = index; t_tagged = nullptr; t_taskList = nullptr;
    t_taskBit = 0;
    if (!names[index][0] && namePointer > 0x10000) {
        char buffer[64] = {};
        if (framevr::ReadMemory(buffer, reinterpret_cast<const void*>(uintptr_t(namePointer)), sizeof buffer - 1)) {
            buffer[63] = 0;
            for (char& c : buffer) if (c && (c < 0x20 || c > 0x7e)) c = '?';
            std::memcpy(names[index], buffer, sizeof buffer);
        }
    }
}
void TaskLeave() noexcept { t_task = -1; t_tagged = nullptr; t_taskList = nullptr; t_taskBit = 0; }
void SetEye(int eye) noexcept {
    if (eye >= 0) { lastEye.store(eye, std::memory_order_relaxed); if (active.load(std::memory_order_relaxed)) carry::EndPass(); }
    eyeNow.store(eye, std::memory_order_relaxed);
}
void EndPair() noexcept {
    pairNow.fetch_add(1);
    if (active.load()) {
        Harvest(false);
        if (ready.load()) ++pairsCaptured;
        if (ready.load() && remaining && !--remaining) { active = false; drain = Lag + 2; }
    } else if (drain) {
        Harvest(false);
        if (!--drain) { Harvest(true); Report(); if (steps::wanted.load()) steps::Report(pairsCaptured); carry::Report(); }
    }
}

void KeepStateOf(const char* keep) {
    std::lock_guard lock(listTaskMutex);
    keepNames.clear();
    std::string s = keep ? keep : "";
    for (size_t at = 0; at <= s.size();) {
        size_t bar = s.find('|', at); if (bar == std::string::npos) bar = s.size();
        std::string name = s.substr(at, bar - at);
        while (!name.empty() && name.front() == ' ') name.erase(name.begin());
        while (!name.empty() && name.back() == ' ') name.pop_back();
        if (!name.empty()) keepNames.push_back(name);
        at = bar + 1;
    }
    std::string all;
    for (const auto& n : keepNames) all += (all.empty() ? "" : ", ") + n;
    char line[400]; std::snprintf(line, sizeof line, "Frame replay: state kept across the right eye's replay (saved before, put back after) for: %s", all.empty() ? "none" : all.c_str());
    Say(line);
}
void KeptState(std::vector<std::pair<void*, uint32_t>>& out, bool addRef) {
    out.clear();
    std::lock_guard lock(listTaskMutex);
    for (const auto& [h, st] : keepRes) {
        auto* r = reinterpret_cast<IUnknown*>(uintptr_t(h));
        if (addRef) r->AddRef();
        out.emplace_back(r, st);
    }
}
void EnableListTasks(const char* skip) {
    {
        std::lock_guard lock(listTaskMutex);
        skipNames.clear();
        std::string s = skip ? skip : "";
        for (size_t at = 0; at <= s.size();) {
            size_t bar = s.find('|', at); if (bar == std::string::npos) bar = s.size();
            std::string name = s.substr(at, bar - at);
            while (!name.empty() && name.front() == ' ') name.erase(name.begin());
            while (!name.empty() && name.back() == ' ') name.pop_back();
            if (!name.empty()) skipNames.push_back(name);
            at = bar + 1;
        }
    }
    listTagging = true;
    std::string all;
    for (const auto& n : skipNames) all += (all.empty() ? "" : ", ") + n;
    char line[300]; std::snprintf(line, sizeof line, "Frame replay: render tasks left out of the right eye's replay: %s", all.empty() ? "none" : all.c_str());
    Say(line);
}
bool ReplaySkips(const void* list) noexcept {
    if (!listTagging.load(std::memory_order_relaxed) || !list) return false;
    std::lock_guard lock(listTaskMutex);
    if (skipNames.empty()) return false;
    // Only a list ALL of whose commands came from skipped tasks: one that also draws for the eye must run.
    const auto it = listTask.find(list);
    if (it == listTask.end() || !it->second || (it->second >> 63)) return false;
    int first = -1;
    for (int t = 0; t < OutsideTasks; ++t) {
        if (!(it->second >> t & 1)) continue;
        bool skip = false;
        for (const auto& n : skipNames) if (names[t][0] && n == names[t]) { skip = true; break; }
        if (!skip) return false;
        if (first < 0) first = t;
    }
    // A list that draws is run again whatever its task: a draw may land in the eye's picture, and the right eye
    // must never lack what the left has. Only compute and copies (a simulation's steps) are left out.
    const bool draws = listDraws.count(list) != 0;
    auto& seen = skipSeen[first >= 0 ? names[first] : "?"];
    const uint32_t before = seen.first + seen.second;
    (draws ? seen.second : seen.first)++;
    if (before < 4 || before == 600) {
        char line[300];
        std::snprintf(line, sizeof line, "Frame replay: %s - %u list(s) left out of the right eye, %u run again (they draw)",
                      first >= 0 ? names[first] : "?", seen.first, seen.second);
        Say(line);
    }
    return !draws;
}

}  // namespace taskgpu
