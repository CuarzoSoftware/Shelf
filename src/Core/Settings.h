#ifndef SETTINGS_H
#define SETTINGS_H

#include <Core/Types.h>
#include <filesystem>
#include <string>
#include <vector>

/**
 * @brief Persistent Shelf settings, stored in `$XDG_CONFIG_HOME/cz-shelf/shelf.conf`
 *        (`~/.config/cz-shelf/shelf.conf` by default).
 *
 * @code
 * [Dock]
 * PinnedApps=org.gnome.Nautilus;firefox;
 * AutoHide=false
 * TileSize=48
 * Folders=1
 *
 * [Folder 0]
 * Path=/home/user/Downloads
 * SortBy=date-added
 * @endcode
 */
class Settings
{
public:
    /// Loads the settings file (missing file = defaults).
    void load() noexcept;

    /// Writes the settings file, creating its directory if needed.
    void save() noexcept;

    /// App ids pinned to the dock, in dock order.
    std::vector<std::string> pinnedApps;

    /**
     * @brief Cuarzo apps the dock already pinned once (see Shelf::pinNewCuarzoApps()): not pinned
     *        again if the user takes them out.
     */
    std::vector<std::string> offeredApps;

    /// Whether load() found no settings file (the first launch): see Shelf::pinDefaultApps().
    bool firstLaunch { false };

    /// Whether the dock hides when the pointer isn't over it (not at first: the dock is shown).
    bool autoHide { false };

    /// Dock icon size (see DockMetrics), set by dragging the divider.
    Int32 tileSize { DOCK_TILE_SIZE_DEFAULT };

    /// A folder kept in the dock (see FolderStack).
    struct Folder
    {
        std::filesystem::path path;
        std::string sortBy { "date-added" }; ///< See FolderStack::SortKey().
    };

    /// Folders kept in the dock, in dock order (between the divider and the trash).
    std::vector<Folder> folders;

    /// Whether the file lists the folders (if not, the user's Downloads folder is added, see
    /// Shelf::initFolders()). Removing every folder keeps none.
    bool foldersSet { false };

    static std::filesystem::path FilePath() noexcept;
};

#endif // SETTINGS_H
