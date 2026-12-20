// Owned Win64 ABI and unsigned SM4 containers, without a Windows SDK or
// shader compiler. The pixel oracle works in exact eighth-texel units.
#include "quad.h"

static const texture target_desc={64,48,1,1,28,1,0,0,0x28};
static const texture staging_desc={64,48,1,1,28,1,0,3,0,0x20000};
static const texture image_desc={4,4,1,1,28,1,0,1,8};
static const viewport ports[]={{4,8,32,32,0,1},{16,8,32,32,0,1},{28,8,32,32,0,1}};
static const float clear_color[]={0,0,0,1};
static sampler state={0,3,3,3,0,1,1,{0},0,16},observed;
static srv view_desc={28,4,0,1},observed_view;
static u32 texels[4][6]; // two poison texels of padding on every row
static const initial image_data={texels,24,96};
static object *device,*context,*vb,*ib16,*ib32,*inputs,*vs,*ps,*rt,*rtv,*stage,*image,*view,*sample,*other;

static u32 coord(u32 local,u32 pass) {
    // Texture coordinates range from -0.5 to 1.5. Point filtering selects
    // floor(4*uv). Linear filtering measures from the first texel center.
    if (pass==1) return ((local/4+2)%4)*8;
    if (pass==0) return local<8 ? 0 : local>=24 ? 24 : (local/4-2)*8;
    u32 p=2*local+1;
    return p<20 ? 0 : p>44 ? 24 : p-20;
}

static int verify(mapping map,u32 pass) {
    u32 left=4+12*pass;
    for (u32 y=0;y<48;++y) {
        const u32* row=(const u32*)((u8*)map.data+y*map.row);
        for (u32 x=0;x<64;++x) {
            u32 expected=0xff000000;
            if (x>=left && x<left+32 && y>=8 && y<40) {
                u32 u=coord(x-left,pass),v=coord(y-8,pass);
                expected|=(16+6*u)|((16+6*v)<<8)|((224-3*u-2*v)<<16);
            }
            if (row[x]!=expected) return 0;
        }
    }
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib16) || BUFFER(i32,data32,ib32)) return 2;
    if (SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs)) return 3;
    shader make_pixel=SLOT(shader,device,15);
    pixel.words[21]=3; // undeclared texture slot
    if (!make_pixel(device,&pixel.magic,pixel.size,0,&other) || other) return 4;
    pixel.words[21]=2;
    pixel.words[23]=8; // beyond the declared sampler set
    if (!make_pixel(device,&pixel.magic,pixel.size,0,&other) || other) return 5;
    pixel.words[23]=1;
    if (make_pixel(device,&pixel.magic,pixel.size,0,&ps)) return 6;
    for (u32 y=0;y<4;++y) for (u32 x=0;x<6;++x)
        texels[y][x]=x<4 ? 0xff000000|(16+48*x)|((16+48*y)<<8)|((224-24*x-16*y)<<16) : 0xffff00ff;
    if (TEXTURE(target_desc,0,rt) || TEXTURE(staging_desc,0,stage) ||
        TEXTURE(image_desc,&image_data,image) || SLOT(make,device,9)(device,rt,0,&rtv)) return 7;
    view_desc.first=1;
    if (!SRV(image,&view_desc,other) || other || !SRV(stage,0,other) || other) return 8;
    view_desc.first=0;
    state.filter=0x80; // comparison sampling is outside this shader profile
    if (!SAMPLER(&state,other) || other) return 9;
    if (SRV(image,&view_desc,view) || SRV(rt,0,other)) return 10;
    SLOT(describe,view,8)(view,&observed_view);
    if (observed_view.format!=28 || observed_view.dimension!=4 || observed_view.levels!=1) return 11;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    // Output binding must remove aliases of its texture from PS inputs.
    SLOT(set,context,8)(context,2,1,&other);
    SLOT(target,context,33)(context,1,&rtv,0);
    if (DROP(other) || SRV(rt,0,other)) return 12;
    SLOT(set,context,8)(context,2,1,&other);
    if (DROP(other)) return 24;
    SLOT(set,context,73)(context,2,1,&other);
    if (other) return 13;
    SLOT(set,context,8)(context,2,1,&view);
    SLOT(set,context,73)(context,2,1,&other);
    if (other!=view || !DROP(other) || !DROP(view) || !DROP(image) || !DROP(vb) ||
        !DROP(inputs) || !DROP(ps) || !DROP(vs)) return 14;
    for (u32 pass=0;pass<3;++pass) {
        state.u=state.v=pass==1?1:3;
        state.filter=pass==2?0x15:0;
        if (SAMPLER(&state,sample) || SAMPLER(&state,other) || other!=sample || DROP(other)!=1) return 15;
        SLOT(describe,sample,7)(sample,&observed);
        if (observed.u!=state.u || observed.v!=state.v || observed.filter!=state.filter) return 16;
        SLOT(set,context,10)(context,1,1,&sample);
        SLOT(set,context,75)(context,1,1,&other);
        if (other!=sample || !DROP(other) || !DROP(sample)) return 17;
        u32 type=pass==1?42:57,skip=pass==1?4:2;
        object* selected=pass==1?ib32:ib16;
        SLOT(index_buffer,context,19)(context,selected,type,skip);
        u32 actual_type=0,actual_skip=0;
        SLOT(get_index,context,80)(context,&other,&actual_type,&actual_skip);
        if (other!=selected || type!=actual_type || skip!=actual_skip || !DROP(other)) return 18;
        SLOT(set_viewport,context,44)(context,1,&ports[pass]);
        // Deliberately invalid fetches must stop before any Metal command,
        // including a clear. An unbound sampler is also outside this profile.
        if (test>=1 && test<=4) {
            if (test==4) {
                object* empty=0;
                SLOT(set,context,10)(context,1,1,&empty);
            }
            SLOT(indexed,context,12)(context,test==1?7:6,1,test==2?-1:test==3?2:1);
            return 25;
        }
        SLOT(clear,context,50)(context,rtv,clear_color);
        for (u32 repeat=0;repeat<(test==5?16:1);++repeat)
            SLOT(indexed,context,12)(context,6,1,pass==1?-1:1);
        SLOT(copy,context,47)(context,stage,rt);
        mapping map;
        if (SLOT(map_fn,context,14)(context,stage,0,1,0,&map) ||
            !map.data || map.row<64*4 || !verify(map,pass)) return 19+pass;
        SLOT(unmap,context,15)(context,stage,0);
    }
    SLOT(reset,context,110)(context);
    if (DROP(ib16) || DROP(ib32) || DROP(rtv) || DROP(stage) || DROP(rt) ||
        DROP(context) || DROP(device)) return 22;
    return PRINT("D3D11 indexed texture verified 9216 pixels\n") ? 0 : 23;
}
