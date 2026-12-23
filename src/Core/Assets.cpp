#include <Core/Assets.h>
#include <Core/Log.h>
#include <CZ/Ream/RSurface.h>
#include <CZ/Ream/RPass.h>
#include <CZ/Ream/RImage.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkRRect.h>
#include <CZ/skia/effects/SkImageFilters.h>
#include <CZ/skia/effects/SkGradientShader.h>
#include <CZ/skia/core/SkMaskFilter.h>
#include <CZ/skia/core/SkBlurTypes.h>
#include <CZ/AK/AKApp.h>
#include <CZ/AK/AKDraw.h>
#include <Core/Shelf.h>
#include <Core/FolderStack.h>
#include <CZ/XDG/XDGMimeDatabase.h>
#include <CZ/XDG/XDGDesktopEntry.h>
#include <CZ/Marco/MScreen.h>
#include <cmath>
#include <CZ/Ream/RCore.h>
#include <CZ/Ream/RDevice.h>
#include <CZ/AssetBroker/ABCore.h>
#include <CZ/AssetBroker/ABIconPluginManager.h>
#include <CZ/AssetBroker/ABUtils.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <utility>
#include <iterator>

namespace fs = std::filesystem;

void Assets::init() noexcept
{
    // Uses the cz-asset-broker service if it's running (icons shared with other apps as DMA-bufs,
    // looked up and rasterized once), otherwise loads them here
    m_ab = ABCore::GetOrMake();

    if (!m_ab)
    {
        Log(CZError, CZLN, "Failed to create the ABCore: icons won't load");
        return;
    }

    // Local lookups reuse Shelf's XDGKit (also used for .desktop entries)
    m_ab->setXDGKit(GetShelf()->xdgkit);
    Log(CZInfo, CZLN, "Icons from {}", m_ab->remote() ? "the asset broker service" : "this process");

    // The icons apps draw themselves (e.g. Calendar's, today's date): drawn here
    m_iconPlugins = ABIconPluginManager::GetOrMake();
}

ABIconKey Assets::iconKey(std::vector<std::string> names) noexcept
{
    ABIconKey key;
    key.names = std::move(names);
    key.size = DOCK_ICON_LOAD_SIZE;
    key.themes = ABIconKey::DesktopThemes();
    return key;
}

std::shared_ptr<RImage> Assets::sized(const std::shared_ptr<RImage> &icon, Int32 pixels) noexcept
{
    // An app's own: drawn again by its plugin at that size
    if (const std::string appId { pluginAppIdOf(icon) }; !appId.empty() && m_iconPlugins)
    {
        if (auto image { m_iconPlugins->icon(appId, std::max(1, pixels)) })
        {
            m_pluginIcons[image.get()] = { image, appId };
            return image;
        }

        return icon;
    }

    return m_ab ? m_ab->sized(icon, pixels) : icon;
}

std::string Assets::pluginAppIdOf(const std::shared_ptr<RImage> &icon) const noexcept
{
    if (!icon)
        return {};

    const auto it { m_pluginIcons.find(icon.get()) };
    return it != m_pluginIcons.end() && it->second.first.lock() == icon ? it->second.second : std::string {};
}

AKImageFrame::ImageProvider Assets::provider(std::shared_ptr<RImage> icon) noexcept
{
    if (!icon)
        return nullptr;

    return [this, icon](Int32 pixels, Int32){ return sized(icon, pixels); };
}

std::shared_ptr<RImage> Assets::themedIcon(const std::vector<std::string> &names) noexcept
{
    std::string cacheKey;

    for (const auto &name : names)
        cacheKey.append(name).push_back('\n');

    if (auto it { m_icons.find(cacheKey) }; it != m_icons.end())
        return it->second;

    // One lookup with fallbacks (cached, including misses)
    auto image { m_ab ? m_ab->icon(iconKey(names)) : nullptr };
    m_icons[cacheKey] = image;
    return image;
}

