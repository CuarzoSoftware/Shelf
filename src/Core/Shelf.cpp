#include <Core/Shelf.h>
#include <CZ/AssetBroker/ABIconPluginManager.h>
#include <CZ/Marco/MApp.h>
#include <Core/AppEntryFile.h>
#include <Window/AppEditor.h>
#include <fstream>
#include <CZ/XDG/XDGGPU.h>
#include <CZ/Core/Utils/CZProcess.h>
#include <Core/Log.h>
#include <Surfaces/Dock.h>
#include <CZ/Marco/MScreen.h>
#include <CZ/Marco/Extensions/MForeignToplevel.h>
#include <CZ/XDG/XDGDesktopEntry.h>
#include <CZ/Core/CZBus.h>
#include <CZ/Core/CZEventSource.h>
#include <CZ/Core/CZTimer.h>
#include <CZ/XDG/XDGTrash.h>
#include <sys/inotify.h>
#include <fcntl.h>
#include <cerrno>
#include <systemd/sd-bus.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sstream>
#include <unistd.h>
#include <algorithm>
#include <optional>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>

static Shelf *_shelf;

Shelf *GetShelf() noexcept { return _shelf; }

Shelf::Shelf() noexcept
{
    _shelf = this;

    MOptions options;
    options.extensions.add(MForeignToplevelManagerExt);

    marco = MApp::Make(options);
    if (!marco)
        return;

    xdgkit = XDGKit::Make();
    marco->setAppId(ShelfAppId); // Its windows aren't shown in the dock (see updateModel())

    // Apps launched from the dock get their own systemd scope: they count as running until their
    // last process exits, even with no windows (see initScopeWatch())
    XDGDesktopEntry::SetScopeLauncher("cuarzo");
    settings.load();

    if (settings.firstLaunch)
        pinDefaultApps();
    else
        pinNewCuarzoApps(); // Cuarzo apps installed since (each one once: the user may take it out)
    assets.init();
    initWindows();
    initDeskWatch();
    initScopeWatch();
    initTrashWatch();
    initIconPlugins();
    initFolders();

    marco->onScreenPlugged.subscribe(this, [this](MScreen &s){ onScreenPlugged(s); });
    marco->onScreenUnplugged.subscribe(this, [this](MScreen &s){ onScreenUnplugged(s); });

    for (MScreen *s : marco->screens())
        onScreenPlugged(*s);
}

Shelf::~Shelf() noexcept
{
    m_editors.clear();

    if (m_deskMatch)
        sd_bus_slot_unref(m_deskMatch);

    if (m_exposeMatch)
        sd_bus_slot_unref(m_exposeMatch);

    if (m_attentionMatch)
        sd_bus_slot_unref(m_attentionMatch);

    if (m_fullscreenMatch)
        sd_bus_slot_unref(m_fullscreenMatch);

    if (m_systemdMatch)
        sd_bus_slot_unref(m_systemdMatch);

    m_dropReaders.clear();
    m_folders.clear();
    m_inotifySource.reset();

    if (m_inotify >= 0)
        close(m_inotify);

    if (marco)
        for (MScreen *s : marco->screens())
            onScreenUnplugged(*s);

    _shelf = nullptr;
}

void Shelf::onScreenPlugged(MScreen &screen) noexcept
{
    if (screen.userData)
        return; // Already has a dock

    Log(CZInfo, CZLN, "Screen plugged: {}", screen.props().name);
    auto *dock { new Dock(screen) }; // Sets screen.userData

    dock->setTileSize(settings.tileSize);
    dock->setAutoHide(autoHide());
    dock->setFullscreen(isFullscreen(screen.props().name));
}

void Shelf::onScreenUnplugged(MScreen &screen) noexcept
{
    auto *dock { static_cast<Dock*>(screen.userData) };
    screen.userData = nullptr;

    // The screen is still listed while this signal is emitted.
    const size_t remaining { marco->screens().size() - 1 };
    Log(CZInfo, CZLN, "Screen unplugged: {} ({} screen(s) left)", screen.props().name, remaining);

    delete dock;
}

/* ------------------------------------ Window model ------------------------------------ */

void Shelf::initWindows() noexcept
{
    auto &manager { marco->ext.foreignToplevelManager };

    if (!marco->wl.foreignToplevelManager)
        Log(CZWarning, CZLN, "The compositor doesn't support wlr foreign toplevel management: no apps will be shown");

    manager.onAdded.subscribe(this, [this](MForeignToplevel *w){ addWindow(w); });
    manager.onRemoved.subscribe(this, [this](MForeignToplevel *w){ removeWindow(w); });

    for (MForeignToplevel *w : manager.toplevels())
        addWindow(w);

    // Build the model even with no windows yet, so pinned apps show at startup.
    updateModel();
}

void Shelf::addWindow(MForeignToplevel *window) noexcept
{
    if (std::find(m_windows.begin(), m_windows.end(), window) != m_windows.end())
        return;

    m_windows.push_back(window);
    m_used.push_back(window);

    window->onPropsChanged.subscribe(this, [this, window](CZBitset<MForeignToplevel::Changes> changes){
        if (changes.has(MForeignToplevel::CHState) && window->props().state.has(MForeignToplevel::Activated))
            if (auto it { std::find(m_used.begin(), m_used.end(), window) }; it != m_used.end())
                std::rotate(it, it + 1, m_used.end());

        // The user went to it: the app's icon stops bouncing for attention
        if (changes.has(MForeignToplevel::CHState) && window->props().state.has(MForeignToplevel::Activated))
            for (MScreen *s : marco->screens())
                if (auto *dock { static_cast<Dock*>(s->userData) })
                    dock->stopAttention(appIdOf(*window));

        if (changes.has(MForeignToplevel::CHAppId | MForeignToplevel::CHState))
            updateModel();
    });

    updateModel();
}

void Shelf::removeWindow(MForeignToplevel *window) noexcept
{
    std::erase(m_windows, window);
    std::erase(m_used, window);
    std::erase(m_minimized, window);
    updateModel();
}

