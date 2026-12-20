#pragma once
#include "shell_item.h"

typedef struct Operations Operations;
typedef struct Sink Sink;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*advise)(H,Sink*,D*);
    D (*unadvise)(H,D);
    D (*flags)(H,D);
    D (*message)(H,const W*);
    H progress_dialog,properties;
    D (*owner)(H,H);
    H apply,apply_many;
    D (*rename)(H,Item*,const W*,Sink*);
    H rename_many;
    D (*move)(H,Item*,Item*,const W*,Sink*);
    H move_many;
    D (*copy)(H,Item*,Item*,const W*,Sink*);
    H copy_many;
    D (*remove)(H,Item*,Sink*);
    H remove_many;
    D (*create)(H,Item*,D,const W*,const W*,Sink*);
    D (*perform)(H);
    D (*aborted)(H,int*);
} OperationV;
struct Operations { const OperationV* v; };

typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*start)(H);
    D (*finish)(H,D);
    D (*pre_rename)(H,D,Item*,const W*);
    D (*post_rename)(H,D,Item*,const W*,D,Item*);
    D (*pre_move)(H,D,Item*,Item*,const W*);
    D (*post_move)(H,D,Item*,Item*,const W*,D,Item*);
    D (*pre_copy)(H,D,Item*,Item*,const W*);
    D (*post_copy)(H,D,Item*,Item*,const W*,D,Item*);
    D (*pre_delete)(H,D,Item*);
    D (*post_delete)(H,D,Item*,D,Item*);
    D (*pre_new)(H,D,Item*,const W*);
    D (*post_new)(H,D,Item*,const W*,const W*,D,D,Item*);
    D (*update)(H,D,D);
    H reset,pause,resume;
} SinkV;
struct Sink { const SinkV* v; D refs,pre,post; };
_Static_assert(sizeof(OperationV)==184 && __builtin_offsetof(OperationV,copy)==128 &&
               __builtin_offsetof(OperationV,perform)==168,"Win64 IFileOperation ABI");
_Static_assert(__builtin_offsetof(SinkV,pre_delete)==88 && __builtin_offsetof(SinkV,update)==120,
               "Win64 IFileOperationProgressSink ABI");
static const Id operation_class={0x3ad05575,0x8857,0x4850,{0x92,0x77,0x11,0xb8,0x5b,0xdb,0x8e,9}};
static const Id operation_id={0x947aab5f,0x0a5c,0x4c13,{0xb4,0xd6,0x4b,0xf7,0x83,0x6f,0xc9,0xf8}};
static const Id sink_id={0x04b0f1a7,0x9490,0x44bc,{0x96,0xe1,0x42,0x96,0xa3,0x12,0x52,0xe2}};
#define E_ABORT 0x80004004u
#define SHARING 0x80070020u
#define QUIET 0x614u
API D SHCreateStreamOnFileW(const W*,D,H*);
