// TC mods (NF): Time Crisis 3 true 16:9, renderer side. Carried over from the Time Crisis 3 PC port by
// davidptrssvea (GPL-3.0; its dev/edge.inl and dev/draw.inl), which uses this same renderer.
//  - HUD pieces keep their shape: the score and life groups sit at the screen edges, the rest in the middle.
//  - Enemy models standing wholly in the new side areas are held back until part of them reaches the
//    original 4:3 picture, so they do not show up waiting at the sides before their cue.
// Pieces are told apart by the same texture fingerprint the Time Crisis 4 handling uses (safeKeys).
static constexpr float tc3_k = 0.75f; // 4:3 over 16:9
// The GS receives one material at a time. Restrict grouping to TC3's
// character sheets. Never clip the wider world or change the gun ray.
namespace tc3edge {
enum class Piece { other, first, body, shared, last };
inline Piece identify(unsigned key,unsigned vertices){
    switch(key){
    // Infantry. The chest sheet reappears as a tiny sleeve triangle.
    case 0xfa730a4e: case 0x4c10fcd3: case 0xd46877e8:
        return vertices>24 ? Piece::first : Piece::body;
    case 0xf6a503bc:return Piece::first;
    case 0x59633253: case 0xace061d6: case 0xc891567c: case 0xcccef39c: case 0xc76c7098:
    case 0x70037bfe: case 0x94ceb6c3: case 0xa07bbbc6: case 0x696ae9b8:
    case 0x796aaac4: case 0xacb17b60: case 0xe9e20d6c:
    case 0x450dfd89: case 0x00df936f: case 0x240c9c28: case 0x4bc2cfa9:
    case 0x226cadb2: case 0x13ab8e9b: case 0x6bfa3613: case 0xa1093a5f:
    case 0x1e55ea18: case 0x5649defb: case 0x0e782361: case 0xed4c1d24:
        return Piece::body;
    // Alternate head used by the troops in the bunker.
    case 0x0488d3f0:return Piece::body;
    case 0x23b79b2e:
    case 0xdb808d1c: case 0xd47f2ff9: case 0xab975cd1: case 0x0cdd985b: case 0xe2da27a2:
        return Piece::last;
    // Heavy infantry, including the separate helmet and sidearm.
    case 0xf2f5e3a5:return Piece::first;
    case 0x2794f8ff: case 0xa1a6b97e: case 0xdf16b0e3: case 0xd23d2c94:
    case 0x5794d7af: case 0x5bd63582: case 0x8f7a207c: case 0x2279743f:
    case 0x0f87c526: case 0xbf501155: case 0xce625cf9:return Piece::body;
    // Some carry additional equipment after the helmet.
    case 0x35e29606: case 0xa935269f: case 0x31ff218a:return Piece::body;
    case 0x42e6c0af: case 0x5e2331e5: case 0x3b975499:return Piece::shared;
    // Orange uniform. This model starts with the legs.
    case 0xb0d6dfb0:return Piece::first;
    case 0x4cbf5d0f: case 0x6ac1a4aa: case 0xa14f1ee2: case 0x1c403622:
    case 0xea3fb7c6: case 0x111e4ec6: case 0xc2ef2cee: case 0x5a674a53:
    case 0xdd8fc046:
        return Piece::body;
    // Divers. Several suit materials are reused on arms and legs.
    case 0xa147717c:return Piece::first;
    case 0xdf51143a: case 0x8efa3b65: case 0xd18aa7b6: case 0xd2bc745a:
    case 0xa6c1bb81: case 0x5056b94b: case 0xb124e765: case 0x6dc6e021:
    case 0xd0473ca1: case 0x72ea8daa:return Piece::body;
    // Yellow knife troops on the train. Boots also occur on heavy infantry.
    case 0x7ee0b3a9:return Piece::first;
    case 0x62d476b3: case 0xf5b12e2b: case 0xa9c102fc: case 0xcae13667:
    case 0x2aa08fe3: case 0xe82bcee3: case 0x6e4a61f7: case 0x10b8e327:
        return Piece::body;
    case 0xf498427a:return Piece::last;
    // White knife troops share weapon materials with the yellow ones.
    case 0xfdb3099d: case 0x2108c66f:return Piece::first;
    case 0xb76a98b8: case 0xfa4d015e: case 0x4c83b338: case 0xa77bc38b:
    case 0xa1d9609e: case 0x5a57b0ff: case 0x539eb593: case 0x538ca8bc:
        return Piece::body;
    case 0xee82e634:return Piece::last;
    // Stage 3 courtyard. Repeated kicks have distinct afterimages.
    case 0x5a1972b5:return Piece::first;
    case 0xe057030e: case 0xfc4d3b56: case 0x44296b50: case 0xe4e24fee:
    case 0x8739dbc5: case 0x9184dbdb: case 0xd208f01a: case 0x1434a24d:
    case 0x066de2d7: case 0x4ccd5121:return Piece::body;
    // The second model has three interchangeable arm attachments.
    case 0x540c133d:return vertices<=90 ? Piece::first : Piece::body;
    case 0x89f6be62: case 0x9ea60b3e: case 0x7f1ec24f: case 0xec919321:
    case 0x5eda0ed3: case 0x56e07714: case 0x18d73abe: case 0x2e812553:
    case 0xb4c6c720: case 0x6426c34f: case 0x12e771aa: case 0x6c29cd54:
    case 0x00eec8d7: case 0xc4e607e9: case 0x010ff6e4: case 0x3e08729d:
    case 0xbdaa990f:return Piece::body;
    // Officer in the burning building and hangar.
    case 0x79fb2521:return vertices<=40 ? Piece::first : Piece::body;
    case 0x3eaae924: case 0xe67185b0: case 0x96f17a12: case 0xfcc6f903:
    case 0x99b861f7: case 0x343cad6e: case 0x2e7d52a8: case 0xba20c972:
    case 0x6f62d003: case 0xec32b528: case 0x121c0ccb: case 0x8ae62347:
        return Piece::body;
    case 0x581bdbd9:return Piece::last;
    // A weapon drawn independently can belong to a different object.
    case 0x303e7004: case 0x39b376c6: case 0x49924092: case 0x11d1c12e:
        return Piece::shared;
    default:return Piece::other;
    }
}

// On close models the engine submits legs before the torso. At the edge
// whole draws (including boots) can be missing. Match only a subsequence
// of one close-up prefix, never a new torso after the weapon or head.
inline unsigned prefixMask(unsigned key){
    switch(key){
    case 0xf6a503bc:return 7;
    case 0x796aaac4: case 0x696ae9b8:return 1;
    case 0x226cadb2: case 0x00df936f: case 0x240c9c28:
    case 0x450dfd89: case 0x4bc2cfa9:return 2;
    case 0xcccef39c: case 0x13ab8e9b: case 0xace061d6: case 0xc891567c:return 4;
    case 0x1c403622: case 0xea3fb7c6: case 0x4cbf5d0f:return 8;
    default:return 0;
    }
}
inline unsigned torsoMask(unsigned key){
    switch(key){
    case 0xfa730a4e:return 1;
    case 0x4c10fcd3:return 2;
    case 0xd46877e8:return 4;
    case 0xb0d6dfb0:return 8;
    default:return 0;
    }
}

struct Gate {
    bool open=false,entered=false,knife=false;
    int left=0,right=0,inset=0,width=0;
    unsigned first=0,parts=0,prefix=0,previous=0;
    std::vector<tc4wide::Part> held;
    // Two divers can share one GS batch. The last triangle of the
    // suit draw is the first panel of the next diver. Split only if
    // indices are disjoint AND the two pieces are spatially separate.
    template<class Index,class Project>
    bool panels(const Index* indices,unsigned n,unsigned vertices,Project pixel,int (&lo)[2],int (&hi)[2])const{
        if(!indices || n<6 || n%3 || vertices<6 || vertices>=4096 || n>=8192)return false;
        lo[0]=lo[1]=width;hi[0]=hi[1]=0;
        for(unsigned j=0;j<n;++j){
            const unsigned v=indices[j],side=j>=n-3;
            if(v>=vertices || (v>=vertices-3)!=bool(side))return false;
            const int x=pixel(v);
            lo[side]=std::min(lo[side],x);hi[side]=std::max(hi[side],x+1);
        }
        return hi[0]+width/32<lo[1] || hi[1]+width/32<lo[0];
    }
    void finish(){
        if(!open)return;
        open=false;
        held.clear();
    }
    template<class Submit> bool skip(GSHWDrawConfig& c,Submit submit){
        if(!g_tc3_wide.load(std::memory_order_relaxed) || !c.tex || !c.rt || c.ps.fst ||
           !c.verts || !c.nverts || c.tex->GetWidth()>128 || c.tex->GetHeight()>64){
            finish();return false;
        }
        auto it=safeKeys.find(c.tex);
        const unsigned key=it==safeKeys.end()?0:it->second;
        Piece part=identify(key,c.nverts);
        // These three materials are shared with scenery. Accept only
        // inside the knife model, between its arm and weapon draws.
        if(open && knife && (key==0x17c4939b || key==0xcaf42028 || key==0x957da267))
            part=Piece::body;
        const auto& a=c.drawarea;
        // When an entire head is clipped, the next visible draw may
        // already be another soldier at the opposite edge.
        if(open && (a.x>right+width/2 || a.z<left-width/2))finish();
        if(open && part==Piece::first && (prefix & torsoMask(key)) &&
           a.x<=right+width/16 && a.z>=left-width/16 &&
           (first!=0xf6a503bc || parts>1 || c.nverts>120))part=Piece::body;
        if(open && (key==0x7ee0b3a9 || key==0x2108c66f) &&
           (previous==0x2794f8ff || previous==0xfdb3099d))part=Piece::body;
        // A three-vertex panel may precede the diver's torso. On adjacent
        // divers the GS can batch that panel into the previous final draw.
        if(open && key==0xa147717c && first==0xdf51143a && parts==1)part=Piece::body;
        if(open && key==0xdf51143a && previous==0xd2bc745a)part=Piece::last;
        if(open){
            if(previous==0xd208f01a && key==0xea503f0a)part=Piece::body;
            if(previous==0x4ccd5121 && key==0xd208f01a)part=Piece::last;
            if(previous==0xbdaa990f && key==0x18d73abe)part=Piece::last;
            if(previous==0x3e08729d && key==0x540c133d)part=Piece::body;
            if(previous==0x343cad6e && key==0x79fb2521)part=Piece::body;
            if(key==0x89f6be62 && previous!=0x540c133d)part=Piece::first;
            if(key==0x3eaae924 && previous!=0x79fb2521)part=Piece::first;
        }
        // An equipped projectile belongs to the hand. Once thrown, it
        // is an independent draw and must not disappear with the soldier.
        if(open){
            if(previous==0x35e29606 && key!=0xa935269f)finish();
            if((key==0x42e6c0af || key==0x3b975499) &&
               previous!=0x303e7004 && previous!=0x2279743f)finish();
            if(key==0x5e2331e5 && previous!=0x42e6c0af)finish();
            if(key==0x2794f8ff && previous!=0xf2f5e3a5)finish();
        }
        if(part==Piece::other || part==Piece::first)finish();
        if(part==Piece::other || (!open && part==Piece::shared))return false;
        if(!open){
            const int scale=std::max(1,int(std::lround(c.rt->GetSize().x*c.cb_vs.vertex_scale.x*8.f)));
            width=640*scale;
            inset=int(std::lround(.5f*width*(1.f-tc3_k)));
            if(c.scissor.x>0 || c.scissor.z<width || inset<=0)return false;
            first=key;parts=0;prefix=15;knife=false;left=width;right=0;entered=false;open=true;
        }
        if(key==0x7ee0b3a9 || key==0x62d476b3 || key==0xe82bcee3 || key==0x6e4a61f7 ||
           key==0x2108c66f || key==0xb76a98b8 || key==0x5a57b0ff || key==0x539eb593 ||
           key==0xfa4d015e || key==0xf5b12e2b)knife=true;
        previous=key;
        prefix&=prefixMask(key);
        ++parts;
        left=std::min(left,a.x);right=std::max(right,a.z);
        // Replay the complete prefix in submission order on first contact.
        // Fail open on an unexpected buffer instead of losing a limb.
        if(!entered){
            if((left<width-inset && right>inset) || !c.indices || !c.nindices ||
               c.nindices>=8192 || c.nverts>=4096 || held.size()>=32){
                entered=true;
                for(auto& p:held){p.bind();submit(p.draw);}
                held.clear();
            }else if(part!=Piece::last)held.emplace_back(c);
        }
        const bool skipDraw=!entered;
        if(part==Piece::last)finish();
        return skipDraw;
    }
};
}

