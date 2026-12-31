#pragma once

#include "win64/runtime/core_foundation.hpp"

#import <Foundation/Foundation.h>

// Name a class as TM_CLASS(Foundation, NSString) and a string literal as
// TM_STRING("text"). Any of @"text", @1, @(x), @[] and @{} would make the
// executable link Foundation again.
#define NSDefaultRunLoopMode TM_SYMBOL(CoreFoundation, NSDefaultRunLoopMode)
#define TM_STRING(text) ((__bridge NSString*)CFSTR(text))
