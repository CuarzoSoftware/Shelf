#include <CZ/Core/CZEase.h>
#include <Surfaces/Dock.h>
#include <Core/FolderStack.h>
#include <Nodes/DockFrame.h>
#include <Core/Log.h>
#include <Core/Shelf.h>
#include <Surfaces/LaunchBounce.h>
#include <Surfaces/DockPoof.h>
#include <CZ/Marco/Extensions/MForeignToplevel.h>
#include <CZ/Marco/MScreen.h>
#include <CZ/AK/AKScene.h>
#include <CZ/AK/AKTheme.h>
#include <CZ/Core/CZBorderRadius.h>
#include <CZ/Core/Events/CZEvent.h>
#include <CZ/Core/Events/CZLayoutEvent.h>
#include <CZ/Core/Events/CZPointerButtonEvent.h>
#include <CZ/XDG/XDGUri.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unistd.h>
#include <unordered_map>
#include <CZ/AK/AKApp.h>
#include <CZ/XDG/XDGKit.h>
#include <CZ/XDG/XDGDesktopEntry.h>
#include <CZ/XDG/XDGGPU.h>
#include <filesystem>

Dock::Dock(MScreen &screen) noexcept :
    MLayerSurface(),
    m_labelHideTimer([this](CZTimer *) { hideLabels(); }),
    m_slide(DOCK_SLIDE_MS,
        [this](CZAnimation *a) { setProgress(m_from + (m_to - m_from) * m_ease(a->value())); },
        [this](CZAnimation *) { setProgress(m_to); }),
    m_showTimer([this](CZTimer *) { show(); })
{
    setBlurMaterial(MBlurMaterial::Dock);
    // The empty slot for dropped .desktop files (see openPinGap()): never takes input.
    {
        m_pinGap.setPassive();
        m_pinGapAnim.setDuration(DOCK_PIN_GAP_MS);
        m_pinGapAnim.onUpdate.subscribe(this, [this](CZAnimation *a){
            setPinGapProgress(m_pinGapFrom + (m_pinGapTo - m_pinGapFrom) * SkScalar(CZEase::OutCubic(a->value())));
        });
        m_pinGapAnim.onFinish.subscribe(this, [this](CZAnimation*){
            setPinGapProgress(m_pinGapTo);

            // Closed: out of the dock.
            if (m_pinGapTo <= 0.f && !m_pinGapHeld)
            {
                m_pinGap.setParent(nullptr);
                m_pinGapOpen = false;
            }
        });
    }

    screen.userData = this;
    setScreen(&screen);
    setScope("cz-shelf-dock");
    setLayer(Layer::Overlay); // Crystals draws it above every other overlay surface (its shell layer)
    setKeyboardInteractivity(KeyboardInteractivity::None);
    setAnchor(CZEdgeBottom);

    // The central node is the dock rect, sized by its content. Transparent so the compositor's
    // background blur shows through (the fill is DockBackground's), rounded so both the content
    // and the blur mask are.
    setColor(CZAdaptiveColor(0x00000000));
    layout().setWidthAuto();
    layout().setHeightAuto();
    // Center the items when the dock is held at its minimum width (see applyMetrics()).
    layout().setAlignItems(YGAlignCenter);
    layout().setJustifyContent(YGJustifyCenter);
    setDecorations(std::make_unique<DockFrame>());

    // The items' hit areas reach below the dock rect, down to the screen bottom (see
    // updateHitAreas()): nothing is clipped to it (its rounded corners are masks)
    enableChildrenClipping(false);

    background.layout().setPositionType(YGPositionTypeAbsolute);
    background.layout().setPosition(YGEdgeLeft, 0.f);
    background.layout().setPosition(YGEdgeTop, 0.f);
    background.layout().setWidthPercent(100.f);
    background.layout().setHeightPercent(100.f);

    // [running apps] | [minimized windows][trash]
    items.layout().setAlignItems(YGAlignCenter);
    apps.layout().setAlignItems(YGAlignCenter);
    others.layout().setAlignItems(YGAlignCenter);

    for (auto &label : m_labels)
    {
        label = std::make_unique<HoverLabel>();

        // Once a label is about to be on screen (its first frame is committed), drop the other
        // (previous item's) one: never a frame without either.
        label->tooltip.onWillMap.subscribe(this, [this, l = label.get()]{
            for (auto &other : m_labels)
                if (other.get() != l)
                    other->tooltip.setMapped(false);
        });
    }

    m_trash = std::make_unique<DockItem>(GetShelf()->assets.trashIcon(GetShelf()->trashFull()), &others);
    GetShelf()->onTrashChanged.subscribe(this, [this]{
        m_trash->icon.setImage(GetShelf()->assets.trashIcon(GetShelf()->trashFull()));
    });
    m_trash->label = []{ return std::string("Trash"); };
    setupItem(*m_trash);
    m_trash->onClicked = []{ Shelf::OpenTrash(); };
    m_trash->onContextMenu = [this](const CZPointerButtonEvent &e){
        openMenu(*m_trash, e, [this](Dock &){ buildTrashMenu(); });
    };

    GetShelf()->onFoldersChanged.subscribe(this, [this]{ syncFolderItems(); });
    syncFolderItems();


    // Resolution, scale or rotation changes.
    screen.onPropsChanged.subscribe(this, [this](MScreen &, CZBitset<MScreen::Changes>){ fitToScreen(); });



    // Drag & drop over the dock (reordering apps).
    onDNDEnter.subscribe(this, [this](MDNDOffer &offer, const SkPoint &pos){
        // Files dragged to the screen edge: show the (auto-hidden) dock so they can reach the trash.
        m_dndInside = true;
        if (m_autoHide && !reordering())
        {
            m_showTimer.stop();
            show();
        }
        dragOver(offer, pos);
    });
    onDNDLeave.subscribe(this, [this](MDNDOffer &){ dndLeft(); });
    onDNDMotion.subscribe(this, [this](MDNDOffer &offer, const SkPoint &pos){ dragOver(offer, pos); });
    onDNDDrop.subscribe(this, [this](MDNDOffer &offer, const SkPoint &pos){ dropped(offer, pos); });

    GetShelf()->onWindowsChanged.subscribe(this, [this]{ rebuildItems(); });
    GetShelf()->onTabGroupsChanged.subscribe(this, [this]{
        if (reordering())
            m_rebuildPending = true;
        else
            syncMinimizedItems();
    });

    // A launched app started (it may show no window yet, e.g. it asks for a file first): it lands
    GetShelf()->onAppStarted.subscribe(this, [this](const std::string &appId){
        if (auto it { m_bounces.find(appId) }; it != m_bounces.end() && !it->second->attention)
            it->second->stop();
    });
    rebuildItems();
    applyMetrics();
    updateExclusiveZone();

    m_catcher = std::make_unique<DropCatcher>(*this, screen);

    // Pointer enter/leave/motion over the whole surface (i.e. its input region).
    scene().installEventFilter(this);

    setProgress(m_autoHide ? 0.0 : 1.0);
    setMapped(true);
}

void Dock::setTileSize(Int32 tile) noexcept
{
    m_preferredTile = DockMetrics::ClampTile(tile);
    fitToScreen();
}

Int32 Dock::screenWidth() const noexcept
{
    MScreen *s { screen() };

    if (!s)
        return 0;

    // Its logical width (xdg-output: right with fractional scaling too)
    return std::max(0, s->logicalSize().width());
}

Int32 Dock::availableWidth() const noexcept
{
    const Int32 width { screenWidth() };
    return width > 0 ? width - 2 * DOCK_SCREEN_SIDE_MARGIN : 0; // 0: unknown yet, no limit
}

void Dock::itemCounts(bool final, SkScalar &apps, SkScalar &others) const noexcept
{
    // Growing/shrinking items count by their scale (see DockItem::applySize()), the pin slot by its
    // progress: the width follows them as they animate
    apps = SkScalar(m_appItems.size() + deskSlots());

    others = 1.f + SkScalar(m_folderItems.size()); // The trash and the folders

    if (m_pinGapOpen && !final)
        (m_pinGapFolders ? others : apps) += m_pinGapProgress;

    for (const auto &item : m_minimizedItems)
        others += final ? (item->removing ? 0.f : 1.f) : item->itemScale();
}

SkScalar Dock::itemsWidth(const DockMetrics &m, SkScalar apps, SkScalar others) noexcept
{
    // Mirrors the layout: [padding][apps][gap][divider][gap][minimized windows + trash][padding]
    const auto row { [&m](SkScalar n) { return std::max(0.f, n * m.tile + (n - 1.f) * m.spacing); } };
    return 2 * m.paddingSide + row(apps) + m.spacing + m.dividerSlot + m.spacing + row(others);
}

SkScalar Dock::fitTile(SkScalar apps, SkScalar others) const noexcept
{
    // The largest size up to the preferred one that fits. Everything scales with the tile size, so
    // does the width: the one that fits exactly is found right away (fractional)
    const Int32 available { availableWidth() };
    const SkScalar preferred { SkScalar(m_preferredTile) };

    if (available <= 0)
        return preferred;

    const SkScalar atDefault { itemsWidth(DockMetrics::Make(DOCK_TILE_SIZE_DEFAULT), apps, others) };

    if (atDefault <= 0.f)
        return preferred;

    const SkScalar fits { DOCK_TILE_SIZE_DEFAULT * SkScalar(available) / atDefault };
    return std::clamp(std::min(preferred, fits), SkScalar(DOCK_TILE_SIZE_MIN), preferred);
}

void Dock::fitToScreen() noexcept
{
    // Called on every step of the items growing/shrinking too: a dock as wide as the screen keeps
    // its width meanwhile, its icons shrinking/growing smoothly
    SkScalar appsCount, othersCount;
    itemCounts(false, appsCount, othersCount);
    const SkScalar tile { fitTile(appsCount, othersCount) };

    if (std::fabs(tile - m_metrics.tile) < 0.001f)
        return;

    m_metrics = DockMetrics::Make(tile);
    applyMetrics();
    updateExclusiveZone();
    setProgress(m_progress); // The hidden/shown margins depend on the height
}

