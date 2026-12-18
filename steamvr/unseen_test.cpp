// [render] unseen_rate (foveation_math.h Visible, Unseen): with the Steam Frame's own recommended frusta.
#include "foveation_math.h"
#include "frame_math.h"
#include <cassert>
#include <cmath>
#include <cstdio>
using namespace framevr;

int main() {
    // The Frame's recommended FOVs (angles, radians; math_test.cpp), and the centred frustum drawn for both.
    const math::Fov rec[2]={{-1.03112f,.88023f,-1.04476f,.86625f},{-.87830f,1.03239f,-1.03608f,.87384f}};
    const auto drawn=math::EnclosingSymmetricFov(rec[0],rec[1]);
    const auto t=[](float a){return std::tan(a);};
    const float l=t(drawn.left),r=t(drawn.right),d=t(drawn.down),u=t(drawn.up);
    constexpr uint32_t W=2560,H=2560,Tile=16;
    for(int e=0;e<2;++e) {
        const auto& f=rec[e];
        const Visible none=VisibleOf(l,r,d,u,t(f.left),t(f.right),t(f.down),t(f.up),0.f);
        const Visible v=VisibleOf(l,r,d,u,t(f.left),t(f.right),t(f.down),t(f.up),.04f);
        // The margin only ever widens what counts as seen.
        assert(v.x0<=none.x0&&v.x1>=none.x1&&v.y0<=none.y0&&v.y1>=none.y1);
        // The left eye sees to its far left, the right eye to its far right; both lose the top band.
        if(e==0)assert(none.x0<.01f&&none.x1<.95f);else assert(none.x0>.05f&&none.x1>.99f);
        assert(none.y0>.05f&&none.y1>.99f);
        // No tile holding a pixel inside the recommended frustum is ever unseen: every pixel centre checked.
        uint32_t unseen=0;
        for(uint32_t ty=0;ty<H/Tile;++ty)for(uint32_t tx=0;tx<W/Tile;++tx) {
            if(!Unseen(tx,ty,Tile,0,0,W,H,v))continue;
            ++unseen;
            for(uint32_t py=ty*Tile;py<ty*Tile+Tile;++py)for(uint32_t px=tx*Tile;px<tx*Tile+Tile;++px) {
                const float tanX=l+(px+.5f)/W*(r-l),tanY=u-(py+.5f)/H*(u-d);
                const bool seen=tanX>=t(f.left)&&tanX<=t(f.right)&&tanY>=t(f.down)&&tanY<=t(f.up);
                assert(!seen);
            }
        }
        const double share=double(unseen)/double((W/Tile)*(H/Tile));
        std::printf("eye %d: visible x %.3f..%.3f y %.3f..%.3f; unseen tiles %.1f%%\n",e,v.x0,v.x1,v.y0,v.y1,100*share);
        std::fflush(stdout);
        assert(share>.2&&share<.32);   // about 27% of the pixels without the margin (tangents: the FOV is near 118 degrees), a little less with it
    }
    // Outside the viewport nothing is drawn: never unseen. A viewport offset is honoured.
    const Visible v{.1f,.1f,.9f,.9f};
    assert(!Unseen(200,10,Tile,0,0,W,H,v));            // x past the viewport
    assert(Unseen(0,0,Tile,0,0,W,H,v));                // the corner, inside the viewport, outside what is seen
    assert(!Unseen(80,80,Tile,0,0,W,H,v));             // the middle
    assert(!Unseen(0,0,Tile,512,0,W,H,v));             // before a viewport that starts at x 512
    // Nonsense in: everything seen.
    const Visible bad=VisibleOf(1,-1,0,0,0,0,0,0,0);
    assert(bad.x0==0&&bad.x1==1&&bad.y0==0&&bad.y1==1);
    assert(!Unseen(0,0,0,0,0,W,H,v));
    return 0;
}
