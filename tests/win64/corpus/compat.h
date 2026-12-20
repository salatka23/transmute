#pragma once
// Minimal clean-room types for these SDK-free cross builds. Only the public
// Win64 layouts and functions referenced by the shared FX sources are needed.
#ifdef __cplusplus
extern "C" {
#define NULL nullptr
#else
#define NULL ((void*)0)
#endif
#define API __declspec(dllimport)
#define CALLBACK
#define WINAPI
#define WINAPIV
#define TRUE 1
#define FALSE 0
#define MAX_PATH 260
#define INFINITE 0xffffffffu
#define INVALID_HANDLE_VALUE ((HANDLE)-1)
#define INVALID_FILE_ATTRIBUTES 0xffffffffu
#define MAKEINTRESOURCEA(i) ((const char*)(uintptr_t)(unsigned short)(i))
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122
#define PROCESS_NAME_NATIVE 1
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
#define GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT 2
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x100
#define LOAD_LIBRARY_SEARCH_APPLICATION_DIR 0x200
#define LOAD_LIBRARY_SEARCH_USER_DIRS 0x400
#define DLL_PROCESS_ATTACH 1
#define DLL_THREAD_ATTACH 2
#define DLL_THREAD_DETACH 3

typedef unsigned long DWORD;
typedef long LONG;
typedef int BOOL;
typedef unsigned char BYTE, BOOLEAN, uint8_t;
typedef unsigned int uint32_t;
typedef unsigned short WCHAR;
typedef long long LONGLONG, int64_t, INT_PTR;
typedef unsigned long long size_t, uintptr_t, ULONGLONG, ULONG_PTR;
typedef void *HANDLE, *HMODULE, *HINSTANCE, *PVOID, *LPVOID, *FARPROC, *DLL_DIRECTORY_COOKIE;
typedef const char* LPCSTR;
typedef char* LPSTR;
typedef __builtin_va_list va_list;
#define va_start __builtin_va_start
#define va_arg __builtin_va_arg
#define va_end __builtin_va_end
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedExchangeAdd(p,v) __atomic_fetch_add((p),(v), __ATOMIC_SEQ_CST)
#define InterlockedExchange(p,v) __atomic_exchange_n((p),(v), __ATOMIC_SEQ_CST)
static inline LONG InterlockedCompareExchange(volatile LONG* p, LONG value, LONG expected) {
    __atomic_compare_exchange_n(p,&expected,value,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);
    return expected;
}
int _fltused = 0;

API HANDLE CreateThread(PVOID,size_t,DWORD (*)(void*),PVOID,DWORD,DWORD*);
API DWORD WaitForSingleObject(HANDLE,DWORD);
API BOOL GetExitCodeThread(HANDLE,DWORD*);
API BOOL CloseHandle(HANDLE);
API DWORD GetLastError(void);
API void SetLastError(DWORD);
API HANDLE GetCurrentProcess(void);
API HANDLE GetCurrentThread(void);
API DWORD GetCurrentProcessId(void);
API HMODULE GetModuleHandleA(const char*);
API BOOL GetModuleHandleExA(DWORD,const char*,HMODULE*);
API FARPROC GetProcAddress(HMODULE,const char*);
API HMODULE LoadLibraryA(const char*);
API HMODULE LoadLibraryExA(const char*,HANDLE,DWORD);
API HMODULE LoadLibraryExW(const WCHAR*,HANDLE,DWORD);
API BOOL FreeLibrary(HMODULE);
API DWORD GetModuleFileNameW(HMODULE,WCHAR*,DWORD);
API DWORD GetModuleFileNameA(HMODULE,char*,DWORD);
API BOOL QueryFullProcessImageNameW(HANDLE,DWORD,WCHAR*,DWORD*);
API BOOL QueryFullProcessImageNameA(HANDLE,DWORD,char*,DWORD*);
API DWORD K32GetProcessImageFileNameW(HANDLE,WCHAR*,DWORD);
#define GetProcessImageFileNameW K32GetProcessImageFileNameW
API BOOL SetDllDirectoryW(const WCHAR*);
API BOOL SetDllDirectoryA(const char*);
API DWORD GetDllDirectoryW(DWORD,WCHAR*);
API DWORD GetDllDirectoryA(DWORD,char*);
API BOOL SetDefaultDllDirectories(DWORD);
API DLL_DIRECTORY_COOKIE AddDllDirectory(const WCHAR*);
API BOOL RemoveDllDirectory(DLL_DIRECTORY_COOKIE);

typedef struct FileStream FILE;
API FILE* __iob_func(void);
#define stdout ((FILE*)((unsigned char*)__iob_func()+48))
#define errno (*_errno())
API int* _errno(void);
API int printf(const char*,...);
API int snprintf(char*,size_t,const char*,...);
API int fflush(FILE*);
API size_t strlen(const char*);
API size_t wcslen(const WCHAR*);
API int strcmp(const char*,const char*);
API int wcscmp(const WCHAR*,const WCHAR*);
API WCHAR* wcsrchr(const WCHAR*,WCHAR);
API char* strcpy(char*,const char*);
API char* strncat(char*,const char*,size_t);
API size_t strcspn(const char*,const char*);
API void* memset(void*,int,size_t);
API void* memcpy(void*,const void*,size_t);
API int memcmp(const void*,const void*,size_t);
API void* malloc(size_t);
API void free(void*);
API void qsort(void*,size_t,size_t,int (*)(const void*,const void*));

#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_SHARE_READ 1
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define OPEN_EXISTING 3
#define CREATE_ALWAYS 2
#define FILE_MAP_READ 4
#define PAGE_READONLY 2
#define FILE_BEGIN 0
#define FILE_END 2
typedef struct { DWORD dwLowDateTime, dwHighDateTime; } FILETIME;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER;
typedef union { ULONGLONG QuadPart; struct { DWORD LowPart, HighPart; }; } ULARGE_INTEGER;
typedef struct { ULONG_PTR Internal, InternalHigh; DWORD Offset, OffsetHigh; HANDLE hEvent; } OVERLAPPED;
typedef struct {
    DWORD attributes;
    FILETIME creation, access, write;
    DWORD nFileSizeHigh, nFileSizeLow, reserved[2];
    char cFileName[260], alternate[14];
} WIN32_FIND_DATAA;
API HANDLE FindFirstFileA(const char*,WIN32_FIND_DATAA*);
API BOOL FindNextFileA(HANDLE,WIN32_FIND_DATAA*);
API BOOL FindClose(HANDLE);
API BOOL CreateDirectoryA(const char*,void*);
API BOOL DeleteFileA(const char*);
API BOOL RemoveDirectoryA(const char*);
API HANDLE CreateFileA(const char*,DWORD,DWORD,void*,DWORD,DWORD,HANDLE);
API BOOL WriteFile(HANDLE,const void*,DWORD,DWORD*,OVERLAPPED*);
API BOOL ReadFile(HANDLE,void*,DWORD,DWORD*,OVERLAPPED*);
API BOOL GetFileSizeEx(HANDLE,LARGE_INTEGER*);
API BOOL SetFilePointerEx(HANDLE,LARGE_INTEGER,LARGE_INTEGER*,DWORD);
API BOOL FlushFileBuffers(HANDLE);
API HANDLE CreateFileMappingA(HANDLE,void*,DWORD,DWORD,DWORD,const char*);
API void* MapViewOfFile(HANDLE,DWORD,DWORD,DWORD,size_t);
API BOOL UnmapViewOfFile(const void*);
API BOOL MoveFileA(const char*,const char*);
API BOOL CopyFileA(const char*,const char*,BOOL);
API DWORD GetFileAttributesA(const char*);

#define SEEK_SET 0
#define SEEK_END 2
#define _O_CREAT 0x100
#define _O_TRUNC 0x200
#define _O_BINARY 0x8000
#define _O_RDWR 2
#define _S_IREAD 0x100
#define _S_IWRITE 0x80
struct _stat64 {
    unsigned dev;
    unsigned short ino, mode;
    short links, uid, gid;
    unsigned rdev;
    long long st_size, atime, mtime, ctime;
};
API int _stat64(const char*,struct _stat64*);
API int _open(const char*,int,...);
API int _close(int);
API long _filelength(int);
API long _lseek(int,long,int);
API int _read(int,void*,unsigned);
API int _write(int,const void*,unsigned);
API FILE* fopen(const char*,const char*);
API int fclose(FILE*);
API size_t fread(void*,size_t,size_t,FILE*);
API size_t fwrite(const void*,size_t,size_t,FILE*);
API int fseek(FILE*,long,int);
API long ftell(FILE*);
API int fgetc(FILE*);
API int feof(FILE*);
API void rewind(FILE*);
API int fprintf(FILE*,const char*,...);
API int fputs(const char*,FILE*);
API char* fgets(char*,int,FILE*);
API int fscanf(FILE*,const char*,...);
API int rename(const char*,const char*);
API int remove(const char*);

#ifdef __cplusplus
}
#endif

// Clang calls __chkstk before adjusting RSP for a large fixed frame. Probe
// each intervening guest page, preserving RAX and argument registers.
__asm__(".text\n.globl __chkstk\n__chkstk:\n"
        "leaq 8(%rsp), %r11\nmovq %rax, %r10\n"
        "1: cmpq $4096, %r10\njb 2f\n"
        "subq $4096, %r11\ntestb $0, (%r11)\nsubq $4096, %r10\njmp 1b\n"
        "2: subq %r10, %r11\ntestb $0, (%r11)\nretq\n");
