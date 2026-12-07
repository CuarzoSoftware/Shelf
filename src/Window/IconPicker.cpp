#include <Window/IconPicker.h>
#include <Core/Shelf.h>
#include <Core/Log.h>
#include <CZ/AK/AKTheme.h>
#include <CZ/AssetBroker/ABCore.h>
#include <CZ/AssetBroker/ABIconKey.h>
#include <CZ/Core/CZCore.h>
#include <CZ/Core/CZKeymap.h>
#include <CZ/Core/CZTime.h>
#include <CZ/Core/CZMouseSettings.h>
#include <CZ/Core/CZEventSource.h>
#include <CZ/Core/Events/CZKeyboardKeyEvent.h>
#include <CZ/Core/Events/CZPointerButtonEvent.h>
#include <CZ/XDG/XDGKit.h>
#include <CZ/XDG/XDGIconTheme.h>
#include <CZ/XDG/XDGIconDirectory.h>
#include <CZ/XDG/XDGIcon.h>
#include <linux/input-event-codes.h>
#include <sys/eventfd.h>
#include <systemd/sd-bus.h>
#include <CZ/Core/CZBus.h>
#include <cstring>
#include <algorithm>
#include <unordered_set>

static const SkFontStyle Bold { SkFontStyle::kBold_Weight, SkFontStyle::kNormal_Width, SkFontStyle::kUpright_Slant };

static std::string Lowercase(std::string str) noexcept
{
    std::transform(str.begin(), str.end(), str.begin(), [](unsigned char c){ return std::tolower(c); });
    return str;
}

/* ------------------------------------------- Cells ------------------------------------------- */

IconPicker::Cell::Cell(IconPicker &p) noexcept :
    AKContainer(YGFlexDirectionColumn, false),
    picker(p),
    highlight(0, CZBorderRadius::Make(8), this)
{
    const SkRegion empty;
    layout().setAlignItems(YGAlignCenter);
    layout().setJustifyContent(YGJustifyCenter);
    layout().setGap(YGGutterRow, 6.f);
    layout().setPadding(YGEdgeHorizontal, 4.f);

    highlight.setInputRegion(&empty);
    highlight.layout().setPositionType(YGPositionTypeAbsolute);
    highlight.layout().setPosition(YGEdgeLeft, 0.f);
    highlight.layout().setPosition(YGEdgeTop, 0.f);
    highlight.layout().setWidthPercent(100.f);
    highlight.layout().setHeightPercent(100.f);

    image.setInputRegion(&empty);
    image.setSizeMode(AKImageFrame::SizeMode::Contain);
    image.layout().setWidth(IconSize);
    image.layout().setHeight(IconSize);
    image.layout().setFlexShrink(0.f);

    label.setInputRegion(&empty);
    label.setFontSize(11.f);
    label.setTextColor(AKTheme::Label);
    label.setTruncates(true);
    label.layout().setMaxWidth(CellWidth - 8.f);
    themeLabel.setInputRegion(&empty);
    themeLabel.setFontSize(9.5f);
    themeLabel.setTextColor(AKTheme::SecondaryLabel);
    themeLabel.setTruncates(true);
    themeLabel.layout().setMaxWidth(CellWidth - 8.f);
    themeLabel.layout().setMargin(YGEdgeTop, -4.f);
}

void IconPicker::Cell::bind(size_t i) noexcept
{
    index = i;
    const Item &item { *picker.m_shown[i] };
    label.setText(*item.name);
    themeLabel.setVisible(item.theme);

    if (item.theme)
        themeLabel.setText(item.theme->displayName);

    // Loaded when drawn (only the cells in view are), from its theme
    ABIconKey key;
    key.names = { *item.name };
    key.size = Int32(IconSize);
    key.themes = item.theme ? std::vector<std::string> { item.theme->name } : picker.m_drawThemes;
    image.setImageProvider(ABCore::IconProvider(key));

    highlight.setBackgroundColor(picker.m_selectedIndex == i ? AKTheme::UnemphasizedSelectedContentBackground.resolve(colorScheme()) : 0);
}

void IconPicker::Cell::pointerButtonEvent(const CZPointerButtonEvent &e)
{
    AKContainer::pointerButtonEvent(e);

    if (!e.pressed || e.button != BTN_LEFT)
        return;

    const UInt64 now { CZTime::Ms() };
    const bool twice { picker.m_lastClickIndex == index && now - picker.m_lastClickMs < CZMouseSettings::DoubleClickMs() };
    picker.m_lastClickIndex = index;
    picker.m_lastClickMs = now;
    picker.select(index);

    if (twice)
        picker.accept();
}