void Shelf::updateModel() noexcept
{
    // Minimized windows keep the order they were minimized in: drop the restored ones and append
    // the newly minimized.
    std::erase_if(m_minimized, [](MForeignToplevel *w){ return !w->props().state.has(MForeignToplevel::Minimized); });

    for (MForeignToplevel *w : m_windows)
        if (w->props().state.has(MForeignToplevel::Minimized) &&
            std::find(m_minimized.begin(), m_minimized.end(), w) == m_minimized.end())
            m_minimized.push_back(w);

    // Unpinned apps shown: those with windows, and those running without them (an active unit) that
    // are actual apps (a desktop entry shown in menus, not e.g. an autostarted helper)
    std::vector<std::string> running;
    m_deskWindows.clear();

    for (MForeignToplevel *w : m_windows)
    {
        // Shelf's own (see AppEditor) and the top bar's: not apps of the dock
        if (w->props().appId == ShelfAppId || w->props().appId == FirmamentAppId)
            continue;

        // Desk's go with its tile
        if (IsDeskWindow(*w))
            m_deskWindows.push_back(w);
        else
            running.push_back(appIdOf(*w));
    }

    for (const auto &id : m_scopedApps)
    {
        if (!xdgkit)
            break;

        if (auto entry { xdgkit->desktopEntry(id) }; entry && !entry->noDisplay)
            running.push_back(id);
    }

    // They keep the order they started running in (the first window or the unit, whichever came first)
    const auto contains { [](const auto &list, const std::string &id){ return std::find(list.begin(), list.end(), id) != list.end(); } };

    std::erase_if(m_runningOrder, [&](const std::string &id){ return isPinned(id) || !contains(running, id); });

    for (const auto &id : running)
        if (!isPinned(id) && !contains(m_runningOrder, id))
            m_runningOrder.push_back(id);

    // Pinned apps first (even if not running), then the running ones
    m_apps.clear();

    for (const auto &id : settings.pinnedApps)
        m_apps.push_back({ id, true, {} });

    for (const auto &id : m_runningOrder)
        m_apps.push_back({ id, false, {} });

    for (App &app : m_apps)
        app.scoped = std::binary_search(m_scopedApps.begin(), m_scopedApps.end(), app.appId);

    for (MForeignToplevel *w : m_windows)
    {
        if (IsDeskWindow(*w) || w->props().appId == ShelfAppId || w->props().appId == FirmamentAppId)
            continue;

        const std::string id { appIdOf(*w) };
        auto app { std::find_if(m_apps.begin(), m_apps.end(), [&id](const App &a){ return a.appId == id; }) };

        if (app != m_apps.end())
            app->windows.push_back(w);
    }

    onWindowsChanged.notify();
}

/* ------------------------------------- systemd scopes ------------------------------------- */

static constexpr const char *SystemdBusName { "org.freedesktop.systemd1" };
static constexpr const char *SystemdPath { "/org/freedesktop/systemd1" };
static constexpr const char *SystemdManager { "org.freedesktop.systemd1.Manager" };

void Shelf::initScopeWatch() noexcept
{
    if (!m_bus)
        return;

    // Units appearing, going away or finishing a job (e.g. started): the list is read again
    sd_bus_match_signal_async(m_bus->bus(), &m_systemdMatch, SystemdBusName, SystemdPath, SystemdManager, nullptr,
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            if (_shelf != data)
                return 0;

            const char *member { sd_bus_message_get_member(m) };
            const char *unit {};

            if (!member)
                return 0;

            if (strcmp(member, "UnitNew") == 0 || strcmp(member, "UnitRemoved") == 0)
                sd_bus_message_read(m, "s", &unit);
            else if (strcmp(member, "JobRemoved") == 0)
            {
                UInt32 job {};
                const char *path {}, *result {};
                sd_bus_message_read(m, "uoss", &job, &path, &unit, &result);
            }
            else if (strcmp(member, "Reloading") == 0)
                unit = "app-";

            if (unit && strncmp(unit, "app-", 4) == 0)
                static_cast<Shelf*>(data)->scheduleScopesRefresh();

            return 0;
        }, nullptr, this);

    // systemd only emits them to subscribed clients
    sd_bus_call_method_async(m_bus->bus(), nullptr, SystemdBusName, SystemdPath, SystemdManager, "Subscribe",
        nullptr, nullptr, "");

    refreshScopes();
    sd_bus_flush(m_bus->bus());
}

void Shelf::scheduleScopesRefresh() noexcept
{
    // Several signals per launch / exit: read the list once they settle
    if (m_scopesRefreshQueued)
        return;

    m_scopesRefreshQueued = true;
    CZTimer::OneShot(100, [this](CZTimer*){
        if (_shelf != this)
            return;

        m_scopesRefreshQueued = false;
        refreshScopes();
    });
}

void Shelf::refreshScopes() noexcept
{
    if (!m_bus)
        return;

    sd_bus_call_method_async(m_bus->bus(), nullptr, SystemdBusName, SystemdPath, SystemdManager, "ListUnitsByPatterns",
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            if (_shelf != data)
                return 0;

            if (sd_bus_message_is_method_error(m, nullptr))
            {
                const sd_bus_error *error { sd_bus_message_get_error(m) };
                Log(CZWarning, CZLN, "Can't list the apps' systemd units: {}", error && error->message ? error->message : "unknown error");
                return 0;
            }

            if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "(ssssssouso)") < 0)
                return 0;

            std::vector<std::string> ids;
            const char *name {}, *description {}, *load {}, *active {}, *sub {}, *following {}, *path {}, *jobType {}, *jobPath {};
            UInt32 jobId {};

            while (sd_bus_message_read(m, "(ssssssouso)", &name, &description, &load, &active, &sub, &following,
                                       &path, &jobId, &jobType, &jobPath) > 0)
                if (auto id { XDGDesktopEntry::ScopeAppId(name ? name : "") }; !id.empty())
                    ids.emplace_back(std::move(id));

            sd_bus_message_exit_container(m);
            static_cast<Shelf*>(data)->setScopedApps(std::move(ids));
            return 0;
        }, this, "asas", 1, "active", 2, "app-*.scope", "app-*.service");

    sd_bus_flush(m_bus->bus());
}

void Shelf::setScopedApps(std::vector<std::string> &&appIds) noexcept
{
    std::sort(appIds.begin(), appIds.end());
    appIds.erase(std::unique(appIds.begin(), appIds.end()), appIds.end());

    if (appIds == m_scopedApps)
        return;

    m_scopedApps = std::move(appIds);
    updateModel();
}

/* ------------------------------------------ Desk ------------------------------------------ */

static constexpr const char *DeskBusName { "org.cuarzo.Desk" };

