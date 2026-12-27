#include <CZ/AssetBroker/ABCore.h>
#include <CZ/AssetBroker/ABAsync.h>
#include <CZ/AssetBroker/ABLocalBackend.h>
#include <CZ/AssetBroker/ABRemoteBackend.h>
#include <CZ/AssetBroker/ABUtils.h>
#include <CZ/AssetBroker/ABGenerators.h>
#include <CZ/AssetBroker/ABLog.h>
#include <CZ/Ream/RCore.h>
#include <CZ/Ream/RDevice.h>
#include <CZ/Ream/RImage.h>
#include <CZ/Ream/RPass.h>
#include <CZ/Ream/RSurface.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkImage.h>
#include <CZ/skia/effects/SkImageFilters.h>
#include <CZ/Core/CZCore.h>
#include <CZ/XDG/XDGKit.h>
#include <CZ/XDG/XDGINI.h>
#include <cmath>
#include <fstream>
#include <pwd.h>
#include <unistd.h>
#include <format>
#include <cstring>
#include <cstdlib>

using namespace CZ;

static std::weak_ptr<ABCore> s_core;

static std::filesystem::path ConfigPath() noexcept
{
    std::filesystem::path dir;

    if (const char *config { getenv("XDG_CONFIG_HOME") }; config && config[0] == '/')
        dir = config;
    else if (const char *home { getenv("HOME") }; home && home[0] == '/')
        dir = std::filesystem::path(home) / ".config";
    else if (const passwd *pw { getpwuid(getuid()) }; pw && pw->pw_dir)
        dir = std::filesystem::path(pw->pw_dir) / ".config";
    else
        return {};

    return dir / "cz-asset-broker" / "asset-broker.conf";
}

static std::filesystem::path SessionPath() noexcept
{
    const char *runtime { getenv("XDG_RUNTIME_DIR") };
    return runtime && runtime[0] == '/' ? std::filesystem::path(runtime) / "cz-asset-broker.session" : std::filesystem::path {};
}

// "Enabled" in [AssetBroker] of @p path, nullopt if it isn't there
static std::optional<bool> ReadEnabled(const std::filesystem::path &path) noexcept
{
    std::error_code ec;

    if (path.empty() || !std::filesystem::is_regular_file(path, ec))
        return std::nullopt;

    const auto ini { XDGINI::LoadFile(path) };

    if (!ini)
        return std::nullopt;

    const auto group { ini->find("AssetBroker") };

    if (group == ini->end())
        return std::nullopt;

    const auto value { group->second.find("Enabled") };

    if (value == group->second.end())
        return std::nullopt;

    return !(value->second == "false" || value->second == "0");
}

static bool WriteEnabled(const std::filesystem::path &path, bool enabled) noexcept
{
    if (path.empty())
        return false;

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    // Written aside and renamed: never half written
    const std::filesystem::path tmp { path.string() + ".tmp" };

    {
        std::ofstream out { tmp, std::ios::trunc };

        if (!out)
            return false;

        out << "[AssetBroker]\nEnabled=" << (enabled ? "true" : "false") << '\n';

        if (!out.flush())
            return false;
    }

    std::filesystem::rename(tmp, path, ec);
    return !ec;
}

bool ABCore::Enabled() noexcept
{
    return ReadEnabled(ConfigPath()).value_or(true);
}

bool ABCore::SetEnabled(bool enabled) noexcept
{
    return WriteEnabled(ConfigPath(), enabled);
}

void ABCore::RecordSessionEnabled() noexcept
{
    if (!WriteEnabled(SessionPath(), Enabled()))
        ABLog(CZWarning, CZLN, "Can't record whether the session shares assets");
}

std::optional<bool> ABCore::SessionEnabled() noexcept
{
    return ReadEnabled(SessionPath());
}

std::optional<ABCore::Stats> ABCore::QueryStats() noexcept
{
    // Its own connection, closed right after. Connecting starts the service (socket activation):
    // callers only ask while it's enabled
    auto backend { ABRemoteBackend::Connect() };
    ABProtocol::StatsReply reply {};

    if (!backend || !backend->stats(reply))
        return std::nullopt;

    return Stats { reply.clients, reply.assets, reply.usedBytes, reply.unsharedBytes };
}

