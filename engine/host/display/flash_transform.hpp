#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace bvn {
struct DlNode;
bool flashSpatialField(DlNode& node,std::string_view key,uint64_t& value,bool write);
void flashInstallSpatialMethods(uint64_t target);
bool flashProjectPoint(const DlNode& node,bool inverse,double& x,double& y);

void flashApiInstallTransform(uint64_t globalObj);
uint64_t flashDisplayTransform(DlNode& node);

// A Matrix3D assigned through Transform remains a live object in AS3.
void flashUpdateAttachedMatrix3D(uint64_t matrix, const std::array<double,16>& values);

} // namespace bvn
