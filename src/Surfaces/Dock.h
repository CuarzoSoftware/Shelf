#ifndef DOCK_H
#define DOCK_H

#include <optional>
#include <Core/Types.h>
#include <Core/Shelf.h>
#include <CZ/Core/CZCubicBezier.h>
#include <Nodes/DockBackground.h>
#include <Nodes/DockDivider.h>
#include <Nodes/DockItem.h>
#include <Surfaces/LaunchBounce.h>
#include <Surfaces/DropCatcher.h>
#include <Surfaces/DropFly.h>
#include <Surfaces/DockPoof.h>
#include <CZ/Marco/Roles/MLayerSurface.h>
#include <CZ/Marco/Roles/MTooltip.h>
#include <CZ/Marco/Roles/MDND.h>
#include <Nodes/DockIcon.h>
#include <CZ/Marco/Nodes/MMenuView.h>
#include <CZ/Marco/Nodes/MMenuAction.h>
#include <CZ/Marco/Nodes/MMenuDivider.h>
#include <functional>
#include <CZ/AK/Nodes/AKContainer.h>
#include <CZ/Core/CZLinearAnimation.h>
#include <CZ/Core/CZTimer.h>
#include <CZ/Core/CZWeak.h>
#include <CZ/AK/Nodes/AKText.h>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <vector>

namespace CZ { struct XDGGPU; }

/**
 * @brief The dock shown on one screen: a layer surface anchored to the bottom edge.
 *
 * The surface's central node is the dock rect (transparent, rounded). It's laid out from its
 * content: the running apps, the divider, then the minimized windows and the trash. Its DockBackground child
 * draws the fill/vibrancy and DockFrame (the decorations) the shadow and hairline borders.
 *
 * Auto-hide slides the whole surface down by animating its bottom layer margin. While hidden,
 * DOCK_HIDDEN_VISIBLE units remain on screen (fully transparent) so the pointer reaching the edge
 * still enters it. The input region spans the dock rect down to the bottom of the surface, which
 * reaches DOCK_SHOWN_UNDERSCAN units below the screen edge while shown, so the pointer moving under
 * the floating dock doesn't hide it.
 */
class Dock final : public MLayerSurface
{
public:
    Dock(MScreen &screen) noexcept;

    /// Top-left corner of this surface on its screen (it's centered at the bottom).
    SkPoint screenOrigin() const noexcept;

    /// Auto-hide (enabled by default). When disabled the dock stays shown and reserves its area.
    void setAutoHide(bool enabled) noexcept;

    /// Shown while the compositor's Exposé is (even if it auto-hides), see Shelf::setExposeShown().
    void setExposeShown(bool shown) noexcept;

    /// The auto-hide setting (see setAutoHide()).
    bool autoHide() const noexcept { return m_autoHideSetting; }

    /**
     * @brief Whether a fullscreen window's workspace is shown on its screen (see Crystals'
     *        FullscreenChanged): it auto-hides there, even if auto-hide is disabled.
     *
     * The area it reserves stays (the fullscreen window covers it anyway): the windows of the
     * desktop keep their size.
     */
    void setFullscreen(bool fullscreen) noexcept;

    /// Tells Desk where the dock is on its screen (see Shelf::reportDockRect()), if that changed or @p always.
    void reportRect(bool always = false) noexcept;

    /// Slides the dock in / out (no-op if already there or heading there).
    void show() noexcept;
    void hide() noexcept;

    /**
     * @brief Preferred icon size; everything else scales with it (clamped to DOCK_TILE_SIZE_MIN..MAX).
     *
     * The size actually used (metrics()) is smaller if the dock wouldn't fit the screen width with
     * it (many items, small screen...). It goes back up to the preferred size once it fits again.
     */
    void setTileSize(Int32 tile) noexcept;
    Int32 preferredTileSize() const noexcept { return m_preferredTile; }
    const DockMetrics &metrics() const noexcept { return m_metrics; }

    /// Launches an app (through its desktop entry) and bounces its icon until it shows a window or
    /// owns its app id on the session bus (see Shelf::onAppStarted).
    /// On the graphics card @p gpu (see XDGGPU), if given.
    void launchApp(const std::string &appId, const CZ::XDGGPU *gpu = nullptr) noexcept;

    /**
     * @brief The app wants the user's attention (e.g. a window of it appeared in another workspace,
     *        see Crystals' Attention): its icon bounces until stopAttention() or a timeout.
     *
     * A hidden dock stays hidden (the bouncing icon peeks over the screen edge).
     */
    void requestAttention(const std::string &appId) noexcept;

