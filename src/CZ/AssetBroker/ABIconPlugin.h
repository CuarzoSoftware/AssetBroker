#ifndef CZ_ABICONPLUGIN_H
#define CZ_ABICONPLUGIN_H

#include <cstdint>
#include <new>

/**
 * @file ABIconPlugin.h
 * @brief What an icon plugin implements: an app drawing its own icon (see ABIconPluginManager).
 *
 * A plugin is a shared library named after its app's desktop entry id (`<app-id>.so`, e.g.
 * `org.cuarzo.Calendar.so`), installed in the `iconplugindir` of the cz-asset-broker pkg-config
 * file (`<libdir>/cz-asset-broker/icon-plugins`). It's loaded by the apps that show such icons
 * (e.g. the dock), in their process, the first time they ask for its icon, and draws it with Ream
 * (RSurface, RPass) and Skia.
 *
 * Its only exported symbol is cz_ab_icon_plugin(), returning an ABIconPlugin. Nothing else crosses
 * between the app and the plugin: plain structs and functions, checked with @ref AB_ICON_PLUGIN_ABI.
 * The C++ helper below (ABIconPluginBase and @ref CZ_AB_ICON_PLUGIN) writes that part:
 *
 * @code
 * #include <CZ/AssetBroker/ABIconPlugin.h>
 * #include <CZ/Ream/RSurface.h>
 * #include <CZ/Ream/RPass.h>
 * #include <CZ/skia/core/SkCanvas.h>
 *
 * class MyIcon final : public CZ::ABIconPluginBase
 * {
 * public:
 *     bool draw(CZ::RSurface &surface, const CZ::ABIconPluginRequest &request) override
 *     {
 *         auto pass { surface.beginPass(CZ::RPassCap_SkCanvas, request.device) };
 *
 *         if (!pass || !pass->getCanvas())
 *             return false;
 *
 *         const SkRect bounds { surface.geometry().viewport }; // Logical units
 *         // ... draw on pass->getCanvas()
 *         return true; // The pass ends here, before returning
 *     }
 * };
 *
 * CZ_AB_ICON_PLUGIN(MyIcon)
 * @endcode
 *
 * @ingroup AssetBroker
 */

/**
 * @brief Version of the interface between plugins and the ABIconPluginManager.
 *
 * Increased when this header, RSurface or RPass change incompatibly: a plugin built with another
 * one isn't loaded (rebuild it).
 */
#define AB_ICON_PLUGIN_ABI 1

namespace CZ
{
    class RSurface;
    class RDevice;

    /**
     * @brief Opaque: the manager's handle of one plugin.
     *
     * Its app id is the plugin file's name, never what the plugin says: a plugin can only report
     * changes of its own icon.
     */
    struct ABIconPluginHost;

    /**
     * @brief What the manager offers a plugin, valid from ABIconPlugin::create() until
     *        ABIconPlugin::destroy() returns.
     *
     * Call them from the app's thread (the one its icon is drawn on).
     */
    struct ABIconPluginHostFuncs
    {
        /// The manager's @ref AB_ICON_PLUGIN_ABI.
        uint32_t abi;

        /// The app id the plugin was loaded for (its file's name), valid while it's loaded.
        const char *(*appId)(ABIconPluginHost *host);

        /// Its icon looks different now (e.g. it's another day): the apps showing it ask for it again.
        void (*changed)(ABIconPluginHost *host);
    };

    /// One icon to draw (see ABIconPlugin::draw()).
    struct ABIconPluginRequest
    {
        /// The surface's scale: its geometry maps the logical size (the viewport) to the image.
        float scale;

        /// 1: the dark color scheme, 0: the light one.
        int32_t dark;

        /// The device the icon is for: begin every pass on it (`surface->beginPass(caps, device)`).
        RDevice *device;
    };

    /**
     * @brief What a plugin exports, through cz_ab_icon_plugin().
     *
     * The functions are called from the app's thread.
     */
    struct ABIconPlugin
    {
        /// The @ref AB_ICON_PLUGIN_ABI it was built with: it must match the manager's.
        uint32_t abi;

        /**
         * @brief Makes the plugin's state, when its icon is first asked for (and again if the
         *        manager is made again later).
         *
         * @param host  Its handle, for @p funcs.
         * @param funcs What the manager offers, valid until destroy() returns.
         * @return Its state, passed to draw() and destroy(). nullptr: it failed (not used).
         */
        void *(*create)(ABIconPluginHost *host, const ABIconPluginHostFuncs *funcs);

