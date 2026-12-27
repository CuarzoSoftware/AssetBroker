#ifndef CZ_ABCORE_H
#define CZ_ABCORE_H

#include <CZ/AssetBroker/ABIconKey.h>
#include <CZ/AssetBroker/ABGenKey.h>
#include <CZ/AssetBroker/ABShadow.h>
#include <CZ/AssetBroker/ABPicture.h>
#include <CZ/AssetBroker/ABRequest.h>
#include <CZ/Core/CZTimer.h>
#include <CZ/Ream/Ream.h>
#include <CZ/skia/core/SkSize.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace CZ { class XDGKit; }

/**
 * @brief Entry point of the library: loads icons and images, in-process or through the service.
 *
 * ABCore is a singleton, created with GetOrMake() after the CZCore (the connection to the service
 * and the cache use its event loop) and the RCore (images are Ream images).
 *
 * In remote mode icons are looked up and rasterized by the service: the app doesn't load icon
 * themes (no XDGKit) nor parse SVGs, and images are imported from DMA-bufs shared with every
 * other app. In local mode the same is done in-process.
 *
 * Every image is for a DRM device (Ream's main device by default) and shared: while some copy of
 * it is alive, requesting it again returns the same image. Once the last copy is destroyed it's
 * kept for a grace period (see setGracePeriod()), so momentarily dropped images (e.g. rebuilt
 * menus) are not generated again. After that it's released (in remote mode, the service's
 * reference is dropped; the service frees it once no app uses it).
 *
 * Loading an image takes time (reading, decoding and scaling files, or waiting for the service). The
 * plain methods do it right away, the ones ending in Async in a background thread, so the app keeps
 * responding (see "Loading in the background" below).
 *
 * Not thread-safe: use it from the thread of the CZCore, the async methods too.
 *
 * @ingroup AssetBroker
 */
class CZ::ABCore final
{
public:
    /// Same signature as AKImageFrame::ImageProvider: the image for a pixel size and screen scale.
    using ImageProvider = std::function<std::shared_ptr<RImage>(Int32 pixelSize, Int32 scale)>;

    /**
     * @brief Returns the instance, creating it with @p mode if it doesn't exist.
     *
     * Requires a CZCore and an RCore. With ABMode::Remote, fails if the service isn't reachable
     * or the RCore can't import DMA-bufs (the Raster API).
     *
     * @param mode Ignored if the instance already exists (see mode()). Overridden by
     *             $CZ_ASSET_BROKER_MODE (auto, local or remote) if set.
     * @return nullptr on failure.
     */
    static std::shared_ptr<ABCore> GetOrMake(ABMode mode = ABMode::Auto) noexcept;

    /// The instance, nullptr if not created yet (or destroyed).
    static std::shared_ptr<ABCore> Get() noexcept;

    ~ABCore() noexcept;

    /**
     * @brief Whether apps share their assets through the service (Settings > Displays > Graphics).
     *
     * On by default. Stored in `$XDG_CONFIG_HOME/cz-asset-broker/asset-broker.conf` (`[AssetBroker]`
     * `Enabled=false`). When off, GetOrMake() makes ABMode::Auto cores local: assets are drawn in
     * each app and the service isn't started. Read when the core is made: logging out and back in
     * applies it to every app (see SessionEnabled()).
     */
    static bool Enabled() noexcept;

    /// Saves Enabled(). False if it couldn't be written.
    static bool SetEnabled(bool enabled) noexcept;

    /**
     * @brief Records Enabled() as the session's (in `$XDG_RUNTIME_DIR`), called by the compositor
     *        when the session starts, before any app runs.
     */
    static void RecordSessionEnabled() noexcept;

    /// Enabled() when the session started (see RecordSessionEnabled()), nullopt if not recorded.
    static std::optional<bool> SessionEnabled() noexcept;

    /// What sharing saves (see QueryStats()).
    struct Stats
    {
        UInt32 clients {};          ///< Apps (processes) connected to the service, but the one asking
        UInt64 assets {};           ///< Images it holds
        UInt64 usedBytes {};        ///< Their pixels: the memory used with the service
        UInt64 unsharedBytes {};    ///< Their pixels times the apps holding each: without it
    };