std::shared_ptr<ABCore> ABCore::GetOrMake(ABMode mode) noexcept
{
    if (auto core { s_core.lock() })
        return core;

    if (!CZCore::Get())
    {
        ABLog(CZError, CZLN, "Missing CZCore: create it before the ABCore");
        return {};
    }

    if (!RCore::Get())
    {
        ABLog(CZError, CZLN, "Missing RCore: create it before the ABCore");
        return {};
    }

    // Forced from outside (testing, or disabling the service for an app)
    if (const char *env { getenv("CZ_ASSET_BROKER_MODE") }; env && *env)
    {
        if (strcmp(env, "local") == 0)       mode = ABMode::Local;
        else if (strcmp(env, "remote") == 0) mode = ABMode::Remote;
        else if (strcmp(env, "auto") == 0)   mode = ABMode::Auto;
        else ABLog(CZWarning, CZLN, "Invalid CZ_ASSET_BROKER_MODE '{}' (auto, local or remote)", env);
    }

    // Turned off by the user (Settings): drawn here, the service isn't started
    else if (mode == ABMode::Auto && !Enabled())
        mode = ABMode::Local;

    auto core { std::shared_ptr<ABCore>(new ABCore(mode)) };

    if (mode != ABMode::Local)
    {
        core->tryConnect();

        if (mode == ABMode::Remote && !core->remote())
        {
            ABLog(CZError, CZLN, "ABMode::Remote: the service is not available");
            return {};
        }
    }

    ABLog(CZDebug, CZLN, "Created ({})", core->remote() ? "remote" : "local");
    s_core = core;
    return core;
}

std::shared_ptr<ABCore> ABCore::Get() noexcept
{
    return s_core.lock();
}

ABCore::ABCore(ABMode mode) noexcept :
    m_mode(mode),
    m_local(std::make_shared<ABLocalBackend>()),
    m_gracePeriodMs(std::max<Int64>(0, ABUtils::EnvInt("CZ_ASSET_BROKER_GRACE_MS", 3000)))
{
    m_pruneTimer = std::make_unique<CZTimer>([this](CZTimer *){ prune(); });
}

ABCore::~ABCore() noexcept
{
    m_async.reset(); // Waits for the image being loaded
    m_pruneTimer.reset();
    m_images.clear();
}

bool ABCore::remote() const noexcept
{
    return m_remote && m_remote->connected();
}

bool ABCore::canImportDMA() const noexcept
{
    auto core { RCore::Get() };
    return core && core->graphicsAPI() != RGraphicsAPI::RS;
}

bool ABCore::tryConnect() noexcept
{
    if (remote())
        return true;

    const bool timedOut { m_remote && m_remote->timedOut() };
    m_remote.reset();

    if (m_mode == ABMode::Local || !canImportDMA())
        return false;

    const UInt64 now { ABUtils::NowMs() };

    // It stopped answering: each attempt to connect would wait for it in vain
    if (timedOut)
        m_nextConnectAttempt = now + StuckInterval;

    if (now < m_nextConnectAttempt)
        return false;

    m_remote = ABRemoteBackend::Connect();
    const UInt64 end { ABUtils::NowMs() };
    m_nextConnectAttempt = end + (!m_remote && end - now > 500 ? StuckInterval : ReconnectInterval);
    return remote();
}

bool ABCore::shouldFallBack() const noexcept
{
    if (m_mode != ABMode::Auto)
        return false;

    // Not when the service just couldn't find/read it: it would fail here too
    return !remote() ||
           m_remote->lastStatus() == ABProtocol::Status::UnsupportedDevice ||
           m_remote->lastStatus() == ABProtocol::Status::UnknownGenerator ||
           m_remote->lastStatus() == ABProtocol::Status::Ok; // But the import failed
}

Int32 ABCore::RoundIconPixels(Int32 pixels) noexcept
{
    if (pixels <= 0)
        return 0;

    for (Int32 size : { 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512 })
        if (pixels <= size)
            return size;

    return ((pixels + 255) / 256) * 256;
}