void Shelf::initDeskWatch() noexcept
{
    // Kept: the connection closes when its last reference goes away.
    m_bus = CZBus::GetOrMakeUser();
    auto &bus { m_bus };

    if (!bus)
        return;

    // Desk appearing / disappearing, and apps owning their app ids (see onAppStarted)...
    sd_bus_match_signal_async(bus->bus(), &m_deskMatch, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameOwnerChanged",
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            const char *name {}, *oldOwner {}, *newOwner {};

            if (sd_bus_message_read(m, "sss", &name, &oldOwner, &newOwner) < 0 || !name)
                return 0;

            if (strcmp(name, DeskBusName) == 0)
                static_cast<Shelf*>(data)->setDeskRunning(newOwner && newOwner[0]);

            // A well-known name taken (not a connection's unique ":1.42")
            if (name[0] != ':' && newOwner && newOwner[0])
                static_cast<Shelf*>(data)->onAppStarted.notify(name);

            return 0;
        }, nullptr, this);

    // ...and whether it's already running.
    sd_bus_call_method_async(bus->bus(), nullptr, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner",
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            int has { 0 };

            if (!sd_bus_message_is_method_error(m, nullptr) && sd_bus_message_read(m, "b", &has) >= 0 && _shelf == data)
                static_cast<Shelf*>(data)->setDeskRunning(has);

            return 0;
        }, this, "s", DeskBusName);

    // Crystals' Exposé: the docks show while it does (from any sender: the compositor)
    sd_bus_match_signal_async(bus->bus(), &m_exposeMatch, nullptr, "/org/cuarzo/Crystals",
        "org.cuarzo.Crystals", "ExposeChanged",
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            int shown { 0 };
            const char *output {};

            if (sd_bus_message_read(m, "bs", &shown, &output) >= 0 && _shelf == data)
                static_cast<Shelf*>(data)->setExposeShown(shown, output ? output : "");

            return 0;
        }, nullptr, this);

    // A window of an app wants attention (see Crystals' Attention): its icon bounces
    sd_bus_match_signal_async(bus->bus(), &m_attentionMatch, nullptr, "/org/cuarzo/Crystals",
        "org.cuarzo.Crystals", "AppAttention",
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            const char *appId {};

            if (sd_bus_message_read(m, "s", &appId) >= 0 && appId && _shelf == data)
                static_cast<Shelf*>(data)->requestAttention(appId);

            return 0;
        }, nullptr, this);

    // Screens showing a fullscreen window's workspace: their dock auto-hides
    sd_bus_match_signal_async(bus->bus(), &m_fullscreenMatch, nullptr, "/org/cuarzo/Crystals",
        "org.cuarzo.Crystals", "FullscreenChanged",
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            int fullscreen { 0 };
            const char *output {};

            if (sd_bus_message_read(m, "bs", &fullscreen, &output) >= 0 && output && _shelf == data)
                static_cast<Shelf*>(data)->setFullscreen(fullscreen, output);

            return 0;
        }, nullptr, this);

    // Minimized groups of tabs: an item for each
    sd_bus_match_signal_async(bus->bus(), &m_tabGroupMatch, nullptr, "/org/cuarzo/Crystals",
        "org.cuarzo.Crystals", "TabGroupMinimized",
        [](sd_bus_message *m, void *data, sd_bus_error *) -> int {
            TabGroup group {};
            UInt32 shown { 0 };
            const char *appId {}, *title {};

            if (_shelf != data || sd_bus_message_read(m, "u", &group.id) < 0 || sd_bus_message_enter_container(m, 'a', "(ss)") < 0)
                return 0;

            while (sd_bus_message_read(m, "(ss)", &appId, &title) > 0)
                group.windows.push_back({ static_cast<Shelf*>(data)->appIdForWindow(appId), title });

            if (sd_bus_message_exit_container(m) < 0 || sd_bus_message_read(m, "u", &shown) < 0)
                return 0;

            group.shown = shown;
            static_cast<Shelf*>(data)->setTabGroup(std::move(group));
            return 0;
        }, nullptr, this);

    // Crystals sends the current state when told we're here (e.g. Shelf restarted)
    sd_bus_emit_signal(bus->bus(), "/org/cuarzo/Shelf", "org.cuarzo.Shelf", "Started", "");

    // Async requests are only queued: send them now (the bus source only waits for input).
    sd_bus_flush(bus->bus());
}

const Shelf::TabGroup *Shelf::tabGroup(UInt32 id) const noexcept
{
    const auto it { std::find_if(m_tabGroups.begin(), m_tabGroups.end(), [id](const TabGroup &g){ return g.id == id; }) };
    return it == m_tabGroups.end() ? nullptr : &*it;
}

void Shelf::setTabGroup(TabGroup &&group) noexcept
{
    const auto it { std::find_if(m_tabGroups.begin(), m_tabGroups.end(), [&group](const TabGroup &g){ return g.id == group.id; }) };

    if (group.windows.empty())
    {
        if (it == m_tabGroups.end())
            return;

        m_tabGroups.erase(it);
    }
    else if (it == m_tabGroups.end())
        m_tabGroups.emplace_back(std::move(group));
    else
        *it = std::move(group);

    onTabGroupsChanged.notify();
}

void Shelf::restoreTabGroup(UInt32 id, Int32 window) noexcept
{
    if (!m_bus)
        return;

    sd_bus_call_method_async(m_bus->bus(), nullptr, "org.cuarzo.Crystals", "/org/cuarzo/Crystals", "org.cuarzo.Crystals",
        "RestoreTabGroup", nullptr, nullptr, "ui", id, window);
    sd_bus_flush(m_bus->bus());
}

void Shelf::closeTabGroup(UInt32 id) noexcept
{
    if (!m_bus)
        return;

    sd_bus_call_method_async(m_bus->bus(), nullptr, "org.cuarzo.Crystals", "/org/cuarzo/Crystals", "org.cuarzo.Crystals",
        "CloseTabGroup", nullptr, nullptr, "u", id);
    sd_bus_flush(m_bus->bus());
}

void Shelf::reportTabGroupRect(UInt32 id, const SkIRect &rect) noexcept
{
    if (!m_bus)
        return;

    sd_bus_emit_signal(m_bus->bus(), "/org/cuarzo/Shelf", "org.cuarzo.Shelf", "TabGroupRect", "uiiii",
        id, rect.x(), rect.y(), rect.width(), rect.height());
    sd_bus_flush(m_bus->bus());
}

void Shelf::setFullscreen(bool fullscreen, const std::string &output) noexcept
{
    if (fullscreen)
        m_fullscreenOutputs.insert(output);
    else
        m_fullscreenOutputs.erase(output);

    for (MScreen *s : marco->screens())
        if (auto *dock { static_cast<Dock*>(s->userData) }; dock && s->props().name == output)
            dock->setFullscreen(fullscreen);
}

void Shelf::requestAttention(const std::string &windowAppId) noexcept
{
    // Crystals sends the window's app id
    const std::string appId { appIdForWindow(windowAppId) };

    for (MScreen *s : marco->screens())
        if (auto *dock { static_cast<Dock*>(s->userData) })
            dock->requestAttention(appId);
}

void Shelf::setExposeShown(bool shown, const std::string &output) noexcept
{
    // Only that screen's dock (hidden: every dock, in case the screen was renamed meanwhile)
    for (MScreen *s : marco->screens())
        if (auto *dock { static_cast<Dock*>(s->userData) })
            if (!shown || s->props().name == output)
                dock->setExposeShown(shown);
}

void Shelf::setDeskRunning(bool running) noexcept
{
    if (m_deskRunning == running)
        return;

    m_deskRunning = running;
    Log(CZInfo, CZLN, "Desk {}", running ? "running" : "stopped");
    onWindowsChanged.notify();
}

bool Shelf::IsDeskWindow(const MForeignToplevel &window) noexcept
{
    return window.props().appId == DeskAppId;
}

void Shelf::activateWindows(const std::vector<MForeignToplevel*> &windows) noexcept
{
    if (windows.empty())
        return;

    // Prefer a window that isn't minimized; else restore one. The last used, wherever it is.
    MForeignToplevel *target {}, *minimized {};

    for (MForeignToplevel *w : m_used)
        if (std::find(windows.begin(), windows.end(), w) != windows.end())
            (w->props().state.has(MForeignToplevel::Minimized) ? minimized : target) = w;

    if (!target)
        target = minimized ? minimized : windows.back();

    if (target->props().state.has(MForeignToplevel::Minimized))
        target->setMinimized(false);

    target->activate();
}

