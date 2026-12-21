// Internal glue between the Objective-C runtime core (objc_runtime.cpp) and the
// native Foundation classes (foundation.cpp). Not part of the public API.
#pragma once

#include <string>

#include "objc_runtime.h"

namespace ilayer::objc::detail {

// Creates a built-in class (plus metaclass) whose instances are `instanceSize` bytes
// (the first word is the isa pointer). `super` must be a registered class.
Class defineNativeClass(const char* name, Class super, uint32_t instanceSize);
void addNativeMethod(Class cls, const char* name, void* fn);       // instance method
void addNativeClassMethod(Class cls, const char* name, void* fn);  // class method

void* allocInstance(Class cls);        // zeroed instance with retain count 1
void* retainObj(void* o);
void releaseObj(void* o);
void* autoreleaseObj(void* o);
void nsobjectDealloc(void* self);      // runs ivar destructors and frees
IMP lookupForSendImp(void* self, SEL s);
bool isKindOf(void* obj, Class cls);

// Foundation (foundation.cpp)
void initFoundation();
void* foundationResolve(const std::string& symbol);  // nullptr when unknown
bool isBlockObject(const void* obj);                 // isa is one of the _NSConcrete*Block classes
void* blockRetain(void* block);
void blockRelease(void* block);

// printf-style formatting used by NSLog / stringWithFormat: (exposed for tests).
// `args` points at 8-byte argument slots, as laid out on the stack by the Darwin
// arm64 variadic calling convention.
std::string formatWithArgs(const char* fmt, const uint64_t* args);

}  // namespace ilayer::objc::detail
