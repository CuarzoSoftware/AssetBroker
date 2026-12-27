#include <CZ/AssetBroker/ABAsync.h>
#include <CZ/AssetBroker/ABGenerators.h>
#include <CZ/AssetBroker/ABLog.h>
#include <CZ/AssetBroker/ABRasterizer.h>
#include <CZ/AssetBroker/ABRemoteBackend.h>
#include <CZ/AssetBroker/ABUtils.h>
#include <CZ/Ream/GL/RGLImage.h>
#include <CZ/Ream/RCore.h>
#include <CZ/Ream/RDevice.h>
#include <CZ/Ream/RImage.h>
#include <CZ/Ream/RSync.h>
#include <CZ/XDG/XDGKit.h>
#include <CZ/skia/core/SkBitmap.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkImage.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <list>
#include <mutex>
#include <thread>

using namespace CZ;

// Waits (in the worker thread) until the GPU finished writing an image, so it's complete for any use
// in the main thread: not every one waits for its write sync (e.g. Skia sampling its texture).
// Polled: RSync::cpuWait() would hold the lock of Ream (GL) while waiting, and so the main thread
static void waitUpload(RImage &image) noexcept
{
    const auto sync { image.writeSync() };

    if (!sync)
        return;

    const auto start { std::chrono::steady_clock::now() };
    auto pause { std::chrono::microseconds(100) };

    // Bounded: with a hung GPU nothing better can be done
    while (sync->cpuWait(0) == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(1))
    {
        std::this_thread::sleep_for(pause);
        pause = std::min(pause * 2, std::chrono::microseconds(2000));
    }
}

/* ------------------------------------------ Loader ------------------------------------------ */

// What the jobs use, in the worker thread. Freed when the thread ends, but the connection: the
// service would drop the references of the images in use
struct ABAsync::Loader
{
    Loader(ABMode mode, bool dma, std::shared_ptr<RCore> ream) noexcept : mode(mode), dma(dma), ream(std::move(ream)) {}

    const ABMode mode;
    const bool dma;                     // Whether DMA-bufs can be imported
    const std::shared_ptr<RCore> ream;  // Alive while the thread is: it has contexts of its devices

    /// The service, connected (retried from time to time). nullptr: not available.
    ABRemoteBackend *service() noexcept
    {
        if (remote && remote->connected())
            return remote.get();

        if (mode == ABMode::Local || !dma || quitting)
            return nullptr;

        // It stopped answering: each request (or attempt to connect) would wait for it in vain
        if (remote && remote->timedOut())
        {
            std::lock_guard lock { remoteMutex };
            remote.reset();
            nextAttempt = ABUtils::NowMs() + ABCore::StuckInterval;
        }

        const UInt64 start { ABUtils::NowMs() };

        if (start < nextAttempt)
            return nullptr;

        auto connected { ABRemoteBackend::Connect(true) };
        const UInt64 now { ABUtils::NowMs() };
        nextAttempt = now + (!connected && now - start > 500 ? ABCore::StuckInterval : ABCore::ReconnectInterval);

        std::lock_guard lock { remoteMutex };
        remote = std::move(connected);

        if (remote && quitting)
            remote->abort();

        return remote.get();
    }

    /// Whether to load it here after the service failed (or wasn't there), like ABCore::shouldFallBack().
    bool fallsBack() const noexcept
    {
        if (mode != ABMode::Auto)
            return mode == ABMode::Local;

        return !remote || !remote->connected() ||
               remote->lastStatus() == ABProtocol::Status::UnsupportedDevice ||
               remote->lastStatus() == ABProtocol::Status::UnknownGenerator ||
               remote->lastStatus() == ABProtocol::Status::Ok; // But the import failed
    }

    ABRasterizer &rasterizer() noexcept
    {
        if (!m_rasterizer)
            m_rasterizer = std::make_unique<ABRasterizer>();

        return *m_rasterizer;
    }

    /// Its own: XDGKits aren't shared between threads.
    XDGKit *kit() noexcept
    {
        if (!m_kit)
            m_kit = XDGKit::Make();

        return m_kit.get();
    }

