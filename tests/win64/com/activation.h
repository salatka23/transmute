// Public Win64 ABI only. The sample service interface and its CLSIDs are ours.
typedef unsigned D;
typedef unsigned short W;
typedef unsigned char B;
typedef unsigned long long U;
typedef void *H;
typedef struct { D a; W b,c; B d[8]; } Id;
typedef const Id *IdRef;
typedef struct { IdRef iid; H object; D hr; } Query;
_Static_assert(sizeof(Id)==16 && sizeof(Query)==24 && __builtin_offsetof(Query,hr)==16,"Win64 COM ABI");
typedef struct FactoryTable {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*create)(H,H,IdRef,H*);
    D (*lock)(H,int);
} FactoryTable;
typedef struct { const FactoryTable* v; } Factory;
typedef struct SampleTable {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*compute)(H,D);
} SampleTable;
typedef struct { const SampleTable* v; } Sample;

#define ID(n) {n,0xf986,0x4432,{0xa1,0x65,0xaa,0xc0,0x1e,0x65,0x02,0xe8}}
static const Id outer_id=ID(0x630b3211), inner_id=ID(0x630b3212), missing_id=ID(0x630b3213);
static const Id absent_id=ID(0x630b3214), rejected_id=ID(0x630b3215);
static const Id service_id=ID(0x630b3221), unknown_id=ID(0x630b3222);
static const Id iunknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const Id ifactory={1,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static inline int same_id(IdRef a,IdRef b) {
    for (D i=0;i<16;++i) if (((const B*)a)[i]!=((const B*)b)[i]) return 0;
    return 1;
}
#define API __declspec(dllimport)
#define EXPORT __declspec(dllexport)
#define NO_INTERFACE 0x80004002u
#define BAD_POINTER 0x80004003u
#define NO_AGGREGATION 0x80040110u
#define NO_CLASS 0x80040111u
#define NO_REGISTRATION 0x80040154u
#define NO_INIT 0x800401f0u
#define CLASS_STRING 0x800401f3u
API D CoInitializeEx(H,D);
API void CoUninitialize(void);
API D CoGetApartmentType(D*,D*);
API D CoCreateInstance(IdRef,H,D,IdRef,H*);
API D CoCreateInstanceEx(IdRef,H,D,H,D,Query*);
API D CoGetClassObject(IdRef,D,H,IdRef,H*);
API void CoFreeUnusedLibraries(void);
API void CoFreeUnusedLibrariesEx(D,D);
API H CoTaskMemAlloc(U);
API void CoTaskMemFree(H);
API D CLSIDFromString(const W*,Id*);
API D CLSIDFromProgID(const W*,Id*);
API D CLSIDFromProgIDEx(const W*,Id*);
API D ProgIDFromCLSID(IdRef,W**);