/* ------------------------------------------- Window ------------------------------------------- */

IconPicker::IconPicker(const std::string &current, std::function<void(const std::string&)> chosen) noexcept :
    m_chosen(std::move(chosen)),
    m_selected(current)
{
    layout().setFlexDirection(YGFlexDirectionColumn);
    layout().setWidth(DefaultWidth);
    layout().setHeight(DefaultHeight);
    setKeyboardFocusable(true);
    setMinSize(SkISize::Make(520, 300));
    setTitle("Choose Icon");

    const SkRegion empty;

    setColor(CZAdaptiveColor(0));
    setBlurMaterial(MBlurMaterial::Popover);
    background.setInputRegion(&empty);
    background.setDisabledColor(AKTheme::WindowBackground);
    background.layout().setPositionType(YGPositionTypeAbsolute);
    background.layout().setPosition(YGEdgeLeft, 0.f);
    background.layout().setPosition(YGEdgeTop, 0.f);
    background.layout().setWidthPercent(100.f);
    background.layout().setHeightPercent(100.f);

    /* Title bar: the window is dragged by it */

    titleBar.userCaps.add(UCWindowMove);
    titleBar.layout().setHeight(TitleBarHeight);
    titleBar.layout().setFlexShrink(0.f);
    titleBar.layout().setAlignItems(YGAlignCenter);
    titleBar.layout().setPadding(YGEdgeHorizontal, 10.f);
    titleBar.layout().setGap(YGGutterColumn, 8.f);
    titleLeft.layout().setWidth(TitleSideWidth);
    titleLeft.layout().setFlexShrink(0.f);
    titleLeft.layout().setAlignItems(YGAlignCenter);
    windowButtons.layout().setFlexShrink(0.f);
    titleRight.layout().setWidth(TitleSideWidth);
    titleRight.layout().setFlexShrink(0.f);
    titleRight.layout().setAlignItems(YGAlignCenter);
    titleRight.layout().setJustifyContent(YGJustifyFlexEnd);
    themePopUp.layout().setMaxWidth(TitleSideWidth);
    themePopUp.layout().setFlexShrink(1.f);
    themePopUp.setItems({ "All Themes" });
    themePopUp.setEnabled(false); // Until the themes are read
    themePopUp.onSelected.subscribe(this, [this](size_t index){ selectTheme(index); });
    titleBox.setInputRegion(&empty);
    titleBox.layout().setFlex(1.f);
    titleBox.layout().setMinWidth(0.f);
    titleBox.layout().setJustifyContent(YGJustifyCenter);
    title.setFontSize(13.f);
    title.setFontStyle(Bold);
    title.setTextColor(AKTheme::WindowFrameText);

    searchRow.layout().setFlexShrink(0.f);
    searchRow.layout().setPadding(YGEdgeHorizontal, 16.f);
    searchRow.layout().setPadding(YGEdgeVertical, 6.f);
    search.layout().setFlex(1.f);
    search.onTextChanged.subscribe(this, [this](const std::string &){ filter(); });
    search.onSubmit.subscribe(this, [this](const std::string &){ accept(); });

    /* The icons */

    grid.layout().setFlex(1.f);
    grid.layout().setMinHeight(0.f);
    grid.setCellSize(SkSize::Make(CellWidth, CellHeight));
    grid.setSpacing(4.f, 4.f);
    grid.setContentPadding(12.f);
    grid.makeCell = [this]{ return std::make_unique<Cell>(*this); };
    grid.bindCell = [](AKNode &cell, size_t index){ static_cast<Cell&>(cell).bind(index); };

    statusBox.setInputRegion(&empty);
    statusBox.layout().setPositionType(YGPositionTypeAbsolute);
    statusBox.layout().setPosition(YGEdgeTop, 160.f);
    statusBox.layout().setPosition(YGEdgeLeft, 0.f);
    statusBox.layout().setWidthPercent(100.f);
    statusBox.layout().setJustifyContent(YGJustifyCenter);
    status.setInputRegion(&empty);
    status.setFontSize(13.f);
    status.setTextColor(AKTheme::SecondaryLabel);

    /* Footer */

    footer.layout().setFlexShrink(0.f);
    footer.layout().setAlignItems(YGAlignCenter);
    footer.layout().setPadding(YGEdgeHorizontal, 16.f);
    footer.layout().setPadding(YGEdgeVertical, 12.f);
    footer.layout().setGap(YGGutterColumn, 8.f);
    selectedName.setFontSize(12.f);
    selectedName.setTextColor(AKTheme::SecondaryLabel);
    selectedName.setTruncates(true);
    selectedName.layout().setFlex(1.f);
    selectedName.layout().setMinWidth(0.f);

    for (AKButton *button : { &fromFile, &cancel, &choose })
    {
        button->layout().setMinWidth(80.f);
        button->layout().setFlexShrink(0.f);
    }

    for (AKButton *button : { &fromFile, &cancel })
    {
        button->setBackgroundColor(CZAdaptiveColor(0xFFEDEDED, 0xFF3A3A3C));
        button->setContentColor(AKTheme::ControlText);
        button->setAutoContentColor(false);
    }

    fromFile.onClick.subscribe(this, [this](const auto &){ chooseFile(); });
    choose.setBackgroundColor(AKTheme::ControlAccent);
    choose.setContentColor(AKTheme::White);
    choose.setAutoContentColor(false);
    choose.setEnabled(false);
    cancel.onClick.subscribe(this, [this](const auto &){ close(); });
    choose.onClick.subscribe(this, [this](const auto &){ accept(); });

    // Closed from its close button or the compositor
    onMappedChanged.subscribe(this, [this]{
        if (!mapped())
            m_done = true;
    });

    /* Every icon name, in the background (an XDGKit of its own: they aren't shared between threads) */

    m_eventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    if (m_eventFd >= 0)
        m_source = CZEventSource::Make(m_eventFd, EPOLLIN, CZOwn::Own, [this](int fd, UInt32, CZEventSource*){
            eventfd_t value;
            eventfd_read(fd, &value);
            loaded();
        });

    if (!m_source)
    {
        Log(CZError, CZLN, "Can't read the icons in the background");
        status.setText("Can't read the icons");
        return;
    }

    m_drawThemes = { DOCK_ICON_THEME, "" };

    m_thread = std::thread([this]{
        auto kit { XDGKit::Make() };

        if (kit)
            for (const auto &[name, theme] : kit->iconThemeManager().themes())
            {
                if (m_quit)
                    break;

                // Not those meant to be hidden (e.g. cursor themes)
                if (theme->hidden())
                    continue;

                Theme info;
                info.name = name;
                info.displayName = theme->displayName().empty() ? name : std::string(theme->displayName());
                info.inherits = theme->inherits();
                std::unordered_set<std::string_view> seen;

                for (const auto *dirs : { &theme->iconDirectories(), &theme->scaledIconDirectories() })
                    for (const auto &dir : *dirs)
                        for (const auto &[icon, unused] : dir.icons())
                            if (seen.insert(icon).second)
                                info.icons.emplace_back(icon);

                if (info.icons.empty())
                    continue;

                std::sort(info.icons.begin(), info.icons.end());
                m_loadingThemes.emplace_back(std::move(info));
            }

        std::sort(m_loadingThemes.begin(), m_loadingThemes.end(), [](const Theme &a, const Theme &b){
            return a.displayName < b.displayName;
        });

        eventfd_write(m_eventFd, 1);
    });
}