    /**
     * @brief Asks the service how much memory sharing saves, roughly (4 bytes per pixel).
     *
     * Through a connection of its own (it doesn't start the service if it isn't running: check
     * Enabled() first, connecting starts it). Needs a CZCore, not an ABCore. nullopt if the service
     * isn't running or can't answer (an older one).
     */
    static std::optional<Stats> QueryStats() noexcept;

    /// The mode it was created with.
    ABMode mode() const noexcept { return m_mode; }

    /**
     * @brief Whether images currently come from the service.
     *
     * In ABMode::Auto this changes over time: if the service goes away images are generated
     * locally, and reconnecting is retried (at most every 2 s) on later requests.
     */
    bool remote() const noexcept;

    /**
     * @brief Looks up an icon (see ABIconKey) and rasterizes it.
     *
     * @param box    Fits the icon in this box (keeping its aspect ratio), in pixels. A 0 width or
     *               height leaves that dimension unconstrained. {0, 0}: a square of
     *               key.size * key.scale pixels.
     * @param device DRM device the image is for. nullptr: Ream's main device.
     * @param shadow Draws the icon over a drop shadow (see ABShadow): the image is still @p box,
     *               the icon fitted in it minus the shadow's padding. nullptr: no shadow.
     * @param roundSize Rounds the size up to a standard one (see RoundIconPixels()) so apps asking
     *               for close sizes share one image: @p box is scaled until its largest side is
     *               one, and key.size and the shadow's padding with it. The image can then be
     *               larger than @p box, it's meant to be drawn fitted in a frame. false: exactly
     *               @p box.
     * @return nullptr if no icon is found or it can't be loaded.
     */
    std::shared_ptr<RImage> icon(const ABIconKey &key, SkISize box = {0, 0}, RDevice *device = nullptr,
                                 const ABShadow *shadow = nullptr, bool roundSize = false) noexcept;

    /**
     * @brief The standard icon size icon() rounds @p pixels up to.
     *
     * 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512 and then multiples of 256. 0 or less: 0.
     */
    static Int32 RoundIconPixels(Int32 pixels) noexcept;

    /**
     * @brief For AKImageFrame::setImageProvider(): @p key at the size it's drawn at.
     *
     * For each pixel size and scale, looks up the icon with size = ceil(pixelSize / scale) and that
     * scale (the theme may have artwork made for it) and fits it in a pixelSize square.
     *
     * With a @p shadow, the image is the pixelSize square with the icon and its shadow: the icon is
     * smaller, the shadow's padding is ABShadow::PaddingFor(pixelSize, shadow->radius) (the
     * @ref ABShadow::padding given is ignored). The frame should then extend past the icon's area
     * by @ref ABShadow::radius times the icon size on each side.
     *
     * @param roundSize Rounds pixelSize up first (see icon()), so the image may be larger than the
     *                  frame asked for. false: exactly pixelSize.
     */
    static ImageProvider IconProvider(const ABIconKey &key, RDevice *device = nullptr,
                                      std::optional<ABShadow> shadow = std::nullopt, bool roundSize = false) noexcept;

    /**
     * @name App icons
     *
     * The icon of an app as the desktop shows it, the same everywhere (the dock, the window
     * switcher, Launchpad...): see ABIconKey::App().
     */
    ///@{

    /**
     * @brief The icon of the app @p appId (a desktop entry id or a window's app id), fitted in a
     *        square of @p pixels.
     *
     * icon() of ABIconKey::App(), its nominal size @p pixels. Never a missing icon unless no
     * generic app icon is installed either.
     */
    std::shared_ptr<RImage> appIcon(const std::string &appId, Int32 pixels, RDevice *device = nullptr,
                                    const ABShadow *shadow = nullptr, bool roundSize = false) noexcept;

    /// For AKImageFrame::setImageProvider(): the icon of the app @p appId at the size it's drawn at (see IconProvider()).
    static ImageProvider AppIconProvider(const std::string &appId, RDevice *device = nullptr,
                                         std::optional<ABShadow> shadow = std::nullopt, bool roundSize = false) noexcept;

    /**
     * @brief Its entry changed (e.g. the user picked another icon): appIcon() and icon() of keys
     *        with this @ref ABIconKey::appId look it up again.
     *
     * Images already handed out stay as they are. Lookups in this process notice edits of the
     * user's entries by themselves (see XDGKit::desktopEntry()); with the service, its answers
     * for the app are cached here until this is called.
     */
    void forgetAppIcon(const std::string &appId) noexcept;

