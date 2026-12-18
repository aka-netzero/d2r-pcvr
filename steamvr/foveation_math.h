#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace framevr {
// A bounded immutable bank avoids texture creation/uploads on gaze motion.
// Quantization error is at most half a cell on each axis. Expand the protected
// ellipse by that diagonal in its normalized coordinates (UV distance * 2).
constexpr int GazeGrid=9,GazeMaskCount=GazeGrid*GazeGrid;
constexpr float GazeQuantizationMargin=1.414213563f/(GazeGrid-1);
inline int GazeCell(float x,float y) {
    const auto cell=[](float v){return int(std::round(std::clamp(v,0.f,1.f)*(GazeGrid-1)));};
    return cell(y)*GazeGrid+cell(x);
}
inline float GazeGridCoordinate(int cell){return float(cell)/(GazeGrid-1);}
// Keep every tile touching the protected ellipse at 1x1. Coordinates include
// viewport offsets and asymmetric eye frusta; areas outside the viewport stay
// full quality. The conservative pilot uses only universally supported 2x2;
// D3D12_SHADING_RATE_4X4 (10) requires AdditionalShadingRatesSupported.
constexpr uint8_t Rate2x2=5,Rate4x4=10;
inline uint8_t FixedRate(uint32_t x,uint32_t y,uint32_t tile,float vx,float vy,
                         float vw,float vh,float cx,float cy,float radius,uint8_t coarse=Rate2x2) {
    if(!tile||vw<=0||vh<=0||!std::isfinite(radius))return 0;
    const float left=float(x*tile),top=float(y*tile);
    if(left>=vx+vw||top>=vy+vh||left+tile<=vx||top+tile<=vy)return 0;
    const float centerX=vx+vw*cx,centerY=vy+vh*cy;
    const float dx=std::max({left-centerX,centerX-(left+tile),0.f})/(vw*.5f);
    const float dy=std::max({top-centerY,centerY-(top+tile),0.f})/(vh*.5f);
    return dx*dx+dy*dy<=radius*radius?0:coarse;
}
// Local (2026-12-18), [render] unseen_rate: the part of an eye's picture the headset never shows. With
// symmetric_projection each eye is drawn for a centred frustum that encloses both eyes' recommended ones, so a
// band on one side and one at the top or bottom of every eye's picture is drawn and never seen (about 27% on a
// Steam Frame). Visible: the recommended frustum in the drawn viewport's UV (0..1, y down), widened by `margin`
// (tangent units) for SteamVR's reprojection. A tile wholly outside it is unseen.
struct Visible {float x0=0,y0=0,x1=1,y1=1;};
// Drawn and recommended frusta as tangents (left, right, down, up; left and down negative).
inline Visible VisibleOf(float l,float r,float d,float u,float rl,float rr,float rd,float ru,float margin) {
    if(!(r>l)||!(u>d)||!std::isfinite(l+r+d+u+rl+rr+rd+ru+margin))return {};
    const auto x=[&](float t){return std::clamp((t-l)/(r-l),0.f,1.f);};
    const auto y=[&](float t){return std::clamp((u-t)/(u-d),0.f,1.f);};
    return {x(rl-margin),y(ru+margin),x(rr+margin),y(rd-margin)};
}
inline bool Unseen(uint32_t x,uint32_t y,uint32_t tile,float vx,float vy,float vw,float vh,const Visible& v) {
    if(!tile||vw<=0||vh<=0)return false;
    const float left=(float(x*tile)-vx)/vw,right=(float(x*tile+tile)-vx)/vw;
    const float top=(float(y*tile)-vy)/vh,bottom=(float(y*tile+tile)-vy)/vh;
    if(right<=0||left>=1||bottom<=0||top>=1)return false;   // outside the viewport: nothing is drawn there
    return right<=v.x0||left>=v.x1||bottom<=v.y0||top>=v.y1;
}
// VR Settings strength levels: Low, Medium, High, Maximum. Medium matches the
// original foveation_inner / gaze_foveation_inner defaults at 2x2. A peripheral
// rate of 4 falls back to 2x2 on devices without additional shading rates.
struct FoveationPreset {float fixedRadius,gazeRadius;int peripheralRate;};
constexpr int FoveationStrengthCount=4,DefaultFoveationStrength=1;
inline FoveationPreset FoveationStrengthPreset(int level) {
    constexpr FoveationPreset presets[FoveationStrengthCount]={{.70f,.45f,2},{.55f,.35f,2},{.55f,.35f,4},{.35f,.30f,4}};
    return presets[level>=0&&level<FoveationStrengthCount?level:DefaultFoveationStrength];
}
}
