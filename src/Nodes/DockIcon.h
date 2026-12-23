#ifndef DOCKICON_H
#define DOCKICON_H

#include <Core/Types.h>
#include <CZ/AK/Nodes/AKContainer.h>
#include <CZ/AK/Nodes/AKImageFrame.h>
#include <functional>
#include <memory>

/**
 * @brief A dock tile's icon with a faint drop shadow following its shape.
 *
 * The icon and its shadow are pre-rendered together into one image (Assets::shadowedIcon(), cached
 * per icon and size, rendered for the size it's drawn at on each screen) shown by a plain image frame: no live shadow effect to recompute when repainting. The
 * frame extends past the node by the shadow's margin (setShadowMargin(), a whole number of units,
 * set by the owner from the tile size): the icon in the image lands exactly on the node's pixels,
 * so it stays sharp at scale 1 too. The frame is stretched between insets, so it follows the node
 * in the same layout pass (resizing the dock, items growing/shrinking).
 */
class DockIcon final : public AKContainer
{
public:
    DockIcon(std::shared_ptr<RImage> image = nullptr, AKNode *parent = nullptr) noexcept;

    void setImage(std::shared_ptr<RImage> image) noexcept;

    /// Draws the icon at a size in pixels (instead of one image scaled to every size).
    using Drawer = std::function<std::shared_ptr<RImage>(Int32 pixels, Int32 scale)>;

    /// The icon is drawn by @p drawer at each size it's shown at: sharp, e.g. a tile with small icons in it.
    void setDrawer(Drawer drawer) noexcept;

    /// The icon itself (without the shadow; nullptr with a drawer).
    std::shared_ptr<RImage> image() const noexcept { return m_image; }

    /// Opacity of the icon and its shadow.
    void setIconOpacity(SkScalar opacity) noexcept { frame.setOpacity(opacity); }

    /// Multiplies the colors (e.g. darkening a pressed item).
    void setColorFactor(const SkColor4f &factor) noexcept { frame.setColorFactor(factor); }

    AKImageFrame frame { this };

    /// The shadow's room around the icon, in logical units (see MarginFor()).
    void setShadowMargin(Int32 margin) noexcept;
    Int32 shadowMargin() const noexcept { return m_margin; }

    /// The size it has once its item is done growing: while it's much smaller than that (just added, see
    /// DockItem::animateItemScale()) the image for that size is shown scaled, it's seen as it grows.
    void setFullSize(SkScalar size) noexcept { m_fullSize = size; }

    /// The shadow margin for an icon of @p size units.
    static Int32 MarginFor(SkScalar size) noexcept;

private:
    // The icon in its shadow for a frame of that size, see setFullSize()
    std::shared_ptr<RImage> shadowed(const Drawer &drawer, Int32 pixels, Int32 scale) const noexcept;
    SkScalar m_fullSize { 0.f };
    Int32 m_margin { -1 };
    std::shared_ptr<RImage> m_image;
};

#endif // DOCKICON_H
