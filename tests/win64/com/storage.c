// Compound files ([MS-CFB]) and simple property sets ([MS-OLEPS]) written
// through IStorage, read back from disk and from an HGLOBAL ILockBytes.
// Interface layouts are the public Win64 objidl.h and propidl.h ones; the
// class and property set identifiers are ours.
#include "activation.h"

typedef struct { void** v; } Obj;
#define CALL(o,slot,T,...) (((T)((Obj*)(o))->v[slot])((H)(o),##__VA_ARGS__))
#define RELEASE(o) CALL(o,2,D(*)(H))
typedef struct {
    W* name; D type,pad; U size,mtime,ctime,atime; D mode,locks; Id clsid; D state,reserved;
} Stat;
typedef struct { W vt,pad[3]; union { char* text; int number; U big; }; U extra; } PropVariant;
typedef struct { D kind,pad; union { D id; W* name; }; } PropSpec;
_Static_assert(sizeof(Stat)==80 && __builtin_offsetof(Stat,mode)==48 && sizeof(PropVariant)==24 &&
               sizeof(PropSpec)==16,"Win64 storage ABI");

API D StgCreateDocfile(const W*,D,D,H*);
API D StgOpenStorage(const W*,H,D,H,D,H*);
API D StgIsStorageFile(const W*);
API D StgIsStorageILockBytes(H);
API D CreateILockBytesOnHGlobal(H,int,H*);
API D GetHGlobalFromILockBytes(H,H*);
API D StgCreateDocfileOnILockBytes(H,D,D,H*);
API D StgOpenStorageOnILockBytes(H,H,D,H,D,H*);
API D ReadClassStg(H,Id*);
API D WriteClassStg(H,IdRef);
API D FmtIdToPropStgName(IdRef,W*);
API D PropStgNameToFmtId(const W*,Id*);
API D PropVariantClear(PropVariant*);
API D PropVariantCopy(PropVariant*,const PropVariant*);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
API U GlobalSize(H);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define CREATE_RW 0x1012u
#define READ_EXCL 0x10u
#define RW_EXCL 0x12u
#define TRANSACTED 0x10000u
static const W file[]=u"C:\\fixture.stg";
static const Id our_class={0x6a1c2f01,0x52d4,0x4c1e,{0x9b,0x31,0x0e,0x5d,0x71,0x22,0xa8,0x40}};
static const Id our_set={0x6a1c2f02,0x52d4,0x4c1e,{0x9b,0x31,0x0e,0x5d,0x71,0x22,0xa8,0x40}};
static const Id iid_propset={0x13a,0,0,{0xc0,0,0,0,0,0,0,0x46}};

typedef D (*CreateFn)(H,const W*,D,D,D,H*);
typedef D (*OpenStreamFn)(H,const W*,H,D,D,H*);
typedef D (*OpenStorageFn)(H,const W*,H,D,H,D,H*);
typedef D (*IoFn)(H,void*,D,D*);
typedef D (*StatFn)(H,Stat*,D);

static int write_tree(H root) {
    H stream=0,sub=0,inner=0;
    static unsigned char big[5000];
    D done=0;
    for (D i=0;i<sizeof big;++i) big[i]=(unsigned char)(i*7);
    CHECK(!WriteClassStg(root,&our_class));
    CHECK(!CALL(root,3,CreateFn,u"Data",RW_EXCL,0,0,&stream));
    CHECK(!CALL(stream,4,IoFn,big,sizeof big,&done) && done==sizeof big);
    RELEASE(stream);
    CHECK(!CALL(root,3,CreateFn,u"Small",RW_EXCL,0,0,&stream));
    CHECK(!CALL(stream,4,IoFn,"0123456789",10,&done) && done==10);
    CHECK(CALL(root,3,CreateFn,u"Small",RW_EXCL,0,0,&inner)==0x80030050u && !inner);
    RELEASE(stream);
    CHECK(!CALL(root,5,CreateFn,u"Sub",RW_EXCL,0,0,&sub));
    CHECK(!CALL(sub,3,CreateFn,u"Inner",RW_EXCL,0,0,&inner));
    CHECK(!CALL(inner,4,IoFn,"in",2,&done));
    RELEASE(inner);
    RELEASE(sub);
    return 0;
}