// What icon() looks up: with roundSize, everything grown so its largest side is a standard size
struct IconLookup
{
    IconLookup(const ABIconKey &k, SkISize b, const ABShadow *s, bool roundSize) noexcept : key(k), box(b), shadow(s)
    {
        if (!roundSize)
            return;

        if (box.isZero())
            box = SkISize::Make(key.size * key.scale, key.size * key.scale);

        const Int32 largest { std::max(box.width(), box.height()) };
        const Int32 standard { ABCore::RoundIconPixels(largest) };

        if (largest <= 0 || standard == largest)
            return;

        // Everything grows by the same ratio: the same icon, only sharper (and the same key as
        // an app asking for the standard size)
        const double ratio { double(standard) / double(largest) };
        const auto grow = [ratio](Int32 value) { return Int32(std::lround(double(value) * ratio)); };

        box.fWidth = box.width() == largest ? standard : grow(box.width());
        box.fHeight = box.height() == largest ? standard : grow(box.height());
        key.size = std::max(1, Int32(std::ceil(double(key.size) * ratio - 1e-6)));

        if (shadow)
        {
            m_shadow = *shadow;
            m_shadow->padding = grow(shadow->padding);
            shadow = &*m_shadow;
        }
    }

    CZ_DISABLE_COPY(IconLookup)

    ABIconKey key;
    SkISize box;
    const ABShadow *shadow;

private:
    std::optional<ABShadow> m_shadow;
};

std::shared_ptr<RImage> ABCore::icon(const ABIconKey &key, SkISize box, RDevice *device, const ABShadow *shadow, bool roundSize) noexcept
{
    const IconLookup lookup { key, box, shadow, roundSize };
    auto image { findIcon(lookup.key, lookup.box, device, lookup.shadow) };

    // The original key: sized() rounds again from it
    if (image)
        m_sources.try_emplace(image.get(), key, std::filesystem::path(), device);

    return image;
}

std::string ABCore::iconCacheKey(const ABIconKey &key, SkISize box, RDevice *device, const ABShadow *shadow) const noexcept
{
    // An app's icon asked again after forgetAppIcon() is another key: the service looks it up again
    UInt32 generation { 0 };

    if (!key.appId.empty())
        if (auto it { m_appIconGenerations.find(key.appId) }; it != m_appIconGenerations.end())
            generation = it->second;

    return std::format("icon:{}:{}x{}:{}:{}:{}", device->id(), box.width(), box.height(), ABUtils::ShadowString(shadow), generation, ABUtils::IconKeyString(key));
}

std::string ABCore::FileCacheKey(const std::filesystem::path &path, SkISize box, RDevice *device, const ABShadow *shadow) noexcept
{
    return std::format("{}:{}x{}:{}:{}", device->id(), box.width(), box.height(), ABUtils::ShadowString(shadow), path.native());
}

std::string ABCore::GenCacheKey(const ABGenKey &key, RDevice *device) noexcept
{
    return std::format("gen:{}:{}", device->id(), ABUtils::GenKeyString(key));
}

std::shared_ptr<RImage> ABCore::findIcon(const ABIconKey &key, SkISize box, RDevice *device, const ABShadow *shadow) noexcept
{
    auto ream { RCore::Get() };

    if (!ream || (key.names.empty() && key.appId.empty()))
        return {};

    if (!device)
        device = ream->mainDevice();

    if (box.isZero())
        box = SkISize::Make(key.size * key.scale, key.size * key.scale);

    box.fWidth = std::max(0, box.fWidth);
    box.fHeight = std::max(0, box.fHeight);

    tryConnect();

    if (remote())
    {
        const std::string cacheKey { iconCacheKey(key, box, device, shadow) };

        if (auto image { cached(cacheKey) })
            return image;

        auto result { m_remote->loadIcon(key, box, device, shadow) };

        if (result.image)
            return store(cacheKey, std::move(result.image), std::move(result.keepAlive));

        if (!shouldFallBack())
            return {};
    }
    else if (m_mode == ABMode::Remote)
        return {};

    // Local: look it up here, then share the image of that file
    auto kit { xdgKit() };

    if (!kit)
        return {};

    const auto path { ABUtils::FindIconFile(*kit, key) };

    if (path.empty())
    {
        ABLog(CZDebug, CZLN, "Icon not found: {}", key.appId.empty() ? key.names.front() : key.appId);
        return {};
    }

    const std::string cacheKey { FileCacheKey(path, box, device, shadow) };

    if (auto image { cached(cacheKey) })
        return image;

    auto result { m_local->load(path, box, device, shadow) };
    return result.image ? store(cacheKey, std::move(result.image), std::move(result.keepAlive)) : nullptr;
}

