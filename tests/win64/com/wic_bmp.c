#include "wic.h"
int _fltused;

static const Id container={0x0af1d87e,0xfcfe,0x4188,{0xbd,0xeb,0xa7,0x90,0x64,0x71,0xcb,0xe3}};
static const Id bgrx=FORMAT(14);
static const B colors[]={10,20,30,40,50,60,70,80,90,101,102,103,104,105,106,107,108,109};
static const B alpha[]={255,96,0,32,14,254};
static Imaging* factory;

static D check_file(const W* name,IdRef native,D use_alpha) {
    Decoder* d=0;
    CHECK(!factory->v->file(factory,name,0,0x80000000u,1,&d) && d);
    Id id;
    CHECK(!d->v->format(d,&id) && same_id(&id,&container));
    D count=0,x=0,y=0;
    CHECK(!d->v->count(d,&count) && count==1);
    Source* frame=0;
    CHECK(!d->v->frame(d,0,&frame) && frame && !d->v->base.release(d));
    CHECK(!frame->v->size(frame,&x,&y) && x==3 && y==2);
    CHECK(!frame->v->format(frame,&id) && same_id(&id,native));
    double dx=0,dy=0;
    CHECK(!frame->v->resolution(frame,&dx,&dy) && dx>101.59 && dx<101.61 && dy>50.79 && dy<50.81);
    Converter* converter=0;
    CHECK(!factory->v->converter(factory,&converter));
    CHECK(!converter->v->initialize(converter,frame,&bgra,0,0,0,0));
    CHECK(!frame->v->base.release(frame));
    Source* source=(Source*)converter;
    B pixels[31];
    for (D i=0;i<31;++i) pixels[i]=0x55;
    CHECK(source->v->copy(source,0,16,27,pixels)==INSUFFICIENT);
    CHECK(!source->v->copy(source,0,16,28,pixels));
    for (D i=0;i<6;++i) {
        const D at=16*(i/3)+4*(i%3);
        for (D j=0;j<3;++j) CHECK(pixels[at+j]==colors[3*i+j]);
        CHECK(pixels[at+3]==(use_alpha ? alpha[i] : 255));
    }
    CHECK(pixels[12]==0x55 && pixels[15]==0x55 && pixels[28]==0x55 && pixels[30]==0x55);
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
    D status=check_file(L"C:\\rows.bmp",&bgr,0);
    if (status) return status;
    status=check_file(L"C:\\legacy.bmp",&bgrx,0);
    if (status) return status;
    status=check_file(L"C:\\alpha.bmp",&bgra,1);
    if (status) return status;
    CHECK(invalid_file(L"C:\\short.bmp",BAD_IMAGE));
    CHECK(invalid_file(L"C:\\dimensions.bmp",IMAGE_OUT_OF_RANGE));
    CHECK(invalid_file(L"C:\\overlap.bmp",BAD_IMAGE));
    CHECK(invalid_file(L"C:\\offset.bmp",BAD_IMAGE));
    CHECK(invalid_file(L"C:\\compression.bmp",0x88982f81u));
    Encoder* encoder=0;
    CHECK(!factory->v->encoder(factory,&container,0,&encoder));
    Id format;
    CHECK(!encoder->v->container(encoder,&format) && same_id(&format,&container));
    Stream* output=0;
    CHECK(!CreateStreamOnHGlobal(0,1,&output));
    CHECK(!encoder->v->initialize(encoder,output,2));
    EncodeFrame* frame=0;
    CHECK(!encoder->v->new_frame(encoder,&frame,0));
    CHECK(!frame->v->initialize(frame,0));
    CHECK(!frame->v->size(frame,3,2) && !frame->v->resolution(frame,101.6,50.8));
    format=bgr;
    CHECK(!frame->v->format(frame,&format) && same_id(&format,&bgr));
    CHECK(FAILED(frame->v->write(frame,2,8,18,colors)));
    CHECK(!frame->v->write(frame,2,9,18,colors));
    CHECK(!frame->v->commit(frame) && !encoder->v->commit(encoder));
    CHECK(!frame->v->base.release(frame) && !encoder->v->base.release(encoder));
    Stat stat;
    CHECK(!output->v->stat(output,&stat,1) && stat.size>=78 && stat.size<1024);
    B result[1024];
    D got=0,n=0;
    CHECK(!output->v->seek(output,0,0,0) && !output->v->read(output,result,(D)stat.size,&got));
    CHECK(got==stat.size && WriteFile(GetStdHandle(-11),result,got,&n,0) && n==got);
    CHECK(!output->v->release(output) && !factory->v->base.release(factory));
    CoUninitialize();
    return 0;
}
