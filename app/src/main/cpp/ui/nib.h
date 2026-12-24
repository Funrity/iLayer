// Compiled Interface Builder files: the "NIBArchive" container used by .nib files inside .storyboardc
// bundles, plus a small in-memory store for the files of the running app's bundle.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ilayer::ui::nib {

struct Value {
    std::string key;
    int type = 9;  // 0..3 ints, 4 true, 5 false, 6 float, 7 double, 8 data, 9 nil, 10 object reference
    int64_t i = 0;
    double d = 0;
    std::string data;
    uint32_t ref = 0;
};

struct Object {
    std::string cls;
    std::vector<Value> values;
    const Value* find(const std::string& key) const {
        for (const auto& v : values)
            if (v.key == key) return &v;
        return nullptr;
    }
};

struct Archive {
    std::vector<Object> objects;
};

bool parse(const uint8_t* data, size_t size, Archive& out, std::string* error);

// The app's bundle files (paths relative to the .app directory, e.g. "Main.storyboardc/Info.plist").
void setBundle(std::map<std::string, std::vector<uint8_t>> files);
void clearBundle();
const std::vector<uint8_t>* bundleFile(const std::string& path);
std::vector<std::string> bundleList(const std::string& prefix);

// Messages about loading storyboards, shown in the run report.
void log(const std::string& line);
std::string takeLog();

}  // namespace ilayer::ui::nib