void Shelf::openDeskWindow() noexcept
{
    if (auto &bus { m_bus })
    {
        sd_bus_call_method_async(bus->bus(), nullptr, DeskBusName, "/org/cuarzo/Desk", "org.cuarzo.Desk", "NewWindow",
                                 nullptr, nullptr, "");
        sd_bus_flush(bus->bus());
    }
}

void Shelf::setAppDragging(bool dragging) noexcept
{
    if (m_appDragging == dragging)
        return;

    m_appDragging = dragging;

    for (MScreen *s : marco->screens())
        if (auto *dock { static_cast<Dock*>(s->userData) })
            dock->setCatcherMapped(dragging);
}

/* ---------------------------------------- App icons ---------------------------------------- */

void Shelf::initIconPlugins() noexcept
{
    auto plugins { assets.iconPlugins() };

    if (!plugins)
        return;

    for (auto *signal : { &plugins->onPluginAdded, &plugins->onPluginRemoved, &plugins->onIconChanged })
        signal->subscribe(this, [this](const std::string &appId){
            assets.forgetAppIcon(appId);
            updateModel();
        });
}

/* ------------------------------------------ Trash ------------------------------------------ */

void Shelf::initTrashWatch() noexcept
{
    m_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

    if (m_inotify < 0)
    {
        Log(CZWarning, CZLN, "inotify unavailable: the trash icon won't follow the trash state");
        updateTrashState();
        return;
    }

    m_inotifySource = CZEventSource::Make(m_inotify, EPOLLIN, CZOwn::Borrow, [this](int fd, UInt32, CZEventSource*){
        alignas(inotify_event) char buf[4096];
        while (read(fd, buf, sizeof(buf)) > 0) {}
        updateTrashState();
    });

    updateTrashState();
}

void Shelf::updateTrashState() noexcept
{
    // (Re)watch the trash and its files directory: either may be created, deleted or replaced
    // (e.g. emptied by removing the whole directory).
    if (m_inotify >= 0)
    {
        const std::filesystem::path trash { XDGTrash::HomeDir() };
        std::error_code ec;
        std::filesystem::create_directories(trash / "files", ec);

        // Adding an existing watch just returns it (no removal: that would queue IN_IGNORED events,
        // which would bring us back here endlessly). Deleted directories drop their watch.
        constexpr UInt32 mask { IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF };
        m_trashWatch = inotify_add_watch(m_inotify, trash.c_str(), mask);
        m_trashFilesWatch = inotify_add_watch(m_inotify, (trash / "files").c_str(), mask);
    }

    const bool full { !XDGTrash::IsEmpty() };

    if (full == m_trashFull)
        return;

    m_trashFull = full;
    onTrashChanged.notify();
}

void Shelf::trashFiles(const std::vector<std::filesystem::path> &paths) noexcept
{
    bool trashed { false };

    for (const auto &path : paths)
    {
        std::string error;

        switch (XDGTrash::MoveToTrash(path, &error))
        {
        case XDGTrash::Result::Trashed:
            Log(CZInfo, CZLN, "Moved {} to the trash", path.string());
            trashed = true;
            break;
        case XDGTrash::Result::OtherDevice:
            Spawn({ "gio", "trash", path.string() }); // Its device's own trash
            trashed = true;
            break;
        case XDGTrash::Result::Failed:
            Log(CZError, CZLN, "Can't move {} to the trash: {}", path.string(), error);
            break;
        }
    }

    // Like the macOS Dock's: paper thrown in the basket
    if (trashed)
        MApp::PlayInterfaceSound("trash-add");

    updateTrashState();
}

void Shelf::trashDroppedFiles(Int32 fd) noexcept
{
    readDroppedFiles(fd, [this](std::vector<std::filesystem::path> files){ trashFiles(files); });
}

void Shelf::readDroppedFiles(Int32 fd, std::function<void(std::vector<std::filesystem::path>)> done) noexcept
{
    if (fd < 0)
        return;

    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    auto data { std::make_shared<std::string>() };

    // The source writes the list asynchronously (it may even be busy): read as it arrives.
    auto reader { CZEventSource::Make(fd, EPOLLIN | EPOLLHUP, CZOwn::Own, [this, data, done](int fd, UInt32, CZEventSource *source){
        char buf[4096];
        ssize_t n;

        while ((n = read(fd, buf, sizeof(buf))) > 0)
            data->append(buf, size_t(n));

        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return; // More to come

        // EOF (or error): done.
        done(XDGTrash::ParseUriList(*data));

        // Drop the source outside its own callback.
        CZTimer::OneShot(0, [this, source](CZTimer*){
            std::erase_if(m_dropReaders, [source](const auto &r){ return r.get() == source; });
        });
    }) };

    if (reader)
        m_dropReaders.emplace_back(std::move(reader));
    else
        close(fd);
}

bool Shelf::pinDesktopFiles(const std::vector<std::filesystem::path> &files, size_t index) noexcept
{
    if (!xdgkit)
        return false;

    std::vector<std::string> pinned { settings.pinnedApps };
    index = std::min(index, pinned.size());
    bool changed { false };

    for (const auto &file : files)
    {
        if (file.extension() != ".desktop")
            continue;

        // Only applications (not links or folders).
        auto dropped { XDGDesktopEntry::Load(file) };

        if (!dropped)
        {
            Log(CZWarning, CZLN, "Not an application, can't be pinned: {}", file.string());
            continue;
        }

        const std::string id { file.stem().string() };

        // Not an installed app (e.g. dropped from the desktop or Downloads): installed in Cuarzo's
        // folder, so it's found by its id like any other (launching, icons, matching its windows)
        if (!xdgkit->desktopEntry(id))
        {
            const std::filesystem::path dir { xdgkit->cuarzoApplicationsDir() };
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            std::filesystem::copy_file(file, dir / file.filename(), std::filesystem::copy_options::skip_existing, ec);

            if (ec)
            {
                Log(CZError, CZLN, "Can't install {}: {}", file.string(), ec.message());
                continue;
            }

            xdgkit->forgetDesktopEntry(id); // Its miss was cached just now

            if (!xdgkit->desktopEntry(id))
            {
                Log(CZError, CZLN, "Installed {} but it isn't found as {}", file.string(), id);
                continue;
            }

            Log(CZInfo, CZLN, "Installed {} to {}", file.string(), dir.string());
        }

        // Pinned there (moved if it already was).
        if (auto it { std::find(pinned.begin(), pinned.end(), id) }; it != pinned.end())
        {
            const size_t old { size_t(it - pinned.begin()) };
            pinned.erase(it);

            if (old < index)
                index--;
        }

        pinned.insert(pinned.begin() + Int64(index++), id);
        changed = true;
        Log(CZInfo, CZLN, "Pinned {} (dropped)", id);
    }

    if (changed)
        setPinnedApps(pinned);

    return changed;
}

