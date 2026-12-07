#ifndef ICONPICKER_H
#define ICONPICKER_H

#include <Core/Types.h>
#include <CZ/Marco/Roles/MToplevel.h>
#include <CZ/Marco/Nodes/MVibrancyView.h>
#include <CZ/AK/Nodes/AKContainer.h>
#include <CZ/AK/Nodes/AKWindowButtonGroup.h>
#include <CZ/AK/Nodes/AKSearchField.h>
#include <CZ/AK/Nodes/AKGridView.h>
#include <CZ/AK/Nodes/AKImageFrame.h>
#include <CZ/AK/Nodes/AKRoundSolidColor.h>
#include <CZ/AK/Nodes/AKButton.h>
#include <CZ/AK/Nodes/AKText.h>
#include <CZ/Marco/Nodes/MPopUpButton.h>
#include <atomic>
#include <unordered_map>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace CZ { class CZEventSource; class CZBus; }
struct sd_bus_slot;
struct sd_bus_message;

/**
 * @brief Chooses a theme icon (AppEditor's "Choose…"): every icon of the installed themes in a
 *        grid, with a search field on top, like a Desk window's icons.
 *
 * [title bar: window buttons, "Choose Icon", the theme (pop-up)]
 * [search field]
 * [the icons (their pictures and names), only those whose names contain what's typed: exact
 *  matches first, then those starting with it]
 * [the one selected                                                         Cancel, Choose]
 *
 * The names are read in the background (all the themes' icon directories, about 20k names), and
 * only the icons in view are loaded, through the asset broker. The theme pop-up shows the icons
 * of a theme (its own and those it inherits, e.g. hicolor's app icons) drawn from it, or those of
 * every theme (All Themes: each theme's own version of an icon, side by side, with the theme's
 * name under it). It starts on the dock's theme.
 * "From File…" picks a picture instead (PNG or SVG) with the desktop's file chooser (the XDG
 * desktop portal's): its path is what's chosen (the file is used where it is, not copied).
 * Choosing an icon gives its name, or, from a theme the dock doesn't use, the path of its file
 * (so it looks like it did here). Clicking selects, double clicking (or Enter, or Choose) chooses. Escape (or ⌘W) closes it.
 */
class IconPicker final : public MToplevel
{
public:
    /// @p chosen gets the icon name chosen (once), then it unmaps itself: its owner destroys it later.
    IconPicker(const std::string &current, std::function<void(const std::string &name)> chosen) noexcept;
    ~IconPicker() noexcept;

    static constexpr Int32 DefaultWidth     { 640 };
    static constexpr SkScalar TitleSideWidth { 180.f };
    static constexpr Int32 DefaultHeight    { 520 };
    static constexpr Int32 TitleBarHeight   { 28 };
    static constexpr SkScalar CellWidth     { 92.f };
    static constexpr SkScalar CellHeight    { 96.f };
    static constexpr SkScalar IconSize      { 40.f };

    /// An icon of the grid.
    struct Cell : public AKContainer
    {
        Cell(IconPicker &picker) noexcept;
        void bind(size_t index) noexcept;
        void pointerButtonEvent(const CZPointerButtonEvent &e) override;
        IconPicker &picker;
        size_t index { 0 };
        AKRoundSolidColor highlight;
        AKImageFrame image { this };
        AKText label { "", this };
        AKText themeLabel { "", this }; ///< All Themes: whose it is
    };

    MVibrancyView background { this };

    /* Title bar */
    AKContainer titleBar { YGFlexDirectionRow, false, this };
    AKContainer titleLeft { YGFlexDirectionRow, false, &titleBar };  ///< As wide as titleRight: the title stays centered
    AKWindowButtonGroup windowButtons { &titleLeft };
    AKContainer titleBox { YGFlexDirectionRow, false, &titleBar };
    AKText title { "Choose Icon", &titleBox };
    AKContainer titleRight { YGFlexDirectionRow, false, &titleBar };
    MPopUpButton themePopUp { {}, &titleRight };

    AKContainer searchRow { YGFlexDirectionRow, false, this };
    AKSearchField search { "Search Icons", &searchRow };

    AKGridView grid { this };
    AKContainer statusBox { YGFlexDirectionRow, false, this }; ///< Over the grid while it's empty
    AKText status { "Loading icons…", &statusBox };

    /* Footer */
    AKContainer footer { YGFlexDirectionRow, false, this };
    AKText selectedName { "", &footer };
    AKButton fromFile { "From File…", &footer };
    AKButton cancel { "Cancel", &footer };
    AKButton choose { "Choose", &footer };

protected:
    void keyboardKeyEvent(const CZKeyboardKeyEvent &e) override;

private:
    friend struct Cell;
    void loaded() noexcept;
    void selectTheme(size_t index) noexcept; // Of themePopUp (0: All Themes)
    void filter() noexcept;
    void select(std::optional<size_t> index) noexcept;
    void updateFooter() noexcept;
    void accept() noexcept;
    void close() noexcept;

    // The file chooser (org.freedesktop.portal.FileChooser.OpenFile)
    void chooseFile() noexcept;
    void fileResponse(sd_bus_message *m) noexcept;
    void endFileRequest() noexcept;
    std::shared_ptr<CZBus> m_bus;
    sd_bus_slot *m_fileCall {}, *m_fileResponse {};
    std::string m_fileRequest; // The request's object path, once known
    bool m_choosingFile { false };

    std::function<void(const std::string&)> m_chosen;
    std::string m_selected, m_selectedTheme; // Its name and theme (kept while filtering; the theme only with All Themes)

    // Read in the background
    struct Theme
    {
        std::string name, displayName;
        std::vector<std::string> inherits, icons;
    };
    // An icon: its name, and with All Themes, the theme whose version it is (drawn from it)
    struct Item
    {
        const std::string *name;
        const Theme *theme { nullptr };
    };
    std::vector<Item> m_items;            // Those of the theme shown
    std::vector<Item> m_allItems;         // Every theme's (made once), by name
    std::vector<Theme> m_themes;          // Those with icons, by display name (themePopUp's items after All Themes)
    std::unordered_map<std::string, std::vector<std::string>> m_themeNames; // Of a theme and those it inherits (made once)
    std::string m_theme;                  // Shown (empty: All Themes)
    std::vector<std::string> m_drawThemes; // The icons are drawn from (see Cell::bind())
    std::vector<const Item*> m_shown;     // Those matching the search, in order
    std::optional<size_t> m_selectedIndex;   // Into m_shown
    bool m_done { false };
    UInt64 m_lastClickMs { 0 };
    size_t m_lastClickIndex { SIZE_MAX };

    // The names, read in the background (see loaded())
    std::thread m_thread;
    std::atomic<bool> m_quit { false };
    std::vector<Theme> m_loadingThemes;
    int m_eventFd { -1 };
    std::shared_ptr<CZEventSource> m_source;
};

#endif // ICONPICKER_H
