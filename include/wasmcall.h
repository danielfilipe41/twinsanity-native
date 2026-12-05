#pragma once

// The web build's indirect calls into the retail program's functions. It links without -sEMULATE_FUNCTION_POINTER_CASTS (that
// cannot be linked together with JSPI and threads), and wasm's typed indirect calls trap where a call site names another
// signature than the function's own, which the decomp does in places the x86 and MIPS conventions let through: a vtable slot
// one class declares with an argument another's function does not take, a result a site ignores. So CallVirtual (gcc2.h)
// checks the function it is about to call: the loader records each retail function's wasm signature by its table index
// (retaildata.cpp, from the table tools/wasm_signatures.py writes at the link), and a call whose site disagrees goes through
// WasmCallBySignature with its arguments carried the way the emulation carried them (wasmcast.h). The check is one load and
// one compare; nothing else on any platform changes.
#include "common.h"
#include "wasmcast.h"

#include <cstdint>

namespace WasmCall
{
// The signatures of the functions in the module's table, by table index (0: not known, called as the site says)
extern const u32* g_Signatures;
extern u32 g_SignatureCount;

// The most arguments a retail function takes, `this` included
constexpr u32 MostArguments = 12;

// A call to `function`, whose own signature is `signature`, with the arguments by position as 64-bit words: the generated
// switch over every signature the retail functions have (build/web/runtime/retail_signatures.cpp)
u64 CallBySignature(u32 signature, void* function, const u64* arguments);

// A type's letter in a signature string, as tools/wasm_signatures.py writes them: i i32, j i64, f f32, d f64, v nothing
template <typename T>
constexpr char Letter()
{
    if constexpr (std::is_void_v<T>)
    {
        return 'v';
    }
    else if constexpr (std::is_same_v<T, f32>)
    {
        return 'f';
    }
    else if constexpr (std::is_same_v<T, double>)
    {
        return 'd';
    }
    else if constexpr (std::is_pointer_v<T> || std::is_reference_v<T> || std::is_null_pointer_v<T>)
    {
        return 'i';
    }
    else if constexpr (std::is_enum_v<T>)
    {
        return Letter<std::underlying_type_t<T>>();
    }
    else
    {
        static_assert(std::is_integral_v<T>, "a retail call passes scalars and pointers only");
        return sizeof(T) == 8 ? 'j' : 'i';
    }
}

// FNV-1a of the signature string (its parameters' letters, '>', the result's letter): the same hash the tool writes
template <typename Result, typename... Params>
constexpr u32 SignatureOf()
{
    const char text[] = {Letter<Params>()..., '>', Letter<Result>()};
    u32 hash = 2166136261u;
    for (char c : text)
    {
        hash = (hash ^ static_cast<u8>(c)) * 16777619u;
    }
    return hash;
}

template <typename T>
inline u64 Word(T value)
{
    if constexpr (std::is_null_pointer_v<T>)
    {
        return 0;
    }
    else
    {
        return WasmBits(value);
    }
}

// The call the site makes, to a function that has another signature. Out of line: the check is what every virtual call carries,
// this only the rare one that disagrees
template <typename Result, typename... Args>
__attribute__((noinline)) Result Dispatch(u32 signature, void* function, void* self, Args... args)
{
    static_assert(sizeof...(Args) + 1 <= MostArguments, "more arguments than a retail function takes");
    u64 words[MostArguments] = {Word(self), Word(args)...};
    const u64 result = CallBySignature(signature, function, words);
    if constexpr (!std::is_void_v<Result>)
    {
        return FromWasmBits<Result>(result);
    }
    else
    {
        (void)result;
    }
}
}
