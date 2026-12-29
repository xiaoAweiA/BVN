#pragma once
#include <cstdint>

namespace bvn {
// An optional compiler hint for a method whose only operation is returning
// one directly linked instance slot. Zero is never a linked slot index.
struct SlotRead {
    enum Kind : uint8_t { None, Any, Number, Signed, Unsigned, Boolean, String, Object };
    uint16_t index=0;
    Kind kind=None;
};
// Public method_info counts, in the same flattened order as the AOT symbols.
// A negative maximum denotes rest, arguments, or an explicit IGNORE_REST.
struct MethodArity {
    int minimum=0;
    int maximum=-1;
    bool looseClosure=false;
    bool needsArguments=false;
    // Function.length includes optional formals even with ...rest or arguments.
    int declared=-1;
    SlotRead read;
};
} // namespace bvn