std::shared_ptr<RImage> ABCore::appIcon(const std::string &appId, Int32 pixels, RDevice *device, const ABShadow *shadow, bool roundSize) noexcept
{
    pixels = std::max(1, pixels);
    return icon(ABIconKey::App(appId, pixels), SkISize::Make(pixels, pixels), device, shadow, roundSize);
}

ABCore::ImageProvider ABCore::AppIconProvider(const std::string &appId, RDevice *device, std::optional<ABShadow> shadow, bool roundSize) noexcept
{
    return IconProvider(ABIconKey::App(appId), device, shadow, roundSize);
}

void ABCore::forgetAppIcon(const std::string &appId) noexcept
{
    if (!appId.empty())
        m_appIconGenerations[appId]++;
}

// The icon() call of IconProvider() for a pixel size and scale
struct ProvidedIcon
{
    ProvidedIcon(const ABIconKey &k, const std::optional<ABShadow> &s, bool roundSize, Int32 pixels, Int32 scale) noexcept : key(k), pixels(std::max(1, pixels))
    {
        key.scale = std::max(1, scale);

        // Rounded first, so the size and padding come out as if the app had asked for it (the same
        // image as other apps' requests at the standard size)
        if (roundSize)
            this->pixels = ABCore::RoundIconPixels(this->pixels);

        Int32 iconPixels { this->pixels };

        // The icon is what's left inside the shadow's padding
        if (s)
        {
            shadow = s;
            shadow->padding = ABShadow::PaddingFor(this->pixels, s->radius);
            iconPixels = std::max(1, this->pixels - 2 * shadow->padding);
        }

        key.size = (iconPixels + key.scale - 1) / key.scale;
    }

    ABIconKey key;
    Int32 pixels;
    std::optional<ABShadow> shadow;
};

ABCore::ImageProvider ABCore::IconProvider(const ABIconKey &key, RDevice *device, std::optional<ABShadow> shadow, bool roundSize) noexcept
{
    return [key, device, shadow, roundSize](Int32 pixelSize, Int32 scale) -> std::shared_ptr<RImage>
    {
        auto core { ABCore::Get() };

        if (!core)
            return {};

        const ProvidedIcon icon { key, shadow, roundSize, pixelSize, scale };
        return core->icon(icon.key, SkISize::Make(icon.pixels, icon.pixels), device, icon.shadow ? &*icon.shadow : nullptr, false);
    };
}

std::shared_ptr<RImage> ABCore::generate(const ABGenKey &key, RDevice *device) noexcept
{
    auto ream { RCore::Get() };

    if (!ream || key.generator.empty())
        return {};

    if (!device)
        device = ream->mainDevice();

    const std::string cacheKey { GenCacheKey(key, device) };

    if (auto image { cached(cacheKey) })
        return image;

    ABBackend::Result result;
    tryConnect();

    if (remote())
    {
        result = m_remote->generate(key, device);

        if (!result.image && shouldFallBack())
            result = m_local->generate(key, device);
    }
    else if (m_mode != ABMode::Remote)
        result = m_local->generate(key, device);

    return result.image ? store(cacheKey, std::move(result.image), std::move(result.keepAlive)) : nullptr;
}

