#include <CZ/AssetBroker/ABCore.h>
#include <CZ/AssetBroker/ABUtils.h>
#include <CZ/Ream/RCore.h>
#include <CZ/Ream/RImage.h>
#include <CZ/Ream/RPass.h>
#include <CZ/Ream/RSurface.h>
#include <CZ/Core/CZCore.h>
#include <CZ/skia/core/SkBitmap.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkImage.h>
#include <CZ/skia/core/SkStream.h>
#include <CZ/skia/encode/SkPngEncoder.h>
#include <CZ/skia/core/SkRegion.h>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <thread>

using namespace CZ;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

/*
 * Usage: cz-asset-broker-async <auto|local|remote> <scratch folder> [pid of the service] [stop|kill]
 *
 * Checks the async methods of ABCore: same images as the sync ones, one job for equal requests,
 * cancelling, files that change, the thread ending and starting, and (with the pid of a service
 * made for the test) that the main thread never waits for a stopped or dead service.
 */

#define CHECK(x) do { if (!(x)) { std::cerr << "FAILED " << __LINE__ << ": " #x << std::endl; _exit(1); } } while (0)

static std::shared_ptr<CZCore> cz;
static double maxStall { 0 };

static double Ms(Clock::time_point since) { return std::chrono::duration<double, std::milli>(Clock::now() - since).count(); }

// How long a call holds the main thread
template<class F> static auto Timed(F f)
{
    const auto t { Clock::now() };
    auto ret { f() };
    maxStall = std::max(maxStall, Ms(t));
    return ret;
}

template<class F> static void Wait(F done, double timeout = 20000)
{
    const auto start { Clock::now() };

    while (!done())
    {
        CHECK(Ms(start) < timeout);
        const int ready { cz->dispatch(5) };
        (void)ready;
    }
}

static void Spin(int ms) { const auto s { Clock::now() }; while (Ms(s) < ms) cz->dispatch(5); }

// Drawn (sampled) into a surface of this thread and read back
static UInt64 Sum(const std::shared_ptr<RImage> &image)
{
    CHECK(image && image->skImage());
    const SkISize size { image->size() };
    auto surface { RSurface::Make(size, 1, true) };
    CHECK(surface);

    {
        auto pass { surface->beginPass(RPassCap_SkCanvas) };
        SkPaint paint;
        paint.setBlendMode(SkBlendMode::kSrc);
        pass->getCanvas()->drawImage(image->skImage(), 0, 0, SkSamplingOptions(), &paint);
    }

    std::vector<UInt32> pixels(size.width() * size.height());
    RPixelBufferRegion region {};
    region.pixels = reinterpret_cast<UInt8*>(pixels.data());
    region.stride = size.width() * 4;
    region.format = surface->image()->formatInfo().format;
    region.region.setRect(SkIRect::MakeSize(size));
    CHECK(surface->image()->readPixels(region));
    UInt64 h { 1469598103934665603ull ^ UInt64(size.width()) };
    bool any { false };

    for (UInt32 p : pixels)
    {
        h = (h ^ p) * 1099511628211ull;
        any |= p != 0;
    }

    CHECK(any);
    return h;
}

