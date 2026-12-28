#include <CZ/AssetBroker/ABIconPluginManager.h>
#include <CZ/AssetBroker/ABIconPlugin.h>
#include <CZ/AssetBroker/ABLog.h>
#include <CZ/Ream/RCore.h>
#include <CZ/Ream/RDevice.h>
#include <CZ/Ream/RImage.h>
#include <CZ/Ream/RSurface.h>
#include <CZ/Ream/RPass.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/Core/CZEventSource.h>
#include <CZ/Core/CZTimer.h>
#include <drm_fourcc.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <format>

using namespace CZ;
namespace fs = std::filesystem;

#ifndef AB_ICON_PLUGIN_DIR
#define AB_ICON_PLUGIN_DIR ""
#endif

#ifndef AB_LIBDIR
#define AB_LIBDIR ""
#endif

static std::weak_ptr<ABIconPluginManager> s_manager;

// One per plugin state made (see load()). Never freed: a plugin calling its host after destroy()
// (it shouldn't) finds it dead, not freed memory
struct CZ::ABIconPluginHost
{
    std::weak_ptr<ABIconPluginManager> manager;
    std::string appId;
    bool alive { true };
};

struct ABIconPluginManager::Plugin
{
    std::string appId;
    fs::path path;                          // Where it's installed (the first folder wins)

    // Loaded (see load())
    const ABIconPlugin *iface { nullptr };
    void *state { nullptr };
    ABIconPluginHost *host { nullptr };
    Stamp loadedStamp;                      // Of the file loaded: a newer one is used after a restart
    fs::path loadedPath;
    bool replacedLogged { false };

    // Failed to load: tried again once the file changes
    bool failed { false };
    Stamp failedStamp;

    UInt32 generation { 0 };                // Incremented by changed(): another cache key
};

const ABIconPluginHostFuncs ABIconPluginManager::HostFuncs
{
    .abi = AB_ICON_PLUGIN_ABI,
    .appId = &ABIconPluginManager::HostAppId,
    .changed = &ABIconPluginManager::HostChanged
};

const char *ABIconPluginManager::HostAppId(ABIconPluginHost *host) noexcept
{
    return host ? host->appId.c_str() : "";
}

void ABIconPluginManager::HostChanged(ABIconPluginHost *host) noexcept
{
    // Only its own app (the host knows which), and not once its state was destroyed
    if (!host || !host->alive)
        return;

    if (auto manager { host->manager.lock() })
        manager->iconChanged(host->appId);
}

/* ------------------------------------------ Singleton ----------------------------------------- */

std::shared_ptr<ABIconPluginManager> ABIconPluginManager::GetOrMake() noexcept
{
    if (auto manager { s_manager.lock() })
        return manager;

    auto core { ABCore::Get() };

    if (!core)
    {
        ABLog(CZError, CZLN, "Make an ABCore first");
        return {};
    }

    auto manager { std::shared_ptr<ABIconPluginManager>(new ABIconPluginManager(core)) };
    manager->m_self = manager;

    if (!manager->watch())
        return {};

    manager->rescan();
    s_manager = manager;
    ABLog(CZInfo, CZLN, "{} icon plugins found", manager->m_appIds.size());
    return manager;
}

std::shared_ptr<ABIconPluginManager> ABIconPluginManager::Get() noexcept
{
    return s_manager.lock();
}

ABIconPluginManager::ABIconPluginManager(std::shared_ptr<ABCore> core) noexcept : m_core(std::move(core)) {}

ABIconPluginManager::~ABIconPluginManager() noexcept
{
    m_inotify.reset();

    for (auto &[appId, plugin] : m_plugins)
        unload(plugin);
}

/* ------------------------------------------ Folders ------------------------------------------- */