std::optional<ABGenKey> ABCore::PictureKey(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit) noexcept
{
    // Whatever path it's given by (e.g. a symlink), and edited files are new pictures
    std::error_code ec;
    const auto canonical { std::filesystem::canonical(path, ec) };
    const auto mtime { ec ? std::filesystem::file_time_type {} : std::filesystem::last_write_time(canonical, ec) };
    const auto size { ec ? 0 : std::filesystem::file_size(canonical, ec) };

    if (ec)
    {
        ABLog(CZDebug, CZLN, "Can't open {}: {}", path.c_str(), ec.message());
        return std::nullopt;
    }

    return ABGenKey { ABGenerators::Picture,
                      { area.width(), area.height(), static_cast<Int64>(fit),
                        static_cast<Int64>(mtime.time_since_epoch().count()), static_cast<Int64>(size) },
                      { canonical.native() } };
}

std::shared_ptr<RImage> ABCore::picture(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit, RDevice *device) noexcept
{
    if (path.empty() || area.isEmpty())
        return {};

    const auto key { PictureKey(path, area, fit) };
    return key ? generate(*key, device) : nullptr;
}

std::shared_ptr<RImage> ABCore::image(const std::filesystem::path &path, SkISize box, RDevice *device, const ABShadow *shadow) noexcept
{
    auto ream { RCore::Get() };

    if (!ream)
        return {};

    if (!device)
        device = ream->mainDevice();

    // Icon themes are full of symlinks: the same file is cached once
    std::error_code ec;
    const auto canonical { std::filesystem::canonical(path, ec) };

    if (ec)
    {
        ABLog(CZDebug, CZLN, "Can't open {}: {}", path.c_str(), ec.message());
        return {};
    }

    box.fWidth = std::max(0, box.fWidth);
    box.fHeight = std::max(0, box.fHeight);

    const std::string key { FileCacheKey(canonical, box, device, shadow) };

    if (auto image { cached(key) })
        return image;

    ABBackend::Result result;
    tryConnect();

    if (remote())
    {
        result = m_remote->load(canonical, box, device, shadow);

        if (!result.image && shouldFallBack())
            result = m_local->load(canonical, box, device, shadow);
    }
    else if (m_mode != ABMode::Remote)
        result = m_local->load(canonical, box, device, shadow);

    if (!result.image)
        return {};

    auto image { store(key, std::move(result.image), std::move(result.keepAlive)) };
    m_sources.try_emplace(image.get(), ABIconKey {}, canonical, device);
    return image;
}

/* ---------------------------------- Images at other sizes ---------------------------------- */

const ABCore::Source *ABCore::sourceOf(const RImage *image) const noexcept
{
    const auto it { m_sources.find(image) };
    return it == m_sources.end() ? nullptr : &it->second;
}

std::shared_ptr<RImage> ABCore::load(const Source &source, SkISize box, const ABShadow *shadow, bool roundSize) noexcept
{
    const Source from { source }; // A copy: loading changes the map it's in
    return from.path.empty() ? icon(from.icon, box, from.device, shadow, roundSize) : image(from.path, box, from.device, shadow);
}

std::shared_ptr<RImage> ABCore::sized(const std::shared_ptr<RImage> &image, Int32 pixels, bool roundSize) noexcept
{
    const Source *source { image ? sourceOf(image.get()) : nullptr };

    if (!source || source->thumbnail)
        return image;

    pixels = std::max(1, pixels);
    auto again { load(*source, { pixels, pixels }, nullptr, roundSize) };
    return again ? again : image;
}

ABCore::ImageProvider ABCore::SizedProvider(std::shared_ptr<RImage> image, bool roundSize) noexcept
{
    if (!image)
        return nullptr;

    // The pixels are physical: the same artwork whatever the scale is
    return [image, roundSize](Int32 pixelSize, Int32) {
        auto core { ABCore::Get() };
        return core ? core->sized(image, pixelSize, roundSize) : image;
    };
}

std::shared_ptr<RImage> ABCore::shadowed(const std::shared_ptr<RImage> &image, Int32 pixels, const ABShadow &shadow) noexcept
{
    if (!image)
        return {};

    pixels = std::max(1, pixels);

    if (const Source *source { sourceOf(image.get()) }; source && !source->thumbnail)
        if (auto again { load(*source, { pixels, pixels }, &shadow) })
            return again;

    return drawShadowed(image, pixels, shadow);
}