        /// Destroys the state made by create(): stop everything that could call @p funcs.
        void (*destroy)(void *plugin);

        /**
         * @brief Draws its icon on @p surface.
         *
         * The surface is transparent and already scaled: its viewport (`surface->geometry().viewport`)
         * is the logical size of the icon, square, mapped to the whole image. Begin the passes
         * needed on request->device, with the caps needed, and let them all end before returning:
         * that finishes the image. Don't keep the surface nor its image.
         *
         * @return false if it couldn't be drawn: the app shows its icon from the icon theme.
         */
        bool (*draw)(void *plugin, RSurface *surface, const ABIconPluginRequest *request);
    };

    /**
     * @brief Helper for plugins written in C++: subclass it and pass the class to
     *        @ref CZ_AB_ICON_PLUGIN.
     *
     * Built into the plugin (header only), not part of the interface with the manager.
     */
    class ABIconPluginBase
    {
    public:
        /// appId() and changed() can be called from here on (the constructor of subclasses too).
        ABIconPluginBase() noexcept : m_host(Pending().host), m_funcs(Pending().funcs) {}
        virtual ~ABIconPluginBase() = default;

        ABIconPluginBase(const ABIconPluginBase &) = delete;
        ABIconPluginBase &operator=(const ABIconPluginBase &) = delete;

        /// See ABIconPlugin::draw().
        virtual bool draw(RSurface &surface, const ABIconPluginRequest &request) = 0;

        /// The app id it was loaded for.
        const char *appId() const noexcept { return m_funcs->appId(m_host); }

        /// Its icon looks different now: the apps showing it ask for it again.
        void changed() const noexcept { m_funcs->changed(m_host); }

        /// @cond INTERNAL
        struct Init
        {
            ABIconPluginHost *host { nullptr };
            const ABIconPluginHostFuncs *funcs { nullptr };
        };

        // Handed to the constructor by CZ_AB_ICON_PLUGIN (each plugin has its own copy)
        static Init &Pending() noexcept
        {
            static thread_local Init init;
            return init;
        }
        /// @endcond

    private:
        ABIconPluginHost *m_host;
        const ABIconPluginHostFuncs *m_funcs;
    };
}

/**
 * @brief Exports @p Class, a subclass of CZ::ABIconPluginBase with a default constructor, as the
 *        plugin (writes cz_ab_icon_plugin()).
 *
 * Exceptions don't leave the plugin: one thrown by the constructor fails create(), one thrown
 * by draw() fails the drawing.
 */
#define CZ_AB_ICON_PLUGIN(Class)                                                                        \
    extern "C" __attribute__((visibility("default"))) const CZ::ABIconPlugin *cz_ab_icon_plugin(void)  \
    {                                                                                                   \
        static const CZ::ABIconPlugin plugin {                                                          \
            AB_ICON_PLUGIN_ABI,                                                                         \
            [](CZ::ABIconPluginHost *host, const CZ::ABIconPluginHostFuncs *funcs) -> void* {           \
                if (!host || !funcs || funcs->abi != AB_ICON_PLUGIN_ABI)                                \
                    return nullptr;                                                                     \
                CZ::ABIconPluginBase::Pending() = { host, funcs };                                      \
                CZ::ABIconPluginBase *state { nullptr };                                                \
                try { state = new (std::nothrow) Class(); } catch (...) { state = nullptr; }            \
                CZ::ABIconPluginBase::Pending() = {};                                                   \
                return state;                                                                           \
            },                                                                                          \
            [](void *state) {                                                                           \
                try { delete static_cast<CZ::ABIconPluginBase*>(state); } catch (...) {}                \
            },                                                                                          \
            [](void *state, CZ::RSurface *surface, const CZ::ABIconPluginRequest *request) -> bool {    \
                if (!state || !surface || !request)                                                     \
                    return false;                                                                       \
                try { return static_cast<CZ::ABIconPluginBase*>(state)->draw(*surface, *request); }     \
                catch (...) { return false; }                                                           \
            }                                                                                           \
        };                                                                                              \
        return &plugin;                                                                                 \
    }

#endif // CZ_ABICONPLUGIN_H
