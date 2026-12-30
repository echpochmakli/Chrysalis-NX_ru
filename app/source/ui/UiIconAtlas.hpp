#pragma once
#include <cstdint>

// Auto-generated 2x Retina sculpted Dock & UI hardware/brand sprite atlas metadata.
namespace chrysalis::draw {

enum class UiIconId : uint8_t {
    DockHome = 0,
    DockGrid = 1,
    DockCoverFlow = 2,
    DockHero = 3,
    DockSnapshots = 4,
    DockEshop = 5,
    DockBrowser = 6,
    DockYtMusic = 7,
    DockVisualLight = 8,
    DockVisualDark = 9,
    DockVisualGlass = 10,
    DockSettings = 11,
    GameCardSolid = 12,
    GameCardOutline = 13,
    GiftBow = 14,
    BrandDiscord = 15,
    BrandYtMusic = 16,
    BrandSpotify = 17,
    Count = 18,
};

struct UiIconSprite {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
};

inline constexpr UiIconSprite kUiIconRects[18] = {
    {6, 5, 84, 86}, // DockHome
    {102, 5, 84, 86}, // DockGrid
    {198, 5, 84, 86}, // DockCoverFlow
    {294, 5, 84, 86}, // DockHero
    {390, 5, 84, 86}, // DockSnapshots
    {486, 5, 84, 86}, // DockEshop
    {6, 101, 84, 86}, // DockBrowser
    {102, 101, 84, 86}, // DockYtMusic
    {198, 101, 84, 86}, // DockVisualLight
    {294, 101, 84, 86}, // DockVisualDark
    {390, 101, 84, 86}, // DockVisualGlass
    {486, 101, 84, 86}, // DockSettings
    {16, 200, 64, 80}, // GameCardSolid
    {111, 200, 66, 80}, // GameCardOutline
    {196, 209, 88, 61}, // GiftBow
    {298, 211, 76, 58}, // BrandDiscord
    {394, 202, 76, 76}, // BrandYtMusic
    {490, 202, 76, 76}, // BrandSpotify
};

} // namespace chrysalis::draw