std::shared_ptr<RImage> ABCore::drawShadowed(const std::shared_ptr<RImage> &image, Int32 pixels, const ABShadow &shadow) noexcept
{
    if (!image)
        return {};

    pixels = std::max(1, pixels);
    std::erase_if(m_shadowed, [](const Shadowed &s){ return s.source.expired(); });

    for (const Shadowed &s : m_shadowed)
        if (s.pixels == pixels && s.shadow == shadow && s.source.lock() == image)
            return s.image;

    const Int32 size { std::max(1, pixels - 2 * shadow.padding) };
    auto skImage { image->skImage() };
    auto surface { skImage ? RSurface::Make(SkISize::Make(pixels, pixels), 1, true) : nullptr };

    if (!surface)
        return image;

    {
        auto pass { surface->beginPass(RPassCap_SkCanvas) };

        if (!pass)
            return image;

        SkCanvas *c { pass->getCanvas() };
        c->clear(SK_ColorTRANSPARENT);

        // Fitted and centered in what the shadow leaves
        const SkScalar scale { std::min(SkScalar(size) / skImage->width(), SkScalar(size) / skImage->height()) };
        const SkScalar w { skImage->width() * scale }, h { skImage->height() * scale };
        const SkRect dst { SkRect::MakeXYWH(shadow.padding + (size - w) * 0.5f, shadow.padding + (size - h) * 0.5f, w, h) };

        // Scaled with a cubic filter, unless it already has the right size (it would blur it)
        const SkSamplingOptions sampling { scale == 1.f ? SkSamplingOptions(SkFilterMode::kLinear) : SkSamplingOptions(SkCubicResampler::Mitchell()) };
        const SkScalar sigma { shadow.radius * size / 3.f };
        SkPaint paint;
        paint.setAntiAlias(true);
        paint.setImageFilter(SkImageFilters::DropShadow(shadow.offsetX * size, shadow.offsetY * size, sigma, sigma, shadow.color, nullptr));
        c->drawImageRect(skImage, SkRect::MakeIWH(skImage->width(), skImage->height()), dst, sampling, &paint, SkCanvas::kFast_SrcRectConstraint);
    }

    return m_shadowed.emplace_back(image, pixels, shadow, surface->image()).image;
}

/* --------------------------------- Loading in the background -------------------------------- */

ABAsync &ABCore::async() noexcept
{
    if (!m_async)
        m_async = std::make_unique<ABAsync>(*this);

    return *m_async;
}

std::shared_ptr<ABRequest> ABCore::iconAsync(const ABIconKey &key, SkISize box, ABRequest::Callback callback, RDevice *device, const ABShadow *shadow, bool roundSize) noexcept
{
    auto ream { RCore::Get() };

    if (!ream || (key.names.empty() && key.appId.empty()))
        return ABAsync::Ready(nullptr);

    IconLookup lookup { key, box, shadow, roundSize };

    if (lookup.box.isZero())
        lookup.box = SkISize::Make(lookup.key.size * lookup.key.scale, lookup.key.size * lookup.key.scale);

    lookup.box.fWidth = std::max(0, lookup.box.fWidth);
    lookup.box.fHeight = std::max(0, lookup.box.fHeight);
    return async().icon(lookup.key, lookup.box, device ? device : ream->mainDevice(), lookup.shadow, key, std::move(callback));
}

std::shared_ptr<ABRequest> ABCore::appIconAsync(const std::string &appId, Int32 pixels, ABRequest::Callback callback, RDevice *device, const ABShadow *shadow, bool roundSize) noexcept
{
    pixels = std::max(1, pixels);
    return iconAsync(ABIconKey::App(appId, pixels), SkISize::Make(pixels, pixels), std::move(callback), device, shadow, roundSize);
}

std::shared_ptr<ABRequest> ABCore::generateAsync(const ABGenKey &key, ABRequest::Callback callback, RDevice *device) noexcept
{
    auto ream { RCore::Get() };

    if (!ream || key.generator.empty())
        return ABAsync::Ready(nullptr);

    return async().generate(key, device ? device : ream->mainDevice(), std::move(callback));
}

