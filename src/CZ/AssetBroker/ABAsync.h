#ifndef CZ_ABASYNC_H
#define CZ_ABASYNC_H

#include <CZ/AssetBroker/ABCore.h>
#include <CZ/AssetBroker/ABRequest.h>
#include <CZ/Core/CZWorker.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief Loads images for ABCore's async methods, in a background thread.
 *
 * The thread does everything that may block: it talks to the service (through a connection of its
 * own), or looks the file up, decodes, scales and uploads it if there's no service. The main thread
 * only stores the image in ABCore's cache and calls back.
 *
 * What jobs use (Loader) is only touched by the thread; the rest, only by the main one.
 *
 * @note Internal, use ABCore.
 *
 * @ingroup AssetBroker
 */
class CZ::ABAsync final
{
public:
    CZ_DISABLE_COPY(ABAsync)
    explicit ABAsync(ABCore &core) noexcept;
    ~ABAsync() noexcept;

    std::shared_ptr<ABRequest> icon(const ABIconKey &key, SkISize box, RDevice *device, const ABShadow *shadow, const ABIconKey &sourceKey, ABRequest::Callback callback) noexcept;
    std::shared_ptr<ABRequest> image(const std::filesystem::path &path, SkISize box, RDevice *device, const ABShadow *shadow, ABRequest::Callback callback) noexcept;
    std::shared_ptr<ABRequest> generate(const ABGenKey &key, RDevice *device, ABRequest::Callback callback) noexcept;
    std::shared_ptr<ABRequest> picture(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit, RDevice *device, ABRequest::Callback callback) noexcept;
    std::shared_ptr<ABRequest> thumbnail(const std::filesystem::path &path, Int32 maxSize, RDevice *device, ABRequest::Callback callback) noexcept;

    /// The thumbnail of @p source (made by thumbnail()) over its shadow, in a square of @p pixels.
    std::shared_ptr<ABRequest> shadowedThumbnail(const ABCore::Source &source, Int32 pixels, const ABShadow &shadow, ABRequest::Callback callback) noexcept;

    /// A request that's already done.
    static std::shared_ptr<ABRequest> Ready(std::shared_ptr<RImage> image) noexcept;

    /// A request was destroyed (see ABRequest).
    void cancelled(const std::string &key) noexcept;

    /// Images were released: forgets where they were.
    void prune() noexcept;

private:
    struct Loader;

    struct Result
    {
        std::shared_ptr<RImage> image {};
        std::shared_ptr<void> keepAlive {};
        std::string cacheKey {};                    // In ABCore's cache
        std::string version {};                     // Of the file (thumbnails)
        ABError error { ABError::None };
        bool unchanged { false };                   // The image known is still the file's
    };

    // Worker thread. known: the cache key of the image the requests already have, if any
    using Load = std::function<Result(Loader &loader, const std::string &known)>;

    struct Pending
    {
        UInt64 job;
        std::vector<std::weak_ptr<ABRequest>> requests;
        std::shared_ptr<RImage> known; // Kept meanwhile
        ABCore::Source source;
    };

    // check: the file may have changed since it was cached (the worker looks)
    std::shared_ptr<ABRequest> request(const std::string &key, bool check, ABCore::Source source, Load load, ABRequest::Callback callback) noexcept;
    std::shared_ptr<RImage> cached(const std::string &key) noexcept;
    void finished(const std::string &key, Result &result) noexcept;

    ABCore &m_core;
    std::shared_ptr<Loader> m_loader;
    std::unordered_map<std::string, Pending> m_pending;     // By request key
    std::unordered_map<std::string, std::string> m_keys;    // Request key → key in ABCore's cache
    std::unique_ptr<CZWorker> m_worker;                     // Last: destroyed first
};

#endif // CZ_ABASYNC_H