std::shared_ptr<RImage> Assets::appIcon(const std::string &appId) noexcept
{
    if (auto it { m_appIcons.find(appId) }; it != m_appIcons.end())
        return it->second;

    // Drawn by the app itself (e.g. Calendar's, today's date), unless the user picked another icon
    if (m_iconPlugins && m_iconPlugins->has(appId) && !(GetShelf()->xdgkit && ABUtils::AppIconPicked(*GetShelf()->xdgkit, appId)))
    {
        if (auto image { m_iconPlugins->icon(appId, DOCK_ICON_LOAD_SIZE) })
        {
            // Forget the images gone meanwhile (each app keeps few)
            std::erase_if(m_pluginIcons, [](const auto &icon){ return icon.second.first.expired(); });
            m_pluginIcons[image.get()] = { image, appId };
            m_appIcons[appId] = image;
            return image;
        }
    }

    // As every app shows it (see ABIconKey::App()): the Icon of its entry, else the app id itself
    // as an icon name, else the generic app icon. An edited entry is looked up again (see
    // forgetAppIcon())
    auto image { m_ab ? m_ab->appIcon(appId, DOCK_ICON_LOAD_SIZE) : nullptr };

    if (!image)
        Log(CZWarning, CZLN, "No icon found for app id '{}'", appId);

    m_appIcons[appId] = image;
    return image;
}

void Assets::forgetAppIcon(const std::string &appId) noexcept
{
    m_appIcons.erase(appId);

    // The service's answer too (it notices the edit, see ABCore::forgetAppIcon())
    if (m_ab)
        m_ab->forgetAppIcon(appId);
}

std::shared_ptr<RImage> Assets::windowIcon() noexcept
{
    return themedIcon({ "preferences-system-windows", "window", "application-x-executable" });
}

std::shared_ptr<RImage> Assets::deskIcon() noexcept
{
    return themedIcon({ "system-file-manager", "org.gnome.Nautilus", "file-manager", "user-home" });
}

std::shared_ptr<RImage> Assets::launchpadIcon() noexcept
{
    // The one chosen by the user (Edit App…, see Dock::syncLaunchpadItem()), if any
    const auto entry { GetShelf()->xdgkit ? GetShelf()->xdgkit->desktopEntry(LAUNCHPAD_APP_ID) : nullptr };

    if (entry && !entry->icon.empty() && entry->icon != "view-app-grid" && entry->icon != "appgrid") // appgrid: the old default
        if (auto image { appIcon(LAUNCHPAD_APP_ID) })
            return image;

    return themedIcon({ "view-app-grid", "launchpad", "appgrid", "applications-all", "application-default-icon" });
}

float Assets::ShadowMargin() noexcept
{
    // The shadow keeps the proportions it has at the default tile size.
    return DOCK_ICON_SHADOW_RADIUS / SkScalar(DOCK_TILE_SIZE_DEFAULT);
}

std::shared_ptr<RImage> Assets::shadowedIcon(const std::shared_ptr<RImage> &icon, Int32 pixels, Int32 iconPixels) noexcept
{
    if (!icon || !m_ab)
        return icon;

    pixels = std::max(pixels, 8);
    iconPixels = std::clamp(iconPixels, 1, pixels);

    const ABShadow shadow { (pixels - iconPixels) / 2, ShadowMargin(),
        0.f, DOCK_ICON_SHADOW_OFFSET_Y / SkScalar(DOCK_TILE_SIZE_DEFAULT), DOCK_ICON_SHADOW_COLOR };

    // An app's own, drawn by it at its exact size
    return m_ab->shadowed(pluginAppIdOf(icon).empty() ? icon : sized(icon, iconPixels), pixels, shadow);
}

std::shared_ptr<RImage> Assets::trashIcon(bool full) noexcept
{
    if (full)
        return themedIcon({ "user-trash-full", "user-trash" });

    return themedIcon({ "user-trash", "user-trash-full" });
}