void Dock::applyMetrics() noexcept
{
    const DockMetrics &m { m_metrics };

    items.layout().setPadding(YGEdgeLeft, m.paddingSide);
    items.layout().setPadding(YGEdgeRight, m.paddingSide);
    items.layout().setPadding(YGEdgeTop, m.paddingTop);
    items.layout().setPadding(YGEdgeBottom, m.paddingBottom);
    items.layout().setGap(YGGutterColumn, m.spacing);
    apps.layout().setGap(YGGutterColumn, m.spacing);
    others.layout().setGap(YGGutterColumn, m.spacing);

    for (auto &item : m_appItems)
        item->setMetrics(m);

    for (auto &item : m_minimizedItems)
        item->setMetrics(m);

    m_trash->setMetrics(m);

    for (auto &item : m_folderItems)
        item->setMetrics(m);

    if (m_deskItem)
        m_deskItem->setMetrics(m);

    if (m_launchpadItem)
        m_launchpadItem->setMetrics(m);

    divider.setMetrics(m);
    setBorderRadius(CZBorderRadius::Make(Int32(std::lround(m.radius))));

    // Never narrower than the 9-patch frame can draw without its corners/shadows overlapping
    // (e.g. no apps running and nothing pinned). The items stay centered.
    layout().setMinWidth(m.minWidth);

    if (auto *frame { static_cast<DockFrame*>(decorations()) })
        frame->setDockGeometry(Int32(std::lround(m.height)), Int32(std::lround(m.radius)));

    if (m_pinGapOpen)
        sizePinGap();

    updateInputRegion();
    updateHitAreas();

    // The hidden/shown positions depend on the dock's size: applied again (e.g. hidden at startup
    // before the dock got its final size, leaving more of it on screen than DOCK_HIDDEN_VISIBLE)
    if (!m_slide.isRunning())
        setProgress(m_progress);
}

void Dock::rebuildItems() noexcept
{
    // Not while an app is being dragged (its item must survive): rebuilt when the drag ends.
    if (reordering())
    {
        m_rebuildPending = true;
        return;
    }

    auto *shelf { GetShelf() };
    auto &assets { shelf->assets };

    syncDeskItem();
    syncLaunchpadItem();
    m_appItems.clear();

    // Apps: activate the app's last used window (restoring it if minimized), or launch it if it has
    // none: pinned but not running, or running without windows (e.g. closed to the background,
    // launching it again shows its window: they're single instance).
    for (const auto &app : shelf->apps())
    {
        auto item { std::make_unique<DockItem>(assets.appIcon(app.appId), &apps) };
        item->setRunning(app.running());
        item->appId = app.appId;
        item->onClicked = [this, appId = app.appId]{
            for (const auto &a : GetShelf()->apps())
            {
                if (a.appId != appId)
                    continue;

                if (a.windows.empty())
                    launchApp(appId);
                else
                    GetShelf()->activateWindows(a.windows);

                return;
            }
        };
        item->label = [appId = app.appId]{ return GetShelf()->appName(appId); };
        setupItem(*item);
        DockItem *raw { item.get() };
        item->onDragStarted = [this, raw](const CZPointerButtonEvent &press){ startDrag(*raw, press); };
        item->onContextMenu = [this, raw, appId = app.appId](const CZPointerButtonEvent &e){
            openMenu(*raw, e, [this, appId](Dock &){ buildAppMenu(appId); });
        };
        item->setMetrics(m_metrics);

        // An app flying back to its slot (dropped away from the dock) lands on the new item.
        if (m_fly && m_fly->appId() == app.appId)
            m_fly->setItem(item.get());

        // Keep bouncing over the new item; land once the app shows a window.
        if (auto bounce { m_bounces.find(app.appId) }; bounce != m_bounces.end())
        {
            bounce->second->setItem(item.get());

            if (!app.windows.empty() && !bounce->second->attention)
                bounce->second->stop();
        }

        m_appItems.emplace_back(std::move(item));
    }

    // An open pin slot stays where it was (the new items were appended after it).
    if (m_pinGapOpen)
        placePinGap();

    syncMinimizedItems();
}

void Dock::syncMinimizedItems() noexcept
{
    auto *shelf { GetShelf() };
    auto &assets { shelf->assets };

    // Minimized windows: a generic window with the app's icon on top. Clicking restores it. Items
    // are kept across rebuilds so they can grow in / shrink out while the compositor animates the
    // window into / out of them.
    const auto &minimized { shelf->minimized() };

    for (auto &item : m_minimizedItems)
    {
        if (item->removing || (item->tabGroup != 0 && shelf->tabGroup(item->tabGroup)) || (item->window && std::find(minimized.begin(), minimized.end(), item->window.get()) != minimized.end()))
            continue;

        // Restored or closed: shrink out, then drop it.
        item->removing = true;
        item->animateItemScale(0.f, [this, raw = item.get()]{
            CZTimer::OneShot(0, [this, weak = CZWeak<DockItem>(raw)](CZTimer *){
                if (!weak) return;
                std::erase_if(m_minimizedItems, [&weak](const auto &i){ return i.get() == weak.get(); });
                fitToScreen();
                reportThumbnailRects(); // Its window now gets the next free slot
            });
        });
    }

    for (MForeignToplevel *window : minimized)
    {
        const bool exists { std::any_of(m_minimizedItems.begin(), m_minimizedItems.end(),
            [window](const auto &i){ return !i->removing && i->window == window; }) };

        if (exists)
            continue;

        auto item { std::make_unique<DockItem>(assets.windowIcon(), &others) };
        item->window.reset(window);
        item->setBadge(Shelf::IsDeskWindow(*window) ? assets.deskIcon() : assets.appIcon(GetShelf()->appIdOf(*window)));

        // A small version of the window (the compositor's, title bar included) under the app icon.
        // Kept as the generic window icon if the compositor can't capture it.
        window->captureImage([weak = CZWeak<DockItem>(item.get())](std::shared_ptr<RImage> image){
            if (weak && image && !weak->removing)
                weak->icon.setImage(image);
        });
        item->onClicked = [window = CZWeak<MForeignToplevel>(window)]{
            if (!window) return;
            window->setMinimized(false);
            window->activate();
        };
        item->label = [w = CZWeak<MForeignToplevel>(window)]{
            if (!w) return std::string {};
            return w->props().title.empty() ? GetShelf()->appName(GetShelf()->appIdOf(*w)) : w->props().title;
        };
        setupItem(*item);
        DockItem *raw { item.get() };
        item->onContextMenu = [this, raw, window](const CZPointerButtonEvent &e){
            openMenu(*raw, e, [this, window](Dock &){ buildWindowMenu(window); });
        };

        addMinimizedItem(std::move(item));
    }

    // Minimized groups of tabs: one for all their windows. Clicking brings the group back
    for (const auto &group : shelf->tabGroups())
    {
        const auto it { std::find_if(m_minimizedItems.begin(), m_minimizedItems.end(),
            [&group](const auto &i){ return !i->removing && i->tabGroup == group.id; }) };

        if (it != m_minimizedItems.end())
        {
            updateTabGroupTile(**it);
            continue;
        }

        auto item { std::make_unique<DockItem>(nullptr, &others) };
        DockItem *raw { item.get() };
        const UInt32 id { group.id };
        item->tabGroup = id;
        item->onColorSchemeChanged.subscribe(raw, [this, raw](CZColorScheme){ updateTabGroupTile(*raw); });
        item->onClicked = [id]{ GetShelf()->restoreTabGroup(id); };
        item->onContextMenu = [this, raw, id](const CZPointerButtonEvent &e){
            openMenu(*raw, e, [id](Dock &dock){ dock.buildTabGroupMenu(id); });
        };
        setupItem(*item);
        updateTabGroupTile(*item);
        addMinimizedItem(std::move(item));
    }

    // More/fewer items: shrink to fit the screen, or grow back towards the preferred size.
    fitToScreen();
    updateHitAreas();
    reportThumbnailRects();
}

void Dock::addMinimizedItem(std::unique_ptr<DockItem> item) noexcept
{
    item->setMetrics(m_metrics);
    item->setItemScale(0.f);
    item->onScaleChanged = [this]{ fitToScreen(); };
    item->insertBefore(m_trash.get());
    item->animateItemScale(1.f);
    m_minimizedItems.emplace_back(std::move(item));
}

void Dock::updateTabGroupTile(DockItem &item) noexcept
{
    const Shelf::TabGroup *group { GetShelf()->tabGroup(item.tabGroup) };

    if (!group)
        return;

    // One icon for each app, the first ones in the order of the tabs
    std::vector<std::shared_ptr<RImage>> icons;

    for (const auto &window : group->windows)
        if (auto icon { GetShelf()->assets.appIcon(window.appId) }; icon && icons.size() < Assets::TabsMaxIcons &&
            std::find(icons.begin(), icons.end(), icon) == icons.end())
            icons.push_back(icon);

    // Titles aren't shown in it: they may change often
    std::string key { std::to_string(group->windows.size()) + (item.colorScheme() == CZColorScheme::Dark ? "d" : "l") };

    for (const auto &icon : icons)
        key += " " + std::to_string(reinterpret_cast<uintptr_t>(icon.get()));

    if (key == item.tileKey)
        return;

    item.tileKey = key;
    item.icon.setDrawer([this, icons, count = group->windows.size(), scheme = item.colorScheme()](Int32 pixels, Int32 scale){
        return GetShelf()->assets.tabsIcon(icons, count, scheme, pixels, Int32(std::lround(m_metrics.tile * scale)));
    });
}

void Dock::suggestedSizeChanged()
{
    // The dock sizes itself from its content; the compositor only echoes that size back.
}

void Dock::layoutEvent(const CZLayoutEvent &event)
{
    MLayerSurface::layoutEvent(event);

    if (event.changes.has(CZLayoutChangeSize))
    {
        updateInputRegion();

        // See applyMetrics(): the hidden position follows the laid out size
        if (!m_slide.isRunning())
            setProgress(m_progress);
    }

    // Size, tile size or position changes move the thumbnail slots.
    reportThumbnailRects();
    reportRect();
}

Int32 Dock::shownMargin() const noexcept
{
    // The surface extends below the dock by the frame's bottom margin: leave the gap on screen.
    return -(DockFrame::BaseMargins().fBottom - DOCK_SCREEN_GAP);
}

