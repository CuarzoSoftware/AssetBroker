#include <CZ/AssetBroker/ABGenerators.h>
#include <CZ/AssetBroker/ABLog.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkMaskFilter.h>
#include <CZ/skia/core/SkBlurTypes.h>
#include <CZ/skia/core/SkRRect.h>
#include <CZ/skia/core/SkStream.h>
#include <CZ/skia/effects/SkGradientShader.h>
#include <CZ/skia/effects/SkImageFilters.h>
#include <CZ/skia/modules/svg/include/SkSVGDOM.h>
#include <CZ/skia/modules/svg/include/SkSVGSVG.h>
#include <CZ/AssetBroker/ABPicture.h>
#include <cmath>
#include <CZ/skia/ports/SkFontMgr_fontconfig.h>
#include <CZ/skia/modules/skparagraph/include/FontCollection.h>
#include <CZ/skia/modules/skparagraph/include/TypefaceFontProvider.h>
#include <CZ/skia/modules/skparagraph/src/ParagraphBuilderImpl.h>
#include <algorithm>
#include <mutex>
#include <unordered_map>

using namespace CZ;

/*
 * Drawing code ported from Kay's AKTheme (and AKIconFont): the same shapes, drawn on the CPU into
 * a bitmap of size * scale pixels, with the canvas scaled so coordinates stay in logical pixels
 * (like Kay's RSurface passes).
 *
 * Changing what a generator draws requires a new name (version), see ABGenerators.h.
 */

static constexpr Int64 MaxSize { 4096 };

static bool Alloc(SkBitmap &out, Int64 width, Int64 height, SkColorType colorType) noexcept
{
    if (width <= 0 || height <= 0 || width > MaxSize || height > MaxSize)
        return false;

    return out.tryAllocPixels(SkImageInfo::Make(width, height, colorType, kPremul_SkAlphaType));
}

static bool Ints(const ABGenKey &key, size_t count) noexcept
{
    return key.ints.size() == count && key.strings.empty();
}

static Int32 Scale(Int64 scale) noexcept
{
    return static_cast<Int32>(std::clamp<Int64>(scale, 1, 8));
}

/* ------------------------------------------------------------------------------------------- */

static bool RRect9Patch(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 8))
        return false;

    const Int32 radTL { static_cast<Int32>(std::clamp<Int64>(key.ints[0], 0, MaxSize)) };
    const Int32 radTR { static_cast<Int32>(std::clamp<Int64>(key.ints[1], 0, MaxSize)) };
    const Int32 radBR { static_cast<Int32>(std::clamp<Int64>(key.ints[2], 0, MaxSize)) };
    const Int32 radBL { static_cast<Int32>(std::clamp<Int64>(key.ints[3], 0, MaxSize)) };
    const Int32 scale { Scale(key.ints[4]) };
    const SkColor backgroundColor { static_cast<SkColor>(key.ints[5]) };
    const SkColor strokeColor { static_cast<SkColor>(key.ints[7]) };
    Int32 strokeWidth { static_cast<Int32>(std::clamp<Int64>(key.ints[6], 0, MaxSize)) };

    if (SkColorGetA(strokeColor) == 0)
        strokeWidth = 0;

    // Each 9-slice cell must fit both of its corners and the stroke; the center stays a 1x1
    // stretchable pixel (see AKTheme::RRect9Patch)
    const Int32 leftW   { std::max({ radTL, radBL, strokeWidth }) };
    const Int32 rightW  { std::max({ radTR, radBR, strokeWidth }) };
    const Int32 topH    { std::max({ radTL, radTR, strokeWidth }) };
    const Int32 bottomH { std::max({ radBL, radBR, strokeWidth }) };
    const SkISize size { leftW + 1 + rightW, topH + 1 + bottomH };

    if (!Alloc(out, Int64(size.width()) * scale, Int64(size.height()) * scale, colorType))
        return false;

    SkCanvas c { out };
    c.clear(SK_ColorTRANSPARENT);
    c.scale(scale, scale);

    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setBlendMode(SkBlendMode::kSrc);

    const auto rect { SkRect::Make(size) };

    if (SkColorGetA(backgroundColor) > 0)
    {
        paint.setStroke(false);
        paint.setColor(backgroundColor);

        SkVector radii[4];
        radii[SkRRect::kUpperLeft_Corner].set(radTL, radTL);
        radii[SkRRect::kUpperRight_Corner].set(radTR, radTR);
        radii[SkRRect::kLowerRight_Corner].set(radBR, radBR);
        radii[SkRRect::kLowerLeft_Corner].set(radBL, radBL);

        SkRRect rrect;
        rrect.setRectRadii(rect, radii);
        c.drawRRect(rrect, paint);
    }

    if (strokeWidth > 0)
    {
        paint.setStroke(true);
        paint.setColor(strokeColor);
        paint.setStrokeWidth(strokeWidth);

        const SkScalar inset { SkScalar(strokeWidth) * 0.5f };
        const auto sRad { [inset](Int32 r) { return std::max(0.f, SkScalar(r) - inset); } };

        SkVector radii[4];
        radii[SkRRect::kUpperLeft_Corner].set(sRad(radTL), sRad(radTL));
        radii[SkRRect::kUpperRight_Corner].set(sRad(radTR), sRad(radTR));
        radii[SkRRect::kLowerRight_Corner].set(sRad(radBR), sRad(radBR));
        radii[SkRRect::kLowerLeft_Corner].set(sRad(radBL), sRad(radBL));

        SkRRect rrect;
        rrect.setRectRadii(rect.makeInset(inset, inset), radii);
        c.drawRRect(rrect, paint);
    }

    return true;
}