const Assets::DockFrame &Assets::dockFrame(Int32 scale, CZColorScheme scheme, Int32 height, Int32 radius, const SkIRect &margins) noexcept
{
    scale = std::max(1, scale);
    const Key key { scale, scheme, height, radius, margins.fLeft, margins.fTop, margins.fRight, margins.fBottom };

    if (auto it { m_dockFrames.find(key) }; it != m_dockFrames.end())
        return it->second;

    // Narrowest dock whose middle column is past both rounded corners and their shadow falloff.
    // (Also the dock's minimum width, see DockMetrics::minWidth.)
    const Int32 width { 2 * (radius + DOCK_SHADOW_EXTENT) + 1 };
    const SkISize size { margins.fLeft + width + margins.fRight, margins.fTop + height + margins.fBottom };

    DockFrame &frame { m_dockFrames[key] };
    frame.center = SkIRect::MakeXYWH(margins.fLeft + radius + DOCK_SHADOW_EXTENT, margins.fTop + height / 2, 1, 1);

    auto surface { RSurface::Make(size, scale, true) };

    if (!surface)
    {
        Log(CZError, CZLN, "Failed to create the dock frame surface");
        return frame;
    }

    auto pass { surface->beginPass(RPassCap_SkCanvas) };
    SkCanvas *c { pass->getCanvas() };
    c->clear(SK_ColorTRANSPARENT);

    const SkRect rect { SkRect::MakeXYWH(margins.fLeft, margins.fTop, width, height) };
    const SkRRect rrect { SkRRect::MakeRectXY(rect, radius, radius) };

    SkPaint paint;
    paint.setAntiAlias(true);

    /* Drop shadow (only outside the dock: its interior is cleared below) */
    const SkScalar sigma { DOCK_SHADOW_BLUR * 0.5f };
    paint.setImageFilter(SkImageFilters::DropShadowOnly(0.f, DOCK_SHADOW_OFFSET_Y, sigma, sigma, DOCK_SHADOW_COLOR, nullptr));
    c->drawRRect(rrect, paint);
    paint.setImageFilter(nullptr);

    paint.setBlendMode(SkBlendMode::kClear);
    c->drawRRect(rrect, paint);
    paint.setBlendMode(SkBlendMode::kSrcOver);

    /* Hairline borders: one physical pixel each, the dark one on the outer edge, the light one
     * just inside it. */
    const SkScalar px { 1.f / scale };
    paint.setStroke(true);
    paint.setStrokeWidth(px);

    SkRRect outer { rrect };
    outer.inset(px * 0.5f, px * 0.5f);
    paint.setColor(DOCK_OUTER_BORDER.resolve(scheme));
    c->drawRRect(outer, paint);

    SkRRect inner { rrect };
    inner.inset(px * 1.5f, px * 1.5f);
    paint.setColor(DOCK_INNER_BORDER.resolve(scheme));
    c->drawRRect(inner, paint);

    pass.reset();
    frame.image = surface->image();
    return frame;
}

std::shared_ptr<RImage> Assets::dividerImage() noexcept
{
    if (m_dividerImage)
        return m_dividerImage;

    auto surface { RSurface::Make(SkISize(1, 3), 1, true) };

    if (!surface)
    {
        Log(CZError, CZLN, "Failed to create the divider surface");
        return {};
    }

    auto pass { surface->beginPass(RPassCap_SkCanvas) };
    pass->getCanvas()->clear(SK_ColorWHITE);
    pass.reset();
    m_dividerImage = surface->image();
    return m_dividerImage;
}

/* ----------------------------------------- Folders ----------------------------------------- */

std::shared_ptr<RImage> Assets::folderIcon(const fs::path &path) noexcept
{
    auto *shelf { GetShelf() };
    std::vector<std::string> names;

    if (shelf)
    {
        static constexpr std::pair<const char*, const char*> dirs[] {
            { "DOWNLOAD", "folder-download" }, { "DOCUMENTS", "folder-documents" }, { "PICTURES", "folder-pictures" },
            { "MUSIC", "folder-music" }, { "VIDEOS", "folder-videos" }, { "DESKTOP", "user-desktop" },
            { "PUBLICSHARE", "folder-publicshare" }, { "TEMPLATES", "folder-templates" } };

        static constexpr const char *fallbacks[] { "Downloads", "Documents", "Pictures", "Music", "Videos", "Desktop", "Public", "Templates" };

        for (size_t i = 0; i < std::size(dirs); i++)
            if (shelf->userDir(dirs[i].first, fallbacks[i]) == path)
            {
                names.emplace_back(dirs[i].second);
                break;
            }

        if (shelf->xdgkit && path == shelf->xdgkit->homeDir())
            names.emplace_back("user-home");
    }

    names.emplace_back("folder");
    return themedIcon(names);
}