const std::vector<fs::path> &ABIconPluginManager::Dirs() noexcept
{
    static const std::vector<fs::path> dirs { []{
        std::vector<fs::path> list;
        const auto add { [&list](const fs::path &dir){
            if (dir.is_absolute() && std::find(list.begin(), list.end(), dir.lexically_normal()) == list.end())
                list.emplace_back(dir.lexically_normal());
        }};

        if (const char *env { getenv("CZ_ASSET_BROKER_ICON_PLUGIN_PATH") })
        {
            std::string_view paths { env };

            while (!paths.empty())
            {
                const size_t colon { paths.find(':') };
                add(fs::path(paths.substr(0, colon)));
                paths = colon == std::string_view::npos ? std::string_view {} : paths.substr(colon + 1);
            }
        }

        add(AB_ICON_PLUGIN_DIR);

        // The same libdir in the usual prefixes (e.g. a package's plugin for a build in /usr/local)
        if (const fs::path libdir { AB_LIBDIR }; !libdir.empty() && libdir.is_relative())
            for (const char *prefix : { "/usr/local", "/usr" })
                add(fs::path(prefix) / libdir / "cz-asset-broker/icon-plugins");

        return list;
    }() };

    return dirs;
}

bool ABIconPluginManager::ValidAppId(std::string_view appId) noexcept
{
    // A desktop entry id: e.g. org.cuarzo.Calendar
    if (appId.empty() || appId.size() > 255 || appId.front() == '.' || appId.front() == '-')
        return false;

    for (char c : appId)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;

    return true;
}

ABIconPluginManager::Stamp ABIconPluginManager::StampOf(const fs::path &path) noexcept
{
    struct stat st {};

    if (stat(path.c_str(), &st) != 0)
        return {};

    return { UInt64(st.st_dev), UInt64(st.st_ino), Int64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec, Int64(st.st_size) };
}

bool ABIconPluginManager::watch() noexcept
{
    const int fd { inotify_init1(IN_NONBLOCK | IN_CLOEXEC) };

    if (fd < 0)
    {
        ABLog(CZError, CZLN, "inotify_init1() failed: {}", strerror(errno));
        return false;
    }

    // Owned: closed with the source (see CZEventSource)
    m_inotify = CZEventSource::Make(fd, EPOLLIN, CZOwn::Own, [this](int fd, UInt32, CZEventSource*){
        alignas(inotify_event) char buffer[4096];
        bool any { false };

        while (true)
        {
            const ssize_t n { read(fd, buffer, sizeof(buffer)) };

            if (n <= 0)
                break;

            // Removing a watch queues an IN_IGNORED: it isn't a change (taken as one, it would remove and add them
            // again, forever). A folder that's gone is told by other events too
            for (ssize_t i = 0; i < n;)
            {
                const auto *event { reinterpret_cast<const inotify_event*>(buffer + i) };
                any |= (event->mask & IN_IGNORED) == 0;
                i += ssize_t(sizeof(inotify_event) + event->len);
            }
        }

        if (!any)
            return;

        // Folders made or removed meanwhile
        updateWatches();
        rescan();
    });

    if (!m_inotify)
    {
        ABLog(CZError, CZLN, "Failed to watch the icon plugin folders");
        return false;
    }

    updateWatches();
    return true;
}

void ABIconPluginManager::updateWatches() noexcept
{
    std::unordered_set<int> watches;

    for (const auto &dir : Dirs())
    {
        // The folder, else the closest one above it that exists (to notice it being made)
        fs::path target { dir };
        UInt32 mask { IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR };
        std::error_code ec;

        while (!fs::is_directory(target, ec) && target.has_parent_path() && target != target.parent_path())
        {
            target = target.parent_path();
            mask = IN_CREATE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;
        }

        // The same one if it's already watched. IN_MASK_ADD: it may also be the closest one above another
        const int wd { inotify_add_watch(m_inotify->fd(), target.c_str(), mask | IN_MASK_ADD) };

        if (wd >= 0)
            watches.insert(wd);
    }

    // Only the ones not needed anymore (if the folder is gone, it's already removed: that fails)
    for (int wd : m_watches)
        if (!watches.contains(wd))
            inotify_rm_watch(m_inotify->fd(), wd);

    m_watches = std::move(watches);
}

/* ------------------------------------------ Plugins ------------------------------------------- */