    /**
     * @brief A picture decoded to fit @p maxSize (empty if it can't be).
     *
     * The last ones are kept: their shadowed version is usually asked for right after.
     */
    SkBitmap thumbnail(const std::filesystem::path &path, Int32 maxSize, const std::string &version) noexcept
    {
        const std::string key { std::format("{}:{}:{}", maxSize, version, path.native()) };

        for (auto it { m_thumbnails.begin() }; it != m_thumbnails.end(); it++)
        {
            if (it->first == key)
            {
                m_thumbnails.splice(m_thumbnails.begin(), m_thumbnails, it);
                return it->second;
            }
        }

        SkBitmap bitmap { ABPicture::DecodeFile(path, [maxSize](SkISize size) {
            const float s { std::min(1.f, float(maxSize) / float(std::max(size.width(), size.height()))) };
            return SkISize::Make(std::max(1, Int32(std::lround(size.width() * s))), std::max(1, Int32(std::lround(size.height() * s))));
        }) };

        if (bitmap.drawsNothing())
            return {};

        m_thumbnails.emplace_front(key, bitmap);
        size_t bytes { 0 };

        for (auto it { m_thumbnails.begin() }; it != m_thumbnails.end(); it++)
        {
            bytes += it->second.computeByteSize();

            if (bytes > MaxThumbnailBytes)
            {
                m_thumbnails.erase(it, m_thumbnails.end());
                break;
            }
        }

        return bitmap;
    }

    void threadEnd() noexcept
    {
        m_rasterizer.reset();
        m_kit.reset();
        m_thumbnails.clear();
        ream->freeThread();
    }

    /// Main thread: a job waiting for the service stops doing so.
    void quit() noexcept
    {
        quitting = true;
        std::lock_guard lock { remoteMutex };

        if (remote)
            remote->abort();
    }

private:
    static constexpr size_t MaxThumbnailBytes { 32 * 1024 * 1024 };

    std::atomic<bool> quitting { false };
    std::mutex remoteMutex; // To replace it, and for quit()
    std::shared_ptr<ABRemoteBackend> remote;
    UInt64 nextAttempt { 0 }; // To connect
    std::unique_ptr<ABRasterizer> m_rasterizer;
    std::shared_ptr<XDGKit> m_kit;
    std::list<std::pair<std::string, SkBitmap>> m_thumbnails; // The last used first
};

/* ------------------------------------------ Request ----------------------------------------- */

ABRequest::~ABRequest() noexcept
{
    if (!m_pending)
        return;

    if (auto core { ABCore::Get() }; core && core->m_async)
        core->m_async->cancelled(m_key);
}

/* ------------------------------------------- Async ------------------------------------------ */

ABAsync::ABAsync(ABCore &core) noexcept :
    m_core(core),
    m_loader(std::make_shared<Loader>(core.mode(), core.canImportDMA(), RCore::Get()))
{
    CZWorker::Options options {};
    options.order = CZWorker::Order::NewestFirst; // E.g. what just scrolled into view
    options.name = "cz-assets";
    options.idleMs = std::max<Int64>(0, ABUtils::EnvInt("CZ_ASSET_BROKER_THREAD_IDLE_MS", options.idleMs));
    options.onThreadEnd = [loader = m_loader.get()]{ loader->threadEnd(); };
    m_worker = std::make_unique<CZWorker>(std::move(options));
}

ABAsync::~ABAsync() noexcept
{
    m_loader->quit();
    m_worker.reset();
}

std::shared_ptr<ABRequest> ABAsync::Ready(std::shared_ptr<RImage> image) noexcept
{
    auto request { std::shared_ptr<ABRequest>(new ABRequest()) };
    request->m_image = std::move(image);
    return request;
}

std::shared_ptr<RImage> ABAsync::cached(const std::string &key) noexcept
{
    const auto it { m_keys.find(key) };

    if (it == m_keys.end())
        return {};

    auto image { m_core.cached(it->second) };

    if (!image)
        m_keys.erase(it);

    return image;
}

