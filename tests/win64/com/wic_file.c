#include "wic.h"
int _fltused=1;

#define READ 0x80000000u
#define WRITE 0x40000000u
#define WRONG_STATE 0x88982f04u
#define MISSING 0x80070002u
#define SHARING 0x80070020u
#define DENIED 0x80030005u
#define INVALID 0x80070057u
static const W image[]=L"C:\\Images\\Δοκιμή 🐝.png";
static const W missing[]=L"C:\\Images\\missing.png";
static const W malformed[]=L"C:\\Images\\broken.png";
static const W redirect[]=L"C:\\link\\escape.png";
static const B pixels[]={
    0,0,255,255, 0,255,0,255, 255,0,0,255,
    86,52,18,255, 153,102,51,128, 55,66,77,0
};
API D SHCreateStreamOnFileW(const W*,D,Stream**);
static Imaging* factory;

static D save(void) {
    WicStream* output=0;
    CHECK(!factory->v->stream(factory,&output));
    const WicStreamV* methods=output->v;
    CHECK(methods->filename(output,missing,READ)==MISSING);
    CHECK(FAILED(methods->filename(output,redirect,WRITE)));
    CHECK(FAILED(methods->filename(output,L"C:\\..\\none\\escape.png",WRITE)));
    CHECK(FAILED(methods->filename(output,(W*)1,READ)));
    CHECK(methods->filename(output,image,3)==INVALID);
    CHECK(!methods->filename(output,image,WRITE));
    CHECK(methods->filename(output,missing,WRITE)==WRONG_STATE);
    CHECK(methods->memory(output,(B*)pixels,sizeof(pixels))==WRONG_STATE);
    B first; D count=1;
    CHECK(methods->base.read(output,&first,1,&count)==DENIED && !count);
    Encoder* encoder=0;
    EncodeFrame* frame=0;
    CHECK(!factory->v->encoder(factory,&png_id,0,&encoder));
    CHECK(!encoder->v->initialize(encoder,output,2));
    CHECK(methods->base.release(output)==1);
    Stream* writer=(Stream*)1;
    CHECK(SHCreateStreamOnFileW(image,0x41,&writer)==SHARING && !writer);
    CHECK(!encoder->v->new_frame(encoder,&frame,0));
    CHECK(!frame->v->initialize(frame,0));
    CHECK(!frame->v->size(frame,3,2));
    CHECK(!frame->v->resolution(frame,96.0,96.0));
    Id format=bgra;
    CHECK(!frame->v->format(frame,&format) && same_id(&format,&bgra));
    CHECK(!frame->v->write(frame,2,12,sizeof(pixels),pixels));
    CHECK(!frame->v->commit(frame));
    CHECK(!encoder->v->commit(encoder) && !encoder->v->base.release(encoder));
    CHECK(SHCreateStreamOnFileW(image,0x41,&writer)==SHARING && !writer);
    CHECK(!frame->v->base.release(frame));
    CHECK(!SHCreateStreamOnFileW(image,0x41,&writer) && !writer->v->release(writer));
    return 0;
}

static D load(void) {
    Decoder* decoder=(Decoder*)1;
    Stream* writer=0;
    CHECK(factory->v->file(factory,missing,0,READ,0,&decoder)==MISSING && !decoder);
    CHECK(FAILED(factory->v->file(factory,redirect,0,READ,0,&decoder)) && !decoder);
    CHECK(FAILED(factory->v->file(factory,image,0,READ,2,&decoder)) && !decoder);
    CHECK(FAILED(factory->v->file(factory,image,&unknown_id,READ,0,&decoder)) && !decoder);
    CHECK(factory->v->file(factory,malformed,0,READ,0,&decoder)==BAD_IMAGE && !decoder);
    CHECK(!SHCreateStreamOnFileW(malformed,0x12,&writer) && !writer->v->release(writer));
    CHECK(!factory->v->file(factory,image,0,READ,0,&decoder));
    CHECK(SHCreateStreamOnFileW(image,0x41,&writer)==SHARING && !writer);
    Source* frame=0;
    CHECK(!decoder->v->frame(decoder,0,&frame) && !decoder->v->base.release(decoder));
    CHECK(SHCreateStreamOnFileW(image,0x41,&writer)==SHARING && !writer);
    D w,h,count;
    CHECK(!frame->v->size(frame,&w,&h) && w==3 && h==2);
    B results[24];
    CHECK(!frame->v->copy(frame,0,12,sizeof(results),results));
    for (D i=0;i<sizeof(pixels);++i) CHECK(results[i]==pixels[i]);
    CHECK(WriteFile(GetStdHandle(-11),results,sizeof(results),&count,0) && count==sizeof(results));
    CHECK(!frame->v->base.release(frame));
    CHECK(!SHCreateStreamOnFileW(image,0x41,&writer) && !writer->v->release(writer));
    CHECK(!factory->v->file(factory,image,0,READ|WRITE,1,&decoder));
    CHECK(!decoder->v->base.release(decoder));

    WicStream* input=0;
    CHECK(!factory->v->stream(factory,&input));
    const WicStreamV* methods=input->v;
    CHECK(!methods->filename(input,image,READ));
    CHECK(methods->base.write(input,results,1,&count)==DENIED && !count);
    Stream* clone=0;
    CHECK(!methods->base.clone(input,&clone) && !methods->base.release(input));
    CHECK(SHCreateStreamOnFileW(image,0x41,&writer)==SHARING && !writer);
    CHECK(!factory->v->decode(factory,clone,0,1,&decoder));
    CHECK(!clone->v->release(clone) && !decoder->v->base.release(decoder));
    CHECK(!SHCreateStreamOnFileW(image,0x41,&writer) && !writer->v->release(writer));
    return 0;
}

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    CHECK(!CoCreateInstance(&wic_id,0,1,&imaging_id,(H*)&factory));
    D code=save();
    if (!code) code=load();
    CHECK(!factory->v->base.release(factory));
    CoUninitialize();
    return code;
}
