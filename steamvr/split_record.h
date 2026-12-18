// [render] split_record - the game's longest command lists recorded on several threads at once (local, 2026-12-18).
//
// The draw sampler shows the Depth and Forward passes each taking 3+ ms of one worker thread an eye, about half of it
// inside the GPU driver turning each D3D12 call into GPU commands, while the draw thread waits for them and the other
// cores idle. Here the calls the game makes on such a list are not sent to the driver as they come: they are kept
// (cheap: a copy of the arguments), and when the game closes the list they are cut into pieces at draw boundaries and
// sent to the driver on several threads at once - the first piece into the game's own list, the others into lists of
// ours, each opened with the whole state (root signature and arguments, pipeline, targets, viewports, buffers) the
// calls before it had set. The queue runs the game's list followed by ours, so the GPU does the same work in the same
// order. Which lists: those reset inside the render tasks named by [render] split_record_tasks.
//
// Safe by construction: a call this does not keep (a render pass, a query, a bundle...) on a kept list first sends
// everything kept so far to the game's list in order, and the list goes on the old way. Descriptor handles read at
// call time (render targets, clears) are copied when the call is kept, so a slot the game reuses later cannot change
// what is drawn.
#pragma once
#include <cstdint>

struct ID3D12GraphicsCommandList;
struct ID3D12CommandQueue;

namespace splitrec {
// From the ini: on/off, the pieces a list is cut into (2-8), the render task names split by '|'.
void Configure(bool on, int pieces, const char* tasks, void (*log)(const char*));
// ReShade's events (registered by Register); the hooks go in at the first list reset after Configure(on).
void Register();
namespace test {   // split_record_test.cpp: on its own device, without ReShade
bool Install(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue);
void ForceKeep(bool on);
uint32_t Splits();
uint32_t Flushed();
}  // namespace test
}  // namespace splitrec
