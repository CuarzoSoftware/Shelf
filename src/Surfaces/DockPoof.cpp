#include <Surfaces/DockPoof.h>
#include <Surfaces/Dock.h>
#include <Core/Shelf.h>
#include <CZ/Marco/MApp.h>
#include <algorithm>
#include <cmath>

DockPoof::DockPoof(Dock &dock, const SkPoint &center, SkScalar size) noexcept :
    MFlyingSurface(&dock),
    m_dock(dock),
    m_screenCenter(center + dock.screenOrigin()),
    m_size(size),
    m_anim(DOCK_POOF_MS,
        [this](CZAnimation *a) { place(); showFrame(Int32(std::floor(a->value() * DOCK_POOF_FRAMES))); },
        [this](CZAnimation *) { finish(); })
{
    m_frame.layout().setWidthPercent(100.f);
    m_frame.layout().setHeightPercent(100.f);
    place();
    showFrame(0);
    setMapped(true);
    MApp::PlayInterfaceSound("dock-poof");
    m_anim.start();
}

DockPoof::~DockPoof()
{
    m_anim.pause();
}

void DockPoof::place() noexcept
{
    const SkPoint center { m_screenCenter - m_dock.screenOrigin() };
    setRect(SkRect::MakeXYWH(center.x() - m_size * 0.5f, center.y() - m_size * 0.5f, m_size, m_size));
}

void DockPoof::showFrame(Int32 frame) noexcept
{
    // Stepped, like a cartoon (and the macOS one)
    frame = std::clamp(frame, 0, DOCK_POOF_FRAMES - 1);

    if (frame == m_shown)
        return;

    m_shown = frame;
    m_frame.setImageProvider([frame](Int32 pixels, Int32){ return GetShelf()->assets.poofFrame(frame, pixels); });
}