    /// A window of the app was activated: its icon lands.
    void stopAttention(const std::string &appId) noexcept;

    /// Called by the divider when a resize drag ends.
    void dividerDragEnded(bool resized) noexcept;

    /// Builds a context menu: add actions/dividers to the view with the helpers below.
    using MenuBuilder = std::function<void(Dock &dock)>;

    /**
     * @brief Opens a context menu above @p item (a tooltip whose caret points at it).
     *
     * @param event The button press that requested it (used for the popup grab).
     */
    void openMenu(AKNode &item, const CZPointerButtonEvent &event, const MenuBuilder &build) noexcept;

    /// Opens the divider's menu (dock options).
    void openDividerMenu(const CZPointerButtonEvent &event) noexcept;

    /// Closes the context menu, if open.
    void closeMenu() noexcept;

    bool menuOpen() const noexcept { return m_menu && m_menu->mapped(); }

    /// An app is being dragged to a new place.
    bool reordering() const noexcept { return m_dragItem != nullptr; }

    /// Shows / hides the screen-wide drop catcher (see DropCatcher), while any dock's app is dragged.
    void setCatcherMapped(bool mapped) noexcept;

    /// The drag over / dropped on this dock's catcher (@p screenPos in screen coordinates).
    void catcherDragOver(MDNDOffer &offer, const SkPoint &screenPos) noexcept;
    void catcherDropped(MDNDOffer &offer, const SkPoint &screenPos) noexcept;

    /// Menu building helpers (only valid inside a MenuBuilder).
    MMenuAction &addMenuAction(const std::string &text, std::function<void()> onClicked, bool enabled = true) noexcept;
    void addMenuDivider() noexcept;

    DockBackground background { this };
    AKContainer items { YGFlexDirectionRow, false, this };
    AKContainer apps { YGFlexDirectionRow, false, &items };
    DockDivider divider { *this, &items };
    AKContainer others { YGFlexDirectionRow, false, &items };

protected:
    bool eventFilter(const CZEvent &event, CZObject &target) noexcept override;
    void layoutEvent(const CZLayoutEvent &event) override;
    void suggestedSizeChanged() override;

private:
    void applyMetrics() noexcept;
    void fitToScreen() noexcept;
    /// Items in the apps row and in the minimized windows + trash row: as shown now (growing and
    /// shrinking ones by their scale), or once their animations end (@p final).
    void itemCounts(bool final, SkScalar &apps, SkScalar &others) const noexcept;
    static SkScalar itemsWidth(const DockMetrics &m, SkScalar apps, SkScalar others) noexcept;

    /// The tile size the dock fits the screen with (up to the preferred one), see fitToScreen().
    SkScalar fitTile(SkScalar apps, SkScalar others) const noexcept;
    Int32 availableWidth() const noexcept;

    /// Logical width of the screen's current mode (0 if unknown).
    Int32 screenWidth() const noexcept;
    void rebuildItems() noexcept;

    // The minimized windows and groups of tabs, in the order they were minimized
    void syncMinimizedItems() noexcept;
    void addMinimizedItem(std::unique_ptr<DockItem> item) noexcept;
    void updateTabGroupTile(DockItem &item) noexcept;
    void buildTabGroupMenu(UInt32 id) noexcept;
    void syncDeskItem() noexcept;

    // The folders kept in the dock (Shelf::folders()), first past the divider
    void syncFolderItems() noexcept;
    void buildFolderMenu(const std::filesystem::path &folder) noexcept;

    // Folders dragged from other apps (e.g. Desk), past the divider: kept in the dock where dropped
    bool droppableFolders() const noexcept;
    // Slot of the folders under @p pos (they're all the same size, first past the divider), up to
    // the number of folders (one past the last), or the last one while one is being reordered
    size_t folderSlotAt(const SkPoint &pos) const noexcept;
    void syncLaunchpadItem() noexcept;
    /// The fixed tiles before the apps: Desk's and Launchpad's.
    Int32 deskSlots() const noexcept { return (m_deskItem ? 1 : 0) + (m_launchpadItem ? 1 : 0); }
    void menuClosed() noexcept;
    void buildAppMenu(const std::string &appId) noexcept;
    /// The Desk tile's menu: Desk's windows and New Window.
    void buildDeskMenu() noexcept;
    void buildWindowMenu(MForeignToplevel *window) noexcept;
    void buildTrashMenu() noexcept;
    void setupItem(DockItem &item) noexcept;
    void reportThumbnailRects() noexcept;
    void startDrag(DockItem &item, const CZPointerButtonEvent &press) noexcept;
    void dragOver(MDNDOffer &offer, const SkPoint &pos) noexcept;
    void dropped(MDNDOffer &offer, const SkPoint &pos) noexcept;
    void moveDraggedItemTo(size_t index) noexcept;
    void endDrag() noexcept;