/* --------------------------------- Pinned apps / launching --------------------------------- */

std::string Shelf::appIdForWindow(const std::string &windowAppId) noexcept
{
    if (!xdgkit)
        return windowAppId;

    const auto &entries { xdgkit->desktopEntriesForWindow(windowAppId) };

    // None says it's theirs: the app its process runs as, if known (e.g. a Flatpak's)
    if (entries.empty())
    {
        const std::string appId { processAppId(windowAppId) };
        return appId.empty() ? windowAppId : appId;
    }

    // Several apps may claim it (e.g. a Flatpak's entry and the user's own one): the one in the
    // dock, else the one running, else the most likely
    for (const auto &entry : entries)
        if (isPinned(entry->id))
            return entry->id;

    for (const auto &entry : entries)
        if (std::binary_search(m_scopedApps.begin(), m_scopedApps.end(), entry->id))
            return entry->id;

    return entries.front()->id;
}

std::string Shelf::appIdOf(const MForeignToplevel &window) noexcept
{
    return appIdForWindow(window.props().appId);
}

std::string Shelf::appName(const std::string &appId) const noexcept
{
    auto entry { xdgkit ? xdgkit->desktopEntry(appId) : nullptr };
    return entry && !entry->name.empty() ? entry->name : appId;
}

bool Shelf::autoHide() const noexcept
{
    // CZ_SHELF_AUTOHIDE=0 keeps the dock shown regardless of the settings.
    if (const char *env { getenv("CZ_SHELF_AUTOHIDE") }; env && strcmp(env, "0") == 0)
        return false;

    return settings.autoHide;
}

void Shelf::setAutoHide(bool enabled) noexcept
{
    if (settings.autoHide != enabled)
    {
        settings.autoHide = enabled;
        settings.save();
    }

    for (MScreen *s : marco->screens())
        if (auto *dock { static_cast<Dock*>(s->userData) })
            dock->setAutoHide(autoHide());
}

void Shelf::setTileSize(Int32 tile) noexcept
{
    tile = DockMetrics::ClampTile(tile);

    if (settings.tileSize != tile)
    {
        settings.tileSize = tile;
        settings.save();
    }

    for (MScreen *s : marco->screens())
        if (auto *dock { static_cast<Dock*>(s->userData) })
            dock->setTileSize(tile);
}

// Cuarzo's apps, in dock order (see pinDefaultApps() and pinNewCuarzoApps()). Not the shell's
// (Desk and Launchpad have fixed tiles) nor Screenshot (a shortcut, like on macOS)
static const std::vector<const char*> CuarzoApps
{
    "org.cuarzo.Mail", "org.cuarzo.Retina", "org.cuarzo.Calendar", "org.cuarzo.Contacts",
    "org.cuarzo.Reminders", "org.cuarzo.LevelsPro", "org.cuarzo.Settings"
};

void Shelf::pinDefaultApps() noexcept
{
    if (!xdgkit)
        return;

    // In dock order, like the macOS (Ventura) Dock's. Each: candidate desktop ids, the first one
    // installed wins: Cuarzo's app first, so another app doing the same is never pinned next to
    // it. No file manager: files are Desk's (its fixed tile, first in the dock)
    static const std::vector<std::vector<const char*>> defaults
    {
        { "org.mozilla.firefox", "firefox", "firefox-esr" },
        { "google-chrome", "com.google.Chrome", "google-chrome-stable" },
        { "org.cuarzo.Mail", "org.mozilla.Thunderbird", "thunderbird", "org.gnome.Evolution", "org.gnome.Geary", "org.kde.kmail2" },   // Mail
        { "org.cuarzo.Retina", "org.gnome.Loupe", "org.gnome.eog", "org.kde.gwenview", "org.gnome.Papers", "org.gnome.Evince" },        // Pictures and PDFs
        { "org.gnome.Snapshot", "org.gnome.Cheese", "cheese", "org.kde.kamoso" },                                                     // Camera
        { "org.cuarzo.Calendar", "org.gnome.Calendar", "gnome-calendar", "org.kde.merkuro.calendar", "org.kde.korganizer" },          // Calendar
        { "org.cuarzo.Contacts", "org.gnome.Contacts", "org.kde.kaddressbook" },                                                     // Contacts
        { "org.cuarzo.Reminders", "org.gnome.Todo", "org.gnome.Endeavour" },                                                          // Reminders
        { "org.gnome.TextEditor", "org.gnome.gedit", "gedit", "org.kde.kate", "org.kde.kwrite", "org.xfce.mousepad" },               // Text editor
        { "org.gnome.Calculator", "gnome-calculator", "org.kde.kcalc", "qalculate-gtk", "galculator" },                              // Calculator
        { "com.spotify.Client", "spotify", "spotify-client" },
        { "org.cuarzo.LevelsPro" },                                                                                                    // Music making
        { "org.inkscape.Inkscape", "inkscape" },
        { "com.microsoft.VSCode", "code", "com.visualstudio.code", "visual-studio-code", "code-oss" },
        { "antigravity" },
        { "org.qt-project.qtcreator", "io.qt.QtCreator", "qtcreator" },
        { "foot", "org.gnome.Ptyxis", "org.gnome.Console", "org.gnome.Terminal", "org.kde.konsole", "kitty",                         // Terminal
          "com.mitchellh.ghostty", "Alacritty", "org.wezfurlong.wezterm", "xfce4-terminal", "qterminal", "xterm" },
        { "com.obsproject.Studio", "obs" },
        { "org.cuarzo.Settings" },                                                                                                     // Last, like on macOS
    };

    settings.pinnedApps.clear();

    for (const auto &candidates : defaults)
    {
        for (const char *id : candidates)
        {
            if (xdgkit->desktopEntry(id))
            {
                settings.pinnedApps.emplace_back(id);
                break;
            }
        }
    }

    // Every Cuarzo app installed is in the dock now: offered
    settings.offeredApps.clear();

    for (const char *id : CuarzoApps)
        if (xdgkit->desktopEntry(id))
            settings.offeredApps.emplace_back(id);

    Log(CZInfo, CZLN, "First launch: {} default apps pinned", settings.pinnedApps.size());
    settings.save();
}

