#pragma once
#include <cstddef>
#include <cstdint>
namespace bvn {
// Borrow a ByteArray only during one instruction. A script conversion may
// resize it or change the current domain, so never retain the byte pointer.
using DomainBytes = uint8_t* (*)(uint64_t, bool, size_t&);
constexpr size_t minDomainBytes = 1024;
void bindDomainBytes(DomainBytes fn);
uint64_t domainBuffer(int id);
void setDomainBuffer(int id, uint64_t atom);
void installDomainMemory(uint64_t ad);
}