std::shared_ptr<RImage> Assets::stackIcon(const FolderStack &stack, CZColorScheme scheme) noexcept
{
    const auto &previews { stack.previews() };

    if (previews.empty())
        return folderIcon(stack.path());

    const Int32 pixels { DOCK_ICON_LOAD_SIZE };
    auto surface { RSurface::Make(SkISize::Make(pixels, pixels), 1, true) };

    if (!surface)
        return folderIcon(stack.path());

    // The box: the size and shape of the theme's (WhiteSur) app icons. 2 x 2 cells in it
    const SkScalar size { SkScalar(pixels) };
    const SkRect body { SkRect::MakeXYWH(size * 0.0625f, size * 0.0625f, size * 0.875f, size * 0.875f) };
    const SkScalar side { body.width() };
    const SkScalar pad { side * 0.11f }, gap { side * 0.05f };
    const SkScalar cell { (side - 2.f * pad - gap) * 0.5f };
    const Int32 cellPixels { Int32(std::lround(cell)) };

    // Icons of the items that aren't pictures, at the size they're drawn at (got before the pass:
    // the broker may draw them)
    std::vector<std::shared_ptr<RImage>> icons;

    for (const auto &p : previews)
    {
        if (p.thumbnail)
        {
            icons.emplace_back();
            continue;
        }

        std::vector<std::string> names;

        if (p.directory)
        {
            icons.emplace_back(sized(folderIcon(p.path), cellPixels));
            continue;
        }

        if (auto *shelf { GetShelf() }; shelf && shelf->xdgkit)
            names = shelf->xdgkit->mimeDatabase().iconNames(p.mimeType);

        names.emplace_back("text-x-generic");
        names.emplace_back("unknown");
        icons.emplace_back(sized(themedIcon(names), cellPixels));
    }

    auto pass { surface->beginPass(RPassCap_SkCanvas) };
    SkCanvas *c { pass->getCanvas() };
    c->clear(SK_ColorTRANSPARENT);

    // The box: about 75% opaque (the dock shows through), light, or dark in dark mode
    const bool dark { scheme == CZColorScheme::Dark };
    const SkRRect box { SkRRect::MakeRectXY(body, side * 0.232f, side * 0.232f) };

    SkPaint paint;
    paint.setAntiAlias(true);

    const SkPoint ends[] { { 0.f, body.top() }, { 0.f, body.bottom() } };
    const SkColor colors[] {
        dark ? SkColorSetARGB(0xC0, 0x4A, 0x4A, 0x4E) : SkColorSetARGB(0xC0, 0xFA, 0xFA, 0xFC),
        dark ? SkColorSetARGB(0xC0, 0x36, 0x36, 0x3A) : SkColorSetARGB(0xC0, 0xE4, 0xE6, 0xEA) };
    paint.setShader(SkGradientShader::MakeLinear(ends, colors, nullptr, 2, SkTileMode::kClamp));
    c->drawRRect(box, paint);
    paint.setShader(nullptr);

    paint.setStroke(true);
    paint.setStrokeWidth(std::max(1.f, side / 128.f));
    paint.setColor(dark ? SkColorSetARGB(0x30, 0xFF, 0xFF, 0xFF) : SkColorSetARGB(0x30, 0, 0, 0));
    SkRRect rim { box };
    rim.inset(paint.getStrokeWidth() * 0.5f, paint.getStrokeWidth() * 0.5f);
    c->drawRRect(rim, paint);
    paint.setStroke(false);

    // The items, in reading order
    const SkSamplingOptions sampling { SkFilterMode::kLinear, SkMipmapMode::kLinear };

    for (size_t i = 0; i < previews.size() && i < FolderStack::MaxPreviews; i++)
    {
        const SkRect slot { SkRect::MakeXYWH(body.left() + pad + SkScalar(i % 2) * (cell + gap),
                                             body.top() + pad + SkScalar(i / 2) * (cell + gap), cell, cell) };

        if (const auto &thumb { previews[i].thumbnail })
        {
            // Fitted, with a white border and a faint shadow, like a print
            const SkScalar scale { std::min(slot.width() / SkScalar(thumb->width()), slot.height() / SkScalar(thumb->height())) * 0.92f };
            const SkScalar w { SkScalar(thumb->width()) * scale }, h { SkScalar(thumb->height()) * scale };
            const SkRect dst { SkRect::MakeXYWH(slot.centerX() - w * 0.5f, slot.centerY() - h * 0.5f, w, h) };
            const SkScalar border { std::max(1.f, side * 0.012f) };
            const SkRect frame { dst.makeOutset(border, border) };

            paint.setColor(SkColorSetARGB(0x38, 0, 0, 0));
            paint.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, side * 0.008f));
            c->drawRRect(SkRRect::MakeRectXY(frame.makeOffset(0.f, side * 0.006f), border, border), paint);
            paint.setMaskFilter(nullptr);
            paint.setColor(SK_ColorWHITE);
            c->drawRRect(SkRRect::MakeRectXY(frame, border, border), paint);
            c->drawImageRect(thumb, dst, sampling, nullptr);
            continue;
        }

        if (!icons[i])
            continue;

        if (auto image { icons[i]->skImage() })
        {
            const SkScalar scale { std::min(slot.width() / SkScalar(image->width()), slot.height() / SkScalar(image->height())) };
            const SkScalar w { SkScalar(image->width()) * scale }, h { SkScalar(image->height()) * scale };
            c->drawImageRect(image, SkRect::MakeXYWH(slot.centerX() - w * 0.5f, slot.centerY() - h * 0.5f, w, h), sampling, nullptr);
        }
    }

    pass.reset();
    return surface->image();
}