std::shared_ptr<ABRequest> ABCore::pictureAsync(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit, ABRequest::Callback callback, RDevice *device) noexcept
{
    auto ream { RCore::Get() };

    if (!ream || path.empty() || area.isEmpty())
        return ABAsync::Ready(nullptr);

    return async().picture(path, area, fit, device ? device : ream->mainDevice(), std::move(callback));
}

std::shared_ptr<ABRequest> ABCore::imageAsync(const std::filesystem::path &path, SkISize box, ABRequest::Callback callback, RDevice *device, const ABShadow *shadow) noexcept
{
    auto ream { RCore::Get() };

    if (!ream || path.empty())
        return ABAsync::Ready(nullptr);

    box.fWidth = std::max(0, box.fWidth);
    box.fHeight = std::max(0, box.fHeight);
    return async().image(path, box, device ? device : ream->mainDevice(), shadow, std::move(callback));
}

std::shared_ptr<ABRequest> ABCore::thumbnailAsync(const std::filesystem::path &path, Int32 maxSize, ABRequest::Callback callback, RDevice *device) noexcept
{
    auto ream { RCore::Get() };

    if (!ream || path.empty() || maxSize <= 0)
        return ABAsync::Ready(nullptr);

    return async().thumbnail(path, maxSize, device ? device : ream->mainDevice(), std::move(callback));
}

std::shared_ptr<ABRequest> ABCore::sizedAsync(const std::shared_ptr<RImage> &image, Int32 pixels, ABRequest::Callback callback, bool roundSize) noexcept
{
    const Source *source { image ? sourceOf(image.get()) : nullptr };

    if (!source || source->thumbnail)
        return ABAsync::Ready(image);

    // If it can't be loaded again, the one there is
    auto again = [image, callback = std::move(callback)](std::shared_ptr<RImage> sized, ABError)
    {
        if (callback)
            callback(sized ? sized : image, ABError::None);
    };

    pixels = std::max(1, pixels);
    const Source from { *source };
    return from.path.empty() ? iconAsync(from.icon, { pixels, pixels }, std::move(again), from.device, nullptr, roundSize) :
                               imageAsync(from.path, { pixels, pixels }, std::move(again), from.device);
}

std::shared_ptr<ABRequest> ABCore::shadowedAsync(const std::shared_ptr<RImage> &image, Int32 pixels, const ABShadow &shadow, ABRequest::Callback callback) noexcept
{
    if (!image)
        return ABAsync::Ready(nullptr);

    pixels = std::max(1, pixels);
    const Source *source { sourceOf(image.get()) };

    if (!source)
        return ABAsync::Ready(drawShadowed(image, pixels, shadow));

    // If it can't be loaded again, from the one there is
    auto again = [image, pixels, shadow, callback = std::move(callback)](std::shared_ptr<RImage> shadowed, ABError)
    {
        if (!callback)
            return;

        if (auto core { ABCore::Get() }; core && !shadowed)
            shadowed = core->drawShadowed(image, pixels, shadow);

        callback(shadowed, shadowed ? ABError::None : ABError::Failed);
    };

    const Source from { *source };

    if (from.thumbnail)
        return async().shadowedThumbnail(from, pixels, shadow, std::move(again));

    return from.path.empty() ? iconAsync(from.icon, { pixels, pixels }, std::move(again), from.device, &shadow) :
                               imageAsync(from.path, { pixels, pixels }, std::move(again), from.device, &shadow);
}

// A request as what AsyncImageProvider returns: done is called now if it's ready
static std::shared_ptr<void> Provide(const std::shared_ptr<ABRequest> &request, const std::function<void(std::shared_ptr<RImage>)> &done) noexcept
{
    if (request->image() || !request->pending())
        done(request->image());

    return request;
}

ABCore::AsyncImageProvider ABCore::AsyncIconProvider(const ABIconKey &key, RDevice *device, std::optional<ABShadow> shadow, bool roundSize) noexcept
{
    return [key, device, shadow, roundSize](Int32 pixelSize, Int32 scale, std::function<void(std::shared_ptr<RImage>)> done) -> std::shared_ptr<void>
    {
        auto core { ABCore::Get() };

        if (!core)
            return {};

        const ProvidedIcon icon { key, shadow, roundSize, pixelSize, scale };
        return Provide(core->iconAsync(icon.key, SkISize::Make(icon.pixels, icon.pixels), [done](std::shared_ptr<RImage> image, ABError){ done(image); },
                                       device, icon.shadow ? &*icon.shadow : nullptr, false), done);
    };
}

