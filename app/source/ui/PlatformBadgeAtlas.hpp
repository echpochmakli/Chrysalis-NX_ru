#pragma once
#include <cstdint>

// Auto-generated 2x Retina platform logo sprite atlas metadata (36 systems).
namespace chrysalis::draw {

enum class PlatformLogoId : uint8_t {
    Switch = 0,
    Homebrew = 1,
    Nes = 2,
    Snes = 3,
    N64 = 4,
    GameCube = 5,
    Wii = 6,
    GameBoy = 7,
    GameBoyColor = 8,
    Gba = 9,
    Nds = 10,
    N3ds = 11,
    VirtualBoy = 12,
    Psx = 13,
    Ps2 = 14,
    Psp = 15,
    MasterSystem = 16,
    Genesis = 17,
    MegaDrive = 18,
    SegaCd = 19,
    Sega32x = 20,
    GameGear = 21,
    Saturn = 22,
    Dreamcast = 23,
    Naomi = 24,
    Atomiswave = 25,
    FbNeo = 26,
    Arcade = 27,
    Atari2600 = 28,
    WonderSwan = 29,
    WonderSwanColor = 30,
    Msx = 31,
    ColecoVision = 32,
    Sg1000 = 33,
    PcEngine = 34,
    NeoGeo = 35,
    Count = 36,
    None = 255,
};

struct PlatformBadgeSprite {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    uint8_t  bgMode; // 0 = dark frosted glass pill, 1 = vibrant platform-colored pill
};

inline constexpr uint32_t kPlatformBadgeColors[36] = {
    0xE6303EFFu, // Switch
    0x1CC98CFFu, // Homebrew
    0xD93842FFu, // Nes
    0x7A54E6FFu, // Snes
    0x249C56FFu, // N64
    0x6254DCFFu, // GameCube
    0x269AD8FFu, // Wii
    0x5A667AFFu, // GameBoy
    0xD88E1EFFu, // GameBoyColor
    0x5B52DCFFu, // Gba
    0xDE4466FFu, // Nds
    0xDC3C46FFu, // N3ds
    0xCC2430FFu, // VirtualBoy
    0x3E5C98FFu, // Psx
    0x244EC8FFu, // Ps2
    0x2878D8FFu, // Psp
    0x2456B0FFu, // MasterSystem
    0x2456B0FFu, // Genesis
    0x2456B0FFu, // MegaDrive
    0x2C5488FFu, // SegaCd
    0x365A96FFu, // Sega32x
    0x2068C4FFu, // GameGear
    0x285EC0FFu, // Saturn
    0xE06E1EFFu, // Dreamcast
    0xD85620FFu, // Naomi
    0x228A68FFu, // Atomiswave
    0xD87616FFu, // FbNeo
    0xD88218FFu, // Arcade
    0xC83028FFu, // Atari2600
    0xCC3A5CFFu, // WonderSwan
    0xCC3A5CFFu, // WonderSwanColor
    0x3A68B8FFu, // Msx
    0xC4362CFFu, // ColecoVision
    0x2E62A4FFu, // Sg1000
    0xCC382EFFu, // PcEngine
    0xC8981EFFu, // NeoGeo
};

inline constexpr PlatformBadgeSprite kBadgeRectsEmblem[36] = {
    {43, 7, 34, 34, 1}, // Switch
    {169, 7, 22, 34, 1}, // Homebrew
    {248, 7, 104, 33, 1}, // Nes
    {401, 11, 38, 26, 0}, // Snes
    {523, 7, 34, 34, 0}, // N64
    {645, 7, 29, 34, 0}, // GameCube
    {24, 55, 71, 34, 1}, // Wii
    {128, 63, 104, 18, 1}, // GameBoy
    {248, 57, 104, 29, 1}, // GameBoyColor
    {368, 57, 104, 29, 1}, // Gba
    {488, 64, 104, 15, 1}, // Nds
    {608, 65, 104, 13, 1}, // N3ds
    {8, 106, 104, 27, 1}, // VirtualBoy
    {161, 105, 38, 29, 0}, // Psx
    {248, 111, 104, 18, 1}, // Ps2
    {368, 103, 104, 34, 1}, // Psp
    {493, 103, 93, 34, 1}, // MasterSystem
    {608, 107, 104, 25, 1}, // Genesis
    {8, 155, 104, 26, 1}, // MegaDrive
    {128, 160, 104, 15, 1}, // SegaCd
    {255, 151, 89, 34, 1}, // Sega32x
    {385, 151, 70, 34, 0}, // GameGear
    {521, 155, 38, 25, 0}, // Saturn
    {641, 151, 38, 34, 0}, // Dreamcast
    {8, 204, 104, 23, 1}, // Naomi
    {128, 204, 104, 24, 1}, // Atomiswave
    {281, 200, 38, 31, 0}, // FbNeo
    {368, 208, 104, 16, 1}, // Arcade
    {521, 200, 38, 31, 1}, // Atari2600
    {608, 208, 104, 16, 1}, // WonderSwan
    {8, 249, 104, 30, 1}, // WonderSwanColor
    {130, 247, 100, 34, 1}, // Msx
    {248, 248, 104, 31, 1}, // ColecoVision
    {368, 256, 104, 15, 1}, // Sg1000
    {505, 247, 70, 34, 1}, // PcEngine
    {608, 255, 104, 18, 1}, // NeoGeo
};

inline constexpr PlatformBadgeSprite kBadgeRectsColor[36] = {
    {15, 12, 257, 72, 1}, // Switch
    {408, 12, 47, 72, 0}, // Homebrew
    {588, 29, 264, 38, 0}, // Nes
    {876, 23, 264, 49, 0}, // Snes
    {1164, 18, 264, 59, 0}, // N64
    {1452, 19, 264, 58, 0}, // GameCube
    {68, 108, 151, 72, 0}, // Wii
    {300, 120, 264, 47, 0}, // GameBoy
    {588, 129, 264, 30, 0}, // GameBoyColor
    {904, 108, 208, 72, 0}, // Gba
    {1164, 125, 264, 38, 0}, // Nds
    {1452, 128, 264, 31, 0}, // N3ds
    {12, 204, 264, 71, 0}, // VirtualBoy
    {300, 215, 264, 50, 0}, // Psx
    {588, 217, 264, 46, 0}, // Ps2
    {890, 204, 235, 72, 0}, // Psp
    {1171, 204, 250, 72, 0}, // MasterSystem
    {1452, 212, 264, 55, 0}, // Genesis
    {12, 315, 264, 42, 0}, // MegaDrive
    {300, 318, 264, 36, 0}, // SegaCd
    {588, 321, 264, 29, 0}, // Sega32x
    {876, 303, 264, 65, 0}, // GameGear
    {1164, 317, 264, 37, 0}, // Saturn
    {1452, 314, 264, 44, 0}, // Dreamcast
    {12, 403, 264, 57, 0}, // Naomi
    {300, 402, 264, 60, 0}, // Atomiswave
    {588, 402, 264, 60, 0}, // FbNeo
    {876, 410, 264, 43, 0}, // Arcade
    {1164, 402, 264, 59, 0}, // Atari2600
    {1452, 415, 264, 34, 0}, // WonderSwan
    {12, 502, 264, 51, 0}, // WonderSwanColor
    {325, 492, 213, 72, 0}, // Msx
    {598, 492, 244, 72, 0}, // ColecoVision
    {876, 494, 264, 67, 0}, // Sg1000
    {1221, 492, 149, 72, 0}, // PcEngine
    {1550, 492, 67, 72, 0}, // NeoGeo
};

inline constexpr PlatformBadgeSprite kBadgeRectsWhite[36] = {
    {15, 12, 257, 72, 1}, // Switch
    {408, 12, 47, 72, 1}, // Homebrew
    {607, 12, 226, 72, 1}, // Nes
    {876, 15, 264, 65, 1}, // Snes
    {1164, 29, 264, 38, 1}, // N64
    {1452, 20, 264, 56, 1}, // GameCube
    {68, 108, 151, 72, 1}, // Wii
    {300, 121, 264, 46, 1}, // GameBoy
    {590, 108, 260, 72, 1}, // GameBoyColor
    {878, 108, 260, 72, 1}, // Gba
    {1164, 125, 264, 38, 1}, // Nds
    {1452, 128, 264, 32, 1}, // N3ds
    {12, 206, 264, 68, 1}, // VirtualBoy
    {300, 213, 264, 54, 1}, // Psx
    {588, 217, 264, 46, 1}, // Ps2
    {897, 204, 221, 72, 1}, // Psp
    {1198, 204, 196, 72, 1}, // MasterSystem
    {1452, 208, 264, 63, 1}, // Genesis
    {12, 303, 264, 65, 1}, // MegaDrive
    {300, 317, 264, 37, 1}, // SegaCd
    {626, 300, 188, 72, 1}, // Sega32x
    {876, 320, 264, 31, 1}, // GameGear
    {1164, 321, 264, 30, 1}, // Saturn
    {1452, 313, 264, 45, 1}, // Dreamcast
    {12, 403, 264, 57, 1}, // Naomi
    {300, 402, 264, 60, 1}, // Atomiswave
    {588, 414, 264, 35, 1}, // FbNeo
    {876, 412, 264, 40, 1}, // Arcade
    {1164, 403, 264, 57, 1}, // Atari2600
    {1452, 412, 264, 40, 1}, // WonderSwan
    {19, 492, 250, 72, 1}, // WonderSwanColor
    {325, 492, 213, 72, 1}, // Msx
    {598, 492, 244, 72, 1}, // ColecoVision
    {876, 509, 264, 38, 1}, // Sg1000
    {1221, 492, 149, 72, 1}, // PcEngine
    {1452, 505, 264, 46, 1}, // NeoGeo
};

} // namespace chrysalis::draw