void Shelf::pinNewCuarzoApps() noexcept
{
    if (!xdgkit)
        return;

    bool changed { false };

    for (size_t i = 0; i < CuarzoApps.size(); i++)
    {
        const std::string id { CuarzoApps[i] };

        if (std::find(settings.offeredApps.begin(), settings.offeredApps.end(), id) != settings.offeredApps.end() ||
            !xdgkit->desktopEntry(id))
            continue;

        settings.offeredApps.emplace_back(id);
        changed = true;

        if (std::find(settings.pinnedApps.begin(), settings.pinnedApps.end(), id) != settings.pinnedApps.end())
            continue;

        // After the Cuarzo app before it in CuarzoApps that is pinned, else before the next one
        // (e.g. Settings, last), else at the end
        auto pos { settings.pinnedApps.end() };

        for (size_t j = i; j-- > 0;)
            if (auto it { std::find(settings.pinnedApps.begin(), settings.pinnedApps.end(), CuarzoApps[j]) }; it != settings.pinnedApps.end())
            {
                pos = it + 1;
                break;
            }

        if (pos == settings.pinnedApps.end())
            for (size_t j = i + 1; j < CuarzoApps.size(); j++)
                if (auto it { std::find(settings.pinnedApps.begin(), settings.pinnedApps.end(), CuarzoApps[j]) }; it != settings.pinnedApps.end())
                {
                    pos = it;
                    break;
                }

        settings.pinnedApps.insert(pos, id);
        Log(CZInfo, CZLN, "{} is new: pinned to the dock", id);
    }

    if (changed)
        settings.save();
}

bool Shelf::isPinned(const std::string &appId) const noexcept
{
    return std::find(settings.pinnedApps.begin(), settings.pinnedApps.end(), appId) != settings.pinnedApps.end();
}

void Shelf::setPinned(const std::string &id, bool pinned) noexcept
{
    std::string appId { id };

    // Without an entry: maybe an installed app whose windows don't say so (e.g. a Flatpak's,
    // see processAppId()). That one is pinned (it launches it), not an entry made from its windows
    if (pinned && xdgkit && !appId.empty() && !xdgkit->desktopEntry(appId))
        for (const App &app : m_apps)
            if (app.appId == appId && !app.windows.empty())
                if (auto installed { processAppId(app.windows.front()->props().appId) }; !installed.empty())
                {
                    Log(CZInfo, CZLN, "{} is {}: pinned as such", appId, installed);
                    appId = installed;
                    break;
                }

    if (appId.empty() || isPinned(appId) == pinned)
        return;

    if (pinned)
    {
        // Without an entry (e.g. run from a terminal): one made from its windows, so the dock can
        // launch it (see ownEntry()). Installed ones are copied only to be edited (see editApp())
        if (xdgkit && !xdgkit->desktopEntry(appId) && ownEntry(appId).empty())
            Log(CZWarning, CZLN, "{} pinned without an entry: it can't be launched from the dock", appId);

        settings.pinnedApps.push_back(appId);
    }
    else
        std::erase(settings.pinnedApps, appId);

    Log(CZInfo, CZLN, "{} {}", pinned ? "Pinned" : "Unpinned", appId);
    settings.save();
    updateModel();
}

void Shelf::setPinnedApps(const std::vector<std::string> &appIds) noexcept
{
    if (settings.pinnedApps == appIds)
        return;

    settings.pinnedApps = appIds;
    settings.save();
    updateModel();
}

bool Shelf::launch(const std::string &appId, const XDGGPU *gpu) noexcept
{
    auto entry { xdgkit ? xdgkit->desktopEntry(appId) : nullptr };

    if (!entry || entry->exec.empty())
    {
        Log(CZWarning, CZLN, "Can't launch {}: no desktop entry with an Exec key", appId);
        return false;
    }

    // On a graphics card chosen by the user (see Dock::buildAppMenu()), or as the app prefers. It
    // may be already running (e.g. hidden): the token lets it come forward
    MApp::Get()->requestActivationToken([entry, gpu = gpu ? std::optional(*gpu) : std::nullopt](const std::string &token){
        entry->launch(entry->exec, {}, gpu ? &*gpu : nullptr, token);
    }, appId);

    // The user launched it: Crystals shows its first window, wherever it opens (other windows
    // appearing in other workspaces only make their icon bounce, see Crystals' Attention)
    if (m_bus)
    {
        sd_bus_emit_signal(m_bus->bus(), "/org/cuarzo/Shelf", "org.cuarzo.Shelf", "AppLaunched", "s", appId.c_str());

        // Its windows' app id, if it's another one (Crystals matches it against theirs)
        if (!entry->startupWMClass.empty() && entry->startupWMClass != appId)
            sd_bus_emit_signal(m_bus->bus(), "/org/cuarzo/Shelf", "org.cuarzo.Shelf", "AppLaunched", "s", entry->startupWMClass.c_str());

        sd_bus_flush(m_bus->bus());
    }

    return true;
}

bool Shelf::LaunchpadInstalled() noexcept
{
    // Looked up once: in the PATH, like Crystals starts it
    static const bool installed { []{
        const char *env { getenv("PATH") };
        std::stringstream path { env ? env : "/usr/local/bin:/usr/bin" };

        for (std::string dir; std::getline(path, dir, ':');)
            if (!dir.empty() && access((dir + "/cz-launchpad").c_str(), X_OK) == 0)
                return true;

        return false;
    }() };
    return installed;
}

void Shelf::toggleLaunchpad(const std::string &screen) noexcept
{
    // Running (Crystals starts it hidden): toggled on that screen. Else started, which shows it
    if (m_bus)
    {
        sd_bus_message *call {};
        int r { sd_bus_message_new_method_call(m_bus->bus(), &call, "org.cuarzo.Launchpad", "/org/cuarzo/Launchpad", "org.cuarzo.Launchpad", "Toggle") };

        if (r >= 0)
            r = sd_bus_message_set_auto_start(call, false);

        if (r >= 0)
            r = sd_bus_message_append(call, "s", screen.c_str());

        if (r >= 0)
            r = sd_bus_call_async(m_bus->bus(), nullptr, call,
                [](sd_bus_message *reply, void *, sd_bus_error *) -> int {
                    if (sd_bus_message_is_method_error(reply, nullptr))
                        Spawn({ "cz-launchpad" });

                    return 0;
                }, nullptr, 2000000);

        sd_bus_message_unref(call);

        if (r >= 0)
        {
            sd_bus_flush(m_bus->bus());
            return;
        }
    }

    Spawn({ "cz-launchpad" });
}

bool Shelf::Spawn(const std::vector<std::string> &args) noexcept
{
    // Detached, started from a background thread: never blocks the UI
    return CZProcess::SpawnDetached(args);
}

void Shelf::OpenTrash() noexcept
{
    // Desk shows it in a folder window (with its Empty button)
    if (Shelf *shelf { GetShelf() }; shelf && shelf->m_deskRunning && shelf->m_bus)
    {
        sd_bus_call_method_async(shelf->m_bus->bus(), nullptr, DeskBusName, "/org/cuarzo/Desk", "org.cuarzo.Desk", "OpenTrash",
                                 nullptr, nullptr, "");
        sd_bus_flush(shelf->m_bus->bus());
        return;
    }

    // Not xdg-open: there's usually no x-scheme-handler/trash, so it falls back to the web browser.
    // GIO resolves trash:/// through GVfs (inode/directory), which opens the default file manager.
    Spawn({ "gio", "open", "trash:///" });
}

/* ----------------------------------------- Folders ----------------------------------------- */