IconPicker::~IconPicker() noexcept
{
    endFileRequest();
    m_quit = true;

    if (m_thread.joinable())
        m_thread.join();

    m_source.reset(); // Closes the eventfd (later: see CZEventSource)
}

void IconPicker::loaded() noexcept
{
    if (m_thread.joinable())
        m_thread.join();

    m_themes = std::move(m_loadingThemes);
    m_source.reset();

    // Every theme's icons, the versions of an icon side by side (themes by display name)
    for (const auto &theme : m_themes)
        for (const auto &icon : theme.icons)
            m_allItems.push_back({ &icon, &theme });

    std::stable_sort(m_allItems.begin(), m_allItems.end(), [](const Item &a, const Item &b){ return *a.name < *b.name; });
    Log(CZDebug, CZLN, "Icon picker: {} icons in {} themes", m_allItems.size(), m_themes.size());

    // The dock's theme first (else All Themes)
    std::vector<std::string> items { "All Themes" };
    size_t dockTheme { 0 };

    for (size_t i = 0; i < m_themes.size(); i++)
    {
        items.emplace_back(m_themes[i].displayName);

        if (m_themes[i].name == DOCK_ICON_THEME)
            dockTheme = i + 1;
    }

    themePopUp.setItems(items, dockTheme);
    themePopUp.setEnabled(true);
    selectTheme(dockTheme);
}

