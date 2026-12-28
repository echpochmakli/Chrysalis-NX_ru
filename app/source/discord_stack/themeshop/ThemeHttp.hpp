#pragma once
// Chrysalis-NX already initializes sockets, nifm, and curl in main.cpp.
namespace themeshop::http {
inline bool initialize() { return true; }
inline void shutdown() {}
inline bool isInitialized() { return true; }
} // namespace themeshop::http
