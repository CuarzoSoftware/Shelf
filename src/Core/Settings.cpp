#include <Core/Settings.h>
#include <Core/Log.h>
#include <CZ/Core/Utils/CZConfigFile.h>
#include <CZ/Core/Utils/CZFileUtils.h>
#include <CZ/Core/Utils/CZStringUtils.h>
#include <CZ/XDG/XDGINI.h>
#include <cstdlib>
#include <algorithm>

namespace fs = std::filesystem;

fs::path Settings::FilePath() noexcept
{
    return CZConfigFile::Path("cz-shelf", "shelf.conf");
}

void Settings::load() noexcept
{
    pinnedApps.clear();
    offeredApps.clear();
    autoHide = false; // Shown from the first launch on
    tileSize = DOCK_TILE_SIZE_DEFAULT;
    firstLaunch = false;
    folders.clear();
    foldersSet = false;

    const fs::path path { FilePath() };
    std::error_code ec;

    if (!fs::is_regular_file(path, ec))
    {
        Log(CZInfo, CZLN, "No settings file at {}, using defaults", path.string());
        firstLaunch = true;
        return;
    }

    auto ini { XDGINI::LoadFile(path) };
    auto dock { ini->find("Dock") };

    if (dock == ini->end())
        return;

    if (auto it { dock->second.find("PinnedApps") }; it != dock->second.end())
    {
        for (const auto &id : CZStringUtils::Split(it->second, ';'))
            if (!id.empty() && std::find(pinnedApps.begin(), pinnedApps.end(), id) == pinnedApps.end())
                pinnedApps.emplace_back(id);
    }

    if (auto it { dock->second.find("OfferedApps") }; it != dock->second.end())
    {
        for (const auto &id : CZStringUtils::Split(it->second, ';'))
            if (!id.empty() && std::find(offeredApps.begin(), offeredApps.end(), id) == offeredApps.end())
                offeredApps.emplace_back(id);
    }

    if (auto it { dock->second.find("AutoHide") }; it != dock->second.end())
        autoHide = it->second == "true" || it->second == "1";

    if (auto it { dock->second.find("TileSize") }; it != dock->second.end())
    {
        char *end {};
        const long value { std::strtol(it->second.c_str(), &end, 10) };
        if (end != it->second.c_str())
            tileSize = DockMetrics::ClampTile(Int32(value)); // clamped to the valid range
    }

    if (auto it { dock->second.find("Folders") }; it != dock->second.end())
    {
        foldersSet = true;
        const long count { std::clamp(std::strtol(it->second.c_str(), nullptr, 10), 0L, 256L) };

        for (long i = 0; i < count; i++)
        {
            auto group { ini->find("Folder " + std::to_string(i)) };

            if (group == ini->end())
                continue;

            Folder folder;

            if (auto p { group->second.find("Path") }; p != group->second.end() && !p->second.empty() && p->second[0] == '/')
                folder.path = fs::path(p->second).lexically_normal();
            else
                continue;

            if (auto s { group->second.find("SortBy") }; s != group->second.end())
                folder.sortBy = s->second;

            if (std::none_of(folders.begin(), folders.end(), [&](const Folder &f){ return f.path == folder.path; }))
                folders.emplace_back(std::move(folder));
        }
    }

    Log(CZInfo, CZLN, "Loaded {} pinned app(s) and {} folder(s) from {}", pinnedApps.size(), folders.size(), path.string());
}

void Settings::save() noexcept
{
    std::string text { "[Dock]\nPinnedApps=" };

    for (const auto &id : pinnedApps)
        text += id + ";";

    text += "\nOfferedApps=";

    for (const auto &id : offeredApps)
        text += id + ";";

    text += std::string("\nAutoHide=") + CZConfigFile::Text(autoHide) + "\nTileSize=" + std::to_string(tileSize) +
            "\nFolders=" + std::to_string(folders.size()) + "\n";

    for (size_t i = 0; i < folders.size(); i++)
        text += "\n[Folder " + std::to_string(i) + "]\nPath=" + folders[i].path.string() + "\nSortBy=" + folders[i].sortBy + "\n";

    std::string error;

    if (const fs::path path { FilePath() }; !CZFileUtils::Write(path, text, {}, &error))
        Log(CZError, CZLN, "Failed to save the settings file {}: {}", path.string(), error);
}
