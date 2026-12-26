#pragma once
#include <string>
#include <sys/stat.h>

namespace cocoon {

// Under COCOON_QLAUNCH (Atmosphère ECS ExeFS), there is no RomFS mounted;
// all bundled fonts, shaders, sounds, and CA certs live on microSD.
inline std::string assetPath(const char* relativePath) {
#ifdef COCOON_QLAUNCH
    std::string primary = std::string("sdmc:/switch/ChrysalisNX/assets/") + relativePath;
    struct stat st{};
    if (::stat(primary.c_str(), &st) == 0) return primary;
    std::string legacy = std::string("sdmc:/switch/CocoonNX/assets/") + relativePath;
    if (::stat(legacy.c_str(), &st) == 0) return legacy;
    return primary;
#else
    return std::string("romfs:/") + relativePath;
#endif
}

inline std::string assetPath(const std::string& relativePath) {
    return assetPath(relativePath.c_str());
}

} // namespace cocoon