ABCore::AsyncImageProvider ABCore::AsyncAppIconProvider(const std::string &appId, RDevice *device, std::optional<ABShadow> shadow, bool roundSize) noexcept
{
    return AsyncIconProvider(ABIconKey::App(appId), device, shadow, roundSize);
}

ABCore::AsyncImageProvider ABCore::AsyncSizedProvider(std::shared_ptr<RImage> image, bool roundSize) noexcept
{
    if (!image)
        return nullptr;

    // The pixels are physical: the same artwork whatever the scale is
    return [image, roundSize](Int32 pixelSize, Int32, std::function<void(std::shared_ptr<RImage>)> done) -> std::shared_ptr<void>
    {
        auto core { ABCore::Get() };

        if (!core)
        {
            done(image);
            return {};
        }

        return Provide(core->sizedAsync(image, pixelSize, [done](std::shared_ptr<RImage> sized, ABError){ done(sized); }, roundSize), done);
    };
}

std::shared_ptr<XDGKit> ABCore::xdgKit() noexcept
{
    if (!m_xdgKit)
        m_xdgKit = XDGKit::Make();

    return m_xdgKit;
}

std::shared_ptr<RImage> ABCore::cached(const std::string &key) noexcept
{
    auto it { m_images.find(key) };

    if (it == m_images.end())
        return {};

    if (auto handed { it->second.handed.lock() })
        return handed;

    return handOut(key, it->second); // Revived within the grace period
}

std::shared_ptr<RImage> ABCore::store(const std::string &key, std::shared_ptr<RImage> image, std::shared_ptr<void> keepAlive) noexcept
{
    Entry &entry { m_images[key] };

    if (entry.backing && entry.backing != image)
        m_sources.erase(entry.backing.get());

    entry.backing = std::move(image);
    entry.keepAlive = std::move(keepAlive);
    return handOut(key, entry);
}

std::shared_ptr<RImage> ABCore::handOut(const std::string &key, Entry &entry) noexcept
{
    entry.idleSince = 0;

    // Same image, but its own control block: when every copy is gone, the deleter tells us
    // (the image itself is kept alive by the entry, or by the deleter if the ABCore is gone)
    auto handed { std::shared_ptr<RImage>(entry.backing.get(), [backing = entry.backing, key](RImage *) mutable
    {
        if (auto core { s_core.lock() })
            core->onReleased(key);
    }) };

    entry.handed = handed;
    return handed;
}

void ABCore::onReleased(const std::string &key) noexcept
{
    auto it { m_images.find(key) };

    if (it == m_images.end() || !it->second.handed.expired())
        return;

    if (m_gracePeriodMs == 0)
    {
        m_sources.erase(it->second.backing.get());
        m_images.erase(it);
        return;
    }

    it->second.idleSince = ABUtils::NowMs();

    if (!m_pruneTimer->running())
        m_pruneTimer->start(m_gracePeriodMs);
}

void ABCore::prune() noexcept
{
    const UInt64 now { ABUtils::NowMs() };
    UInt64 nextExpiration { 0 };

    for (auto it = m_images.begin(); it != m_images.end();)
    {
        const Entry &entry { it->second };

        if (entry.idleSince == 0 || !entry.handed.expired())
        {
            ++it;
            continue;
        }

        const UInt64 expiration { entry.idleSince + m_gracePeriodMs };

        if (expiration <= now)
        {
            m_sources.erase(entry.backing.get());
            it = m_images.erase(it);
            continue;
        }

        if (nextExpiration == 0 || expiration < nextExpiration)
            nextExpiration = expiration;

        ++it;
    }

    if (m_async)
        m_async->prune();

    if (nextExpiration != 0)
        m_pruneTimer->start(nextExpiration - now);
}
