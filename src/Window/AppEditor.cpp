#include <Window/AppEditor.h>
#include <Core/AppEntryFile.h>
#include <Core/Shelf.h>
#include <Core/Log.h>
#include <CZ/AK/AKTheme.h>
#include <CZ/Core/CZCore.h>
#include <CZ/Core/CZKeymap.h>
#include <CZ/Core/Events/CZKeyboardKeyEvent.h>
#include <CZ/XDG/XDGDesktopEntry.h>
#include <CZ/XDG/XDGGPU.h>
#include <linux/input-event-codes.h>

namespace fs = std::filesystem;

static const SkFontStyle Bold { SkFontStyle::kBold_Weight, SkFontStyle::kNormal_Width, SkFontStyle::kUpright_Slant };

// "~/..." for files in the home folder
static std::string ShownPath(const fs::path &path) noexcept
{
    const auto &home { GetShelf()->xdgkit->homeDir() };
    const std::string str { path.string() };

    if (!home.empty() && str.starts_with(home.string() + "/"))
        return "~" + str.substr(home.string().size());

    return str;
}

AppEditor::Row::Row(const std::string &text, AKNode *parent) noexcept :
    AKContainer(YGFlexDirectionRow, false, parent),
    label(text, this)
{
    layout().setAlignItems(YGAlignFlexStart);
    layout().setGap(YGGutterColumn, Gap);
    label.setFontSize(13.f);
    label.setTextColor(AKTheme::Label);
    label.layout().setWidth(LabelWidth);
    label.layout().setFlexShrink(0.f);
    label.layout().setMargin(YGEdgeTop, 4.f); // Centered on a field's first line
    label.layout().setAlignSelf(YGAlignFlexStart);
    value.layout().setFlex(1.f);
    value.layout().setMinWidth(0.f);
    value.layout().setGap(YGGutterRow, 6.f);
}

AppEditor::Variable::Variable(AKNode *parent) noexcept : AKContainer(YGFlexDirectionRow, false, parent)
{
    layout().setAlignItems(YGAlignCenter);
    layout().setGap(YGGutterColumn, 6.f);
    name.layout().setWidth(130.f);
    name.layout().setFlexShrink(0.f);
    value.layout().setFlex(1.f);
    value.layout().setMinWidth(0.f);
    remove.layout().setFlexShrink(0.f);
}

