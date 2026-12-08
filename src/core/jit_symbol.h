#pragma once

// Address of a runtime function for llvm::sys::DynamicLibrary::AddSymbol.
// POSIX requires that a function pointer converts to void* and back without
// loss; this is the one place in the compiler that relies on it.
template <typename Fn>
inline void* jitSymbolAddress(Fn* fn) {
    return reinterpret_cast<void*>(fn);
}