static bool CircleQuadrant(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 2))
        return false;

    const Int32 radius { static_cast<Int32>(std::clamp<Int64>(key.ints[0], 1, MaxSize)) };
    const Int32 scale { Scale(key.ints[1]) };

    if (!Alloc(out, Int64(radius) * scale, Int64(radius) * scale, colorType))
        return false;

    SkCanvas c { out };
    c.clear(SK_ColorTRANSPARENT);
    c.scale(scale, scale);

    SkPaint paint;
    paint.setStroke(false);
    paint.setAntiAlias(true);
    paint.setColor(SK_ColorWHITE);
    paint.setBlendMode(SkBlendMode::kSrc);
    c.drawCircle(SkPoint::Make(radius, radius), radius, paint);
    return true;
}

static bool TextCaretV3Patch(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 3))
        return false;

    const Int64 width { key.ints[0] }, height { key.ints[1] };
    const Int32 scale { Scale(key.ints[2]) };

    if (!Alloc(out, width * scale, height * scale, colorType))
        return false;

    SkCanvas c { out };
    c.clear(SK_ColorTRANSPARENT);
    c.scale(scale, scale);

    const SkScalar borderRadius { width * 0.5f };
    SkRect roundRect { SkRect::MakeWH(width, height * 2) };
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setBlendMode(SkBlendMode::kSrc);
    paint.setStroke(false);
    paint.setColor(SK_ColorWHITE);
    c.drawRoundRect(roundRect, borderRadius, borderRadius, paint);
    return true;
}

static bool RoundLine3Patch(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 3))
        return false;

    const bool vertical { key.ints[0] != 0 };
    const Int32 diam { static_cast<Int32>(std::clamp<Int64>(key.ints[1], 1, MaxSize)) };
    const Int32 scale { Scale(key.ints[2]) };
    const SkScalar rad { SkScalar(diam) * 0.5f };

    // Same truncation as Kay's SkISize(float, float)
    const Int32 length { static_cast<Int32>(rad + 2.f) };
    const SkISize size { vertical ? diam : length, vertical ? length : diam };

    if (!Alloc(out, Int64(size.width()) * scale, Int64(size.height()) * scale, colorType))
        return false;

    SkCanvas c { out };
    c.clear(SK_ColorTRANSPARENT);
    c.scale(scale, scale);

    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setBlendMode(SkBlendMode::kSrc);
    paint.setStroke(false);
    paint.setColor(SK_ColorWHITE);

    if (vertical)
    {
        c.drawCircle(SkPoint(rad, rad + 1.f), rad, paint);
        c.drawRect(SkRect::MakeXYWH(0, rad + 1.f, diam, 1.f), paint);
    }
    else
    {
        c.drawCircle(SkPoint(rad + 1.f, rad), rad, paint);
        c.drawRect(SkRect::MakeXYWH(rad + 1.f, 0.f, 1.f, diam), paint);
    }

    return true;
}

