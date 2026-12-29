#pragma once
#include "bvn/as3rt.hpp"

namespace bvn::eventState {
// A listener may retain an Event between dispatches. The propagation bits
// last for one dispatch and the canceled state belongs to the Event itself.
// Allocate a private attachment only when a listener actually sets a bit.
enum Flag { Stop=1, Immediate=2, Canceled=4 };
inline const std::string key="eventFlags";

inline int flags(uint64_t event) {
    const auto bits=as3rt_host_data(event,key);
    return as3rt_tag_of(bits)==1 ? int(as3rt_payload(bits)) : 0;
}
inline void add(uint64_t event,int bits) {
    as3rt_set_host_data(event,key,as3rt_int(flags(event)|bits));
}
inline bool canceled(uint64_t event) {
    return (flags(event)&Canceled)!=0;
}
inline void begin(uint64_t event) {
    const int bits=flags(event);
    if (bits&(Stop|Immediate))
        as3rt_set_host_data(event,key,bits&Canceled ? as3rt_int(Canceled) : as3rt_undefined());
}
} // namespace bvn::eventState