AppEditor::AppEditor(const std::string &appId, const fs::path &entry) noexcept :
    m_appId(appId),
    m_entry(entry)
{
    layout().setFlexDirection(YGFlexDirectionColumn);
    layout().setWidth(Width);
    setKeyboardFocusable(true);
    setMinSize(SkISize::Make(380, 200));

    const SkRegion empty;

    // Transparent: the background view shows the blur (or its fallback color)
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
    windowButtons.layout().setFlexShrink(0.f);
    titleBox.setInputRegion(&empty);
    titleBox.layout().setFlex(1.f);
    titleBox.layout().setMinWidth(0.f);
    titleBox.layout().setJustifyContent(YGJustifyCenter);
    title.setFontSize(13.f);
    title.setFontStyle(Bold);
    title.setTextColor(AKTheme::WindowFrameText);
    title.setTruncates(true);
    title.layout().setFlexShrink(1.f);
    titleSpacer.setInputRegion(&empty);
    titleSpacer.layout().setFlexShrink(0.f);
    titleSpacer.layout().setWidth(3 * AKTheme::WindowButtonSize.width() + 2 * AKTheme::WindowButtonGap);

    body.layout().setPadding(YGEdgeHorizontal, Padding);
    body.layout().setPadding(YGEdgeTop, 6.f);
    body.layout().setPadding(YGEdgeBottom, Padding);
    body.layout().setGap(YGGutterRow, 10.f);

    /* Header */

    header.layout().setAlignItems(YGAlignCenter);
    header.layout().setGap(YGGutterColumn, 12.f);
    header.layout().setMargin(YGEdgeBottom, 6.f);
    icon.setInputRegion(&empty);
    icon.setSizeMode(AKImageFrame::SizeMode::Contain);
    icon.layout().setWidth(IconSize);
    icon.layout().setHeight(IconSize);
    icon.layout().setFlexShrink(0.f);
    headerTexts.layout().setFlex(1.f);
    headerTexts.layout().setMinWidth(0.f);
    headerTexts.layout().setGap(YGGutterRow, 2.f);
    headerName.setFontSize(15.f);
    headerName.setFontStyle(Bold);
    headerName.setTextColor(AKTheme::Label);
    headerName.setTruncates(true);
    headerFile.setFontSize(11.f);
    headerFile.setTextColor(AKTheme::SecondaryLabel);
    headerFile.setTruncates(true);
    headerFile.setText(ShownPath(m_entry));

    for (AKTextInput *field : { &name, &comment, &iconName, &command, &windowId })
    {
        field->layout().setFlexShrink(0.f);
        field->onSubmit.subscribe(this, [this](const std::string &){ saveEntry(); });
        field->onCancel.subscribe(this, [this]{ close(); });
    }

    name.onTextChanged.subscribe(this, [this](const std::string &text){
        headerName.setText(text.empty() ? m_appId : text);
        updateSave();
    });

    iconName.onTextChanged.subscribe(this, [this](const std::string &){ m_iconTimer.start(300); });
    iconField.layout().setAlignItems(YGAlignCenter);
    iconField.layout().setGap(YGGutterColumn, 6.f);
    iconName.layout().setFlex(1.f);
    iconName.layout().setMinWidth(0.f);
    chooseIcon.layout().setFlexShrink(0.f);
    chooseIcon.onClick.subscribe(this, [this](const auto &){
        if (m_iconPicker && m_iconPicker->mapped())
        {
            m_iconPicker->activate();
            return;
        }

        m_iconPicker = std::make_unique<IconPicker>(iconName.text(), [this](const std::string &icon){
            iconName.setText(icon);
            updateIcon();
        });
        m_iconPicker->setParentToplevel(this);
        m_iconPicker->setMapped(true);
        m_iconPicker->activate();
    });
    m_iconTimer.setCallback([this](CZTimer*){ updateIcon(); });

    variables.layout().setGap(YGGutterRow, 6.f);
    addVariable.onClick.subscribe(this, [this](const auto &){ addVariableRowFor("", "").name.focus(); });

    // Only with a choice of cards (e.g. a laptop with dedicated graphics)
    gpuRow.setVisible(XDGGPU::List().size() > 1);

    /* Buttons */

    buttons.layout().setAlignItems(YGAlignCenter);
    buttons.layout().setGap(YGGutterColumn, Gap);
    buttons.layout().setMargin(YGEdgeTop, 10.f);
    buttonsSpacer.setInputRegion(&empty);
    buttonsSpacer.layout().setFlex(1.f);

    save.setBackgroundColor(AKTheme::ControlAccent);
    save.setContentColor(AKTheme::White);
    save.setAutoContentColor(false);

    for (AKButton *button : { &restore, &cancel, &save })
    {
        button->layout().setMinWidth(80.f);
        button->layout().setFlexShrink(0.f);
    }

    for (AKButton *button : { &restore, &cancel, &addVariable, &chooseIcon })
    {
        button->setBackgroundColor(CZAdaptiveColor(0xFFEDEDED, 0xFF3A3A3C));
        button->setContentColor(AKTheme::ControlText);
        button->setAutoContentColor(false);
    }

    // Only if there's an installed one to go back to
    restore.setVisible(!GetShelf()->installedEntry(m_appId).empty());
    restore.onClick.subscribe(this, [this](const auto &){
        if (GetShelf()->restoreEntry(m_appId))
            close();
    });

    cancel.onClick.subscribe(this, [this](const auto &){ close(); });
    save.onClick.subscribe(this, [this](const auto &){ saveEntry(); });

    load();
}

