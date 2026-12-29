#pragma once

#include <cstdint>
#include <array>

namespace bvn {

// Install the flash.geom value types used by fl.motion and authored timelines.
void flashApiInstallMatrix3D(uint64_t globalObj);
// Update the backing vector without applying the change back to its owner.
void flashStoreMatrix3D(uint64_t matrix,const std::array<double,16>& values);
std::array<double,16> flashReadMatrix3D(uint64_t matrix);
std::array<double,6> flashSpatialAxes(const std::array<double,16>& values);

} // namespace bvn
