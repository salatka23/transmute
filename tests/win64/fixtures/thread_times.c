#include "api.h"

typedef int (*Query)(handle,u64*,u64*,u64*,u64*);
typedef int (*Set)(handle,int);
typedef int (*Get)(handle);
typedef u32 (*Resume)(handle);
static Query query;
static Get priority;
static u64 creation;
static volatile u32 checksum;
static u32 worker(void* raw) {
    u64 born,exit,kernel,user;
    if (raw!=(void*)71 || priority(GetCurrentThread())!=-1) return 11;
    if(!query(GetCurrentThread(),&born,&exit,&kernel,&user) || creation!=born || exit) return 12;
    for (unsigned i=0;i<10000;++i)checksum+=i;
    return 17;
}
int entry(void) {
    handle k=GetModuleHandleW(W("kernel32"));
    query=(Query)GetProcAddress(k,"GetThreadTimes");
    priority=(Get)GetProcAddress(k,"GetThreadPriority");
    Resume resume=(Resume)GetProcAddress(k,"ResumeThread");
    Set set=(Set)GetProcAddress(k,"SetThreadPriority");
    if (!query || !resume || !priority || !set) return 1;
    u64 born,exit,system,user;
    if(!query(GetCurrentThread(),&born,&exit,&system,&user) || !born || exit) return 2;
    if (priority(GetCurrentThread())!=0 || priority(0)!=0x7fffffff || GetLastError()!=6) return 3;
    handle t=CreateThread(0,0,worker,(void*)71,4,0);
    if (!t || !query(t,&creation,&exit,&system,&user) || creation<born || exit || system || user) return 4;
    if (!set(t,-1) || set(t,127) || GetLastError()!=87 || priority(t)!=-1 || priority(GetCurrentThread())) return 5;
    if (resume(t)!=1 || WaitForSingleObject(t,5000)) return 6;
    u32 result=0;
    if (!GetExitCodeThread(t,&result) || result!=17 || checksum!=49995000) return 7;
    if (!query(t,&born,&exit,&system,&user) || born!=creation || exit<born || !(system+user))return 8;
    u64 b,e,s,u;
    if (!query(t,&b,&e,&s,&u) || b!=born || e!=exit || s!=system || u!=user) return 9;
    if (!CloseHandle(t) || query(t,&b,&e,&s,&u) || GetLastError()!=6)return 10;
    return PRINT("thread CPU times and guest priorities OK\n") ? 0 : 13;
}
