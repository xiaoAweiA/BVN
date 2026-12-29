#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

namespace bvn {
class DisplayList;
void installResourceEvents(uint64_t global);
void dispatchProgress(DisplayList& dl,uint64_t target,size_t done,size_t total);
void dispatchIoError(DisplayList& dl,uint64_t target,int code,const std::string& detail);
uint64_t installUrlVariables(uint64_t global);

// An asynchronous request may be cancelled or replaced from any callback.
// Check the ticket again before sending the next event in the same batch.
uint64_t beginResourceRequest(uint64_t loader);
bool currentResourceRequest(uint64_t loader,uint64_t ticket);
void cancelResourceRequest(uint64_t loader);
bool reportLoaderProgress(DisplayList& dl,uint64_t loader,uint64_t ticket,size_t total);
}