Int32 Dock::hiddenMargin() const noexcept
{
    // The dock rect as laid out (it may be a few units taller than the metrics): only
    // DOCK_HIDDEN_VISIBLE units of it remain on screen
    const Float32 laidOut { layout().calculatedHeight() };
    const Int32 height { std::isnan(laidOut) ? Int32(std::lround(m_metrics.height))
                                             : std::max(Int32(std::lround(m_metrics.height)), Int32(std::lround(laidOut))) };
    return -(height + DockFrame::BaseMargins().fBottom - DOCK_HIDDEN_VISIBLE);
}

void Dock::reportRect(bool always) noexcept
{
    SkIRect rect { SkIRect::MakeEmpty() };

    // Where it's heading, not each step of the slide
    if (const SkISize screenSize { screen() ? screen()->logicalSize() : SkISize::MakeEmpty() };
        !screenSize.isEmpty() && (m_slide.isRunning() ? m_to : m_progress) > 0.0)
    {
        const Float32 width { layout().calculatedWidth() }, height { layout().calculatedHeight() };

        if (width > 0.f && height > 0.f) // Not laid out yet: NaN
            rect = SkIRect::MakeXYWH(Int32(std::lround((screenSize.width() - width) / 2.f)),
                                     Int32(std::lround(screenSize.height() - DOCK_SCREEN_GAP - height)),
                                     Int32(std::lround(width)), Int32(std::lround(height)));
    }

    if (!screen() || (!always && m_reportedRect == rect))
        return;

    m_reportedRect = rect;
    GetShelf()->reportDockRect(screen()->props().name, rect);
}

void Dock::updateInputRegion() noexcept
{
    // Surface-local: the dock rect, extended down to the bottom of the surface (below the screen
    // edge while shown). The shadow margins and the headroom above take no input.
    auto *frame { static_cast<DockFrame*>(decorations()) };
    const SkIRect m { frame ? frame->margins() : DockFrame::BaseMargins() };
    const Int32 width { std::max(1, Int32(layout().calculatedWidth())) };
    SkRegion region { SkIRect::MakeXYWH(m.fLeft, m.fTop, width, Int32(std::lround(m_metrics.height)) + m.fBottom) };
    setCustomInputRegion(&region);
}

void Dock::updateHitAreas() noexcept
{
    // [padding][apps][gap][divider][gap][others][padding]: the items share the gaps between them
    // halfway; the ones at the ends take the padding, the ones next to the divider their gap to it
    // (the divider keeps its slot). Vertically: the dock's top padding and everything below the
    // icons, down to the bottom of the surface (below the screen edge while shown).
    const DockMetrics &m { m_metrics };
    auto *frame { static_cast<DockFrame*>(decorations()) };
    const Int32 below { Int32(std::ceil(m.paddingBottom)) + (frame ? frame->margins().fBottom : DockFrame::BaseMargins().fBottom) };
    const Int32 spacing { Int32(std::ceil(m.spacing)) };
    const Int32 paddingSide { Int32(std::ceil(m.paddingSide)) };
    const Int32 paddingTop { Int32(std::ceil(m.paddingTop)) };
    const Int32 half { spacing / 2 };

    for (AKContainer *group : { &apps, &others })
    {
        std::vector<DockItem*> list;

        for (AKNode *node : group->children())
            if (auto *item { dynamic_cast<DockItem*>(node) })
                list.push_back(item);

        for (size_t i = 0; i < list.size(); i++)
        {
            const bool first { i == 0 }, last { i + 1 == list.size() };
            const Int32 left { first ? (group == &apps ? paddingSide : spacing) : half };
            const Int32 right { last ? (group == &apps ? spacing : paddingSide) : spacing - half };
            list[i]->setHitExtents(left, paddingTop, right, below);
        }
    }
}

void Dock::updateExclusiveZone() noexcept
{
    // Auto-hide reserves nothing. Otherwise reserve the dock and its gap: the zone counts from the
    // anchored edge including the (negative) bottom margin, so add back the part below the screen.
    // The setting, not the fullscreen auto-hide (see setFullscreen()): the desktop's windows keep their size.
    // Sliding down lowers the margin, which the zone counts too: add that back while hidden for a
    // fullscreen workspace, so the area left to windows stays the same.
    if (m_autoHideSetting)
        setExclusiveZone(0);
    else
        setExclusiveZone(Int32(std::ceil(m_metrics.height)) + DockFrame::BaseMargins().fBottom + shownMargin() - m_bottomMargin.value_or(shownMargin()));
}

void Dock::setAutoHide(bool enabled) noexcept
{
    if (m_autoHideSetting == enabled)
        return;

    m_autoHideSetting = enabled;
    updateExclusiveZone();
    applyAutoHide();
}

void Dock::setFullscreen(bool fullscreen) noexcept
{
    if (m_fullscreen == fullscreen)
        return;

    m_fullscreen = fullscreen;
    applyAutoHide();
}

void Dock::applyAutoHide() noexcept
{
    const bool enabled { m_autoHideSetting || m_fullscreen };

    if (m_autoHide == enabled)
        return;

    m_autoHide = enabled;

    if (!m_autoHide)
        show();
    else if (!m_pointerInside && !divider.dragging() && !menuOpen())
        hide(); // (if a menu is open, menuClosed() hides it)
}

void Dock::show() noexcept
{
    m_showTimer.stop();
    animateTo(1.0);
}

void Dock::setExposeShown(bool shown) noexcept
{
    if (m_exposeShown == shown)
        return;

    m_exposeShown = shown;

    if (shown)
        show();
    else if (m_autoHide && !m_pointerInside && !divider.dragging() && !menuOpen() && !reordering() && !m_fly)
        hide();
}

void Dock::hide() noexcept
{
    // Kept while Exposé shows (see setExposeShown())
    if (m_exposeShown)
        return;

    m_showTimer.stop();
    hideLabels();
    animateTo(0.0);
}

void Dock::dividerDragEnded(bool resized) noexcept
{
    // Keep the final size (saved, and applied to the docks on the other screens too). Dragging past
    // the screen width is capped, so the size actually reached is what's kept.
    if (resized)
        GetShelf()->setTileSize(Int32(std::lround(m_metrics.tile)));

    // The pointer may have been released outside the dock: hide now that the drag is over.
    // An auto-hiding dock stays up until the app lands (the flight is drawn relative to it).
    if (m_autoHide && !m_pointerInside && !m_fly)
        hide();
}

void Dock::animateTo(Float64 target) noexcept
{
    if (m_slide.isRunning() ? m_to == target : m_progress == target)
        return;

    // Start from wherever the dock is (e.g. reversing mid-slide), taking a proportional time.
    m_slide.pause();
    m_from = m_progress;
    m_to = target;
    m_slide.setDuration(std::max<UInt32>(1, UInt32(std::lround(DOCK_SLIDE_MS * std::fabs(m_to - m_from)))));
    m_slide.reset();
    reportRect();
}

void Dock::setProgress(Float64 progress) noexcept
{
    m_progress = std::clamp(progress, 0.0, 1.0);

    const Int32 bottom { Int32(std::lround(hiddenMargin() + (shownMargin() - hiddenMargin()) * m_progress)) };
    setMargin(SkIRect::MakeLTRB(0, 0, 0, bottom));

    if (m_bottomMargin != bottom)
    {
        m_bottomMargin = bottom;
        updateExclusiveZone();
    }

    // Fully hidden: nothing is drawn (and no blur requested) on the strip left on screen, which is
    // only there to catch the pointer.
    const SkScalar opacity { m_progress > 0.0 ? 1.f : 0.f };
    background.setOpacity(opacity);

    if (auto *frame { static_cast<DockFrame*>(decorations()) })
        frame->setFrameOpacity(opacity);

    reportRect();
}

bool Dock::eventFilter(const CZEvent &event, CZObject &target) noexcept
{
    CZ_UNUSED(target)

    switch (event.type())
    {
    case CZEvent::Type::PointerEnter:
    case CZEvent::Type::TabletToolEnter:
        m_pointerInside = true;

        if (m_slide.isRunning() && m_to == 0.0)
            show(); // Re-entered while hiding: come back right away
        else if (m_progress < 1.0 && !m_slide.isRunning())
            m_showTimer.start(DOCK_SHOW_DELAY_MS);
        break;
    case CZEvent::Type::PointerMove:
    case CZEvent::Type::TabletToolMove:
    {
        // Like macOS, the hidden dock only opens once the pointer rests on the edge. A pen in the
        // air is never completely still.
        const SkPoint pos { AKApp::Get()->pointer().pos() };
        const bool still { event.isTabletEvent() && SkPoint::Distance(pos, m_restPos) <= 3.f };

        if (still)
            break;

        m_restPos = pos;

        if (m_pointerInside && m_progress == 0.0 && !m_slide.isRunning())
            m_showTimer.start(DOCK_SHOW_DELAY_MS);
        break;
    }
    case CZEvent::Type::PointerLeave:
    case CZEvent::Type::TabletToolLeave:
        m_pointerInside = false;
        m_showTimer.stop();
        hideLabels();

        // Don't hide in the middle of a resize drag (see dividerDragEnded()), while a context
        // menu is open (see menuClosed()) or while an app is being dragged (see endDrag()).
        if (m_autoHide && !divider.dragging() && !menuOpen() && !reordering() && !m_fly)
            hide();
        break;
    default:
        break;
    }

    return false;
}

/* ----------------------------------------- Minimize ----------------------------------------- */

void Dock::reportThumbnailRects() noexcept
{
    /*
     * Every window gets the rect of its minimized thumbnail, so the compositor knows where to animate
     * it to as soon as it's minimized (before the dock even creates the item):
     *  - Minimized windows: their item's final slot.
     *  - Other windows: the slot a new item would take (after the current ones, before the trash).
     *  - Windows being restored keep their item's rect until it's gone (the restore animation starts
     *    there).
     *
     * A window has a single rect: only the dock on the first screen reports it.
     */
    const auto &screens { GetShelf()->marco->screens() };

    if (screens.empty() || screen() != screens.front())
        return;

    Int32 count { 0 };

    for (const auto &item : m_minimizedItems)
        if (!item->removing)
            count++;

    const auto send { [this](MForeignToplevel *window, const SkIRect &rect) {
        if (window && !rect.isEmpty() && (window->rect() != rect || window->surface() != this))
            window->setRect(*this, rect);
    }};

    Int32 index { 0 };

    for (const auto &item : m_minimizedItems)
    {
        if (item->removing)
            continue;

        const SkIRect rect { thumbnailRect(index++, count) };

        if (item->tabGroup == 0)
            send(item->window, rect);
        else if (!rect.isEmpty() && item->reportedRect != rect)
        {
            item->reportedRect = rect;
            GetShelf()->reportTabGroupRect(item->tabGroup, rect);
        }
    }

    const SkIRect next { thumbnailRect(count, count + 1) };

    for (MForeignToplevel *window : GetShelf()->windows())
    {
        const bool hasItem { std::any_of(m_minimizedItems.begin(), m_minimizedItems.end(),
            [window](const auto &i){ return i->window == window; }) };

        if (!hasItem)
            send(window, next);
    }
}

