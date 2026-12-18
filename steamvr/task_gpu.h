// [debug] task_gpu - the GPU time of each of the game's render tasks, per eye (local addition, 2026-12-15).
//
// The draw sampler (draw_sampler.h) times the render tasks on the CPU: how long a worker took to record them.
// When the GPU is what limits the frame rate, the number that matters is how long the GPU spends on what each
// task recorded. This puts a timestamp at the start of every direct or compute command list a render task resets,
// and another just before the list is closed, resolves both into a readback buffer in the same list, and adds the
// difference up per task and eye. A list's span is from when the GPU starts it to when it ends it: work on another
// queue running at the same time is in both spans, so the per-task times can add up to more than the pass.
//
// The render task hooks (vr/render_task_hooks.cpp) say which task a thread is in; they go in with the draw sampler
// ([debug] draw_sampler), so a capture wants both.
#pragma once
#include <vector>
#include <utility>
#include <cstdint>

namespace taskgpu {

// Once, with the other ReShade events (transport.cpp).
void Register(void (*log)(const char*));
// [debug] task_gpu: a number other than 0 and other than the last one starts one capture of `pairs` pairs.
void Request(unsigned request, unsigned pairs);
// Local (2026-12-18): [debug] task_gpu_steps - a capture also times the steps inside each list (targets, barriers,
// compute shaders; task_gpu.cpp steps::); [debug] shader_dump - each shader the game makes, to logs\shaders.
void SetSteps(bool on, bool dumpShaders);
// Local (2026-12-18): [debug] clock_probe - D2R.exe's clock reads inside the eye passes, logged by call site every 10 s.
void ConfigureClockProbe(bool on);
// From the render task hooks, around a task's run, on the thread that runs it.
bool Active() noexcept;
void TaskEnter(uint8_t index, uint64_t namePointer) noexcept;
void TaskLeave() noexcept;
// From the eye passes (vr/vrcam.cpp): -1 between passes.
void SetEye(int eye) noexcept;
// Once a pair, after the right eye: collects what the GPU finished a few pairs ago; reports at the end.
void EndPair() noexcept;
// Local (2026-12-18): the mod's own lists on the game's queue, in the same capture. kind: 0 eye copy + overlays,
// 1 interface copy, 2 map copy, 3 panel uploads. ModBegin after the list's Reset (UINT32_MAX: not timed), ModEnd
// before its Close, ModSubmitted after ExecuteCommandLists. FrameMark: 4 xrWaitFrame called, 5 returned, 6 xrEndFrame.
uint32_t ModBegin(void* list, int kind, int eye) noexcept;
void ModEnd(void* list, uint32_t slot) noexcept;
void ModSubmitted(uint32_t slot) noexcept;
void FrameMark(int kind) noexcept;

}  // namespace taskgpu

namespace taskgpu {
// Local (2026-12-17), for Replay: which render task recorded each command list, kept while Replay is on, so the right
// eye's replay can leave out the tasks that step a simulation ([stereo] replay_skip, task names split by '|').
// The render task hooks must be in for the names (vr/render_task_hooks.cpp).
void EnableListTasks(const char* skipNames);
bool ReplaySkips(const void* list) noexcept;
// [stereo] replay_keep_state: the resources these tasks write by UAV (their simulation state) and the state each was
// left in; Replay saves them before the right eye's replay and puts them back after, so the state steps once a pair.
void KeepStateOf(const char* names);
// Local (2026-12-18), for split_record: the render task this thread is running (its name), or null. TrackTasks makes the
// render task hooks report each task's start and end without timing anything.
void TrackTasks() noexcept;
const char* CurrentTaskName() noexcept;
void KeptState(std::vector<std::pair<void*, uint32_t>>& out, bool addRef);   // pointers are ID3D12Resource*
}  // namespace taskgpu
