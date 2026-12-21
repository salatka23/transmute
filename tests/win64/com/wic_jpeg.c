#include "wic.h"
int _fltused;

static const Id jpeg={0x19e4a5aa,0x5662,0x4fc5,{0xa0,0xc0,0x17,0x58,0x02,0x8e,0x10,0x57}};
static const Id gray=FORMAT(8);
static Imaging* factory;

static D check_file(const W* name,IdRef native,B b,B g,B r) {
    Decoder* d=0;
    CHECK(!factory->v->file(factory,name,0,0x80000000u,1,&d) && d);
    Id id;
    CHECK(!d->v->format(d,&id) && same_id(&id,&jpeg));
    Source* frame=0;
    CHECK(!d->v->frame(d,0,&frame) && frame && !d->v->base.release(d));
    D x=0,y=0;
    CHECK(!frame->v->size(frame,&x,&y) && x==8 && y==8);
    CHECK(!frame->v->format(frame,&id) && same_id(&id,native));
    double dx=0,dy=0;
    CHECK(!frame->v->resolution(frame,&dx,&dy) && dx==120 && dy==80);
    Converter* converter=0;
    CHECK(!factory->v->converter(factory,&converter));
    CHECK(!converter->v->initialize(converter,frame,&bgra,0,0,0,0));
    CHECK(!frame->v->base.release(frame));
    Source* source=(Source*)converter;
    B pixels[8*32];
    CHECK(!source->v->copy(source,0,32,sizeof(pixels),pixels));
    for (D i=0;i<sizeof(pixels);i+=4) {
        CHECK(pixels[i]+1>=b && pixels[i]<=b+1 && pixels[i+1]+1>=g && pixels[i+1]<=g+1);
        CHECK(pixels[i+2]+1>=r && pixels[i+2]<=r+1 && pixels[i+3]==255);
    }
    CHECK(!source->v->base.release(source));
    return 0;
}

static D invalid_file(const W* name,D code) {
    Decoder* d=(Decoder*)1;
    return factory->v->file(factory,name,0,0x80000000u,0,&d)==code && !d;
}

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    CHECK(!CoCreateInstance(&wic_id,0,1,&imaging_id,(H*)&factory));
    D status=check_file(L"C:\\color.jpg",&bgr,139,99,74);
    if (status) return status;
    status=check_file(L"C:\\gray.jpg",&gray,64,64,64);
    if (status) return status;
    CHECK(invalid_file(L"C:\\truncated.jpg",BAD_IMAGE));
    CHECK(invalid_file(L"C:\\huge.jpg",IMAGE_OUT_OF_RANGE));
    CHECK(invalid_file(L"C:\\quant.jpg",BAD_IMAGE));
    CHECK(invalid_file(L"C:\\table.jpg",BAD_IMAGE));
    CHECK(invalid_file(L"C:\\scan.jpg",BAD_IMAGE));
    CHECK(invalid_file(L"C:\\unknown.jpg",0x88982f81u));
    Encoder* encoder=0;
    CHECK(!factory->v->encoder(factory,&jpeg,0,&encoder));
    Id format;
    CHECK(!encoder->v->container(encoder,&format) && same_id(&format,&jpeg));
    Stream* output=0;
    CHECK(!CreateStreamOnHGlobal(0,1,&output));
    CHECK(!encoder->v->initialize(encoder,output,2));
    EncodeFrame* frame=0;
    CHECK(!encoder->v->new_frame(encoder,&frame,0));
    CHECK(!frame->v->initialize(frame,0));
    CHECK(!frame->v->size(frame,16,16) && !frame->v->resolution(frame,120,80));
    format=bgra;
    CHECK(!frame->v->format(frame,&format) && same_id(&format,&bgr));
    B row[48];
    for (D x=0;x<48;++x) row[x]=128;
    CHECK(FAILED(frame->v->write(frame,1,47,48,row)));
    for (D y=0;y<16;++y) CHECK(!frame->v->write(frame,1,48,48,row));
    CHECK(!frame->v->commit(frame) && !encoder->v->commit(encoder));
    CHECK(!frame->v->base.release(frame) && !encoder->v->base.release(encoder));
    Stat stat;
    CHECK(!output->v->stat(output,&stat,1) && stat.size>=80 && stat.size<=8192);
    H handle=0;
    CHECK(!GetHGlobalFromStream(output,&handle) && handle);
    const B* data=GlobalLock(handle);
    D n=0;
    CHECK(data && WriteFile(GetStdHandle(-11),data,(D)stat.size,&n,0) && n==stat.size);
    GlobalUnlock(handle);
    CHECK(!output->v->release(output) && !factory->v->base.release(factory));
    CoUninitialize();
    return 0;
}
