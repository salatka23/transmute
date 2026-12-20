#include "wic.h"
int _fltused=1;

// Original 3x2 RGBA test pattern. The second row includes both partial
// and zero alpha; a premultiplied detour loses information here.
#include "wic_sample.h"
static const B expected[]={
    0,0,255,255, 0,255,0,255, 255,0,0,255,
    86,52,18,255, 153,102,51,128, 55,66,77,0
};
static int equal(const B* a,const B* b,D count) {
    for (D i=0;i<count;++i) if (a[i]!=b[i]) return 0;
    return 1;
}
static D decode(Imaging* factory,const B* bytes,D length,Decoder** result) {
    Stream* stream;
    if (CreateStreamOnHGlobal(0,1,&stream)) return BAD_POINTER;
    D hr=stream->v->write(stream,bytes,length,0);
    if (!hr) hr=stream->v->seek(stream,0,0,0);
    if (!hr) hr=factory->v->decode(factory,stream,0,1,result);
    stream->v->release(stream);
    return hr;
}
static Imaging* nested;
static D reentered;
static D broken(H self,void* dest,D bytes,D* count) {
    // Reentrant factory call and an untrustworthy guest byte count.
    Bitmap* temp;
    if (nested->v->bitmap(nested,1,1,&bgra,1,&temp)) return BAD_POINTER;
    temp->v->source.base.release(temp);
    ++reentered;
    *count=bytes+1;
    return 0;
}
static const StreamTable invalid={.read=broken};