static bool ScrollRail3Patch(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 4))
        return false;

    const bool vertical { key.ints[0] != 0 };
    const Int32 scale { Scale(key.ints[1]) };
    const SkColor railBackground { static_cast<SkColor>(key.ints[2]) };
    const SkColor railBorder { static_cast<SkColor>(key.ints[3]) };

    if (!Alloc(out, Int64(vertical ? 1 : 3) * scale, Int64(vertical ? 3 : 1) * scale, colorType))
        return false;

    SkCanvas c { out };
    c.clear(railBackground);
    c.scale(scale, scale);

    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setBlendMode(SkBlendMode::kSrcOver);
    paint.setStroke(true);
    paint.setStrokeWidth(1.f);
    paint.setColor(railBorder);

    if (vertical)
        c.drawLine(-5.f, 0.f, 5.f, 0.f, paint);
    else
        c.drawLine(0.f, -5.f, 0.f, 5.f, paint);

    return true;
}

static bool EdgeShadow(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 2))
        return false;

    const Int32 radius { static_cast<Int32>(std::clamp<Int64>(key.ints[0], 1, MaxSize)) };
    const Int32 scale { Scale(key.ints[1]) };

    if (!Alloc(out, Int64(1) * scale, Int64(radius) * scale, colorType))
        return false;

    SkCanvas c { out };
    c.clear(SK_ColorTRANSPARENT);
    c.scale(scale, scale);

    SkPaint paint;
    paint.setColor(SK_ColorWHITE);
    paint.setBlendMode(SkBlendMode::kSrc);
    paint.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, SkScalar(radius) / 3.f));
    c.drawIRect(SkIRect::MakeXYWH(-100, -100, 200, 100), paint);
    return true;
}

/* ------------------------------------------ Windows ---------------------------------------- */

SkIRect ABGenerators::WindowShadow::margins() const noexcept
{
    // An offset moves it towards that side, leaving less room on the opposite one
    return SkIRect::MakeLTRB(std::max(0, radius - offset.x()), std::max(0, radius - offset.y()),
                             std::max(0, radius + offset.x()), std::max(0, radius + offset.y()));
}

