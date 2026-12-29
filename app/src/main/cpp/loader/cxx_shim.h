#pragma once

#include <map>
#include <string>

namespace ilayer::loader {
void registerCxxShims(std::map<std::string, void*>& m);
}