static int read_tree(H root) {
    H stream=0,sub=0,inner=0,list=0;
    static unsigned char buffer[6000];
    D done=0,fetched=0;
    Stat stat;
    Id clsid;
    CHECK(!ReadClassStg(root,&clsid) && same_id(&clsid,&our_class));
    CHECK(!CALL(root,4,OpenStreamFn,u"DATA",0,READ_EXCL,0,&stream)); // names ignore case
    CHECK(!CALL(stream,12,StatFn,&stat,1) && stat.size==5000 && stat.type==2);
    CHECK(!CALL(stream,3,IoFn,buffer,sizeof buffer,&done) && done==5000);
    for (D i=0;i<5000;++i) CHECK(buffer[i]==(unsigned char)(i*7));
    RELEASE(stream);
    CHECK(!CALL(root,4,OpenStreamFn,u"Small",0,READ_EXCL,0,&stream));
    CHECK(!CALL(stream,3,IoFn,buffer,64,&done) && done==10 && buffer[9]=='9');
    RELEASE(stream);
    CHECK(!CALL(root,6,OpenStorageFn,u"Sub",0,READ_EXCL,0,0,&sub));
    CHECK(!CALL(sub,4,OpenStreamFn,u"Inner",0,READ_EXCL,0,&inner));
    CHECK(!CALL(inner,3,IoFn,buffer,8,&done) && done==2 && buffer[0]=='i');
    RELEASE(inner);
    RELEASE(sub);
    CHECK(CALL(root,4,OpenStreamFn,u"Sub",0,READ_EXCL,0,&stream)==0x80030002u);
    // Elements enumerate in [MS-CFB] order: shorter names first.
    CHECK(!CALL(root,11,D(*)(H,D,H,D,H*),0,0,0,&list));
    while (!CALL(list,3,D(*)(H,D,Stat*,D*),1,&stat,&fetched) && fetched==1) {
        D length=0,written;
        while (stat.name[length]) ++length;
        if (stat.name[0]!=5) // property sets are "\005" streams
            CHECK(WriteFile(GetStdHandle((D)-11),stat.name,length*2,&written,0));
        CoTaskMemFree(stat.name);
    }
    RELEASE(list);
    return 0;
}

static int properties(H root,int create) {
    H sets=0,props=0;
    PropSpec spec[2]={{1,0,{2}},{0,0,{0}}};
    PropVariant value[2]={{0}},copy={0};
    spec[1].name=u"Answer";
    CHECK(!CALL(root,0,D(*)(H,IdRef,H*),&iid_propset,&sets));
    if (create) {
        CHECK(!CALL(sets,3,D(*)(H,IdRef,IdRef,D,D,H*),&our_set,0,0,CREATE_RW,&props));
        value[0].vt=30;
        value[0].text="Hello";
        value[1].vt=3;
        value[1].number=42;
        CHECK(!CALL(props,4,D(*)(H,D,const PropSpec*,const PropVariant*,D),2,spec,value,0x1000));
        CHECK(!CALL(props,9,D(*)(H,D),0));
    } else {
        CHECK(!CALL(sets,4,D(*)(H,IdRef,D,H*),&our_set,RW_EXCL,&props));
        CHECK(!CALL(props,3,D(*)(H,D,const PropSpec*,PropVariant*),2,spec,value));
        CHECK(value[0].vt==30 && value[0].text[0]=='H' && value[0].text[4]=='o' && !value[0].text[5]);
        CHECK(value[1].vt==3 && value[1].number==42);
        CHECK(!PropVariantCopy(&copy,&value[0]) && copy.text!=value[0].text && copy.text[1]=='e');
        CHECK(!PropVariantClear(&copy) && !copy.vt);
        CHECK(!PropVariantClear(&value[0]) && !PropVariantClear(&value[1]));
    }
    RELEASE(props);
    RELEASE(sets);
    return 0;
}

D entry(void) {
    H root=0,stream=0,bytes=0,global=0;
    W name[32];
    Id round;
    int line;
    CHECK(!StgCreateDocfile(file,CREATE_RW,0,&root));
    if ((line=write_tree(root)) || (line=properties(root,1))) return line;
    RELEASE(root);
    CHECK(!StgIsStorageFile(file));
    CHECK(!StgOpenStorage(file,0,READ_EXCL,0,0,&root));
    if ((line=read_tree(root))) return line;
    RELEASE(root);
    CHECK(!StgOpenStorage(file,0,RW_EXCL,0,0,&root));
    if ((line=properties(root,0))) return line;
    RELEASE(root);

    // A transacted root discards what it did not commit.
    CHECK(!StgOpenStorage(file,0,RW_EXCL|TRANSACTED,0,0,&root));
    CHECK(!CALL(root,3,CreateFn,u"Temp",RW_EXCL,0,0,&stream));
    RELEASE(stream);
    CHECK(!CALL(root,10,D(*)(H)));
    CHECK(CALL(root,4,OpenStreamFn,u"Temp",0,READ_EXCL,0,&stream)==0x80030002u);
    RELEASE(root);

    CHECK(!CreateILockBytesOnHGlobal(0,1,&bytes));
    CHECK(StgIsStorageILockBytes(bytes)==1);
    CHECK(!StgCreateDocfileOnILockBytes(bytes,CREATE_RW,0,&root));
    if ((line=write_tree(root))) return line;
    RELEASE(root);
    CHECK(!StgIsStorageILockBytes(bytes));
    CHECK(!GetHGlobalFromILockBytes(bytes,&global) && GlobalSize(global)>=3*512);
    CHECK(!StgOpenStorageOnILockBytes(bytes,0,READ_EXCL,0,0,&root));
    if ((line=read_tree(root))) return line;
    RELEASE(root);
    CHECK(!RELEASE(bytes));

    CHECK(!FmtIdToPropStgName(&our_set,name) && name[0]==5 && name[26] && !name[27]);
    CHECK(!PropStgNameToFmtId(name,&round) && same_id(&round,&our_set));
    return 0;
}