SkIRect Dock::thumbnailRect(Int32 index, Int32 count) const noexcept
{
    /*
     * Where minimized item `index` (of `count`) will be once fully grown and the dock has
     * re-centered, in this surface's current coordinates. The compositor animates the window
     * towards it while the item may still be growing. Mirrors the layout, like itemsWidth(), with
     * the tile size it'll have then (smaller if the dock is as wide as the screen, see fitToScreen()).
     */
    SkScalar appsCount, othersCount;
    itemCounts(true, appsCount, othersCount);
    othersCount = SkScalar(count + 1);
    const DockMetrics m { DockMetrics::Make(fitTile(appsCount, othersCount)) };
    const auto row { [&m](SkScalar n) { return std::max(0.f, n * m.tile + (n - 1.f) * m.spacing); } };

    const SkScalar apps { row(appsCount) };
    const SkScalar width { itemsWidth(m, appsCount, othersCount) };
    const SkScalar dockWidth { std::max(width, m.minWidth) };

    // Left of the item inside the (final) dock rect; the items are centered in it.
    const SkScalar x { (dockWidth - width) / 2 + m.paddingSide + apps + m.spacing + m.dividerSlot + m.spacing + index * (m.tile + m.spacing) };

    // The surface is centered on the screen: when its width changes it moves by half the change.
    // Its height doesn't change (see DockFrame::setDockGeometry()): the dock rect's top moves by
    // the change of its height.
    const SkIRect &frame { worldRect() }; // The dock rect, in surface coordinates
    const SkScalar shift { (frame.width() - dockWidth) / 2 };
    const SkScalar top { frame.y() + std::round(m_metrics.height) - std::round(m.height) + m.paddingTop };
    const Int32 tile { Int32(std::lround(m.tile)) };

    return SkIRect::MakeXYWH(Int32(std::lround(frame.x() + shift + x)), Int32(std::lround(top)), tile, tile);
}

/* ------------------------------------ Reordering (DND) ------------------------------------ */

void Dock::startDrag(DockItem &item, const CZPointerButtonEvent &press) noexcept
{
    if (reordering() || menuOpen())
        return;

    // An app, or a folder (moved among the folders only)
    const bool folder { !item.folder.empty() };
    auto &items { folder ? m_folderItems : m_appItems };
    auto it { std::find_if(items.begin(), items.end(), [&item](const auto &i){ return i.get() == &item; }) };

    if (it == items.end())
        return;

    if (!m_dnd)
    {
        m_dnd = std::make_unique<MDND>();
        m_dndIcon = std::make_unique<DockIcon>(nullptr, m_dnd.get());
        m_dndIcon->layout().setPositionType(YGPositionTypeAbsolute);
        m_dnd->onFinished.subscribe(this, [this]{ endDrag(); });

        // Once the drag icon is about to be on screen: hide the item's icon (its slot stays, empty)
        // and the hover label, so there's never a frame without the icon.
        m_dnd->onWillMap.subscribe(this, [this]{
            hideLabels();

            if (m_dragItem && !(m_fly && m_fly->appId() == m_dragAppId))
                m_dragItem->icon.setIconOpacity(0.f);
        });
        m_dnd->onCancelled.subscribe(this, [this]{ endDrag(); });

        // Other clients (e.g. file managers) get the desktop file. The dock itself doesn't need the
        // data (it already knows what is being dragged), so nothing is written for its own type.
        m_dnd->onSend = [this](const std::string &mimeType, Int32 fd){
            if (mimeType != "text/uri-list")
                return;

            auto entry { GetShelf()->xdgkit ? GetShelf()->xdgkit->desktopEntry(m_dragAppId) : nullptr };

            if (!entry)
                return;

            const std::string uri { XDGUri::List({ entry->path }) };
            [[maybe_unused]] const auto written { write(fd, uri.data(), uri.size()) };
        };
    }

    const std::string appId { folder ? FolderDragId(item.folder) : item.appId };

    // The icon under the pointer exactly where it was grabbed, with its shadow: the drag surface
    // extends past the icon by the shadow's margin (DockIcon draws it outside its node).
    const Int32 tile { Int32(std::lround(m_metrics.tile)) };
    m_dndPad = DockIcon::MarginFor(tile);
    m_dndIcon->setShadowMargin(m_dndPad);
    m_dndIcon->setImage(folder ? item.icon.image() : GetShelf()->assets.appIcon(appId));
    m_dndIcon->layout().setPosition(YGEdgeLeft, m_dndPad);
    m_dndIcon->layout().setPosition(YGEdgeTop, m_dndPad);
    m_dndIcon->layout().setWidth(tile);
    m_dndIcon->layout().setHeight(tile);
    m_dnd->layout().setWidth(tile + 2 * m_dndPad);
    m_dnd->layout().setHeight(tile + 2 * m_dndPad);
    const SkIRect iconRect { item.icon.worldRect() };
    const SkPoint pointer { AKApp::Get()->pointer().pos() };
    m_dnd->setHotspot(SkIPoint::Make(
        m_dndPad + std::clamp(Int32(pointer.x()) - iconRect.x(), 0, tile),
        m_dndPad + std::clamp(Int32(pointer.y()) - iconRect.y(), 0, tile)));

    std::vector<std::string> mimeTypes { DOCK_APP_MIME_TYPE };

    // Not a folder's: dropped in a file manager, it would be moved there
    if (!folder && GetShelf()->xdgkit && GetShelf()->xdgkit->desktopEntry(appId))
        mimeTypes.emplace_back("text/uri-list");

    m_dragAppId = appId;

    if (!m_dnd->start(*this, press, mimeTypes, CZBitset<MDNDOffer::Action>(MDNDOffer::Move | MDNDOffer::Copy)))
        return;

    m_dragItem.reset(&item);
    m_dragFolder = folder;
    m_dragStartIndex = size_t(it - items.begin());
    m_droppedOnDock = false;
    GetShelf()->setAppDragging(true);

    // Its slot stays (empty) where it would be dropped: the icon is hidden once the drag icon shows
    // (see the onWillMap handler above).
}

bool Dock::overTrash(MDNDOffer &offer, const SkPoint &pos) const noexcept
{
    // Files (from any client) over the trash tile. Apps being reordered can't be trashed.
    return !reordering() && m_trash && offer.hasMimeType("text/uri-list") &&
           SkRect::Make(m_trash->worldRect()).contains(pos.x(), pos.y());
}

void Dock::setTrashTarget(bool target) noexcept
{
    if (m_trashTarget == target)
        return;

    // Darkened while it would take the drop, like the macOS Dock.
    m_trashTarget = target;
    m_trash->setDropTarget(target);
}

void Dock::dndLeft() noexcept
{
    m_dndInside = false;
    m_appOverTrash = false;
    setTrashTarget(false);

    if (!m_pinGapHeld)
        closePinGap(true);

    if (m_autoHide && !m_pointerInside && !reordering() && !menuOpen() && !divider.dragging())
        hide();
}

void Dock::dragOver(MDNDOffer &offer, const SkPoint &pos) noexcept
{
    if (overTrash(offer, pos))
    {
        offer.accept("text/uri-list");
        offer.setActions(MDNDOffer::Move, MDNDOffer::Move);
        setTrashTarget(true);
        return;
    }

    // One of the dock's apps over the trash: dropped there, it leaves the dock (see endDrag())
    if (reordering() && m_trash && offer.hasMimeType(DOCK_APP_MIME_TYPE) &&
        SkRect::Make(m_trash->worldRect()).contains(pos.x(), pos.y()))
    {
        offer.accept(DOCK_APP_MIME_TYPE);
        offer.setActions(MDNDOffer::Move, MDNDOffer::Move);
        m_lastDragPos = pos;
        m_lastDragPosValid = true;
        m_appOverTrash = true;
        setTrashTarget(true);
        return;
    }

    m_appOverTrash = false;
    setTrashTarget(false);

    // Files from other apps: a single application .desktop file (not in the dock yet) is pinned
    // where dropped, an empty slot opening there. Copied: the source must never delete it. Nothing
    // else is accepted outside the trash, nor anywhere past the divider.
    if (isFileDrag(offer))
    {
        m_fileDragPos = pos;
        peekFiles(offer);

        if (!overOthers(pos) && !pinnableAppId().empty())
        {
            offer.accept("text/uri-list");
            offer.setActions(MDNDOffer::Copy, MDNDOffer::Copy);
            openPinGap(size_t(std::clamp(appSlotAt(pos), 0, Int32(pinnedCount()))));
            return;
        }

        // Folders past the divider: kept in the dock where dropped, a slot opening there. Copied:
        // the source must never delete them
        if (overOthers(pos) && droppableFolders())
        {
            offer.accept("text/uri-list");
            offer.setActions(MDNDOffer::Copy, MDNDOffer::Copy);
            openPinGap(folderSlotAt(pos), true);
            return;
        }

        closePinGap(true);

        offer.accept("");
        return;
    }

    closePinGap(true);

    // Otherwise only our own apps can be dropped here.
    if (!reordering() || !offer.hasMimeType(DOCK_APP_MIME_TYPE))
    {
        offer.accept("");
        return;
    }

    offer.accept(DOCK_APP_MIME_TYPE);
    offer.setActions(MDNDOffer::Move, MDNDOffer::Move);
    m_lastDragPos = pos;
    m_lastDragPosValid = true;

    if (m_dragFolder)
        moveDraggedItemTo(folderSlotAt(pos));
    else
        moveDraggedItemTo(size_t(std::clamp(appSlotAt(pos), 0, Int32(m_appItems.size()) - 1)));
}