void IconPicker::selectTheme(size_t index) noexcept
{
    if (index > m_themes.size())
        return;

    if (index == 0)
    {
        m_theme.clear();
        m_items = m_allItems;
    }
    else
    {
        m_theme = m_themes[index - 1].name;
        m_drawThemes = { m_theme };

        // Its icons and those of the themes it inherits (recursively, once each)
        auto &names { m_themeNames[m_theme] };

        if (names.empty())
        {
            std::vector<std::string> pending { m_theme }, visited;

            while (!pending.empty())
            {
                const std::string name { std::move(pending.back()) };
                pending.pop_back();

                if (std::find(visited.begin(), visited.end(), name) != visited.end())
                    continue;

                visited.push_back(name);

                for (const auto &theme : m_themes)
                    if (theme.name == name)
                    {
                        names.insert(names.end(), theme.icons.begin(), theme.icons.end());
                        pending.insert(pending.end(), theme.inherits.begin(), theme.inherits.end());
                    }
            }

            // Every theme falls back to hicolor (where apps install their icons)
            if (std::find(visited.begin(), visited.end(), "hicolor") == visited.end())
                for (const auto &theme : m_themes)
                    if (theme.name == "hicolor")
                        names.insert(names.end(), theme.icons.begin(), theme.icons.end());

            std::sort(names.begin(), names.end());
            names.erase(std::unique(names.begin(), names.end()), names.end());
        }

        m_items.clear();

        for (const auto &name : names)
            m_items.push_back({ &name, nullptr });
    }

    filter();

    if (m_selectedIndex)
        grid.scrollToItem(*m_selectedIndex);
}

void IconPicker::filter() noexcept
{
    if (m_themes.empty() && m_thread.joinable())
        return; // Still loading

    // Exact match, then those starting with it, then those containing it
    const std::string query { Lowercase(search.text()) };
    std::vector<const Item*> exact, prefix, contains;
    const std::string *lastName { nullptr };
    std::string lower;

    for (const auto &item : m_items)
    {
        if (query.empty())
        {
            contains.push_back(&item);
            continue;
        }

        // Versions of the same icon come together: lowercased once
        if (!lastName || *lastName != *item.name)
        {
            lower = Lowercase(*item.name);
            lastName = item.name;
        }

        const size_t at { lower.find(query) };

        if (at == std::string::npos)
            continue;

        (lower.size() == query.size() ? exact : at == 0 ? prefix : contains).push_back(&item);
    }

    m_shown = std::move(exact);
    m_shown.insert(m_shown.end(), prefix.begin(), prefix.end());
    m_shown.insert(m_shown.end(), contains.begin(), contains.end());

    // The selected one stays selected if it's still shown
    m_selectedIndex.reset();

    for (size_t i = 0; i < m_shown.size(); i++)
    {
        const Item &item { *m_shown[i] };

        if (*item.name != m_selected)
            continue;

        // Its version, else the first one
        if (!m_selectedIndex)
            m_selectedIndex = i;

        if (!item.theme || item.theme->name == m_selectedTheme)
        {
            m_selectedIndex = i;
            break;
        }
    }

    status.setText(m_items.empty() ? "No icons found" : "No icons match");
    statusBox.setVisible(m_shown.empty());
    grid.setItemCount(m_shown.size());
    grid.reloadItems();
    updateFooter();
}

void IconPicker::updateFooter() noexcept
{
    if (m_selectedIndex)
    {
        const Item &item { *m_shown[*m_selectedIndex] };
        selectedName.setText(*item.name + (item.theme ? " (" + item.theme->displayName + ")" : ""));
    }
    else
        selectedName.setText(m_shown.empty() ? "" : std::to_string(m_shown.size()) + " icons");

    choose.setEnabled(m_selectedIndex.has_value());
}

void IconPicker::select(std::optional<size_t> index) noexcept
{
    const auto old { m_selectedIndex };
    m_selectedIndex = index;

    if (index)
    {
        m_selected = *m_shown[*index]->name;
        m_selectedTheme = m_shown[*index]->theme ? m_shown[*index]->theme->name : std::string {};
    }

    for (const auto &i : { old, index })
        if (i)
            grid.reloadItem(*i);

    updateFooter();
}