    ///@}

    /**
     * @brief Draws a generated asset (see ABGenerators), e.g. Kay's theme assets.
     *
     * In ABMode::Auto, generators the service doesn't have (e.g. a service from an older version)
     * are drawn in-process.
     *
     * @param device DRM device the image is for. nullptr: Ream's main device.
     * @return nullptr if the generator is unknown or its parameters are invalid.
     */
    std::shared_ptr<RImage> generate(const ABGenKey &key, RDevice *device = nullptr) noexcept;

    /**
     * @brief A picture (e.g. the desktop's wallpaper) decoded for an area of the screen.
     *
     * Everything showing the same picture for the same area (the desktop, the lock screen,
     * Launchpad…) gets the same image. With ABPicture::Fit::Cover it covers the area, uncropped (the
     * caller crops it), decoded no larger than the picture is (SVGs are drawn at the area's size).
     * Edited files (another mtime or size) are new pictures.
     *
     * @param area   In pixels.
     * @param device DRM device the image is for. nullptr: Ream's main device.
     * @return nullptr if it can't be read.
     */
    std::shared_ptr<RImage> picture(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit, RDevice *device = nullptr) noexcept;

    /**
     * @brief Loads an image file (SVG or any raster format Skia decodes).
     *
     * @param box    Fits the image in this box (keeping its aspect ratio), in pixels. A 0 width
     *               or height leaves that dimension unconstrained; {0, 0} uses the file's size.
     * @param device DRM device the image is for. nullptr: Ream's main device.
     * @param shadow Draws the image over a drop shadow (see ABShadow, icon()). nullptr: none.
     * @return nullptr on failure.
     */
    std::shared_ptr<RImage> image(const std::filesystem::path &path, SkISize box = {0, 0}, RDevice *device = nullptr,
                                  const ABShadow *shadow = nullptr) noexcept;

    /**
     * @name Images at other sizes
     *
     * Apps usually look an icon up once and pass the image around, but draw it at several sizes:
     * the ABCore remembers where each image it gave comes from, so it can be drawn again, sharp, at
     * any of them.
     */
    ///@{

    /**
     * @brief @p image (from icon() or image()) again, fitted in a square of @p pixels.
     *
     * Rendered from the same file, whatever the size: other sizes of a theme may be different
     * artwork (e.g. padded for panels).
     *
     * @param roundSize For icons, rounds @p pixels up as icon() does. Other images are always
     *                  exactly @p pixels.
     * @return @p image itself if it isn't from here (e.g. a thumbnail) or it can't be loaded again.
     */
    std::shared_ptr<RImage> sized(const std::shared_ptr<RImage> &image, Int32 pixels, bool roundSize = false) noexcept;

    /// For AKImageFrame::setImageProvider(): @p image at the size it's drawn at, see sized() (nullptr for nullptr).
    static ImageProvider SizedProvider(std::shared_ptr<RImage> image, bool roundSize = false) noexcept;

    /**
     * @brief @p image, fitted in a square of @p pixels minus the padding of @p shadow, over it.
     *
     * Images from here are drawn again from their file, see sized(). Others (e.g. thumbnails) are
     * drawn in this process and kept while they're alive, for each size and shadow.
     */
    std::shared_ptr<RImage> shadowed(const std::shared_ptr<RImage> &image, Int32 pixels, const ABShadow &shadow) noexcept;

    /**
     * @brief Like shadowed(), but always drawn from @p image itself by the GPU: it never reads a
     *        file or waits for the service (e.g. for what must be shown right away).
     *
     * As sharp as @p image allows.
     */
    std::shared_ptr<RImage> drawShadowed(const std::shared_ptr<RImage> &image, Int32 pixels, const ABShadow &shadow) noexcept;

    ///@}

    /**
     * @name Loading in the background
     *
     * Like the methods without Async, but the work is done in a single background thread (started
     * when needed, it ends after a while unused): the calls never wait for files, decoding or the
     * service. What's asked for last is loaded first.
     *
     * They return a request. If the image is cached its image() is there already, else the callback
     * gets it later, from the event loop. Destroying the request cancels it:
     *
     * @code
     * m_request = ab->iconAsync(key, { 64, 64 }, [this](std::shared_ptr<RImage> image, ABError) { show(image); });
     *
     * if (m_request->image()) // Cached
     *     show(m_request->image());
     * @endcode
     *
     * The images are the same ones (and in the same cache) the other methods return. The callback
     * may be empty, e.g. to have an image ready for later. The result is never nullptr.
     */
    ///@{

