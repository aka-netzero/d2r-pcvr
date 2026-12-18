#pragma once
#include <cstdint>
struct ID3D12Device;
struct ID3D12CommandQueue;
namespace reshade::api {struct command_list;}
namespace framevr::foveation {
void Register(void (*log)(const char*));
void Initialize(ID3D12Device*,ID3D12CommandQueue*,uint32_t width,uint32_t height);
// peripheralRate is 2 (2x2) or 4 (4x4 where the device supports additional rates).
void Configure(bool enabled,float innerRadius,float gazeRadius=.35f,int peripheralRate=2);
void BeginEye(int eye,float centerX,float centerY,bool gazeDriven=false);
// Local (2026-12-18), [render] unseen_rate: what of each eye's viewport the headset shows (foveation_math.h Visible);
// the rest is shaded at the coarsest rate in every pass that draws an eye-sized picture, not only the world's.
void ConfigureUnseen(bool on);
void SetVisible(int eye,float x0,float y0,float x1,float y1);
void EndWorld();
void Suspend(reshade::api::command_list*);
void StopUploads();
void Shutdown();
bool Available();
// Draws into a full-size colour + depth target pair during eye rendering,
// by the first reason they stayed at full quality.
enum Coverage {Covered,TargetMismatch,UnknownPipeline,NoPixelShader,NoDepthTest,Blended,Multisample,ViewportOther,CoverageCount};
struct Stats {uint32_t shadedDraws=0,fullDraws=0;uint32_t world[CoverageCount]{};uint32_t unseenOnly=0;};   // unseenOnly: draws shaded coarsely only where unseen
Stats TakeStats();
// False while foveation is off: its draw callbacks return early and count nothing.
bool Counting();
}
