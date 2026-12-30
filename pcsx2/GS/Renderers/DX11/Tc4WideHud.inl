// TC mods (NF): Time Crisis 4 true 16:9, renderer side. Carried over from the Time Crisis 4 PC port
// (its tc4_safe.inl), which uses this same renderer: HUD pieces keep their shape and sit at the
// screen edges or centre, the zoom scope gets black sides, the Continue meter and score bars are
// steadied, the hangar's back wall is continued, and enemies no longer pop in at the old 4:3 edge.
// Pieces are told apart by a fingerprint of their texture taken when the game uploads it.
// The port's menu layout is left out: menus are not in the wide view in this emulator.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
static std::unordered_map<const void*,unsigned> safeKeys;
void Tc4SafeUpload(const void* ptr,unsigned w,unsigned h,int x,int y,int r,int b,const void* src,int pitch,unsigned fmt){
 if(x==0 && y==0)safeKeys.erase(ptr);
 if(!src || pitch<=0 || x || y || r<=0 || b<=0 || w>1024 || h>1024)return;
 unsigned hash=2166136261u;
 const auto* pixels=(const unsigned char*)src;
 for(int row=0; row<b; row+=1+(b/32))
  for(int j=0;j<r && j<pitch;j+=1+r/32) hash=(hash^pixels[row*pitch+j])*16777619u;
 safeKeys[ptr]=hash^(w<<16)^h;
}