void ABGenerators::DrawWindowShadow(SkCanvas &canvas, SkISize size, const WindowShadow &shadow) noexcept
{
    const Int32 rTL { std::max(0, shadow.corners.fTL) };
    const Int32 rTR { std::max(0, shadow.corners.fTR) };
    const Int32 rBR { std::max(0, shadow.corners.fBR) };
    const Int32 rBL { std::max(0, shadow.corners.fBL) };
    const Float32 sigma { Float32(shadow.radius) / 3.f };
    const SkIRect m { shadow.margins() };

    canvas.clear(SK_ColorTRANSPARENT);

    const SkRect rect { SkRect::MakeXYWH(m.fLeft, m.fTop, size.width(), size.height()) };
    SkVector radii[4] {
        { Float32(rTL), Float32(rTL) }, // upper-left
        { Float32(rTR), Float32(rTR) }, // upper-right
        { Float32(rBR), Float32(rBR) }, // lower-right
        { Float32(rBL), Float32(rBL) }  // lower-left
    };
    SkRRect rrect;
    rrect.setRectRadii(rect, radii);

    /* Shadow (the blur is in device pixels: scaled like the canvas) */
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setBlendMode(SkBlendMode::kSrc);
    paint.setImageFilter(SkImageFilters::DropShadowOnly(shadow.offset.x(), shadow.offset.y(), sigma, sigma, 0x69000000, nullptr));
    canvas.drawRRect(rrect, paint);

    /* Border */
    paint.setImageFilter(nullptr);
    paint.setStrokeWidth(1.f);
    paint.setStroke(true);
    paint.setBlendMode(SkBlendMode::kSrcOver);

    if (shadow.dark)
    {
        // A faint light line at the edge (its outer half survives the clear below) and a dark one
        // right outside it
        paint.setColor(0x40FFFFFF);
        canvas.drawRRect(rrect, paint);
        SkRRect outer;
        rrect.outset(1.f, 1.f, &outer);
        paint.setColor(0x99000000);
        canvas.drawRRect(outer, paint);
    }
    else
    {
        paint.setColor(0x33000000);
        canvas.drawRRect(rrect, paint);
    }

    /* Clear center (and the inner half of the border) */
    paint.setStroke(false);
    paint.setBlendMode(SkBlendMode::kClear);
    canvas.drawRRect(rrect, paint);

    if (shadow.highlight)
    {
        /* White top border */
        paint.setStrokeWidth(0.25f);
        paint.setColor(0xFFFFFFFF);
        paint.setStroke(true);
        paint.setBlendMode(SkBlendMode::kSrcOver);

        const Int32 topEdge { std::max({ rTL, rTR, 1 }) };
        SkPoint gPoints[2] { SkPoint(0, rect.fTop), SkPoint(0, rect.fTop + topEdge * 0.5f)};
        SkColor gColors[2] { 0xFAFFFFFF, 0x00FFFFFF };
        SkScalar gPos[2] { 0.f, 1.f };
        paint.setShader(SkGradientShader::MakeLinear(gPoints, gColors, gPos, 2, SkTileMode::kClamp));

        canvas.save();
        // Only along the straight top edge: on the corners' curves the thin stroke rasterizes as a
        // light smear inside the window (on the CPU)
        canvas.clipRect(SkRect(rect.fLeft + rTL, rect.fTop - 1, rect.fRight - rTR, rect.fTop + topEdge));
        SkRRect inner { rrect };
        inner.inset(0.5f, 0.5f);
        canvas.drawRRect(inner, paint);
        canvas.restore();
    }
}

void ABGenerators::DrawWindowCornerMask(SkCanvas &canvas, Int32 radius, bool left, bool top) noexcept
{
    canvas.clear(SK_ColorTRANSPARENT);

    // The content is kept inside the disk, the square corner outside is cut
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setColor(SK_ColorBLACK);
    canvas.drawCircle(SkPoint::Make(left ? radius : 0, top ? radius : 0), radius, paint);
}

static bool DrawShadowKey(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 12))
        return false;

    const auto value { [&key](size_t i, Int64 min, Int64 max){ return static_cast<Int32>(std::clamp<Int64>(key.ints[i], min, max)); } };
    const SkISize size { value(0, 0, MaxSize), value(1, 0, MaxSize) };
    const Int32 scale { Scale(key.ints[2]) };

    ABGenerators::WindowShadow shadow;
    shadow.radius = value(3, 0, 512);
    shadow.offset = { value(4, -512, 512), value(5, -512, 512) };
    shadow.corners = { value(6, 0, MaxSize), value(7, 0, MaxSize), value(8, 0, MaxSize), value(9, 0, MaxSize) };
    shadow.dark = key.ints[10] != 0;
    shadow.highlight = key.ints[11] != 0;

    if (size.isEmpty() || shadow.radius <= 0)
        return false;

    const SkIRect m { shadow.margins() };

    if (!Alloc(out, Int64(m.fLeft + size.width() + m.fRight) * scale, Int64(m.fTop + size.height() + m.fBottom) * scale, colorType))
        return false;

    SkCanvas c { out };
    c.scale(scale, scale); // The blur too
    ABGenerators::DrawWindowShadow(c, size, shadow);
    return true;
}

static bool DrawCornerMaskKey(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (!Ints(key, 4))
        return false;

    const Int32 radius { static_cast<Int32>(std::clamp<Int64>(key.ints[0], 0, MaxSize)) };
    const Int32 scale { Scale(key.ints[1]) };

    if (radius <= 0 || !Alloc(out, Int64(radius) * scale, Int64(radius) * scale, colorType))
        return false;

    SkCanvas c { out };
    c.scale(scale, scale);
    ABGenerators::DrawWindowCornerMask(c, radius, key.ints[2] != 0, key.ints[3] != 0);
    return true;
}

