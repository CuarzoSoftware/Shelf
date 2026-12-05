#ifndef APPENTRYFILE_H
#define APPENTRYFILE_H

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/**
 * @brief A desktop entry file (.desktop) being edited: the keys of its [Desktop Entry] group are
 *        read and changed, everything else (comments, other groups, keys not touched) is written
 *        back as it was (see AppEditor).
 *
 * Values are raw, as written in the file (like XDGKit reads them).
 */
class AppEntryFile
{
public:
    /// An empty application entry ("[Desktop Entry]", "Type=Application").
    AppEntryFile() noexcept;

    /// The file's lines, nullopt if it can't be read.
    static std::optional<AppEntryFile> Load(const std::filesystem::path &path) noexcept;

    /// Written to a temporary file next to @p path, then renamed over it (never half written).
    bool save(const std::filesystem::path &path) const noexcept;

    /// The value of @p key in [Desktop Entry] (empty if it isn't there).
    std::string get(const std::string &key) const noexcept;

    /// Sets @p key in [Desktop Entry] (added at its end if it isn't there). Empty: removed.
    void set(const std::string &key, const std::string &value) noexcept;

    /// Removes the translations of @p key (e.g. Name[es]): the value set is shown in every language.
    void removeTranslations(const std::string &key) noexcept;

    /* An Exec value split into the environment variables it sets ("env NAME=value ... command")
     * and the command. Values are plain (unquoted). */
    struct Command
    {
        std::vector<std::pair<std::string, std::string>> environment;
        std::string command;
    };

    static Command SplitExec(const std::string &exec) noexcept;
    static std::string JoinExec(const Command &command) noexcept;

    /// @p arg as an argument of an Exec value: quoted if needed, "%" doubled (not a field code).
    static std::string QuoteArg(const std::string &arg) noexcept;

    /// Whether @p name can be an environment variable's name.
    static bool IsVariableName(const std::string &name) noexcept;

private:
    // The range of the [Desktop Entry] group's lines: [first, end)
    std::pair<size_t, size_t> mainGroup() const noexcept;
    std::vector<std::string> m_lines;
};

#endif // APPENTRYFILE_H
