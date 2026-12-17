#include <CZ/AssetBroker/ABPicture.h>
#include <CZ/skia/codec/SkCodec.h>
#include <CZ/skia/codec/SkEncodedOrigin.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkImage.h>
#include <CZ/skia/core/SkStream.h>
#include <algorithm>
#include <cmath>

using namespace CZ;

static SkISize Upright(const SkCodec &codec) noexcept
{
    const SkISize size { codec.dimensions() };

    if (size.isEmpty() || int64_t(size.width()) * size.height() > ABPicture::MaxPixels)
        return SkISize::MakeEmpty();

    return SkEncodedOriginSwapsWidthHeight(codec.getOrigin()) ? SkISize::Make(size.height(), size.width()) : size;
}

SkISize ABPicture::Size(const sk_sp<SkData> &data) noexcept
{
    const auto codec { data ? SkCodec::MakeFromData(data) : nullptr };
    return codec ? Upright(*codec) : SkISize::MakeEmpty();
}

SkISize ABPicture::FileSize(const std::filesystem::path &path) noexcept
{
    // Only its header is read
    auto stream { SkStream::MakeFromFile(path.c_str()) };
    const auto codec { stream ? SkCodec::MakeFromStream(std::move(stream)) : nullptr };
    return codec ? Upright(*codec) : SkISize::MakeEmpty();
}

static SkISize Scaled(SkISize size, float scale) noexcept
{
    scale = std::min(1.f, scale);
    return SkISize::Make(std::max(1, int(std::ceil(size.width() * scale))), std::max(1, int(std::ceil(size.height() * scale))));
}

SkISize ABPicture::Covering(SkISize size, SkISize area) noexcept
{
    return Scaled(size, std::max(float(area.width()) / size.width(), float(area.height()) / size.height()));
}

SkISize ABPicture::Fitting(SkISize size, SkISize area) noexcept
{
    return Scaled(size, std::min(float(area.width()) / size.width(), float(area.height()) / size.height()));
}

SkISize ABPicture::Fitted(SkISize size, SkISize area, Fit fit) noexcept
{
    switch (fit)
    {
    case Fit::Cover:
        return Covering(size, area);
    case Fit::Contain:
        return Fitting(size, area);
    case Fit::Fill:
        break;
    }

    return SkISize::Make(std::min(size.width(), area.width()), std::min(size.height(), area.height()));
}

SkBitmap ABPicture::DecodeFile(const std::filesystem::path &path, const SizeFor &sizeFor) noexcept
{
    return Decode(SkData::MakeFromFileName(path.c_str()), sizeFor);
}

SkBitmap ABPicture::Decode(const sk_sp<SkData> &data, const SizeFor &sizeFor) noexcept
{
    const auto codec { data ? SkCodec::MakeFromData(data) : nullptr };
    const SkISize upright { codec ? Upright(*codec) : SkISize::MakeEmpty() };

    if (upright.isEmpty())
        return {};

    const SkISize target { sizeFor ? sizeFor(upright) : upright };

    if (target.isEmpty())
        return {};

    // The codec scales it down while it decodes it if it can (JPEG does 1/2, 1/4, 1/8), staying at
    // least as large as the target
    const SkEncodedOrigin origin { codec->getOrigin() };
    const bool swapped { SkEncodedOriginSwapsWidthHeight(origin) };
    const SkISize encoded { codec->dimensions() };
    const float ratio { std::max(float(target.width()) / upright.width(), float(target.height()) / upright.height()) };
    SkISize size { encoded };

    if (ratio < 1.f)
    {
        const SkISize scaled { codec->getScaledDimensions(ratio) };
        const SkISize turned { swapped ? SkISize::Make(scaled.height(), scaled.width()) : scaled };

        if (turned.width() >= target.width() && turned.height() >= target.height())
            size = scaled;
    }

    SkBitmap decoded;

    if (!decoded.tryAllocPixels(codec->getInfo().makeDimensions(size).makeColorType(kRGBA_8888_SkColorType).makeAlphaType(kPremul_SkAlphaType)))
        return {};

    const auto result { codec->getPixels(decoded.pixmap()) };

    // What there is of a damaged one
    if (result != SkCodec::kSuccess && result != SkCodec::kIncompleteInput && result != SkCodec::kErrorInInput)
        return {};

    if (origin == kDefault_SkEncodedOrigin && size == target)
        return decoded;

    // Turned and scaled (smoothly, with mipmaps)
    SkBitmap out;

    if (!out.tryAllocPixels(SkImageInfo::Make(target, kRGBA_8888_SkColorType, kPremul_SkAlphaType)))
        return {};

    decoded.setImmutable();
    SkCanvas canvas { out };
    canvas.clear(SK_ColorTRANSPARENT);
    canvas.scale(float(target.width()) / upright.width(), float(target.height()) / upright.height());

    if (origin != kDefault_SkEncodedOrigin)
        canvas.concat(SkEncodedOriginToMatrix(origin, upright.width(), upright.height()));

    canvas.scale(float(encoded.width()) / size.width(), float(encoded.height()) / size.height());
    canvas.drawImage(decoded.asImage(), 0.f, 0.f, SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear));
    return out;
}
