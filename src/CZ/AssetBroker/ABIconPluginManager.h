#ifndef CZ_ABICONPLUGINMANAGER_H
#define CZ_ABICONPLUGINMANAGER_H

#include <CZ/AssetBroker/ABCore.h>
#include <CZ/Core/CZSignal.h>
#include <CZ/Core/CZColorScheme.h>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace CZ { struct ABIconPluginHost; struct ABIconPluginHostFuncs; struct ABIconPlugin; class CZEventSource; }

/**
 * @brief Icons drawn by the apps themselves (e.g. Calendar's, showing today's date), from plugins
 *        (see ABIconPlugin.h) installed in Dirs(), each named after its app's desktop entry id:
 *        `<app-id>.so`.
 *
 * Optional, and independent of ABCore's lookups: an app that shows these icons (e.g. a dock) asks
 * here first and, if there's none (icon() returns nullptr), uses ABCore's icon (e.g.
 * ABCore::appIcon()). Whether the user picked another icon for the app is the app's call.
 *
 * A singleton shared by every consumer of the process (GetOrMake()), alive while any of them holds
 * it: keep the shared pointer for as long as plugin icons are shown. It holds the ABCore (it
 * requires one), whose image cache it shares.
 *
 * Once made, it lists Dirs() and watches them (inotify): has() is a set lookup, nothing is loaded.
 * A plugin is loaded the first time its icon is asked for, and its code is never unloaded while
 * the process runs: a plugin replaced while loaded is used again after a restart. If the manager
 * is destroyed (or the plugin removed) its state is destroyed, and made again if needed later.
 *
 * Local only: icons are drawn in this process, they aren't shared through the service.
 * Not thread-safe: use it from the CZCore's thread.
 *
 * @ingroup AssetBroker
 */
class CZ::ABIconPluginManager final
{
public:
    /// Transparent hash of the app ids (has() takes string views).
    struct StringHash
    {
        using is_transparent = void;
        size_t operator()(std::string_view str) const noexcept { return std::hash<std::string_view>{}(str); }
    };

    /// A set of app ids.
    using AppIdSet = std::unordered_set<std::string, StringHash, std::equal_to<>>;

    /**
     * @brief Returns the instance, making it if it doesn't exist.
     *
     * @return nullptr if there's no ABCore yet (make it first, see ABCore::GetOrMake()) or the
     *         folders can't be watched.
     */
    static std::shared_ptr<ABIconPluginManager> GetOrMake() noexcept;

    /// The instance, nullptr if none was made (or every consumer released it).
    static std::shared_ptr<ABIconPluginManager> Get() noexcept;

    /// Destroys the state of every plugin and stops watching the folders.
    ~ABIconPluginManager() noexcept;

    /**
     * @brief Where plugins are looked for, in order: the folders of $CZ_ASSET_BROKER_ICON_PLUGIN_PATH
     *        (separated by ':'), then `<libdir>/cz-asset-broker/icon-plugins` of this library's
     *        prefix, /usr/local and /usr.
     *
     * The first file of an app id wins.
     */
    static const std::vector<std::filesystem::path> &Dirs() noexcept;

    /// The ABCore it uses (its devices and image cache).
    const std::shared_ptr<ABCore> &core() const noexcept { return m_core; }

    /// Whether the app with desktop entry id @p appId has a plugin (loaded or not). A set lookup.
    bool has(std::string_view appId) const noexcept { return m_appIds.contains(appId); }

    /// The app ids with a plugin.
    const AppIdSet &appIds() const noexcept { return m_appIds; }

    /**
     * @brief The icon of @p appId drawn by its plugin: @p pixels wide and tall, for a screen of
     *        @p scale (the plugin draws in logical units: @p pixels / @p scale).
     *
     * Loads the plugin on the first call. Cached by app id, size, scale, color scheme and device
     * (and shared with the other consumers) until the plugin reports a change (onIconChanged).
     *
     * @param device DRM device the image is for. nullptr: Ream's main device.
     * @return nullptr if the app has no plugin, it can't be loaded (logged, tried again once its
     *         file changes) or it couldn't draw: use ABCore's icon instead.
     */
    std::shared_ptr<RImage> icon(const std::string &appId, Int32 pixels, SkScalar scale = 1.f,
                                 CZColorScheme scheme = CZColorScheme::Light, RDevice *device = nullptr) noexcept;

    /**
     * @brief For AKImageFrame::setImageProvider(): icon() at the size and scale it's drawn at.
     *
     * Gives nullptr while there's no manager or no icon: check has() first.
     */
    static ABCore::ImageProvider Provider(const std::string &appId, CZColorScheme scheme = CZColorScheme::Light) noexcept;

    /// A plugin was installed (the app id): has() is true now, ask for the app's icon here again.
    CZSignal<const std::string &> onPluginAdded;

    /// A plugin was removed (the app id): has() is false now, show the app's icon from ABCore.
    CZSignal<const std::string &> onPluginRemoved;

    /**
     * @brief A plugin reported that its icon changed (the app id): ask for it again.
     *
     * Emitted at most once per app per event loop iteration, however many times the plugin
     * reported it meanwhile.
     */
    CZSignal<const std::string &> onIconChanged;

private:
    struct Plugin;
    struct Stamp
    {
        UInt64 dev {}, ino {};
        Int64 mtime {}, size {};
        bool operator==(const Stamp &) const noexcept = default;
    };

    static Stamp StampOf(const std::filesystem::path &path) noexcept;
    static bool ValidAppId(std::string_view appId) noexcept;
    static const char *HostAppId(ABIconPluginHost *host) noexcept;
    static void HostChanged(ABIconPluginHost *host) noexcept;
    static const ABIconPluginHostFuncs HostFuncs; // What plugins get (see ABIconPluginHostFuncs)

    ABIconPluginManager(std::shared_ptr<ABCore> core) noexcept;
    bool watch() noexcept;
    void addWatches() noexcept;
    void rescan() noexcept;
    bool load(Plugin &plugin) noexcept;
    void unload(Plugin &plugin) noexcept;
    void iconChanged(const std::string &appId) noexcept;

    std::weak_ptr<ABIconPluginManager> m_self;
    std::shared_ptr<ABCore> m_core;
    std::unordered_map<std::string, Plugin, StringHash, std::equal_to<>> m_plugins;
    AppIdSet m_appIds;
    std::shared_ptr<CZEventSource> m_inotify;
    std::unordered_map<int, std::filesystem::path> m_watches; // Watch descriptor → folder
    AppIdSet m_pendingChanges;                                 // onIconChanged on the next iteration
    bool m_flushScheduled { false };
};

#endif // CZ_ABICONPLUGINMANAGER_H
