// Stage 4: a small Objective-C runtime for images loaded by the Stage 3 loader.
//
// It reads the objc2 metadata of a loaded image (classes, categories, protocols,
// selector references), keeps its own class / method tables, and exports the
// libobjc entry points compiled code calls (objc_msgSend, retain/release, ...).
// Class objects stay where the compiler put them (in the image); instances are
// plain heap blocks whose first word is the isa pointer.
//
// Not supported: arm64e, dynamic class creation, weak references, exceptions,
// associated objects, Swift classes. Classes whose superclass changed size get their
// ivars slid (see registerImage).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "../loader/loader.h"

namespace ilayer::objc {

// Memory layout of `struct objc_class` (objc2 ABI, 64-bit).
struct ObjcClass {
    ObjcClass* isa;
    ObjcClass* superclass;
    void* cache;
    uintptr_t vtable;
    uintptr_t bits;  // class_ro_t* | flags
};

using Class = ObjcClass*;
using SEL = const char*;  // interned: equal selectors have equal pointers
using IMP = void*;

SEL registerSelector(const char* name);
Class lookUpClass(const std::string& name);
std::string classNameOf(Class cls);

// Finds the implementation of `sel` for instances of `cls` (class methods: pass the
// metaclass). Returns nullptr when there is none. Does not run +initialize.
IMP lookupMethod(Class cls, SEL sel);

struct ImageSummary {
    size_t classes = 0;
    size_t categories = 0;
    size_t protocols = 0;
    size_t selectorRefs = 0;
    size_t loadMethods = 0;
    std::vector<std::string> classNames;
    std::vector<std::string> warnings;
};

// Registers the Objective-C metadata of `image` and runs +load methods. Intended
// to be called from the loader's FixupHook (segments still writable), but any
// time before the image runs works if the selector references are writable.
bool registerImage(loader::LoadedImage& image, ImageSummary* summary, std::string* error);

// Number of objects allocated and not yet deallocated (leak checks in tests).
size_t liveObjectCount();

// Provides libobjc: the NSObject class, objc_* functions and data symbols.
class ObjcShim : public loader::SymbolResolver {
public:
    void* resolve(const std::string& library, const std::string& symbol) override;
};

// Asks several resolvers in order.
class CompositeResolver : public loader::SymbolResolver {
public:
    explicit CompositeResolver(std::vector<loader::SymbolResolver*> parts) : parts_(std::move(parts)) {}
    void* resolve(const std::string& library, const std::string& symbol) override;

private:
    std::vector<loader::SymbolResolver*> parts_;
};

}  // namespace ilayer::objc
