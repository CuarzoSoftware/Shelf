#ifndef DOCKPOOF_H
#define DOCKPOOF_H

#include <Core/Types.h>
#include <CZ/Marco/Roles/MFlyingSurface.h>
#include <CZ/AK/Nodes/AKImageFrame.h>
#include <CZ/Core/CZLinearAnimation.h>

/**
 * @brief The puff of smoke an item leaves when it's dragged out of the dock (onto the trash), like
 *        the macOS Dock's, with its sound.
 *
 * A subsurface of the dock showing the cloud's frames (Assets::poofFrame()) one after the other,
 * centered where the item was dropped (there on the screen, wherever the dock moves). Then
 * onFinished is invoked.
 */
class DockPoof final : public MFlyingSurface
{
public:
    /// @p center: where the item was dropped, in dock surface coordinates. @p size: the cloud's
    /// width and height (logical).
    DockPoof(Dock &dock, const SkPoint &center, SkScalar size) noexcept;
    ~DockPoof();

private:
    void showFrame(Int32 frame) noexcept;

    // Where it was dropped, on the screen: the dock re-centers as it gets narrower (the item
    // leaving), and this, a subsurface, would move along
    void place() noexcept;
    Dock &m_dock;
    SkPoint m_screenCenter;
    SkScalar m_size;
    AKImageFrame m_frame { this };
    CZLinearAnimation m_anim;
    Int32 m_shown { -1 };
};

#endif // DOCKPOOF_H