    bool overTrash(MDNDOffer &offer, const SkPoint &pos) const noexcept;

    /// Files dragged from any client (not one of our apps being reordered).
    bool isFileDrag(MDNDOffer &offer) const noexcept;

    /// Whether @p pos is past the divider, over the minimized windows and the trash (nothing is
    /// pinned there, the trash takes files on its own tile only).
    bool overOthers(const SkPoint &pos) const noexcept;

    /**
     * @brief Starts reading the file list of a file drag, once per offer (a data offer can be
     *        received before the drop). The drag is evaluated again once it arrives.
     */
    void peekFiles(MDNDOffer &offer) noexcept;

    /**
     * @brief The app the dragged files would pin, or empty.
     *
     * Only a single application .desktop file is pinned, and only if its app isn't in the dock
     * already. Several files (even with .desktop files among them) can only go to the trash. Empty
     * while the list is still being read.
     */
    std::string pinnableAppId() const noexcept;

    /// Whether @p appId has a tile in the dock (pinned or running).
    bool inDock(const std::string &appId) const noexcept;

    /// The app slot under @p pos (0 = the first app after Desk's tile), unclamped.
    Int32 appSlotAt(const SkPoint &pos) const noexcept;

    /// Number of pinned apps (they come first in m_appItems).
    size_t pinnedCount() const noexcept;

    // Pinning dropped .desktop files: an empty slot opens where the app would be pinned, like for
    // a reordered app (growing in, the other icons sliding to make room).
    // With @p folders, among the folders instead (a dropped folder, see folderSlotAt()).
    void openPinGap(size_t index, bool folders = false) noexcept;
    void closePinGap(bool animated) noexcept;
    void placePinGap() noexcept;
    void setPinGapProgress(SkScalar progress) noexcept;
    void sizePinGap() noexcept;
    AKContainer m_pinGap { YGFlexDirectionRow, false };
    CZLinearAnimation m_pinGapAnim;
    SkScalar m_pinGapProgress { 0.f }, m_pinGapFrom { 0.f }, m_pinGapTo { 0.f };
    size_t m_pinGapIndex { 0 };
    bool m_pinGapOpen { false };   // In the dock (opening, open or closing)
    bool m_pinGapHeld { false };   // Dropped: kept until the app is pinned (see dropped())
    bool m_pinGapFolders { false }; // Among the folders (a dropped folder), not the apps

    // The file list of the drag over the dock (see peekFiles()).
    CZWeak<MDNDOffer> m_peekOffer;
    UInt64 m_peekSerial { 0 };            // Results of earlier offers are ignored
    bool m_peekDone { false };
    std::vector<std::filesystem::path> m_peekFiles;
    std::string m_peekAppId;              // Of the dragged file if it's a single application .desktop file
    SkPoint m_fileDragPos {};             // Latest position of the file drag (surface coordinates)

    void setTrashTarget(bool target) noexcept;
    void dndLeft() noexcept;
    SkIRect thumbnailRect(Int32 index, Int32 count) const noexcept;
    void itemHoverChanged(DockItem &item, bool hovered) noexcept;
    void showLabel(DockItem &item) noexcept;

    /// Points @p tooltip at @p item (caret at its top edge), kept DOCK_TOOLTIP_SCREEN_MARGIN away
    /// from the screen's left and right edges.
    void pointTooltip(MTooltip &tooltip, const AKNode &item) noexcept;
    void hideLabels() noexcept;
    void animateTo(Float64 target) noexcept;
    void setProgress(Float64 progress) noexcept;
    void updateInputRegion() noexcept;

    /// Extends each item's input to the gaps around it, the top of the dock and the screen bottom
    /// (see DockItem::hitArea). After items are added, removed or moved, or the metrics change.
    void updateHitAreas() noexcept;
    void updateExclusiveZone() noexcept;
    Int32 shownMargin() const noexcept;
    Int32 hiddenMargin() const noexcept;

    DockMetrics m_metrics { DockMetrics::Make(DOCK_TILE_SIZE_DEFAULT) };
    Int32 m_preferredTile { DOCK_TILE_SIZE_DEFAULT };

