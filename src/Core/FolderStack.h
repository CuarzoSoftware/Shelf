#ifndef FOLDERSTACK_H
#define FOLDERSTACK_H

#include <Core/Types.h>
#include <CZ/Core/CZObject.h>
#include <CZ/Core/CZSignal.h>
#include <CZ/Core/CZTimer.h>
#include <CZ/skia/core/SkImage.h>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace CZ { class CZEventSource; }

/**
 * @brief A folder kept in the dock, between the divider and the trash (like the macOS Dock's
 *        Downloads stack).
 *
 * Its tile shows the first (up to FolderStack::MaxPreviews) items of the folder in the chosen
 * order (see Sort): pictures as thumbnails, anything else as its type's icon. It follows the
 * folder's changes (inotify). Clicking it opens the folder in a Desk window.
 */
class FolderStack final : public CZObject
{
public:
    /// The order its items are shown in (the tile shows the first ones).
    enum class Sort
    {
        Name,         ///< A to Z (natural order, case ignored).
        DateAdded,    ///< Newest first. When it got into the folder (status change time, e.g. a download finished or a file moved there).
        DateModified, ///< Newest first.
        DateCreated,  ///< Newest first (birth time, else the modification time).
        Kind,         ///< By type (folders first), then by name.
        Size          ///< Largest first (folders last).
    };

    /// Items shown by the tile.
    static constexpr size_t MaxPreviews { 4 };

    /// One of the items shown by the tile.
    struct Preview
    {
        std::filesystem::path path;
        bool directory { false };
        std::string mimeType;
        /// Pictures only, once decoded (in the background): nullptr meanwhile, or if it isn't one.
        sk_sp<SkImage> thumbnail;
    };

    FolderStack(const std::filesystem::path &path, Sort sort) noexcept;
    ~FolderStack() noexcept;

    const std::filesystem::path &path() const noexcept { return m_path; }

    /// The folder's name, as the hover label shows it.
    std::string name() const noexcept;

    Sort sort() const noexcept { return m_sort; }

    /// Shows the items in another order (the tile changes, see onChanged).
    void setSort(Sort sort) noexcept;

    /// The items shown by the tile, in order (empty if the folder is empty or missing).
    const std::vector<Preview> &previews() const noexcept { return m_previews; }

    /// Whether the folder exists.
    bool exists() const noexcept { return m_exists; }

    /// The previews changed (items added, removed, reordered or a thumbnail ready).
    CZSignal<> onChanged;

    /// Settings key of @p sort (e.g. "date-added"), and back (Sort::DateAdded if unknown).
    static const char *SortKey(Sort sort) noexcept;
    static Sort SortFromKey(const std::string &key) noexcept;

    /// Menu text of @p sort (e.g. "Date Added").
    static const char *SortName(Sort sort) noexcept;

private:
    void watch() noexcept;
    void scheduleScan() noexcept;
    void scan() noexcept;
    void requestThumbnails() noexcept;
    void thumbnailsReady() noexcept;

    std::filesystem::path m_path;
    Sort m_sort;
    bool m_exists { false };
    std::vector<Preview> m_previews;

    // Changes in the folder (and the folder itself appearing / going away, from its parent)
    Int32 m_inotify { -1 };
    std::shared_ptr<CZEventSource> m_inotifySource;
    std::unique_ptr<CZTimer> m_scanTimer; // Coalesces bursts of changes (e.g. a download writing)

    // Thumbnails, decoded by a thread of its own (by path and modification time)
    struct Decoded
    {
        std::filesystem::file_time_type mtime;
        sk_sp<SkImage> image; // nullptr: not a picture after all
    };
    std::unordered_map<std::string, Decoded> m_thumbnails;

    struct Job
    {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
        sk_sp<SkImage> image;
    };
    std::mutex m_mutex;
    std::condition_variable m_cond;
    std::deque<Job> m_jobs, m_done;
    bool m_quit { false };
    std::thread m_thread;
    Int32 m_eventFd { -1 };
    std::shared_ptr<CZEventSource> m_eventSource;
};

#endif // FOLDERSTACK_H
