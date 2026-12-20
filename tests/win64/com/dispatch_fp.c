#include "std_dispatch.h"

int _fltused=1;
static D refs=1,invoked;
static D retain(H self) { return ++refs; }
static D release(H self) { return --refs; }
static D query(H self,IdRef iid,H* out) {
    *out=0;
    if (!same_id(iid,&iunknown)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static const Base unknown={query,retain,release};
static Unknown outer={&unknown};

typedef struct {
    double (*mix)(H,double,int,float,double,int);
    float (*single)(H,int,double,float);
    double (*identity)(H,double);
} Table;
typedef struct { const Table* v; double offset; } Receiver;
static double mix(H self,double a,int multiplier,float b,double c,int d) {
    ++invoked;
    return a*multiplier+b+c+d+((Receiver*)self)->offset;
}
static float single(H self,int key,double check,float value) {
    ++invoked;
    return key==72 && check==2.25 ? value : 1.0f;
}
static double identity(H self,double value) { ++invoked; return value; }
static const Table methods={mix,single,identity};
static Receiver receiver={&methods,1.25};

D entry(void) {
    ParamData five[]={{L"a",5},{L"multiplier",3},{L"b",4},{L"c",5},{L"d",3}};
    ParamData three[]={{L"key",3},{L"check",5},{L"value",4}};
    MethodData records[]={
        {L"Mix",five,7,0,4,5,1,5},
        {L"Single",three,8,1,4,3,1,4},
        {L"Identity",five,9,2,4,1,1,5}
    };
    InterfaceData metadata={records,3};
    TypeInfo* info;
    Unknown* inner;
    Dispatch* d;
    CHECK(!CreateDispTypeInfo(&metadata,0x409,&info));
    CHECK(!CreateStdDispatch(&outer,&receiver,info,&inner));
    CHECK(!inner->v->query(inner,&dispatch_id,(H*)&d) && d && refs==2);
    // RCX self, XMM1 double, R8 integer, XMM3 float, then two stack slots.
    Variant arguments[]={
        {.type=3,.integer=11},{.type=5,.number=0xbffc000000000000ull},
        {.type=4,.number=0x40900000},{.type=3,.integer=3},{.type=5,.number=0x4002000000000000ull}
    };
    Params args={arguments,0,5,0};
    D error=91,written;
    Variant answer={0};
    CHECK(!d->v->invoke(d,7,&null_id,0x409,1,&args,&answer,0,&error));
    CHECK(answer.type==5 && answer.number==0x4035c00000000000ull);
    H output=GetStdHandle((D)-11);
    CHECK(WriteFile(output,&answer.number,8,&written,0) && written==8);
    args.count=3;
    arguments[2]=(Variant){.type=3,.integer=72};
    arguments[1]=(Variant){.type=5,.number=0x4002000000000000ull};
    arguments[0]=(Variant){.type=4,.number=0x80000000u};
    CHECK(!d->v->invoke(d,8,&null_id,0x409,1,&args,&answer,0,&error));
    CHECK(answer.type==4 && (D)answer.number==0x80000000u);
    CHECK(WriteFile(output,&answer.number,4,&written,0) && written==4);
    args.count=1;
    arguments[0]=(Variant){.type=5,.number=0x7ff8123456789abcull};
    CHECK(!d->v->invoke(d,9,&null_id,0x409,1,&args,&answer,0,&error));
    CHECK(answer.type==5 && answer.number==arguments[0].number);
    CHECK(WriteFile(output,&answer.number,8,&written,0) && written==8);
    static const U patterns[]={
        0,0x8000000000000000ull,1,0x0010000000000000ull,0x7fefffffffffffffull,
        0x7ff0000000000000ull,0xfff0000000000000ull,0xfff8abcdef123456ull
    };
    for (D i=0;i<sizeof(patterns)/sizeof(*patterns);++i) {
        arguments[0].number=patterns[i];
        CHECK(!d->v->invoke(d,9,&null_id,0x409,1,&args,&answer,0,&error));
        CHECK(answer.type==5 && answer.number==patterns[i]);
    }
    CHECK(invoked==11 && d->v->base.release(d)==1 && refs==1);
    CHECK(!inner->v->release(inner) && !info->v->base.release(info));
    return 0;
}
