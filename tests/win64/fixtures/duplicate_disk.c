// Distinct handle flags and access, shared file cursor and I/O completion binding.
#include "api.h"
IMPORT int DuplicateHandle(handle, handle, handle, handle*, u32, int, u32);
IMPORT int GetHandleInformation(handle,u32*);
IMPORT int SetHandleInformation(handle,u32,u32);
IMPORT int SetEndOfFile(handle);
IMPORT u32 GetFileAttributesW(const u16*);
IMPORT handle CreateFileMappingW(handle,void*,u32,u32,u32,const u16*);
IMPORT void* MapViewOfFile(handle,u32,u32,u32,u64);
IMPORT int UnmapViewOfFile(void*);
IMPORT handle CreateIoCompletionPort(handle,handle,u64,u32);
IMPORT int GetQueuedCompletionStatus(handle,u32*,u64*,void**,u32);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define READ 0x80000000u
#define WRITE 0x40000000u
#define BAD ((handle)-1)

u32 entry(void) {
    handle self=GetCurrentProcess(), alias=0, reader=0, another=0;
    struct { u32 length; void* descriptor; int inherit; } attr={24,0,1};
    const u16* path=W("shared-\u03a9.txt");
    handle file=CreateFileW(path,READ|WRITE,7,&attr,2,0,0);
    CHECK(file!=BAD);
    u32 flags=99, n=0;
    CHECK(GetHandleInformation(file,&flags) && flags==1);
    CHECK(WriteFile(file,"abcdef",6,&n,0) && n==6);
    CHECK(DuplicateHandle(self,file,self,&alias,0,0,2) && alias && alias!=file);
    CHECK(GetHandleInformation(alias,&flags) && flags==0);
    CHECK(SetHandleInformation(alias,3,2));
    CHECK(!CloseHandle(alias) && GetLastError()==6);
    CHECK(GetHandleInformation(file,&flags) && flags==1);
    CHECK(GetHandleInformation(alias,&flags) && flags==2);
    CHECK(SetHandleInformation(alias,2,0));
    CHECK(SetFilePointerEx(alias,1,0,0));
    char b[4];
    CHECK(ReadFile(file,b,2,&n,0) && n==2 && b[0]=='b' && b[1]=='c');
    CHECK(DuplicateHandle(self,file,self,&reader,READ,1,0));
    CHECK(GetHandleInformation(reader,&flags) && flags==1);
    CHECK(!WriteFile(reader,"x",1,&n,0) && !n && GetLastError()==5);
    CHECK(!SetEndOfFile(reader) && GetLastError()==5);
    CHECK(!DuplicateHandle(self,reader,self,&another,WRITE,0,0) && GetLastError()==5);
    CHECK(!CreateFileMappingW(reader,0,PAGE_READWRITE,0,0,0) && GetLastError()==5);
    CHECK(ReadFile(reader,b,1,&n,0) && n==1 && b[0]=='d');
    CHECK(CloseHandle(file));
    // Moving a handle within a process with the same access keeps its value.
    CHECK(DuplicateHandle(self,reader,self,&another,0,0,3) && another==reader);
    CHECK(GetHandleInformation(another,&flags) && flags==0);
    CHECK(ReadFile(another,b,2,&n,0) && n==2 && b[0]=='e' && b[1]=='f');
    CHECK(!DuplicateHandle(self,another,self,(handle*)1,0,0,3) && GetLastError()==998);
    CHECK(!CloseHandle(another) && GetLastError()==6);
    handle map=CreateFileMappingW(alias,0,PAGE_READWRITE,0,0,0);
    CHECK(map && DuplicateHandle(self,map,self,&reader,4,0,0));
    CHECK(CloseHandle(map) && CloseHandle(alias));
    CHECK(!MapViewOfFile(reader,2,0,0,0) && GetLastError()==5);
    char* view=MapViewOfFile(reader,4,0,0,0);
    CHECK(view && view[0]=='a' && view[5]=='f' && CloseHandle(reader));
    CHECK(view[3]=='d' && UnmapViewOfFile(view));
    file=CreateFileW(path,READ|WRITE,7,0,3,0x44000000u,0); // overlapped, delete on close
    CHECK(file!=BAD && DuplicateHandle(self,file,self,&alias,0,0,2));
    handle port=CreateIoCompletionPort(file,0,0x1234567887654321ull,1);
    CHECK(port && CloseHandle(file));
    u64 overlap[4]={0,0,2,0}, key=0;
    void* completed=0;
    CHECK(ReadFile(alias,b,2,&n,overlap) && n==2 && b[0]=='c' && b[1]=='d');
    CHECK(GetQueuedCompletionStatus(port,&n,&key,&completed,0) && completed==overlap &&
          key==0x1234567887654321ull && n==2);
    CHECK(CloseHandle(alias) && CloseHandle(port));
    CHECK(GetFileAttributesW(path)==0xffffffff && GetLastError()==2);
    CHECK(PRINT("Duplicated disk handles and sections OK\n"));
    return 0;
}
