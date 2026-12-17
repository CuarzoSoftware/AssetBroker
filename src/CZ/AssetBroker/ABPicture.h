#ifndef CZ_ABPICTURE_H
#define CZ_ABPICTURE_H

#include <CZ/AssetBroker/AB.h>
#include <CZ/skia/core/SkBitmap.h>
#include <CZ/skia/core/SkData.h>
#include <filesystem>
#include <functional>

/**
 * @brief Pictures (photos, wallpapers…) decoded at the size they're shown at.
 *
 * Used by ABCore::picture() (in the service or in-process) and by Kay's AKPicture.
 *
 * @ingroup AssetBroker
 */
namespace CZ::ABPicture
{
    /// How a picture is fitted to an area.
    enum class Fit
    {
        Cover,   ///< Fills it keeping its proportions, cropped (centered).
        Contain, ///< Fits inside keeping its proportions (centered).
        Fill     ///< Stretched to it.
    };

    /// Pictures larger than this many pixels aren't decoded.
    inline constexpr int64_t MaxPixels { 200'000'000 };

    /// The size it's decoded at, for a picture of (upright) @p size.
    using SizeFor = std::function<SkISize(SkISize size)>;

    /// Its size, turned as its EXIF orientation says (empty if it can't be read or is too large).
    SkISize Size(const sk_sp<SkData> &data) noexcept;

    /// Same, reading only the header of @p path.
    SkISize FileSize(const std::filesystem::path &path) noexcept;

    /// @p size scaled down (never up) to cover @p area, keeping its proportions.
    SkISize Covering(SkISize size, SkISize area) noexcept;

    /// @p size scaled down (never up) to fit in @p area, keeping its proportions.
    SkISize Fitting(SkISize size, SkISize area) noexcept;

    /// The size a picture of @p size is decoded at to be shown in @p area with @p fit (never larger than it is).
    SkISize Fitted(SkISize size, SkISize area, Fit fit) noexcept;

    /**
     * @brief Decodes a picture (RGBA, premultiplied), turned as its EXIF orientation says.
     *
     * At the size @p sizeFor gives (its own if not set). Large JPEGs are scaled down while they're
     * decoded. Empty if it can't be decoded.
     */
    SkBitmap Decode(const sk_sp<SkData> &data, const SizeFor &sizeFor = {}) noexcept;

    /// Same, from a file.
    SkBitmap DecodeFile(const std::filesystem::path &path, const SizeFor &sizeFor = {}) noexcept;
}

#endif // CZ_ABPICTURE_H
