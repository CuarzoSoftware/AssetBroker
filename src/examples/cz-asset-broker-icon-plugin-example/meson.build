# An icon plugin (see ABIconPlugin.h): a clock, for the app id org.cuarzo.IconPluginExample.
# Not installed: copy it to a folder of $CZ_ASSET_BROKER_ICON_PLUGIN_PATH to try it
shared_module(
    'org.cuarzo.IconPluginExample',
    sources : ['main.cpp'],
    dependencies : [cz_asset_broker_dep],
    gnu_symbol_visibility : 'hidden', # Only cz_ab_icon_plugin()
    name_prefix : '',
    install : false)
