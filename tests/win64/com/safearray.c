#include "safearray.h"

API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
static const struct { U ordinal; const char *name; } exports[]={
    {15,"SafeArrayCreate"},{16,"SafeArrayDestroy"},{17,"SafeArrayGetDim"},
    {18,"SafeArrayGetElemsize"},{19,"SafeArrayGetUBound"},{20,"SafeArrayGetLBound"},
    {21,"SafeArrayLock"},{22,"SafeArrayUnlock"},{23,"SafeArrayAccessData"},
    {24,"SafeArrayUnaccessData"},{25,"SafeArrayGetElement"},{26,"SafeArrayPutElement"},
    {27,"SafeArrayCopy"},{40,"SafeArrayRedim"},{77,"SafeArrayGetVartype"},
    {148,"SafeArrayPtrOfIndex"},{411,"SafeArrayCreateVector"}
};

D entry(void) {
    H ole=GetModuleHandleW(L"oleaut32.dll"), other=GetModuleHandleW(L"kernel32.dll");
    CHECK(ole && other && ole!=other);
    for (D i=0;i<sizeof(exports)/sizeof(*exports);++i) {
        H proc=GetProcAddress(ole,exports[i].name);
        CHECK(proc && proc==GetProcAddress(ole,(const char*)exports[i].ordinal));
        CHECK(!GetProcAddress(other,exports[i].name));
    }
    Bound first={4,-2};
    CHECK(!SafeArrayCreate(0,1,&first) && !SafeArrayCreate(1,1,&first));
    CHECK(!SafeArrayCreate(3,0,&first) && !SafeArrayCreate(0x4003,1,&first));
    CHECK(!SafeArrayCreate(0x2003,1,&first) && !SafeArrayCreate(3,1,0));
    CHECK(!SafeArrayCreateVector(3,0x7fffffff,2));
    Bound huge[2]={{0x100000,0},{0x100000,0}};
    CHECK(!SafeArrayCreate(3,2,huge));
    Array* bytes=SafeArrayCreateVector(17,-2,4);
    W type=0;
    CHECK(bytes && bytes->dimension==1 && bytes->width==1 && bytes->data && !bytes->locks);
    CHECK((bytes->features&0x90)==0x90 && !SafeArrayGetVartype(bytes,&type) && type==17);
    CHECK(SafeArrayGetElemsize(bytes)==1 && SafeArrayGetDim(bytes)==1);
    CHECK(!SafeArrayLock(bytes) && bytes->locks==1);
    H data=0;
    CHECK(!SafeArrayAccessData(bytes,&data) && data==bytes->data && bytes->locks==2);
    CHECK(SafeArrayDestroy(bytes)==ARRAY_LOCKED);
    B* octets=data;
    CHECK(!octets[0] && !octets[3]);
    octets[2]=0xc7;
    int index=0;
    B answer=0;
    CHECK(!SafeArrayGetElement(bytes,&index,&answer) && answer==0xc7);
    CHECK(!SafeArrayUnaccessData(bytes) && bytes->locks==1 && !SafeArrayUnlock(bytes) && !bytes->locks);
    CHECK(FAILED(SafeArrayUnlock(bytes)) && !bytes->locks);
    CHECK(FAILED(SafeArrayAccessData(bytes,(H*)0x42)) && !bytes->locks);
    CHECK(FAILED(SafeArrayRedim(bytes,&first)) && !SafeArrayDestroy(bytes));

    const Bound bounds[2]={{2,-1},{3,8}};
    Array* matrix=SafeArrayCreate(3,2,bounds);
    CHECK(matrix && matrix->dimension==2 && matrix->width==4 && !(matrix->features&0x10));
    const Bound* descriptor=(const Bound*)((const B*)matrix+24);
    CHECK(descriptor[0].lower==8 && descriptor[0].count==3 && descriptor[1].lower==-1);
    for (D i=0;i<2;++i) {
        int low,high;
        CHECK(!SafeArrayGetLBound(matrix,i+1,&low) && low==bounds[i].lower);
        CHECK(!SafeArrayGetUBound(matrix,i+1,&high) && high==low+(int)bounds[i].count-1);
    }
    CHECK(SafeArrayGetLBound(matrix,0,&index)==BAD_INDEX);
    CHECK(SafeArrayGetUBound(matrix,3,&index)==BAD_INDEX);
    for (int col=0;col<3;++col) for (int row=0;row<2;++row) {
        int at[2]={row-1,col+8};
        int value=100+col*10+row;
        CHECK(!SafeArrayPutElement(matrix,at,&value));
        H address=0;
        CHECK(!SafeArrayPtrOfIndex(matrix,at,&address) && address==(int*)matrix->data+row+col*2);
        int check=0;
        CHECK(!SafeArrayGetElement(matrix,at,&check) && check==value);
    }
    int outside[2]={0,11};
    CHECK(SafeArrayGetElement(matrix,outside,&index)==BAD_INDEX);
    CHECK(SafeArrayPutElement(matrix,outside,&index)==BAD_INDEX && !matrix->locks);
    Array* copy=0;
    CHECK(!SafeArrayCopy(matrix,&copy) && copy && matrix!=copy && copy->data!=matrix->data);
    CHECK(!SafeArrayAccessData(matrix,&data));
    D written;
    CHECK(WriteFile(GetStdHandle((D)-11),data,24,&written,0) && written==24);
    ((int*)data)[0]=-1;
    Bound grown={4,9};
    CHECK(SafeArrayRedim(matrix,&grown)==ARRAY_LOCKED);
    CHECK(!SafeArrayUnaccessData(matrix) && !SafeArrayDestroy(matrix));
    CHECK(!SafeArrayRedim(copy,&grown));
    CHECK(!SafeArrayGetLBound(copy,2,&index) && index==9);
    CHECK(!SafeArrayGetUBound(copy,2,&index) && index==12);
    CHECK(!SafeArrayAccessData(copy,&data));
    int* numbers=data;
    CHECK(numbers[0]==100 && numbers[5]==121 && !numbers[6] && !numbers[7]);
    CHECK(!SafeArrayUnaccessData(copy));
    Bound smaller={1,-5};
    CHECK(!SafeArrayRedim(copy,&smaller) && !SafeArrayGetUBound(copy,2,&index) && index==-5);
    int last[2]={0,-5};
    CHECK(!SafeArrayGetElement(copy,last,&index) && index==101);
    CHECK(!SafeArrayDestroy(copy));

    // Empty vectors still carry type and bounds. As on Windows, the guest
    // descriptor is the array: a zeroed one is rejected, and operations
    // follow a data pointer the caller replaced.
    bytes=SafeArrayCreateVector(17,9,0);
    CHECK(bytes && !SafeArrayGetUBound(bytes,1,&index) && index==8 && !SafeArrayDestroy(bytes));
    Array fake={0};
    CHECK(FAILED(SafeArrayDestroy(&fake)) && FAILED(SafeArrayLock(&fake)));
    bytes=SafeArrayCreateVector(17,0,1);
    CHECK(bytes);
    H original=bytes->data;
    bytes->data=&answer;
    index=0;
    B zero=0;
    CHECK(!SafeArrayPutElement(bytes,&index,&zero) && answer==0);
    bytes->data=original;
    CHECK(!SafeArrayDestroy(bytes));
    return 0;
}