Int32 Dock::appSlotAt(const SkPoint &pos) const noexcept
{
    // All app slots are the same size.
    const DockMetrics &m { m_metrics };
    const SkScalar start { SkScalar(apps.worldRect().x() + deskSlots() * (m.tile + m.spacing)) }; // After Desk's tile
    return Int32(std::floor((pos.x() - start + m.spacing * 0.5f) / SkScalar(m.tile + m.spacing)));
}

size_t Dock::pinnedCount() const noexcept
{
    size_t n { 0 };

    while (n < m_appItems.size() && GetShelf()->isPinned(m_appItems[n]->appId))
        n++;

    return n;
}

void Dock::setPinGapProgress(SkScalar progress) noexcept
{
    // Grows from nothing to a tile plus its spacing (the negative margin cancels the row's gap, so
    // a closed slot takes no room at all).
    m_pinGapProgress = progress;
    sizePinGap();
    fitToScreen(); // It widens the dock too
}

void Dock::sizePinGap() noexcept
{
    const DockMetrics &m { m_metrics };
    m_pinGap.layout().setWidth(m_pinGapProgress * (m.tile + m.spacing));
    m_pinGap.layout().setHeight(m.tile);
    m_pinGap.layout().setMargin(YGEdgeRight, -m.spacing);
}

void Dock::placePinGap() noexcept
{
    // Among the folders: before the one at m_pinGapIndex, after the last one, or first past the divider
    if (m_pinGapFolders)
    {
        if (m_pinGapIndex < m_folderItems.size())
            m_pinGap.insertBefore(m_folderItems[m_pinGapIndex].get());
        else if (!m_folderItems.empty())
            m_pinGap.insertAfter(m_folderItems.back().get());
        else
            for (AKNode *child : others.children())
                if (child != &m_pinGap)
                {
                    m_pinGap.insertBefore(child);
                    break;
                }

        return;
    }

    // Before the app at m_pinGapIndex, or after the last one.
    if (m_pinGapIndex < m_appItems.size())
        m_pinGap.insertBefore(m_appItems[m_pinGapIndex].get());
    else if (!m_appItems.empty())
        m_pinGap.insertAfter(m_appItems.back().get());
}

void Dock::openPinGap(size_t index, bool folders) noexcept
{
    // Open in the other group: moved at once
    if (m_pinGapOpen && m_pinGapFolders != folders && !m_pinGapHeld)
        closePinGap(false);

    auto &items { folders ? m_folderItems : m_appItems };

    if (!m_pinGapOpen)
    {
        m_pinGapOpen = true;
        m_pinGapFolders = folders;
        m_pinGapIndex = index;
        m_pinGap.setParent(folders ? &others : &apps);
        placePinGap();
        setPinGapProgress(0.f);
    }
    else if (index != m_pinGapIndex)
    {
        // FLIP, like moveDraggedItemTo(): the icons slide from where they were drawn.
        std::unordered_map<DockItem*, SkScalar> before;

        for (auto &item : items)
            before[item.get()] = item->layout().calculatedLeft();

        m_pinGapIndex = index;
        placePinGap();

        for (auto &i : items)
            i->slideFrom(0.f);

        scene().root()->layout().calculate();

        for (auto &i : items)
            i->slideFrom(before[i.get()] - i->layout().calculatedLeft());
    }

    // (Re)open.
    if (m_pinGapTo != 1.f || (!m_pinGapAnim.isRunning() && m_pinGapProgress < 1.f))
    {
        m_pinGapAnim.pause();
        m_pinGapFrom = m_pinGapProgress;
        m_pinGapTo = 1.f;
        m_pinGapAnim.reset();
    }
}

void Dock::closePinGap(bool animated) noexcept
{
    if (!m_pinGapOpen || m_pinGapHeld)
        return;

    if (!animated || m_pinGapProgress <= 0.f)
    {
        m_pinGapAnim.pause();
        m_pinGapTo = 0.f;
        setPinGapProgress(0.f);
        m_pinGap.setParent(nullptr);
        m_pinGapOpen = false;
        return;
    }

    if (m_pinGapTo == 0.f && m_pinGapAnim.isRunning())
        return;

    m_pinGapAnim.pause();
    m_pinGapFrom = m_pinGapProgress;
    m_pinGapTo = 0.f;
    m_pinGapAnim.reset();
}

bool Dock::isFileDrag(MDNDOffer &offer) const noexcept
{
    return !reordering() && offer.hasMimeType("text/uri-list") && !offer.hasMimeType(DOCK_APP_MIME_TYPE);
}

bool Dock::overOthers(const SkPoint &pos) const noexcept
{
    return pos.x() >= SkScalar(divider.worldRect().x());
}

void Dock::peekFiles(MDNDOffer &offer) noexcept
{
    if (m_peekOffer.get() == &offer)
        return;

    m_peekOffer.reset(&offer);
    m_peekDone = false;
    m_peekFiles.clear();
    m_peekAppId.clear();

    const UInt64 serial { ++m_peekSerial };
    CZWeak<Dock> self { this };

    offer.readFilesLater(false, [this, self, serial](std::vector<std::filesystem::path> files){
        if (!self.get() || serial != m_peekSerial)
            return;

        m_peekDone = true;
        m_peekFiles = std::move(files);

        // Only applications (not links or folders), see Shelf::pinDesktopFiles().
        if (m_peekFiles.size() == 1 && m_peekFiles[0].extension() == ".desktop" && XDGDesktopEntry::Load(m_peekFiles[0]))
            m_peekAppId = m_peekFiles[0].stem().string();

        // Still over the dock: open the slot now if it can be pinned.
        if (m_dndInside && m_peekOffer.get())
            dragOver(*m_peekOffer.get(), m_fileDragPos);
    });
}

std::string Dock::pinnableAppId() const noexcept
{
    if (!m_peekDone || m_peekAppId.empty() || inDock(m_peekAppId))
        return {};

    return m_peekAppId;
}

bool Dock::inDock(const std::string &appId) const noexcept
{
    return std::any_of(m_appItems.begin(), m_appItems.end(), [&appId](const auto &item){
        return !item->removing && item->appId == appId;
    });
}

void Dock::dropped(MDNDOffer &offer, const SkPoint &pos) noexcept
{
    if (overTrash(offer, pos))
    {
        offer.readFilesLater(true, [](std::vector<std::filesystem::path> files){
            if (GetShelf())
                GetShelf()->trashFiles(files);
        });
        dndLeft(); // No leave event follows a drop
        return;
    }

    if (isFileDrag(offer))
    {
        // Pinned only if accepted (see dragOver()): its list was read already.
        peekFiles(offer);

        if (overOthers(pos) && droppableFolders())
        {
            // Where the slot was opened. It stays open until the folder takes it.
            const auto files { m_peekFiles };
            size_t index { m_pinGapOpen && m_pinGapFolders ? m_pinGapIndex : folderSlotAt(pos) };
            offer.finish();
            m_pinGapHeld = m_pinGapOpen;
            dndLeft(); // No leave event follows a drop

            bool added { false };

            for (const auto &file : files)
                if (GetShelf()->addFolder(file, index))
                {
                    index++;
                    added = true;
                }

            m_pinGapHeld = false;
            closePinGap(!added); // Added: the new item is already in its place
            return;
        }

        if (overOthers(pos) || pinnableAppId().empty())
        {
            dndLeft(); // No leave event follows a drop
            return;
        }

        // Where the slot was opened. It stays open until the app takes it (or closes if it
        // couldn't be pinned).
        const size_t index { m_pinGapOpen ? m_pinGapIndex : size_t(std::clamp(appSlotAt(pos), 0, Int32(pinnedCount()))) };
        const auto files { m_peekFiles };
        offer.finish();
        m_pinGapHeld = m_pinGapOpen;
        dndLeft(); // No leave event follows a drop

        const bool pinned { GetShelf()->pinDesktopFiles(files, index) };
        m_pinGapHeld = false;
        closePinGap(!pinned); // Pinned: the new item is already in its place
        return;
    }

    if (!reordering() || !offer.hasMimeType(DOCK_APP_MIME_TYPE))
    {
        dndLeft();
        return;
    }

    dragOver(offer, pos);
    m_droppedOnDock = true;

    // Complete the session (the data itself isn't needed, see onSend).
    if (const Int32 fd { offer.receive(DOCK_APP_MIME_TYPE) }; fd >= 0)
        close(fd);

    offer.finish();
}

void Dock::moveDraggedItemTo(size_t index) noexcept
{
    // An app among the apps, or a folder among the folders
    auto &items { m_dragFolder ? m_folderItems : m_appItems };
    auto cur { std::find_if(items.begin(), items.end(), [this](const auto &i){ return i.get() == m_dragItem.get(); }) };

    if (cur == items.end() || size_t(cur - items.begin()) == index || index >= items.size())
        return;

    // FLIP: remember where every item is drawn, move the slot, then slide each item from its old
    // place to its new one.
    std::unordered_map<DockItem*, SkScalar> before;

    for (auto &item : items)
        before[item.get()] = item->layout().calculatedLeft();

    auto dragged { std::move(*cur) };
    items.erase(cur);
    items.insert(items.begin() + std::ptrdiff_t(index), std::move(dragged));

    DockItem *item { items[index].get() };

    if (index + 1 < items.size())
        item->insertBefore(items[index + 1].get());
    else if (index > 0)
        item->insertAfter(items[index - 1].get());

    for (auto &i : items)
        i->slideFrom(0.f);

    scene().root()->layout().calculate();

    for (auto &i : items)
        if (i.get() != m_dragItem.get())
            i->slideFrom(before[i.get()] - i->layout().calculatedLeft());

    updateHitAreas();
}

SkPoint Dock::screenOrigin() const noexcept
{
    // Anchored to the bottom edge only: horizontally centered, `margin().bottom` above the edge.
    const SkISize screen { m_catcher ? m_catcher->screenSize() : SkISize::MakeEmpty() };
    const SkISize size { surfaceSize() };
    return SkPoint::Make((screen.width() - size.width()) * 0.5f,
                         SkScalar(screen.height() - margin().fBottom - size.height()));
}

void Dock::setCatcherMapped(bool mapped) noexcept
{
    if (m_catcher)
        m_catcher->setMapped(mapped);
}

