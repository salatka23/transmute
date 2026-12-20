#include "wic.h"
int _fltused=1;

#define WRONG_STATE 0x88982f04u
#define STREAM_WRITE 0x88982f71u
#define WIC_GUID(n) {n,0xa8f2,0x4877,{0xba,0x0a,0xfd,0x2b,0x66,0x45,0xfb,0x94}}
static const Id encoder_id=WIC_GUID(0x103),frame_id=WIC_GUID(0x105);
static const B pixels[]={
    0,0,255,255, 0,255,0,255, 255,0,0,255, 0xfe,0xed,0xfe,0xed,
    86,52,18,255, 153,102,51,128, 55,66,77,0
};
static Imaging* factory;
static Encoder* current;
static D refs=1, wrote, dropped;
static D retain(H self) { return ++refs; }
static D release(H self) {
    WicStream* stream=0;
    if (!factory->v->stream(factory,&stream) && stream && !stream->v->base.release(stream)) ++dropped;
    return --refs;
}
static D short_write(H self,const void* source,D count,D* actual) {
    if (count && current->v->commit(current)==WRONG_STATE && !current->v->base.release(current)) ++wrote;
    *actual=count-1;
    return 0;
}
static const StreamTable sink_methods={.retain=retain,.release=release,.write=short_write};
static B encoded[4096];

static D image(D source) {
    Stream* output=0;
    CHECK(!CreateStreamOnHGlobal(0,1,&output));
    Encoder* encoder=0;
    CHECK(!factory->v->encoder(factory,&png_id,0,&encoder));
    H alias=0;
    CHECK(!encoder->v->base.query(encoder,&encoder_id,&alias) && alias==encoder);
    CHECK(encoder->v->base.release(encoder)==1);
    Id container;
    CHECK(!encoder->v->container(encoder,&container) && same_id(&container,&png_id));
    EncodeFrame* frame=(EncodeFrame*)1;
    CHECK(FAILED(encoder->v->new_frame(encoder,&frame,0)) && !frame);
    CHECK(FAILED(encoder->v->initialize(encoder,output,3)));
    CHECK(!encoder->v->initialize(encoder,output,2));
    CHECK(encoder->v->initialize(encoder,output,0)==WRONG_STATE);
    CHECK(!encoder->v->new_frame(encoder,&frame,0) && frame);
    CHECK(!frame->v->base.query(frame,&frame_id,&alias) && alias==frame);
    CHECK(frame->v->base.release(frame)==1);
    CHECK(FAILED(frame->v->size(frame,3,2)));
    CHECK(!frame->v->initialize(frame,0));
    CHECK(frame->v->initialize(frame,0)==WRONG_STATE);
    CHECK(FAILED(frame->v->resolution(frame,0,96.0)));
    CHECK(!frame->v->resolution(frame,96.0,96.0));
    CHECK(encoder->v->commit(encoder)==WRONG_STATE);
    if (!source) {
        CHECK(frame->v->size(frame,65535,65535)==IMAGE_OUT_OF_RANGE);
        CHECK(!frame->v->size(frame,3,2));
        Id format=unknown_id;
        CHECK(!frame->v->format(frame,&format) && same_id(&format,&bgra));
        CHECK(FAILED(frame->v->write(frame,2,11,28,pixels)));
        CHECK(frame->v->write(frame,2,16,27,pixels)==INSUFFICIENT);
        CHECK(FAILED(frame->v->write(frame,2,0xfffffff0,0xffffffff,pixels)));
        CHECK(FAILED(frame->v->write(frame,1,16,16,(B*)1)));
        CHECK(!frame->v->write(frame,1,16,16,pixels));
        CHECK(frame->v->commit(frame)==WRONG_STATE);
        CHECK(FAILED(frame->v->write(frame,2,16,28,pixels)));
        CHECK(!frame->v->write(frame,1,12,12,pixels+16));
    } else {
        Bitmap* bitmap=0;
        CHECK(!factory->v->memory(factory,3,2,&bgra,16,sizeof(pixels),pixels,&bitmap));
        Rect rect={2,0,2,2};
        CHECK(FAILED(frame->v->source(frame,bitmap,&rect)));
        rect.x=1;
        CHECK(!frame->v->source(frame,bitmap,&rect));
        CHECK(!bitmap->v->source.base.release(bitmap));
    }
    CHECK(!frame->v->commit(frame));
    CHECK(frame->v->commit(frame)==WRONG_STATE);
    CHECK(!frame->v->base.release(frame));
    CHECK(!encoder->v->commit(encoder));
    CHECK(encoder->v->commit(encoder)==WRONG_STATE);
    CHECK(!encoder->v->base.release(encoder));
    Stat stat;
    CHECK(!output->v->stat(output,&stat,1) && stat.size>40 && stat.size<=sizeof(encoded));
    CHECK(!output->v->seek(output,0,0,0));
    D bytes=0;
    CHECK(!output->v->read(output,encoded,(D)stat.size,&bytes) && bytes==stat.size);
    CHECK(!output->v->release(output));
    D n;
    CHECK(WriteFile(GetStdHandle(-11),&bytes,4,&n,0) && n==4);
    CHECK(WriteFile(GetStdHandle(-11),encoded,bytes,&n,0) && n==bytes);
    return 0;
}

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    CHECK(!CoCreateInstance(&wic_id,0,1,&imaging_id,(H*)&factory));
    D error=image(0);
    if (error) return error;
    error=image(1);
    if (error) return error;
    Encoder* missing=(Encoder*)1;
    CHECK(FAILED(factory->v->encoder(factory,&unknown_id,0,&missing)) && !missing);
    Stream output={&sink_methods};
    CHECK(!factory->v->encoder(factory,&png_id,0,&current));
    CHECK(!current->v->initialize(current,&output,0) && refs==2);
    EncodeFrame* frame=0;
    CHECK(!current->v->new_frame(current,&frame,0));
    CHECK(!frame->v->initialize(frame,0));
    CHECK(!frame->v->size(frame,3,2));
    Id format=bgra;
    CHECK(!frame->v->format(frame,&format));
    CHECK(!frame->v->write(frame,2,16,sizeof(pixels),pixels));
    CHECK(!frame->v->commit(frame) && !frame->v->base.release(frame));
    CHECK(current->v->commit(current)==STREAM_WRITE && wrote==1 && dropped==1 && refs==1);
    CHECK(!factory->v->base.release(factory));
    CoUninitialize();
    return 0;
}
