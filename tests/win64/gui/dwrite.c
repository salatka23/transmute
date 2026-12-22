// Independent guest-side DirectWrite ABI. Uniform line spacing fixes exact
// vertical answers without relying on any particular installed glyph widths.
#include "api.h"
int _fltused;

typedef struct { u32 first; u16 second,third; u8 rest[8]; } guid;
typedef struct {
    float left,top,width,full,height,box_width,box_height;
    u32 depth,lines;
} metrics;
typedef struct { u32 length,spaces,newline; float height,baseline; int trimmed; } line;
typedef struct { float width; u16 length,flags; } cluster;
typedef struct { u32 start,length; float x,y,width,height; u32 level; int text,trimmed; } hit;
_Static_assert(sizeof(guid)==16 && sizeof(metrics)==36 && sizeof(line)==24 &&
               sizeof(cluster)==8 && sizeof(hit)==36,"DirectWrite wire sizes");

static const guid factory_id={0xb859ee5a,0xd838,0x4b5b,{0xa2,0xe8,0x1a,0xdc,0x7d,0x93,0xdb,0x48}};
static const guid format_id={0x9c906818,0x31d7,0x4fd3,{0xa1,0x51,0x7c,0x5e,0x22,0x5d,0xb5,0x5a}};
static const guid layout_id={0x53737037,0x6d14,0x410b,{0x9b,0xfe,0x0b,0x18,0x2b,0xb7,0x09,0x61}};
static const guid unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}}, invalid={0xfeedface};
IMPORT u32 DWriteCreateFactory(u32,const guid*,handle*);
typedef u32 (*query)(handle,const guid*,handle*);
typedef u32 (*get)(handle);
typedef float (*real)(handle);
typedef u32 (*set)(handle,u32);
typedef u32 (*set_real)(handle,float);
typedef u32 (*make_format)(handle,const u16*,handle,u32,u32,u32,float,const u16*,handle*);
typedef u32 (*make_layout)(handle,const u16*,u32,handle,float,float,handle*);
typedef u32 (*spacing)(handle,u32,float,float);
typedef u32 (*get_string)(handle,u16*,u32);
typedef u32 (*measure)(handle,metrics*);
typedef u32 (*measure_floats)(handle,float*);
typedef u32 (*array)(handle,void*,u32,u32*);
typedef u32 (*point)(handle,float,float,int*,int*,hit*);
typedef u32 (*position)(handle,u32,int,float*,float*,hit*);
typedef u32 (*range)(handle,u32,u32,float,float,hit*,u32,u32*);
#define SLOT(kind,obj,i) ((kind)(*(void***)(obj))[i])
#define RELEASE(obj) SLOT(get,obj,2)(obj)
#define BUFFER 0x8007007au
#define BAD 0x80070057u
#define NOSUCH 0x80004002u

static handle factory,format,layout,other;
static u16 name[20];
static metrics size;
static line lines[4];
static cluster clusters[16];
static hit boxes[8];
static u32 count;
static int trailing,inside;
static float x,y,overhang[4],minimum;
static const u16 composed[]={'x',0x301,0xd83d,0xde80};
static const u16 hebrew[]={0x5d0,0x5d1,0x5d2};
static const u16 embedded[]={'X',0,'Y'};