std::shared_ptr<RImage> Assets::tabsIcon(const std::vector<std::shared_ptr<RImage>> &icons, size_t count, CZColorScheme scheme,
                                         Int32 pixels, Int32 fullPixels) noexcept
{
    pixels = std::max(1, pixels);
    auto surface { RSurface::Make(SkISize::Make(pixels, pixels), 1, true) };

    if (!surface)
        return windowIcon();

    // As large as the theme's (WhiteSur) app icons. Like the real ones: the bar of tabs, apart from
    // the window under it. The apps' icons are in the window: one, two side by side, or three in
    // 2 x 2 cells (the count covers the last one)
    const SkScalar size { SkScalar(pixels) };
    const SkRect whole { SkRect::MakeXYWH(size * 0.0625f, size * 0.0625f, size * 0.875f, size * 0.875f) };
    const SkScalar side { whole.width() };
    const SkScalar pad { side * 0.08f }, gap { side * 0.04f };
    // On whole pixels: the space between them is thin
    const SkRect strip { SkRect::MakeLTRB(whole.left(), whole.top(), whole.right(), std::round(whole.top() + side * 0.23f)) };
    const SkRect body { SkRect::MakeLTRB(whole.left(), strip.bottom() + std::max(1.f, std::round(side * 0.05f)), whole.right(), whole.bottom()) };
    const SkRect content { SkRect::MakeLTRB(body.left() + pad, body.top() + gap, body.right() - pad, body.bottom() - gap) };
    const size_t n { std::min(icons.size(), TabsMaxIcons) };
    const size_t columns { n > 1 ? 2u : 1u }, rows { n > 2 ? 2u : 1u };
    const SkScalar cell { std::min((content.width() - gap * SkScalar(columns - 1)) / SkScalar(columns),
                                   (content.height() - gap * SkScalar(rows - 1)) / SkScalar(rows)) };

    // At the size they're drawn at in the end (got before the pass: the broker may draw them)
    const SkScalar full { SkScalar(std::max(1, fullPixels)) / size };
    std::vector<std::shared_ptr<RImage>> images;

    for (size_t i = 0; i < n; i++)
        images.emplace_back(sized(icons[i], Int32(std::lround(cell * full))));

    auto pass { surface->beginPass(RPassCap_SkCanvas) };
    SkCanvas *c { pass->getCanvas() };
    c->clear(SK_ColorTRANSPARENT);

    const bool dark { scheme == CZColorScheme::Dark };
    const SkRRect bar { SkRRect::MakeRectXY(strip, strip.height() * 0.42f, strip.height() * 0.42f) };
    const SkRRect box { SkRRect::MakeRectXY(body, side * 0.13f, side * 0.13f) };

    SkPaint paint;
    paint.setAntiAlias(true);

    // The window
    const SkPoint ends[] { { 0.f, body.top() }, { 0.f, body.bottom() } };
    const SkColor colors[] {
        dark ? SkColorSetARGB(0xE6, 0x4A, 0x4A, 0x4E) : SkColorSetARGB(0xE6, 0xFA, 0xFA, 0xFC),
        dark ? SkColorSetARGB(0xE6, 0x36, 0x36, 0x3A) : SkColorSetARGB(0xE6, 0xE4, 0xE6, 0xEA) };
    paint.setShader(SkGradientShader::MakeLinear(ends, colors, nullptr, 2, SkTileMode::kClamp));
    c->drawRRect(box, paint);
    paint.setShader(nullptr);

    // The bar, darker, with its close and minimize buttons and its tabs: the first one is the lit one
    paint.setColor(dark ? SkColorSetARGB(0xE6, 0x2A, 0x2A, 0x2D) : SkColorSetARGB(0xE6, 0xC4, 0xC6, 0xCC));
    c->drawRRect(bar, paint);

    const SkScalar inset { strip.height() * 0.2f }, dot { strip.height() * 0.46f };
    SkScalar x { strip.left() + strip.height() * 0.3f };

    for (const SkColor color : { SkColorSetRGB(0xFF, 0x5F, 0x57), SkColorSetRGB(0xFE, 0xBC, 0x2E) })
    {
        paint.setColor(color);
        c->drawCircle(x + dot * 0.5f, strip.centerY(), dot * 0.5f, paint);
        x += dot * 1.35f;
    }

    const SkScalar tab { (strip.right() - inset - x - inset * 0.8f) * 0.5f };

    for (Int32 i = 0; i < 2; i++)
    {
        const SkRect r { SkRect::MakeXYWH(x + SkScalar(i) * (tab + inset * 0.8f), strip.top() + inset, tab, strip.height() - 2.f * inset) };
        paint.setColor(dark ? SkColorSetARGB(i == 0 ? 0xB3 : 0x33, 0xFF, 0xFF, 0xFF) : SkColorSetARGB(i == 0 ? 0xFF : 0x66, 0xFF, 0xFF, 0xFF));
        c->drawRRect(SkRRect::MakeRectXY(r, r.height() * 0.35f, r.height() * 0.35f), paint);
    }

    paint.setStroke(true);
    paint.setStrokeWidth(std::max(1.f, side / 128.f));
    paint.setColor(dark ? SkColorSetARGB(0x30, 0xFF, 0xFF, 0xFF) : SkColorSetARGB(0x30, 0, 0, 0));

    for (SkRRect rim : { bar, box })
    {
        rim.inset(paint.getStrokeWidth() * 0.5f, paint.getStrokeWidth() * 0.5f);
        c->drawRRect(rim, paint);
    }

    paint.setStroke(false);

    // The icons, centered in the rest. On whole pixels: they already have that size
    const SkSamplingOptions sampling { pixels == fullPixels ? SkSamplingOptions(SkFilterMode::kLinear) : SkSamplingOptions(SkCubicResampler::Mitchell()) };
    const SkScalar left { content.centerX() - (cell * SkScalar(columns) + gap * SkScalar(columns - 1)) * 0.5f };
    const SkScalar top { content.centerY() - (cell * SkScalar(rows) + gap * SkScalar(rows - 1)) * 0.5f };

    for (size_t i = 0; i < images.size(); i++)
    {
        auto image { images[i] ? images[i]->skImage() : nullptr };

        if (!image)
            continue;

        const size_t row { i / columns };
        const SkScalar drawn { std::max(1.f, std::round(cell)) };
        c->drawImageRect(image, SkRect::MakeXYWH(std::round(left + SkScalar(i % columns) * (cell + gap)),
                                                 std::round(top + SkScalar(row) * (cell + gap)), drawn, drawn), sampling, nullptr);
    }

    // How many windows
    const std::string number { count > 99 ? std::string("99+") : std::to_string(count) };
    const SkScalar pillH { size * 0.34f };
    const SkFont font { AKDraw::Font(pillH * 0.68f, 600) };
    const SkScalar pillW { std::max(pillH, AKDraw::TextWidth(number, font) + pillH * 0.56f) };
    const SkRect pill { SkRect::MakeXYWH(size * 0.985f - pillW, size * 0.985f - pillH, pillW, pillH) };
    paint.setColor(dark ? SkColorSetARGB(0xFF, 0xEB, 0xEB, 0xF0) : SkColorSetARGB(0xFF, 0x48, 0x48, 0x4C));
    c->drawRRect(SkRRect::MakeRectXY(pill, pillH * 0.5f, pillH * 0.5f), paint);
    AKDraw::DrawText(*c, number, pill.centerX(), AKDraw::CenterBaseline(font, pill.top(), pillH), font,
                     dark ? SkColorSetARGB(0xFF, 0x1E, 0x1E, 0x1E) : SK_ColorWHITE, AKDraw::Align::Center);

    pass.reset();
    return surface->image();
}

