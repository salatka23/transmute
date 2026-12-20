#pragma once
#include "stream.h"

typedef struct {
    StreamTable base;
    D (*stream)(H,H);
    D (*filename)(H,const W*,D);
    D (*memory)(H,B*,D);
    D (*region)(H,H,U,U);
} WicStreamV;
typedef struct { const WicStreamV* v; } WicStream;
_Static_assert(__builtin_offsetof(WicStreamV,memory)==128 && __builtin_offsetof(WicStreamV,region)==136,
               "IWICStream Win64 slots");

typedef struct { int x,y,width,height; } Rect;
typedef struct { D (*query)(H,IdRef,H*); D (*retain)(H); D (*release)(H); } UnknownV;
typedef struct {
    UnknownV base;
    D (*size)(H,D*,D*);
    D (*format)(H,Id*);
    D (*resolution)(H,double*,double*);
    H palette;
    D (*copy)(H,const Rect*,D,D,B*);
} SourceV;
typedef struct { const SourceV* v; } Source;
typedef struct {
    UnknownV base;
    D (*size)(H,D*,D*);
    D (*stride)(H,D*);
    D (*data)(H,D*,B**);
    D (*format)(H,Id*);
} LockV;
typedef struct { const LockV* v; } Lock;
typedef struct {
    SourceV source;
    D (*lock)(H,const Rect*,D,Lock**);
    H palette;
    D (*set_resolution)(H,double,double);
} BitmapV;
typedef struct { const BitmapV* v; } Bitmap;
typedef struct {
    SourceV source;
    D (*initialize)(H,H,IdRef,D,H,double,D);
    D (*can_convert)(H,IdRef,IdRef,int*);
} ConverterV;
typedef struct { const ConverterV* v; } Converter;
typedef struct {
    UnknownV base;
    H ability,initialize;
    D (*format)(H,Id*);
    H metadata[6];
    D (*count)(H,D*);
    D (*frame)(H,D,Source**);
} DecoderV;
typedef struct { const DecoderV* v; } Decoder;
typedef struct {
    UnknownV base;
    D (*initialize)(H,H);
    D (*size)(H,D,D);
    D (*resolution)(H,double,double);
    D (*format)(H,Id*);
    H colors,palette,thumbnail;
    D (*write)(H,D,D,D,const B*);
    D (*source)(H,H,const Rect*);
    D (*commit)(H);
    H metadata;
} EncodeFrameV;
typedef struct { const EncodeFrameV* v; } EncodeFrame;
typedef struct {
    UnknownV base;
    D (*initialize)(H,H,D);
    D (*container)(H,Id*);
    H info,colors,palette,thumbnail,preview;
    D (*new_frame)(H,EncodeFrame**,H*);
    D (*commit)(H);
    H metadata;
} EncoderV;
typedef struct { const EncoderV* v; } Encoder;
typedef struct {
    UnknownV base;
    D (*file)(H,const W*,IdRef,D,D,Decoder**);
    D (*decode)(H,H,IdRef,D,Decoder**);
    H unused[3];
    D (*encoder)(H,IdRef,IdRef,Encoder**);
    H palette;
    D (*converter)(H,Converter**);
    H more[3];
    D (*stream)(H,WicStream**);
    H others[2];
    D (*bitmap)(H,D,D,IdRef,D,Bitmap**);
    H source,rect;
    D (*memory)(H,D,D,IdRef,D,D,const B*,Bitmap**);
} ImagingV;
typedef struct { const ImagingV* v; } Imaging;
_Static_assert(__builtin_offsetof(ImagingV,decode)==32 && __builtin_offsetof(ImagingV,memory)==160 &&
               __builtin_offsetof(ImagingV,stream)==112 &&
               __builtin_offsetof(DecoderV,frame)==104 && __builtin_offsetof(SourceV,copy)==56,"WIC Win64 slots");
_Static_assert(__builtin_offsetof(ImagingV,encoder)==64 && __builtin_offsetof(EncoderV,new_frame)==80 &&
               __builtin_offsetof(EncodeFrameV,commit)==96,"WIC encoder Win64 slots");
static const Id wic_id={0xcacaf262,0x9370,0x4615,{0xa1,0x3b,0x9f,0x55,0x39,0xda,0x4c,0x0a}};
static const Id imaging_id={0xec5ec8a9,0xc395,0x4314,{0x9c,0x77,0x54,0xd7,0xa9,0x35,0xff,0x70}};
static const Id source_id={0x120,0xa8f2,0x4877,{0xba,0x0a,0xfd,0x2b,0x66,0x45,0xfb,0x94}};
static const Id png_id={0x1b7cfaf4,0x713f,0x473c,{0xbb,0xcd,0x61,0x37,0x42,0x5f,0xae,0xaf}};
#define FORMAT(n) {0x6fddc324,0x4e03,0x4bfe,{0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,n}}
static const Id bgra=FORMAT(15), pbgra=FORMAT(16), bgr=FORMAT(12);
static const Id rgba={0xf5c7ad2d,0x6a8d,0x43dd,{0xa7,0xa8,0xa2,0x99,0x35,0x26,0x1a,0xe9}};
#define INSUFFICIENT 0x88982f8cu
#define IMAGE_OUT_OF_RANGE 0x88982f51u
#define BAD_IMAGE 0x88982f60u
#define ALREADY_LOCKED 0x88982f0du
#define UNSUPPORTED_FORMAT 0x88982f80u
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);
