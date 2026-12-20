// Feed two indirect draws through GPU buffer copies. The first draw uses
// StartVertexLocation. The second uses a negative base vertex and an index
// offset. The two nonzero base instances select distinct rows of tiles.
#include "quad.h"
int _fltused;

typedef struct { u32 left,top,front,right,bottom,back; } box;
typedef void (*region)(object*,object*,u32,u32,u32,u32,object*,u32,const box*);
typedef void (*indirect)(object*,object*,u32);
typedef void (*update)(object*,object*,u32,const box*,const void*,u32,u32);
#define REGION(dst,n,x,y,src,i,rect) SLOT(region,context,46)(context,dst,n,x,y,0,src,i,rect)
#define COPY(dst,src) SLOT(copy,context,47)(context,dst,src)
#define DRAW(obj,offset) SLOT(indirect,context,40)(context,obj,offset)
#define INDEXED(obj,offset) SLOT(indirect,context,39)(context,obj,offset)
#define MAP(dst,n,mode,m) SLOT(map_fn,context,14)(context,dst,n,mode,0,m)
#define UNMAP(dst,n) SLOT(unmap,context,15)(context,dst,n)

static const program transform={
    HEADER(33),{2,8,{{56,0,0,3,0,0xf0f},{72,0,0,3,1,0xf0f}},"POSITION","INSTANCE"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","COLOR"},
    0x52444853,132,{
        0x10040,33,
        0x0300005f,0x1010f2,0, 0x0300005f,0x1010f2,1,
        0x04000067,0x1020f2,0,1, 0x03000065,0x1020f2,1,
        0x07000000,0x102032,0,0x101e46,0,0x101e46,1,
        0x05000036,0x1020c2,0,0x101e46,0,
        0x05000036,0x1020f2,1,0x101e46,1,
        0x0100003e
    }
};
static const program paint={
    HEADER(22),{1,8,{{56,0,0,3,1,0xc0f}},"COLOR"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,88,{
        0x40,22, 0x03001062,0x1010f2,1, 0x03000065,0x1020f2,0,
        0x05000036,0x102032,0,0x1014e6,1,
        0x08000036,0x1020c2,0,0x4002,0,0,0x3e800000,0x3f800000,
        0x0100003e
    }
};
static element streams[]={{"position",0,2,0,0,0,0},{"instance",0,2,1,0,1,1}};
static const float points[][4]={
    {0},{0},{-.375f,.375f,.5f,1},{.375f,.375f,.5f,1},{-.375f,-.375f,.5f,1},
    {-.375f,-.375f,.5f,1},{.375f,.375f,.5f,1},{.375f,-.375f,.5f,1}
};
static const float instances[][4]={
    {0},{-.5f,.5f,1,0},{.5f,.5f,0,1},{-.5f,-.5f,1,1},{.5f,-.5f,0,0}
};
static const u16 indices[]={0xffff,0xffff,3,4,5,6,7,8};
static const u32 seed[20]={
    0,1,2,0, 0,0,0,0, 0xaaaaaaaa,0xbbbbbbbb, 0,0,0,0,0, 6,0,1,~0u,3
};
static u32 payload[20]={
    0x11223344,0x55667788, 6,2,2,1, 0,0, 6,2,1,~0u,3
};
static u32 expected[20]={
    0,1,2,0, 6,2,2,1, 0x112233aa,0xbbbb7788, 6,2,1,~0u,3, 6,0,1,~0u,3
};
static const initial mesh_data={points},index_data={indices},instance_data={instances},arg_data={seed};
static const buffer mesh_desc={sizeof(points),1,1},indices_desc={sizeof(indices),1,2};
static const buffer instance_desc={sizeof(instances),1,1},arg_desc={sizeof(seed),0,0,0,0x10};
static const buffer write_desc={sizeof(seed),3,0,0x10000},audit_desc={sizeof(seed),3,0,0x30000};
static const buffer malformed[]={
    {80,3,1,0x10000},{80,3,0,0},{80,3,0,0x20000,0x10},{80,2,1,0x10000,0x10}
};
static const texture target_desc={32,32,1,1,28,1,0,0,0x20};
static const texture stage_desc={32,32,1,1,28,1,0,3,0,0x20000};
static const texture layers_desc={64,64,2,2,28,1,0,3,0,0x30000};
static const viewport port={0,0,32,32,0,1};
static const float clear_color[]={0,0,0,1};
static const box first={8,0,0,24,1,1},second={32,0,0,52,1,1},odd={1,0,0,6,1,1};
static const box source_bad={72,0,0,81,1,1},empty_box={80,0,0,80,1,1};
static const box patch={1,1,0,17,17,1};
static const u32 colors[]={0xff4000ff,0xff40ff00,0xff40ffff,0xff400000};
static object *device,*context,*vb,*ib,*vs,*ps,*layout_obj,*tiles,*rt,*stage,*rtv,*layers;
static object *args,*upload,*audit,*other;

static int verify(object* image,u32 index,int shifted) {
    mapping mapped;
    if (MAP(image,index,1,&mapped) || !mapped.data || mapped.row<128) return 0;
    for (u32 y=0;y<32;++y) {
        const u32* row=(const u32*)((u8*)mapped.data+y*mapped.row);
        for (u32 x=0;x<32;++x) {
            u32 tx=x,ty=y,answer=0xffaa55cc;
            if (!shifted || (x>=8 && x<24 && y>=8 && y<24)) {
                if (shifted) { tx-=7; ty-=7; }
                // Tile radius = 3/8 of 16 pixels on each side of its center.
                answer=0xff000000;
                if ((tx&15)>=2 && (tx&15)<14 && (ty&15)>=2 && (ty&15)<14)
                    answer=colors[(ty/16)*2+tx/16];
            }
            if (row[x]!=answer) return 0;
        }
    }
    UNMAP(image,index);
    return 1;
}

int entry(u32 test) {
    if (test==13) {
        // Repeating each instance twice must give the same four tiles.
        // Odd base instances exercise the relative step counter.
        streams[1].step=2;
        payload[3]=payload[9]=expected[5]=expected[11]=4;
        test=0;
    }
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (BUFFER(arg_desc,arg_data,args)) return 2;
    buffer desc;
    SLOT(describe,args,10)(args,&desc);
    if (desc.size!=80 || desc.usage || desc.bind || desc.cpu || desc.misc!=0x10) return 3;
    for (u32 i=0;i<sizeof(malformed)/sizeof(*malformed);++i)
        if (!SLOT(make,device,3)(device,malformed+i,0,&other) || other) return 4;
    if (SLOT(make,device,3)(device,&write_desc,0,&upload) ||
        SLOT(make,device,3)(device,&audit_desc,0,&audit)) return 5;
    if (SLOT(shader,device,12)(device,&transform.magic,transform.size,0,&vs) ||
        SLOT(shader,device,15)(device,&paint.magic,paint.size,0,&ps) ||
        SLOT(make_layout,device,11)(device,streams,2,&transform.magic,transform.size,&layout_obj)) return 6;
    if (BUFFER(mesh_desc,mesh_data,vb) || BUFFER(indices_desc,index_data,ib) ||
        BUFFER(instance_desc,instance_data,tiles) || TEXTURE(target_desc,0,rt) ||
        TEXTURE(stage_desc,0,stage) || TEXTURE(layers_desc,0,layers) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 7;
    object* buffers[]={vb,tiles};
    u32 stride[]={16,16},offset[]={0,0};
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,2,buffers,stride,offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);

    mapping m,again;
    if (!MAP(args,0,1,&m) || !MAP(upload,0,1,&m) || !MAP(upload,0,3,&m) ||
        !MAP(audit,1,2,&m) || !MAP(audit,0,4,&m) || MAP(upload,0,2,&m) ||
        !m.data || m.row<80 || !MAP(upload,0,2,&again)) return 8;
    for (u32 i=0;i<20;++i) ((u32*)m.data)[i]=payload[i];
    if (test==4) REGION(args,0,16,0,upload,0,&first);
    UNMAP(upload,0);
    if (test==1) DRAW(vb,0);
    if (test==2) DRAW(args,2);
    if (test==3) INDEXED(args,64);
    if (test==5) REGION(args,0,68,0,upload,0,&first);
    if (test==6) REGION(args,0,0,0,upload,0,&source_bad);
    if (test==7) REGION(layers,4,0,0,rt,0,&patch);
    if (test>=8 && test<=10) {
        u32 bad[]={6,2,1,~0u,3};
        if (test==8) bad[3]=(u32)-4;
        if (test==9) bad[4]=4;
        if (test==10) bad[2]=~0u;
        SLOT(update,context,48)(context,args,0,&second,bad,0,0);
        INDEXED(args,32);
    }
    if (test==11) REGION(args,0,0,0,args,0,&first);
    if (test==12) REGION(layers,1,20,20,rt,0,&patch);
    if (test) return 9;

    REGION(args,0,0,0,upload,0,&empty_box); // no-op
    REGION(args,0,16,0,upload,0,&first);
    REGION(args,0,40,0,upload,0,&second);
    REGION(args,0,33,0,upload,0,&odd); // unaligned source/destination, five bytes
    COPY(audit,args);
    if (MAP(audit,0,3,&m) || !m.data) return 10;
    for (u32 i=0;i<20;++i) if (((u32*)m.data)[i]!=expected[i]) return 11;
    ((u32*)m.data)[7]=0x12345678;
    UNMAP(audit,0);
    if (MAP(audit,0,1,&m) || !m.data || ((u32*)m.data)[7]!=0x12345678) return 12;
    UNMAP(audit,0);

    DRAW(args,0); // zero vertices
    INDEXED(args,60); // zero instances
    SLOT(clear,context,50)(context,rtv,clear_color);
    DRAW(args,16);
    INDEXED(args,40);
    COPY(stage,rt);
    if (!verify(stage,0,0)) return 13;
    if (MAP(layers,3,2,&m) || !m.data || m.row<128) return 14;
    for (u32 y=0;y<32;++y) for (u32 x=0;x<32;++x)
        ((u32*)((u8*)m.data+y*m.row))[x]=0xffaa55cc;
    UNMAP(layers,3);
    REGION(layers,3,8,8,rt,0,&patch);
    REGION(layers,1,0,0,layers,3,0); // same texture, different array layer
    if (!verify(layers,3,1) || !verify(layers,1,1)) return 15;
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(tiles) || DROP(layout_obj) || DROP(vs) || DROP(ps) ||
        DROP(rtv) || DROP(rt) || DROP(stage) || DROP(layers) || DROP(args) || DROP(upload) ||
        DROP(audit) || DROP(context) || DROP(device)) return 16;
    return PRINT("D3D11 indirect verified 3072 pixels and 80 argument bytes\n") ? 0 : 17;
}
