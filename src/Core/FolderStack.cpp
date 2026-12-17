#include <Core/FolderStack.h>
#include <Core/Shelf.h>
#include <Core/Log.h>
#include <CZ/Core/CZEventSource.h>
#include <CZ/AK/AKPicture.h>
#include <CZ/XDG/XDGMimeDatabase.h>
#include <CZ/skia/core/SkBitmap.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

// Thumbnails fit this many pixels: a quarter of the tile, at its largest (see Assets::stackIcon())
static constexpr Int32 ThumbnailSize { DOCK_ICON_LOAD_SIZE / 2 };

// Larger files aren't decoded (their type's icon is shown)
static constexpr uintmax_t ThumbnailMaxBytes { 64u * 1024u * 1024u };

FolderStack::FolderStack(const fs::path &path, Sort sort) noexcept :
    m_path(path.lexically_normal()),
    m_sort(sort)
{
    if (m_path.has_filename() == false && m_path.has_parent_path() && m_path != m_path.root_path())
        m_path = m_path.parent_path(); // No trailing slash

    m_scanTimer = std::make_unique<CZTimer>([this](CZTimer *){ scan(); });

    m_eventFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    if (m_eventFd >= 0)
    {
        m_eventSource = CZEventSource::Make(m_eventFd, EPOLLIN, CZOwn::Own, [this](int fd, UInt32, CZEventSource*){
            eventfd_t value;
            eventfd_read(fd, &value);
            thumbnailsReady();
        });

        // Decodes the pictures shown, one at a time, the latest requested first
        m_thread = std::thread([this]{
            while (true)
            {
                Job job;
                {
                    std::unique_lock lock { m_mutex };
                    m_cond.wait(lock, [this]{ return m_quit || !m_jobs.empty(); });

                    if (m_quit)
                        return;

                    job = std::move(m_jobs.back());
                    m_jobs.pop_back();
                }

                const SkBitmap bitmap { AKPicture::DecodeFile(job.path, [](SkISize size){
                    const float scale { std::min(1.f, float(ThumbnailSize) / float(std::max(size.width(), size.height()))) };
                    return SkISize::Make(std::max(1, int(std::lround(size.width() * scale))),
                                         std::max(1, int(std::lround(size.height() * scale))));
                }) };

                if (!bitmap.empty())
                    job.image = bitmap.asImage();

                {
                    std::lock_guard lock { m_mutex };
                    m_done.emplace_back(std::move(job));
                }

                eventfd_write(m_eventFd, 1);
            }
        });
    }

    m_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

    if (m_inotify >= 0)
        m_inotifySource = CZEventSource::Make(m_inotify, EPOLLIN, CZOwn::Own, [this](int fd, UInt32, CZEventSource*){
            alignas(inotify_event) char buf[4096];
            while (read(fd, buf, sizeof(buf)) > 0) {}
            scheduleScan();
        });
    else
        Log(CZWarning, CZLN, "inotify unavailable: the dock's {} tile won't follow its changes", m_path.string());

    scan();
}

FolderStack::~FolderStack() noexcept
{
    {
        std::lock_guard lock { m_mutex };
        m_quit = true;
        m_jobs.clear();
    }

    m_cond.notify_all();

    if (m_thread.joinable())
        m_thread.join();

    // The fds are closed by their event sources (CZOwn::Own)
    m_eventSource.reset();
    m_inotifySource.reset();
}

std::string FolderStack::name() const noexcept
{
    const std::string name { m_path.filename().string() };
    return name.empty() ? m_path.string() : name;
}

void FolderStack::setSort(Sort sort) noexcept
{
    if (m_sort == sort)
        return;

    m_sort = sort;
    scan();
}

const char *FolderStack::SortKey(Sort sort) noexcept
{
    switch (sort)
    {
    case Sort::Name:         return "name";
    case Sort::DateAdded:    return "date-added";
    case Sort::DateModified: return "date-modified";
    case Sort::DateCreated:  return "date-created";
    case Sort::Kind:         return "kind";
    case Sort::Size:         return "size";
    }

    return "date-added";
}