    // Running apps, minimized windows (both rebuilt from the Shelf window model) and the trash.
    std::vector<std::unique_ptr<DockItem>> m_appItems;
    std::vector<std::unique_ptr<DockItem>> m_minimizedItems;
    std::vector<std::unique_ptr<DockItem>> m_folderItems; // In dock order
    std::unique_ptr<DockItem> m_trash;

    // Desk's tile (while it runs): always the first app, can't be moved (like Finder's).
    std::unique_ptr<DockItem> m_deskItem;

    // Launchpad's tile (if it's installed): right after Desk's, can't be moved either.
    std::unique_ptr<DockItem> m_launchpadItem;

    // Reordering: the drag & drop session (icon surface, reused) and the item being dragged. Its
    // icon is hidden while dragged; its slot moves to wherever it would be dropped.
    std::unique_ptr<MDND> m_dnd;
    std::unique_ptr<DockIcon> m_dndIcon; // With its shadow (like in the dock)
    Int32 m_dndPad { 0 };                // Shadow margin around the icon in the drag surface
    CZWeak<DockItem> m_dragItem;
    bool m_dragFolder { false }; // A folder (m_folderItems) being reordered, not an app; m_dragAppId is FolderDragId()
    static std::string FolderDragId(const std::filesystem::path &folder) { return "folder:" + folder.string(); }
    std::string m_dragAppId;
    size_t m_dragStartIndex { 0 };
    bool m_droppedOnDock { false };
    bool m_rebuildPending { false };

    // Covers the screen while an app is dragged (the drop is taken anywhere), and the app flying back
    // to its slot after a drop away from the dock.
    std::unique_ptr<DropCatcher> m_catcher;
    std::unique_ptr<DropFly> m_fly;
    std::vector<std::unique_ptr<DockPoof>> m_poofs; // Items dragged out (onto the trash)
    void poof(const SkPoint &center) noexcept;
    void startFly(const SkPoint &local) noexcept;
    SkPoint m_lastDragPos {};     // Latest pointer position seen during the drag (surface coordinates)
    bool m_lastDragPosValid { false };

    // Launch feedback, by app id.
    std::unordered_map<std::string, std::unique_ptr<LaunchBounce>> m_bounces;

    bool m_autoHide { true };
    bool m_dndInside { false };   // A drag & drop session is over the dock (from any client)
    bool m_trashTarget { false }; // Files (or one of the dock's apps) are being dragged over the trash
    bool m_appOverTrash { false }; // The app being dragged is over the trash: dropped there, it leaves the dock
    bool m_pointerInside { false };
    SkPoint m_restPos { -1e9f, -1e9f }; // Where the pen was when m_showTimer started
    bool m_exposeShown { false };
    bool m_autoHideSetting { true }; // m_autoHide is the effective one (also while fullscreen)
    bool m_fullscreen { false };
    void applyAutoHide() noexcept;

    // 0 = hidden, 1 = shown
    Float64 m_progress { 0.0 };
    std::optional<SkIRect> m_reportedRect; // See reportRect()
    std::optional<Int32> m_bottomMargin; // As last set (setProgress())
    Float64 m_from { 0.0 };
    Float64 m_to { 0.0 };

    // Context menu (reused) and its rows (rebuilt each time it opens).
    std::unique_ptr<MTooltip> m_menu;
    std::unique_ptr<MMenuView> m_menuView;
    std::vector<std::unique_ptr<MMenuItem>> m_menuItems;

    /*
     * Hover labels: a tooltip (with background blur) over the hovered item: a text, or the windows
     * of a group of tabs (the icon and title of each). Two of them, so
     * switching items maps the new label before unmapping the old one (no gap or flicker).
     */
    struct HoverLabel
    {
        HoverLabel() noexcept;
        MTooltip tooltip;
        AKText text { "", &tooltip };

        struct Row
        {
            Row(AKNode *parent) noexcept;
            AKContainer box;
            AKImageFrame icon { &box };
            AKText title { "", &box };
        };

        AKContainer list { YGFlexDirectionColumn, false, &tooltip };
        std::vector<std::unique_ptr<Row>> rows;

        void setText(const std::string &text) noexcept;
        void setWindows(const Shelf::TabGroup &group) noexcept;
        CZWeak<DockItem> item;
    };

    std::unique_ptr<HoverLabel> m_labels[2];
    UInt32 m_activeLabel { 0 };
    CZTimer m_labelHideTimer;

    CZCubicBezier m_ease { DOCK_EASE[0], DOCK_EASE[1], DOCK_EASE[2], DOCK_EASE[3] };
    CZLinearAnimation m_slide;
    CZTimer m_showTimer;
};

#endif // DOCK_H