void IconPicker::accept() noexcept
{
    // Enter in the search field with a single match: that one
    if (!m_selectedIndex && m_shown.size() == 1)
        select(0);

    if (m_done || !m_selectedIndex)
        return;

    m_done = true;
    const Item &item { *m_shown[*m_selectedIndex] };
    std::string name { *item.name };
    const std::string theme { item.theme ? item.theme->name : m_theme };

    // From a theme the dock doesn't draw icons from: its file (looks like it did here)
    if (!theme.empty() && theme != DOCK_ICON_THEME && GetShelf()->xdgkit)
    {
        if (const auto *icon { GetShelf()->xdgkit->iconThemeManager().findIcon(name, 256, 1, XDGIcon::SVG | XDGIcon::PNG, { theme }) })
        {
            const auto path { icon->getPath(icon->extensions() & XDGIcon::SVG ? XDGIcon::SVG : XDGIcon::PNG) };

            if (!path.empty())
                name = path.string();
        }
    }

    auto chosen { std::move(m_chosen) };
    setMapped(false); // Destroyed by its owner (see AppEditor)

    if (chosen)
        chosen(name);
}

/* ---------------------------------------- From a file ---------------------------------------- */

static constexpr const char *PortalName { "org.freedesktop.portal.Desktop" };
static constexpr const char *PortalPath { "/org/freedesktop/portal/desktop" };

static std::string UriToPath(std::string_view uri) noexcept
{
    if (!uri.starts_with("file://"))
        return {};

    uri.remove_prefix(7);

    // file://host/path: only local ones
    if (const auto slash { uri.find('/') }; slash == std::string_view::npos)
        return {};
    else
        uri.remove_prefix(slash);

    std::string path;

    for (size_t i = 0; i < uri.size(); i++)
    {
        if (uri[i] == '%' && i + 2 < uri.size() + 0 && std::isxdigit(static_cast<unsigned char>(uri[i + 1])) && std::isxdigit(static_cast<unsigned char>(uri[i + 2])))
        {
            path += char(std::stoi(std::string(uri.substr(i + 1, 2)), nullptr, 16));
            i += 2;
        }
        else
            path += uri[i];
    }

    return path;
}

void IconPicker::endFileRequest() noexcept
{
    if (m_fileCall)
        sd_bus_slot_unref(m_fileCall);

    if (m_fileResponse)
        sd_bus_slot_unref(m_fileResponse);

    m_fileCall = m_fileResponse = nullptr;
    m_fileRequest.clear();
    m_choosingFile = false;
    fromFile.setEnabled(true);
}