FolderStack::Sort FolderStack::SortFromKey(const std::string &key) noexcept
{
    for (Sort sort : { Sort::Name, Sort::DateAdded, Sort::DateModified, Sort::DateCreated, Sort::Kind, Sort::Size })
        if (key == SortKey(sort))
            return sort;

    return Sort::DateAdded;
}

const char *FolderStack::SortName(Sort sort) noexcept
{
    switch (sort)
    {
    case Sort::Name:         return "Name";
    case Sort::DateAdded:    return "Date Added";
    case Sort::DateModified: return "Date Modified";
    case Sort::DateCreated:  return "Date Created";
    case Sort::Kind:         return "Kind";
    case Sort::Size:         return "Size";
    }

    return "";
}

void FolderStack::watch() noexcept
{
    if (m_inotify < 0)
        return;

    // Adding a watch again just returns it. The parent: the folder made, deleted or renamed.
    constexpr UInt32 inside { IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB |
                              IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR };
    constexpr UInt32 parent { IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ONLYDIR };

    inotify_add_watch(m_inotify, m_path.c_str(), inside);

    if (m_path.has_parent_path() && m_path != m_path.root_path())
        inotify_add_watch(m_inotify, m_path.parent_path().c_str(), parent);
}

void FolderStack::scheduleScan() noexcept
{
    if (!m_scanTimer->running())
        m_scanTimer->start(250);
}

// "file2" before "file10", case ignored
static bool NaturalLess(const std::string &a, const std::string &b) noexcept
{
    size_t i { 0 }, j { 0 };

    while (i < a.size() && j < b.size())
    {
        const unsigned char ca = a[i], cb = b[j];

        if (std::isdigit(ca) && std::isdigit(cb))
        {
            size_t ei { i }, ej { j };
            while (ei < a.size() && std::isdigit((unsigned char)a[ei])) ei++;
            while (ej < b.size() && std::isdigit((unsigned char)b[ej])) ej++;

            // Without leading zeros: the longer number is the larger one
            size_t si { i }, sj { j };
            while (si + 1 < ei && a[si] == '0') si++;
            while (sj + 1 < ej && b[sj] == '0') sj++;

            if (ei - si != ej - sj)
                return ei - si < ej - sj;

            if (const int c { a.compare(si, ei - si, b, sj, ej - sj) }; c != 0)
                return c < 0;

            i = ei;
            j = ej;
            continue;
        }

        const int la { std::tolower(ca) }, lb { std::tolower(cb) };

        if (la != lb)
            return la < lb;

        i++;
        j++;
    }

    return a.size() - i < b.size() - j;
}