namespace tc3wide {
// true = the draw was dealt with here (sent on changed, split, or held back)
template<class Submit>
bool draw(GSHWDrawConfig& config, Submit submit){
    static tc3edge::Gate gate;
        if(gate.open && gate.previous==0xd2bc745a && config.tex && config.rt &&
       config.verts && !config.ps.fst && !config.drawlist && !config.drawlist_bbox &&
       config.topology==GSHWDrawConfig::Topology::Triangle &&
       !config.vs.UseFixedExpandIndexBuffer() && !config.vs.UseVSExpandIndexBuffer()){
        const auto it=safeKeys.find(config.tex);
        const auto& v=config.cb_vs;
        auto pixel=[&](unsigned i){
            const float p=config.verts[i].XYZ.X*v.vertex_scale.x-v.vertex_offset.x;
            return int(std::floor((p+1.f)*config.rt->GetSize().x*.5f));
        };
        int lo[2],hi[2];
        if(it!=safeKeys.end() && it->second==0xdf51143a &&
           gate.panels(config.indices,config.nindices,config.nverts,pixel,lo,hi)){
            for(unsigned i=0;i<2;++i){
                auto d=config;
                d.drawarea.x=std::max(config.drawarea.x,lo[i]);
                d.drawarea.z=std::min(config.drawarea.z,hi[i]);
                if(i){d.indices+=config.nindices-3;d.nindices=3;}
                else d.nindices-=3;
                if(d.drawarea.x<d.drawarea.z && !gate.skip(d,submit)){
                    submit(d);
                    config.colclip_update_area=d.colclip_update_area;
                }
                if(!i)gate.finish();
            }
            return true;
        }
    }
    if(gate.skip(config,submit))return true;
    // TC3 uses fixed UVs and maximum Z for screen-space sprites. Leave
    // framebuffer copies, depth passes, untextured fades and the world alone.
    if(g_tc3_wide.load(std::memory_order_relaxed) && config.ps.fst &&
       config.verts && config.nverts && config.verts[0].XYZ.Z==0xffffffffu &&
       config.tex && config.rt && config.tex->GetWidth()<=512 && config.tex->GetHeight()<=256){
        auto d=config;
        const float scale=std::max(1.f,std::round(config.rt->GetSize().x*config.cb_vs.vertex_scale.x*8.f));
        const auto& a=config.drawarea;
        // The two Continue backdrops are a single pair of full-width
        // strips from the same sheet as the selection marker. Keep their
        // original projection. The letters and buttons are separate draws.
        if(config.nverts==8 && config.tex->GetWidth()==128 && config.tex->GetHeight()==64){
            const auto key=safeKeys.find(config.tex);
            const auto* v=config.verts;
            if(key!=safeKeys.end() && key->second==0xef706d1fu &&
               v[1].XYZ.X-v[0].XYZ.X==640*16 && v[5].XYZ.X-v[4].XYZ.X==640*16 &&
               v[2].XYZ.Y-v[0].XYZ.Y==50*16 && v[6].XYZ.Y-v[4].XYZ.Y==50*16){
                // The atlas border is translucent for the first eight
                // source pixels. Push only that margin outside the scissor.
                GSVertex strips[8];
                std::copy_n(v,8,strips);
                for(unsigned i:{0u,2u,4u,6u})strips[i].XYZ.X-=12*16;
                d.verts=strips;
                submit(d);
                config.colclip_update_area=d.colclip_update_area;
                return true;
            }
        }
        // Anchor the complete score and life groups, including the chain
        // counter. The bottom strip shares a draw with the selector and
        // lines up with ejected 3D cartridges, so keep that group together.
        const float factor=tc3_k;
        float shift=0;
        if(a.w<=50*scale && config.tex->GetWidth()<=128 && config.tex->GetHeight()<=128){
            if(a.z<=245*scale)shift=1.f-factor;
            else if(a.x>=465*scale)shift=factor-1.f;
        }
        d.cb_vs.vertex_scale.x*=factor;
        d.cb_vs.vertex_offset.x=d.cb_vs.vertex_offset.x*factor+shift;
        const float tx=(.5f*(1.f-factor-shift))*640.f*scale;
        d.drawarea.x=std::max(d.scissor.x,int(std::floor(factor*a.x+tx)));
        d.drawarea.z=std::min(d.scissor.z,int(std::ceil(factor*a.z+tx)));
        if(d.drawarea.x<d.drawarea.z){
            submit(d);
            config.colclip_update_area=d.colclip_update_area;
        }
        return true;
    }
    return false;
}
}