void Dock::catcherDragOver(MDNDOffer &offer, const SkPoint &screenPos) noexcept
{
    // Only the dock's own app drags: taken anywhere on the screen.
    if (!GetShelf()->appDragging() || !offer.hasMimeType(DOCK_APP_MIME_TYPE))
    {
        offer.accept("");
        return;
    }

    offer.accept(DOCK_APP_MIME_TYPE);
    offer.setActions(MDNDOffer::Move, MDNDOffer::Move);

    // Over this dock (of the app being dragged): reorder as if the dock got the motion itself.
    if (!reordering())
        return;

    const SkPoint origin { screenOrigin() };
    const SkPoint local { screenPos.x() - origin.x(), screenPos.y() - origin.y() };
    m_lastDragPos = local;
    m_lastDragPosValid = true;

    if (SkRect::Make(worldRect()).contains(local.x(), local.y()))
        dragOver(offer, local);
    else if (m_appOverTrash)
    {
        m_appOverTrash = false;
        setTrashTarget(false);
    }
}

void Dock::startFly(const SkPoint &local) noexcept
{
    // The icon as it was under the pointer (the drag icon's hotspot) flies to the item's slot. The
    // item stays hidden until it lands.
    // (The drag icon's hotspot is relative to its surface, which includes the shadow margin.)
    const Int32 tile { Int32(std::lround(m_metrics.tile)) };
    const SkIPoint hotspot { m_dnd ? m_dnd->hotspot() - SkIPoint::Make(m_dndPad, m_dndPad) : SkIPoint::Make(tile / 2, tile / 2) };
    const SkIRect from { SkIRect::MakeXYWH(Int32(local.x()) - hotspot.x(), Int32(local.y()) - hotspot.y(), tile, tile) };

    m_fly = std::make_unique<DropFly>(*this, m_dragFolder && m_dragItem ? m_dragItem->icon.image() : GetShelf()->assets.appIcon(m_dragAppId), m_dragAppId, from);
    m_fly->setItem(m_dragItem.get());
    m_fly->onFinished = [this]{
        m_fly.reset();

        // Kept up while it flew (see endDrag()).
        if (m_autoHide && !m_pointerInside && !reordering())
            hide();
    };
}

void Dock::catcherDropped(MDNDOffer &offer, const SkPoint &screenPos) noexcept
{
    if (!GetShelf()->appDragging() || !offer.hasMimeType(DOCK_APP_MIME_TYPE))
        return;

    if (reordering())
    {
        // Over the dock: its final slot. Then the icon flies from where it was released to it.
        const SkPoint origin { screenOrigin() };
        const SkPoint local { screenPos.x() - origin.x(), screenPos.y() - origin.y() };

        if (SkRect::Make(worldRect()).contains(local.x(), local.y()))
            dragOver(offer, local);

        // Into the trash: nothing flies back
        if (!m_appOverTrash)
            startFly(local);

        m_droppedOnDock = true;
    }
    else
    {
        // Dropped on another screen: the app keeps its new slot (no flight across screens).
        for (MScreen *s : GetShelf()->marco->screens())
            if (auto *dock { static_cast<Dock*>(s->userData) }; dock && dock->reordering())
                dock->m_droppedOnDock = true;
    }

    // Complete the session (the data itself isn't needed, see onSend).
    if (const Int32 fd { offer.receive(DOCK_APP_MIME_TYPE) }; fd >= 0)
        close(fd);

    offer.finish();
}

void Dock::endDrag() noexcept
{
    if (!reordering())
        return;

    DockItem *item { m_dragItem.get() };

    // Dropped on the trash: it leaves the dock (its windows, if any, keep it there until closed)
    const bool trashed { m_appOverTrash && m_droppedOnDock };
    m_appOverTrash = false;
    setTrashTarget(false);

    // Wherever else it's released (or if the drag gets cancelled), the app keeps the last slot
    // opened for it, like on macOS. Not caught by the drop catcher (e.g. released before it showed
    // up): fly from the last known pointer position.
    if (!trashed && !m_droppedOnDock && !m_fly)
        startFly(m_lastDragPosValid ? m_lastDragPos : SkPoint::Make(SkRect::Make(item->icon.worldRect()).centerX(), SkRect::Make(item->icon.worldRect()).centerY()));

    // Dropped on the trash: it vanishes in a puff of smoke there, like out of the macOS Dock
    if (trashed)
        poof(m_lastDragPosValid ? m_lastDragPos : SkPoint::Make(SkRect::Make(m_trash->icon.worldRect()).centerX(),
                                                               SkRect::Make(m_trash->icon.worldRect()).centerY()));

    m_lastDragPosValid = false;

    // Still hidden while it flies back from where it was dropped (DropFly shows it when it lands).
    if (!m_fly || m_fly->appId() != m_dragAppId)
        item->icon.setIconOpacity(1.f);

    const std::filesystem::path folder { m_dragFolder ? item->folder : std::filesystem::path() };
    const bool wasFolder { m_dragFolder };
    m_dragItem.reset();
    m_dragFolder = false;
    m_droppedOnDock = false;
    GetShelf()->setAppDragging(false);

    // A folder: out of the dock if dropped on the trash (the folder itself stays), else in its new place
    if (wasFolder)
    {
        if (trashed)
            GetShelf()->removeFolder(folder);
        else
        {
            std::vector<std::filesystem::path> order;

            for (const auto &i : m_folderItems)
                order.emplace_back(i->folder);

            GetShelf()->setFolderOrder(order);
        }

        if (m_rebuildPending)
        {
            m_rebuildPending = false;
            rebuildItems();
        }

        if (m_autoHide && !m_pointerInside && !m_fly)
            hide();

        return;
    }

    // The new order sticks: the pinned apps in dock order, including the dragged one (dropping a
    // running app in place keeps it in the dock, like macOS).
    std::vector<std::string> pinned;

    for (const auto &i : m_appItems)
        if (i->appId == m_dragAppId ? !trashed : GetShelf()->isPinned(i->appId))
            pinned.emplace_back(i->appId);

    if (trashed)
        Log(CZInfo, CZLN, "{} dragged to the trash: unpinned", m_dragAppId);

    GetShelf()->setPinnedApps(pinned);

    if (m_rebuildPending)
    {
        m_rebuildPending = false;
        rebuildItems();
    }

    // An auto-hiding dock stays up until the app lands (the flight is drawn relative to it).
    if (m_autoHide && !m_pointerInside && !m_fly)
        hide();
}

void Dock::poof(const SkPoint &center) noexcept
{
    auto puff { std::make_unique<DockPoof>(*this, center, std::round(m_metrics.tile * 1.5f)) };
    DockPoof *raw { puff.get() };
    puff->onFinished = [this, raw]{ std::erase_if(m_poofs, [raw](const auto &p){ return p.get() == raw; }); };
    m_poofs.emplace_back(std::move(puff));
}

/* -------------------------------------- Launch bounce -------------------------------------- */

void Dock::launchApp(const std::string &appId, const XDGGPU *gpu) noexcept
{
    if (!GetShelf()->launch(appId, gpu) || m_bounces.contains(appId))
        return;

    DockItem *item { nullptr };

    for (auto &i : m_appItems)
        if (i->appId == appId) { item = i.get(); break; }

    if (!item)
        return;

    auto bounce { std::make_unique<LaunchBounce>(*this, GetShelf()->assets.appIcon(appId)) };
    bounce->setItem(item);
    bounce->onFinished = [this, appId]{ m_bounces.erase(appId); };
    m_bounces[appId] = std::move(bounce);

    // Its label (shown since the pointer is over it) goes away while it bounces.
    if (const HoverLabel *label { m_labels[m_activeLabel].get() }; label->item == item)
        hideLabels();
}

void Dock::requestAttention(const std::string &appId) noexcept
{
    // Launching (it bounces anyway) or already bouncing
    if (appId.empty() || m_bounces.contains(appId))
        return;

    DockItem *item { nullptr };

    for (auto &i : m_appItems)
        if (i->appId == appId) { item = i.get(); break; }

    if (!item)
        return;

    auto bounce { std::make_unique<LaunchBounce>(*this, GetShelf()->assets.appIcon(appId)) };
    bounce->attention = true;
    bounce->setItem(item);
    bounce->onFinished = [this, appId]{ m_bounces.erase(appId); };
    m_bounces[appId] = std::move(bounce);
}

void Dock::stopAttention(const std::string &appId) noexcept
{
    if (auto it { m_bounces.find(appId) }; it != m_bounces.end() && it->second->attention)
        it->second->stop();
}

/* --------------------------------------- Hover labels --------------------------------------- */

Dock::HoverLabel::HoverLabel() noexcept
{
    // Never takes the pointer: it would leave the dock and the item under the label.
    SkRegion empty;
    tooltip.setBlurMaterial(MBlurMaterial::Tooltip);
    tooltip.setCustomInputRegion(&empty);
    text.setPassive();
    text.setFontSize(DOCK_LABEL_FONT_SIZE);
    text.setTextColor(AKTheme::Text);
    text.layout().setMargin(YGEdgeHorizontal, 6.f);
    text.layout().setMargin(YGEdgeVertical, 1.f);

    list.layout().setDisplay(YGDisplayNone);
    list.layout().setGap(YGGutterRow, DOCK_LABEL_ROW_GAP);
    list.layout().setMargin(YGEdgeHorizontal, 6.f);
    list.layout().setMargin(YGEdgeVertical, 4.f);
}

Dock::HoverLabel::Row::Row(AKNode *parent) noexcept :
    box(YGFlexDirectionRow, false, parent)
{
    box.layout().setAlignItems(YGAlignCenter);
    box.layout().setGap(YGGutterColumn, 7.f);
    icon.setPassive();
    icon.layout().setWidth(DOCK_LABEL_ICON_SIZE);
    icon.layout().setHeight(DOCK_LABEL_ICON_SIZE);
    title.setPassive();
    title.setFontSize(DOCK_LABEL_FONT_SIZE);
    title.setTextColor(AKTheme::Text);
    title.setTruncates(true);
}

void Dock::HoverLabel::setText(const std::string &string) noexcept
{
    list.layout().setDisplay(YGDisplayNone);
    rows.clear();
    text.setText(string);
    text.layout().setDisplay(YGDisplayFlex);
}