void FolderStack::scan() noexcept
{
    m_scanTimer->stop();
    watch();

    struct Entry
    {
        fs::path path;
        std::string name;
        bool directory;
        std::string mimeType;
        Int64 added, modified, created;
        uintmax_t size;
    };

    std::vector<Entry> entries;
    std::error_code ec;
    m_exists = fs::is_directory(m_path, ec);

    if (m_exists)
    {
        auto *shelf { GetShelf() };

        for (const auto &dirent : fs::directory_iterator(m_path, fs::directory_options::skip_permission_denied, ec))
        {
            std::string name { dirent.path().filename().string() };

            if (name.empty() || name[0] == '.') // Hidden
                continue;

            struct statx st {};
            constexpr UInt32 mask { STATX_TYPE | STATX_SIZE | STATX_MTIME | STATX_CTIME | STATX_BTIME };

            if (statx(AT_FDCWD, dirent.path().c_str(), 0, mask, &st) != 0 &&
                statx(AT_FDCWD, dirent.path().c_str(), AT_SYMLINK_NOFOLLOW, mask, &st) != 0)
                continue;

            Entry e;
            e.path = dirent.path();
            e.directory = S_ISDIR(st.stx_mode);
            e.modified = Int64(st.stx_mtime.tv_sec) * 1000000000 + st.stx_mtime.tv_nsec;
            e.added = Int64(st.stx_ctime.tv_sec) * 1000000000 + st.stx_ctime.tv_nsec;
            e.created = (st.stx_mask & STATX_BTIME) ? Int64(st.stx_btime.tv_sec) * 1000000000 + st.stx_btime.tv_nsec : e.modified;
            e.size = e.directory ? 0 : st.stx_size;

            if (e.directory)
                e.mimeType = "inode/directory";
            else if (shelf && shelf->xdgkit)
                e.mimeType = shelf->xdgkit->mimeDatabase().typeForName(name);

            if (e.mimeType.empty())
                e.mimeType = "application/octet-stream";

            e.name = std::move(name);
            entries.emplace_back(std::move(e));
        }
    }

    const auto byName { [](const Entry &a, const Entry &b){ return NaturalLess(a.name, b.name); } };

    switch (m_sort)
    {
    case Sort::Name:
        std::sort(entries.begin(), entries.end(), byName);
        break;
    case Sort::DateAdded:
        std::sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b){
            return a.added != b.added ? a.added > b.added : byName(a, b); });
        break;
    case Sort::DateModified:
        std::sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b){
            return a.modified != b.modified ? a.modified > b.modified : byName(a, b); });
        break;
    case Sort::DateCreated:
        std::sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b){
            return a.created != b.created ? a.created > b.created : byName(a, b); });
        break;
    case Sort::Kind:
        std::sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b){
            if (a.directory != b.directory) return a.directory;
            return a.mimeType != b.mimeType ? a.mimeType < b.mimeType : byName(a, b); });
        break;
    case Sort::Size:
        std::sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b){
            if (a.directory != b.directory) return b.directory;
            return a.size != b.size ? a.size > b.size : byName(a, b); });
        break;
    }

    std::vector<Preview> previews;

    for (size_t i = 0; i < entries.size() && previews.size() < MaxPreviews; i++)
        previews.emplace_back(Preview { entries[i].path, entries[i].directory, entries[i].mimeType, nullptr });

    // Thumbnails already decoded (of the same version of the file)
    for (auto &p : previews)
        if (auto it { m_thumbnails.find(p.path.string()) }; it != m_thumbnails.end() &&
            it->second.mtime == fs::last_write_time(p.path, ec))
            p.thumbnail = it->second.image;

    const bool changed { previews.size() != m_previews.size() ||
        !std::equal(previews.begin(), previews.end(), m_previews.begin(), [](const Preview &a, const Preview &b){
            return a.path == b.path && a.mimeType == b.mimeType && a.thumbnail == b.thumbnail;
        }) };

    m_previews = std::move(previews);
    requestThumbnails();

    if (changed)
        onChanged.notify();
}

void FolderStack::requestThumbnails() noexcept
{
    // Only the ones shown are kept
    std::unordered_map<std::string, Decoded> kept;
    std::vector<Job> jobs;
    std::error_code ec;

    for (const auto &p : m_previews)
    {
        if (p.directory || !p.mimeType.starts_with("image/") || p.mimeType == "image/svg+xml")
            continue;

        const auto mtime { fs::last_write_time(p.path, ec) };

        if (ec)
            continue;

        if (auto it { m_thumbnails.find(p.path.string()) }; it != m_thumbnails.end() && it->second.mtime == mtime)
        {
            kept.emplace(it->first, it->second);
            continue;
        }

        if (fs::file_size(p.path, ec) > ThumbnailMaxBytes || ec)
            continue;

        jobs.emplace_back(Job { p.path, mtime, nullptr });
    }

    m_thumbnails = std::move(kept);

    if (!m_thread.joinable())
        return;

    {
        std::lock_guard lock { m_mutex };
        m_jobs.clear();

        // The first shown is decoded first (taken from the back)
        for (auto it = jobs.rbegin(); it != jobs.rend(); it++)
            m_jobs.emplace_back(std::move(*it));
    }

    if (!jobs.empty())
        m_cond.notify_one();
}

void FolderStack::thumbnailsReady() noexcept
{
    std::deque<Job> done;
    {
        std::lock_guard lock { m_mutex };
        done.swap(m_done);
    }

    bool changed { false };

    for (auto &job : done)
    {
        // Still shown, and the same version of it
        for (auto &p : m_previews)
        {
            if (p.path != job.path)
                continue;

            std::error_code ec;

            if (fs::last_write_time(p.path, ec) != job.mtime)
                break;

            m_thumbnails[p.path.string()] = Decoded { job.mtime, job.image };

            if (p.thumbnail != job.image)
            {
                p.thumbnail = job.image;
                changed = true;
            }
            break;
        }
    }

    if (changed)
        onChanged.notify();
}
