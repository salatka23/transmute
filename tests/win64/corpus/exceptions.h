#pragma once
#define EXCEPTION_CONTINUE_EXECUTION (-1)
#define EXCEPTION_CONTINUE_SEARCH 0
#define EXCEPTION_EXECUTE_HANDLER 1
#define EXCEPTION_NONCONTINUABLE 1
#define GetExceptionInformation() ((EXCEPTION_POINTERS*)__exception_info())
#define GetExceptionCode() ((DWORD)__exception_code())
#define AbnormalTermination() __abnormal_termination()
#define MEM_COMMIT 0x1000
#define MEM_RESERVE 0x2000
#define MEM_RELEASE 0x8000
#define PAGE_READWRITE 4
#define PAGE_GUARD 0x100
#define PAGE_NOACCESS 1

typedef struct ExceptionRecord {
    DWORD ExceptionCode, ExceptionFlags;
    struct ExceptionRecord* ExceptionRecord;
    PVOID ExceptionAddress;
    DWORD NumberParameters;
    ULONG_PTR ExceptionInformation[15];
} EXCEPTION_RECORD;
typedef struct { EXCEPTION_RECORD* ExceptionRecord; PVOID ContextRecord; } EXCEPTION_POINTERS;
typedef LONG (*LPTOP_LEVEL_EXCEPTION_FILTER)(EXCEPTION_POINTERS*);
API PVOID VirtualAlloc(PVOID,size_t,DWORD,DWORD);
API BOOL VirtualProtect(PVOID,size_t,DWORD,DWORD*);
API BOOL VirtualFree(PVOID,size_t,DWORD);
API void RaiseException(DWORD,DWORD,DWORD,const ULONG_PTR*);
API PVOID AddVectoredExceptionHandler(DWORD,LPTOP_LEVEL_EXCEPTION_FILTER);
API DWORD RemoveVectoredExceptionHandler(PVOID);
API LPTOP_LEVEL_EXCEPTION_FILTER SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER);