    /// Bigger files get no thumbnail (see thumbnailAsync()).
    static constexpr UInt64 MaxThumbnailFileSize { 64 * 1024 * 1024 };

    /// See icon().
    std::shared_ptr<ABRequest> iconAsync(const ABIconKey &key, SkISize box, ABRequest::Callback callback, RDevice *device = nullptr,
                                         const ABShadow *shadow = nullptr, bool roundSize = false) noexcept;

    /// See appIcon().
    std::shared_ptr<ABRequest> appIconAsync(const std::string &appId, Int32 pixels, ABRequest::Callback callback, RDevice *device = nullptr,
                                            const ABShadow *shadow = nullptr, bool roundSize = false) noexcept;

    /// See generate().
    std::shared_ptr<ABRequest> generateAsync(const ABGenKey &key, ABRequest::Callback callback, RDevice *device = nullptr) noexcept;

    /**
     * @brief See picture().
     *
     * If it's cached, whether the file changed is checked in the background: only then the callback
     * is called, with the new image.
     */
    std::shared_ptr<ABRequest> pictureAsync(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit,
                                            ABRequest::Callback callback, RDevice *device = nullptr) noexcept;

    /// See image().
    std::shared_ptr<ABRequest> imageAsync(const std::filesystem::path &path, SkISize box, ABRequest::Callback callback,
                                          RDevice *device = nullptr, const ABShadow *shadow = nullptr) noexcept;

    /**
     * @brief A picture file (any raster format Skia decodes, upright) fitted in a square of
     *        @p maxSize pixels, never enlarged.
     *
     * Always decoded in this process: they're the app's own, and decoding a large photo in the
     * service would keep every other app waiting. Changes of the file are noticed as in
     * pictureAsync(). Files over @ref MaxThumbnailFileSize fail.
     *
     * shadowedAsync() draws its shadow in the background too.
     */
    std::shared_ptr<ABRequest> thumbnailAsync(const std::filesystem::path &path, Int32 maxSize, ABRequest::Callback callback,
                                              RDevice *device = nullptr) noexcept;

    /// See sized().
    std::shared_ptr<ABRequest> sizedAsync(const std::shared_ptr<RImage> &image, Int32 pixels, ABRequest::Callback callback, bool roundSize = false) noexcept;

    /// See shadowed(). Images from elsewhere (not from ABCore) are drawn right away, by the GPU.
    std::shared_ptr<ABRequest> shadowedAsync(const std::shared_ptr<RImage> &image, Int32 pixels, const ABShadow &shadow, ABRequest::Callback callback) noexcept;

    /**
     * @brief Same signature as AKImageFrame::AsyncImageProvider: calls @p done with the image for a
     *        pixel size and screen scale, right away if it's cached, later otherwise. Destroying
     *        what it returns cancels it.
     */
    using AsyncImageProvider = std::function<std::shared_ptr<void>(Int32 pixelSize, Int32 scale, std::function<void(std::shared_ptr<RImage>)> done)>;

    /// For AKImageFrame::setAsyncImageProvider(), see IconProvider().
    static AsyncImageProvider AsyncIconProvider(const ABIconKey &key, RDevice *device = nullptr,
                                                std::optional<ABShadow> shadow = std::nullopt, bool roundSize = false) noexcept;

    /// For AKImageFrame::setAsyncImageProvider(), see AppIconProvider().
    static AsyncImageProvider AsyncAppIconProvider(const std::string &appId, RDevice *device = nullptr,
                                                   std::optional<ABShadow> shadow = std::nullopt, bool roundSize = false) noexcept;

    /// For AKImageFrame::setAsyncImageProvider(), see SizedProvider() (nullptr for nullptr).
    static AsyncImageProvider AsyncSizedProvider(std::shared_ptr<RImage> image, bool roundSize = false) noexcept;

    ///@}

    /**
     * @brief The XDGKit used for local icon lookups (created on first use if none was set).
     *
     * Not used while remote() (the service looks icons up), nor by the async methods (their thread
     * has its own).
     */
    std::shared_ptr<XDGKit> xdgKit() noexcept;

