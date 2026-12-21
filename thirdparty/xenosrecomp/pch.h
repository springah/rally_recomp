// The includes and helpers XenosRecomp's sources expect from their precompiled
// header, cut down to what the translator itself needs (the original also
// pulls in the compiler, a hash and two compressors for its own main program).

#pragma once

#include <cstring>
#include <iterator>
#include <string_view>

#include <bit>
#include <cassert>
#include <cstdint>
#include <map>
#include <fmt/core.h>
#include <string>
#include <unordered_map>

template<typename T>
static T byteSwap(T value)
{
    if constexpr (sizeof(T) == 1)
        return value;
    else if constexpr (sizeof(T) == 2)
        return static_cast<T>(__builtin_bswap16(static_cast<uint16_t>(value)));
    else if constexpr (sizeof(T) == 4)
        return static_cast<T>(__builtin_bswap32(static_cast<uint32_t>(value)));
    else if constexpr (sizeof(T) == 8) 
        return static_cast<T>(__builtin_bswap64(static_cast<uint64_t>(value)));

    assert(false && "Unexpected byte size.");
    return value;
}

template<typename T>
struct be
{
    T value;

    T get() const
    {
        if constexpr (std::is_enum_v<T>)
            return T(byteSwap(std::underlying_type_t<T>(value)));
        else
            return byteSwap(value);
    }

    operator T() const
    {
        return get();
    }
};  
