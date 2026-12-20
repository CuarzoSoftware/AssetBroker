#include <CZ/AssetBroker/ABIconKey.h>

using namespace CZ;

const std::vector<std::string> &ABIconKey::DesktopThemes() noexcept
{
    static const std::vector<std::string> themes { "WhiteSur-light", "WhiteSur", "" };
    return themes;
}

ABIconKey ABIconKey::App(const std::string &appId, Int32 size, Int32 scale) noexcept
{
    ABIconKey key;
    key.appId = appId;

    // Its entry's Icon is tried first (see appId), then these
    if (!appId.empty())
        key.names.emplace_back(appId);

    key.names.emplace_back("application-default-icon");
    key.names.emplace_back("application-x-executable");
    key.size = size;
    key.scale = scale;
    key.themes = DesktopThemes();
    return key;
}