void AppEditor::load() noexcept
{
    const auto file { AppEntryFile::Load(m_entry) };

    if (!file)
    {
        Log(CZError, CZLN, "Can't read {}", m_entry.string());
        return;
    }

    // Shown as in the dock (translated), changed only if edited (see saveEntry())
    const auto entry { GetShelf()->xdgkit->desktopEntry(m_appId) };
    m_loadedName = entry && !entry->name.empty() ? entry->name : file->get("Name");
    m_loadedComment = file->get("Comment");
    m_loadedExec = file->get("Exec");

    name.setText(m_loadedName);
    comment.setText(m_loadedComment);
    iconName.setText(file->get("Icon"));
    windowId.setText(file->get("StartupWMClass"));
    dedicatedGPU.setChecked(file->get("PrefersNonDefaultGPU") == "true" || file->get("X-KDE-RunOnDiscreteGpu") == "true");

    const auto exec { AppEntryFile::SplitExec(m_loadedExec) };
    command.setText(exec.command);

    for (const auto &[variable, value] : exec.environment)
        addVariableRowFor(variable, value);

    headerName.setText(m_loadedName.empty() ? m_appId : m_loadedName);
    setTitle("Edit " + (m_loadedName.empty() ? m_appId : m_loadedName));
    title.setText("Edit " + (m_loadedName.empty() ? m_appId : m_loadedName));
    updateIcon();
    updateSave();
}

AppEditor::Variable &AppEditor::addVariableRowFor(const std::string &variable, const std::string &value) noexcept
{
    auto &row { *m_variables.emplace_back(std::make_unique<Variable>(&variables)) };
    row.name.setText(variable);
    row.value.setText(value);

    for (AKTextInput *field : { &row.name, &row.value })
    {
        field->onSubmit.subscribe(this, [this](const std::string &){ saveEntry(); });
        field->onCancel.subscribe(this, [this]{ close(); });
    }

    // Hidden, not destroyed (this runs from its own button): left out when saving
    row.remove.onClick.subscribe(this, [&row](const auto &){ row.setVisible(false); });
    return row;
}

void AppEditor::updateIcon() noexcept
{
    std::vector<std::string> names;

    if (!iconName.text().empty())
        names.emplace_back(iconName.text());

    names.emplace_back("application-default-icon");
    names.emplace_back("application-x-executable");
    icon.setImage(GetShelf()->assets.themedIcon(names));
}

void AppEditor::updateSave() noexcept
{
    save.setEnabled(!name.text().empty());
}

void AppEditor::saveEntry() noexcept
{
    if (name.text().empty())
        return;

    // Read again: only the keys shown change
    auto file { AppEntryFile::Load(m_entry) };

    if (!file)
    {
        Log(CZError, CZLN, "Can't read {}", m_entry.string());
        return;
    }

    // Edited: the same in every language
    if (name.text() != m_loadedName)
    {
        file->set("Name", name.text());
        file->removeTranslations("Name");
    }

    if (comment.text() != m_loadedComment)
    {
        file->set("Comment", comment.text());
        file->removeTranslations("Comment");
    }

    file->set("Icon", iconName.text());
    file->set("StartupWMClass", windowId.text());

    AppEntryFile::Command exec;
    exec.command = command.text();

    for (const auto &variable : m_variables)
        if (variable->visible() && AppEntryFile::IsVariableName(variable->name.text()))
            exec.environment.emplace_back(variable->name.text(), variable->value.text());

    // A new command: launched by it (not through D-Bus, not hidden if the old program is gone)
    if (const std::string joined { AppEntryFile::JoinExec(exec) }; joined != m_loadedExec)
    {
        file->set("Exec", joined);
        file->set("TryExec", "");
        file->set("DBusActivatable", "");
    }

    if (gpuRow.visible())
    {
        file->set("PrefersNonDefaultGPU", dedicatedGPU.checked() ? "true" : "");
        file->set("X-KDE-RunOnDiscreteGpu", "");
    }

    if (!file->save(m_entry))
    {
        Log(CZError, CZLN, "Can't write {}", m_entry.string());
        return;
    }

    Log(CZInfo, CZLN, "{}: entry saved", m_appId);
    GetShelf()->entryChanged(m_appId);
    close();
}

void AppEditor::close() noexcept
{
    setMapped(false); // Destroyed by Shelf (see Shelf::editApp())
}

void AppEditor::keyboardKeyEvent(const CZKeyboardKeyEvent &e)
{
    MToplevel::keyboardKeyEvent(e);

    if (!e.isPressed)
        return;

    auto keymap { CZCore::Get()->keymap() };
    const bool ctrl { keymap && (keymap->pressedKeys().contains(KEY_LEFTCTRL) || keymap->pressedKeys().contains(KEY_RIGHTCTRL)) };

    if (e.code == KEY_ESC || (ctrl && e.code == KEY_W))
        close();
}