static void WritePicture(const fs::path &path, SkISize size, SkColor color)
{
    SkBitmap b;
    b.allocN32Pixels(size.width(), size.height());
    SkCanvas c { b };
    c.clear(color);
    SkPaint p;
    p.setColor(SK_ColorYELLOW);
    c.drawCircle(size.width() / 2.f, size.height() / 2.f, size.height() / 3.f, p);
    SkFILEWStream out { path.c_str() };
    CHECK(SkPngEncoder::Encode(&out, b.pixmap(), {}));
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return 1;

    ABMode mode { ABMode::Auto };
    if (!strcmp(argv[1], "local")) mode = ABMode::Local;
    if (!strcmp(argv[1], "remote")) mode = ABMode::Remote;
    const fs::path dir { argv[2] };
    const pid_t service { argc > 3 ? atoi(argv[3]) : 0 };

    setenv("CZ_ASSET_BROKER_THREAD_IDLE_MS", "150", 1);
    cz = CZCore::GetOrMake();
    auto ream { ABUtils::MakeHeadlessRCore() };
    CHECK(ream);
    auto ab { ABCore::GetOrMake(mode) };
    CHECK(ab);

    const ABShadow shadow { .padding = 15, .radius = 15.f / 64.f, .offsetY = 2.f / 64.f, .color = 0x66000000 };
    const auto key = [](const std::string &name, Int32 size = 64) { ABIconKey k; k.names = { name }; k.size = size; k.themes = ABIconKey::DesktopThemes(); return k; };
    const fs::path png { dir / "picture.png" };
    WritePicture(png, { 1600, 900 }, SK_ColorBLUE);

    // Later, from the event loop, the same pixels a sync call gives
    {
        int calls { 0 };
        std::shared_ptr<RImage> got;
        const auto cb = [&](std::shared_ptr<RImage> i, ABError e){ calls++; got = i; CHECK((i != nullptr) == (e == ABError::None)); };
        auto r { Timed([&]{ return ab->iconAsync(key("folder"), { 94, 94 }, cb, nullptr, &shadow); }) };
        CHECK(!r->image() && r->pending() && calls == 0);
        Wait([&]{ return calls == 1; });
        CHECK(r->image() == got && !r->pending());
        const UInt64 sum { Sum(got) };
        std::cout << "checksum " << std::hex << sum << std::dec << std::endl;

        // Cached now
        auto again { ab->iconAsync(key("folder"), { 94, 94 }, cb, nullptr, &shadow) };
        CHECK(again->image() == got && !again->pending());

        // By a sync call: another copy, or the same one if they have the same key
        auto sync { ab->icon(key("folder"), { 94, 94 }, nullptr, &shadow) };
        CHECK(sync == got && Sum(sync) == sum);

        // At another size and with a shadow, from its source
        auto sized { ab->sizedAsync(got, 40, cb) };
        Wait([&]{ return !sized->pending(); });
        CHECK(sized->image() == ab->sized(sync, 40) && sized->image()->size() == SkISize::Make(40, 40));
        auto shadowed { ab->shadowedAsync(sized->image(), 128, shadow, cb) };
        Wait([&]{ return !shadowed->pending(); });
        CHECK(shadowed->image() == ab->shadowed(sync, 128, shadow));
        CHECK(calls == 3);

        // Images
        auto image { ab->imageAsync(png, { 200, 0 }, cb) };
        Wait([&]{ return !image->pending(); });
        CHECK(image->image() == ab->image(png, { 200, 0 }));
        auto picture { ab->pictureAsync(png, { 800, 600 }, ABPicture::Fit::Cover, cb) };
        Wait([&]{ return !picture->pending(); });
        CHECK(picture->image() == ab->picture(png, { 800, 600 }, ABPicture::Fit::Cover));
        std::cout << "same as sync" << std::endl;
    }

    // Errors
    {
        ABError error { ABError::None };
        auto r { ab->iconAsync(key("no-such-icon-at-all"), { 32, 32 }, [&](auto i, ABError e){ CHECK(!i); error = e; }) };
        Wait([&]{ return !r->pending(); });
        CHECK(error == ABError::NotFound);
        r = ab->thumbnailAsync(dir / "missing.png", 128, [&](auto i, ABError e){ CHECK(!i); error = e; });
        error = ABError::None;
        Wait([&]{ return !r->pending(); });
        CHECK(error == ABError::NotFound);
        CHECK(!ab->iconAsync({}, { 32, 32 }, {})->pending());
        std::cout << "errors" << std::endl;
    }

    // Equal requests get the same image; cancelled ones aren't called
    {
        int calls { 0 }, cancelled { 0 };
        std::vector<std::shared_ptr<ABRequest>> same;
        for (int i = 0; i < 5; i++)
            same.emplace_back(ab->thumbnailAsync(png, 300, [&](auto, ABError){ calls++; }));
        auto gone { ab->thumbnailAsync(png, 300, [&](auto, ABError){ cancelled++; }) };
        std::vector<std::shared_ptr<ABRequest>> others;
        for (int i = 0; i < 50; i++)
            others.emplace_back(ab->thumbnailAsync(png, 301 + i, [&](auto, ABError){ cancelled++; }));
        gone.reset();
        others.clear();
        Wait([&]{ return calls == 5; });
        Spin(100);
        CHECK(cancelled == 0);
        for (const auto &r : same) CHECK(r->image() == same[0]->image());
        CHECK(same[0]->image()->size() == SkISize::Make(300, 169));

        // A callback that destroys its request, and one that destroys another's
        std::shared_ptr<ABRequest> a, b;
        int first { 0 };
        a = ab->thumbnailAsync(png, 64, [&](auto, ABError){ first++; a.reset(); b.reset(); });
        b = ab->thumbnailAsync(png, 64, [&](auto, ABError){ first++; a.reset(); b.reset(); });
        Wait([&]{ return first > 0; });
        Spin(30);
        CHECK(first == 1 && !a && !b);
        std::cout << "merged and cancelled" << std::endl;
    }

    // A file that changes
    {
        int calls { 0 };
        auto r { ab->thumbnailAsync(png, 256, [&](auto, ABError){ calls++; }) };
        Wait([&]{ return calls == 1; });
        const auto old { r->image() };
        auto same { ab->thumbnailAsync(png, 256, [&](auto, ABError){ calls++; }) };
        CHECK(same->image() == old && same->pending());
        Wait([&]{ return !same->pending(); });
        CHECK(calls == 1); // It didn't change

        WritePicture(png, { 1000, 1000 }, SK_ColorRED);
        auto changed { ab->thumbnailAsync(png, 256, [&](auto i, ABError){ calls++; CHECK(i->size() == SkISize::Make(256, 256)); }) };
        CHECK(changed->image() == old);
        Wait([&]{ return calls == 2; });
        CHECK(changed->image() != old);

        auto shadowed { ab->shadowedAsync(changed->image(), 94, shadow, {}) };
        Wait([&]{ return !shadowed->pending(); });
        CHECK(shadowed->image()->size() == SkISize::Make(94, 94));
        Sum(shadowed->image());
        std::cout << "changed files" << std::endl;
    }

    // The thread ends and starts again, many times
    for (int i = 0; i < 6; i++)
    {
        auto r { Timed([&]{ return ab->iconAsync(key("text-x-generic", 20 + i), { 20 + i, 20 + i }, {}); }) };
        Wait([&]{ return !r->pending(); });
        Sum(r->image());
        Spin(i % 2 ? 250 : 145);
    }
    std::cout << "thread restarted" << std::endl;

    if (service && argc > 4 && !strcmp(argv[4], "stop"))
    {
        const bool remote { ab->remote() };

        // It doesn't answer: the main thread goes on, and Auto loads them here in the end
        kill(service, SIGSTOP);
        int calls { 0 };
        std::vector<std::shared_ptr<ABRequest>> requests;
        const auto start { Clock::now() };
        double loop { 0 };

        for (int i = 0; i < 20; i++)
            requests.emplace_back(Timed([&]{ return ab->iconAsync(key("folder", 70 + i), { 70 + i, 70 + i }, [&](auto i, ABError){ calls++; CHECK(i || mode == ABMode::Remote); }); }));

        while (calls < 20)
        {
            const auto t { Clock::now() };
            cz->dispatch(5);
            loop = std::max(loop, Ms(t));
            CHECK(Ms(start) < 15000);
        }
        std::cout << "service stopped (remote before: " << remote << "): 20 icons in " << Ms(start) << " ms, longest loop iteration " << loop << " ms" << std::endl;
        CHECK(loop < 60);

        kill(service, SIGCONT);
    }
    else if (service && mode != ABMode::Remote)
    {
        // Killed with requests in flight
        int calls { 0 };
        std::vector<std::shared_ptr<ABRequest>> requests;

        for (int i = 0; i < 40; i++)
        {
            requests.emplace_back(Timed([&]{ return ab->iconAsync(key("folder", 100 + i), { 100 + i, 100 + i }, [&](auto i, ABError){ calls++; CHECK(i); }); }));
            if (i == 20) { Spin(3); kill(service, SIGKILL); }
        }
        Wait([&]{ return calls == 40; });
        std::cout << "service killed: all loaded" << std::endl;
    }

    // Destroyed with work pending
    std::vector<std::shared_ptr<ABRequest>> left;
    for (int i = 0; i < 100; i++)
        left.emplace_back(ab->thumbnailAsync(png, 400 + i, [](auto, ABError){ CHECK(false); }));
    ab.reset();
    left.clear();
    CHECK(!ABCore::Get());

    std::cout << "longest async call: " << maxStall << " ms\nOK" << std::endl;
    CHECK(maxStall < 20);
    return 0;
}
