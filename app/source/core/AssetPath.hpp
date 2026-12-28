#pragma once
#include <string>
#include <sys/stat.h>

namespace chrysalis {

// Under CHRYSALIS_QLAUNCH (Atmosphère ECS ExeFS), there is no RomFS mounted;
// all bundled fonts, shaders, sounds, and CA certs live on microSD.
inline std::string assetPath(const char* relativePath) {
#ifdef CHRYSALIS_QLAUNCH
    return std::string("sdmc:/switch/ChrysalisNX/assets/") + relativePath;
#else
    return std::string("romfs:/") + relativePath;
#endif
}

inline std::string assetPath(const std::string& relativePath) {
    return assetPath(relativePath.c_str());
}

} // namespace chrysalis
