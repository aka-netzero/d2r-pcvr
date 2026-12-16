#pragma once
#include <D2RLPlugin/widgets.h>
#include <cstring>
#include <cstdio>
namespace mpfields {
using namespace D2RL;
using H=Widgets::WidgetHandle;using R=Widgets::Result;using C=const PluginContext*;
struct State{bool visible,enabled,focused;};struct Rect{float x,y,w,h;};
struct Box{bool available=false,focused=false;float x=0,y=0,w=0,h=0;H handle=0;};
// Append-only WidgetService ABI from PluginSDK 03a5af9. Keep the base SDK pin for combat.
struct Api{
 using S=R(__cdecl*)(C,H,State*) noexcept; using F=R(__cdecl*)(C,H) noexcept;using G=R(__cdecl*)(C,H,Rect*) noexcept;
 template<class T>static T slot(const WidgetService* p,size_t n){T out{};if(p&&p->serviceVersion==1&&p->serviceSize>=n+sizeof(out))std::memcpy(&out,reinterpret_cast<const char*>(p)+n,sizeof(out));return out;}
 S state; F focus; G rect;
 explicit Api(const WidgetService* p):state(slot<S>(p,104)),focus(slot<F>(p,136)),rect(slot<G>(p,200)){} bool ready()const{return state&&focus&&rect;}
};
inline int First(const Box* b){return b[6].available?6:(b[4].available||b[5].available?4:0);}
inline int End(const Box* b){return First(b)==0?4:First(b)==4?6:7;}
inline int Pick(const Box* b,float x,float y){for(int i=First(b);i<End(b);++i){auto& v=b[i];if(v.available&&x>=v.x&&y>=v.y&&x<v.x+v.w&&y<v.y+v.h)return i;}return -1;}
// Local fix (2026-12-15, D2RLoader 1.4.1): in the Direct join view the game also reports the join-password box
// (JoinPasswordInput, 6) as visible and enabled, over the Direct join boxes. Then only box 6 was looked at and
// the address or password box the game had focused was never seen, so the VR keyboard never came up. A Direct
// join box the game has focused wins over box 6.
inline int Active(const Box* b){if(First(b)==6)for(int i=4;i<6;++i)if(b[i].available&&b[i].focused)return i;
 for(int i=First(b);i<End(b);++i)if(b[i].available&&b[i].focused)return i;return -1;}
// log: a line per click, the boxes' places and focus. altX/altY: unused (the canvas' pixels match the boxes').
inline int Scan(C c,const WidgetService* svc,int x,int y,int altX=-1,int altY=-1,void(*log)(const char*)=nullptr,int keep=-1);
inline int Scan(C c,const WidgetService* svc,int x,int y,int altX,int altY,void(*log)(const char*),int keep){Api a(svc);if(!a.ready()||!svc->findWidget||!svc->findPanel)return -1;
 constexpr const char* names[]={"HostGameNameInput","HostPasswordInput","HostDescriptionInput","SearchInput","DirectJoinAddressInput","DirectJoinPasswordInput","JoinPasswordInput"};
 constexpr const char* overlays[]={"HostGameNameDisabledOverlay","HostPasswordDisabledOverlay","HostDescriptionDisabledOverlay"};Box boxes[7]{};H panel{};
 if(svc->findPanel(c,"D2RLoaderMultiplayerPanel",&panel)!=R::Success)return -1;
 for(int i=0;i<7;++i){H h{};State st{};Rect r{};if(svc->findWidget(c,panel,names[i],&h)!=R::Success||a.state(c,h,&st)!=R::Success||!st.visible||!st.enabled||a.rect(c,h,&r)!=R::Success||!(r.w>0&&r.h>0))continue;
 if(i<3){H cover{};State s{};if(svc->findWidget(c,panel,overlays[i],&cover)==R::Success&&a.state(c,cover,&s)==R::Success&&s.visible)continue;}
 boxes[i]={true,st.focused,r.x,r.y,r.w,r.h,h};}
 (void)altX;(void)altY;
 // Local fix: the box the laser clicked loses the game's focus ~50 ms later (cause unknown; owner 2026-12-15).
 // keep: that box; a poll that finds no box focused gives it back, so the keyboard stays up and its keys land.
 if(x<0){const int act=Active(boxes);if(act>=0||keep<0||keep>6||!boxes[keep].available)return act;
  State back{};return a.focus(c,boxes[keep].handle)==R::Success&&a.state(c,boxes[keep].handle,&back)==R::Success&&back.focused?keep:-1;}
 // The real mouse click has usually focused the box already by the time this runs on the UI thread: take that box.
 const int already=Active(boxes);int i=already>=0?already:Pick(boxes,float(x),float(y));
 if(log){char line[700];int n=snprintf(line,sizeof line,"Frame multiplayer: click %d,%d -> box %d%s; boxes:",x,y,i,already>=0?" (the game's focus)":"");
  for(int k=0;k<7&&n>0&&n<int(sizeof line)-60;++k)if(boxes[k].available)n+=snprintf(line+n,sizeof line-n," %s %.0f,%.0f %.0fx%.0f%s",names[k],boxes[k].x,boxes[k].y,boxes[k].w,boxes[k].h,boxes[k].focused?" (focused)":"");
  log(line);}
 if(i<0)return -1;if(already>=0)return already;State after{};auto h=boxes[i].handle;
 return a.focus(c,h)==R::Success&&a.state(c,h,&after)==R::Success&&after.visible&&after.enabled&&after.focused?i:-1;
}
}
