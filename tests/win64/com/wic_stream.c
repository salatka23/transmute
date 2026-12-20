#include "wic.h"
#include "wic_sample.h"

#define WRONG_STATE 0x88982f04u
#define NOT_INITIALIZED 0x88982f0cu
#define MEDIUM_FULL 0x80030070u
static const Id wic_stream={0x135ff860,0x22b7,0x4ddf,{0xb0,0xf6,0x21,0x8f,0x4f,0x29,0x9a,0x43}};

static D refs=1, reads, nested;
static Imaging* factory;
static WicStream* revoke;
static D retain(H self) {
    if (revoke) {
        WicStream* previous=revoke;
        revoke=0;
        previous->v->base.release(previous);
    }
    return ++refs;
}
static D release(H self) {
    WicStream* stream=0;
    if (!factory->v->stream(factory,&stream) && stream && !stream->v->base.release(stream)) ++nested;
    return --refs;
}
static D read_some(H self,void* out,D count,D* actual) {
    if (!count || !out) return BAD_POINTER;
    ++reads;
    *(B*)out=0x6a;
    *actual=1;
    return count>1;
}
static const StreamTable table={.retain=retain,.release=release,.read=read_some};

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    CHECK(!CoCreateInstance(&wic_id,0,1,&imaging_id,(H*)&factory));
    WicStream* view=0;
    CHECK(!factory->v->stream(factory,&view) && view);
    const WicStreamV* methods=view->v;
    const StreamTable* v=&methods->base;
    const IdRef ids[]={&iunknown,&istream,&isequential,&wic_stream};
    for (D i=0;i<4;++i) {
        H alias=0;
        CHECK(!v->query(view,ids[i],&alias) && alias==view);
        CHECK(v->release(view)==1);
    }
    H handle=(H)1;
    CHECK(FAILED(GetHGlobalFromStream(view,&handle)) && !handle);
    B output[32]={0};
    D count=0;
    CHECK(v->read(view,output,1,&count)==NOT_INITIALIZED);
    CHECK(FAILED(methods->memory(view,0,16)));
    CHECK(FAILED(methods->memory(view,(B*)-3,8)));
    B data[]="0123456789ABCDEF";
    CHECK(!methods->memory(view,data,16));
    CHECK(methods->memory(view,data,16)==WRONG_STATE);
    data[2]='x';
    CHECK(!v->read(view,output,4,&count) && count==4 && output[2]=='x');
    Stat stat;
    CHECK(!v->stat(view,&stat,1) && stat.type==2 && stat.size==16);
    CHECK(FAILED(v->size(view,17)));
    CHECK(!v->seek(view,-2,2,0));
    count=9;
    CHECK(v->write(view,"abc",3,&count)==MEDIUM_FULL && !count && data[14]=='E');
    CHECK(!v->write(view,"XY",2,&count) && count==2 && data[14]=='X' && data[15]=='Y');
    CHECK(v->read(view,output,1,&count)==1 && !count);
    CHECK(!v->seek(view,1,0,0));
    CHECK(!v->write(view,data,6,0)); // overlapping source and destination, as memmove
    CHECK(data[1]=='0' && data[3]=='x' && data[6]=='5');

    WicStream *region=0,*window=0;
    CHECK(!factory->v->stream(factory,&region));
    CHECK(!factory->v->stream(factory,&window));
    CHECK(FAILED(region->v->region(region,view,~(U)0,4)));
    CHECK(!region->v->region(region,view,3,7));
    CHECK(!window->v->region(window,region,2,3));
    CHECK(!v->stat(window,&stat,1) && stat.size==3);
    CHECK(!v->write(window,"QRS",3,&count) && count==3);
    CHECK(FAILED(v->write(window,"X",1,&count)) && !count && data[8]=='8');
    U cursor=0;
    CHECK(!v->seek(view,0,1,&cursor) && cursor==7);
    CHECK(!v->seek(region,0,1,&cursor) && cursor==0);
    CHECK(v->read(region,output,8,&count)==1 && count==7 && output[2]=='Q' && output[4]=='S');
    Stream* clone=0;
    CHECK(!v->clone(region,&clone));
    v->release(view);
    v->release(region);
    v->release(window);
    CHECK(!clone->v->seek(clone,0,0,0));
    CHECK(!clone->v->write(clone,"!",1,0) && data[3]=='!');
    CHECK(!clone->v->release(clone));

    // Keep an HGLOBAL view live after the source stream moves and the
    // application gives up its last explicit reference to the source.
    Stream* movable=0;
    CHECK(!CreateStreamOnHGlobal(0,1,&movable));
    CHECK(!movable->v->write(movable,data,16,&count) && count==16);
    CHECK(!factory->v->stream(factory,&region));
    CHECK(!region->v->region(region,movable,5,3));
    CHECK(!movable->v->size(movable,0x5000));
    CHECK(movable->v->release(movable)==1);
    CHECK(!region->v->base.read(region,output,3,&count) && count==3);
    CHECK(output[0]=='Q' && output[1]=='R' && output[2]=='S');
    CHECK(!region->v->base.release(region));

    CHECK(!factory->v->stream(factory,&view));
    CHECK(!view->v->memory(view,(B*)sample,sizeof(sample)));
    Decoder* decoder=0;
    CHECK(!factory->v->decode(factory,view,0,1,&decoder));
    CHECK(!view->v->base.release(view));
    Source* frame=0;
    CHECK(!decoder->v->frame(decoder,0,&frame) && !decoder->v->base.release(decoder));
    Rect rect={2,1,1,1};
    CHECK(!frame->v->copy(frame,&rect,4,4,output));
    CHECK(output[0]==55 && output[1]==66 && output[2]==77 && !output[3]);
    CHECK(!frame->v->base.release(frame));

    // The application owns the buffer. Revoking a later 4 KiB page must
    // leave the stream position and output guard bytes unchanged.
    B* page=VirtualAlloc(0,8192,0x3000,4);
    CHECK(page && !factory->v->stream(factory,&view));
    CHECK(!view->v->memory(view,page+4092,8));
    D old;
    CHECK(VirtualProtect(page+4096,4096,1,&old));
    CHECK(view->v->base.read(view,output,8,&count)==STG_INVALID_POINTER && count==0 && output[0]==55);
    CHECK(view->v->base.write(view,data,8,&count)==STG_INVALID_POINTER && !count && page[4092]==0);
    CHECK(!view->v->base.seek(view,0,1,&cursor) && cursor==0);
    CHECK(!view->v->base.release(view) && VirtualFree(page,0,0x8000));

    CHECK(!factory->v->stream(factory,&view));
    CHECK(FAILED(view->v->stream(view,view)));
    Stream external={&table};
    CHECK(!view->v->stream(view,&external) && refs==2);
    CHECK(view->v->base.read(view,output+4,3,&count)==1 && count==1 && output[4]==0x6a && reads==1);
    CHECK(!view->v->base.release(view) && refs==1 && nested==1);
    CHECK(!factory->v->stream(factory,&revoke));
    CHECK(revoke->v->stream(revoke,&external)==WRONG_STATE && !revoke && refs==1 && nested==2);
    CHECK(!factory->v->base.release(factory));
    CoUninitialize();
    CHECK(WriteFile(GetStdHandle(-11),data,16,&count,0) && count==16);
    CHECK(WriteFile(GetStdHandle(-11),output,5,&count,0) && count==5);
    return 0;
}
