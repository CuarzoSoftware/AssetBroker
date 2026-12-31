#ifndef CZ_ABGENERATORS_H
#define CZ_ABGENERATORS_H

#include <CZ/AssetBroker/ABGenKey.h>
#include <CZ/skia/core/SkBitmap.h>
#include <CZ/skia/core/SkPoint.h>
#include <CZ/skia/core/SkRect.h>
#include <CZ/skia/core/SkRefCnt.h>
#include <CZ/Core/CZBorderRadius.h>
#include <string_view>

class SkCanvas;
namespace skia::textlayout { class FontCollection; }

/**
 * @brief Built-in generators of shared assets.
 *
 * A generator draws an image from the parameters of an ABGenKey. They are built into the library
 * (and so into the service), so apps and the service draw exactly the same thing. Names include a
 * version: a generator whose output changes gets a new name, so a service from another version
 * never hands out a different image (unknown generators are drawn in-process, see ABCore::generate()).
 *
 * The ak.* generators are Kay's default theme assets (see AKTheme). Sizes are in logical pixels;
 * images are @c size * @c scale pixels.
 *
 * @ingroup AssetBroker
 */
namespace CZ::ABGenerators
{
    /**
     * @brief Draws the asset into @p out (allocated by the generator, with @p colorType, premultiplied).
     * @return false if the parameters are invalid or drawing failed.
     */
    using Func = bool(*)(const ABGenKey &key, SkColorType colorType, SkBitmap &out);

    /// The generator named @p name, nullptr if unknown.
    Func Find(std::string_view name) noexcept;

    /**
     * @brief Font collection used by text based generators (Glyph).
     *
     * By default one with the fontconfig font manager is created on first use. Apps that already
     * have one (e.g. Kay's AKApp) can share it.
     */
    void SetFontCollection(sk_sp<skia::textlayout::FontCollection> collection) noexcept;

    /// Rounded rect 9-patch. ints: radTL, radTR, radBR, radBL, scale, fill SkColor, stroke width, stroke SkColor.
    inline constexpr const char *AKRRect9Patch          { "ak.rrect9patch@1" };

    /// White-filled first quadrant of a circle. ints: radius, scale.
    inline constexpr const char *AKCircleQuadrant       { "ak.circlequadrant@1" };

    /// AKTextCaret's vertical 3-patch. ints: width, height, scale.
    inline constexpr const char *AKTextCaretV3Patch     { "ak.textcaretv3patch@1" };

    /// Round line 3-patch (scroll bar handles). ints: orientation (0: H, 1: V), diameter, scale.
    inline constexpr const char *AKRoundLine3Patch      { "ak.roundline3patch@1" };

    /// Scroll rail 3-patch. ints: orientation (0: H, 1: V), scale, background SkColor, border SkColor.
    inline constexpr const char *AKScrollRail3Patch     { "ak.scrollrail3patch@1" };

    /// AKEdgeShadow's gradient. ints: radius, scale.
    inline constexpr const char *AKEdgeShadow           { "ak.edgeshadow@1" };

    /**
     * @brief A window's shadow and hairline border, with its inside transparent (see
     *        AKTheme::MakeWindowShadow()).
     *
     * ints: window width, height, scale, blur radius, offset x, offset y, corner radii (TL, TR, BR,
     * BL), dark (0/1), highlight (0/1). The image is the window plus the shadow's margins.
     */
    inline constexpr const char *AKWindowShadow         { "ak.windowshadow@1" };

    /** @brief How the shadow and hairline border of a window look, see DrawWindowShadow(). */
    struct WindowShadow
    {
        Int32 radius { 0 };         ///< Blur radius
        SkIPoint offset { 0, 0 };   ///< Of the shadow, from the window
        CZBorderRadius corners {};  ///< The window's
        bool dark { false };        ///< A darker border with a faint light line inside
        bool highlight { false };   ///< A white line at the top edge

        /// The room it takes around the window (left, top, right, bottom)
        SkIRect margins() const noexcept;
    };

    /**
     * @brief Draws what the AKWindowShadow generator does, on any canvas (a GPU one too): cleared
     *        first, with the window of @p size after the margins. In logical pixels.
     *
     * A change here needs a new name for the generator too.
     */
    void DrawWindowShadow(SkCanvas &canvas, SkISize size, const WindowShadow &shadow) noexcept;

    /** @brief Draws what the AKWindowCornerMask generator does, on any canvas (see DrawWindowShadow()). */
    void DrawWindowCornerMask(SkCanvas &canvas, Int32 radius, bool left, bool top) noexcept;

    /// The mask (DstIn) that rounds a window's corner: a quarter disk. ints: radius, scale, left (0/1), top (0/1).
    inline constexpr const char *AKWindowCornerMask     { "ak.windowcornermask@1" };

    /**
     * @brief A picture file (e.g. a wallpaper) decoded at the size it's shown at (see ABCore::picture()).
     *
     * ints: area width, height (pixels), ABPicture::Fit, the file's mtime (ns) and size. strings: its
     * path. Cover is not cropped: the image covers the area, its owner crops it.
     */
    inline constexpr const char *Picture                { "picture@1" };

    /**
     * @brief A white glyph stretched to a size x size square (icon fonts).
     *
     * strings: font family, UTF-8 text and, optionally, the font's file. With the file, only that font
     * draws the glyph (no fontconfig lookup, no fallback): icon fonts use the Private Use Area, where
     * other installed fonts (e.g. Nerd Fonts) have glyphs of their own. ints: size (pixels).
     */
    inline constexpr const char *Glyph                  { "glyph@1" };
};

#endif // CZ_ABGENERATORS_H
