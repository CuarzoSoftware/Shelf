#include <Core/AppEntryFile.h>
#include <CZ/Core/Utils/CZFileUtils.h>
#include <CZ/Core/Utils/CZStringUtils.h>
#include <cctype>
#include <fstream>
#include <string_view>

using namespace CZ;
namespace fs = std::filesystem;

static constexpr const char *MainGroup { "[Desktop Entry]" };

// The key of a "Key=Value" line (trimmed), empty if it isn't one
static std::string KeyOf(const std::string &line) noexcept
{
    const std::string trimmed { CZStringUtils::Trim(line) };

    if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == '[')
        return {};

    const size_t eq { trimmed.find('=') };
    return eq == std::string::npos ? std::string {} : CZStringUtils::Trim(trimmed.substr(0, eq));
}

AppEntryFile::AppEntryFile() noexcept : m_lines { MainGroup, "Type=Application" } {}

std::optional<AppEntryFile> AppEntryFile::Load(const fs::path &path) noexcept
{
    std::ifstream file { path };

    if (!file)
        return std::nullopt;

    AppEntryFile entry;
    entry.m_lines.clear();

    for (std::string line; std::getline(file, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        entry.m_lines.emplace_back(std::move(line));
    }

    // Without the group (not really an entry): one is added
    if (entry.mainGroup().first == entry.m_lines.size())
        entry.m_lines.insert(entry.m_lines.begin(), { MainGroup, "Type=Application" });

    return entry;
}

bool AppEntryFile::save(const fs::path &path) const noexcept
{
    std::string text;

    for (const auto &line : m_lines)
        text += line + "\n";

    return CZFileUtils::Write(path, text);
}

std::pair<size_t, size_t> AppEntryFile::mainGroup() const noexcept
{
    size_t first { m_lines.size() };

    for (size_t i = 0; i < m_lines.size(); i++)
    {
        const std::string trimmed { CZStringUtils::Trim(m_lines[i]) };

        if (first == m_lines.size())
        {
            if (trimmed == MainGroup)
                first = i + 1;
        }
        else if (!trimmed.empty() && trimmed.front() == '[')
            return { first, i };
    }

    return { first, m_lines.size() };
}

std::string AppEntryFile::get(const std::string &key) const noexcept
{
    const auto [first, end] { mainGroup() };

    for (size_t i = first; i < end; i++)
        if (KeyOf(m_lines[i]) == key)
            return CZStringUtils::Trim(m_lines[i].substr(m_lines[i].find('=') + 1));

    return {};
}

void AppEntryFile::set(const std::string &key, const std::string &value) noexcept
{
    auto [first, end] { mainGroup() };

    for (size_t i = first; i < end; i++)
    {
        if (KeyOf(m_lines[i]) != key)
            continue;

        if (value.empty())
            m_lines.erase(m_lines.begin() + long(i));
        else
            m_lines[i] = key + "=" + value;

        return;
    }

    if (value.empty())
        return;

    // After its last key (not after the blank lines before the next group)
    size_t at { end };

    while (at > first && CZStringUtils::Trim(m_lines[at - 1]).empty())
        at--;

    m_lines.insert(m_lines.begin() + long(at), key + "=" + value);
}

void AppEntryFile::removeTranslations(const std::string &key) noexcept
{
    auto [first, end] { mainGroup() };
    const std::string prefix { key + "[" };

    for (size_t i = first; i < end;)
    {
        if (KeyOf(m_lines[i]).starts_with(prefix))
        {
            m_lines.erase(m_lines.begin() + long(i));
            end--;
        }
        else
            i++;
    }
}

bool AppEntryFile::IsVariableName(const std::string &name) noexcept
{
    if (name.empty() || std::isdigit((unsigned char)name.front()))
        return false;

    for (const char c : name)
        if (!std::isalnum((unsigned char)c) && c != '_')
            return false;

    return true;
}

std::string AppEntryFile::QuoteArg(const std::string &arg) noexcept
{
    // Reserved characters (Desktop Entry spec): quoted
    const bool quote { arg.empty() || arg.find_first_of(" \t\n\"'\\><~|&;$*?#()`") != std::string::npos };
    std::string out;

    if (quote)
        out += '"';

    for (const char c : arg)
    {
        if (c == '%')
            out += "%%";
        else
        {
            if (quote && (c == '"' || c == '`' || c == '$' || c == '\\'))
                out += '\\';

            out += c;
        }
    }

    if (quote)
        out += '"';

    return out;
}

AppEntryFile::Command AppEntryFile::SplitExec(const std::string &exec) noexcept
{
    Command result;
    size_t i { 0 };

    // The next argument (unquoted, "%%" as "%") from i, i left after it
    const auto next = [&]() -> std::optional<std::string> {
        while (i < exec.size() && (exec[i] == ' ' || exec[i] == '\t'))
            i++;

        if (i >= exec.size())
            return std::nullopt;

        std::string arg;
        bool quoted { false };

        for (; i < exec.size(); i++)
        {
            const char c { exec[i] };

            if (quoted)
            {
                if (c == '\\' && i + 1 < exec.size() && std::string_view("\"`$\\").find(exec[i + 1]) != std::string_view::npos)
                    arg += exec[++i];
                else if (c == '"')
                    quoted = false;
                else if (c == '%' && i + 1 < exec.size() && exec[i + 1] == '%')
                    arg += exec[++i];
                else
                    arg += c;
            }
            else if (c == '"')
                quoted = true;
            else if (c == ' ' || c == '\t')
                break;
            else if (c == '%' && i + 1 < exec.size() && exec[i + 1] == '%')
                arg += exec[++i];
            else
                arg += c;
        }

        return arg;
    };

    const auto first { next() };

    if (!first || (*first != "env" && *first != "/usr/bin/env"))
    {
        result.command = CZStringUtils::Trim(exec);
        return result;
    }

    // NAME=value arguments, then the command (as written)
    for (;;)
    {
        const size_t start { i };
        const auto arg { next() };
        const size_t eq { arg ? arg->find('=') : std::string::npos };

        if (!arg || eq == std::string::npos || !IsVariableName(arg->substr(0, eq)))
        {
            result.command = CZStringUtils::Trim(exec.substr(start));
            break;
        }

        result.environment.emplace_back(arg->substr(0, eq), arg->substr(eq + 1));
    }

    // Only "env" (no command): not split
    if (result.command.empty())
    {
        result.environment.clear();
        result.command = CZStringUtils::Trim(exec);
    }

    return result;
}

std::string AppEntryFile::JoinExec(const Command &command) noexcept
{
    std::string exec;

    for (const auto &[name, value] : command.environment)
        if (IsVariableName(name))
            exec += (exec.empty() ? "env " : " ") + name + "=" + QuoteArg(value);

    const std::string cmd { CZStringUtils::Trim(command.command) };

    if (exec.empty())
        return cmd;

    return cmd.empty() ? std::string {} : exec + " " + cmd;
}