D entry(void) {
    Imaging* factory=0;
    CHECK(CoCreateInstance(&wic_id,0,1,&imaging_id,(H*)&factory)==NO_INIT);
    CHECK(!CoInitializeEx(0,0));
    Factory* class_object=0;
    CHECK(!CoGetClassObject(&wic_id,1,0,&ifactory,(H*)&class_object) && class_object);
    CHECK(!class_object->v->lock(class_object,1) && !class_object->v->lock(class_object,0));
    CHECK(class_object->v->create(class_object,(H)1,&iunknown,(H*)&factory)==NO_AGGREGATION && !factory);
    CHECK(class_object->v->create(class_object,0,&unknown_id,(H*)&factory)==NO_INTERFACE && !factory);
    CHECK(!class_object->v->release(class_object));
    CHECK(CoGetClassObject(&wic_id,4,0,&ifactory,(H*)&class_object)==NO_REGISTRATION && !class_object);
    Query requests[3]={{&imaging_id,0,0},{&iunknown,0,0},{&unknown_id,0,0}};
    CHECK(CoCreateInstanceEx(&wic_id,0,1,0,3,requests)==0x00080012);
    CHECK(!requests[0].hr && !requests[1].hr && requests[0].object==requests[1].object);
    CHECK(!requests[2].object && requests[2].hr==NO_INTERFACE);
    Imaging* multi=requests[0].object;
    CHECK(multi && multi->v->base.release(multi)==1 && !multi->v->base.release(multi));
    CHECK(!CoCreateInstance(&wic_id,0,1,&imaging_id,(H*)&factory) && factory);
    Decoder* decoder=(Decoder*)1;
    CHECK(decode(factory,sample,36,&decoder)==BAD_IMAGE && !decoder);
    CHECK(decode(factory,oversize,sizeof(oversize),&decoder)==IMAGE_OUT_OF_RANGE && !decoder);
    B damaged[sizeof(sample)];
    for (D i=0;i<sizeof(sample);++i) damaged[i]=sample[i];
    damaged[44]^=1;
    CHECK(decode(factory,damaged,sizeof(damaged),&decoder)==BAD_IMAGE && !decoder);
    Stream bad={&invalid};
    nested=factory;
    CHECK(factory->v->decode(factory,&bad,0,1,&decoder)==0x88982f72u && !decoder && reentered==1);
    CHECK(!decode(factory,sample,sizeof(sample),&decoder) && decoder);
    Id format;
    D count;
    CHECK(!decoder->v->format(decoder,&format) && same_id(&format,&png_id));
    CHECK(!decoder->v->count(decoder,&count) && count==1);
    Source* frame=(Source*)1;
    CHECK(FAILED(decoder->v->frame(decoder,1,&frame)) && !frame);
    CHECK(!decoder->v->frame(decoder,0,&frame) && frame);
    CHECK(!decoder->v->base.release(decoder));
    D width,height;
    CHECK(!frame->v->size(frame,&width,&height) && width==3 && height==2);
    CHECK(!frame->v->format(frame,&format) && same_id(&format,&bgra));
    H same=0;
    CHECK(!frame->v->base.query(frame,&source_id,&same) && same==frame && frame->v->base.release(frame)==1);
    B output[32];
    for (D i=0;i<32;++i) output[i]=0x5a;
    CHECK(frame->v->copy(frame,0,16,27,output)==INSUFFICIENT);
    CHECK(FAILED(frame->v->copy(frame,0,11,32,output)));
    CHECK(FAILED(frame->v->copy(frame,0,~0u,32,output)));
    Rect area={-1,0,2,1};
    CHECK(FAILED(frame->v->copy(frame,&area,8,8,output)));
    area=(Rect){1,0,0x7fffffff,1};
    CHECK(FAILED(frame->v->copy(frame,&area,8,8,output)));
    for (D i=0;i<32;++i) CHECK(output[i]==0x5a);
    CHECK(!frame->v->copy(frame,0,16,28,output));
    CHECK(equal(output,expected,12) && equal(output+16,expected+12,12));
    CHECK(output[12]==0x5a && output[15]==0x5a && output[28]==0x5a);
    CHECK(WriteFile(GetStdHandle((D)-11),output,32,&count,0) && count==32);
    area=(Rect){1,1,2,1};
    CHECK(!frame->v->copy(frame,&area,12,8,output) && equal(output,expected+16,8));
    B* pages=VirtualAlloc(0,8192,0x3000,4);
    D old;
    CHECK(pages && VirtualProtect(pages+4096,4096,1,&old));
    pages[4080]=0xa1;
    CHECK(FAILED(frame->v->copy(frame,0,16,28,pages+4080)) && pages[4080]==0xa1);
    CHECK(VirtualFree(pages,0,0x8000));

    Converter *straight,*premultiplied;
    CHECK(!factory->v->converter(factory,&straight) && !factory->v->converter(factory,&premultiplied));
    int allowed=0;
    CHECK(!straight->v->can_convert(straight,&bgra,&rgba,&allowed) && allowed);
    CHECK(!straight->v->can_convert(straight,&bgra,&unknown_id,&allowed) && !allowed);
    CHECK(FAILED(straight->v->source.copy(straight,0,12,24,output)));
    CHECK(!straight->v->initialize(straight,frame,&rgba,0,0,0.0,0));
    CHECK(FAILED(straight->v->initialize(straight,frame,&rgba,0,0,0.0,0)));
    CHECK(!premultiplied->v->initialize(premultiplied,frame,&pbgra,0,0,0.0,0));
    frame->v->base.release(frame);
    CHECK(!straight->v->source.copy(straight,0,12,24,output));
    CHECK(WriteFile(GetStdHandle((D)-11),output,24,&count,0) && count==24);
    CHECK(!premultiplied->v->source.copy(premultiplied,0,12,24,output));
    CHECK(WriteFile(GetStdHandle((D)-11),output,24,&count,0) && count==24);
    CHECK(!straight->v->source.base.release(straight) && !premultiplied->v->source.base.release(premultiplied));

    B bgr_pixels[14]={7,8,9,10,11,12,99,99,9,8,7,6,5,4};
    Bitmap* bitmap=0;
    CHECK(factory->v->memory(factory,2,2,&bgr,8,13,bgr_pixels,&bitmap)==INSUFFICIENT && !bitmap);
    CHECK(FAILED(factory->v->memory(factory,2,2,&bgr,5,14,bgr_pixels,&bitmap)) && !bitmap);
    CHECK(factory->v->bitmap(factory,2,2,&unknown_id,1,&bitmap)==UNSUPPORTED_FORMAT && !bitmap);
    CHECK(!factory->v->memory(factory,2,2,&bgr,8,14,bgr_pixels,&bitmap));
    CHECK(!factory->v->base.release(factory));
    bgr_pixels[0]=0;
    double x,y;
    CHECK(!bitmap->v->set_resolution(bitmap,72.0,144.0));
    CHECK(!bitmap->v->source.resolution(bitmap,&x,&y) && x==72.0 && y==144.0);
    Lock *lock,*second;
    CHECK(!bitmap->v->lock(bitmap,0,2,&lock) && lock);
    CHECK(bitmap->v->lock(bitmap,0,1,&second)==ALREADY_LOCKED && !second);
    B* pixels;
    D stride;
    CHECK(!lock->v->stride(lock,&stride) && stride==8);
    CHECK(!lock->v->data(lock,&count,&pixels) && count>=14 && pixels[0]==7 && pixels[13]==4);
    pixels[0]=44;
    CHECK(!lock->v->base.release(lock));
    CHECK(!bitmap->v->source.copy(bitmap,0,6,12,output) && output[0]==44 && output[11]==4);
    area=(Rect){1,1,1,1};
    CHECK(!bitmap->v->lock(bitmap,&area,1,&lock) && !bitmap->v->lock(bitmap,&area,1,&second));
    bitmap->v->source.base.release(bitmap);
    CHECK(!lock->v->data(lock,&count,&pixels) && count>=3 && pixels[0]==6 && pixels[2]==4);
    CHECK(!lock->v->base.release(lock) && !second->v->base.release(second));
    CoUninitialize();
    return 0;
}