std::filesystem::path Shelf::userDir(const std::string &key, const std::string &fallback) const noexcept
{
    namespace fs = std::filesystem;
    const fs::path home { xdgkit ? xdgkit->homeDir() : fs::path(getenv("HOME") ? getenv("HOME") : "/") };
    fs::path configHome { home / ".config" };

    if (const char *env { getenv("XDG_CONFIG_HOME") }; env && env[0] == '/')
        configHome = env;

    // user-dirs.dirs: XDG_DOWNLOAD_DIR="$HOME/Downloads"
    const std::string prefix { "XDG_" + key + "_DIR=" };
    std::ifstream in { configHome / "user-dirs.dirs" };
    std::string line;
    fs::path dir;

    while (std::getline(in, line))
    {
        if (!line.starts_with(prefix))
            continue;

        std::string value { line.substr(prefix.size()) };

        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);

        if (value.starts_with("$HOME"))
            dir = home / value.substr(value.size() > 5 && value[5] == '/' ? 6 : 5);
        else if (!value.empty() && value.front() == '/')
            dir = value;
    }

    // Pointing at $HOME means "disabled".
    if (dir.empty() || dir == home)
        dir = home / fallback;

    return dir.lexically_normal();
}

void Shelf::initFolders() noexcept
{
    // Never set (e.g. the first launch): the Downloads folder, like the macOS Dock's
    if (!settings.foldersSet)
    {
        settings.folders = { Settings::Folder { userDir("DOWNLOAD", "Downloads"), "date-added" } };
        settings.foldersSet = true;
        settings.save();
    }

    for (const auto &folder : settings.folders)
        m_folders.emplace_back(std::make_unique<FolderStack>(folder.path, FolderStack::SortFromKey(folder.sortBy)));
}

void Shelf::saveFolders() noexcept
{
    settings.folders.clear();

    for (const auto &folder : m_folders)
        settings.folders.emplace_back(Settings::Folder { folder->path(), FolderStack::SortKey(folder->sort()) });

    settings.foldersSet = true;
    settings.save();
}

bool Shelf::addFolder(const std::filesystem::path &path, size_t index) noexcept
{
    std::error_code ec;

    if (!std::filesystem::is_directory(path, ec))
        return false;

    std::filesystem::path normal { std::filesystem::path(path).lexically_normal() };

    if (normal.filename().empty() && normal != normal.root_path())
        normal = normal.parent_path(); // No trailing slash (as FolderStack keeps it)

    std::unique_ptr<FolderStack> stack;

    for (auto it = m_folders.begin(); it != m_folders.end(); it++)
    {
        if ((*it)->path() != normal)
            continue;

        if (size_t(it - m_folders.begin()) < index && index > 0)
            index--;

        stack = std::move(*it);
        m_folders.erase(it);
        break;
    }

    if (!stack)
        stack = std::make_unique<FolderStack>(normal, FolderStack::Sort::DateAdded);

    Log(CZInfo, CZLN, "Keeping the folder {} in the dock", stack->path().string());
    m_folders.insert(m_folders.begin() + std::min(index, m_folders.size()), std::move(stack));
    saveFolders();
    onFoldersChanged.notify();
    return true;
}

void Shelf::setFolderOrder(const std::vector<std::filesystem::path> &paths) noexcept
{
    std::vector<std::unique_ptr<FolderStack>> ordered;

    for (const auto &path : paths)
        for (auto &folder : m_folders)
            if (folder && folder->path() == path)
                ordered.emplace_back(std::move(folder));

    for (auto &folder : m_folders)
        if (folder)
            ordered.emplace_back(std::move(folder));

    const bool changed { !std::equal(ordered.begin(), ordered.end(), settings.folders.begin(), settings.folders.end(),
        [](const auto &a, const Settings::Folder &b){ return a->path() == b.path; }) };

    m_folders = std::move(ordered);

    if (!changed)
        return;

    saveFolders();
    onFoldersChanged.notify();
}

void Shelf::removeFolder(const std::filesystem::path &path) noexcept
{
    const auto count { std::erase_if(m_folders, [&path](const auto &f){ return f->path() == path; }) };

    if (count == 0)
        return;

    Log(CZInfo, CZLN, "Removed the folder {} from the dock", path.string());
    saveFolders();
    onFoldersChanged.notify();
}

void Shelf::setFolderSort(const std::filesystem::path &path, FolderStack::Sort sort) noexcept
{
    for (auto &folder : m_folders)
    {
        if (folder->path() != path || folder->sort() == sort)
            continue;

        folder->setSort(sort);
        saveFolders();
        return;
    }
}

// file:// URI of @p path, percent-encoded
static std::string FileURI(const std::filesystem::path &path) noexcept
{
    static constexpr const char *hex { "0123456789ABCDEF" };
    std::string uri { "file://" };

    for (const unsigned char c : path.string())
    {
        if (std::isalnum(c) || std::strchr("/-._~", c))
            uri += char(c);
        else
        {
            uri += '%';
            uri += hex[c >> 4];
            uri += hex[c & 15];
        }
    }

    return uri;
}

void Shelf::openFolder(const std::filesystem::path &path) noexcept
{
    const std::string uri { FileURI(path) };

    // Desk's FileManager1 (a window for it, or its window brought up), with a token so it takes the focus
    if (m_deskRunning && m_bus)
    {
        marco->requestActivationToken([uri](const std::string &token){
            Shelf *self { GetShelf() };

            if (!self || !self->m_bus)
                return;

            sd_bus_message *call {};
            int r { sd_bus_message_new_method_call(self->m_bus->bus(), &call, DeskBusName, "/org/freedesktop/FileManager1",
                                                   "org.freedesktop.FileManager1", "ShowFolders") };

            if (r >= 0)
                r = sd_bus_message_append_strv(call, std::array<char*, 2> { const_cast<char*>(uri.c_str()), nullptr }.data());

            if (r >= 0)
                r = sd_bus_message_append(call, "s", token.c_str());

            if (r >= 0)
                r = sd_bus_call_async(self->m_bus->bus(), nullptr, call, nullptr, nullptr, 0);

            if (call)
                sd_bus_message_unref(call);

            if (r < 0)
            {
                Log(CZWarning, CZLN, "Can't ask Desk to open {}: {}", uri, strerror(-r));
                Spawn({ "gio", "open", uri });
                return;
            }

            sd_bus_flush(self->m_bus->bus());
        }, DeskAppId);
        return;
    }

    Spawn({ "gio", "open", uri });
}

/* ------------------------------------- Own desktop entries ------------------------------------- */

namespace fs = std::filesystem;