/* ------------------------------------------ Pictures --------------------------------------- */

// Wallpapers are as large as screens
static constexpr Int64 MaxPictureSize { 16384 };

static bool Picture(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    // ints: area width, height, fit, and the file's mtime and size (only part of the key: an edited
    // file is another picture). strings: path
    if (key.ints.size() != 5 || key.strings.size() != 1 || key.strings[0].empty())
        return false;

    const SkISize area { static_cast<Int32>(std::clamp<Int64>(key.ints[0], 0, MaxPictureSize)),
                         static_cast<Int32>(std::clamp<Int64>(key.ints[1], 0, MaxPictureSize)) };
    const auto fit { static_cast<ABPicture::Fit>(std::clamp<Int64>(key.ints[2], 0, 2)) };
    const std::filesystem::path path { key.strings[0] };

    if (area.isEmpty())
        return false;

    const auto allocated = [&out, colorType](SkISize size) {
        return size.width() <= MaxPictureSize && size.height() <= MaxPictureSize &&
               Int64(size.width()) * size.height() <= ABPicture::MaxPixels &&
               out.tryAllocPixels(SkImageInfo::Make(size, colorType, kPremul_SkAlphaType));
    };

    std::string ext { path.extension().string() };
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c){ return std::tolower(c); });

    if (ext == ".svg")
    {
        auto stream { SkMemoryStream::MakeFromFile(path.c_str()) };
        auto dom { stream ? SkSVGDOM::MakeFromStream(*stream) : nullptr };

        if (!dom || !dom->getRoot())
            return false;

        const SkSize intrinsic { dom->containerSize() };
        SkSize natural { intrinsic };

        if (const SkTLazy<SkRect> &viewBox { dom->getRoot()->getViewBox() }; viewBox.isValid())
        {
            if (natural.fWidth <= 0)  natural.fWidth  = viewBox->width();
            if (natural.fHeight <= 0) natural.fHeight = viewBox->height();
        }

        // Drawn at the size it's shown at, larger than its own if needed (it's a vector)
        SkISize size { area };

        if (!natural.isEmpty() && fit != ABPicture::Fit::Fill)
        {
            const float ratio { fit == ABPicture::Fit::Cover ?
                std::max(area.width() / natural.width(), area.height() / natural.height()) :
                std::min(area.width() / natural.width(), area.height() / natural.height()) };
            size = { std::max(1, int(std::ceil(natural.width() * ratio))), std::max(1, int(std::ceil(natural.height() * ratio))) };
        }

        if (!allocated(size))
            return false;

        SkCanvas canvas { out };
        canvas.clear(SK_ColorTRANSPARENT);
        dom->setContainerSize(SkSize::Make(size.width(), size.height()));

        if (!intrinsic.isEmpty())
            canvas.scale(size.width() / intrinsic.width(), size.height() / intrinsic.height());

        dom->render(&canvas);
        return true;
    }

    const SkBitmap decoded { ABPicture::DecodeFile(path, [area, fit](SkISize size){ return ABPicture::Fitted(size, area, fit); }) };

    if (decoded.isNull() || !allocated(decoded.dimensions()))
        return false;

    // In the device's format
    return decoded.readPixels(out.pixmap());
}

/* ------------------------------------------- Glyph ----------------------------------------- */

static std::mutex s_fontMutex;
static sk_sp<skia::textlayout::FontCollection> s_fontCollection;

void ABGenerators::SetFontCollection(sk_sp<skia::textlayout::FontCollection> collection) noexcept
{
    std::lock_guard lock { s_fontMutex };
    s_fontCollection = std::move(collection);
}

static sk_sp<skia::textlayout::FontCollection> FontCollection() noexcept
{
    std::lock_guard lock { s_fontMutex };

    if (!s_fontCollection)
    {
        s_fontCollection = sk_make_sp<skia::textlayout::FontCollection>();
        s_fontCollection->setDefaultFontManager(SkFontMgr_New_FontConfig(nullptr));
        s_fontCollection->enableFontFallback();
    }

    return s_fontCollection;
}