    /// Shares the app's XDGKit for local lookups.
    void setXDGKit(std::shared_ptr<XDGKit> kit) noexcept { m_xdgKit = kit; }

    /// How long released images are kept (ms). Initially $CZ_ASSET_BROKER_GRACE_MS or 3000.
    UInt32 gracePeriod() const noexcept { return m_gracePeriodMs; }
    void setGracePeriod(UInt32 ms) noexcept { m_gracePeriodMs = ms; }

    /// Number of images cached (alive or within the grace period).
    size_t cachedImages() const noexcept { return m_images.size(); }

private:
    friend class ABIconPluginManager; // Its images share the cache
    friend class ABAsync;             // So do these
    friend class ABRequest;

    struct Entry
    {
        std::weak_ptr<RImage> handed;       // What users hold (released → onReleased())
        std::shared_ptr<RImage> backing;    // The actual image, also kept during the grace period
        std::shared_ptr<void> keepAlive;    // SVG document / service reference
        UInt64 idleSince {};                // When the last handed copy was released (0: in use)
    };

    ABCore(ABMode mode) noexcept;
    bool canImportDMA() const noexcept;
    bool tryConnect() noexcept;
    bool shouldFallBack() const noexcept;
    std::shared_ptr<RImage> cached(const std::string &key) noexcept;
    std::shared_ptr<RImage> store(const std::string &key, std::shared_ptr<RImage> image, std::shared_ptr<void> keepAlive) noexcept;
    std::shared_ptr<RImage> handOut(const std::string &key, Entry &entry) noexcept;

    // Where an image comes from (to load it at other sizes)
    struct Source
    {
        ABIconKey icon;             // An icon looked up
        std::filesystem::path path; // Otherwise, the file
        RDevice *device { nullptr };
        Int32 thumbnail { 0 };      // The size asked for if it's one (see thumbnailAsync()), 0 otherwise
        std::string version {};     // Of the thumbnail's file
    };

    static constexpr UInt64 ReconnectInterval { 2000 };
    static constexpr UInt64 StuckInterval { 30000 }; // If it didn't answer in time

    // Keys in m_images
    std::string iconCacheKey(const ABIconKey &key, SkISize box, RDevice *device, const ABShadow *shadow) const noexcept;
    static std::string FileCacheKey(const std::filesystem::path &path, SkISize box, RDevice *device, const ABShadow *shadow) noexcept;
    static std::string GenCacheKey(const ABGenKey &key, RDevice *device) noexcept;

    // The generator key of a picture(), nullopt if it can't be opened
    static std::optional<ABGenKey> PictureKey(const std::filesystem::path &path, SkISize area, ABPicture::Fit fit) noexcept;

    ABAsync &async() noexcept;

    // An image from elsewhere over its shadow
    struct Shadowed
    {
        std::weak_ptr<RImage> source;
        Int32 pixels { 0 };
        ABShadow shadow;
        std::shared_ptr<RImage> image;
    };

    std::shared_ptr<RImage> findIcon(const ABIconKey &key, SkISize box, RDevice *device, const ABShadow *shadow) noexcept;
    std::shared_ptr<RImage> load(const Source &source, SkISize box, const ABShadow *shadow, bool roundSize = false) noexcept;
    const Source *sourceOf(const RImage *image) const noexcept;
    void onReleased(const std::string &key) noexcept;
    void prune() noexcept;

    ABMode m_mode;
    std::shared_ptr<ABLocalBackend> m_local;
    std::shared_ptr<ABRemoteBackend> m_remote;
    UInt64 m_nextConnectAttempt {};
    std::shared_ptr<XDGKit> m_xdgKit;
    std::unordered_map<std::string, Entry> m_images;
    std::unordered_map<const RImage*, Source> m_sources; // Of the images in m_images
    std::vector<Shadowed> m_shadowed;
    std::unique_ptr<CZTimer> m_pruneTimer;
    UInt32 m_gracePeriodMs;
    std::unordered_map<std::string, UInt32> m_appIconGenerations; // forgetAppIcon() calls by app id. From here on, last: inline accessors keep their offsets
    std::unique_ptr<ABAsync> m_async; // Made by the first async call
};

#endif // CZ_ABCORE_H