std::shared_ptr<ABRequest> ABAsync::request(const std::string &key, bool check, ABCore::Source source, Load load, ABRequest::Callback callback) noexcept
{
    auto request { std::shared_ptr<ABRequest>(new ABRequest()) };
    request->m_key = key;
    request->m_image = cached(key);

    if (request->m_image && !check)
        return request;

    request->m_callback = std::move(callback);
    request->m_pending = true;

    // Asked for already: one job for all
    if (auto it { m_pending.find(key) }; it != m_pending.end())
    {
        it->second.requests.emplace_back(request);
        m_worker->raise(it->second.job);
        return request;
    }

    Pending &pending { m_pending[key] };
    pending.requests.emplace_back(request);
    pending.known = request->m_image;
    pending.source = std::move(source);
    const std::string known { request->m_image ? m_keys[key] : std::string {} };

    pending.job = m_worker->run([this, loader = m_loader.get(), key, known, device = pending.source.device, load = std::move(load)]() -> CZWorker::Completion
    {
        // Only the loader is used here ("this" by the completion)
        Result result { load(*loader, known) };

        // Imported images get their texture when it's first needed: now, not while drawing
        if (result.image)
            if (auto gl { result.image->asGL() })
                gl->texture(device->asGL());

        loader->ream->flushThread();

        if (result.image)
            waitUpload(*result.image);

        loader->ream->clearGarbage();
        return [this, key, result = std::move(result)]() mutable { finished(key, result); };
    });

    return request;
}

void ABAsync::cancelled(const std::string &key) noexcept
{
    const auto it { m_pending.find(key) };

    if (it == m_pending.end())
        return;

    std::erase_if(it->second.requests, [](const auto &request){ return request.expired(); });

    // Being loaded already: let it finish, it's kept for a while in case it's asked for again
    if (it->second.requests.empty() && m_worker->cancel(it->second.job))
        m_pending.erase(it);
}

void ABAsync::finished(const std::string &key, Result &result) noexcept
{
    // A callback may drop the last reference
    const auto core { ABCore::Get() };
    auto node { m_pending.extract(key) };

    if (!core || node.empty())
        return;

    Pending &pending { node.mapped() };
    std::shared_ptr<RImage> image;

    if (result.unchanged)
        image = pending.known;
    else if (result.image)
    {
        // A sync call may have loaded it meanwhile: everyone uses the same one
        image = m_core.cached(result.cacheKey);

        if (!image)
            image = m_core.store(result.cacheKey, std::move(result.image), std::move(result.keepAlive));

        pending.source.version = result.version;
        m_core.m_sources.try_emplace(image.get(), pending.source);
        m_keys[key] = result.cacheKey;
    }

    for (auto &weak : pending.requests)
    {
        auto request { weak.lock() };

        if (!request)
            continue;

        request->m_pending = false;
        auto callback { std::move(request->m_callback) };
        request->m_callback = nullptr;

        // It has it, or an older one that can't be loaded again
        if (request->m_image && (!image || request->m_image == image))
            continue;

        request->m_image = image;

        if (callback)
            callback(image, image ? ABError::None : result.error);
    }
}

void ABAsync::prune() noexcept
{
    std::erase_if(m_keys, [this](const auto &pair){ return !m_core.m_images.contains(pair.second); });
}

/* ------------------------------------------- Loads ------------------------------------------ */

static ABError ErrorOf(ABProtocol::Status status) noexcept
{
    return status == ABProtocol::Status::NotFound ? ABError::NotFound : ABError::Failed;
}

