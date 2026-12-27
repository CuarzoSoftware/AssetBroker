# AssetBroker

> This project is part of the [Cuarzo Framework](https://cuarzosoftware.github.io/CuarzoSoftware/). Follow the instructions there to build and install it.

Icon and image loading for Cuarzo apps. Assets are either generated in each app or, when the `cz-asset-broker` service is running, generated once by the service and shared with every app as DMA-bufs, so apps use the same GPU buffers.

## Library

```cpp
#include <CZ/AssetBroker/ABCore.h>

auto cz { CZ::CZCore::GetOrMake() };        // ABCore needs a CZCore...
// ... and an RCore (e.g. created by Marco)

auto ab { CZ::ABCore::GetOrMake() };        // ABMode::Auto by default

// The same parameters XDGIconThemeManager::findIcon() takes, plus the pixel box
CZ::ABIconKey key;
key.names = { "firefox", "application-x-executable" }; // Fallbacks in order
key.size = 64;
key.themes = { "WhiteSur", "" };
key.appId = "org.mozilla.firefox";                     // Optional: its .desktop Icon is tried first

auto image { ab->icon(key, { 128, 128 }) };              // For Ream's main device
auto other { ab->icon(key, { 128, 128 }, someRDevice) }; // For a specific DRM device

// For AKImageFrame::setImageProvider(): the icon at the size it's drawn at
frame.setImageProvider(CZ::ABCore::IconProvider(key));

// Any image file (SVG or raster), fitted in a box
auto picture { ab->image("/path/to/picture.png", { 512, 0 }) };
```

### Loading in the background

The methods above load what isn't cached right away: the caller waits for the file, the decoder and the service. The ones ending in `Async` never do. The work, uploading to the GPU included, is done in a single background thread, and the callback runs from the event loop:

```cpp
// Destroying the request cancels it
m_request = ab->iconAsync(key, { 128, 128 }, [this](std::shared_ptr<CZ::RImage> image, CZ::ABError error) {
    if (image)
        show(image);
});

if (m_request->image()) // It was cached: the callback isn't called
    show(m_request->image());

// For AKImageFrame::setAsyncImageProvider()
frame.setAsyncImageProvider(CZ::ABCore::AsyncIconProvider(key));
```

There's `iconAsync()`, `appIconAsync()`, `imageAsync()`, `pictureAsync()`, `generateAsync()`, `sizedAsync()`, `shadowedAsync()` and `thumbnailAsync()` (photos, always decoded in the app). The thread starts with the first request and ends after 30 seconds without any. What's asked for last is loaded first, and equal requests are loaded once. Both kinds share the same cache and return the same images. They must all be called from the main thread.

### Shadows

Icons and images can be drawn over a drop shadow (`ABShadow`), like desktop icons or dock tiles. The icon and its shadow are one image, shared like any other asset. The image keeps the requested box, with the icon fitted inside it minus `padding` pixels on each side. The blur and offset are fractions of the icon size, so the shadow looks the same at any size:

```cpp
// A 64 px icon in a 94 px image, with 15 px of room on each side for its shadow
CZ::ABShadow shadow { .padding = 15, .radius = 15.f / 64.f, .offsetY = 2.f / 64.f, .color = 0x66000000 };
auto shadowed { ab->icon(key, { 94, 94 }, nullptr, &shadow) };

// For an AKImageFrame that extends `radius` times the icon size past the icon on each side
// (the padding is computed for each size)
frame.setImageProvider(CZ::ABCore::IconProvider(key, nullptr, shadow));
```

### Pictures and generated assets

Pictures such as the desktop's wallpaper are decoded for an area of the screen, so everything showing the same picture on the same screen (the desktop, the lock screen, Launchpad) gets the same image. With `Cover` the image covers the area without being cropped, and it's never decoded larger than the picture is. An edited file counts as a new picture.

```cpp
auto wallpaper { ab->picture("/path/to/wallpaper.jpg", { 3840, 2400 }, CZ::ABPicture::Fit::Cover) };
```

Kay's theme assets are drawn by built-in generators (`ABGenerators`, with `ab->generate()`): the rounded rects, scroll bars, glyphs, and the windows' standard shadows and corner masks, so apps and Crystals share them.

Images are shared: requesting the same icon, size and device again returns the same `RImage` while some copy is alive. When the last copy is destroyed the image is kept for a short grace period, then released.

| Mode | Behavior |
|---|---|
| `ABMode::Auto` | Uses the service if it's running; otherwise (or if it goes away) generates assets in-process. Reconnecting is retried on later requests (after 30 seconds if it stopped answering). |
| `ABMode::Local` | Always generates assets in-process. |
| `ABMode::Remote` | Only uses the service: `GetOrMake()` fails if it's not running. |

In remote mode icons are looked up by the service, so the app doesn't load icon themes or parse SVGs.

## Service

`cz-asset-broker` runs in the user session and listens on `$XDG_RUNTIME_DIR/cz-asset-broker` (a `SOCK_SEQPACKET` Unix socket only the user can connect to). It uses every GPU's render node (no DRM master needed). See `ABProtocol.h` for the protocol.

It's started on demand by systemd (socket activation). The units are installed to `<prefix>/lib/systemd/user` (meson option `systemd_user_unit_dir`, `no` to skip). There's nothing to enable: the socket listens from the next boot. To use it right after installing it:

```
$ systemctl --user daemon-reload
$ systemctl --user start cz-asset-broker.socket
```

`systemctl --user mask --now cz-asset-broker.socket` turns it off. With a prefix other than `/usr` or `/usr/local`, systemd may not find the units.

The first app that connects starts the service. It can also be run by hand (without systemd), in which case it creates the socket itself.

It keeps parsed SVGs while images rendered from them exist, counts each app's references, drops all of an app's references when it disconnects, and releases assets nobody uses after a grace period.

Users can turn sharing off in Settings > Displays > Graphics (`ABCore::SetEnabled()`, stored in `$XDG_CONFIG_HOME/cz-asset-broker/asset-broker.conf`). Apps then draw their assets themselves (`ABMode::Auto` becomes `ABMode::Local`) and the service isn't started. Apps read it when they start, so logging out and back in applies it everywhere: the compositor records what the session started with (`ABCore::RecordSessionEnabled()`).

`ABCore::QueryStats()` asks the service how much memory sharing saves, roughly: the pixels of every image it holds, against the same pixels times the number of apps holding each (what they'd use with a copy each).

## Environment variables

| Variable | Default | |
|---|---|---|
| `CZ_ASSET_BROKER_MODE` | | Forces the mode of apps: `auto`, `local` or `remote` |
| `CZ_ASSET_BROKER_SOCKET` | `$XDG_RUNTIME_DIR/cz-asset-broker` | Socket path |
| `CZ_ASSET_BROKER_GRACE_MS` | `3000` | How long apps keep released images |
| `CZ_ASSET_BROKER_SERVER_GRACE_MS` | `10000` | How long the service keeps unused assets |
| `CZ_ASSET_BROKER_TIMEOUT_MS` | `2000` | How long apps wait for a reply |
| `CZ_ASSET_BROKER_THREAD_IDLE_MS` | `30000` | How long the background thread of an app stays unused before it ends |
| `CZ_ASSET_BROKER_LOG_LEVEL` | | Log verbosity (0-6) |

## Example

`cz-asset-broker-example [auto|local|remote] [icon names...]` loads icons at a few sizes and prints where they came from and a checksum of their pixels (equal in every mode).