void Dock::HoverLabel::setWindows(const Shelf::TabGroup &group) noexcept
{
    text.layout().setDisplay(YGDisplayNone);
    list.layout().setDisplay(YGDisplayFlex);
    rows.clear();

    // Too many to fit: the last row tells how many more
    const size_t count { group.windows.size() };
    const size_t shown { count > DOCK_LABEL_MAX_ROWS ? DOCK_LABEL_MAX_ROWS - 1 : count };

    for (size_t i = 0; i < shown; i++)
    {
        const auto &window { group.windows[i] };
        auto &row { *rows.emplace_back(std::make_unique<Row>(&list)) };
        row.icon.setImageProvider(GetShelf()->assets.provider(GetShelf()->assets.appIcon(window.appId)));
        row.title.setText(window.title.empty() ? GetShelf()->appName(window.appId) : window.title);

        // Not a max width: the row would still be as wide as the whole title
        if (row.title.layout().width().value > DOCK_LABEL_MAX_WIDTH)
            row.title.layout().setWidth(DOCK_LABEL_MAX_WIDTH);
    }

    if (shown < count)
    {
        auto &row { *rows.emplace_back(std::make_unique<Row>(&list)) };
        row.icon.layout().setDisplay(YGDisplayNone);
        row.title.setText("and " + std::to_string(count - shown) + " more");
        row.title.setTextColor(AKTheme::SecondaryLabel);
    }
}

void Dock::syncDeskItem() noexcept
{
    const bool running { GetShelf()->deskRunning() };

    if (!running)
    {
        if (m_deskItem)
        {
            hideLabels();
            m_deskItem.reset();
        }
        return;
    }

    if (m_deskItem)
        return;

    m_deskItem = std::make_unique<DockItem>(GetShelf()->assets.deskIcon(), &apps);

    // Always first (the app items are appended after it).
    if (!apps.children().empty() && apps.children().front() != m_deskItem.get())
        m_deskItem->insertBefore(apps.children().front());

    m_deskItem->label = []{ return std::string("Desk"); };
    m_deskItem->setRunning(true);
    // Like Finder's: brings up its windows, or opens one if there's none
    m_deskItem->onClicked = []{
        auto *shelf { GetShelf() };

        if (shelf->deskWindows().empty())
            shelf->openDeskWindow();
        else
            shelf->activateWindows(shelf->deskWindows());
    };
    m_deskItem->onContextMenu = [this](const CZPointerButtonEvent &e){
        openMenu(*m_deskItem, e, [](Dock &dock){ dock.buildDeskMenu(); });
    };
    // No onDragStarted: it can't be moved.
    setupItem(*m_deskItem);
    m_deskItem->setMetrics(m_metrics);
    updateHitAreas();
}

void Dock::syncLaunchpadItem() noexcept
{
    if (!Shelf::LaunchpadInstalled())
        return;

    // Its icon may have been edited (see Shelf::entryChanged())
    if (m_launchpadItem)
    {
        m_launchpadItem->icon.setImage(GetShelf()->assets.launchpadIcon());
        return;
    }

    m_launchpadItem = std::make_unique<DockItem>(GetShelf()->assets.launchpadIcon(), &apps);

    // Right after Desk's tile (first without it: Desk's goes before the first one when it appears)
    if (m_deskItem)
        m_launchpadItem->insertAfter(m_deskItem.get());
    else if (!apps.children().empty() && apps.children().front() != m_launchpadItem.get())
        m_launchpadItem->insertBefore(apps.children().front());

    m_launchpadItem->label = []{
        const std::string name { GetShelf()->appName(LAUNCHPAD_APP_ID) };
        return name.empty() || name == LAUNCHPAD_APP_ID ? std::string("Launchpad") : name;
    };
    m_launchpadItem->onClicked = [this]{
        GetShelf()->toggleLaunchpad(screen() ? screen()->props().name : std::string());
    };
    // No onDragStarted: it can't be moved or removed. Its icon and name can be changed
    m_launchpadItem->onContextMenu = [this](const CZPointerButtonEvent &e){
        openMenu(*m_launchpadItem, e, [this](Dock &dock){
            dock.addMenuAction("Open Launchpad", [this]{
                GetShelf()->toggleLaunchpad(screen() ? screen()->props().name : std::string());
            });

            if (GetShelf()->xdgkit && GetShelf()->xdgkit->desktopEntry(LAUNCHPAD_APP_ID))
                dock.addMenuAction("Edit App…", []{ GetShelf()->editApp(LAUNCHPAD_APP_ID); });
        });
    };
    setupItem(*m_launchpadItem);
    m_launchpadItem->setMetrics(m_metrics);
    updateHitAreas();
}

void Dock::setupItem(DockItem &item) noexcept
{
    item.onHoverChanged = [this, &item](bool hovered){ itemHoverChanged(item, hovered); };
}

void Dock::itemHoverChanged(DockItem &item, bool hovered) noexcept
{
    if (hovered)
    {
        m_labelHideTimer.stop();
        showLabel(item);
    }
    else
        m_labelHideTimer.start(DOCK_LABEL_HIDE_DELAY_MS);
}

void Dock::showLabel(DockItem &item) noexcept
{
    // Not while a menu is open (right click), nor while the dock is hidden or sliding.
    if (menuOpen() || m_progress < 1.0 || m_slide.isRunning() || (!item.label && item.tabGroup == 0))
        return;

    // Nor over an app bouncing while it launches.
    if (!item.appId.empty() && m_bounces.contains(item.appId))
        return hideLabels();

    HoverLabel *current { m_labels[m_activeLabel].get() };

    if (current->item == &item && current->tooltip.mapped())
        return;

    // A group of tabs: its windows
    const Shelf::TabGroup *group { item.tabGroup != 0 ? GetShelf()->tabGroup(item.tabGroup) : nullptr };
    const std::string text { item.label ? item.label() : std::string() };

    if (text.empty() && !group)
        return hideLabels();

    // Another item's label is showing: set up the other one. The current one is unmapped once the
    // new one is mapped (see the constructor).
    if (current->tooltip.mapped())
    {
        m_activeLabel ^= 1;
        current = m_labels[m_activeLabel].get();
    }

    current->item.reset(&item);

    if (group)
        current->setWindows(*group);
    else
        current->setText(text);

    pointTooltip(current->tooltip, item);
    current->tooltip.setMapped(true);
}

void Dock::pointTooltip(MTooltip &tooltip, const AKNode &item) noexcept
{
    // Above the item, the caret pointing at its top edge (a little above the dock).
    const SkIRect itemRect { item.worldRect() };
    const SkIPoint target { itemRect.x() + itemRect.width() / 2, Int32(worldRect().y()) - 6 };
    tooltip.pointTo(this, target, CZEdgeBottom);

    // The compositor only slides it fully inside the screen: shift it ourselves so it keeps a
    // margin. The caret keeps pointing at the target (the anchor), wherever the popup ends up.
    const Int32 screenW { screenWidth() };

    if (screenW <= 0)
        return;

    tooltip.scene().root()->layout().calculate();
    const Int32 width { Int32(tooltip.layout().calculatedWidth()) };
    constexpr Int32 margin { DOCK_TOOLTIP_SCREEN_MARGIN };

    if (width <= 0 || width > screenW - 2 * margin)
        return; // Doesn't fit with margins: left to the compositor

    // Centered on the target, in screen coordinates (the dock is centered horizontally).
    const Int32 left { (screenW - surfaceSize().width()) / 2 + target.x() - width / 2 };
    Int32 dx { 0 };

    if (left < margin)
        dx = margin - left;
    else if (left + width > screenW - margin)
        dx = screenW - margin - (left + width);

    tooltip.setOffset(dx, 0);
}

void Dock::hideLabels() noexcept
{
    m_labelHideTimer.stop();

    for (auto &label : m_labels)
        if (label)
            label->tooltip.setMapped(false);
}

/* ----------------------------------------- Folders ----------------------------------------- */

void Dock::syncFolderItems() noexcept
{
    auto *shelf { GetShelf() };
    const auto &folders { shelf->folders() };
    std::vector<std::unique_ptr<DockItem>> items;

    for (const auto &stack : folders)
    {
        FolderStack *s { stack.get() };
        auto it { std::find_if(m_folderItems.begin(), m_folderItems.end(), [s](const auto &i){ return i->folder == s->path(); }) };

        if (it != m_folderItems.end())
        {
            items.emplace_back(std::move(*it));
            m_folderItems.erase(it);
            continue;
        }

        auto item { std::make_unique<DockItem>(nullptr, &others) };
        DockItem *i { item.get() };
        i->icon.setImage(shelf->assets.stackIcon(*s, i->colorScheme()));
        const std::filesystem::path path { s->path() };
        item->folder = path;
        item->label = [path]{
            const std::string name { path.filename().string() };
            return name.empty() ? path.string() : name;
        };
        item->onClicked = [path]{ GetShelf()->openFolder(path); };
        item->onContextMenu = [this, i, path](const CZPointerButtonEvent &e){
            openMenu(*i, e, [path](Dock &dock){ dock.buildFolderMenu(path); });
        };
        // Its items changed: drawn again (the stack outlives the item: it's gone first, see below)
        s->onChanged.subscribe(i, [i, s]{ i->icon.setImage(GetShelf()->assets.stackIcon(*s, i->colorScheme())); });
        i->onColorSchemeChanged.subscribe(i, [i, s](CZColorScheme scheme){ i->icon.setImage(GetShelf()->assets.stackIcon(*s, scheme)); });
        // Moved among the folders, or out of the dock onto the trash
        item->onDragStarted = [this, i](const CZPointerButtonEvent &press){ startDrag(*i, press); };
        setupItem(*item);
        item->setMetrics(m_metrics);
        items.emplace_back(std::move(item));
    }

    // Removed ones
    if (!m_folderItems.empty())
    {
        hideLabels();
        m_folderItems.clear();
    }

    m_folderItems = std::move(items);

    // First past the divider, in order (then the minimized windows and the trash)
    for (auto it = m_folderItems.rbegin(); it != m_folderItems.rend(); it++)
        if (others.children().empty() || others.children().front() != it->get())
            (*it)->insertBefore(others.children().front());

    updateHitAreas();
    fitToScreen();
}