/* ------------------------------------------ Poof ------------------------------------------- */

std::shared_ptr<RImage> Assets::poofFrame(Int32 frame, Int32 pixels) noexcept
{
    frame = std::clamp(frame, 0, DOCK_POOF_FRAMES - 1);
    pixels = std::clamp(pixels, 8, 1024);

    auto &image { m_poofFrames[{ frame, pixels }] };

    if (image)
        return image;

    // Keep only a couple of sizes (the dock's scale rarely changes)
    if (m_poofFrames.size() > size_t(DOCK_POOF_FRAMES) * 3)
    {
        for (auto it = m_poofFrames.begin(); it != m_poofFrames.end();)
            it = it->first.second != pixels ? m_poofFrames.erase(it) : std::next(it);
    }

    auto surface { RSurface::Make(SkISize::Make(pixels, pixels), 1, true) };

    if (!surface)
        return nullptr;

    auto pass { surface->beginPass(RPassCap_SkCanvas) };
    SkCanvas *c { pass->getCanvas() };
    c->clear(SK_ColorTRANSPARENT);

    // Puffs around the middle: they grow and drift apart, then shrink and fade away
    const SkScalar size { SkScalar(pixels) };
    const SkScalar p { SkScalar(frame) / SkScalar(DOCK_POOF_FRAMES - 1) };
    const SkScalar spread { 0.10f + 0.20f * p };
    const SkScalar grow { p < 0.5f ? 0.75f + 0.5f * p : 1.0f - 0.9f * (p - 0.5f) };
    const SkScalar alpha { p < 0.6f ? 1.f : std::max(0.f, 1.f - (p - 0.6f) / 0.45f) };

    struct Puff { SkScalar angle, distance, radius; };
    static constexpr Puff puffs[] {
        { 0.0f, 0.0f, 0.21f }, { 0.3f, 1.0f, 0.15f }, { 1.4f, 0.95f, 0.14f }, { 2.4f, 1.0f, 0.16f },
        { 3.3f, 0.9f, 0.13f }, { 4.3f, 1.0f, 0.15f }, { 5.3f, 0.95f, 0.13f } };

    SkPaint outline, fill;
    outline.setAntiAlias(true);
    fill.setAntiAlias(true);
    outline.setColor(SkColorSetARGB(0x30, 0x90, 0x90, 0x98)); // Faint: a hint of an edge, not a shadow

    const SkScalar border { std::max(1.f, size * 0.018f) };

    // Faded as a whole (no outline showing through overlapping puffs)
    if (alpha <= 0.f)
    {
        pass.reset();
        image = surface->image();
        return image;
    }

    c->saveLayerAlphaf(nullptr, alpha);

    // The outlines first, then the fills over them: one cloud, outlined around
    for (int pass2 = 0; pass2 < 2; pass2++)
        for (const Puff &puff : puffs)
        {
            const SkScalar d { puff.distance * spread * size };
            const SkPoint center { size * 0.5f + std::cos(puff.angle + p * 0.6f) * d, size * 0.5f + std::sin(puff.angle + p * 0.6f) * d };
            const SkScalar r { puff.radius * size * grow };

            if (r <= 0.5f)
                continue;

            if (pass2 == 0)
            {
                c->drawCircle(center, r + border, outline);
                continue;
            }

            const SkPoint ends[] { { center.x() - r * 0.4f, center.y() - r * 0.5f }, { center.x() + r * 0.3f, center.y() + r } };
            const SkColor colors[] { SkColorSetRGB(0xFF, 0xFF, 0xFF), SkColorSetRGB(0xEC, 0xEE, 0xF2) }; // Soft shading
            fill.setShader(SkGradientShader::MakeLinear(ends, colors, nullptr, 2, SkTileMode::kClamp));
            c->drawCircle(center, r, fill);
        }

    c->restore();
    pass.reset();
    image = surface->image();
    return image;
}
