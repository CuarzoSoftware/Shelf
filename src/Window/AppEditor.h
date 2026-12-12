#ifndef APPEDITOR_H
#define APPEDITOR_H

#include <Core/Types.h>
#include <CZ/Marco/Roles/MToplevel.h>
#include <CZ/Marco/Nodes/MVibrancyView.h>
#include <CZ/AK/Nodes/AKContainer.h>
#include <CZ/AK/Nodes/AKWindowButtonGroup.h>
#include <CZ/AK/Nodes/AKImageFrame.h>
#include <CZ/AK/Nodes/AKTextInput.h>
#include <CZ/AK/Nodes/AKIconButton.h>
#include <CZ/AK/Nodes/AKCheckBox.h>
#include <CZ/AK/Nodes/AKButton.h>
#include <CZ/AK/Nodes/AKText.h>
#include <CZ/Core/CZTimer.h>
#include <Window/IconPicker.h>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

/**
 * @brief Edits the desktop entry of an app of the dock (its "Edit App…" menu item): its name,
 *        description, icon, command, environment variables, the app id of its windows and whether
 *        it prefers the dedicated graphics card.
 *
 * [title bar: window buttons, "Edit <name>"]
 * [header: the icon (as typed), the entry's file]
 * [Name, Description, Icon (a theme icon name or a picture's path, or Choose… one, see IconPicker), Command]
 * [Environment: a NAME / value row each (− removes it), "Add Variable"]
 * [Window ID (StartupWMClass), Use the dedicated graphics card]
 * [Restore Original                                                          Cancel, Save]
 *
 * It edits the app's own entry, in Cuarzo's applications folder (see Shelf::ownEntry()), which
 * every Cuarzo app uses instead of the installed one. Save writes it (the keys not shown, comments
 * and the other groups are kept, see AppEntryFile) and the dock shows the changes right away. The
 * variables are set by the command: `env NAME=value ... <command>`. A name or description changed
 * replaces its translations. Restore Original removes it: the installed entry is used again
 * (only shown if there's one).
 *
 * Escape (or ⌃W) closes it without saving, Enter in a field saves.
 */
class AppEditor final : public MToplevel
{
public:
    AppEditor(const std::string &appId, const std::filesystem::path &entry) noexcept;

    const std::string &appId() const noexcept { return m_appId; }

    static constexpr Int32 Width            { 480 };
    static constexpr Int32 TitleBarHeight   { 28 };
    static constexpr SkScalar Padding       { 20.f };
    static constexpr SkScalar LabelWidth    { 96.f };
    static constexpr SkScalar Gap           { 8.f };
    static constexpr SkScalar IconSize      { 48.f };

    /// A label and its value (a field, or anything) in a row.
    struct Row : public AKContainer
    {
        Row(const std::string &label, AKNode *parent) noexcept;
        AKText label;
        AKContainer value { YGFlexDirectionColumn, false, this };
    };

    /// An environment variable.
    struct Variable : public AKContainer
    {
        Variable(AKNode *parent) noexcept;
        AKTextInput name { "NAME", this };
        AKTextInput value { "value", this };
        AKIconButton remove { "remove", 18, this };
    };

    MVibrancyView background { this };

    /* Title bar */
    AKContainer titleBar { YGFlexDirectionRow, false, this };
    AKWindowButtonGroup windowButtons { &titleBar };
    AKContainer titleBox { YGFlexDirectionRow, false, &titleBar };
    AKText title { "", &titleBox };
    AKContainer titleSpacer { YGFlexDirectionRow, false, &titleBar };

    AKContainer body { YGFlexDirectionColumn, false, this };

    /* Header */
    AKContainer header { YGFlexDirectionRow, false, &body };
    AKImageFrame icon { &header };
    AKContainer headerTexts { YGFlexDirectionColumn, false, &header };
    AKText headerName { "", &headerTexts };
    AKText headerFile { "", &headerTexts };

    /* Fields */
    Row nameRow { "Name:", &body };
    AKTextInput name { "Name", &nameRow.value };
    Row commentRow { "Description:", &body };
    AKTextInput comment { "What it is (optional)", &commentRow.value };
    Row iconRow { "Icon:", &body };
    AKContainer iconField { YGFlexDirectionRow, false, &iconRow.value };
    AKTextInput iconName { "A theme icon name, or a picture's path", &iconField };
    AKButton chooseIcon { "Choose…", &iconField }; ///< See IconPicker
    Row commandRow { "Command:", &body };
    AKTextInput command { "The program and its arguments", &commandRow.value };
    Row environmentRow { "Environment:", &body };
    AKContainer variables { YGFlexDirectionColumn, false, &environmentRow.value };
    AKContainer addVariableRow { YGFlexDirectionRow, false, &environmentRow.value };
    AKButton addVariable { "Add Variable", &addVariableRow };
    Row windowRow { "Window ID:", &body };
    AKTextInput windowId { "The app id of its windows (optional)", &windowRow.value };
    Row gpuRow { "", &body };
    AKCheckBox dedicatedGPU { "Use the dedicated graphics card", false, &gpuRow.value };

    /* Buttons */
    AKContainer buttons { YGFlexDirectionRow, false, &body };
    AKButton restore { "Restore Original", &buttons };
    AKContainer buttonsSpacer { YGFlexDirectionRow, false, &buttons };
    AKButton cancel { "Cancel", &buttons };
    AKButton save { "Save", &buttons };

protected:
    void keyboardKeyEvent(const CZKeyboardKeyEvent &e) override;

private:
    void load() noexcept;
    void saveEntry() noexcept;
    void close() noexcept;
    Variable &addVariableRowFor(const std::string &name, const std::string &value) noexcept;
    void updateIcon() noexcept;
    void updateSave() noexcept;

    std::string m_appId;
    std::filesystem::path m_entry;
    std::string m_loadedName, m_loadedComment, m_loadedExec;
    std::vector<std::unique_ptr<Variable>> m_variables; // Removed ones are hidden (see Variable::remove)
    CZTimer m_iconTimer; // The icon follows what's typed (a moment later)
    std::unique_ptr<IconPicker> m_iconPicker; // Destroyed once closed (the next time, or with this)
};

#endif // APPEDITOR_H
