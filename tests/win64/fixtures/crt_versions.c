#include "api.h"
int _fltused;

typedef unsigned (*GetId)(void);
typedef u64 (*GetTicks)(void);
typedef void* (*Copy)(void*,const void*,u64);
typedef double (*Binary)(double,double);
typedef double (*Unary)(double);
typedef double (*Fraction)(double,double*);
typedef double (*Exponent)(double,int*);
typedef double (*Scale)(double,int);
typedef float (*Float3)(float,float,float);
typedef int (*Predicate)(double);

int entry(void) {
    handle c=LoadLibraryW(W("msvcr120")), cpp=LoadLibraryW(W("msvcp140.dll"));
    handle vc=LoadLibraryW(W("vcruntime140")), smf=LoadLibraryW(W("MSVCP140_2.DLL"));
    if (!c || !cpp || !vc || !smf || c==cpp || cpp==vc || c==vc) return 1;
    GetId id=(GetId)GetProcAddress(cpp,"_Thrd_id");
    GetId count=(GetId)GetProcAddress(cpp,"_Thrd_hardware_concurrency");
    GetTicks hz=(GetTicks)GetProcAddress(cpp,"_Query_perf_frequency");
    if (!id || !count || !hz || id()!=GetCurrentThreadId() || count()!=8 || hz()!=1000000000) return 2;
    Copy copy=(Copy)GetProcAddress(vc,"memmove");
    char text[]="abcde";
    if (!copy || copy(text+1,text,4)!=text+1 || text[2]!='b' || text[4]!='d') return 3;
    if (GetProcAddress(vc,"_Thrd_id") || GetProcAddress(cpp,"memmove") ||
        GetProcAddress(cpp,"_Xlength_error") || GetProcAddress(c,"_Thrd_id")) return 4;
    Binary rem=(Binary)GetProcAddress(c,"fmod"), hypot=(Binary)GetProcAddress(c,"_hypot");
    Unary root=(Unary)GetProcAddress(c,"sqrt");
    Float3 length=(Float3)GetProcAddress(smf,"__std_smf_hypot3f");
    if (!rem || !hypot || !root || !length || rem(-17.75,4.0)!=-1.75 ||
        hypot(3.0,4.0)!=5.0 || root(81.0)!=9.0 || length(-2.0f,3.0f,6.0f)!=7.0f) return 5;
    Fraction fraction=(Fraction)GetProcAddress(c,"modf");
    Exponent split=(Exponent)GetProcAddress(c,"frexp");
    Scale scale=(Scale)GetProcAddress(c,"ldexp");
    double integral=0;
    int exponent=0;
    if (!fraction || !split || !scale || fraction(-6.25,&integral)!=-0.25 || integral!=-6.0 ||
        split(40.0,&exponent)!=0.625 || exponent!=6 || scale(0.625,6)!=40.0) return 6;
    Predicate nan=(Predicate)GetProcAddress(c,"_isnan"), finite=(Predicate)GetProcAddress(c,"_finite");
    double* huge=(double*)GetProcAddress(c,"_HUGE");
    union { u64 u; double d; } qnan={0x7ff8000000000034ull}, negzero={0x8000000000000000ull};
    if (!nan || !finite || !huge || *huge<1e300 || finite(*huge) || !nan(qnan.d) ||
        nan(negzero.d) || !finite(negzero.d) || finite(qnan.d)) return 7;
    negzero.d=rem(-8.0,2.0);
    if (negzero.u!=0x8000000000000000ull) return 8;
    return PRINT("versioned CRT and scalar XMM math OK\n") ? 0 : 9;
}
