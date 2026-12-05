#pragma once

// A value carried across an indirect call whose two ends disagree on its type, the way Emscripten's
// -sEMULATE_FUNCTION_POINTER_CASTS carried it: through a 64-bit word, by position. An i32 (any integer, enum or pointer of 32
// bits or less, in its wasm form) goes in zero-extended, an f32 as its bits zero-extended, an i64 and an f64 as their 64 bits;
// out, the word is cut back to the width wanted and its bits read as that type. The web build links without the emulation
// (it cannot be linked together with JSPI and threads), so the calls that relied on it do this by hand: CallVirtual's check
// (gcc2.h) sends a call whose site and target disagree through WasmCall::CallBySignature (wasmcall.h), which uses these.
#include "common.h"

#include <cstdint>
#include <cstring>
#include <type_traits>

template <typename T>
inline u64 WasmBits(T value)
{
    if constexpr (std::is_pointer_v<T>)
    {
        return static_cast<u64>(static_cast<u32>(reinterpret_cast<uintptr_t>(value)));
    }
    else if constexpr (std::is_enum_v<T>)
    {
        return WasmBits(static_cast<std::underlying_type_t<T>>(value));
    }
    else if constexpr (std::is_same_v<T, f32>)
    {
        u32 bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }
    else if constexpr (std::is_same_v<T, double>)
    {
        u64 bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }
    else if constexpr (std::is_integral_v<T> && sizeof(T) <= 4)
    {
        // The value as the wasm i32 the ABI passes it in (a signed narrow type sign-extended to 32 bits), then widened
        return static_cast<u64>(static_cast<u32>(value));
    }
    else
    {
        static_assert(std::is_integral_v<T> && sizeof(T) == 8, "WasmBits: a type the wasm ABI passes in one value");
        return static_cast<u64>(value);
    }
}

template <typename T>
inline T FromWasmBits(u64 bits)
{
    if constexpr (std::is_void_v<T>)
    {
        return;
    }
    else if constexpr (std::is_pointer_v<T>)
    {
        return reinterpret_cast<T>(static_cast<uintptr_t>(static_cast<u32>(bits)));
    }
    else if constexpr (std::is_enum_v<T>)
    {
        return static_cast<T>(FromWasmBits<std::underlying_type_t<T>>(bits));
    }
    else if constexpr (std::is_same_v<T, f32>)
    {
        const u32 low = static_cast<u32>(bits);
        f32 value;
        std::memcpy(&value, &low, sizeof(value));
        return value;
    }
    else if constexpr (std::is_same_v<T, double>)
    {
        double value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }
    else if constexpr (std::is_integral_v<T> && sizeof(T) <= 4)
    {
        return static_cast<T>(static_cast<u32>(bits));
    }
    else
    {
        static_assert(std::is_integral_v<T> && sizeof(T) == 8, "FromWasmBits: a type the wasm ABI passes in one value");
        return static_cast<T>(bits);
    }
}

template <typename To, typename From>
inline To WasmCast(From value)
{
    return FromWasmBits<To>(WasmBits(value));
}