namespace tc4wide {
static bool replaying=false;
struct Part {
 GSHWDrawConfig draw;
 std::vector<GSVertex> vertices;
 std::vector<u16> indices;
 std::vector<size_t> list;
 std::vector<GSVector4i> bounds, bounds_tex;
 explicit Part(const GSHWDrawConfig& d):draw(d),vertices(d.verts,d.verts+d.nverts),indices(d.indices,d.indices+d.nindices){
  if(d.drawlist)list=*d.drawlist;
  if(d.drawlist_bbox)bounds=*d.drawlist_bbox;
  if(d.drawlist_bbox_tex)bounds_tex=*d.drawlist_bbox_tex;
 }
 void bind(){
  draw.verts=vertices.data();draw.indices=indices.data();
  if(draw.drawlist)draw.drawlist=&list;
  if(draw.drawlist_bbox)draw.drawlist_bbox=&bounds;
  if(draw.drawlist_bbox_tex)draw.drawlist_bbox_tex=&bounds_tex;
 }
};
struct Actor {
 int l,t,r,b;
 bool visible;
 void add(GSVector4i a){
  l=std::min(l,a.x);t=std::min(t,a.y);r=std::max(r,a.z);b=std::max(b,a.w);
 }
 int dist(int x,int y)const {
  int dx=std::max(0,std::max(l-x,x-r)),dy=std::max(0,std::max(t-y,y-b));return dx*dx+dy*dy;
 }
};
// The zoom overlay draws a ring, a depth-only aperture and a black surround.
// Some fields omit the aperture, letting the surround cover the entire scene.
// Match the immediate draw sequence in both aspect ratios. Reuse only the
// untextured aperture, never pixels from a previous view or old GPU targets.
template<class Submit>
bool scopeSurround(GSHWDrawConfig& c,Submit submit){
 static bool afterRing=false;
 static std::vector<Part> aperture;
 static uint64_t field=0, generation=0;
 const bool pending=afterRing;
 afterRing=false;
 if(!c.verts || !c.nverts)return false;
 if(c.tex && c.nverts==16 && c.ps.fst && !c.pal){
    const auto it=safeKeys.find(c.tex);
    afterRing=it!=safeKeys.end() && it->second==0xd340ce37u;
    return false;
 }
 if(!pending || c.tex || c.pal || !c.ds || c.ps.fst)return false;
 const auto now=g_tc4_tick.load(std::memory_order_relaxed);
 const auto current=g_tc4_epoch.load(std::memory_order_relaxed);
 if(current!=generation || now-field>16 || (!aperture.empty() &&
    (aperture[0].draw.scissor.z!=c.scissor.z || aperture[0].draw.scissor.w!=c.scissor.w)))
    aperture.clear();
 unsigned color;std::memcpy(&color,&c.verts[0].RGBAQ,4);
 if(c.nverts==18 && c.depth.key==5 && c.verts[0].XYZ.Z==0x00ffffffu &&
    color==0x80808080u && c.indices && c.nindices && c.nindices<=64){
    aperture.clear();
    aperture.emplace_back(c);
    auto& mask=aperture[0];
    mask.bind();
    mask.draw.rt=nullptr;
    mask.draw.ds=nullptr;
    field=now;
    generation=current;
    return false;
 }
 if(c.nverts!=4 || c.depth.key!=2 || c.verts[0].XYZ.Z!=0x000fffffu ||
    color!=0xff000000u || c.drawarea.x!=0 || c.drawarea.y!=0 ||
    c.drawarea.z!=c.scissor.z || c.drawarea.w!=c.scissor.w)return false;
 // Before the first valid aperture, the ring itself still masks the edges.
 if(aperture.empty())return true;
 auto draw=aperture[0].draw;
 draw.rt=c.rt;
 draw.ds=c.ds;
 draw.colormask.key=0;
 replaying=true;
 submit(draw);
 replaying=false;
 return false;
}

static std::vector<Part> wait;
static std::vector<Actor> actors;
static bool grouping=false,shadow=false,shadowSkip=false;
static uint64_t previousGeneration = 0;
static uint64_t lastField = 0;
static void resetGroups(){
 wait.clear(); actors.clear(); grouping=false; shadow=false; shadowSkip=false;
}
// The two infantry draw sequences begin with different torso sheets. Unknown models pass through.
static const std::unordered_set<unsigned> mesh={0x4a9df7b7u,0x8e6ee173u,0x161950b9u,0x1cbf20aeu,0x2fc1cb29u,0x6156ad90u,0x59f9c262u,0x115bc004u,0xc4f7975au,0x02e41e81u,0x9d632a5cu,0xc07f9667u,0xe8aff275u,0x302ab6dau,0x93f3454bu,0x2329a40bu,0x8214f48eu,0xf898c5dfu,0xb707e669u,0xd23b13e6u,0x1d6c5ea6u,0x7907ab16u,0xef087f52u,0x7869041cu,0x6ba427a9u,0x26549603u,0x4bd30692u,0x3c823238u,0xb06c5340u,0xc5d05c96u,0xb17da325u,0x2de079dau,0x7633f9dau,0xcbd7ecbbu,0x281400b9u,0x2894d3ddu,0x143eaa09u,0x5ffd5152u,0x7050c1feu};
static bool hiddenNear(int x,int y,int radius){
 int best=radius*radius;bool hide=false;
 for(auto &a:actors){
  int d=a.dist(x,y);
  if(d<best || (d==best && a.visible)){hide=!a.visible;best=d;}
 }
 return hide;
}
// The score panel and digits are separate textured sprites. A temporary
// red/green bar underneath can be absent, split or batched into two quads.
static bool scoreBars(const GSHWDrawConfig& c,int scale) {
 const auto& a=c.drawarea;
 if(c.tex || !c.verts || (c.nverts!=4 && c.nverts!=8) || c.scissor.z!=640*scale ||
    a.x<0 || a.z>194*scale || a.y<7*scale || a.y>11*scale ||
    a.w<26*scale || a.w>30*scale) return false;
 unsigned color; std::memcpy(&color,&c.verts[0].RGBAQ,4);
 return color==0x400000ffu || color==0x4000ff00u;
}
// The current Continue segment uses a depth mask. A missing clear or
// clip quad makes the entire gradient appear or disappear for one field.
// Keep the guest's last clip position per segment, in unscaled coordinates.
// Completed segments use ordinary sprites and must pass through unchanged.
template<class Submit>
bool continueMeter(GSHWDrawConfig& c,Submit submit){
 if(!c.verts || (!c.rt && !c.ds))return false;
 const bool mask=!c.tex && (c.nverts==4 || c.nverts==8) && c.depth.key==5 && !c.colormask.key;
 const bool gradient=c.tex && c.ps.fst && !c.pal && c.nverts==12 && c.depth.key==7;
 if(!mask && !gradient)return false;
 const int k=c.scissor.z/640;
 const auto& a=c.drawarea;
 if(!k || c.scissor.z!=640*k || c.scissor.w!=224*k ||
    a.y<182*k || a.y>185*k || a.w<200*k || a.w>203*k)return false;

 struct Segment {
    int left, maskRight, spriteRight;
    float edge=0;
    uint64_t last=0;
 };
 static Segment segments[]={{90,269,272},{270,410,413},{411,545,548}};
 const auto now=g_tc4_tick.load(std::memory_order_relaxed);
 for(auto& segment:segments){
    const int right=mask ? segment.maskRight : segment.spriteRight;
    if(std::abs(a.z-right*k)>k || a.x<(segment.left-1)*k)continue;
    if(mask){
       unsigned color;std::memcpy(&color,&c.verts[0].RGBAQ,4);
       if(color!=0x400000ffu)return false;
       // Z=0 clears the mask. Only the max-Z quad defines progress,
       // whether the two arrive separately or together.
       const auto& v=c.cb_vs;
       const int width=(c.rt?c.rt:c.ds)->GetSize().x;
       float boundary=float(right);
       for(unsigned i=0;i<c.nverts;++i){
          const auto& p=c.verts[i].XYZ;
          if(p.Z==0xffffffffu)
             boundary=std::min(boundary,(p.X*v.vertex_scale.x-v.vertex_offset.x+1)*width*.5f/k);
       }
       if(boundary>=segment.left && boundary<right){
          segment.edge=boundary;
          segment.last=now;
       }
       return true;
    }
    if(std::abs(a.x-segment.left*k)>k)return false;
    const auto it=safeKeys.find(c.tex);
    if(it==safeKeys.end() || it->second!=0x404a424bu)return false;
    if(now-segment.last>3)segment.edge=0;
    segment.last=now;
    const int edge=(int)std::lround(segment.edge*k);
    if(edge<=a.x)return true;
    auto draw=c;
    draw.depth=decltype(draw.depth)::NoDepth();
    draw.scissor.z=edge;
    draw.drawarea.z=edge;
    submit(draw);
    c.colclip_update_area=draw.colclip_update_area;
    return true;
 }
 return false;
}
template<class Submit>
bool skip(GSHWDrawConfig& c,std::vector<GSVertex>& local,Submit submit){
 const auto generation=g_tc4_epoch.load(std::memory_order_relaxed);
 const auto field=g_tc4_cam_frame.load(std::memory_order_relaxed);
 if(previousGeneration!=generation || field>lastField+2){resetGroups();previousGeneration=generation;}
 lastField=field;
 if(!g_tc4_wide_hud.load(std::memory_order_relaxed) || !c.verts || !c.nverts || (!c.rt && !c.ds))return false;
 const auto it=safeKeys.find(c.tex);
 auto key=it==safeKeys.end()?0u:it->second;
 auto size=c.tex?c.tex->GetSize():GSVector2i(0,0);
 auto area=c.drawarea;
 const auto clip=c.scissor;
 const int scale=std::max(1,(int)std::lround((c.rt?c.rt:c.ds)->GetSize().x*c.cb_vs.vertex_scale.x*8.0));
 const float sx=0.75f;
 const int width=640*scale,edge=int(std::lround(width*(1.f-sx)*.5f));
 // (NF) the game may draw 224-line fields or 448-line frames; the port assumes fields
 const int vy=(c.scissor.w>300*scale)?2:1;
 // The far end of the hangar stops at the last wall panel. Continue the
 // same mesh behind that edge. Z=0 with GEQUAL and writes off touches
 // only empty depth, so the fence and every world object take precedence.
 if(key==0xc81f4c2eu && c.ds && c.rt && c.depth.key==6 && !c.ps.fst &&
    c.nverts>=60 && area.x>=360*scale && area.z<width && area.w-area.y>=95*scale &&
    area.z-area.x>=56*scale && area.z-area.x<=160*scale){
    const int pitch=std::max(1,(area.z-area.x)*5/8);
    auto panel=c;
    panel.depth.zwe=0;
    panel.drawarea.y=clip.y;
    panel.drawarea.w=clip.w;
    panel.drawarea.x=std::max(clip.x,area.z-pitch);
    panel.drawarea.z=clip.z;
    panel.scissor=panel.drawarea;
    local.assign(c.verts,c.verts+c.nverts);
    panel.verts=local.data();
    int lo=65535,hi=0;
    for(const auto& p:local){lo=std::min(lo,int(p.XYZ.Y));hi=std::max(hi,int(p.XYZ.Y));}
    const int mid=(lo+hi)/2;
    for(auto& p:local){
        p.XYZ.Z=0;
        p.XYZ.Y=(u16)std::clamp(mid+2*(int(p.XYZ.Y)-mid),0,65535);
    }
    replaying=true;
    for(int dx=((width-area.z+pitch-1)/pitch+1)*pitch;dx>0;dx-=pitch){
        panel.cb_vs.vertex_offset.x=c.cb_vs.vertex_offset.x-(dx*16.f/scale)*c.cb_vs.vertex_scale.x;
        submit(panel);
    }
    replaying=false;
    local.clear();
 }
 // The guest alternates red and green on successive fields. Keep
 // the textured panel and digits, suppress only the two flashing quads.
 if(scoreBars(c,scale)) return true;
 if((c.ps.fst && c.tex && !c.pal && clip.z<=width && (size.y<=256) && size.x<=512)){
  grouping=false;wait.clear();
  // This four-quadrant HUD mask fills the source canvas too. Keep its
  // ring at the original aspect. Extend only the opaque black edge strips
  // into the new space, before subsequent HUD and caption draws.
  const bool scope=key==0xd340ce37u && c.nverts==16 && size.x==512 && size.y==256;
  if(scope){
   for(int side=0;side<2;++side){
    auto mask=c;
    auto& vs=mask.cb_vs;
    // At 4x, each 80px side samples the outermost 20 black pixels.
    const float anchor=side?640.f*16.f*vs.vertex_scale.x:0.f;
    vs.vertex_offset.x=(vs.vertex_offset.x-1.f)*4.f+1.f+3.f*anchor;
    vs.vertex_scale.x*=4.f;
    mask.scissor.x=mask.drawarea.x=side?width-edge:0;
    mask.scissor.z=mask.drawarea.z=side?width:edge;
    replaying=true;
    submit(mask);
    replaying=false;
   }
  }
  // Downsampled light, feedback and final colour composition use world
  // coordinates. The HUD is drawn on the main surface, never in the pyramid.
  if(clip.z<width && clip.w<=128*scale*vy && clip.z<=512*scale)return false;
  if(!key && size.x==512 && (size.y==128 || size.y==256))return false;
  if(!scope && area.x<=scale && area.z>=width-scale && area.y<=scale*vy && area.w>=222*scale*vy)return false;
  // Anchor corner gauges to the edges and dialogue, prompts and selection to the centre.
  auto &v=c.cb_vs;
  int off=edge;
  if(area.z<=240*scale && (area.w<=60*scale*vy || area.y>=185*scale*vy))off=0;
  if(area.x>=470*scale && (area.w<=60*scale*vy || area.y>=185*scale*vy))off=edge*2;
  // The barricade outline starts at x=454, but the label, panels and
  // damage marks start at x>=480. Never split them at the x=470 rule,
  // even when a panel breaks into separate draws or the gauge slides in.
  const bool barricadeFrame=key==0x5123a6c5u || key==0x37f6d1f5u || key==0x24027797u;
  const bool barricadeParts=key==0xd166368du || key==0x140decf0u || key==0x22ec03e7u;
  if((barricadeFrame || barricadeParts) && area.x>=400*scale && area.y<=50*scale*vy)
      off=int(std::lround(edge*52.f/80.f)); // In the gap between CONDITIONS and the LIFE panel.
  const float centre=(float)off/edge*5120.f*v.vertex_scale.x;
  v.vertex_scale.x*=sx;v.vertex_offset.x=(v.vertex_offset.x-1.f)*sx+1.f-(1.f-sx)*centre;
  auto map=[&](int a){return off+int(a*sx);};
  c.scissor.x=map(clip.x);c.scissor.z=map(clip.z+1);
  c.drawarea.x=map(area.x);c.drawarea.z=map(area.z+1);
  return false;
 }
 if(!c.tex || c.ps.fst){grouping=false;wait.clear();return false;}
 // Hold just the first off-screen parts until a part of this same model reaches
 // the original viewport. The remaining parts then draw normally, without scissoring.
 const bool start=(key==0x4a9df7b7u && c.nverts>60) || key==0x7869041cu;
 if(start || !mesh.count(key)){
  grouping=false;wait.clear();
 }
 if(start){
  if(shadow || actors.size()>40){actors.clear();shadow=false;}
  actors.push_back({area.x,area.y,area.z,area.w,false});grouping=true;
 }
 if(grouping){
  auto& a=actors.back();a.add(area);
  if(!a.visible && a.l<width-edge && a.r>edge){
   a.visible=true;
   if(!wait.empty()){
    replaying=true;
    for(auto& d:wait){d.bind();submit(d.draw);}
    replaying=false;wait.clear();
   }
  }
  if(a.visible)return false;
  if(wait.size()<48 && c.indices && c.nindices && c.nindices<8192 && c.nverts<4096) wait.emplace_back(c);
  return true;
 }
 if(!key && size.x==256*scale && size.y==256*scale){
  shadow=true;
  if(c.nverts>12)shadowSkip=hiddenNear((area.x+area.z)/2,(area.y+area.w)/2,27*scale);
  return shadowSkip;
 }
 if(!shadow && !actors.empty() && (clip.z==width && area.z-area.x>width/2)) actors.clear();
 const bool glint=key==0x318b9848u||key==0x7b3c1519u||key==0xe681d1e5u||key==0x8e403863u||key==0x4d4cd7a1u;
 if(glint && c.nverts%4==0 && c.nindices==c.nverts/4*6){
  const auto& v=c.cb_vs;
  const auto surface=(c.rt?c.rt:c.ds)->GetSize();
  bool any=false;
  for(unsigned n=0;n<c.nverts;n+=4){
   int l=65535,r=0,t=65535,b=0;
   for(unsigned j=n;j<n+4;++j){
    const int px=c.verts[j].XYZ.X,py=c.verts[j].XYZ.Y;
    l=std::min(l,px);r=std::max(r,px);t=std::min(t,py);b=std::max(b,py);
   }
   const auto sx=[&](int pos){return (int)std::lround((pos*v.vertex_scale.x-v.vertex_offset.x+1)*surface.x*.5f);};
   const auto sy=[&](int pos){return (int)std::lround((pos*v.vertex_scale.y-v.vertex_offset.y+1)*surface.y*.5f);};
   const int x=sx((l+r)/2),y=sy((t+b)/2);
   bool hide=hiddenNear(x,y,18*scale);
   if(!hide && (key==0x8e403863u||key==0x318b9848u)){
    int best=18*scale*18*scale;
    for(const auto& actor:actors) for(unsigned j=n;j<n+4;++j){
     int d=actor.dist(sx(c.verts[j].XYZ.X),sy(c.verts[j].XYZ.Y));
     if(d<best || (d==best && actor.visible)){best=d;hide=!actor.visible;}
    }
   }
   if(!hide){any=true;continue;}
   if(local.empty())local.assign(c.verts,c.verts+c.nverts);
   for(unsigned j=n;j<n+4;++j)local[j].XYZ=local[n].XYZ;
  }
  if(!any)return true;
  if(!local.empty())c.verts=local.data();
 }
 if(key==0x476fd215u && hiddenNear((area.x+area.z)/2,(area.y+area.w)/2,18*scale))return true;
 return false;
}
}