void ABIconPluginManager::rescan() noexcept
{
    // The first file of each app id
    std::unordered_map<std::string, fs::path> found;

    for (const auto &dir : Dirs())
    {
        std::error_code ec;

        for (const auto &file : fs::directory_iterator(dir, ec))
        {
            const fs::path &path { file.path() };

            if (path.extension() != ".so" || !file.is_regular_file(ec)) // Links to files too
                continue;

            const std::string appId { path.stem().string() };

            if (ValidAppId(appId))
                found.try_emplace(appId, path);
        }
    }

    std::vector<std::string> removed, added;

    for (auto it = m_plugins.begin(); it != m_plugins.end();)
    {
        if (found.contains(it->first))
        {
            it++;
            continue;
        }

        unload(it->second);
        m_appIds.erase(it->first);
        removed.emplace_back(it->first);
        it = m_plugins.erase(it);
    }

    for (auto &[appId, path] : found)
    {
        auto it { m_plugins.find(appId) };

        if (it == m_plugins.end())
        {
            Plugin plugin;
            plugin.appId = appId;
            plugin.path = path;
            m_plugins.emplace(appId, std::move(plugin));
            m_appIds.insert(appId);
            added.emplace_back(appId);
            continue;
        }

        Plugin &plugin { it->second };
        plugin.path = path;

        // Failed: tried again if the file changed (e.g. an update)
        if (plugin.failed && StampOf(path) != plugin.failedStamp)
            plugin.failed = false;

        // Loaded code can't be replaced: the new file is used after a restart
        if (plugin.state && !plugin.replacedLogged && (path != plugin.loadedPath || StampOf(path) != plugin.loadedStamp))
        {
            plugin.replacedLogged = true;
            ABLog(CZInfo, CZLN, "Icon plugin {} replaced: the new one is used once the app is restarted", appId);
        }
    }

    for (const auto &appId : removed)
    {
        ABLog(CZInfo, CZLN, "Icon plugin removed: {}", appId);
        onPluginRemoved.notify(appId);
    }

    for (const auto &appId : added)
    {
        ABLog(CZInfo, CZLN, "Icon plugin added: {}", appId);
        onPluginAdded.notify(appId);
    }
}

bool ABIconPluginManager::load(Plugin &plugin) noexcept
{
    if (plugin.state)
        return true;

    if (plugin.failed)
        return false;

    const auto fail { [&plugin](const std::string &why){
        ABLog(CZError, CZLN, "Icon plugin {} not loaded: {}", plugin.path.c_str(), why);
        plugin.failed = true;
        plugin.failedStamp = StampOf(plugin.path);
        return false;
    }};

    // Never unloaded (dlclose()): its code may still be referenced (e.g. its static destructors)
    dlerror();
    void *handle { dlopen(plugin.path.c_str(), RTLD_NOW | RTLD_LOCAL) };

    if (!handle)
    {
        const char *error { dlerror() };
        return fail(error ? error : "dlopen() failed");
    }

    using Entry = const ABIconPlugin *(*)();
    const auto entry { reinterpret_cast<Entry>(dlsym(handle, "cz_ab_icon_plugin")) };

    if (!entry)
        return fail("no cz_ab_icon_plugin() symbol");

    const ABIconPlugin *iface { entry() };

    if (!iface || !iface->create || !iface->destroy || !iface->draw)
        return fail("cz_ab_icon_plugin() gave an incomplete ABIconPlugin");

    if (iface->abi != AB_ICON_PLUGIN_ABI)
        return fail(std::format("built for the icon plugin ABI {}, this is {} (rebuild it)", iface->abi, AB_ICON_PLUGIN_ABI));

    auto *host { new ABIconPluginHost { m_self, plugin.appId, true } };
    void *state { iface->create(host, &HostFuncs) };

    if (!state)
    {
        host->alive = false;
        return fail("its create() failed");
    }

    plugin.iface = iface;
    plugin.state = state;
    plugin.host = host;
    plugin.loadedPath = plugin.path;
    plugin.loadedStamp = StampOf(plugin.path);
    plugin.replacedLogged = false;
    ABLog(CZDebug, CZLN, "Icon plugin loaded: {}", plugin.path.c_str());
    return true;
}