// A collection with only the font of the file, registered as family, and no fallback: icon fonts use
// the Private Use Area, where other fonts (e.g. Nerd Fonts) have glyphs of their own, so neither
// fontconfig's pick for the family nor a fallback font may draw them. nullptr if it can't be loaded
static sk_sp<skia::textlayout::FontCollection> FileFontCollection(const std::string &family, const std::string &file) noexcept
{
    static std::unordered_map<std::string, sk_sp<skia::textlayout::FontCollection>> collections;
    std::lock_guard lock { s_fontMutex };

    const std::string id { family + '\n' + file };

    if (auto it { collections.find(id) }; it != collections.end())
        return it->second;

    sk_sp<skia::textlayout::FontCollection> collection;

    if (auto typeface { SkFontMgr_New_FontConfig(nullptr)->makeFromFile(file.c_str()) })
    {
        auto provider { sk_make_sp<skia::textlayout::TypefaceFontProvider>() };
        provider->registerTypeface(std::move(typeface), SkString(family.c_str()));
        collection = sk_make_sp<skia::textlayout::FontCollection>();
        collection->setAssetFontManager(std::move(provider));
        collection->disableFontFallback();
    }
    else
        ABLog(CZWarning, CZLN, "Can't load the font {}: {} is looked up by its name", file, family);

    collections[id] = collection; // Also when it failed: warned once
    return collection;
}

static bool Glyph(const ABGenKey &key, SkColorType colorType, SkBitmap &out)
{
    if (key.ints.size() != 1 || key.strings.size() < 2 || key.strings.size() > 3 || key.strings[1].empty())
        return false;

    sk_sp<skia::textlayout::FontCollection> collection;

    if (key.strings.size() == 3 && !key.strings[2].empty())
        collection = FileFontCollection(key.strings[0], key.strings[2]);

    if (!collection)
        collection = FontCollection();

    const Int32 size { static_cast<Int32>(std::clamp<Int64>(key.ints[0], 1, MaxSize)) };

    if (!Alloc(out, size, size, colorType))
        return false;

    SkCanvas c { out };
    c.clear(SK_ColorTRANSPARENT);

    skia::textlayout::ParagraphStyle paragraphStyle;
    paragraphStyle.setTextDirection(skia::textlayout::TextDirection::kLtr);

    auto builder { skia::textlayout::ParagraphBuilderImpl::make(paragraphStyle, collection) };

    if (!builder)
        return false;

    // As AKIconFont::getIconByUTF8()
    SkPaint p;
    p.setBlendMode(SkBlendMode::kSrc);
    p.setAntiAlias(true);
    p.setColor(SK_ColorWHITE);

    skia::textlayout::TextStyle style;
    style.setFontFamilies({ SkString(key.strings[0].c_str()) });
    style.setForegroundColor(p);
    style.setHeight(size);
    style.setFontSize(size);
    builder->pushStyle(style);
    builder->addText(key.strings[1].c_str());

    auto paragraph { builder->Build() };

    if (!paragraph)
        return false;

    paragraph->layout(size);

    if (paragraph->getMaxIntrinsicWidth() <= 0 || paragraph->getHeight() <= 0)
        return false;

    c.scale(size / paragraph->getMaxIntrinsicWidth(), size / paragraph->getHeight());
    paragraph->paint(&c, 0, 0);
    return true;
}

/* ------------------------------------------------------------------------------------------- */

ABGenerators::Func ABGenerators::Find(std::string_view name) noexcept
{
    static const std::unordered_map<std::string_view, Func> generators
    {
        { AKRRect9Patch,           RRect9Patch },
        { AKCircleQuadrant,        CircleQuadrant },
        { AKTextCaretV3Patch,      TextCaretV3Patch },
        { AKRoundLine3Patch,       RoundLine3Patch },
        { AKScrollRail3Patch,      ScrollRail3Patch },
        { AKEdgeShadow,            EdgeShadow },
        { AKWindowShadow,          DrawShadowKey },
        { AKWindowCornerMask,      DrawCornerMaskKey },
        { Glyph,                   ::Glyph },
        { Picture,                 ::Picture },
    };

    auto it { generators.find(name) };
    return it == generators.end() ? nullptr : it->second;
}