std::shared_ptr<ABRequest> ABAsync::icon(const ABIconKey &key, SkISize box, RDevice *device, const ABShadow *shadow, const ABIconKey &sourceKey, ABRequest::Callback callback) noexcept
{
    const std::string requestKey { m_core.iconCacheKey(key, box, device, shadow) };

    // As it's cached by the sync calls too, if it comes from the service
    if (auto image { m_core.cached(requestKey) })
        return Ready(std::move(image));

    return request(requestKey, false, { sourceKey, {}, device },
        [key, box, device, requestKey, shadow = shadow ? std::optional(*shadow) : std::nullopt](Loader &loader, const std::string &) -> Result
        {
            const ABShadow *s { shadow ? &*shadow : nullptr };
            ABError error { ABError::Failed };

            if (auto *service { loader.service() })
            {
                auto loaded { service->loadIcon(key, box, device, s) };

                if (loaded.image)
                    return { std::move(loaded.image), std::move(loaded.keepAlive), requestKey };

                error = ErrorOf(service->lastStatus());
            }

            auto *kit { loader.fallsBack() ? loader.kit() : nullptr };

            if (!kit)
                return { .error = error };

            const auto path { ABUtils::FindIconFile(*kit, key) };

            if (path.empty())
            {
                ABLog(CZDebug, CZLN, "Icon not found: {}", key.appId.empty() ? key.names.front() : key.appId);
                return { .error = ABError::NotFound };
            }

            auto loaded { loader.rasterizer().load(path, box, device, nullptr, s) };

            if (!loaded.image)
                return { .error = ABError::Failed };

            return { std::move(loaded.image), std::move(loaded.keepAlive), ABCore::FileCacheKey(path, box, device, s) };
        }, std::move(callback));
}

std::shared_ptr<ABRequest> ABAsync::image(const std::filesystem::path &path, SkISize box, RDevice *device, const ABShadow *shadow, ABRequest::Callback callback) noexcept
{
    return request("image:" + ABCore::FileCacheKey(path, box, device, shadow), false, { {}, path, device },
        [path, box, device, shadow = shadow ? std::optional(*shadow) : std::nullopt](Loader &loader, const std::string &) -> Result
        {
            const ABShadow *s { shadow ? &*shadow : nullptr };
            std::error_code ec;
            const auto canonical { std::filesystem::canonical(path, ec) };

            if (ec)
            {
                ABLog(CZDebug, CZLN, "Can't open {}: {}", path.c_str(), ec.message());
                return { .error = ABError::NotFound };
            }

            ABBackend::Result loaded;

            if (auto *service { loader.service() })
                loaded = service->load(canonical, box, device, s);

            if (!loaded.image && loader.fallsBack())
                loaded = loader.rasterizer().load(canonical, box, device, nullptr, s);

            if (!loaded.image)
                return { .error = ABError::Failed };

            return { std::move(loaded.image), std::move(loaded.keepAlive), ABCore::FileCacheKey(canonical, box, device, s) };
        }, std::move(callback));
}

// Worker thread: by the service, or here
template<class Loader>
static ABBackend::Result Generate(Loader &loader, const ABGenKey &key, RDevice *device) noexcept
{
    ABBackend::Result generated;

    if (auto *service { loader.service() })
        generated = service->generate(key, device);

    if (!generated.image && loader.fallsBack())
        generated = loader.rasterizer().generate(key, device);

    return generated;
}

std::shared_ptr<ABRequest> ABAsync::generate(const ABGenKey &key, RDevice *device, ABRequest::Callback callback) noexcept
{
    const std::string cacheKey { ABCore::GenCacheKey(key, device) };

    if (auto image { m_core.cached(cacheKey) })
        return Ready(std::move(image));

    return request(cacheKey, false, { {}, {}, device }, [key, device, cacheKey](Loader &loader, const std::string &) -> Result
    {
        auto generated { Generate(loader, key, device) };

        if (!generated.image)
            return { .error = ABError::Failed };

        return { std::move(generated.image), std::move(generated.keepAlive), cacheKey };
    }, std::move(callback));
}

