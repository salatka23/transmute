#pragma once
#include "thread_api.h"

#define WT_EXECUTEDEFAULT 0
#define WT_EXECUTEONLYONCE 8
typedef void *PTP_CALLBACK_INSTANCE, *PTP_WORK, *PTP_TIMER, *PTP_WAIT;
typedef DWORD TP_WAIT_RESULT;
typedef void (*PoolCallback)(PTP_CALLBACK_INSTANCE, PVOID, PVOID);
typedef void (*WaitCallback)(PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT);
typedef void (*TimerCallback)(PVOID, BOOLEAN);
API PTP_WORK CreateThreadpoolWork(PoolCallback,PVOID,PVOID);
API void SubmitThreadpoolWork(PTP_WORK);
API void WaitForThreadpoolWorkCallbacks(PTP_WORK,BOOL);
API void CloseThreadpoolWork(PTP_WORK);
API BOOL TrySubmitThreadpoolCallback(void (*)(PTP_CALLBACK_INSTANCE,PVOID),PVOID,PVOID);
API PTP_TIMER CreateThreadpoolTimer(PoolCallback,PVOID,PVOID);
API void SetThreadpoolTimer(PTP_TIMER,FILETIME*,DWORD,DWORD);
API void WaitForThreadpoolTimerCallbacks(PTP_TIMER,BOOL);
API void CloseThreadpoolTimer(PTP_TIMER);
API PTP_WAIT CreateThreadpoolWait(WaitCallback,PVOID,PVOID);
API void SetThreadpoolWait(PTP_WAIT,HANDLE,FILETIME*);
API void WaitForThreadpoolWaitCallbacks(PTP_WAIT,BOOL);
API void CloseThreadpoolWait(PTP_WAIT);
API HANDLE CreateTimerQueue(void);
API BOOL CreateTimerQueueTimer(HANDLE*,HANDLE,TimerCallback,PVOID,DWORD,DWORD,DWORD);
API BOOL DeleteTimerQueueTimer(HANDLE,HANDLE,HANDLE);
API BOOL DeleteTimerQueueEx(HANDLE,HANDLE);
API BOOL QueueUserWorkItem(DWORD (*)(PVOID),PVOID,DWORD);
API BOOL RegisterWaitForSingleObject(HANDLE*,HANDLE,TimerCallback,PVOID,DWORD,DWORD);
API BOOL UnregisterWaitEx(HANDLE,HANDLE);
API DWORD QueueUserAPC(void (*)(ULONG_PTR),HANDLE,ULONG_PTR);