void ABIconPluginManager::unload(Plugin &plugin) noexcept
{
    if (!plugin.state)
        return;

    plugin.host->alive = false;
    plugin.iface->destroy(plugin.state);
    plugin.state = nullptr;
    plugin.iface = nullptr;
    plugin.host = nullptr;
    plugin.generation++; // Drawn again if made again
}

void ABIconPluginManager::iconChanged(const std::string &appId) noexcept
{
    auto it { m_plugins.find(appId) };

    if (it == m_plugins.end())
        return;

    it->second.generation++;
    m_pendingChanges.insert(appId);

    if (m_flushScheduled)
        return;

    // Once per app per event loop iteration
    m_flushScheduled = true;
    CZTimer::OneShot(0, [weak = m_self](CZTimer*){
        auto manager { weak.lock() };

        if (!manager)
            return;

        manager->m_flushScheduled = false;
        AppIdSet changes;
        changes.swap(manager->m_pendingChanges);

        for (const auto &appId : changes)
            if (manager->has(appId))
                manager->onIconChanged.notify(appId);
    });
}

/* ------------------------------------------- Icons -------------------------------------------- */

std::shared_ptr<RImage> ABIconPluginManager::icon(const std::string &appId, Int32 pixels, SkScalar scale,
                                                  CZColorScheme scheme, RDevice *device) noexcept
{
    auto it { m_plugins.find(appId) };

    if (it == m_plugins.end() || pixels <= 0 || !(scale > 0.f))
        return {};

    auto ream { RCore::Get() };

    if (!ream)
        return {};

    if (!device)
        device = ream->mainDevice();

    Plugin &plugin { it->second };

    if (!load(plugin))
        return {};

    const bool dark { scheme == CZColorScheme::Dark };
    const std::string cacheKey { std::format("iconplugin:{}:{}:{}:{}:{:.4f}:{}", device->id(), appId, plugin.generation, pixels, scale, dark) };

    if (auto image { m_core->cached(cacheKey) })
        return image;

    // A transparent image of the size asked for, its logical size the viewport (see ABIconPlugin::draw())
    RImageConstraints cons {};
    cons.allocator = device;
    cons.caps[device] = RImageCap_Dst | RImageCap_Src | RImageCap_SkImage | RImageCap_SkSurface;
    auto image { RImage::Make(SkISize::Make(pixels, pixels), { DRM_FORMAT_ABGR8888, { DRM_FORMAT_MOD_INVALID } }, &cons) };
    auto surface { image ? RSurface::WrapImage(image) : nullptr };

    if (!surface)
    {
        ABLog(CZError, CZLN, "Failed to make a {}x{} image for the icon plugin {}", pixels, pixels, appId);
        return {};
    }

    RSurfaceGeometry geometry {};
    geometry.viewport = SkRect::MakeWH(SkScalar(pixels) / scale, SkScalar(pixels) / scale);
    geometry.dst = SkRect::MakeWH(pixels, pixels);
    surface->setGeometry(geometry);

    {
        auto pass { surface->beginPass(RPassCap_SkCanvas, device) };

        if (!pass || !pass->getCanvas())
            return {};

        pass->getCanvas()->clear(SK_ColorTRANSPARENT);
    }

    const ABIconPluginRequest request { .scale = float(scale), .dark = dark ? 1 : 0, .device = device };

    if (!plugin.iface->draw(plugin.state, surface.get(), &request))
    {
        ABLog(CZDebug, CZLN, "The icon plugin {} didn't draw its icon ({} px)", appId, pixels);
        return {};
    }

    // The image is the icon, the surface goes away
    surface.reset();
    return m_core->store(cacheKey, std::move(image), nullptr);
}

ABCore::ImageProvider ABIconPluginManager::Provider(const std::string &appId, CZColorScheme scheme) noexcept
{
    return [appId, scheme](Int32 pixelSize, Int32 scale) -> std::shared_ptr<RImage> {
        auto manager { Get() };
        return manager ? manager->icon(appId, std::max(1, pixelSize), SkScalar(std::max(1, scale)), scheme) : nullptr;
    };
}
