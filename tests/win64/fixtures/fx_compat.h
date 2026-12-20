#pragma once
#include "api.h"
// Names used by the shared FX code-generation corpus.
typedef unsigned char uint8_t;
typedef u32 DWORD;
typedef u64 size_t;
#define NULL ((void*)0)
#define stdout ((void*)1)
IMPORT int printf(const char*, ...);
IMPORT int fflush(void*);
IMPORT void* memcpy(void*, const void*, size_t);
