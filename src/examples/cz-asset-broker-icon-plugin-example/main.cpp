// An icon plugin: a clock showing the current time, changed every second (see ABIconPlugin.h)
#include <CZ/AssetBroker/ABIconPlugin.h>
#include <CZ/Ream/RSurface.h>
#include <CZ/Ream/RPass.h>
#include <CZ/Core/CZTimer.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkPaint.h>
#include <cmath>
#include <ctime>

using namespace CZ;

class ClockIcon final : public ABIconPluginBase
{
public:
    // The hands move: the apps showing it ask for it again
    ClockIcon() noexcept : m_timer([this](CZTimer *timer){ changed(); timer->start(1000); })
    {
        m_timer.start(1000);
    }

    bool draw(RSurface &surface, const ABIconPluginRequest &request) override
    {
        auto pass { surface.beginPass(RPassCap_SkCanvas, request.device) };
        SkCanvas *c { pass ? pass->getCanvas() : nullptr };

        if (!c)
            return false;

        // In logical units: the viewport is the icon's size, whatever the scale
        const SkRect bounds { surface.geometry().viewport };
        const SkScalar r { bounds.width() * 0.42f };
        const SkPoint center { bounds.center() };

        SkPaint paint;
        paint.setAntiAlias(true);
        paint.setColor(request.dark ? SkColorSetRGB(0x2C, 0x2C, 0x2E) : SK_ColorWHITE);
        c->drawCircle(center, r, paint);

        paint.setStroke(true);
        paint.setStrokeCap(SkPaint::kRound_Cap);
        paint.setColor(request.dark ? SK_ColorWHITE : SkColorSetRGB(0x1D, 0x1D, 0x1F));

        const std::time_t now { std::time(nullptr) };
        std::tm t {};
        localtime_r(&now, &t);

        const auto hand { [&](float turns, float length, float width){
            const float angle { turns * 2.f * float(M_PI) };
            paint.setStrokeWidth(width);
            c->drawLine(center, { center.x() + std::sin(angle) * r * length, center.y() - std::cos(angle) * r * length }, paint);
        }};

        hand(float((t.tm_hour % 12) * 60 + t.tm_min) / 720.f, 0.5f, r * 0.08f);
        hand(float(t.tm_min * 60 + t.tm_sec) / 3600.f, 0.75f, r * 0.06f);
        paint.setColor(SkColorSetRGB(0xF2, 0x45, 0x3A));
        hand(float(t.tm_sec) / 60.f, 0.85f, r * 0.03f);
        return true; // The pass ends here
    }

private:
    CZTimer m_timer;
};

CZ_AB_ICON_PLUGIN(ClockIcon)
