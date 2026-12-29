// Registry of every image loaded into the process (the program and the dylibs
// bundled with it), plus the small part of dyld's API that Swift's runtime and
// other libraries use to find metadata sections in loaded images.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "loader.h"

namespace ilayer::loader {

// Registers `img` under `name` (a file name such as "libswiftCore.dylib").
// The main program always becomes dyld image index 0.
void registerLoadedImage(LoadedImage* img, const std::string& name, bool isMain = false);
void unregisterLoadedImage(LoadedImage* img);
void clearLoadedImages();
size_t loadedImageCount();

// "libswiftCore.dylib+0x1234" when `addr` lies inside a registered image other than `except`; "" otherwise.
std::string describeInOtherImage(const LoadedImage* except, uintptr_t addr);

// Looks `symbol` up in every registered image except the main program (flat namespace).
void* findInDylibs(const std::string& symbol);

void registerDyldShims(std::map<std::string, void*>& m);

}  // namespace ilayer::loader
