#include "api.h"
typedef struct {char* decoded; char name[48];} Type;
typedef const char* (*Name)(const Type*,void*);
typedef int (*Compare)(const Type*,const Type*);
typedef void (*Cleanup)(void*);
typedef u64 (*Size)(handle,u32,const void*);
typedef handle (*Heap)(void);
static Type widget={0,".?AVWidget@Graphics@App@@"};
static Type pair={0,".?AUPair@@"};
static Type other={0,".?AVWidget@Graphics@App@@"};
static Type integer={0,".H"};
static int equal(const char* x,const char* y) {
    if(!x || !y)return 0;
    while (*x && *x==*y) {++x;++y;}
    return *x==*y;
}
int entry(void) {
    handle runtime=LoadLibraryW(W("vcruntime140"));
    handle legacy=LoadLibraryW(W("msvcr120"));
    handle kernel=GetModuleHandleW(W("kernel32"));
    Name name=(Name)GetProcAddress(runtime,"__std_type_info_name");
    Compare compare=(Compare)GetProcAddress(runtime,"__std_type_info_compare");
    Cleanup clean=(Cleanup)GetProcAddress(runtime,"__std_type_info_destroy_list");
    Cleanup old=(Cleanup)GetProcAddress(legacy,"__clean_type_info_names_internal");
    Heap heap=(Heap)GetProcAddress(kernel,"GetProcessHeap");
    Size size=(Size)GetProcAddress(kernel,"HeapSize");
    if (!name || !compare || !clean || !old || !heap || !size) return 1;
    if (compare(&widget,&other)!=0 || compare(&pair,&widget)>=0 || compare(&widget,&pair)<=0) return 2;
    u64 list[2]={0,0}, otherlist[2]={0,0};
    const char* a=name(&widget,list);
    const char* b=name(&pair,otherlist);
    if (!equal(a,"class App::Graphics::Widget") || !equal(b,"struct Pair") ||
        !equal(name(&integer,list),"int") || name(&widget,list)!=a)return 3;
    if(size(heap(),0,a)==~(u64)0)return 4;
    clean(list);
    if(size(heap(),0,a)!=~(u64)0 || !equal(b,"struct Pair"))return 5;
    old(otherlist);
    if(size(heap(),0,b)!=~(u64)0)return 6;
    clean(list); old(otherlist);
    return PRINT("scoped CRT type name cache cleanup OK\n") ? 0 : 7;
}
