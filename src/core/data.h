// Base class for all data flowing through the node graph. See docs/spec/03-data-model.md.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace vfx {

enum class DataType : uint8_t { None = 0, Geometry, Image, Volume, Scene };

inline const char* dataTypeName(DataType t) {
    switch (t) {
        case DataType::Geometry: return "geometry";
        case DataType::Image: return "image";
        case DataType::Volume: return "volume";
        case DataType::Scene: return "scene";
        default: return "none";
    }
}

// Data objects are immutable once published to the graph (shared as shared_ptr<const T>).
// A node that wants to modify its input makes a copy (copy-on-write at node granularity).
class Data {
public:
    virtual ~Data() = default;
    virtual DataType type() const = 0;
    virtual size_t memoryUsage() const = 0;
};

using DataPtr = std::shared_ptr<const Data>;

} // namespace vfx