int entry(void) {
    other=(handle)1;
    if (DWriteCreateFactory(0,&invalid,&other)!=NOSUCH || other ||
        DWriteCreateFactory(0,&factory_id,&factory) || !factory ||
        DWriteCreateFactory(0,&factory_id,&other) || factory!=other || RELEASE(other)!=1) return 1;
    if (SLOT(query,factory,0)(factory,&unknown,&other) || other!=factory || RELEASE(other)!=1 ||
        SLOT(query,factory,0)(factory,&format_id,&other)!=NOSUCH || other) return 2;
    if (DWriteCreateFactory(1,&factory_id,&other) || other==factory || RELEASE(other) ||
        DWriteCreateFactory(0,&factory_id,0)!=0x80004003u ||
        DWriteCreateFactory(2,&factory_id,&other) || !other || other==factory || RELEASE(other) || // any other type is isolated
        DWriteCreateFactory(0,(const guid*)1,&other)!=0x80004003u || other) return 19;
    make_format create=SLOT(make_format,factory,15);
    if (create(factory,W("Menlo"),0,400,0,5,-4,W("en-US"),&format)!=BAD || format ||
        create(factory,W("Menlo"),0,400,0,5,14,W("en-US"),&format) || !format) return 3;
    if (SLOT(get,format,20)(format)!=5 || SLOT(get_string,format,21)(format,name,5)!=BUFFER ||
        SLOT(get_string,format,21)(format,name,6) || name[0]!='M' || name[4]!='o' || name[5] ||
        SLOT(get,format,22)(format)!=400 || SLOT(real,format,25)(format)!=14 ||
        SLOT(get,format,26)(format)!=5 || SLOT(get_string,format,27)(format,name,6) ||
        name[2]!='-' || name[4]!='s') return 4; // locale names are stored in lower case
    if (SLOT(set,format,3)(format,99)!=BAD || SLOT(set,format,5)(format,1) ||
        SLOT(spacing,format,10)(format,1,24,18)) return 5;
    make_layout make=SLOT(make_layout,factory,18);
    if (make(factory,W("bad"),3,format,-1,50,&layout)!=BAD || layout ||
        make(factory,W("AB  \r\nZ"),7,format,400,120,&layout) || !layout) return 6;
    if (SLOT(query,layout,0)(layout,&layout_id,&other) || other!=layout || RELEASE(other)!=1 ||
        SLOT(query,layout,0)(layout,&format_id,&other) || !other || other==layout || // its format is an interface of its own
        SLOT(get,other,20)(other)!=5 || SLOT(get,layout,1)(layout)!=3 || RELEASE(other)!=2 || RELEASE(layout)!=1) return 7;
    // The layout captures the original format. Later changes are isolated.
    if (SLOT(spacing,format,10)(format,1,17,13) ||
        SLOT(real,layout,42)(layout)!=400 || SLOT(real,layout,43)(layout)!=120 ||
        SLOT(measure,layout,60)(layout,&size) || size.left!=0 || size.top!=0 ||
        size.height!=48 || size.box_width!=400 || size.box_height!=120 || size.depth!=1 ||
        size.lines!=2 || !(size.full>size.width && size.width>0)) return 8;
    if (SLOT(measure_floats,layout,61)(layout,overhang) ||
        !(overhang[1]<0 && overhang[2]<-300 && overhang[3]<-50)) return 20;
    array get_lines=SLOT(array,layout,59), get_clusters=SLOT(array,layout,62);
    if (get_lines(layout,0,0,&count)!=BUFFER || count!=2 ||
        get_lines(layout,lines,1,&count)!=BUFFER || count!=2 || lines[0].length!=6 ||
        get_lines(layout,lines,4,&count) || lines[0].length!=6 || lines[0].spaces!=4 ||
        lines[0].newline!=2 || lines[0].baseline!=18 || lines[0].height!=24 ||
        lines[1].length!=1 || lines[1].spaces || lines[1].newline || lines[1].trimmed) return 9;
    if (get_clusters(layout,0,0,&count)!=BUFFER || count<6 || count>7 ||
        get_clusters(layout,clusters,16,&count) || clusters[0].length!=1 ||
        !(clusters[0].width>0) || !(clusters[2].flags&2) || (clusters[4].flags&4) || !(clusters[5].flags&4)) return 10; // of CR LF only LF ends the line
    position locate=SLOT(position,layout,65);
    point pick=SLOT(point,layout,64);
    if (locate(layout,0,0,&x,&y,boxes) || x!=0 || y!=0 || boxes[0].start ||
        boxes[0].length!=1 || !boxes[0].text || boxes[0].height!=24 ||
        locate(layout,0,1,&x,&y,boxes) || x!=clusters[0].width || y!=0 ||
        pick(layout,x*.75f,1,&trailing,&inside,boxes) || !trailing || !inside || boxes[0].start ||
        pick(layout,-20,25,&trailing,&inside,boxes) || inside || trailing ||
        boxes[0].start!=6 || boxes[0].y!=24) return 11;
    range hit_range=SLOT(range,layout,66);
    if (hit_range(layout,0,7,10,20,0,0,&count)!=BUFFER || count!=2 ||
        hit_range(layout,0,7,10,20,boxes,8,&count) || count!=2 ||
        boxes[0].x!=10 || boxes[0].y!=20 || boxes[1].x!=10 || boxes[1].y!=44 ||
        boxes[1].start!=6 || boxes[1].length!=1) return 12;
    if (SLOT(set,layout,4)(layout,2) || SLOT(set,layout,3)(layout,2) ||
        SLOT(set_real,layout,28)(layout,300) || SLOT(set_real,layout,29)(layout,150) ||
        SLOT(measure,layout,60)(layout,&size) || size.top!=51 || !(size.left>0) ||
        size.box_width!=300 || size.box_height!=150 || RELEASE(layout)) return 13;
    if (make(factory,composed,4,format,100,80,&layout) ||
        get_clusters(layout,clusters,16,&count) || count!=2 ||
        clusters[0].length!=2 || clusters[1].length!=2 ||
        locate(layout,3,0,&x,&y,boxes) || boxes[0].start!=2 || boxes[0].length!=2 ||
        RELEASE(layout)) return 14;
    if (make(factory,embedded,3,format,100,80,&layout) ||
        get_lines(layout,lines,4,&count) || count!=1 || lines[0].length!=3 ||
        RELEASE(layout)) return 15;
    if (make(factory,W(""),0,format,100,80,&layout) || SLOT(measure,layout,60)(layout,&size) ||
        size.width!=0 || size.height!=17 || size.lines!=1 || RELEASE(layout)) return 16;
    // An RTL paragraph starts at the right edge. Advancing one logical
    // character moves the caret left, ending at the left of the final glyph.
    if (SLOT(set,format,6)(format,1) || make(factory,hebrew,3,format,100,80,&layout) ||
        SLOT(measure,layout,60)(layout,&size) || size.depth<2 || !(size.left>0) ||
        locate(layout,0,0,&x,&y,boxes) || !(boxes[0].level&1) || !(x>99.9f && x<100.1f) ||
        locate(layout,0,1,&x,&y,boxes) || !(x<99.9f) ||
        locate(layout,3,0,&x,&y,boxes) || !(x>size.left-0.1f && x<size.left+0.1f) ||
        RELEASE(layout) || SLOT(set,format,6)(format,0)) return 22;
    // Whole-word wrapping can exceed a one-DIP box. DetermineMinWidth
    // must keep reporting the unbroken width once emergency wrapping starts.
    if (SLOT(set,format,5)(format,3) || make(factory,W("XYZ"),3,format,1,100,&layout) ||
        SLOT(measure,layout,60)(layout,&size) || size.lines!=1 || !(size.width>1) ||
        SLOT(measure_floats,layout,63)(layout,&minimum) || minimum!=size.width ||
        SLOT(set,layout,5)(layout,2) || SLOT(measure,layout,60)(layout,&size) || size.lines!=3 ||
        SLOT(measure_floats,layout,63)(layout,&x) || x!=minimum || RELEASE(layout)) return 21;
    if (SLOT(set,format,5)(format,0) || make(factory,W("XYZ"),3,format,1,100,&layout) ||
        RELEASE(format) || RELEASE(factory) || SLOT(measure,layout,60)(layout,&size) ||
        size.lines!=3 || size.height!=51 || RELEASE(layout)) return 17;
    return PRINT("DirectWrite layout and hit tests OK\n") ? 0 : 18;
}