void Dock::buildFolderMenu(const std::filesystem::path &folder) noexcept
{
    const auto &folders { GetShelf()->folders() };
    auto stack { std::find_if(folders.begin(), folders.end(), [&folder](const auto &f){ return f->path() == folder; }) };

    if (stack == folders.end())
        return;

    // Like the macOS Dock's: the order its tile shows the items in
    addMenuAction("Sort By", nullptr, false);

    for (FolderStack::Sort sort : { FolderStack::Sort::Name, FolderStack::Sort::DateAdded, FolderStack::Sort::DateModified,
                                    FolderStack::Sort::DateCreated, FolderStack::Sort::Kind, FolderStack::Sort::Size })
        addMenuAction(FolderStack::SortName(sort), [folder, sort]{ GetShelf()->setFolderSort(folder, sort); })
            .setChecked((*stack)->sort() == sort);

    addMenuDivider();
    addMenuAction("Open \u201C" + (*stack)->name() + "\u201D", [folder]{ GetShelf()->openFolder(folder); }, (*stack)->exists());
    addMenuDivider();
    addMenuAction("Remove from Dock", [folder]{
        // Not while its own menu row runs (it destroys the item)
        CZTimer::OneShot(0, [folder](CZTimer*){ GetShelf()->removeFolder(folder); });
    });
}

bool Dock::droppableFolders() const noexcept
{
    if (!m_peekDone || m_peekFiles.empty())
        return false;

    std::error_code ec;

    // Only folders, not kept yet
    for (const auto &file : m_peekFiles)
    {
        if (!std::filesystem::is_directory(file, ec))
            return false;

        if (std::any_of(m_folderItems.begin(), m_folderItems.end(), [&file](const auto &i){ return i->folder == file.lexically_normal(); }))
            return false;
    }

    return true;
}

size_t Dock::folderSlotAt(const SkPoint &pos) const noexcept
{
    // Like appSlotAt(): the slots don't move while items slide (no back and forth)
    const DockMetrics &m { m_metrics };
    const SkScalar start { SkScalar(others.worldRect().x()) };
    const Int32 slot { Int32(std::floor((pos.x() - start + m.spacing * 0.5f) / SkScalar(m.tile + m.spacing))) };
    const Int32 last { Int32(m_folderItems.size()) - (m_dragFolder ? 1 : 0) };
    return size_t(std::clamp(slot, 0, std::max(0, last)));
}

/* -------------------------------------- Context menus -------------------------------------- */

void Dock::openMenu(AKNode &item, const CZPointerButtonEvent &event, const MenuBuilder &build) noexcept
{
    if (!m_menu)
    {
        m_menu = std::make_unique<MTooltip>();
        m_menu->onMappedChanged.subscribe(this, [this]{ if (!m_menu->mapped()) menuClosed(); });

        // The hover label goes away once the menu is about to be on screen (no frame without
        // either). No new labels show while it's open (see showLabel()).
        m_menu->onWillMap.subscribe(this, [this]{ hideLabels(); });
    }

    m_menu->setMapped(false);

    // Rebuild the rows (safe here: no row handler is running).
    m_menuItems.clear();
    m_menuView = std::make_unique<MMenuView>(m_menu.get());
    m_menuView->setCheckGutter(true);
    m_menuView->onItemActivated.subscribe(m_menuView.get(), [this](MMenuItem *){ closeMenu(); });
    build(*this);

    pointTooltip(*m_menu, item);
    m_menu->setGrab(&event);
    m_menu->setMapped(true);
}

void Dock::openDividerMenu(const CZPointerButtonEvent &event) noexcept
{
    openMenu(divider, event, [](Dock &dock){
        const bool hiding { GetShelf()->autoHide() };
        dock.addMenuAction(hiding ? "Turn Hiding Off" : "Turn Hiding On", [hiding]{
            GetShelf()->setAutoHide(!hiding);
        });
    });
}

void Dock::closeMenu() noexcept
{
    // Only unmapped: the rows are destroyed the next time a menu opens (this may run from a row's
    // own click handler).
    if (m_menu)
        m_menu->setMapped(false);
}

void Dock::menuClosed() noexcept
{
    if (m_autoHide && !m_pointerInside && !divider.dragging())
        hide();
}

MMenuAction &Dock::addMenuAction(const std::string &text, std::function<void()> onClicked, bool enabled) noexcept
{
    auto action { std::make_unique<MMenuAction>(text, m_menuView.get()) };
    action->onClicked = std::move(onClicked);
    action->setEnabled(enabled);
    MMenuAction &ref { *action };
    m_menuItems.emplace_back(std::move(action));
    return ref;
}

void Dock::addMenuDivider() noexcept
{
    m_menuItems.emplace_back(std::make_unique<MMenuDivider>(m_menuView.get()));
}

void Dock::buildAppMenu(const std::string &appId) noexcept
{
    auto *shelf { GetShelf() };
    const auto &apps { shelf->apps() };
    auto app { std::find_if(apps.begin(), apps.end(), [&appId](const Shelf::App &a){ return a.appId == appId; }) };

    if (app == apps.end())
        return;

    // Windows (macOS lists them at the top, the active one checked).
    for (MForeignToplevel *window : app->windows)
    {
        const auto &props { window->props() };
        auto &action { addMenuAction(props.title.empty() ? appId : props.title,
            [w = CZWeak<MForeignToplevel>(window)]{
                if (!w) return;
                if (w->props().state.has(MForeignToplevel::Minimized))
                    w->setMinimized(false);
                w->activate();
            }) };
        action.setChecked(props.state.has(MForeignToplevel::Activated));
    }

    if (!app->windows.empty())
        addMenuDivider();

    const bool pinned { shelf->isPinned(appId) };
    addMenuAction("Keep in Dock", [appId, pinned]{ GetShelf()->setPinned(appId, !pinned); }).setChecked(pinned);
    addMenuAction("Edit App…", [appId]{ GetShelf()->editApp(appId); });

    addMenuDivider();

    if (app->windows.empty())
    {
        addMenuAction("Open", [this, appId]{ launchApp(appId); });

        // More than one graphics card (e.g. a laptop with dedicated graphics): on any of them. The
        // one "Open" uses is checked: the default one, or another if the app asks for it
        const auto &gpus { XDGGPU::List() };

        if (gpus.size() > 1)
        {
            const auto entry { shelf->xdgkit ? shelf->xdgkit->desktopEntry(appId) : nullptr };
            const XDGGPU *used { entry && entry->prefersNonDefaultGPU ? XDGGPU::NonDefault() : XDGGPU::Default() };
            addMenuDivider();

            for (const XDGGPU &gpu : gpus)
                addMenuAction("Open Using " + gpu.name, [this, appId, card = gpu.card]{
                    for (const XDGGPU &g : XDGGPU::List())
                        if (g.card == card)
                            return launchApp(appId, &g);
                }).setChecked(&gpu == used);
        }

        return;
    }

    std::vector<CZWeak<MForeignToplevel>> windows;
    for (MForeignToplevel *w : app->windows)
        windows.emplace_back(w);

    addMenuAction("Hide", [windows]{
        for (auto &w : windows)
            if (w) w->setMinimized(true);
    });

    addMenuAction("Quit", [windows]{
        for (auto &w : windows)
            if (w) w->close();
    });
}

void Dock::buildDeskMenu() noexcept
{
    // Its windows (like an app's), then New Window
    const auto &windows { GetShelf()->deskWindows() };

    for (MForeignToplevel *window : windows)
    {
        const auto &props { window->props() };
        auto &action { addMenuAction(props.title.empty() ? std::string("Desk") : props.title,
            [w = CZWeak<MForeignToplevel>(window)]{
                if (!w) return;
                if (w->props().state.has(MForeignToplevel::Minimized))
                    w->setMinimized(false);
                w->activate();
            }) };
        action.setChecked(props.state.has(MForeignToplevel::Activated));
    }

    if (!windows.empty())
        addMenuDivider();

    addMenuAction("New Window", []{ GetShelf()->openDeskWindow(); });
}

void Dock::buildWindowMenu(MForeignToplevel *window) noexcept
{
    CZWeak<MForeignToplevel> w { window };

    addMenuAction("Restore", [w]{
        if (!w) return;
        w->setMinimized(false);
        w->activate();
    });

    addMenuAction("Close", [w]{ if (w) w->close(); });
}

void Dock::buildTabGroupMenu(UInt32 id) noexcept
{
    const Shelf::TabGroup *group { GetShelf()->tabGroup(id) };

    if (!group)
        return;

    // Its windows, the one it shows checked: brought back with that one shown
    for (size_t i = 0; i < group->windows.size(); i++)
    {
        const auto &window { group->windows[i] };
        addMenuAction(window.title.empty() ? GetShelf()->appName(window.appId) : window.title,
            [id, i]{ GetShelf()->restoreTabGroup(id, Int32(i)); }).setChecked(i == group->shown);
    }

    addMenuDivider();
    addMenuAction("Restore", [id]{ GetShelf()->restoreTabGroup(id); });
    addMenuAction("Close All", [id]{ GetShelf()->closeTabGroup(id); });
}

// $XDG_DATA_HOME/Trash (the home trash, see the freedesktop Trash specification).
static std::filesystem::path TrashDir() noexcept
{
    if (const char *data { getenv("XDG_DATA_HOME") }; data && data[0] == '/')
        return std::filesystem::path(data) / "Trash";

    if (const char *home { getenv("HOME") }; home && home[0] == '/')
        return std::filesystem::path(home) / ".local/share/Trash";

    return {};
}

void Dock::buildTrashMenu() noexcept
{
    namespace fs = std::filesystem;
    const fs::path trash { TrashDir() };

    std::error_code ec;
    const bool empty { trash.empty() || !fs::is_directory(trash / "files", ec) || fs::is_empty(trash / "files", ec) };

    addMenuAction("Open", []{ Shelf::OpenTrash(); });
    addMenuDivider();
    addMenuAction("Empty Trash", [trash]{
        MApp::PlayInterfaceSound("trash-empty"); // The shredder, like on macOS

        // Remove every trashed item and its .trashinfo (and expunged leftovers).
        for (const char *sub : { "files", "info", "expunged" })
        {
            std::error_code ec;
            const fs::path dir { trash / sub };

            if (!fs::is_directory(dir, ec))
                continue;

            for (const auto &entry : fs::directory_iterator(dir, ec))
            {
                std::error_code rmEc;
                fs::remove_all(entry.path(), rmEc);

                if (rmEc)
                    Log(CZWarning, CZLN, "Failed to remove {} from the trash: {}", entry.path().string(), rmEc.message());
            }
        }

        Log(CZInfo, CZLN, "Emptied the trash");
    }, !empty);
}
