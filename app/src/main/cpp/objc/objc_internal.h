// Internal glue between the Objective-C runtime core (objc_runtime.cpp) and the
// native Foundation classes (foundation.cpp). Not part of the public API.
#pragma once

#include <string>
#include <vector>

#include "objc_runtime.h"

namespace ilayer::objc::detail {

// Creates a built-in class (plus metaclass) whose instances are `instanceSize` bytes
// (the first word is the isa pointer). `super` must be a registered class.
Class defineNativeClass(const char* name, Class super, uint32_t instanceSize);
void addNativeMethod(Class cls, const char* name, void* fn);       // instance method
void addNativeClassMethod(Class cls, const char* name, void* fn);  // class method

// Placeholder for a framework class we do not implement (UIKit/Foundation/SafariServices...): every
// message it does not know returns nil, so programs get further instead of dying. Listed for the report.
// Lenient messaging: unknown selectors answer nil and are logged ("-[Class sel] xN") instead of crashing.
void setLenientMessages(bool on);
std::vector<std::string> lenientMessageLog();

Class makeStubClass(const std::string& name);
std::vector<std::string> stubbedClasses();

void* allocInstance(Class cls);        // zeroed instance with retain count 1
void* retainObj(void* o);
void releaseObj(void* o);
void* autoreleaseObj(void* o);
void* poolPush();                      // autorelease pool of the calling thread
void poolPop(void* token);
void nsobjectDealloc(void* self);      // runs ivar destructors and frees
IMP lookupForSendImp(void* self, SEL s);
bool isKindOf(void* obj, Class cls);
bool setIvarByName(void* obj, const std::string& name, void* value);  // compiled classes only

// Foundation (foundation.cpp)
void initFoundation();
void* foundationResolve(const std::string& symbol);  // nullptr when unknown
bool isBlockObject(const void* obj);                 // isa is one of the _NSConcrete*Block classes
void* blockRetain(void* block);
void blockRelease(void* block);

// Helpers for other native modules (UIKit). Results of the *Make functions are autoreleased.
std::string nsStringValue(void* str);
void* nsStringMake(const std::string& utf8);
bool nsIsString(void* obj);
void* nsArrayMake(const std::vector<void*>& items);

void initFoundationMore();
void* foundationMoreResolve(const std::string& symbol);
void initFoundationExtra();                              // foundation_extra.cpp
void* foundationExtraResolve(const std::string& symbol);

// UIKit (ui/uikit.cpp)
void initUIKit();
void publishFrameForTests();
void handleTouchForTests(int phase, double x, double y);
void* uikitResolve(const std::string& symbol);  // nullptr when unknown

// printf-style formatting used by NSLog / stringWithFormat: (exposed for tests).
// `args` points at 8-byte argument slots, as laid out on the stack by the Darwin
// arm64 variadic calling convention.
std::string formatWithArgs(const char* fmt, const uint64_t* args);

}  // namespace ilayer::objc::detail
