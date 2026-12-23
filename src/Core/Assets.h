#ifndef ASSETS_H
#define ASSETS_H

#include <Core/Types.h>
#include <CZ/Core/CZColorScheme.h>
#include <CZ/skia/core/SkRect.h>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <filesystem>
#include <CZ/AK/Nodes/AKImageFrame.h>
#include <CZ/AssetBroker/ABIconKey.h>

namespace CZ { class RImage; class ABCore; class ABIconPluginManager; }

/**
 * @brief Generated (and cached) images and icons shared by every dock.
 */
class Assets
{
public:
    /// 9-patch image of the dock frame: drop shadow plus the outer/inner hairline borders.
    struct DockFrame
    {
        std::shared_ptr<RImage> image;
        SkIRect center; ///< Stretchable 9-patch center (logical units).
    };

    /// Call once Marco (Ream) and XDGKit are ready.
    void init() noexcept;

    /// White 1x3 image for the divider's vertical 3-patch (tinted through the node color).
    std::shared_ptr<RImage> dividerImage() noexcept;

    /**
     * @brief The dock frame for a dock of @p height surrounded by @p margins (the shadow area).
     *
     * The image covers the whole decorations area (dock rect + margins) at its real height and the
     * minimum width; the 9-patch only stretches a 1-unit column in the middle of the straight edges.
     * The dock interior is transparent: the fill is drawn underneath by the vibrancy view.
     */
    const DockFrame &dockFrame(Int32 scale, CZColorScheme scheme, Int32 height, Int32 radius, const SkIRect &margins) noexcept;

    /**
     * @brief The icon of the app with @p appId.
     *
     * The one the app draws itself (its icon plugin, e.g. Calendar's showing today's date, see
     * iconPlugins()) unless the user picked another one for it (Edit App…), else the Icon of the
     * app's .desktop entry, else the app id itself as an icon name, else the generic app icon.
     * Never nullptr unless no generic icon could be loaded either.
     */
    std::shared_ptr<RImage> appIcon(const std::string &appId) noexcept;

    /**
     * @brief The apps' icon plugins (nullptr if unavailable).
     *
     * When a plugin is added or removed, or its icon changes, forgetAppIcon() and rebuild the
     * items (see Shelf::initIconPlugins()).
     */
    const std::shared_ptr<ABIconPluginManager> &iconPlugins() const noexcept { return m_iconPlugins; }

    /// Its entry changed (see Shelf::entryChanged()): appIcon() loads it again.
    void forgetAppIcon(const std::string &appId) noexcept;

    /// Generic window icon (minimized windows).
    std::shared_ptr<RImage> windowIcon() noexcept;

    /**
     * @brief @p icon with its drop shadow, in one image @p pixels wide/tall (see ABCore::shadowed()).
     *
     * The icon, sharp at any size (see sized()), is @p iconPixels wide/tall, in the middle: the
     * border around it (for the shadow) is a whole number of pixels, so the icon stays on the pixel
     * grid when the image is drawn 1:1. See DockIcon.
     */
    std::shared_ptr<RImage> shadowedIcon(const std::shared_ptr<RImage> &icon, Int32 pixels, Int32 iconPixels) noexcept;

    /// @p icon again, at @p pixels (see ABCore::sized()): an app's own (its plugin's) is drawn again by it.
    std::shared_ptr<RImage> sized(const std::shared_ptr<RImage> &icon, Int32 pixels) noexcept;

    /// For AKImageFrame::setImageProvider(): @p icon at the size it's drawn at (nullptr for nullptr).
    AKImageFrame::ImageProvider provider(std::shared_ptr<RImage> icon) noexcept;

    /// The shadow border of shadowedIcon(), as a fraction of the icon size.
    static float ShadowMargin() noexcept;

    /// The Desk tile's icon (the file manager's, like Finder's).
    std::shared_ptr<RImage> deskIcon() noexcept;

    /// The Launchpad tile's icon.
    std::shared_ptr<RImage> launchpadIcon() noexcept;

    /// Trash icon (with papers when @p full).
    std::shared_ptr<RImage> trashIcon(bool full = false) noexcept;

    /// The icon of the folder @p path: its user directory's (e.g. folder-download), else a plain folder.
    std::shared_ptr<RImage> folderIcon(const std::filesystem::path &path) noexcept;

    /**
     * @brief The tile of a folder kept in the dock: a rounded box showing its first items (see
     *        FolderStack::previews()), pictures as thumbnails, anything else as its type's icon.
     *
     * The box is translucent (about 75% opaque): light, or dark with @p scheme Dark. The folder's
     * own icon if it's empty or missing. Drawn again each time (call it when the folder's
     * FolderStack::onChanged is emitted, or the color scheme changes).
     */
    std::shared_ptr<RImage> stackIcon(const class FolderStack &stack, CZColorScheme scheme) noexcept;

    /**
     * @brief The tile of a minimized group of tabs (see Shelf::TabGroup): a bar of tabs with
     *        its buttons and, apart from it, a window with @p icons inside (the apps', TabsMaxIcons
     *        at most) and how many windows it has, @p count, on its bottom-right corner.
     *
     * In the material of stackIcon(): light, or dark with @p scheme Dark. Drawn again each time, at
     * the size it's shown at, @p pixels (see DockIcon::setDrawer()).
     *
     * @param fullPixels Its size once it's done growing or shrinking: the icons in it are loaded for that one.
     */
    std::shared_ptr<RImage> tabsIcon(const std::vector<std::shared_ptr<RImage>> &icons, size_t count, CZColorScheme scheme,
                                     Int32 pixels, Int32 fullPixels) noexcept;
    static constexpr size_t TabsMaxIcons { 3 }; ///< The count is where the fourth would be

    /**
     * @brief Frame @p frame (0 .. DOCK_POOF_FRAMES - 1) of the puff of smoke (see DockPoof), @p pixels
     *        wide and tall: a white cartoon cloud spreading out and vanishing. Cached.
     */
    std::shared_ptr<RImage> poofFrame(Int32 frame, Int32 pixels) noexcept;

    /// First themed icon found among @p names (theme icon names or absolute paths; cached,
    /// including misses), e.g. the icon typed in AppEditor.
    std::shared_ptr<RImage> themedIcon(const std::vector<std::string> &names) noexcept;

private:

    /// Dock icon lookup (the desktop's themes, ABIconKey::DesktopThemes(), at DOCK_ICON_LOAD_SIZE).
    static ABIconKey iconKey(std::vector<std::string> names) noexcept;

    /// The app whose plugin drew @p icon, empty if it isn't one of them.
    std::string pluginAppIdOf(const std::shared_ptr<RImage> &icon) const noexcept;

    // Icons the apps draw themselves (see appIcon()), and the app of each image they gave (drawn
    // again by it at other sizes, see sized())
    std::shared_ptr<ABIconPluginManager> m_iconPlugins;
    std::unordered_map<const RImage*, std::pair<std::weak_ptr<RImage>, std::string>> m_pluginIcons;

    using Key = std::tuple<Int32, CZColorScheme, Int32, Int32, Int32, Int32, Int32, Int32>;
    std::map<Key, DockFrame> m_dockFrames;
    std::shared_ptr<RImage> m_dividerImage;
    std::map<std::pair<Int32, Int32>, std::shared_ptr<RImage>> m_poofFrames; // By frame and size
    std::shared_ptr<ABCore> m_ab;
    std::unordered_map<std::string, std::shared_ptr<RImage>> m_icons;    // By icon names
    std::unordered_map<std::string, std::shared_ptr<RImage>> m_appIcons; // By app id
};

#endif // ASSETS_H