std::shared_ptr<ABRequest> ABAsync::picture(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit, RDevice *device, ABRequest::Callback callback) noexcept
{
    const std::string key { std::format("picture:{}:{}x{}:{}:{}", device->id(), area.width(), area.height(), static_cast<int>(fit), path.native()) };

    return request(key, true, { {}, {}, device }, [path, area, fit, device](Loader &loader, const std::string &known) -> Result
    {
        const auto gen { ABCore::PictureKey(path, area, fit) };

        if (!gen)
            return { .error = ABError::NotFound };

        const std::string cacheKey { ABCore::GenCacheKey(*gen, device) };

        if (cacheKey == known)
            return { .unchanged = true };

        auto generated { Generate(loader, *gen, device) };

        if (!generated.image)
            return { .error = ABError::Failed };

        return { std::move(generated.image), std::move(generated.keepAlive), cacheKey };
    }, std::move(callback));
}

std::shared_ptr<ABRequest> ABAsync::thumbnail(const std::filesystem::path &path, Int32 maxSize, RDevice *device, ABRequest::Callback callback) noexcept
{
    const std::string key { std::format("thumbnail:{}:{}:{}", device->id(), maxSize, path.native()) };
    ABCore::Source source { {}, path, device };
    source.thumbnail = maxSize;

    return request(key, true, std::move(source), [path, maxSize, device, key](Loader &loader, const std::string &known) -> Result
    {
        std::error_code ec;
        const auto mtime { std::filesystem::last_write_time(path, ec) };
        const auto size { ec ? 0 : std::filesystem::file_size(path, ec) };

        if (ec)
            return { .error = ABError::NotFound };

        const std::string version { std::format("{}:{}", static_cast<Int64>(mtime.time_since_epoch().count()), static_cast<UInt64>(size)) };
        const std::string cacheKey { key + ":" + version };

        if (cacheKey == known)
            return { .unchanged = true };

        if (size > ABCore::MaxThumbnailFileSize)
            return { .error = ABError::Failed };

        // Never by the service: a large photo would keep the other apps waiting, and it's only ours
        auto image { ABRasterizer::MakeImage(loader.thumbnail(path, maxSize, version), device) };

        if (!image)
            return { .error = ABError::Failed };

        return { std::move(image), nullptr, cacheKey, version };
    }, std::move(callback));
}

std::shared_ptr<ABRequest> ABAsync::shadowedThumbnail(const ABCore::Source &source, Int32 pixels, const ABShadow &shadow, ABRequest::Callback callback) noexcept
{
    // Of the version its thumbnail was made from: nothing to check
    const std::string key { std::format("thumbnail:{}:{}:{}:{}:{}:{}", source.device->id(), source.thumbnail, pixels,
                                        ABUtils::ShadowString(&shadow), source.version, source.path.native()) };

    return request(key, false, source, [source, pixels, shadow, key](Loader &loader, const std::string &) -> Result
    {
        const SkBitmap bitmap { loader.thumbnail(source.path, source.thumbnail, source.version) };

        if (bitmap.drawsNothing())
            return { .error = ABError::Failed };

        // Fitted in what the shadow leaves, small ones too
        const Int32 side { std::max(1, pixels - 2 * std::max(0, shadow.padding)) };
        const SkISize size { ABRasterizer::FitSize(SkSize::Make(bitmap.dimensions()), { side, side }) };
        SkBitmap content { bitmap };

        if (size != bitmap.dimensions())
        {
            SkBitmap scaled;

            if (!scaled.tryAllocPixels(bitmap.info().makeDimensions(size)))
                return { .error = ABError::Failed };

            const bool smaller { size.width() < bitmap.width() };
            SkCanvas canvas { scaled };
            canvas.clear(SK_ColorTRANSPARENT);
            canvas.drawImageRect(bitmap.asImage(), SkRect::Make(size), smaller ?
                SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear) :
                SkSamplingOptions(SkCubicResampler::Mitchell()));
            content = scaled;
        }

        SkBitmap out;

        if (!ABRasterizer::DrawShadow(content, { pixels, pixels }, shadow, out))
            return { .error = ABError::Failed };

        auto image { ABRasterizer::MakeImage(out, source.device) };

        if (!image)
            return { .error = ABError::Failed };

        return { std::move(image), nullptr, key, source.version };
    }, std::move(callback));
}