void IconPicker::chooseFile() noexcept
{
    if (m_choosingFile || m_done)
        return;

    if (!m_bus)
        m_bus = CZBus::GetOrMakeUser();

    if (!m_bus)
    {
        Log(CZError, CZLN, "No session bus: can't open the file chooser");
        return;
    }

    sd_bus *bus { m_bus->bus() };

    // The answer: a Response signal from the request (its path comes with the call's reply, but
    // it's known beforehand too: listened to from the portal, whichever the path, then compared)
    int ret { sd_bus_match_signal_async(bus, &m_fileResponse, PortalName, nullptr, "org.freedesktop.portal.Request", "Response",
        [](sd_bus_message *m, void *data, sd_bus_error*) -> int {
            static_cast<IconPicker*>(data)->fileResponse(m);
            return 0;
        }, nullptr, this) };

    sd_bus_message *m {};

    if (ret >= 0)
        ret = sd_bus_message_new_method_call(bus, &m, PortalName, PortalPath, "org.freedesktop.portal.FileChooser", "OpenFile");

    // (parent window, title, options). Options: modal, and the pictures an icon can be (the
    // filter: its name and its globs, (us) with 0 for a glob)
    if (ret >= 0) ret = sd_bus_message_append(m, "ss", "", "Choose an Icon");
    if (ret >= 0) ret = sd_bus_message_open_container(m, 'a', "{sv}");
    if (ret >= 0) ret = sd_bus_message_append(m, "{sv}", "handle_token", "s", ("czshelf" + std::to_string(CZTime::Ms())).c_str());
    if (ret >= 0) ret = sd_bus_message_append(m, "{sv}", "modal", "b", 1);
    if (ret >= 0) ret = sd_bus_message_append(m, "{sv}", "multiple", "b", 0);
    if (ret >= 0) ret = sd_bus_message_append(m, "{sv}", "accept_label", "s", "Choose");
    if (ret >= 0) ret = sd_bus_message_open_container(m, 'e', "sv");
    if (ret >= 0) ret = sd_bus_message_append(m, "s", "filters");
    if (ret >= 0) ret = sd_bus_message_open_container(m, 'v', "a(sa(us))");
    if (ret >= 0) ret = sd_bus_message_append(m, "a(sa(us))", 1, "Pictures (PNG, SVG)", 4, 0u, "*.png", 0u, "*.PNG", 0u, "*.svg", 0u, "*.SVG");
    if (ret >= 0) ret = sd_bus_message_close_container(m);
    if (ret >= 0) ret = sd_bus_message_close_container(m);
    if (ret >= 0) ret = sd_bus_message_close_container(m);

    if (ret >= 0)
        ret = sd_bus_call_async(bus, &m_fileCall, m, [](sd_bus_message *reply, void *data, sd_bus_error*) -> int {
            auto &self { *static_cast<IconPicker*>(data) };
            const char *path {};

            if (sd_bus_message_is_method_error(reply, nullptr) || sd_bus_message_read(reply, "o", &path) < 0 || !path)
            {
                const sd_bus_error *error { sd_bus_message_get_error(reply) };
                Log(CZError, CZLN, "The file chooser couldn't be opened: {}", error && error->message ? error->message : "bad reply");
                self.endFileRequest();
                return 0;
            }

            self.m_fileRequest = path;
            return 0;
        }, this, 0);

    if (m)
        sd_bus_message_unref(m);

    if (ret < 0)
    {
        Log(CZError, CZLN, "The file chooser couldn't be asked for: {}", strerror(-ret));
        endFileRequest();
        return;
    }

    m_choosingFile = true;
    fromFile.setEnabled(false);
    sd_bus_flush(bus);
}

void IconPicker::fileResponse(sd_bus_message *m) noexcept
{
    // Of this request (the reply with its path comes before the user answers)
    const char *path { sd_bus_message_get_path(m) };

    if (!m_choosingFile || m_fileRequest.empty() || !path || m_fileRequest != path)
        return;

    UInt32 response { 2 };
    std::string file;

    // (response, results): 0 if chosen, results["uris"] = as
    if (sd_bus_message_read(m, "u", &response) >= 0 && response == 0 && sd_bus_message_enter_container(m, 'a', "{sv}") >= 0)
    {
        while (file.empty() && sd_bus_message_enter_container(m, 'e', "sv") > 0)
        {
            const char *key {};

            if (sd_bus_message_read(m, "s", &key) >= 0 && key && std::string_view(key) == "uris" &&
                sd_bus_message_enter_container(m, 'v', "as") >= 0)
            {
                if (sd_bus_message_enter_container(m, 'a', "s") >= 0)
                {
                    const char *uri {};

                    if (sd_bus_message_read(m, "s", &uri) > 0 && uri)
                        file = UriToPath(uri);

                    while (sd_bus_message_read(m, "s", &uri) > 0) {}
                    sd_bus_message_exit_container(m);
                }

                sd_bus_message_exit_container(m);
            }
            else
                sd_bus_message_skip(m, "v");

            sd_bus_message_exit_container(m);
        }
    }

    endFileRequest();

    // Cancelled: back to the icons
    if (file.empty() || m_done)
        return;

    m_done = true;
    auto chosen { std::move(m_chosen) };
    setMapped(false); // Destroyed by its owner (see AppEditor)

    if (chosen)
        chosen(file);
}

void IconPicker::close() noexcept
{
    m_done = true;
    setMapped(false);
}

void IconPicker::keyboardKeyEvent(const CZKeyboardKeyEvent &e)
{
    MToplevel::keyboardKeyEvent(e);

    if (!e.isPressed)
        return;

    auto keymap { CZCore::Get()->keymap() };
    const bool ctrl { keymap && (keymap->pressedKeys().contains(KEY_LEFTCTRL) || keymap->pressedKeys().contains(KEY_RIGHTCTRL)) };

    if (e.code == KEY_ESC || (ctrl && e.code == KEY_W))
        close();
    else if ((e.code == KEY_ENTER || e.code == KEY_KPENTER) && !search.editor.hasKeyboardFocus())
        accept();
}