UInt32 Shelf::windowProcess(const std::string &windowAppId) noexcept
{
    if (!m_bus || windowAppId.empty())
        return 0;

    // Crystals knows each window's process (see its ShellBus). Briefly blocking: it answers right away
    sd_bus_message *call { nullptr }, *reply { nullptr };
    sd_bus_error error SD_BUS_ERROR_NULL;
    UInt32 pid { 0 };

    if (sd_bus_message_new_method_call(m_bus->bus(), &call, "org.cuarzo.Crystals", "/org/cuarzo/Crystals",
                                       "org.cuarzo.Crystals", "AppProcess") >= 0 &&
        sd_bus_message_append(call, "s", windowAppId.c_str()) >= 0 &&
        sd_bus_call(m_bus->bus(), call, 1000000, &error, &reply) >= 0)
        sd_bus_message_read(reply, "u", &pid);
    else
        Log(CZWarning, CZLN, "Can't ask Crystals for the process of {}: {}", windowAppId, error.message ? error.message : "no reply");

    sd_bus_error_free(&error);
    sd_bus_message_unref(call);
    sd_bus_message_unref(reply);
    return pid;
}

std::string Shelf::processAppId(const std::string &windowAppId) noexcept
{
    if (windowAppId.empty() || !xdgkit)
        return {};

    if (auto it { m_processAppIds.find(windowAppId) }; it != m_processAppIds.end())
        return it->second;

    std::string appId;

    if (const UInt32 pid { windowProcess(windowAppId) })
    {
        // cgroup v2: "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-flatpak-io.jor.bugdom-1234.scope"
        std::ifstream file { "/proc/" + std::to_string(pid) + "/cgroup" };
        std::string line, path;

        while (std::getline(file, line))
            if (line.starts_with("0::"))
                path = line.substr(3);

        const std::string unit { path.substr(path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/') + 1) };

        if (auto id { XDGDesktopEntry::ScopeAppId(unit) }; !id.empty() && id != windowAppId && xdgkit->desktopEntry(id))
            appId = id;
    }

    // Asked once (the same answer for its other windows)
    m_processAppIds[windowAppId] = appId;

    if (!appId.empty())
        Log(CZInfo, CZLN, "Windows {} are {}'s (its process' unit)", windowAppId, appId);

    return appId;
}

std::vector<std::string> Shelf::windowCommand(const std::string &windowAppId) noexcept
{
    const UInt32 pid { windowProcess(windowAppId) };

    if (pid == 0)
        return {};

    std::ifstream file { "/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary };
    std::vector<std::string> args;

    for (std::string arg; std::getline(file, arg, '\0');)
        args.emplace_back(std::move(arg));

    return args;
}

// The installed entry of an id (not Cuarzo's own), in the usual applications folders
fs::path Shelf::installedEntry(const std::string &appId) noexcept
{
    if (!xdgkit || appId.empty())
        return {};

    std::vector<fs::path> dirs;

    if (const char *dataHome { getenv("XDG_DATA_HOME") }; dataHome && dataHome[0] == '/')
        dirs.emplace_back(fs::path(dataHome) / "applications");
    else if (!xdgkit->homeDir().empty())
        dirs.emplace_back(xdgkit->homeDir() / ".local/share/applications");

    for (const auto &dir : xdgkit->dataDirs())
        dirs.emplace_back(dir / "applications");

    std::string lower { appId };
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c){ return std::tolower(c); });

    // The first file wins (like XDGKit::desktopEntry()): a Hidden one means the app was removed
    for (const auto &dir : dirs)
        for (const auto &id : { appId, lower })
        {
            std::error_code ec;
            const fs::path file { dir / (id + ".desktop") };

            if (fs::is_regular_file(file, ec))
                return XDGDesktopEntry::Load(file) ? file : fs::path {};
        }

    return {};
}

fs::path Shelf::ownEntry(const std::string &appId) noexcept
{
    if (!xdgkit || appId.empty() || appId.find('/') != std::string::npos || appId.front() == '.')
        return {};

    const fs::path dir { xdgkit->cuarzoApplicationsDir() };

    if (dir.empty())
        return {};

    const auto entry { xdgkit->desktopEntry(appId) };

    if (entry && entry->path.parent_path() == dir)
        return entry->path;

    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path path { dir / ((entry ? entry->id : appId) + ".desktop") };

    if (entry)
    {
        // A copy of the installed one (replacing one of Cuarzo's that isn't valid, if any)
        fs::copy_file(entry->path, path, fs::copy_options::overwrite_existing, ec);

        if (ec)
        {
            Log(CZError, CZLN, "Can't copy {} to {}: {}", entry->path.string(), dir.string(), ec.message());
            return {};
        }

        Log(CZInfo, CZLN, "{}: own entry copied from {}", appId, entry->path.string());
    }
    else
    {
        // None: made from what its windows tell (they have the app id as theirs, see appIdForWindow())
        std::string windowAppId { appId };

        for (const App &app : m_apps)
            if (app.appId == appId && !app.windows.empty())
                windowAppId = app.windows.front()->props().appId;

        // Its name from the app id: "org.gnome.TextEditor" → "TextEditor", "foot" → "Foot"
        std::string name { appId.substr(appId.find_last_of('.') == std::string::npos ? 0 : appId.find_last_of('.') + 1) };

        if (name.empty())
            name = appId;

        name.front() = char(std::toupper((unsigned char)name.front()));

        std::string exec;

        for (const auto &arg : windowCommand(windowAppId))
            exec += (exec.empty() ? "" : " ") + AppEntryFile::QuoteArg(arg);

        AppEntryFile file;
        file.set("Name", name);
        file.set("Exec", exec);
        file.set("Icon", appId);
        file.set("StartupWMClass", windowAppId);
        file.set("Terminal", "false");

        if (!file.save(path))
        {
            Log(CZError, CZLN, "Can't write {}", path.string());
            return {};
        }

        Log(CZInfo, CZLN, "{}: own entry made from its windows (command: {})", appId, exec.empty() ? "unknown" : exec);
    }

    xdgkit->forgetDesktopEntry(appId);
    return path;
}

bool Shelf::restoreEntry(const std::string &appId) noexcept
{
    const auto entry { xdgkit ? xdgkit->desktopEntry(appId) : nullptr };

    // Only if there's an installed one to go back to (else the app would have none)
    if (!entry || entry->path.parent_path() != xdgkit->cuarzoApplicationsDir() || installedEntry(appId).empty())
        return false;

    std::error_code ec;
    fs::remove(entry->path, ec);

    if (ec)
    {
        Log(CZError, CZLN, "Can't remove {}: {}", entry->path.string(), ec.message());
        return false;
    }

    Log(CZInfo, CZLN, "{}: own entry removed, the installed one is used again", appId);
    entryChanged(appId);
    return true;
}

void Shelf::editApp(const std::string &appId) noexcept
{
    // Those closed are gone
    std::erase_if(m_editors, [](const auto &editor){ return !editor->mapped(); });

    for (const auto &editor : m_editors)
        if (editor->appId() == appId)
        {
            editor->activate();
            return;
        }

    const fs::path path { ownEntry(appId) };

    if (path.empty())
        return;

    auto &editor { *m_editors.emplace_back(std::make_unique<AppEditor>(appId, path)) };
    editor.setMapped(true);
    editor.activate();
}

void Shelf::entryChanged(const std::string &appId) noexcept
{
    if (xdgkit)
        xdgkit->forgetDesktopEntry(appId);

    assets.forgetAppIcon(appId);
    updateModel();
}
