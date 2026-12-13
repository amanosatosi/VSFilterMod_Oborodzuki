/*
 *	Copyright (C) 2003-2006 Gabest
 *	http://www.gabest.org
 *
 *  This Program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2, or (at your option)
 *  any later version.
 *
 *  This Program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with GNU Make; see the file COPYING.  If not, write to
 *  the Free Software Foundation, 675 Mass Ave, Cambridge, MA 02139, USA.
 *  http://www.gnu.org/copyleft/gpl.html
 *
 */

#include "stdafx.h"
#include "RenderProfile.h"
#include <algorithm>
#include <cmath>
#include <math.h>
#include <time.h>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <stdexcept>
#ifdef _OPENMP
#include <omp.h>
#endif
#include "RTS.h"
#include "OverlayMix.h"
#ifdef _VSMOD
#include "modern/ModernPath.h"
#endif

#if defined (_VSMOD) && defined(_LUA)
// path m012. Lua animation
#endif

struct TextDeviceContext
{
    HDC dc = nullptr;
    TextDeviceContext()
    {
        const HDC screen = GetDC(nullptr);
        dc = CreateCompatibleDC(screen);
        if (screen)
            ReleaseDC(nullptr, screen);
        if (!dc)
            throw std::runtime_error("Could not create the subtitle GDI context");
        SetGraphicsMode(dc, GM_ADVANCED);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, 0xffffff);
        SetMapMode(dc, MM_TEXT);
    }
    ~TextDeviceContext() { if (dc) DeleteDC(dc); }
    TextDeviceContext(const TextDeviceContext&) = delete;
    TextDeviceContext& operator=(const TextDeviceContext&) = delete;
};

static thread_local HDC g_hDC = nullptr;

class WorkerFilterScope
{
#ifdef _OPENMP
    int previous = omp_get_max_threads();
#endif
public:
    WorkerFilterScope()
    {
#ifdef _OPENMP
        omp_set_num_threads(1);
#endif
    }
    ~WorkerFilterScope()
    {
#ifdef _OPENMP
        omp_set_num_threads(previous);
#endif
    }
};

class TextDeviceScope
{
    HDC previous;
public:
    explicit TextDeviceScope(HDC dc) : previous(g_hDC) { g_hDC = dc; }
    ~TextDeviceScope() { g_hDC = previous; }
};

class SelectedTextFont
{
    HDC dc;
    HFONT previous;

public:
    explicit SelectedTextFont(HFONT font) : dc(g_hDC), previous(SelectFont(dc, font)) {}
    ~SelectedTextFont() { if (previous) SelectFont(dc, previous); }
    explicit operator bool() const { return previous != nullptr; }
    SelectedTextFont(const SelectedTextFont&) = delete;
    SelectedTextFont& operator=(const SelectedTextFont&) = delete;
};

static long revcolor(long c)
{
    return ((c & 0xff0000) >> 16) + (c & 0xff00) + ((c & 0xff) << 16);
}

//////////////////////////////////////////////////////////////////////////////////////////////

// CMyFont

static LOGFONT TextLogFont(STSStyle& style)
{
    LOGFONT lf;
    memset(&lf, 0, sizeof(lf));
    // This renderer already expresses font height in its GDI path units.
    // The generic style conversion queries screen DPI and computes a point
    // height that would immediately be overwritten here.
    lf.lfCharSet = style.charSet;
    _tcsncpy_s(lf.lfFaceName, LF_FACESIZE, CString(style.fontName), _TRUNCATE);
    lf.lfWeight = style.fontWeight;
    lf.lfItalic = style.fItalic ? -1 : 0;
    lf.lfUnderline = style.fUnderline ? -1 : 0;
    lf.lfStrikeOut = style.fStrikeOut ? -1 : 0;
    lf.lfHeight = (LONG)(style.fontSize + 0.5);
    lf.lfOutPrecision = OUT_TT_PRECIS;
    lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
    lf.lfQuality = ANTIALIASED_QUALITY;
    lf.lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
#ifdef _VSMOD // patch m007. symbol rotating
    lf.lfOrientation = (LONG)style.mod_fontOrient;
#endif
    return lf;
}

CMyFont::CMyFont(STSStyle& style) : CMyFont(TextLogFont(style))
{
}

CMyFont::CMyFont(const LOGFONT& font)
{
    LOGFONT lf = font;
    if(!CreateFontIndirect(&lf))
    {
        _tcscpy(lf.lfFaceName, _T("Arial"));
        CreateFontIndirect(&lf);
    }
}

struct TextGeometryKey
{
    LOGFONT font;
    CStringW text;

    bool operator==(const TextGeometryKey& other) const
    {
        return !memcmp(&font, &other.font, sizeof(font)) &&
            text.GetLength() == other.text.GetLength() &&
            !memcmp(text.GetString(), other.text.GetString(), text.GetLength() * sizeof(wchar_t));
    }
};

struct TextGeometryHash
{
    size_t operator()(const TextGeometryKey& key) const
    {
        size_t hash = 2166136261u;
        const auto* font = reinterpret_cast<const unsigned char*>(&key.font);
        for (size_t i = 0; i < sizeof(key.font); ++i)
            hash = (hash ^ font[i]) * 16777619u;
        for (int i = 0; i < key.text.GetLength(); ++i)
            hash = (hash ^ key.text[i]) * 16777619u;
        return hash;
    }
};

struct TextGeometry
{
    bool measured = false;
    CSize extent;
    int ascent = 0;
    int descent = 0;
    bool hasPath = false;
    std::vector<POINT> points;
    std::vector<BYTE> types;
};

struct TextGeometryCache
{
    Rasterizer::OutlineCache outlines;
    unsigned long long generation = 0;
    std::unordered_map<TextGeometryKey, TextGeometry, TextGeometryHash> runs;
    CRegKey machineFonts, userFonts;
    FILETIME machineStamp{}, userStamp{};
    unsigned embeddedRevision = 0;
    size_t pathBytes = 0;
    bool saturated = false;
    using ClipKey = std::tuple<CStringW, int, int, double, double, bool, double, double, double>;
    std::map<ClipKey, std::shared_ptr<BYTE>> clipMasks;
    size_t clipBytes = 0;
#ifdef _VSMOD
    struct Drawing;
    std::map<std::pair<CStringW, int>, std::shared_ptr<const Drawing>> drawings;
    size_t drawingBytes = 0;
#endif

    void Clear()
    {
        ++generation;
        runs.clear();
        pathBytes = 0;
        saturated = false;
        clipMasks.clear();
        clipBytes = 0;
    }

    void SaveClip(const ClipKey& key, const std::shared_ptr<BYTE>& pixels, size_t bytes)
    {
        constexpr size_t limit = 16 * 1024 * 1024;
        if (bytes > limit)
            return;
        if (clipMasks.size() >= 8 || clipBytes + bytes > limit)
        {
            clipMasks.clear();
            clipBytes = 0;
        }
        if (clipMasks.emplace(key, pixels).second)
            clipBytes += bytes;
    }

    static bool FontStamp(HKEY root, CRegKey& key, FILETIME& stamp)
    {
        if (!key.m_hKey)
        {
            const LSTATUS result = key.Open(root,
                _T("SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts"), KEY_QUERY_VALUE);
            if (result != ERROR_SUCCESS)
                return result == ERROR_FILE_NOT_FOUND;
        }
        const auto result = RegQueryInfoKey(key.m_hKey, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr, &stamp);
        if (result != ERROR_SUCCESS)
            key.Close();
        return result == ERROR_SUCCESS;
    }

    void StartFrame()
    {
        PROFILE_RENDER_STAGE(Cache);
        const unsigned revision = SubtitleFontRevision();
        FILETIME currentMachine{}, currentUser{};
        if (!FontStamp(HKEY_LOCAL_MACHINE, machineFonts, currentMachine) ||
            !FontStamp(HKEY_CURRENT_USER, userFonts, currentUser) ||
            revision != embeddedRevision || CompareFileTime(&machineStamp, &currentMachine) ||
            CompareFileTime(&userStamp, &currentUser) || saturated)
            Clear();
        embeddedRevision = revision;
        machineStamp = currentMachine;
        userStamp = currentUser;
    }

    TextGeometry& Get(const LOGFONT& font, const CStringW& text)
    {
        PROFILE_RENDER_STAGE(Cache);
        TextGeometryKey key{font, text};
        const auto found = runs.find(key);
        if (found != runs.end())
            return found->second;
        if (runs.size() >= 512)
            Clear();
        return runs.emplace(std::move(key), TextGeometry{}).first->second;
    }

    void SavePath(TextGeometry& run, const POINT* points, const BYTE* types, size_t count)
    {
        PROFILE_RENDER_STAGE(Cache);
        constexpr size_t maxBytes = 4 * 1024 * 1024;
        if (count > maxBytes / (sizeof(POINT) + sizeof(BYTE)))
            return;
        const size_t bytes = count * (sizeof(POINT) + sizeof(BYTE));
        if (pathBytes + bytes > maxBytes)
        {
            saturated = true;
            return;
        }
        if (count)
        {
            run.points.assign(points, points + count);
            run.types.assign(types, types + count);
        }
        run.hasPath = true;
        pathBytes += bytes;
    }
};

// Words are short-lived. Bind the renderer's cache only while that renderer
// is laying out and painting a frame, including nested calls on this thread.
static thread_local TextGeometryCache* activeTextGeometry = nullptr;

class TextGeometryScope
{
    TextGeometryCache* previous;
public:
    explicit TextGeometryScope(TextGeometryCache* cache) : previous(activeTextGeometry)
    {
        activeTextGeometry = cache;
    }
    ~TextGeometryScope() { activeTextGeometry = previous; }
};

class EventWorkerPool
{
#ifdef OBORODZUKI_PROFILE
    static constexpr unsigned maxWorkers = 8; // Keep the v2 profile statistics layout.
#else
    static constexpr unsigned maxWorkers = 12;
#endif
    std::vector<std::thread> threads;
    mutable std::mutex mutex;
    std::condition_variable ready[maxWorkers - 1], finished;
    const std::vector<std::function<void()>>* tasks = nullptr;
    std::atomic<size_t> next{0};
    size_t generation = 0;
    unsigned pending = 0;
    bool stopping = false;
    std::exception_ptr failure;
    unsigned workers = 1;
    unsigned activeWorkers = 1;
    bool needsTextContext = true;
#ifdef OBORODZUKI_PROFILE
    struct Sample
    {
        unsigned long long tasks = 0, busyNs = 0, wakeNs = 0, idleNs = 0, mutexNs = 0;
        RenderProfile stages;
        // Separate active counters without requiring over-aligned heap allocation.
        char padding[64];
    };
    Sample samples[8];
    EventWorkerStatistics stats;
    RenderProfile::Clock::time_point published;
    static unsigned long long Since(RenderProfile::Clock::time_point start)
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(RenderProfile::Clock::now() - start).count();
    }
#endif

    void RecordFailure()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!failure)
            failure = std::current_exception();
    }

    void Drain(unsigned worker)
    {
        const WorkerFilterScope filterThreads;
        for (;;)
        {
            const size_t index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= tasks->size())
                return;
#ifdef OBORODZUKI_PROFILE
            const auto started = RenderProfile::Clock::now();
#endif
            try { (*tasks)[index](); }
            catch (...) { RecordFailure(); }
#ifdef OBORODZUKI_PROFILE
            ++samples[worker].tasks;
            samples[worker].busyNs += Since(started);
#endif
        }
    }

    void Worker(size_t observed, unsigned index)
    {
#ifdef _VSMOD
        GradientCache gradient;
        const GradientCacheScope gradientScope(gradient);
        const ContourCacheScope contourScope(contourGeometry);
#endif
        std::unique_ptr<TextDeviceContext> dc;
        std::unique_ptr<TextGeometryCache> geometry;
        for (;;)
        {
            bool useTextContext;
            {
#ifdef OBORODZUKI_PROFILE
                const auto acquiring = RenderProfile::Clock::now();
#endif
                std::unique_lock<std::mutex> lock(mutex);
#ifdef OBORODZUKI_PROFILE
                samples[index].mutexNs += Since(acquiring);
                const auto waiting = RenderProfile::Clock::now();
#endif
                ready[index - 1].wait(lock, [&] {
                    return stopping || (generation != observed && index < activeWorkers);
                });
#ifdef OBORODZUKI_PROFILE
                samples[index].idleNs += Since(waiting);
#endif
                if (stopping)
                    return;
                observed = generation;
                useTextContext = needsTextContext;
            }
            try
            {
#ifdef OBORODZUKI_PROFILE
                samples[index].wakeNs += Since(published);
                render_profile() = RenderProfile{};
                samples[index].stages = RenderProfile{};
#endif
                if (useTextContext)
                {
                    if (!dc)
                        dc = std::make_unique<TextDeviceContext>();
                    if (!geometry)
                        geometry = std::make_unique<TextGeometryCache>();
                    geometry->StartFrame();
                    const TextDeviceScope deviceScope(dc->dc);
                    const TextGeometryScope geometryScope(geometry.get());
                    Drain(index);
                }
                else
                    Drain(index);
#ifdef OBORODZUKI_PROFILE
                samples[index].stages = render_profile();
#endif
            }
            catch (...) { RecordFailure(); }
            {
#ifdef OBORODZUKI_PROFILE
                const auto acquiring = RenderProfile::Clock::now();
#endif
                std::lock_guard<std::mutex> lock(mutex);
#ifdef OBORODZUKI_PROFILE
                samples[index].mutexNs += Since(acquiring);
#endif
                if (--pending == 0)
                    finished.notify_one();
            }
        }
    }

public:
    enum class Batch { Preparation, Capture, Blend };
#ifdef _VSMOD
    GradientCache callerGradient;
    ContourGeometryCache contourGeometry;
#endif

    EventWorkerPool()
    {
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        workers = (std::min)(4u, (std::max)(1u, unsigned(system.dwNumberOfProcessors)));
        wchar_t option[16]{};
        const DWORD length = GetEnvironmentVariableW(L"OBORODZUKI_WORKERS", option, 16);
        if (length && length < 16)
        {
            wchar_t* end = nullptr;
            const auto count = wcstoul(option, &end, 10);
            if (end != option && !*end && count >= 1 && count <= maxWorkers)
                workers = unsigned(count);
        }
    }

    ~EventWorkerPool()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        for (auto& wake : ready)
            wake.notify_one();
        for (auto& thread : threads)
            thread.join();
    }

    bool CanParallelize(size_t events) const { return workers > 1 && events >= 4; }

    void Run(const std::vector<std::function<void()>>& work, Batch batch = Batch::Preparation,
        unsigned blendLimit = 1)
    {
        // Preparation already omits events whose geometry is ready. Four
        // independently dirty events can use four workers for rasterization.
        size_t available = work.size() / 2;
        if (batch == Batch::Preparation && work.size() >= 4)
            available = work.size();
        else if (batch == Batch::Blend)
            available = (std::min)(work.size(), size_t(blendLimit));
        const unsigned desiredWorkers = unsigned((std::min)(size_t(workers), available));
        if (desiredWorkers < 2)
        {
            for (const auto& task : work)
                task();
            return;
        }
        // Thread creation failure leaves the existing pool usable.
        while (threads.size() + 1 < desiredWorkers)
        {
            const size_t observed = generation;
            const unsigned index = unsigned(threads.size()) + 1;
            try { threads.emplace_back([this, observed, index] { Worker(observed, index); }); }
            catch (const std::system_error&) { break; }
        }
#ifdef OBORODZUKI_PROFILE
        const auto dispatched = RenderProfile::Clock::now();
#endif
        {
            std::lock_guard<std::mutex> lock(mutex);
#ifdef OBORODZUKI_PROFILE
            stats.mutexNs += Since(dispatched);
#endif
            tasks = &work;
            next.store(0, std::memory_order_relaxed);
            activeWorkers = (std::min)(desiredWorkers, unsigned(threads.size()) + 1);
            needsTextContext = batch != Batch::Blend;
            pending = activeWorkers - 1;
            failure = nullptr;
            ++generation;
#ifdef OBORODZUKI_PROFILE
            published = RenderProfile::Clock::now();
#endif
        }
        for (unsigned i = 0; i + 1 < activeWorkers; ++i)
            ready[i].notify_one();
#ifdef OBORODZUKI_PROFILE
        stats.dispatchNs += Since(dispatched);
        constexpr auto glyph = static_cast<unsigned>(RenderStage::GlyphPath);
        constexpr auto hit = static_cast<unsigned>(RenderStage::GlyphPathHit);
        const auto callerRequests = render_profile().calls[glyph];
        const auto callerHits = render_profile().calls[hit];
#endif
        Drain(0);
#ifdef OBORODZUKI_PROFILE
        const auto waiting = RenderProfile::Clock::now();
#endif
        std::unique_lock<std::mutex> lock(mutex);
#ifdef OBORODZUKI_PROFILE
        stats.mutexNs += Since(waiting);
#endif
        finished.wait(lock, [&] { return pending == 0; });
        tasks = nullptr;
#ifdef OBORODZUKI_PROFILE
        stats.waitNs += Since(waiting);
        if (batch == Batch::Blend)
        {
            stats.blendNs += Since(dispatched);
            ++stats.blendBatches;
        }
        else
            stats.preparationNs += Since(dispatched);
        ++stats.batches;
        stats.tasks += work.size();
        stats.glyphRequests[0] += render_profile().calls[glyph] - callerRequests;
        stats.glyphHits[0] += render_profile().calls[hit] - callerHits;
        for (unsigned worker = 1; worker < activeWorkers; ++worker)
        {
            stats.glyphRequests[worker] += samples[worker].stages.calls[glyph];
            stats.glyphHits[worker] += samples[worker].stages.calls[hit];
            for (unsigned stage = 0; stage < static_cast<unsigned>(RenderStage::Count); ++stage)
            {
                render_profile().ns[stage] += samples[worker].stages.ns[stage];
                render_profile().calls[stage] += samples[worker].stages.calls[stage];
            }
        }
#endif
        if (failure)
            std::rethrow_exception(failure);
    }

    EventWorkerStatistics Statistics() const
    {
#ifdef OBORODZUKI_PROFILE
        std::lock_guard<std::mutex> lock(mutex);
        auto result = stats;
        for (unsigned index = 0; index < 8; ++index)
        {
            const auto& sample = samples[index];
            result.busyNs += sample.busyNs;
            result.wakeNs += sample.wakeNs;
            result.tasksByWorker[index] = sample.tasks;
            result.busyByWorkerNs[index] = sample.busyNs;
            result.idleNs += sample.idleNs;
            result.mutexNs += sample.mutexNs;
        }
        return result;
#else
        return {};
#endif
    }
};

EventWorkerStatistics CRenderedTextSubtitle::WorkerStatistics() const
{
    return m_eventWorkers ? m_eventWorkers->Statistics() : EventWorkerStatistics{};
}

// CWord

#ifdef _VSMOD
struct CWord::NativeOutlineMasks
{
    struct Ring
    {
        const KfxPaint::OutlineLayer* layer;
        std::unique_ptr<Rasterizer> mask;
        std::shared_ptr<const KfxPaint::Sources> paint;
    };
    std::vector<Ring> rings;
    std::unique_ptr<Rasterizer> shadow;
};

bool CWord::HasNativeOutline() const
{
    if (!m_style.nativeOutline || m_style.borderStyle == 1)
        return false;
    for (const auto& layer : m_style.nativeOutline->layers)
    {
        if (layer.number ? layer.x > 0 || layer.y > 0 :
            (layer.blur >= 0 || layer.edgeBlur >= 0 || layer.waitingColor >= 0 || layer.waitingPaint) &&
                m_style.outlineWidthX + m_style.outlineWidthY > 0)
            return true;
    }
    return false;
}

CPoint CWord::LayoutPosition(CPoint flat) const
{
    return m_layoutPlacement ? flat + m_layoutPlacement->offset : flat;
}

void CWord::PlaceLayout(CPoint offset, double cosine, double sine, double center, double baseline)
{
    m_layoutPlacement = std::make_unique<LayoutPlacement>();
    m_layoutPlacement->offset = offset;
    m_layoutPlacement->cosine = cosine;
    m_layoutPlacement->sine = sine;
    m_layoutPlacement->center = center;
    m_layoutPlacement->baseline = baseline;
    m_layoutPlacement->rotate = cosine != 1 || sine != 0 || center != 0 || baseline != 0;
}

void CWord::OffsetLayout(CPoint offset)
{
    if (!m_layoutPlacement) m_layoutPlacement = std::make_unique<LayoutPlacement>();
    m_layoutPlacement->offset += offset;
}

KfxPaint::PaintBoundary CWord::CurvePaintBoundary(CPoint position, CPoint origin, double progress) const
{
    const auto& pose = *m_layoutPlacement;
    const double angle = m_style.fontAngleZ * (3.1415 / 180.);
    const double c = std::cos(angle), s = std::sin(angle);
    const double nx = c * pose.cosine + s * pose.sine;
    const double ny = c * pose.sine - s * pose.cosine;
    const double dx = position.x - origin.x, dy = position.y - origin.y;
    const double x = (origin.x + c * dx + s * dy) / 8;
    const double y = (origin.y + c * dy - s * dx) / 8;
    return {nx, ny, x * nx + y * ny + (2 * progress - 1) * pose.center / 64};
}

KfxPaint::PaintBoundary CWord::DecorationBoundary(int x, int top, int bottom, CPoint position, CPoint origin,
    const RenderGeometry::Perspective* projection, CPoint projectionOrigin)
{
    const KfxPaint::PaintBoundary flat{1, 0, (position.x + x) / 8.};
    const auto& style = m_style;
    if (!projection && !style.fontAngleX && !style.fontAngleY && !style.fontAngleZ && !style.fontShiftX &&
        !style.fontShiftY && !style.mod_z)
        return flat;
    const POINT points[] = {{8 * x, 8 * top}, {8 * x, 8 * bottom}, {8 * (x + 8), 8 * top}};
    const BYTE types[] = {PT_MOVETO, PT_LINETO, PT_LINETO};
    std::unique_ptr<CWord> probe(Copy());
    if (!probe->CopyPath(points, types, 3)) return flat;
    probe->Transform(CPoint((origin.x - position.x) * 8, (origin.y - position.y) * 8));
    using namespace RenderGeometry;
    Point mapped[3];
    for (unsigned i = 0; i != 3; ++i)
    {
        auto p = Point{double(probe->mpPathPoints[i].x), double(probe->mpPathPoints[i].y)};
        if (projection)
        {
            p = p + Point{(position.x - projectionOrigin.x) * 8., (position.y - projectionOrigin.y) * 8.};
            Point result;
            if (!projection->Map(p, result)) return flat;
            p = result + Point{projectionOrigin.x * 8., projectionOrigin.y * 8.};
        }
        else p = p + Point{position.x * 8., position.y * 8.};
        mapped[i] = p * (1. / 64);
    }
    auto normal = Normal(mapped[0] - mapped[1]);
    const double length = Length(normal);
    if (length < 1e-9) return flat;
    normal = normal * ((Dot(normal, mapped[2] - mapped[0]) < 0 ? -1. : 1.) / length);
    return {normal.x, normal.y, Dot(normal, mapped[0])};
}

bool CWord::RawOutlineBounds(CRect& rectangle)
{
    if (!m_rawPathReady) m_rawPathReady = CreatePath();
    if (!m_rawPathReady || !mPathPoints) return false;
    rectangle.SetRect(INT_MAX, INT_MAX, INT_MIN, INT_MIN);
    for (size_t i = 0; i < mPathPoints; ++i)
    {
        const auto& point = mpPathPoints[i];
        rectangle.left = (std::min)(rectangle.left, point.x);
        rectangle.top = (std::min)(rectangle.top, point.y);
        rectangle.right = (std::max)(rectangle.right, point.x);
        rectangle.bottom = (std::max)(rectangle.bottom, point.y);
    }
    return true;
}

static RenderGeometry::Point WarpPoint(RenderGeometry::Point point, const MOD_DISTORT& warp, const CRect& domain)
{
    if (!domain.Width() || !domain.Height()) return point;
    const double u = (point.x - domain.left) / domain.Width();
    const double v = (point.y - domain.top) / domain.Height();
    const double p0 = (1 - u) * (1 - v);
    return {
        domain.left + domain.Width() * (u * warp.pointsx[0] + v * warp.pointsx[2] +
            u * v * (warp.pointsx[1] - warp.pointsx[0] - warp.pointsx[2]) + p0 * warp.x0),
        domain.top + domain.Height() * (u * warp.pointsy[0] + v * warp.pointsy[2] +
            u * v * (warp.pointsy[1] - warp.pointsy[0] - warp.pointsy[2]) + p0 * warp.y0)
    };
}

bool CWord::WarpBeforeLayout()
{
    if (!m_style.mod_distort.enabled || !m_layoutPlacement || !m_layoutPlacement->rotate || !m_distortionDomain)
        return false;
    const auto& domain = *m_distortionDomain;
    for (size_t i = 0; i < mPathPoints; ++i)
    {
        auto& point = mpPathPoints[i];
        const auto warped = WarpPoint({double(point.x), double(point.y)}, m_style.mod_distort, domain);
        point = {LONG(std::lround(warped.x)), LONG(std::lround(warped.y))};
    }
    return true;
}

void CWord::AddWarpedBounds(CPoint position, RenderGeometry::Point& min, RenderGeometry::Point& max) const
{
    if (!m_rawPathReady) return;
    const double sx = isOpaqueBox ? 1 : m_style.fontScaleX / 100;
    const double sy = isOpaqueBox ? 1 : m_style.fontScaleY / 100;
    const auto& warp = m_style.mod_distort;
    const auto* domain = m_distortionDomain.get();
    for (size_t i = 0; i < mPathPoints; ++i)
    {
        auto point = RenderGeometry::Point{double(mpPathPoints[i].x), double(mpPathPoints[i].y)};
        if (domain && warp.enabled) point = WarpPoint(point, warp, *domain);
        const auto* pose = m_layoutPlacement.get();
        if (pose && pose->rotate && sx && sy)
        {
            const double dx = point.x * sx - pose->center, dy = point.y * sy - pose->baseline;
            point.x = (dx * pose->cosine - dy * pose->sine) / sx;
            point.y = (dx * pose->sine + dy * pose->cosine) / sy;
        }
        const double px = position.x + point.x * sx / 8, py = position.y + point.y * sy / 8;
        min.x = (std::min)(min.x, px);
        min.y = (std::min)(min.y, py);
        max.x = (std::max)(max.x, px);
        max.y = (std::max)(max.y, py);
    }
}

static thread_local const std::vector<NativeScroll::Frame>* activeScroll = nullptr;

class ScrollFrameScope
{
    const std::vector<NativeScroll::Frame>* previous;
public:
    explicit ScrollFrameScope(const std::vector<NativeScroll::Frame>& frame) : previous(activeScroll)
    {
        activeScroll = frame.empty() ? nullptr : &frame;
    }
    ~ScrollFrameScope() { activeScroll = previous; }
};

static const NativeScroll::Frame* WordScroll(const CWord& word)
{
    return word.m_scrollGroup && activeScroll && word.m_scrollGroup <= activeScroll->size() ?
        &(*activeScroll)[word.m_scrollGroup - 1] : nullptr;
}

static int ScrollOffset(const CWord& word)
{
    const auto* scroll = WordScroll(word);
    return scroll ? scroll->offset : 0;
}

CRect CWord::RubyClip(const CRect& clip, int x, int y) const
{
    CRect result = clip;
    if (const auto* scroll = WordScroll(*this))
        if (scroll->hidden) result.SetRectEmpty();
        else if (scroll->clipped)
        {
            result.top = (std::max)(result.top, LONG(scroll->top));
            result.bottom = (std::min)(result.bottom, LONG(scroll->bottom));
        }
    if (m_layoutPlacement)
    {
        const auto& pose = *m_layoutPlacement;
        if (m_verticalWord)
        {
            if (pose.clipStart != INT_MIN) result.top = (std::max)(result.top, LONG((y + pose.clipStart + 4) >> 3));
            if (pose.clipEnd != INT_MAX) result.bottom = (std::min)(result.bottom, LONG((y + pose.clipEnd + 4) >> 3));
        }
        else
        {
            if (pose.clipStart != INT_MIN) result.left = (std::max)(result.left, LONG((x + pose.clipStart + 4) >> 3));
            if (pose.clipEnd != INT_MAX) result.right = (std::min)(result.right, LONG((x + pose.clipEnd + 4) >> 3));
        }
    }
    return result;
}

void CWord::RotateLayoutOutline()
{
    const auto& pose = *m_layoutPlacement;
    const double sx = m_style.fontScaleX / 100;
    const double sy = m_style.fontScaleY / 100;
    if (!sx || !sy) return;
    for (size_t i = 0; i < mPathPoints; ++i)
    {
        auto& p = mpPathPoints[i];
        const double x = p.x * sx - pose.center;
        const double y = p.y * sy - pose.baseline;
        p.x = LONG(std::lround((x * pose.cosine - y * pose.sine) / sx));
        p.y = LONG(std::lround((x * pose.sine + y * pose.cosine) / sy));
    }
}

void CWord::ResetProjectedPath()
{
    m_projectedPath = m_fDrawn = false;
    if (m_pOpaqueBox) m_pOpaqueBox->ResetProjectedPath();
    m_undecoratedGlyphs.reset();
}

bool CWord::PrepareProjectedPath(const RenderGeometry::Perspective& projection, CPoint relativeOrigin,
    CPoint position, int64_t& areaBudget)
{
    if (m_fLineBreak || m_fWhiteSpaceChar) return true;
    ResetProjectedPath();
    if (!m_rawPathReady && !CreatePath()) return false;
    m_rawPathReady = false;
    const bool layoutWarped = WarpBeforeLayout();
    if (m_layoutPlacement && m_layoutPlacement->rotate) RotateLayoutOutline();
    Transform(CPoint(relativeOrigin.x * 8, relativeOrigin.y * 8), layoutWarped);
    using namespace RenderGeometry;
    const Point offset{position.x * 8., position.y * 8.};
    std::vector<POINT> points;
    std::vector<BYTE> types;
    points.reserve(mPathPoints);
    types.reserve(mPathPoints);
    LONG left = LONG_MAX, right = LONG_MIN, top = LONG_MAX, bottom = LONG_MIN;
    const auto append = [&](Point projected, BYTE type) {
        if (points.size() >= 65536) return false;
        const POINT p{LONG(std::lround(projected.x - offset.x)), LONG(std::lround(projected.y - offset.y))};
        left = (std::min)(left, p.x);
        right = (std::max)(right, p.x);
        top = (std::min)(top, p.y);
        bottom = (std::max)(bottom, p.y);
        points.push_back(p);
        types.push_back(type);
        return true;
    };
    const auto source = [&](size_t i) {
        return Point{double(mpPathPoints[i].x), double(mpPathPoints[i].y)} + offset;
    };
    const auto distance = [](Point p, Point a, Point b) {
        const auto chord = b - a;
        const auto lengthSquared = Dot(chord, chord);
        const double t = lengthSquared > 0 ?
            (std::max)(0., (std::min)(1., Dot(p - a, chord) / lengthSquared)) : 0.;
        return Length(p - (a + chord * t));
    };
    const auto cubic = [&](auto&& self, Point a, Point b, Point c, Point d, int depth) -> bool {
        Point pa, pb, pc, pd;
        if (!projection.Map(a, pa) || !projection.Map(b, pb) || !projection.Map(c, pc) || !projection.Map(d, pd))
            return false;
        if (distance(pb, pa, pd) <= 2 && distance(pc, pa, pd) <= 2)
            return append(pd, PT_LINETO);
        if (depth == 14) return false;
        const auto ab = (a+b)*.5, bc = (b+c)*.5, cd = (c+d)*.5;
        const auto l = (ab+bc)*.5, r = (bc+cd)*.5, mid = (l+r)*.5;
        return self(self, a, ab, l, mid, depth+1) && self(self, mid, r, cd, d, depth+1);
    };
    for (size_t i = 0; i < mPathPoints; ++i)
    {
        const auto type = mpPathTypes[i] & ~PT_CLOSEFIGURE;
        if (!projection.Affine() && type == PT_BEZIERTO && i && i + 2 < mPathPoints)
        {
            if (!cubic(cubic, source(i - 1), source(i), source(i + 1), source(i + 2), 0)) return false;
            types.back() |= mpPathTypes[i + 2] & PT_CLOSEFIGURE;
            i += 2;
        }
        else if (!projection.Affine() && (type == PT_BSPLINETO || type == PT_BSPLINEPATCHTO))
        {
            const size_t lookback = type == PT_BSPLINETO ? 1 : 3;
            if (i < lookback || i - lookback + 3 >= mPathPoints) return false;
            const auto start = i - lookback;
            const auto a = source(start), b = source(start + 1), c = source(start + 2), d = source(start + 3);
            const auto first = (a + b*4 + c)*(1./6), last = (b + c*4 + d)*(1./6);
            if (type == PT_BSPLINETO)
            {
                Point projected;
                if (!projection.Map(first, projected) || !append(projected, PT_MOVETO)) return false;
                i += 2;
            }
            if (!cubic(cubic, first, (b*2+c)*(1./3), (b+c*2)*(1./3), last, 0)) return false;
        }
        else
        {
            Point projected;
            if (!projection.Map(source(i), projected) || !append(projected, mpPathTypes[i])) return false;
        }
    }
    if (points.empty()) return true;
    const int64_t rasterWidth = ((int64_t(right) - left) >> 6) + 16;
    const int64_t rasterHeight = ((int64_t(bottom) - top) >> 6) + 16;
    areaBudget -= rasterWidth * rasterHeight;
    if (areaBudget < 0 || rasterWidth > 16384 || rasterHeight > 16384) return false;
    m_projectedPath = CopyPath(points.data(), types.data(), points.size());
    if (!m_projectedPath) return false;
    if (m_style.borderStyle == 1 && (!CreateOpaqueBox() ||
            !m_pOpaqueBox->PrepareProjectedPath(projection, relativeOrigin, position, areaBudget)))
        return false;
    if (NeedsDecorationMask())
    {
        m_undecoratedGlyphs = CreateUndecoratedWord();
        if (m_undecoratedGlyphs &&
            !m_undecoratedGlyphs->PrepareProjectedPath(projection, relativeOrigin, position, areaBudget))
            return false;
    }
    return true;
}

bool CWord::CreateNativeOutline()
{
    const auto& style = *m_style.nativeOutline;
    auto masks = std::make_unique<NativeOutlineMasks>();
    std::vector<OutlineTarget> targets;
    // Keep the additional masks bounded even for pathological tag values.
    constexpr double maxRadius = 2048; // subpixels
    double rx = 0, ry = 0;
    int previousX = 0, previousY = 0;
    auto add = [&](double x, double y, const KfxPaint::OutlineLayer* layer) {
        rx = (std::min)(maxRadius, rx + x);
        ry = (std::min)(maxRadius, ry + y);
        const int roundedX = int(rx + 0.5);
        const int roundedY = int(ry + 0.5);
        if (roundedX == previousX && roundedY == previousY)
            return;
        previousX = roundedX;
        previousY = roundedY;
        auto mask = std::make_unique<Rasterizer>();
        std::shared_ptr<const KfxPaint::Sources> paint;
        const auto* face = m_style.mod_grad.paint.get();
        const auto needsContour = [](const KfxPaint::Source& source) { return source && source->needsContour; };
        const bool contour = layer && (needsContour(layer->waitingPaint) || needsContour(layer->paint[0]) || needsContour(layer->paint[1]));
        const bool baseContour = (!layer || !layer->number) && face &&
            (needsContour(face->parts[4]) || needsContour(face->parts[5]));
        targets.push_back({roundedX, roundedY, mask.get(), contour || baseContour});
        if (layer && layer->number && (layer->paint[0] || layer->paint[1] || (face && face->dots)))
        {
            auto parts = std::make_shared<KfxPaint::Sources>();
            parts->parts[4] = layer->paint[0];
            parts->parts[5] = layer->paint[1];
            if (face)
            {
                parts->dots = face->dots;
                parts->dotTarget = int(layer->number + 2);
            }
            paint = std::move(parts);
        }
        masks->rings.push_back({layer, std::move(mask), std::move(paint)});
    };
    const auto* first = !style.layers.empty() && style.layers.front().number == 0 ? &style.layers.front() : nullptr;
    add(m_style.outlineWidthX, m_style.outlineWidthY, first);
    for (const auto& layer : style.layers)
        if (layer.number)
            add(layer.x * style.scaleX * m_style.objectScale / 100,
                layer.y * style.scaleY * m_style.objectScale / 100, &layer);
    if (targets.empty())
        return true;
    if (m_style.shadowDepthX != 0 || m_style.shadowDepthY != 0)
        masks->shadow = std::make_unique<Rasterizer>();
    if (!CreateOutlineRings(targets, masks->shadow.get()))
        return false;
    m_nativeMasks = std::move(masks);
    return true;
}

bool CWord::RasterizeNativeOutline(CPoint p)
{
    if (!m_nativeMasks)
        return true;
    // Prepare larger sibling domains first so a later request can reuse the
    // shared boundary inside the field already generated for the outer ring.
    for (auto it = m_nativeMasks->rings.rbegin(); it != m_nativeMasks->rings.rend(); ++it)
    {
        const auto& ring = *it;
        const auto* layer = ring.layer;
        const double blur = layer && layer->blur >= 0 ? layer->blur * m_style.objectScale / 100 : -1;
        const int edge = layer && layer->edgeBlur >= 0 ? layer->edgeBlur : m_style.fBlur;
        if (!ring.mask->Rasterize(p.x, p.y, edge,
                blur >= 0 ? blur : m_style.fGaussianBlurX, blur >= 0 ? blur : m_style.fGaussianBlurY, true))
            return false;
    }
    return !m_nativeMasks->shadow || m_nativeMasks->shadow->Rasterize(p.x, p.y, m_style.fBlur,
        m_style.fGaussianBlurX, m_style.fGaussianBlurY, true);
}

CRect CWord::DrawNativeOutline(SubPicDesc& spd, CRect& clip, BYTE* mask, int x, int y, int time, int fade,
    MOD_MOVEVC& vectorClip)
{
    CRect bounds(0, 0, 0, 0);
    if (!m_nativeMasks)
        return bounds;
    // Each mask contains only its own ring. Traverse exterior to interior,
    // which also defines compositing order where independent blurs overlap.
    for (auto r = m_nativeMasks->rings.rbegin(); r != m_nativeMasks->rings.rend(); ++r)
    {
        const auto* layer = r->layer;
        const DWORD rgb = layer && layer->color >= 0 ? DWORD(layer->color) : revcolor(m_style.colors[2]);
        const int alpha = layer && layer->inverseAlpha >= 0 ? layer->inverseAlpha : m_style.alpha[2];
        const DWORD opacity = MulDiv(255 - alpha, 255 - fade, 255);
        MOD_GRADIENT extra;
        extra.paint = r->paint;
        extra.positionedOpacity = m_style.mod_grad.positionedOpacity;
        extra.paintOffsetY = m_style.mod_grad.paintOffsetY;
        extra.paintGroup = m_style.mod_grad.paintGroup;
        extra.fadalpha = fade;
        MOD_GRADIENT& paint = layer && layer->number ? extra : m_style.mod_grad;
        const auto draw = [&](CRect region, DWORD color, MOD_GRADIENT& shading) {
            if (region.IsRectEmpty()) return;
            const DWORD colors[4] = {color | (opacity << 24), DWORD(-1), 0, 0};
            bounds |= r->mask->Draw(spd, region, mask, x, y, colors, true, false, 2,
                shading, vectorClip, m_style.mod_blendMode);
        };
        const bool waiting = layer && (layer->waitingColor >= 0 || layer->waitingPaint) && m_ktype != 2 && m_ktype != 3 &&
            time < (m_ktype == 1 ? m_kend : m_kstart);
        if (!waiting)
        {
            draw(clip, rgb, paint);
            continue;
        }
        CRect active(clip), inactive(clip);
        if (m_ktype == 1 && m_kstart < time)
        {
            const double progress = double(time - m_kstart) / (m_kend - m_kstart);
            const double angle = std::remainder(m_style.fontAngleZ, 360.0);
            const bool reversed = std::abs(angle) > 90;
            const int edge = (x + int((reversed ? 1 - progress : progress) * m_width)) >> 3;
            if (m_verticalWord)
            {
                const LONG verticalEdge = VerticalPaintSplit(y, progress);
                active.bottom = (std::min)(verticalEdge, active.bottom);
                inactive.top = (std::max)(verticalEdge, inactive.top);
            }
            else if (reversed)
            {
                active.left = (std::max)(LONG(edge), active.left);
                inactive.right = (std::min)(LONG(edge), inactive.right);
            }
            else
            {
                active.right = (std::min)(LONG(edge), active.right);
                inactive.left = (std::max)(LONG(edge), inactive.left);
            }
            draw(active, rgb, paint);
        }
        auto waitingPaint = paint;
        auto parts = paint.paint ? std::make_shared<KfxPaint::Sources>(*paint.paint) :
            std::make_shared<KfxPaint::Sources>();
        parts->parts[4] = layer->waitingPaint;
        parts->dots.reset();
        waitingPaint.paint = std::move(parts);
        waitingPaint.legacyParts &= ~(1u << 4);
        draw(inactive, layer->waitingColor >= 0 ? DWORD(layer->waitingColor) : rgb, waitingPaint);
    }
    return bounds;
}

CRect CWord::DrawNativeShadow(SubPicDesc& spd, CRect& clip, BYTE* mask, int x, int y, DWORD* colors,
    MOD_MOVEVC& vectorClip)
{
    auto* rasterizer = m_nativeMasks && m_nativeMasks->shadow ? m_nativeMasks->shadow.get() : this;
    return rasterizer->Draw(spd, clip, mask, x, y, colors, true, false, 3, m_style.mod_grad,
        vectorClip, m_style.mod_blendMode);
}

bool CWord::RasterizeDecorations(CPoint p, CPoint org)
{
    if (!m_undecoratedGlyphs)
        return true;
#ifdef _LUA
    m_undecoratedGlyphs->Paint(p, org, m_layer);
#else
    m_undecoratedGlyphs->Paint(p, org);
#endif
    if (!m_decorationMask)
    {
        auto mask = std::make_unique<Rasterizer>();
        if (!mask->CreateDecorationMask(*this, *m_undecoratedGlyphs))
        {
            m_undecoratedGlyphs.reset();
            return true;
        }
        m_decorationMask = std::move(mask);
    }
    return m_decorationMask->Rasterize(p.x, p.y, m_style.fBlur, m_style.fGaussianBlurX, m_style.fGaussianBlurY);
}

bool CWord::NeedsDecorationMask() const
{
    return (m_style.fUnderline || m_style.fStrikeOut) &&
        ((m_style.decoration && m_style.decoration->Active()) ||
            (m_style.mod_grad.paint && m_style.mod_grad.paint->dots));
}

CRect CWord::DrawBodyPaint(SubPicDesc& spd, CRect& clip, BYTE* mask, int x, int y, const DWORD* colors,
    MOD_MOVEVC& vectorClip, bool reverse, int channel, const KfxPaint::PaintBoundary* boundary)
{
    auto& style = m_style.mod_grad;
    if (!m_decorationMask)
        return Draw(spd, clip, mask, x, y, colors, true, false, channel, style, vectorClip, m_style.mod_blendMode,
            reverse, true, boundary);

    auto bounds = m_undecoratedGlyphs->Draw(spd, clip, mask, x, y, colors, true, false, channel,
        style, vectorClip, m_style.mod_blendMode, reverse, true, boundary);
    const KfxPaint::DecorationPaint plain;
    const auto& deco = m_style.decoration ? *m_style.decoration : plain;
    auto gradient = style;
    auto sources = style.paint ? std::make_shared<KfxPaint::Sources>(*style.paint) :
        std::make_shared<KfxPaint::Sources>();
    sources->dots.reset();
    DWORD palette[4];
    std::copy_n(colors, 4, palette);
    for (int i = 0; i < 2; ++i)
    {
        for (int component = 0; component < 2; ++component)
        {
            const int part = 2 * i + component;
            if (deco.paint[component] || (component ? deco.inverseAlpha : deco.color) >= 0)
            {
                sources->parts[part] = deco.paint[component];
                gradient.legacyParts &= ~(1u << part);
            }
        }
        if (deco.color >= 0)
            palette[2 * i] = (palette[2 * i] & 0xff000000u) | DWORD(deco.color);
        if (deco.inverseAlpha >= 0)
        {
            const DWORD opacity = MulDiv(255 - deco.inverseAlpha, 255 - style.fadalpha, 255);
            palette[2 * i] = (palette[2 * i] & 0xffffffu) | (opacity << 24);
        }
    }
    gradient.paint = std::move(sources);
    bounds |= m_decorationMask->Draw(spd, clip, mask, x, y, palette, true, false, channel,
        gradient, vectorClip, m_style.mod_blendMode, reverse, true, boundary);
    return bounds;
}
#endif

CWord::CWord(STSStyle& style, CStringW str, int ktype, int kstart, int kend, double scalex, double scaley)
    : m_style(style), m_str(str)
    , m_width(0), m_ascent(0), m_descent(0)
    , m_ktype(ktype), m_kstart(kstart), m_kend(kend)
    , m_scalex(scalex), m_scaley(scaley)
    , m_fDrawn(false), m_p(INT_MAX, INT_MAX)
    , m_fLineBreak(false), m_fWhiteSpaceChar(false)
    , m_pOpaqueBox(NULL), isOpaqueBox(false)
{
    if(str.IsEmpty())
    {
        m_fWhiteSpaceChar = m_fLineBreak = true;
    }
}

void CWord::MeasureSelectedFont()
{
    TEXTMETRIC metrics{};
    GetTextMetrics(g_hDC, &metrics);
    m_ascent = int(m_style.fontScaleY / 100 * ((metrics.tmAscent + 4) >> 3));
    m_descent = int(m_style.fontScaleY / 100 * ((metrics.tmDescent + 4) >> 3));
}

CWord::CWord(CWord& word)
    : CWord(word.m_style, word.m_str, word.m_ktype, word.m_kstart, word.m_kend, word.m_scalex, word.m_scaley)
{
    m_width = word.m_width;
    m_ascent = word.m_ascent;
    m_descent = word.m_descent;
    m_logicalLine = word.m_logicalLine;
    m_fLineBreak = word.m_fLineBreak;
    m_fWhiteSpaceChar = word.m_fWhiteSpaceChar;
    isOpaqueBox = word.isOpaqueBox;
#ifdef _VSMOD
    if (word.m_distortionDomain)
        m_distortionDomain = std::make_unique<CRect>(*word.m_distortionDomain);
    if (word.m_layoutPlacement)
        m_layoutPlacement = std::make_unique<LayoutPlacement>(*word.m_layoutPlacement);
    m_wrapAfter = word.m_wrapAfter;
    m_verticalWord = word.m_verticalWord;
    m_verticalStopGroup = word.m_verticalStopGroup;
    m_isRubyReading = word.m_isRubyReading;
    m_boxContourSplit = word.m_boxContourSplit;
    m_rubyGroup = word.m_rubyGroup;
    m_scrollGroup = word.m_scrollGroup;
    m_chatReceipt = word.m_chatReceipt;
    m_columnCell = word.m_columnCell;
#endif
}

CWord::~CWord()
{
    if(m_pOpaqueBox) delete m_pOpaqueBox;
}

bool CWord::Append(CWord* w)
{
#ifdef _VSMOD
    if (m_columnCell != w->m_columnCell || m_scrollGroup != w->m_scrollGroup) return false;
#endif
    if(!(m_style == w->m_style)
       || m_fLineBreak || w->m_fLineBreak
       || w->m_kstart != w->m_kend || m_ktype != w->m_ktype) return(false);

    m_fWhiteSpaceChar = m_fWhiteSpaceChar && w->m_fWhiteSpaceChar;
    m_str += w->m_str;
    m_width += w->m_width;

    m_fDrawn = false;
    m_p = CPoint(INT_MAX, INT_MAX);

    return(true);
}

#if defined (_VSMOD) && defined(_LUA)
void CWord::Paint(CPoint p, CPoint org, int Layer)
#else
void CWord::Paint(CPoint p, CPoint org)
#endif
{
#if defined (_VSMOD) && defined(_LUA)
    m_layer = Layer;
#endif
    if(!m_str) return;

    if(!m_fDrawn)
    {
#ifdef _VSMOD
        const bool projected = m_projectedPath;
        m_projectedPath = false;
        if (!projected)
        {
#endif
#ifdef _VSMOD
        if (!m_rawPathReady && !CreatePath()) return;
        m_rawPathReady = false;
#else
        if(!CreatePath()) return;
#endif

        bool layoutWarped = false;
#ifdef _VSMOD
        layoutWarped = WarpBeforeLayout();
        if (m_layoutPlacement && m_layoutPlacement->rotate)
            RotateLayoutOutline();
#endif
        CPoint morg = CPoint((org.x - p.x) * 8, (org.y - p.y) * 8);
#if defined (_VSMOD) && defined(_LUA)
        if(m_style.LuaBeforeTransformHandler.GetLength() > 0) CustomTransform(morg, m_style.LuaBeforeTransformHandler, Layer);
        if(m_style.LuaCustomTransformHandler.GetLength() > 0)
            CustomTransform(morg, m_style.LuaCustomTransformHandler, Layer);
        else
            Transform(morg, layoutWarped);
        if(m_style.LuaAfterTransformHandler.GetLength() > 0) CustomTransform(morg, m_style.LuaAfterTransformHandler, Layer);
#else
        Transform(CPoint((org.x - p.x) * 8, (org.y - p.y) * 8), layoutWarped);
#endif
#ifdef _VSMOD
        }
#endif

#ifdef _VSMOD
        const bool nativeOutline = HasNativeOutline();
        const bool plainOutline = activeTextGeometry && !nativeOutline && m_style.borderStyle == 0;
        const auto* face = m_style.mod_grad.paint.get();
        const auto usesContour = [face](int part) { return face && face->parts[part] && face->parts[part]->needsContour; };
        UsePrimaryContour(!nativeOutline && m_style.borderStyle != 1 && (usesContour(4) || usesContour(5)));
        if (m_boxContourSplit) PrepareBoxContour(m_boxContourSplit);
        if (plainOutline)
        {
            const bool border = m_style.outlineWidthX + m_style.outlineWidthY > 0;
            const int rx = border ? (std::max)(0, int(m_style.outlineWidthX + 0.5)) : 0;
            const int ry = border ? (std::max)(0, int(m_style.outlineWidthY + 0.5)) : 0;
            if (!PrepareOutline(activeTextGeometry->outlines, rx, ry)) return;
        }
        else if(!ScanConvert(m_style.borderStyle == 3)) return;
#else
        if(!ScanConvert()) return;
#endif

#ifdef _VSMOD
        m_nativeMasks.reset();
        m_decorationMask.reset();
        if (!projected)
        {
            m_undecoratedGlyphs.reset();
            if (NeedsDecorationMask())
                m_undecoratedGlyphs = CreateUndecoratedWord();
        }
        if (nativeOutline)
        {
            if (!CreateNativeOutline()) return;
        }
        else if (!plainOutline)
#endif
        if(m_style.borderStyle != 1 && (m_style.outlineWidthX + m_style.outlineWidthY > 0))
        {
            if(!CreateWidenedRegion((int)(m_style.outlineWidthX + 0.5), (int)(m_style.outlineWidthY + 0.5))) return;
        }
        else if(m_style.borderStyle == 1)
        {
            if(!CreateOpaqueBox()) return;
        }

        if(!Rasterize(p.x & 7, p.y & 7, m_style.fBlur, m_style.fGaussianBlurX, m_style.fGaussianBlurY)) return;
#ifdef _VSMOD
        if (!RasterizeNativeOutline(p) || !RasterizeDecorations(p, org)) return;
#endif
        m_fDrawn = true;
    }
    else if((m_p.x & 7) != (p.x & 7) || (m_p.y & 7) != (p.y & 7))
    {
        Rasterize(p.x & 7, p.y & 7, m_style.fBlur, m_style.fGaussianBlurX, m_style.fGaussianBlurY);
#ifdef _VSMOD
        if (!RasterizeNativeOutline(p) || !RasterizeDecorations(p, org)) return;
#endif
    }

    m_p = p;

    if(m_pOpaqueBox)
#if defined (_VSMOD) && defined(_LUA)
        m_pOpaqueBox->Paint(p, org, 5);
#else
        m_pOpaqueBox->Paint(p, org);
#endif
}

#ifdef _VSMOD
#include <emmintrin.h>

#ifdef _LUA
void CWord::CustomTransform(CPoint org, CString F, int Layer)
{
    PROFILE_RENDER_STAGE(Transform);
    CStringA Func(F);
    // Calculate size:
    int minx = INT_MAX, miny = INT_MAX, maxx = -INT_MAX, maxy = -INT_MAX;

    for(int i = 0; i < mPathPoints; i++)
    {
        if(minx > mpPathPoints[i].x) minx = mpPathPoints[i].x;
        if(miny > mpPathPoints[i].y) miny = mpPathPoints[i].y;
        if(maxx < mpPathPoints[i].x) maxx = mpPathPoints[i].x;
        if(maxy < mpPathPoints[i].y) maxy = mpPathPoints[i].y;
    }

    int xsz = max(maxx - minx, 0);
    int ysz = max(maxy - miny, 0);

    for(ptrdiff_t i = 0; i < mPathPoints; i++)
    {
        double x, y, z, xx, yy, zz;

        x = mpPathPoints[i].x;
        y = mpPathPoints[i].y;

        // Find function =D
        lua_getglobal(L, Func);

        // Create line table
        lua_newtable(L);

        // 1 - text, 3 - outline, 4 - shadow, 5 - opaque box, 6 - clip
        LuaAddNumberField(L, "layer", Layer);
        // ID
        LuaAddNumberField(L, "id", m_entry);

        // Geometry
        LuaAddNumberField(L, "minx", minx);
        LuaAddNumberField(L, "maxx", maxx);
        LuaAddNumberField(L, "miny", miny);
        LuaAddNumberField(L, "maxy", maxy);

        // Style
        LuaAddNumberField(L, "frx", m_style.fontAngleX);
        LuaAddNumberField(L, "fry", m_style.fontAngleY);
        LuaAddNumberField(L, "frz", m_style.fontAngleZ);

        LuaAddNumberField(L, "fscx", m_style.fontScaleX);
        LuaAddNumberField(L, "fscy", m_style.fontScaleY);

        LuaAddNumberField(L, "fax", m_style.fontShiftX);
        LuaAddNumberField(L, "fay", m_style.fontShiftY);

        // Size
        lua_newtable(L);
        LuaAddNumberField(L, "w", xsz);
        LuaAddNumberField(L, "h", ysz);
        lua_setfield(L, -2, "size");

        // Pos
        lua_newtable(L);
        LuaAddNumberField(L, "x", x);
        LuaAddNumberField(L, "y", y);
        LuaAddNumberField(L, "z", m_style.mod_z);
        lua_setfield(L, -2, "pos");

        // Org table
        lua_newtable(L);
        LuaAddNumberField(L, "x", org.x);
        LuaAddNumberField(L, "y", org.y);
        lua_setfield(L, -2, "org");

        // User table
        {
            CStringA index;
            index.Format("sub_%d", m_entry);
            lua_getglobal(L, index);
            if(lua_istable(L, -1))
                lua_setfield(L, -2, "user");
            else
                lua_pop(L, 1);
        }

        if (lua_pcall(L, 1, 1, 0) != 0)
        {
	        // error
	        CString ErrorText = L"Error: ";
	        CString LuaErrorText(lua_tostring(L, -1));
            lua_pop(L, 1);
	        LuaError(ErrorText + LuaErrorText);
        }
        else
        {
	        // Retrieve result
	        if (!lua_istable(L, -1))
		        LuaError(L"Line function must return a table");
	        else
	        {
                if(LuaIsNumber(L, L"x")) mpPathPoints[i].x = LuaGetFloat(L, L"x");
                if(LuaIsNumber(L, L"y")) mpPathPoints[i].y = LuaGetFloat(L, L"y");
	        }
            lua_pop(L, 1);
        }
    }
}
#endif
#endif

void CWord::Transform(CPoint org, bool layoutWarped)
{
    PROFILE_RENDER_STAGE(Transform);
    double scalex = isOpaqueBox ? 1 : m_style.fontScaleX / 100;
    double scaley = isOpaqueBox ? 1 : m_style.fontScaleY / 100;
    const double xzoomf = m_scalex * 20000.0;
    const double yzoomf = m_scaley * 20000.0;

    double caz = cos((3.1415 / 180) * m_style.fontAngleZ);
    double saz = sin((3.1415 / 180) * m_style.fontAngleZ);
    double cax = cos((3.1415 / 180) * m_style.fontAngleX);
    double sax = sin((3.1415 / 180) * m_style.fontAngleX);
    double cay = cos((3.1415 / 180) * m_style.fontAngleY);
    double say = sin((3.1415 / 180) * m_style.fontAngleY);

#ifdef _VSMOD
    double xrnd = m_style.mod_rand.X * 100;
    double yrnd = m_style.mod_rand.Y * 100;
    double zrnd = m_style.mod_rand.Z * 100;

    bool ortho = m_style.mod_ortho;

    srand(m_style.mod_rand.Seed);
    // CPUID from VDub
    bool fSSE2 = !!(g_cpuid.m_flags & CCpuID::sse2);

    // SSE code
    // speed up ~1.5-1.7x
    if(fSSE2)
    {
        __m128 __xshift = _mm_set_ps1(m_style.fontShiftX);
        __m128 __yshift = _mm_set_ps1(m_style.fontShiftY);

        __m128 __xorg = _mm_set_ps1(org.x);
        __m128 __yorg = _mm_set_ps1(org.y);

        __m128 __xscale = _mm_set_ps1(scalex);
        __m128 __yscale = _mm_set_ps1(scaley);
        const __m128 __xzoomf = _mm_set_ps1((float)(m_scalex * 20000.0));
        const __m128 __yzoomf = _mm_set_ps1((float)(m_scaley * 20000.0));
        const __m128 __1000 = _mm_set_ps1(1000.0f);

        __m128 __xsz = _mm_setzero_ps();
        __m128 __ysz = _mm_setzero_ps();

        __m128 __dst1x, __dst1y, __dst213x, __dst213y, __dst3x, __dst3y;

        __m128 __miny;
        __m128 __minx = _mm_set_ps(INT_MAX, INT_MAX, 0, 0);
        __m128 __max = _mm_set_ps(-INT_MAX, -INT_MAX, 1, 1);

        bool is_dist = m_style.mod_distort.enabled && !layoutWarped;
        const bool additionalPin = m_style.mod_distort.x0 != 0 || m_style.mod_distort.y0 != 0;
        const __m128 zeroPinX = _mm_set_ps1(float(m_style.mod_distort.x0));
        const __m128 zeroPinY = _mm_set_ps1(float(m_style.mod_distort.y0));
        if(is_dist)
        {
            if (m_distortionDomain)
            {
                const auto& plane = *m_distortionDomain;
                __minx = _mm_set_ps(float(plane.left), float(plane.top), 0, 0);
                __max = _mm_set_ps(float(plane.right), float(plane.bottom), 0, 0);
            }
            else
                for(int i = 0; i < mPathPoints; i++)
                {
                    const auto point = _mm_set_ps(float(mpPathPoints[i].x), float(mpPathPoints[i].y), 0, 0);
                    __minx = _mm_min_ps(__minx, point);
                    __max = _mm_max_ps(__max, point);
                }

            __m128 __zero = _mm_setzero_ps();
            __max = _mm_sub_ps(__max, __minx); // xsz, ysz, 1, 1
            __max = _mm_max_ps(__max, __zero);

            __xsz = _mm_shuffle_ps(__max, __max, _MM_SHUFFLE(3,3,3,3));
            __ysz = _mm_shuffle_ps(__max, __max, _MM_SHUFFLE(2,2,2,2));
            if (m_style.mod_distort.extended && (_mm_cvtss_f32(__xsz) == 0 || _mm_cvtss_f32(__ysz) == 0))
                is_dist = false;

            __miny = _mm_shuffle_ps(__minx, __minx, _MM_SHUFFLE(2,2,2,2));
            __minx = _mm_shuffle_ps(__minx, __minx, _MM_SHUFFLE(3,3,3,3));

            __dst1x = _mm_set_ps1(m_style.mod_distort.pointsx[0]);
            __dst1y = _mm_set_ps1(m_style.mod_distort.pointsy[0]);
            __dst3x = _mm_set_ps1(m_style.mod_distort.pointsx[2]);
            __dst3y = _mm_set_ps1(m_style.mod_distort.pointsy[2]);
            __dst213x = _mm_set_ps1(m_style.mod_distort.pointsx[1]); // 2 - 1 - 3
            __dst213x = _mm_sub_ps(__dst213x, __dst1x);
            __dst213x = _mm_sub_ps(__dst213x, __dst3x);

            __dst213y = _mm_set_ps1(m_style.mod_distort.pointsy[1]);
            __dst213y = _mm_sub_ps(__dst213y, __dst1y);
            __dst213y = _mm_sub_ps(__dst213y, __dst3y); 
        }

        __m128 __caz = _mm_set_ps1(caz);
        __m128 __saz = _mm_set_ps1(saz);
        __m128 __cax = _mm_set_ps1(cax);
        __m128 __sax = _mm_set_ps1(sax);
        __m128 __cay = _mm_set_ps1(cay);
        __m128 __say = _mm_set_ps1(say);

        // this can be paralleled for openmp
        int mPathPointsD4 = mPathPoints / 4;
        int mPathPointsM4 = mPathPoints % 4;

        for(ptrdiff_t i = 0; i < mPathPointsD4 + 1; i++)
        {
            __m128 __pointx, __pointy;
            // we cann't use load .-.
            if(i == mPathPointsD4) // last cycle
            {
                switch(mPathPointsM4)
                {
                case 0: continue;
                case 1:
                    __pointx = _mm_set_ps(mpPathPoints[4 * i + 0].x, 0, 0, 0);
                    __pointy = _mm_set_ps(mpPathPoints[4 * i + 0].y, 0, 0, 0);
                    break;
                case 2:
                    __pointx = _mm_set_ps(mpPathPoints[4 * i + 0].x, mpPathPoints[4 * i + 1].x, 0, 0);
                    __pointy = _mm_set_ps(mpPathPoints[4 * i + 0].y, mpPathPoints[4 * i + 1].y, 0, 0);
                    break;
                case 3:
                    __pointx = _mm_set_ps(mpPathPoints[4 * i + 0].x, mpPathPoints[4 * i + 1].x, mpPathPoints[4 * i + 2].x, 0);
                    __pointy = _mm_set_ps(mpPathPoints[4 * i + 0].y, mpPathPoints[4 * i + 1].y, mpPathPoints[4 * i + 2].y, 0);
                    break;
                }
            }
            else
            {
                // 
                __pointx = _mm_set_ps(mpPathPoints[4 * i + 0].x, mpPathPoints[4 * i + 1].x, mpPathPoints[4 * i + 2].x, mpPathPoints[4 * i + 3].x);
                __pointy = _mm_set_ps(mpPathPoints[4 * i + 0].y, mpPathPoints[4 * i + 1].y, mpPathPoints[4 * i + 2].y, mpPathPoints[4 * i + 3].y);
            }
            __m128 __pointz = _mm_set_ps1(m_style.mod_z);

            // distort
            if(is_dist)
            {
                //P = P0 + (P1 - P0)u + (P3 - P0)v + (P0 + P2 - P1 - P3)uv
                __m128 __u = _mm_sub_ps(__pointx, __minx);
                __m128 __v = _mm_sub_ps(__pointy, __miny);
                __m128 __1_xsz = _mm_rcp_ps(__xsz);
                __m128 __1_ysz = _mm_rcp_ps(__ysz);
                __u = _mm_mul_ps(__u, __1_xsz);
                __v = _mm_mul_ps(__v, __1_ysz);
                __m128 zeroWeight = _mm_setzero_ps();
                if (additionalPin)
                {
                    const auto one = _mm_set_ps1(1);
                    zeroWeight = _mm_mul_ps(_mm_sub_ps(one, __u), _mm_sub_ps(one, __v));
                }

                // x
                __pointx = _mm_mul_ps(__dst213x, __u);
                __pointx = _mm_mul_ps(__pointx, __v);

                __m128 __tmpx = _mm_mul_ps(__dst3x, __v);
                __pointx = _mm_add_ps(__pointx, __tmpx);
                __tmpx = _mm_mul_ps(__dst1x, __u);
                __pointx = _mm_add_ps(__pointx, __tmpx);
                if (additionalPin) __pointx = _mm_add_ps(__pointx, _mm_mul_ps(zeroPinX, zeroWeight));

                __pointx = _mm_mul_ps(__pointx, __xsz);
                __pointx = _mm_add_ps(__pointx, __minx);

                // y
                __pointy = _mm_mul_ps(__dst213y, __u);
                __pointy = _mm_mul_ps(__pointy, __v);

                __m128 __tmpy = _mm_mul_ps(__dst3y, __v);
                __pointy = _mm_add_ps(__pointy, __tmpy);
                if (additionalPin) __pointy = _mm_add_ps(__pointy, _mm_mul_ps(zeroPinY, zeroWeight));
                __tmpy = _mm_mul_ps(__dst1y, __u);
                __pointy = _mm_add_ps(__pointy, __tmpy);

                __pointy = _mm_mul_ps(__pointy, __ysz);
                __pointy = _mm_add_ps(__pointy, __miny);
            }

            // randomize
            if(xrnd!=0 || yrnd!=0 || zrnd!=0)
            {
                __declspec(align(16)) float rx[4], ry[4], rz[4]; 
                for(int k=0;k<4;k++)
                {
                    rx[k] = xrnd > 0 ? (xrnd - rand() % (int)(xrnd * 2 + 1)) : 0;
                    ry[k] = yrnd > 0 ? (yrnd - rand() % (int)(yrnd * 2 + 1)) : 0;
                    rz[k] = zrnd > 0 ? (zrnd - rand() % (int)(zrnd * 2 + 1)) : 0;
                }
                __m128 __001 = _mm_set_ps1(0.01f);

                if(xrnd!=0)
                {
                    __m128 __rx = _mm_load_ps(rx);
                    __rx = _mm_mul_ps(__rx, __001);
                    __pointx = _mm_add_ps(__pointx, __rx);
                }

                if(yrnd!=0)
                {
                    __m128 __ry = _mm_load_ps(ry);
                    __ry = _mm_mul_ps(__ry, __001);
                    __pointy = _mm_add_ps(__pointy, __ry);
                }

                if(zrnd!=0)
                {
                    __m128 __rz = _mm_load_ps(rz);
                    __rz = _mm_mul_ps(__rz, __001);
                    __pointz = _mm_add_ps(__pointz, __rz);
                }
            }

            // scale and shift
            __m128 __tmpx;
            if(m_style.fontShiftX!=0)
            {
                __tmpx = _mm_mul_ps(__xshift, __pointy);
                __tmpx = _mm_add_ps(__tmpx, __pointx);
            }
            else
            {
                __tmpx = __pointx;
            }
            __tmpx = _mm_mul_ps(__tmpx, __xscale);
            __tmpx = _mm_sub_ps(__tmpx, __xorg);

            __m128 __tmpy;
            if(m_style.fontShiftY!=0)
            {
                __tmpy = _mm_mul_ps(__yshift, __pointx);
                __tmpy = _mm_add_ps(__tmpy, __pointy);
            }
            else
            {
                __tmpy = __pointy;
            }
            __tmpy = _mm_mul_ps(__tmpy, __yscale);
            __tmpy = _mm_sub_ps(__tmpy, __yorg);

            // rotate
            __m128 __xx = _mm_mul_ps(__tmpx, __caz);
            __m128 __yy = _mm_mul_ps(__tmpy, __saz);
            __pointx = _mm_add_ps(__xx, __yy);
            __xx = _mm_mul_ps(__tmpx, __saz);
            __yy = _mm_mul_ps(__tmpy, __caz);
            __pointy = _mm_sub_ps(__yy, __xx);

            __m128 __zz = _mm_mul_ps(__pointz, __sax);
            __yy = _mm_mul_ps(__pointy, __cax);
            __tmpy = __pointy;
            __pointy = _mm_add_ps(__yy, __zz);
            __zz = _mm_mul_ps(__pointz, __cax);
            __yy = _mm_mul_ps(__tmpy, __sax);
            __pointz = _mm_sub_ps(__yy, __zz);

            __xx = _mm_mul_ps(__pointx, __cay);
            __zz = _mm_mul_ps(__pointz, __say);
            __tmpx = __pointx;
            __pointx = _mm_add_ps(__xx, __zz);
            if (ortho)
            {// vpatch v001. Orthogonal 2D projection
                __pointz = _mm_set_ps1(0);
            }
            else
            {
                __xx = _mm_mul_ps(__tmpx, __say);
                __zz = _mm_mul_ps(__pointz, __cay);
                __pointz = _mm_sub_ps(__xx, __zz);
            }

            __m128 __tmpzz = _mm_add_ps(__pointz, __xzoomf); // zz + xzoomf

            __xx = _mm_mul_ps(__pointx, __xzoomf);       // xx * xzoomf
            __pointx = _mm_div_ps(__xx, _mm_max_ps(__tmpzz, __1000)); // x = (xx * xzoomf) / std::max((zz + xzoomf), 1000.0)

            __tmpzz = _mm_add_ps(__pointz, __yzoomf);       // zz + yzoomf

            __yy = _mm_mul_ps(__pointy, __yzoomf);       // yy * yzoomf
            __pointy = _mm_div_ps(__yy, _mm_max_ps(__tmpzz, __1000)); // y = yy * yzoomf / std::max((zz + yzoomf), 1000.0);

            __pointx = _mm_add_ps(__pointx, __xorg);
            __pointy = _mm_add_ps(__pointy, __yorg);

            __m128 __05 = _mm_set_ps1(0.5);

            __pointx = _mm_add_ps(__pointx, __05);
            __pointy = _mm_add_ps(__pointy, __05);

            if(i == mPathPointsD4) // last cycle
            {
                for(int k=0;k<mPathPointsM4;k++)
                {
                    mpPathPoints[i*4+k].x = static_cast<LONG>(__pointx.m128_f32[3-k]);
                    mpPathPoints[i*4+k].y = static_cast<LONG>(__pointy.m128_f32[3-k]);
                }
            }
            else
            {
                for(int k=0;k<4;k++)
                {
                    mpPathPoints[i*4+k].x = static_cast<LONG>(__pointx.m128_f32[3-k]);
                    mpPathPoints[i*4+k].y = static_cast<LONG>(__pointy.m128_f32[3-k]);
                }
            }
        }
    }
    else
    // C-code
    {
        // patch m008. distort
        int xsz, ysz;
        double dst1x, dst1y, dst2x, dst2y, dst3x, dst3y;
        int minx = INT_MAX, miny = INT_MAX, maxx = -INT_MAX, maxy = -INT_MAX;

        bool is_dist = m_style.mod_distort.enabled && !layoutWarped;
        if(is_dist)
        {
            if (m_distortionDomain)
            {
                const auto& plane = *m_distortionDomain;
                minx = plane.left;
                miny = plane.top;
                maxx = plane.right;
                maxy = plane.bottom;
            }
            else
                for(int i = 0; i < mPathPoints; i++)
                {
                    if(minx > mpPathPoints[i].x) minx = mpPathPoints[i].x;
                    if(miny > mpPathPoints[i].y) miny = mpPathPoints[i].y;
                    if(maxx < mpPathPoints[i].x) maxx = mpPathPoints[i].x;
                    if(maxy < mpPathPoints[i].y) maxy = mpPathPoints[i].y;
                }

            xsz = max(maxx - minx, 0);
            ysz = max(maxy - miny, 0);

            dst1x = m_style.mod_distort.pointsx[0];
            dst1y = m_style.mod_distort.pointsy[0];
            dst2x = m_style.mod_distort.pointsx[1];
            dst2y = m_style.mod_distort.pointsy[1];
            dst3x = m_style.mod_distort.pointsx[2];
            dst3y = m_style.mod_distort.pointsy[2];
        }
#endif

        for(ptrdiff_t i = 0; i < mPathPoints; i++)
        {
            double x, y, z, xx, yy, zz;

            x = mpPathPoints[i].x;
            y = mpPathPoints[i].y;
#ifdef _VSMOD
            // patch m002. Z-coord
            z = m_style.mod_z;

            double u, v;
            if((is_dist) && (xsz) && (ysz))
            {
                u = (x - minx) / xsz;
                v = (y - miny) / ysz;

                x = minx + (0 + (dst1x - 0) * u + (dst3x - 0) * v + (0 + dst2x - dst1x - dst3x) * u * v) * xsz;
                y = miny + (0 + (dst1y - 0) * u + (dst3y - 0) * v + (0 + dst2y - dst1y - dst3y) * u * v) * ysz;
                if (m_style.mod_distort.x0 != 0 || m_style.mod_distort.y0 != 0)
                {
                    const double zeroWeight = (1 - u) * (1 - v);
                    x += xsz * zeroWeight * m_style.mod_distort.x0;
                    y += ysz * zeroWeight * m_style.mod_distort.y0;
                }
                //P = P0 + (P1 - P0)u + (P3 - P0)v + (P0 + P2 - P1 - P3)uv
            }

            // patch m003. random text points
            x = xrnd > 0 ? (xrnd - rand() % (int)(xrnd * 2 + 1)) / 100.0 + x : x;
            y = yrnd > 0 ? (yrnd - rand() % (int)(yrnd * 2 + 1)) / 100.0 + y : y;
            z = zrnd > 0 ? (zrnd - rand() % (int)(zrnd * 2 + 1)) / 100.0 + z : z;
#else
            z = 0;
#endif
            double _x = x;
            x = scalex * (x + m_style.fontShiftX * y) - org.x;
            y = scaley * (y + m_style.fontShiftY * _x) - org.y;

            xx = x * caz + y * saz;
            yy = -(x * saz - y * caz);
            zz = z;

            x = xx;
            y = yy * cax + zz * sax;
            z = yy * sax - zz * cax;

            xx = x * cay + z * say;
            yy = y;
            if (ortho) { // vpatch v001. Orthogonal 2D projection
                zz = 0;
            }
            else {
                zz = x * say - z * cay;
            }

            x = xx * xzoomf / max(zz + xzoomf, 1000.0);
            y = yy * yzoomf / max(zz + yzoomf, 1000.0);

            mpPathPoints[i].x = (LONG)(x + org.x + 0.5);
            mpPathPoints[i].y = (LONG)(y + org.y + 0.5);
        }
    }
}

bool CWord::CreateOpaqueBox()
{
    if(m_pOpaqueBox) return(true);

    STSStyle style = m_style;
    style.borderStyle = 0;
    style.outlineWidthX = style.outlineWidthY = 0;
    style.colors[0] = m_style.colors[2];
    style.alpha[0] = m_style.alpha[2];

    int w = (int)(m_style.outlineWidthX + 0.5);
    int h = (int)(m_style.outlineWidthY + 0.5);

    CStringW str;
    str.Format(L"m %d %d l %d %d %d %d %d %d",
               -w, -h,
               m_width + w, -h,
               m_width + w, m_ascent + m_descent + h,
               -w, m_ascent + m_descent + h);

    m_pOpaqueBox = DNew CPolygon(style, str, 0, 0, 0, 1.0 / 8, 1.0 / 8, 0);
    m_pOpaqueBox->isOpaqueBox = true;

    return(!!m_pOpaqueBox);
}

// CText

CText::CText(STSStyle& style, CStringW str, int ktype, int kstart, int kend, double scalex, double scaley)
    : CWord(style, str, ktype, kstart, kend, scalex, scaley)
{
    PROFILE_RENDER_STAGE(TextMeasure);
    if (m_str == L" ")
        m_fWhiteSpaceChar = true;

    const bool measureCharacters = m_style.fontSpacing || (long)GetVersion() < 0;
    const auto logFont = TextLogFont(m_style);
    auto* geometry = !measureCharacters && activeTextGeometry && m_str.GetLength() <= 128
        ? &activeTextGeometry->Get(logFont, m_str) : nullptr;
#ifdef _VSMOD
    const double angle = m_style.mod_fontOrient * 3.1415926 / 1800;
    const double cosOrientation = abs(cos(angle)), sinOrientation = abs(sin(angle));
#endif
    const auto applyMetrics = [&](int ascent, int descent) {
        m_ascent = int(m_style.fontScaleY / 100 * ascent);
        m_descent = int(m_style.fontScaleY / 100 * descent);
    };
    const auto measureWidth = [&](const CSize& extent) {
#ifdef _VSMOD
        return extent.cx * cosOrientation + extent.cy * sinOrientation;
#else
        return double(extent.cx);
#endif
    };
    if (geometry && geometry->measured)
    {
        PROFILE_RENDER_STAGE(TextMeasureHit);
        applyMetrics(geometry->ascent, geometry->descent);
        m_width = int(m_style.fontScaleX / 100 * int(measureWidth(geometry->extent)) + 4) >> 3;
        return;
    }

    PROFILE_RENDER_STAGE(GdiMetrics);
    CMyFont font(logFont);
    const SelectedTextFont selected(font);
    TEXTMETRIC metrics{};
    const bool hasMetrics = !!GetTextMetrics(g_hDC, &metrics);
    const int ascent = (metrics.tmAscent + 4) >> 3;
    const int descent = (metrics.tmDescent + 4) >> 3;
    applyMetrics(ascent, descent);
    if (measureCharacters)
    {
        for (LPCWSTR s = m_str; *s; ++s)
        {
            CSize extent;
            if (!GetTextExtentPoint32W(g_hDC, s, 1, &extent))
            {
                ASSERT(0);
                return;
            }
#ifdef _VSMOD
            m_width += int(measureWidth(extent) + m_style.fontSpacing);
#else
            m_width += extent.cx + int(m_style.fontSpacing);
#endif
        }
    }
    else
    {
        CSize extent;
        if (!GetTextExtentPoint32W(g_hDC, m_str, wcslen(str), &extent))
        {
            ASSERT(0);
            return;
        }
        m_width = int(measureWidth(extent));
        if (geometry && hasMetrics && selected && font.GetSafeHandle())
        {
            geometry->extent = extent;
            geometry->ascent = ascent;
            geometry->descent = descent;
            geometry->measured = true;
        }
    }
    m_width = int(m_style.fontScaleX / 100 * m_width + 4) >> 3;
}

CWord* CText::Copy()
{
    CWord* T = DNew CText(*this);
#if defined(_VSMOD) && defined(_LUA)
    T->L = L;
    T->LuaLog = LuaLog;
    T->m_entry = m_entry;
    T->LuaRendererHandler = LuaRendererHandler;
#endif
    return T;
}

#ifdef _VSMOD
std::unique_ptr<CWord> CText::CreateUndecoratedWord()
{
#ifdef _LUA
    if (!LuaRendererHandler.IsEmpty() || !m_style.LuaBeforeTransformHandler.IsEmpty() ||
        !m_style.LuaCustomTransformHandler.IsEmpty() || !m_style.LuaAfterTransformHandler.IsEmpty())
        return {};
#endif
    auto copy = std::unique_ptr<CWord>(Copy());
    auto& style = copy->m_style;
    style.fUnderline = style.fStrikeOut = false;
    style.borderStyle = 0;
    style.outlineWidthX = style.outlineWidthY = 0;
    style.shadowDepthX = style.shadowDepthY = 0;
    style.nativeOutline.reset();
    style.decoration.reset();
    return copy;
}
#endif

bool CText::Append(CWord* w)
{
    return(dynamic_cast<CText*>(w) && CWord::Append(w));
}

#ifdef _VSMOD
namespace
{
class ShapedWord : public CWord
{
    std::shared_ptr<const ShapedText::Run> run;
    size_t cluster;
    int selectedGlyph = -1, naturalAdvance = 0;
    bool clusterContinues = false;

    bool CreatePath() override
    {
        const auto& source = run->clusters[cluster];
        std::vector<POINT> points;
        std::vector<BYTE> types;
        for (size_t i = 0; i < source.glyphs.size(); ++i)
        {
            if (selectedGlyph >= 0 && size_t(selectedGlyph) != i) continue;
            const auto& glyph = source.glyphs[i];
            points.insert(points.end(), glyph.points.begin(), glyph.points.end());
            types.insert(types.end(), glyph.types.begin(), glyph.types.end());
        }
        if (!clusterContinues)
        {
            const auto addDecoration = [&](float position, float size) {
                if (size <= 0 || source.advance <= 0) return;
                const LONG x = LONG(std::lround(source.advance * 64));
                const LONG top = LONG(std::lround(position * 64));
                const LONG bottom = (std::max)(top + 1, LONG(std::lround((position + size) * 64)));
                points.insert(points.end(), {{0, top}, {x, top}, {x, bottom}, {0, bottom}});
                types.insert(types.end(), {PT_MOVETO, PT_LINETO, PT_LINETO, PT_LINETO | PT_CLOSEFIGURE});
            };
            if (m_style.fUnderline) addDecoration(source.underline, source.underlineThickness);
            if (m_style.fStrikeOut) addDecoration(source.strike, source.strikeThickness);
        }
        return !points.empty() && CopyPath(points.data(), types.data(), points.size());
    }
    std::unique_ptr<CWord> CreateUndecoratedWord() override
    {
        auto word = std::make_unique<ShapedWord>(*this);
        word->m_style.fUnderline = word->m_style.fStrikeOut = false;
        return word;
    }

public:
    ShapedWord(STSStyle& style, CStringW text, std::shared_ptr<const ShapedText::Run> source, size_t index,
        int type, int start, int end, double sx, double sy)
        : CWord(style, std::move(text), type, start, end, sx, sy), run(std::move(source)), cluster(index)
    {
        const auto& part = run->clusters[index];
        m_fWhiteSpaceChar = part.whitespace;
        m_wrapAfter = part.breakAfter;
        m_width = int(std::lround((part.advance * 8 + style.fontSpacing / 8) * style.fontScaleX / 100));
        naturalAdvance = m_width;
        m_ascent = int(std::lround(run->ascent * 8 * style.fontScaleY / 100));
        m_descent = int(std::lround(run->descent * 8 * style.fontScaleY / 100));
    }

    CWord* Copy() override { return new ShapedWord(*this); }
    bool Append(CWord*) override { return false; }
    const CStringW& Text() const { return m_str; }
    int Advance() const { return naturalAdvance; }
    int GlyphAdvance() const { return int(std::lround(run->clusters[cluster].advance * 8 * m_style.fontScaleX / 100)); }
    std::pair<double, double> DecorationMetrics(bool strike) const
    {
        const auto& glyph = run->clusters[cluster];
        const double top = strike ? glyph.strike : glyph.underline;
        const double thickness = strike ? glyph.strikeThickness : glyph.underlineThickness;
        return {(top + thickness / 2) * 8 * m_style.fontScaleY / 100,
            thickness * 8 * m_style.fontScaleY / 100};
    }
    bool SameClusterFollows() const { return clusterContinues; }
    void SelectGlyph(size_t index)
    {
        selectedGlyph = int(index);
        clusterContinues = index + 1 < run->clusters[cluster].glyphs.size();
        if (clusterContinues)
        {
            m_width = 0;
            m_wrapAfter = false;
        }
    }

    template<class Visit>
    void OutlinePoints(Visit visit) const
    {
        const double sx = m_style.fontScaleX / 100 / 8;
        const double sy = m_style.fontScaleY / 100 / 8;
        const auto& glyphs = run->clusters[cluster].glyphs;
        for (size_t i = 0; i < glyphs.size(); ++i)
            if (selectedGlyph < 0 || size_t(selectedGlyph) == i)
            for (const auto& point : glyphs[i].points)
                visit(RenderGeometry::Point{point.x * sx, point.y * sy});
    }
};

std::vector<KfxPaint::CycleIndices> StartCycles(KfxPaint::Cycles* cycles, const ShapedText::Run& run)
{
    if (!cycles || !cycles->active) return {};
    std::vector<size_t> order(run.clusters.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return run.clusters[a].start < run.clusters[b].start;
    });
    std::vector<KfxPaint::CycleIndices> first(order.size());
    for (const auto index : order)
    {
        const auto& cluster = run.clusters[index];
        first[index] = cycles->Take(cluster.glyphs.size(), cluster.whitespace);
    }
    return first;
}

void ApplyCycleColors(STSStyle& style, const KfxPaint::CycleIndices& colors);
}
#endif

bool CText::CreatePath()
{
    PROFILE_RENDER_STAGE(GlyphPath);
    const bool measureCharacters = m_style.fontSpacing || (long)GetVersion() < 0;
    const auto logFont = TextLogFont(m_style);
    auto* geometry = !measureCharacters && activeTextGeometry && m_str.GetLength() <= 128
        ? &activeTextGeometry->Get(logFont, m_str) : nullptr;
    if (geometry && geometry->hasPath)
    {
        PROFILE_RENDER_STAGE(GlyphPathHit);
        if (CopyPath(geometry->points.data(), geometry->types.data(), geometry->points.size()))
            return true;
    }

    PROFILE_RENDER_STAGE(GdiPath);
    CMyFont font(logFont);
    const SelectedTextFont selected(font);

    int width = 0;

    if(measureCharacters)
    {
        bool bFirstPath = true;

        for(LPCWSTR s = m_str; *s; s++)
        {
            CSize extent;
            if(!GetTextExtentPoint32W(g_hDC, s, 1, &extent))
            {
                ASSERT(0);
                return(false);
            }

            if (!PartialBeginPath(g_hDC, bFirstPath))
            {
                _TrashPath();
                return false;
            }
            bFirstPath = false;
            if (!TextOutW(g_hDC, 0, 0, s, 1))
            {
                ::AbortPath(g_hDC);
                _TrashPath();
                return false;
            }
            if (!PartialEndPath(g_hDC, width, 0)) return false;

            width += extent.cx + (int)m_style.fontSpacing;
        }
    }
    else
    {
        CSize extent;
        if(!GetTextExtentPoint32W(g_hDC, m_str, m_str.GetLength(), &extent))
        {
            ASSERT(0);
            return(false);
        }

        if (!BeginPath(g_hDC)) return false;
        if (!TextOutW(g_hDC, 0, 0, m_str, m_str.GetLength()))
        {
            ::AbortPath(g_hDC);
            return false;
        }
        if (!EndPath(g_hDC)) return false;
        if (geometry && !geometry->hasPath && selected && font.GetSafeHandle())
            activeTextGeometry->SavePath(*geometry, mpPathPoints, mpPathTypes, mPathPoints);
    }

    return(true);
}

#ifdef _VSMOD
struct TextGeometryCache::Drawing
{
    std::vector<POINT> points;
    std::vector<BYTE> types;
    ASS_Rect bounds{};
};

namespace
{
std::shared_ptr<const TextGeometryCache::Drawing> ExtendedDrawing(const CStringW& text, ASS_DrawingMode mode)
{
    if (text.GetLength() > 1024 * 1024 || (mode == DRAWING_CLIP && text.FindOneOf(L"qa") < 0)) return {};
    std::pair<CStringW, int> key{text, int(mode)};
    if (activeTextGeometry)
    {
        const auto found = activeTextGeometry->drawings.find(key);
        if (found != activeTextGeometry->drawings.end()) return found->second;
    }
    CStringW normalized;
    for (const wchar_t* ch = text; *ch;)
    {
        const wchar_t* end = ch;
        const int digit = *ch >= 128 ? AssNumeric::ReadDecimalDigit(end) : -1;
        if (digit >= 0)
        {
            normalized.AppendChar(wchar_t(L'0' + digit));
            ch = end;
        }
        else normalized.AppendChar(*ch++);
    }
    const CW2A ascii(normalized, CP_UTF8);
    if (mode == DRAWING_CLIP && !ass_drawing_has_extended_curves(ascii, strlen(ascii))) return {};
    struct Outline
    {
        ASS_Outline value{};
        ~Outline() { ass_outline_free(&value); }
    } outline;
    auto result = std::make_shared<TextGeometryCache::Drawing>();
    if (!ass_drawing_parse_extended(&outline.value, &result->bounds, ascii, mode)) return {};
    size_t index = 0, first = 0;
    for (size_t i = 0; i < outline.value.n_segments; ++i)
    {
        const int segment = outline.value.segments[i], order = segment & OUTLINE_COUNT_MASK;
        const auto* points = outline.value.points;
        const auto start = points[index];
        if (first == index)
        {
            result->points.push_back({start.x, start.y});
            result->types.push_back(PT_MOVETO);
        }
        const auto end = points[segment & OUTLINE_CONTOUR_END ? first : index + order];
        const auto append = [&](ASS_Vector v, BYTE type) {
            result->points.push_back({v.x, v.y});
            result->types.push_back(type);
        };
        if (order == 1) append(end, PT_LINETO);
        else
        {
            if (order == 2)
            {
                const auto middle = points[index + 1];
                append({int32_t(std::lround((start.x + 2. * middle.x) / 3)),
                    int32_t(std::lround((start.y + 2. * middle.y) / 3))}, PT_BEZIERTO);
                append({int32_t(std::lround((end.x + 2. * middle.x) / 3)),
                    int32_t(std::lround((end.y + 2. * middle.y) / 3))}, PT_BEZIERTO);
            }
            else
            {
                append(points[index + 1], PT_BEZIERTO);
                append(points[index + 2], PT_BEZIERTO);
            }
            append(end, PT_BEZIERTO);
        }
        index += order;
        if (segment & OUTLINE_CONTOUR_END) first = index;
    }
    const size_t bytes = size_t(text.GetLength()) * sizeof(wchar_t) +
        result->points.size() * sizeof(POINT) + result->types.size();
    if (activeTextGeometry && bytes <= 512 * 1024)
    {
        auto& cache = *activeTextGeometry;
        if (cache.drawings.size() >= 128 || cache.drawingBytes + bytes > 4 * 1024 * 1024)
        {
            cache.drawings.clear();
            cache.drawingBytes = 0;
        }
        cache.drawings.emplace(std::move(key), result);
        cache.drawingBytes += bytes;
    }
    return result;
}

class ModernPathWord : public CWord
{
    std::shared_ptr<const TextGeometryCache::Drawing> path;
    bool CreatePath() override
    {
        if (path->points.empty() || !CopyPath(path->points.data(), path->types.data(), path->points.size())) return false;
        for (size_t i = 0; i < mPathPoints; ++i)
        {
            const double x = mpPathPoints[i].x * m_scalex, y = mpPathPoints[i].y * m_scaley;
            if (std::abs(x) > (1 << 25) || std::abs(y) > (1 << 25)) return false;
            mpPathPoints[i] = {LONG(std::lround(x)), LONG(std::lround(y))};
        }
        return true;
    }
public:
    ModernPathWord(STSStyle& style, double sx, double sy, std::shared_ptr<const TextGeometryCache::Drawing> geometry)
        : CWord(style, L"m", 0, 0, 0, sx, sy), path(std::move(geometry)) {}
    CWord* Copy() override { return new ModernPathWord(*this); }
};

class ModernDrawingGroup : public CWord
{
    bool CreatePath() override { return false; }
public:
    struct Component
    {
        std::unique_ptr<CLine> line;
        std::unique_ptr<ModernPathWord> knockout;
    };
    CRect bounds{0, 0, 0, 0};
    std::shared_ptr<std::vector<Component>> components = std::make_shared<std::vector<Component>>();

    ModernDrawingGroup(STSStyle& style, double sx, double sy) : CWord(style, L"m", 0, 0, 0, sx, sy)
    {
        m_style.outlineWidthX = m_style.outlineWidthY = m_style.shadowDepthX = m_style.shadowDepthY = 0;
        m_style.borderStyle = 0;
        m_style.nativeOutline.reset();
    }
    CWord* Copy() override { return new ModernDrawingGroup(*this); }
    bool Append(CWord*) override { return false; }
};
}
#endif

// CPolygon

CPolygon::CPolygon(STSStyle& style, CStringW str, int ktype, int kstart, int kend, double scalex, double scaley, int baseline,
    bool extendedClip)
    : CWord(style, str, ktype, kstart, kend, scalex, scaley)
    , m_extendedClip(extendedClip)
    , m_scalex(scalex), m_scaley(scaley), m_baseline(baseline)
{
#ifdef _VSMOD
    if (m_style.mod_grad.paint && m_style.mod_grad.paint->dots)
    {
        auto sources = std::make_shared<KfxPaint::Sources>(*m_style.mod_grad.paint);
        sources->dots.reset();
        m_style.mod_grad.paint = std::move(sources);
    }
#endif
    CMyFont font(m_style);
    HFONT oldFont = SelectFont(g_hDC, font);
    MeasureSelectedFont();
    SelectFont(g_hDC, oldFont);
    ParseStr();
}

CPolygon::~CPolygon()
{
}

CWord* CPolygon::Copy()
{
    CWord* T = DNew CPolygon(m_style, m_str, m_ktype, m_kstart, m_kend, m_scalex, m_scaley, m_baseline);
#if defined(_VSMOD) && defined(_LUA)
    T->L = L;
    T->LuaLog = LuaLog;
    T->m_entry = m_entry;
    T->m_layer = m_layer;
    T->LuaRendererHandler = LuaRendererHandler;
#endif
    return T;
}

bool CPolygon::Append(CWord* w)
{
    int width = m_width;

    CPolygon* p = dynamic_cast<CPolygon*>(w);
    if(!p) return(false);

    // TODO
    return(false);

    return(true);
}

bool CPolygon::GetLONG(CStringW& str, LONG& ret)
{
    double dblVal = 0;
    LPWSTR s = (LPWSTR)(LPCWSTR)str, e = s;
    dblVal = wcstod(str, &e);
    ret = std::round(dblVal);
    str = str.Mid(e - s);
    return(e > s);
}
bool CPolygon::Get6BitFixedPoint(CStringW& str, LONG& ret)
{
    LPWSTR s = (LPWSTR)(LPCWSTR)str, e = s;
    ret = wcstod(str, &e) * 64;
    str.Delete(0, e - s);
    return(e > s);
}
bool CPolygon::GetPOINT(CStringW& str, POINT& ret)
{
    return(Get6BitFixedPoint(str, ret.x) && Get6BitFixedPoint(str, ret.y));
}

bool CPolygon::ParseStr()
{
    if(m_pathTypesOrg.GetCount() > 0) return(true);
#ifdef _VSMOD
    if (m_extendedClip)
        if (const auto path = ExtendedDrawing(m_str, DRAWING_CLIP))
        {
            for (size_t i = 0; i < path->points.size(); ++i)
            {
                const double x = path->points[i].x * m_scalex, y = path->points[i].y * m_scaley;
                if (std::abs(x) > (1 << 25) || std::abs(y) > (1 << 25))
                {
                    m_pathTypesOrg.RemoveAll();
                    m_pathPointsOrg.RemoveAll();
                    return false;
                }
                m_pathTypesOrg.Add(path->types[i]);
                m_pathPointsOrg.Add(CPoint(LONG(std::lround(x)), LONG(std::lround(y))));
            }
            return !path->points.empty();
        }
#endif

    CPoint p;
    int i, j, lastsplinestart = -1, firstmoveto = -1, lastmoveto = -1;

    CStringW str = m_str;
    str.SpanIncluding(L"mnlbspc 0123456789");
    str.Replace(L"m", L"*m");
    str.Replace(L"n", L"*n");
    str.Replace(L"l", L"*l");
    str.Replace(L"b", L"*b");
    str.Replace(L"s", L"*s");
    str.Replace(L"p", L"*p");
    str.Replace(L"c", L"*c");

    int k = 0;
    for(CStringW s = str.Tokenize(L"*", k); !s.IsEmpty(); s = str.Tokenize(L"*", k))
    {
        WCHAR c = s[0];
        s.TrimLeft(L"mnlbspc ");
        switch(c)
        {
        case 'm':
            lastmoveto = m_pathTypesOrg.GetCount();
            if(firstmoveto == -1) firstmoveto = lastmoveto;
            while(GetPOINT(s, p))
            {
                m_pathTypesOrg.Add(PT_MOVETO);
                m_pathPointsOrg.Add(p);
            }
            break;
        case 'n':
            while(GetPOINT(s, p))
            {
                m_pathTypesOrg.Add(PT_MOVETONC);
                m_pathPointsOrg.Add(p);
            }
            break;
        case 'l':
            if (m_pathPointsOrg.GetCount() < 1) break;
            while(GetPOINT(s, p))
            {
                m_pathTypesOrg.Add(PT_LINETO);
                m_pathPointsOrg.Add(p);
            }
            break;
        case 'b':
            j = m_pathTypesOrg.GetCount();
            if (j < 1) break;
            while(GetPOINT(s, p))
            {
                m_pathTypesOrg.Add(PT_BEZIERTO);
                m_pathPointsOrg.Add(p);
                j++;
            }
            j = m_pathTypesOrg.GetCount() - ((m_pathTypesOrg.GetCount() - j) % 3);
            m_pathTypesOrg.SetCount(j);
            m_pathPointsOrg.SetCount(j);
            break;
        case 's':
            if (m_pathPointsOrg.GetCount() < 1) break;
            j = lastsplinestart = m_pathTypesOrg.GetCount();
            i = 3;
            while(i-- && GetPOINT(s, p))
            {
                m_pathTypesOrg.Add(PT_BSPLINETO);
                m_pathPointsOrg.Add(p);
                j++;
            }
            if(m_pathTypesOrg.GetCount() - lastsplinestart < 3)
            {
                m_pathTypesOrg.SetCount(lastsplinestart);
                m_pathPointsOrg.SetCount(lastsplinestart);
                lastsplinestart = -1;
            }
            // no break here
        case 'p':
            if (m_pathPointsOrg.GetCount() < 3) break;
            while(GetPOINT(s, p))
            {
                m_pathTypesOrg.Add(PT_BSPLINEPATCHTO);
                m_pathPointsOrg.Add(p);
                j++;
            }
            break;
        case 'c':
            if(lastsplinestart > 0)
            {
                m_pathTypesOrg.Add(PT_BSPLINEPATCHTO);
                m_pathTypesOrg.Add(PT_BSPLINEPATCHTO);
                m_pathTypesOrg.Add(PT_BSPLINEPATCHTO);
                p = m_pathPointsOrg[lastsplinestart-1]; // we need p for temp storage, because operator [] will return a reference to CPoint and Add() may reallocate its internal buffer (this is true for MFC 7.0 but not for 6.0, hehe)
                m_pathPointsOrg.Add(p);
                p = m_pathPointsOrg[lastsplinestart];
                m_pathPointsOrg.Add(p);
                p = m_pathPointsOrg[lastsplinestart+1];
                m_pathPointsOrg.Add(p);
                lastsplinestart = -1;
            }
            break;
        default:
            break;
        }
    }

    if(lastmoveto == -1 || firstmoveto > 0)
    {
        m_pathTypesOrg.RemoveAll();
        m_pathPointsOrg.RemoveAll();
        return(false);
    }

    int minx = INT_MAX, miny = INT_MAX, maxx = -INT_MAX, maxy = -INT_MAX;

    for(i = 0; i < m_pathTypesOrg.GetCount(); i++)
    {
        m_pathPointsOrg[i].x = (int)(m_scalex * m_pathPointsOrg[i].x);
        m_pathPointsOrg[i].y = (int)(m_scaley * m_pathPointsOrg[i].y);
        if(minx > m_pathPointsOrg[i].x) minx = m_pathPointsOrg[i].x;
        if(miny > m_pathPointsOrg[i].y) miny = m_pathPointsOrg[i].y;
        if(maxx < m_pathPointsOrg[i].x) maxx = m_pathPointsOrg[i].x;
        if(maxy < m_pathPointsOrg[i].y) maxy = m_pathPointsOrg[i].y;
    }

    m_width = max(maxx - minx, 0);
    m_ascent = max(maxy - miny, 0);

    int baseline = (int)(64 * m_scaley * m_baseline);
    m_descent = baseline;
    m_ascent -= baseline;

    m_width = ((int)(m_style.fontScaleX / 100 * m_width) + 4) >> 3;
    m_ascent = ((int)(m_style.fontScaleY / 100 * m_ascent) + 4) >> 3;
    m_descent = ((int)(m_style.fontScaleY / 100 * m_descent) + 4) >> 3;

    return(true);
}

bool CPolygon::CreatePath()
{
    int len = m_pathTypesOrg.GetCount();
    if(len == 0) return(false);

    if(mPathPoints != len)
    {
        mpPathTypes = (BYTE*)realloc(mpPathTypes, len * sizeof(BYTE));
        mpPathPoints = (POINT*)realloc(mpPathPoints, len * sizeof(POINT));
        if(!mpPathTypes || !mpPathPoints) return(false);
        mPathPoints = len;
    }

    memcpy(mpPathTypes, m_pathTypesOrg.GetData(), len * sizeof(BYTE));
    memcpy(mpPathPoints, m_pathPointsOrg.GetData(), len * sizeof(POINT));

    return(true);
}

// CClipper
#ifdef _LUA
void CClipper::ParseLuaTable(STSStyle& style, CPoint & pos, CPoint & org)
{
    // Check "style" table:
    if(LuaIsTable(L, L"style"))
    {
        // Push table on top
        lua_getfield(L, -1, "style");
        
        // Blur
        if(LuaIsNumber(L, L"blur")) style.fGaussianBlurX = style.fGaussianBlurY = LuaGetFloat(L, L"blur");
        if(LuaIsNumber(L, L"be")) style.fBlur = LuaGetFloat(L, L"be");

        // Transformation
        if(LuaIsNumber(L, L"frx")) style.fontAngleX = LuaGetFloat(L, L"frx");
        if(LuaIsNumber(L, L"fry")) style.fontAngleY = LuaGetFloat(L, L"fry");
        if(LuaIsNumber(L, L"frz")) style.fontAngleZ = LuaGetFloat(L, L"frz");
        if(LuaIsNumber(L, L"fax")) style.fontShiftX = LuaGetFloat(L, L"fax");
        if(LuaIsNumber(L, L"fay")) style.fontShiftY = LuaGetFloat(L, L"fay");
        if(LuaIsNumber(L, L"fscx")) style.fontScaleX = LuaGetFloat(L, L"fscx");
        if(LuaIsNumber(L, L"fscy")) style.fontScaleY = LuaGetFloat(L, L"fscy");
        if(LuaIsNumber(L, L"fsc")) style.fontScaleX = style.fontScaleY = LuaGetFloat(L, L"fsc");

        // Alphas
        if(LuaIsNumber(L, L"a1")) style.alpha[0] = LuaGetInt(L, L"a1") & 0xFF;
        if(LuaIsNumber(L, L"a2")) style.alpha[1] = LuaGetInt(L, L"a2") & 0xFF;
        if(LuaIsNumber(L, L"a3")) style.alpha[2] = LuaGetInt(L, L"a3") & 0xFF;
        if(LuaIsNumber(L, L"a4")) style.alpha[3] = LuaGetInt(L, L"a4") & 0xFF;

        // Other
        if(LuaIsNumber(L, L"rndx")) style.mod_rand.X = LuaGetFloat(L, L"rndx");
        if(LuaIsNumber(L, L"rndy")) style.mod_rand.Y = LuaGetFloat(L, L"rndy");
        if(LuaIsNumber(L, L"rndz")) style.mod_rand.Z = LuaGetFloat(L, L"rndz");
        if(LuaIsNumber(L, L"rnds")) style.mod_rand.Seed = LuaGetFloat(L, L"rnds");
        if(LuaIsNumber(L, L"rnd"))
            style.mod_rand.X = style.mod_rand.Y = style.mod_rand.Z = LuaGetFloat(L, L"rnd");

        // Pop table
        lua_pop(L, 1);
    }

    //  User data
    // Check "user" table:
    if(LuaIsTable(L, L"user"))
    {
        CStringA index;
        index.Format("sub_%d", m_entry);

        // Push table on top
        lua_getfield(L, -1, "user");
        lua_setglobal(L, index);
    }

    // Check "pos" table:
    if(LuaIsTable(L, L"pos"))
    {
        // Push table on top
        lua_getfield(L, -1, "pos");
        if(LuaIsNumber(L, L"x") && LuaIsNumber(L, L"y"))
        {
            pos.x = LuaGetFloat(L, L"x") * 8;
            pos.y = LuaGetFloat(L, L"y") * 8;
        }
        // Pop table
        lua_pop(L, 1);
    }

    // Check "org" table:
    if(LuaIsTable(L, L"org"))
    {
        // Push table on top
        lua_getfield(L, -1, "org");
        if(LuaIsNumber(L, L"x") && LuaIsNumber(L, L"y"))
        {
            org.x = LuaGetFloat(L, L"x") * 8;
            org.y = LuaGetFloat(L, L"y") * 8;
        }
        // Pop table
        lua_pop(L, 1);
    }

    // Custom modify points before transform
    {
        CString LuaBeforeTransformHandler = CheckLuaHandler(L"beforetransform");
        CString LuaAfterTransformHandler = CheckLuaHandler(L"aftertransform");
        CString LuaCustomTransformHandler = CheckLuaHandler(L"customtransform");

        if(LuaBeforeTransformHandler.GetLength() > 0)
            style.LuaBeforeTransformHandler = LuaBeforeTransformHandler;
        if(LuaAfterTransformHandler.GetLength() > 0)
            style.LuaAfterTransformHandler = LuaAfterTransformHandler;
        if(LuaCustomTransformHandler.GetLength() > 0)
            style.LuaCustomTransformHandler = LuaCustomTransformHandler;
    }
}
#endif

namespace
{
double ClipCurveAxisCenter(const CAtlArray<BYTE>& types, const CAtlArray<CPoint>& points, LONG CPoint::*axis)
{
    double low = DBL_MAX, high = -DBL_MAX;
    const auto include = [&](double value) {
        low = (std::min)(low, value);
        high = (std::max)(high, value);
    };
    const size_t count = points.GetCount();
    for (size_t i = 0; i < count; ++i)
    {
        const BYTE type = types[i];
        const bool spline = type == PT_BSPLINETO || type == PT_BSPLINEPATCHTO;
        if (type == PT_LINETO && i > 0)
        {
            include(points[i - 1].*axis);
            include(points[i].*axis);
            continue;
        }
        if (!spline && type != PT_BEZIERTO) continue;
        const size_t back = type == PT_BSPLINEPATCHTO ? 3 : 1;
        if (i < back || count - (i - back) < 4) continue;
        const size_t start = i - back;
        double p[4];
        for (size_t j = 0; j < 4; ++j) p[j] = points[start + j].*axis;
        if (spline)
        {
            const double a = p[0], b = p[1], c = p[2], d = p[3];
            p[0] = (a + 4 * b + c) / 6;
            p[1] = (2 * b + c) / 3;
            p[2] = (b + 2 * c) / 3;
            p[3] = (b + 4 * c + d) / 6;
        }
        else i += 2;
        include(p[0]);
        include(p[3]);
        const double a = p[3] - 3 * p[2] + 3 * p[1] - p[0];
        const double b = 2 * (p[2] - 2 * p[1] + p[0]);
        const double c = p[1] - p[0];
        const auto extremum = [&](double t) {
            if (t > 0 && t < 1) include(p[0] + t * (3 * c + t * (1.5 * b + t * a)));
        };
        if (a == 0)
        {
            if (b != 0) extremum(-c / b);
        }
        else if (b * b >= 4 * a * c)
        {
            const double q = -.5 * (b + std::copysign(std::sqrt(b * b - 4 * a * c), b));
            extremum(q / a);
            if (q != 0) extremum(c / q);
        }
        if (type == PT_BSPLINETO) i += 2;
    }
    return low <= high ? (low + high) * .5 : 0;
}
}

#if defined (_VSMOD) && defined(_LUA)
    CClipper::CClipper(CStringW str, CSize size, double scalex, double scaley, bool inverse, CString LuaStyle, lua_State * L, std::wofstream * LuaLog, int entry, double geometryScale, double dx, double dy)
#else
    CClipper::CClipper(CStringW str, CSize size, double scalex, double scaley, bool inverse, double geometryScale, double dx, double dy)
#endif
    : CPolygon(STSStyle(), str, 0, 0, 0, scalex, scaley, 0, true)
{
    PROFILE_RENDER_STAGE(Mask);
    m_size.cx = m_size.cy = 0;
    m_pAlphaMask = NULL;

    if (size.cx < 0 || size.cy < 0)
        return;
    const size_t maskBytes = size_t(size.cx) * size.cy;
    bool cacheMask = activeTextGeometry && str.GetLength() <= 1024 &&
        std::isfinite(scalex) && std::isfinite(scaley) && maskBytes <= 16 * 1024 * 1024;
#if defined(_VSMOD) && defined(_LUA)
    cacheMask = cacheMask && LuaStyle.IsEmpty();
#endif
    const TextGeometryCache::ClipKey key(str, size.cx, size.cy, scalex, scaley, inverse, geometryScale, dx, dy);
    if (cacheMask)
    {
        const auto found = activeTextGeometry->clipMasks.find(key);
        if (found != activeTextGeometry->clipMasks.end())
        {
            m_maskStorage = found->second;
            m_pAlphaMask = m_maskStorage.get();
            m_size = size;
            m_inverse = inverse;
#if defined(_VSMOD) && defined(_LUA)
            this->L = L;
            this->LuaLog = LuaLog;
            this->LuaStyle = LuaStyle;
            m_entry = entry;
#endif
            return;
        }
    }
    m_maskStorage = std::shared_ptr<BYTE>(DNew BYTE[maskBytes], std::default_delete<BYTE[]>());
    m_pAlphaMask = m_maskStorage.get();

#if defined (_VSMOD) && defined(_LUA)
    this->L = L;
    this->LuaLog = LuaLog;
    this->LuaStyle = LuaStyle;

    CPoint org(0, 0);
    CPoint pos(0, 0);

    m_entry = entry;
    if(LuaStyle.GetLength() > 0)
    {
        CStringA Func(LuaStyle);
        if(LuaHasFunction(L, LuaStyle))
        {
            // Find function =D
            lua_getglobal(L, Func);

            // Create line table
            lua_newtable(L);
            LuaAddIntegerField(L, "id", m_entry);

            // Saved user data
            {
                CStringA index;
                index.Format("sub_%d", m_entry);
                lua_getglobal(L, index);
                if(lua_istable(L, -1))
                    lua_setfield(L, -2, "user");
                else
                    lua_pop(L, 1);
            }
            if (lua_pcall(L, 1, 1, 0) != 0)
            {
                // error
                CString ErrorText = L"Error: ";
                CString LuaErrorText(lua_tostring(L, -1));

                LuaError(ErrorText + LuaErrorText);
                lua_pop(L, 1);
            }
            else
            {
                // Retrieve result
                if (!lua_istable(L, -1))
                    LuaError(L"Clip function must return a table");
                else
                {
                    ParseLuaTable(m_style, pos, org);
                }
                lua_pop(L, 1);
            }
        }
    }
#endif

    m_size = size;
    m_inverse = inverse;

    memset(m_pAlphaMask, 0, size.cx * size.cy);
    if (geometryScale == 0)
    {
        if (inverse) memset(m_pAlphaMask, 0x40, maskBytes);
        if (cacheMask) activeTextGeometry->SaveClip(key, m_maskStorage, maskBytes);
        return;
    }
    if (geometryScale != 1)
    {
        const double x = ClipCurveAxisCenter(m_pathTypesOrg, m_pathPointsOrg, &CPoint::x);
        const double y = ClipCurveAxisCenter(m_pathTypesOrg, m_pathPointsOrg, &CPoint::y);
        const auto coordinate = [geometryScale](double value, double center, double shift) {
            constexpr double limit = 1 << 25;
            const double scaled = center + (value - center) * geometryScale + shift;
            return LONG(std::lround((std::max)(-limit, (std::min)(scaled, limit))));
        };
        for (size_t i = 0; i < m_pathPointsOrg.GetCount(); ++i)
        {
            auto& point = m_pathPointsOrg[i];
            point.x = coordinate(point.x, x, dx);
            point.y = coordinate(point.y, y, dy);
        }
    }

#if defined (_VSMOD) && defined(_LUA)
    Paint(pos, org, 6);
#else
    Paint(CPoint(0, 0), CPoint(0, 0));
#endif
    int w = mOverlayWidth, h = mOverlayHeight;

    int x = (mOffsetX + 4) >> 3, y = (mOffsetY + 4) >> 3;
    int xo = 0, yo = 0;

    if(x < 0)
    {
        xo = -x;
        w -= -x;
        x = 0;
    }
    if(y < 0)
    {
        yo = -y;
        h -= -y;
        y = 0;
    }
    if(x + w > m_size.cx) w = m_size.cx - x;
    if(y + h > m_size.cy) h = m_size.cy - y;

    if (w <= 0 || h <= 0)
    {
        if (geometryScale != 1 && inverse) memset(m_pAlphaMask, 0x40, maskBytes);
        return;
    }

    const BYTE* src = mpOverlayBuffer + 2 * (mOverlayWidth * yo + xo);
    BYTE* dst = m_pAlphaMask + m_size.cx * y + x;

    while(h--)
    {
        for(ptrdiff_t wt = 0; wt < w; ++wt)
            dst[wt] = src[wt*2];

        src += 2 * mOverlayWidth;
        dst += m_size.cx;
    }

    if(inverse)
    {
        BYTE* dst = m_pAlphaMask;
        for(ptrdiff_t i = size.cx * size.cy; i > 0; --i, ++dst)
            *dst = 0x40 - *dst; // mask is 6 bit
    }
    if (cacheMask)
        activeTextGeometry->SaveClip(key, m_maskStorage, maskBytes);
}

CClipper::~CClipper()
{
    m_pAlphaMask = NULL;
}

void CClipper::MakeMaskWritable()
{
    if (m_maskStorage && !m_maskStorage.unique())
    {
        const size_t bytes = size_t(m_size.cx) * m_size.cy;
        auto pixels = std::shared_ptr<BYTE>(DNew BYTE[bytes], std::default_delete<BYTE[]>());
        memcpy(pixels.get(), m_pAlphaMask, bytes);
        m_maskStorage = std::move(pixels);
        m_pAlphaMask = m_maskStorage.get();
    }
}

CWord* CClipper::Copy()
{
#if defined (_VSMOD) && defined(_LUA)
    return(DNew CClipper(m_str, m_size, m_scalex, m_scaley, m_inverse, LuaStyle, L, LuaLog, m_entry));
#else
    return(DNew CClipper(m_str, m_size, m_scalex, m_scaley, m_inverse));
#endif
}

bool CClipper::Append(CWord* w)
{
    return(false);
}

// CLine

CLine::~CLine()
{
    POSITION pos = GetHeadPosition();
    while(pos) delete GetNext(pos);
}

void CLine::Compact()
{
    POSITION pos = GetHeadPosition();
    while(pos)
    {
        CWord* w = GetNext(pos);
        if(!w->m_fWhiteSpaceChar) break;

        m_width -= w->m_width;
        delete w;
        RemoveHead();
    }

    pos = GetTailPosition();
    while(pos)
    {
        CWord* w = GetPrev(pos);
        if(!w->m_fWhiteSpaceChar) break;

        m_width -= w->m_width;
        delete w;
        RemoveTail();
    }

    if(IsEmpty()) return;

    CLine l;
    l.AddTailList(this);
    RemoveAll();

    CWord* last = NULL;

    pos = l.GetHeadPosition();
    while(pos)
    {
        CWord* w = l.GetNext(pos);

        if(!last || !last->Append(w))
            AddTail(last = w->Copy());
    }

    m_ascent = m_descent = m_borderX = m_borderY = 0;

    pos = GetHeadPosition();
    while(pos)
    {
        CWord* w = GetNext(pos);

        if(m_ascent < w->m_ascent) m_ascent = w->m_ascent;
        if(m_descent < w->m_descent) m_descent = w->m_descent;
        if(m_borderX < w->m_style.outlineWidthX) m_borderX = (int)(w->m_style.outlineWidthX + 0.5);
        if(m_borderY < w->m_style.outlineWidthY) m_borderY = (int)(w->m_style.outlineWidthY + 0.5);
    }
}

#ifdef _VSMOD // patch m006. moveable vector clip
CRect CLine::PaintShadow(SubPicDesc& spd, CRect& eventClip, BYTE* pAlphaMask, CPoint p, CPoint org, int time, int alpha, MOD_MOVEVC& mod_vc, REFERENCE_TIME rt)
#else
CRect CLine::PaintShadow(SubPicDesc& spd, CRect& clipRect, BYTE* pAlphaMask, CPoint p, CPoint org, int time, int alpha)
#endif
{
    CRect bbox(0, 0, 0, 0);

    POSITION pos = GetHeadPosition();
    while(pos)
    {
        CWord* w = GetNext(pos);

        if(w->m_fLineBreak) return(bbox); // should not happen since this class is just a line of text without any breaks

        if((w->m_style.shadowDepthX != 0 || w->m_style.shadowDepthY != 0) &&
            (w->m_ktype != 3 || time >= w->m_kstart))
        {
#ifdef _VSMOD
            // vpatch v002. Horizontal fontspacing
            int x = p.x - w->m_style.mod_horizontalSpace + (int)(w->m_style.shadowDepthX + 0.5);
            // patch m001. Vertical fontspacing
            int y = p.y - w->m_style.mod_verticalSpace + m_ascent - w->m_ascent + (int)(w->m_style.shadowDepthY + 0.5);
            const auto placed = w->LayoutPosition(CPoint(x, y));
            x = placed.x;
            const int scrollY = ScrollOffset(*w);
        y = placed.y + scrollY;
#else
            int x = p.x + (int)(w->m_style.shadowDepthX + 0.5);
            int y = p.y + m_ascent - w->m_ascent + (int)(w->m_style.shadowDepthY + 0.5);
#endif
            DWORD a = 0xff - w->m_style.alpha[3];
            if(alpha > 0) a = MulDiv(a, 0xff - alpha, 0xff);
            COLORREF shadow = revcolor(w->m_style.colors[3]) | (a << 24);
            DWORD sw[6] = {shadow, -1};

#ifdef _VSMOD // patch m011. jitter
            CPoint mod_jitter = w->m_style.mod_jitter.getOffset(rt);
            x += mod_jitter.x;
            y += mod_jitter.y;
            auto clipRect = w->RubyClip(eventClip, x, y);
            // patch m010. png background
            // subpixel positioning
            w->m_style.mod_grad.subpixx = x & 7;
            w->m_style.mod_grad.subpixy = y & 7;
            w->m_style.mod_grad.fadalpha = alpha;
            w->m_style.mod_grad.paintOffsetY = scrollY;
            w->m_style.mod_grad.paintGroup = w->m_scrollGroup;
#endif
#if defined (_VSMOD) && defined(_LUA)
            w->Paint(CPoint(x, y), CPoint(org.x, org.y + scrollY), 4);
#else
            #ifdef _VSMOD
            w->Paint(CPoint(x, y), CPoint(org.x, org.y + scrollY));
#else
            w->Paint(CPoint(x, y), org);
#endif
#endif
            if(w->m_style.borderStyle == 0 || w->m_style.borderStyle == 3)
            {
#ifdef _VSMOD // patch m004. gradient colors
                if (w->HasNativeOutline() && !(w->m_ktype == 2 && time < w->m_kstart))
                    bbox |= w->DrawNativeShadow(spd, clipRect, pAlphaMask, x, y, sw, mod_vc);
                else
                {
                const auto& paint = w->m_style.mod_grad.paint;
                bbox |= w->Draw(spd, clipRect, pAlphaMask, x, y, sw,
                                w->m_ktype > 0 || w->m_style.alpha[0] < 0xff || (paint && paint->parts[1]),
                                (w->m_style.outlineWidthX + w->m_style.outlineWidthY > 0) && !(w->m_ktype == 2 && time < w->m_kstart), 3, w->m_style.mod_grad, mod_vc, w->m_style.mod_blendMode);
                }
#else
                bbox |= w->Draw(spd, clipRect, pAlphaMask, x, y, sw,
                                w->m_ktype > 0 || w->m_style.alpha[0] < 0xff,
                                (w->m_style.outlineWidthX + w->m_style.outlineWidthY > 0) && !(w->m_ktype == 2 && time < w->m_kstart));
#endif
            }
            else if(w->m_style.borderStyle == 1 && w->m_pOpaqueBox)
            {
#ifdef _VSMOD // patch m004. gradient colors
                bbox |= w->m_pOpaqueBox->Draw(spd, clipRect, pAlphaMask, x, y, sw, true, false, 3,
                    w->m_style.mod_grad, mod_vc, w->m_style.mod_blendMode, false, false);
#else
                bbox |= w->m_pOpaqueBox->Draw(spd, clipRect, pAlphaMask, x, y, sw, true, false);
#endif
            }
        }

        p.x += w->m_width;
    }

    return(bbox);
}

#ifdef _VSMOD // patch m006. moveable vector clip
CRect CLine::PaintOutline(SubPicDesc& spd, CRect& eventClip, BYTE* pAlphaMask, CPoint p, CPoint org, int time, int alpha, MOD_MOVEVC& mod_vc, REFERENCE_TIME rt)
#else
CRect CLine::PaintOutline(SubPicDesc& spd, CRect& clipRect, BYTE* pAlphaMask, CPoint p, CPoint org, int time, int alpha)
#endif
{
    CRect bbox(0, 0, 0, 0);

    POSITION pos = GetHeadPosition();
    while(pos)
    {
        CWord* w = GetNext(pos);

        if(w->m_fLineBreak) return(bbox); // should not happen since this class is just a line of text without any breaks

        if((w->m_style.outlineWidthX + w->m_style.outlineWidthY > 0
#ifdef _VSMOD
            || w->HasNativeOutline()
#endif
            ) && !((w->m_ktype == 2 || w->m_ktype == 3) && time < w->m_kstart))
        {
#ifdef _VSMOD // vpatch v002. Horizontal fontspacing
            int x = p.x - w->m_style.mod_horizontalSpace;
            // patch m001. Vertical fontspacing
            int y = p.y - w->m_style.mod_verticalSpace + m_ascent - w->m_ascent;
            const auto placed = w->LayoutPosition(CPoint(x, y));
            x = placed.x;
            const int scrollY = ScrollOffset(*w);
        y = placed.y + scrollY;
#else
            int x = p.x;
            int y = p.y + m_ascent - w->m_ascent;
#endif
            DWORD aoutline = w->m_style.alpha[2];
            if(alpha > 0) aoutline += MulDiv(alpha, 0xff - w->m_style.alpha[2], 0xff);
            COLORREF outline = revcolor(w->m_style.colors[2]) | ((0xff - aoutline) << 24);
            DWORD sw[6] = {outline, -1};

#ifdef _VSMOD // patch m011. jitter
            CPoint mod_jitter = w->m_style.mod_jitter.getOffset(rt);
            x += mod_jitter.x;
            y += mod_jitter.y;
            auto clipRect = w->RubyClip(eventClip, x, y);
            // patch m010. png background
            // subpixel positioning
            w->m_style.mod_grad.subpixx = x & 7;
            w->m_style.mod_grad.subpixy = y & 7;
            w->m_style.mod_grad.fadalpha = alpha;
            w->m_style.mod_grad.paintOffsetY = scrollY;
            w->m_style.mod_grad.paintGroup = w->m_scrollGroup;
#endif

#if defined (_VSMOD) && defined(_LUA)
            w->Paint(CPoint(x, y), CPoint(org.x, org.y + scrollY), 3);
#else
            #ifdef _VSMOD
            w->Paint(CPoint(x, y), CPoint(org.x, org.y + scrollY));
#else
            w->Paint(CPoint(x, y), org);
#endif
#endif

            if(w->m_style.borderStyle != 1)
            {
#ifdef _VSMOD // patch m004. gradient colors
                if (w->HasNativeOutline())
                    bbox |= w->DrawNativeOutline(spd, clipRect, pAlphaMask, x, y, time, alpha, mod_vc);
                else
                {
                const auto& paint = w->m_style.mod_grad.paint;
                const bool opaqueFill = !w->m_style.alpha[0] && !w->m_style.alpha[1] && !alpha &&
                    !w->m_style.mod_grad.bodyIsGradAlpha && !(paint && (paint->parts[1] || paint->parts[3]));
                bbox |= w->Draw(spd, clipRect, pAlphaMask, x, y, sw, opaqueFill, true, 2, w->m_style.mod_grad, mod_vc, w->m_style.mod_blendMode);
                }
#else
                bbox |= w->Draw(spd, clipRect, pAlphaMask, x, y, sw, !w->m_style.alpha[0] && !w->m_style.alpha[1] && !alpha, true);
#endif
            }
            else if(w->m_style.borderStyle == 1 && w->m_pOpaqueBox)
            {
#ifdef _VSMOD // patch m004. gradient colors
                bbox |= w->m_pOpaqueBox->Draw(spd, clipRect, pAlphaMask, x, y, sw, true, false, 2,
                    w->m_style.mod_grad, mod_vc, w->m_style.mod_blendMode, false, false);
#else
                bbox |= w->m_pOpaqueBox->Draw(spd, clipRect, pAlphaMask, x, y, sw, true, false);
#endif
            }
        }

        p.x += w->m_width;
    }

    return(bbox);
}

#ifdef _VSMOD // patch m006. moveable vector clip
CRect CLine::PaintBody(SubPicDesc& spd, CRect& eventClip, BYTE* pAlphaMask, CPoint p, CPoint org, int time, int alpha, MOD_MOVEVC& mod_vc, REFERENCE_TIME rt)
#else
CRect CLine::PaintBody(SubPicDesc& spd, CRect& clipRect, BYTE* pAlphaMask, CPoint p, CPoint org, int time, int alpha)
#endif
{
    CRect bbox(0, 0, 0, 0);

    POSITION pos = GetHeadPosition();
    while(pos)
    {
        CWord* w = GetNext(pos);

        if(w->m_fLineBreak) return(bbox); // should not happen since this class is just a line of text without any breaks
#ifdef _VSMOD
        // vpatch v002. Horizontal fontspacing
        int x = p.x - w->m_style.mod_horizontalSpace;
        // patch m001. Vertical fontspacing
        int y = p.y - w->m_style.mod_verticalSpace + m_ascent - w->m_ascent;
        const auto placed = w->LayoutPosition(CPoint(x, y));
        x = placed.x;
        const int scrollY = ScrollOffset(*w);
        y = placed.y + scrollY;
#else
        int x = p.x;
        int y = p.y + m_ascent - w->m_ascent;
#endif
#ifdef _VSMOD
        if (w->m_ktype == 3 && time < w->m_kstart)
        {
            p.x += w->m_width;
            continue;
        }
#endif
        // colors

        DWORD aprimary = w->m_style.alpha[0];
        if(alpha > 0) aprimary += MulDiv(alpha, 0xff - w->m_style.alpha[0], 0xff);
        COLORREF primary = revcolor(w->m_style.colors[0]) | ((0xff - aprimary) << 24);

        DWORD asecondary = w->m_style.alpha[1];
        if(alpha > 0) asecondary += MulDiv(alpha, 0xff - w->m_style.alpha[1], 0xff);
        COLORREF secondary = revcolor(w->m_style.colors[1]) | ((0xff - asecondary) << 24);

        DWORD sw[6] = {primary, 0, secondary};
        bool reversePaint = false;

        // karaoke

        double t;

        if(w->m_ktype == 0 || w->m_ktype == 2 || w->m_ktype == 3)
        {
            t = time < w->m_kstart ? 0 : 1;
        }
        else if(w->m_ktype == 1)
        {
            if(time < w->m_kstart) t = 0;
            else if(time < w->m_kend)
            {
                t = 1.0 * (time - w->m_kstart) / (w->m_kend - w->m_kstart);

                double angle = fmod(w->m_style.fontAngleZ, 360.0);
                if(
#ifdef _VSMOD
                    !w->m_verticalWord && !w->IsOnCurve() &&
#endif
                    angle > 90 && angle < 270)
                {
                    reversePaint = true;
                    t = 1 - t;
                    COLORREF tmp = sw[0];
                    sw[0] = sw[2];
                    sw[2] = tmp;
                }
            }
            else t = 1.0;
        }

        if(t >= 1)
        {
            sw[1] = 0xFFFFFFF;
        }

        // move dividerpoint
        int bluradjust = 0;
        double fGaussianBlur = max(w->m_style.fGaussianBlurX, w->m_style.fGaussianBlurY);
        if(fGaussianBlur > 0)
            bluradjust += (int)(fGaussianBlur * 3 * 8 + 0.5) | 1;
        if(w->m_style.fBlur)
            bluradjust += 8;
        double tx = w->m_style.fontAngleZ;
        sw[4] = sw[2];
        sw[5] = 0x00ffffff;

#ifdef _VSMOD // patch m011. jitter
        CPoint mod_jitter = w->m_style.mod_jitter.getOffset(rt);
        x += mod_jitter.x;
        y += mod_jitter.y;
        auto clipRect = w->RubyClip(eventClip, x, y);
        // patch m010. png background
        // subpixel positioning
        w->m_style.mod_grad.subpixx = x & 7;
        w->m_style.mod_grad.subpixy = y & 7;
        w->m_style.mod_grad.fadalpha = alpha;
        w->m_style.mod_grad.paintOffsetY = scrollY;
        w->m_style.mod_grad.paintGroup = w->m_scrollGroup;
#endif

#if defined (_VSMOD) && defined(_LUA)
            w->Paint(CPoint(x, y), CPoint(org.x, org.y + scrollY), 1);
#else
            #ifdef _VSMOD
            w->Paint(CPoint(x, y), CPoint(org.x, org.y + scrollY));
#else
            w->Paint(CPoint(x, y), org);
#endif
#endif

        sw[3] = (int)(w->m_style.outlineWidthX + t * w->getOverlayWidth() + t * bluradjust) >> 3;

#ifdef _VSMOD // patch m004. gradient colors
        if (w->IsOnCurve() && w->m_ktype == 1)
        {
            sw[1] = 0xffffffff;
            if (t <= 0)
            {
                sw[0] = secondary;
                bbox |= w->DrawBodyPaint(spd, clipRect, pAlphaMask, x, y, sw, mod_vc, false, 1);
            }
            else if (t >= 1)
                bbox |= w->DrawBodyPaint(spd, clipRect, pAlphaMask, x, y, sw, mod_vc, false);
            else
            {
                const auto boundary = w->CurvePaintBoundary(CPoint(x, y), CPoint(org.x, org.y + scrollY), t);
                bbox |= w->DrawBodyPaint(spd, clipRect, pAlphaMask, x, y, sw, mod_vc, false, 0, &boundary);
            }
        }
        else if (w->m_verticalWord && w->m_ktype == 1)
        {
            sw[1] = 0xffffffff;
            const int split = w->VerticalPaintSplit(y, t);
            if (t > 0)
            {
                auto top = clipRect;
                if (t < 1) top.bottom = (std::min)(top.bottom, LONG(split));
                bbox |= w->DrawBodyPaint(spd, top, pAlphaMask, x, y, sw, mod_vc, false);
            }
            if (t < 1)
            {
                auto bottom = clipRect;
                if (t > 0) bottom.top = (std::max)(bottom.top, LONG(split));
                sw[0] = secondary;
                bbox |= w->DrawBodyPaint(spd, bottom, pAlphaMask, x, y, sw, mod_vc, false, 1);
            }
        }
        else
        {
            sw[3] = DWORD(w->HorizontalRubyPaintSplit(int(sw[3]), t));
            bbox |= w->DrawBodyPaint(spd, clipRect, pAlphaMask, x, y, sw, mod_vc, reversePaint);
        }
#else
        bbox |= w->Draw(spd, clipRect, pAlphaMask, x, y, sw, true, false);
#endif
        p.x += w->m_width;
    }

    return(bbox);
}


// CSubtitle

CSubtitle::CSubtitle()
{
    memset(m_effects, 0, sizeof(Effect*)*EF_NUMBEROFEFFECTS);
    m_pClipper = NULL;
    m_clipInverse = false;
    m_scalex = m_scaley = 1;
}

CSubtitle::~CSubtitle()
{
    Empty();
}

void CSubtitle::Empty()
{
    POSITION pos = GetHeadPosition();
    while(pos) delete GetNext(pos);

    pos = m_words.GetHeadPosition();
    while(pos) delete m_words.GetNext(pos);

    for(ptrdiff_t i = 0; i < EF_NUMBEROFEFFECTS; i++)
    {
        if(m_effects[i]) delete m_effects[i];
    }
    memset(m_effects, 0, sizeof(Effect*)*EF_NUMBEROFEFFECTS);

    if(m_pClipper) delete m_pClipper;
    m_pClipper = NULL;
}

int CSubtitle::GetFullWidth()
{
    int width = 0;

    POSITION pos = m_words.GetHeadPosition();
    while(pos) width += m_words.GetNext(pos)->m_width;

    return(width);
}

int CSubtitle::GetFullLineWidth(POSITION pos)
{
    int width = 0;

    while(pos)
    {
        CWord* w = m_words.GetNext(pos);
        if(w->m_fLineBreak) break;
        width += w->m_width;
    }

    return(width);
}

int CSubtitle::GetWrapWidth(POSITION pos, int maxwidth)
{
    if(m_wrapStyle == 0 || m_wrapStyle == 3)
    {
        if(maxwidth > 0)
        {
//			int fullwidth = GetFullWidth();
            int fullwidth = GetFullLineWidth(pos);

            int minwidth = fullwidth / ((abs(fullwidth) / maxwidth) + 1);

            int width = 0, wordwidth = 0;

            while(pos && width < minwidth)
            {
                CWord* w = m_words.GetNext(pos);
                wordwidth = w->m_width;
                if(abs(width + wordwidth) < abs(maxwidth)) width += wordwidth;
            }

            if(m_wrapStyle == 3 && width < fullwidth && fullwidth - width + wordwidth < maxwidth) width -= wordwidth;
            maxwidth = width;
        }
    }
    else if(m_wrapStyle == 1)
    {
//		maxwidth = maxwidth;
    }
    else if(m_wrapStyle == 2)
    {
        maxwidth = INT_MAX;
    }

    return(maxwidth);
}

CLine* CSubtitle::GetNextLine(POSITION& pos, int maxwidth)
{
    if(pos == NULL) return(NULL);

    CLine* ret = DNew CLine();
    if(!ret) return(NULL);
#ifdef _VSMOD
    if (m_words.GetAt(pos)->m_columnCell) maxwidth = INT_MAX;
    if (!m_lineAlignment.empty())
    {
        const auto number = m_words.GetAt(pos)->m_logicalLine;
        auto at = m_lineAlignment.upper_bound(number);
        if (at != m_lineAlignment.begin())
        {
            --at;
            ret->m_horizontalAnchor = at->first == number ? at->second.first : at->second.inherited;
        }
    }
#endif

#if defined(_VSMOD) && defined(_LUA)

#endif

    ret->m_width = ret->m_ascent = ret->m_descent = ret->m_borderX = ret->m_borderY = 0;

#ifdef _VSMOD
    if (m_chat) maxwidth = m_chat->textWidth;
    else
#endif
        maxwidth = GetWrapWidth(pos, maxwidth);

    bool fEmptyLine = true;

    while(pos)
    {
        CWord* w = m_words.GetNext(pos);

        if(ret->m_ascent < w->m_ascent) ret->m_ascent = w->m_ascent;
        if(ret->m_descent < w->m_descent) ret->m_descent = w->m_descent;
        if(ret->m_borderX < w->m_style.outlineWidthX) ret->m_borderX = (int)(w->m_style.outlineWidthX + 0.5);
        if(ret->m_borderY < w->m_style.outlineWidthY) ret->m_borderY = (int)(w->m_style.outlineWidthY + 0.5);

        if(w->m_fLineBreak)
        {
            if(fEmptyLine)
            {
                ret->m_ascent /= 2;
                ret->m_descent /= 2;
                ret->m_borderX = ret->m_borderY = 0;
            }

            ret->Compact();

            return(ret);
        }

        fEmptyLine = false;

        bool fWSC = w->m_fWhiteSpaceChar;

        int width = w->m_width;
        POSITION pos2 = pos;
        bool mayWrap = false;
#ifdef _VSMOD
        mayWrap = w->m_wrapAfter;
#endif
        while(pos2 && !mayWrap)
        {
            const auto* following = m_words.GetAt(pos2);
            if(following->m_fLineBreak) break;
#ifdef _VSMOD
            if (w->m_rubyGroup && w->m_rubyGroup != following->m_rubyGroup) break;
            if (!w->m_rubyGroup && (following->m_fWhiteSpaceChar != fWSC || following->m_rubyGroup)) break;
#else
            if (following->m_fWhiteSpaceChar != fWSC) break;
#endif

            CWord* w2 = m_words.GetNext(pos2);
            width += w2->m_width;
#ifdef _VSMOD
            mayWrap = w2->m_wrapAfter;
#endif
        }

        if((ret->m_width += width) <= maxwidth || ret->IsEmpty())
        {
            ret->AddTail(w->Copy());

            while(pos != pos2)
            {
                ret->AddTail(m_words.GetNext(pos)->Copy());
            }

            pos = pos2;
        }
        else
        {
            if(pos) m_words.GetPrev(pos);
            else pos = m_words.GetTailPosition();

            ret->m_width -= width;

            break;
        }
    }

    ret->Compact();

    return(ret);
}

void CSubtitle::CreateClippers(CSize size)
{
    PROFILE_RENDER_STAGE(Mask);
    size.cx >>= 3;
    size.cy >>= 3;

    if(m_effects[EF_BANNER] && m_effects[EF_BANNER]->param[2])
    {
        int width = m_effects[EF_BANNER]->param[2];

        int w = size.cx, h = size.cy;

        if(!m_pClipper)
        {
            CStringW str;
            str.Format(L"m %d %d l %d %d %d %d %d %d", 0, 0, w, 0, w, h, 0, h);
#if defined (_VSMOD) && defined(_LUA)
            m_pClipper = DNew CClipper(str, size, 1, 1, false, L"", L, LuaLog, 0);
#else
            m_pClipper = DNew CClipper(str, size, 1, 1, false);
#endif
            if(!m_pClipper) return;
        }

        m_pClipper->MakeMaskWritable();
        int da = (64 << 8) / width;
        BYTE* am = m_pClipper->m_pAlphaMask;

        for(ptrdiff_t j = 0; j < h; j++, am += w)
        {
            int a = 0;
            int k = min(width, w);

            for(ptrdiff_t i = 0; i < k; i++, a += da)
                am[i] = (am[i] * a) >> 14;

            a = 0x40 << 8;
            k = w - width;

            if(k < 0)
            {
                a -= -k * da;
                k = 0;
            }

            for(ptrdiff_t i = k; i < w; i++, a -= da)
                am[i] = (am[i] * a) >> 14;
        }
    }
    else if(m_effects[EF_SCROLL] && m_effects[EF_SCROLL]->param[4])
    {
        int height = m_effects[EF_SCROLL]->param[4];

        int w = size.cx, h = size.cy;

        if(!m_pClipper)
        {
            CStringW str;
            str.Format(L"m %d %d l %d %d %d %d %d %d", 0, 0, w, 0, w, h, 0, h);
#if defined (_VSMOD) && defined(_LUA)
            m_pClipper = DNew CClipper(str, size, 1, 1, false, L"", L, LuaLog, 0);
#else
            m_pClipper = DNew CClipper(str, size, 1, 1, false);
#endif
            if(!m_pClipper) return;
        }

        m_pClipper->MakeMaskWritable();
        int da = (64 << 8) / height;
        int a = 0;
        int k = m_effects[EF_SCROLL]->param[0] >> 3;
        int l = k + height;
        if(k < 0)
        {
            a += -k * da;
            k = 0;
        }
        if(l > h)
        {
            l = h;
        }

        if(k < h)
        {
            BYTE* am = &m_pClipper->m_pAlphaMask[k*w];

            memset(m_pClipper->m_pAlphaMask, 0, am - m_pClipper->m_pAlphaMask);

            for(ptrdiff_t j = k; j < l; j++, a += da)
            {
                for(ptrdiff_t i = 0; i < w; i++, am++)
                    *am = ((*am) * a) >> 14;
            }
        }

        da = -(64 << 8) / height;
        a = 0x40 << 8;
        l = m_effects[EF_SCROLL]->param[1] >> 3;
        k = l - height;
        if(k < 0)
        {
            a += -k * da;
            k = 0;
        }
        if(l > h)
        {
            l = h;
        }

        if(k < h)
        {
            BYTE* am = &m_pClipper->m_pAlphaMask[k*w];

            int j = k;
            for(; j < l; j++, a += da)
            {
                for(ptrdiff_t i = 0; i < w; i++, am++)
                    *am = ((*am) * a) >> 14;
            }

            memset(am, 0, (h - j)*w);
        }
    }
}

void CSubtitle::MakeLines(CSize size, CRect marginRect)
{
    PROFILE_RENDER_STAGE(Layout);
    CSize spaceNeeded(0, 0);

    bool fFirstLine = true;

    m_topborder = m_bottomborder = 0;

    CLine* l = NULL;

#ifdef _VSMOD
    if (!m_vertical || !MakeVerticalLines(size.cy - marginRect.top - marginRect.bottom, spaceNeeded))
#endif
    {
    POSITION pos = m_words.GetHeadPosition();
    while(pos)
    {
        l = GetNextLine(pos, size.cx - marginRect.left - marginRect.right);
        if(!l) break;

        if(fFirstLine)
        {
            m_topborder = l->m_borderY;
            fFirstLine = false;
        }

        spaceNeeded.cx = max(l->m_width + l->m_borderX, spaceNeeded.cx);
        spaceNeeded.cy += l->m_ascent + l->m_descent;
#ifdef _VSMOD
        m_textWidth = (std::max)(m_textWidth, l->m_width);
#endif

        AddTail(l);
    }

    if(l) m_bottomborder = l->m_borderY;
    }

    m_rect = CRect(
                 CPoint((m_scrAlignment % 3) == 1 ? marginRect.left
                        : (m_scrAlignment % 3) == 2 ? (marginRect.left + (size.cx - marginRect.right) - spaceNeeded.cx + 1) / 2
                        : (size.cx - marginRect.right - spaceNeeded.cx),
                        m_scrAlignment <= 3 ? (size.cy - marginRect.bottom - spaceNeeded.cy)
                        : m_scrAlignment <= 6 ? (marginRect.top + (size.cy - marginRect.bottom) - spaceNeeded.cy + 1) / 2
                        : marginRect.top),
                 spaceNeeded);
}

void CSubtitle::AppendWord(CWord* word)
{
#ifdef _VSMOD
    word->m_scrollGroup = m_scrollGroup;
    if (m_chat)
    {
        auto& chat = *m_chat;
        if (chat.current && chat.previousWord && chat.previousWord != chat.current &&
            !m_words.IsEmpty() && !m_words.GetTail()->m_fLineBreak)
        {
            auto lineBreak = std::make_unique<CText>(word->m_style, CStringW(), 0, 0, 0, m_scalex, m_scaley);
            lineBreak->m_logicalLine = m_logicalLine++;
            m_words.AddTail(lineBreak.get());
            lineBreak.release();
        }
        chat.previousWord = chat.current;
        word->m_scrollGroup = chat.current;
    }
    if (m_columns && !word->m_fLineBreak)
        word->m_columnCell = (m_columns->number << 16) | m_columns->current;
    word->m_logicalLine = m_logicalLine;
    if (word->m_fLineBreak)
        ++m_logicalLine;
#endif
    m_words.AddTail(word);
}

#ifdef _VSMOD
void CSubtitle::MeasureScrollRows()
{
    if (m_scrollContexts.empty()) return;
    std::vector<std::vector<std::pair<int,int>>> rows(m_scrollContexts.size());
    int top = 0;
    for (auto at = GetHeadPosition(); at;)
    {
        auto* line = GetNext(at);
        const int bottom = top + line->m_ascent + line->m_descent;
        for (auto pos = line->GetHeadPosition(); pos;)
        {
            const auto* word = line->GetNext(pos);
            if (!word->m_scrollGroup || word->m_fWhiteSpaceChar) continue;
            auto& group = rows[word->m_scrollGroup - 1];
            if (group.empty() || group.back().first != top)
                group.emplace_back(top, bottom);
        }
        top = bottom;
    }
    for (size_t i = 0; i < rows.size(); ++i) m_scrollContexts[i].Resolve(rows[i]);
}

std::vector<NativeScroll::Frame> CSubtitle::ScrollFrame(int time, int top) const
{
    if (m_chat) return m_chat->Frame(time, top);
    std::vector<NativeScroll::Frame> frame;
    frame.reserve(m_scrollContexts.size());
    for (const auto& context : m_scrollContexts) frame.push_back(context.At(time, top));
    return frame;
}
#endif

int CSubtitle::LineLeft(const CLine& line, int anchor) const
{
    const auto offset = [](int width, int alignment) {
        return alignment == 1 ? 0 : alignment == 2 ? width / 2 : width;
    };
    const int normal = m_scrAlignment % 3;
#ifdef _VSMOD
    if (m_verticalLaidOut) return anchor - offset(line.m_width, normal);
    const int text = m_textAnchor < 0 ? normal : m_textAnchor;
    if (line.m_horizontalAnchor >= 0)
        return anchor - offset(m_textWidth, text) + offset(m_textWidth - line.m_width, line.m_horizontalAnchor);
    return anchor - offset(line.m_width, text);
#else
    return anchor - offset(line.m_width, normal);
#endif
}

#ifdef _VSMOD
namespace
{
class EventBoxPath : public CWord
{
    std::vector<POINT> points;
    std::vector<BYTE> types;

    bool CreatePath() override
    {
        return CopyPath(points.data(), types.data(), points.size());
    }

public:
    EventBoxPath(STSStyle& style, double sx, double sy, KfxPaint::Rect plane) : CWord(style, L".", 0, 0, 0, sx, sy)
    {
        isOpaqueBox = true;
        m_style.outlineWidthX = m_style.outlineWidthY = 0;
        m_style.shadowDepthX = m_style.shadowDepthY = 0;
        m_style.borderStyle = 0;
        m_style.nativeOutline.reset();
        m_style.mod_rand.clear();
        m_style.fBlur = 0;
        m_style.fGaussianBlurX = m_style.fGaussianBlurY = 0;
        if (m_style.mod_distort.enabled)
            m_distortionDomain = std::make_unique<CRect>(LONG(std::lround(plane.left * 8)),
                LONG(std::lround(plane.top * 8)), LONG(std::lround(plane.right * 8)), LONG(std::lround(plane.bottom * 8)));
#ifdef _LUA
        m_style.LuaBeforeTransformHandler.Empty();
        m_style.LuaCustomTransformHandler.Empty();
        m_style.LuaAfterTransformHandler.Empty();
#endif
    }

    CWord* Copy() override { return new EventBoxPath(*this); }

    void AddPolygon(std::initializer_list<RenderGeometry::Point> polygon)
    {
        const auto first = types.size();
        for (const auto& point : polygon)
        {
            points.push_back({LONG(std::lround(point.x * 8)), LONG(std::lround(point.y * 8))});
            types.push_back(PT_LINETO);
        }
        if (!polygon.size()) return;
        types[first] = PT_MOVETO;
        types.back() |= PT_CLOSEFIGURE;
    }

    void AddContour(KfxPaint::Rect rect, double rx, double ry, bool hole)
    {
        const auto start = points.size();
        const auto push = [&](double x, double y) {
            points.push_back({LONG(std::lround(x * 8)), LONG(std::lround(y * 8))});
            types.push_back(PT_LINETO);
        };
        rx = (std::min)(rx, (rect.right - rect.left) / 2);
        ry = (std::min)(ry, (rect.bottom - rect.top) / 2);
        if (rx <= 0 || ry <= 0)
        {
            push(rect.left, rect.top);
            push(rect.right, rect.top);
            push(rect.right, rect.bottom);
            push(rect.left, rect.bottom);
        }
        else
        {
            const double cx[] = {rect.right-rx, rect.right-rx, rect.left+rx, rect.left+rx};
            const double cy[] = {rect.top+ry, rect.bottom-ry, rect.bottom-ry, rect.top+ry};
            const int segments = (std::min)(32, 8 + int(std::sqrt((std::max)(rx, ry) / 8)));
            constexpr double quarter = 1.57079632679489661923;
            for (int corner = 0; corner < 4; ++corner)
                for (int step = 0; step <= segments; ++step)
                {
                    const double angle = (corner - 1 + double(step) / segments) * quarter;
                    push(cx[corner] + rx * std::cos(angle), cy[corner] + ry * std::sin(angle));
                }
        }
        if (hole)
            std::reverse(points.begin() + start, points.end());
        types[start] = PT_MOVETO;
    }

    void SetRingBoundary() { m_boxContourSplit = points.size(); }
};
}

void CSubtitle::CreateDecorationBands(bool scaledBorder)
{
    if (!m_hasDecorationBands || m_verticalLaidOut || IsEmpty()) return;
    struct Glyph
    {
        CWord* word;
        int left, right, inkRight;
        double center, thickness;
        const KfxPaint::DecorationBandStyle* band;
    };
    int commonLeft = INT_MAX, commonRight = INT_MIN;
    for (auto rows = GetHeadPosition(); rows;)
    {
        auto* row = GetNext(rows);
        int pen = LineLeft(*row, 0);
        for (auto words = row->GetHeadPosition(); words;)
        {
            auto* word = row->GetNext(words);
            if (!word->m_isRubyReading && !word->m_fWhiteSpaceChar && word->m_width > 0)
            {
                const int x = word->LayoutPosition(CPoint(pen - word->m_style.mod_horizontalSpace, 0)).x;
                commonLeft = (std::min)(commonLeft, x);
                commonRight = (std::max)(commonRight, x + word->m_width);
            }
            pen += word->m_width;
        }
    }

    for (unsigned kind = 0; kind != m_decorationRuns.size(); ++kind)
    {
        int rowTop = 0;
        for (auto rows = GetHeadPosition(); rows;)
        {
            auto* row = GetNext(rows);
            int pen = LineLeft(*row, 0);
            std::vector<Glyph> glyphs;
            for (auto words = row->GetHeadPosition(); words;)
            {
                auto* word = row->GetNext(words);
                auto& style = word->m_style;
                const auto origin = word->LayoutPosition(CPoint(pen - style.mod_horizontalSpace,
                    rowTop + row->m_ascent - word->m_ascent - style.mod_verticalSpace));
                pen += word->m_width;
                if (word->m_isRubyReading || word->m_width <= 0) continue;
                const auto* shaped = dynamic_cast<const ShapedWord*>(word);
                const auto* band = style.decorationBands ? &(*style.decorationBands)[kind] : nullptr;
                const auto inkRight = origin.x + (shaped ? shaped->GlyphAdvance() : word->m_width);
                auto& enabled = kind ? style.fStrikeOut : style.fUnderline;
                if (!enabled || !band || !band->Active() || word->IsOnCurve() ||
                    (!shaped && !dynamic_cast<const CText*>(word)))
                {
                    glyphs.push_back({word, origin.x, origin.x + word->m_width, inkRight, 0, 0, nullptr});
                    continue;
                }

                const double scale = style.fontScaleY / 100;
                double center = word->m_ascent + style.fontSize * scale / (kind ? -25. : 60.);
                double natural = style.fontSize * scale / 150;
                if (shaped)
                    std::tie(center, natural) = shaped->DecorationMetrics(kind != 0);
                else
                {
                    CMyFont font(style);
                    SelectedTextFont selected(font);
                    OUTLINETEXTMETRICW metrics{};
                    metrics.otmSize = sizeof(metrics);
                    if (GetOutlineTextMetricsW(g_hDC, sizeof(metrics), &metrics))
                    {
                        natural = (kind ? metrics.otmsStrikeoutSize : metrics.otmsUnderscoreSize) * scale / 8;
                        center = word->m_ascent - (kind ? metrics.otmsStrikeoutPosition : metrics.otmsUnderscorePosition)
                            * scale / 8 + natural / 2;
                    }
                }
                const double sy = m_scaley * scale * 8;
                center += origin.y + band->offset * sy;
                const double thickness = (std::max)(0., (std::min)(8192., band->thickness * sy + natural * band->fontThickness));
                glyphs.push_back({word, origin.x, origin.x + word->m_width, inkRight, center, thickness, band});
                enabled = false;
            }
            rowTop += row->m_ascent + row->m_descent;
            if (glyphs.empty()) continue;

            const auto sameBand = [](const Glyph& a, const Glyph& b) {
                if (!b.band || b.left > a.right + 1 || b.left < a.left ||
                    std::abs(a.center - b.center) > 0.01 || std::abs(a.thickness - b.thickness) > 0.01) return false;
                const auto& x = a.word->m_style;
                const auto& y = b.word->m_style;
                const auto& d = *a.band;
                const auto& e = *b.band;
                return a.word->m_scrollGroup == b.word->m_scrollGroup && d.plane == e.plane &&
                    d.left == e.left && d.right == e.right && d.radius == e.radius &&
                    d.border == e.border && d.shadow == e.shadow && d.blur == e.blur && d.separate == e.separate &&
                    x.fontName == y.fontName && x.fontSize == y.fontSize && x.fontWeight == y.fontWeight &&
                    x.fItalic == y.fItalic && x.fontScaleX == y.fontScaleX && x.fontScaleY == y.fontScaleY &&
                    x.fontAngleX == y.fontAngleX && x.fontAngleY == y.fontAngleY && x.fontAngleZ == y.fontAngleZ &&
                    x.fontShiftX == y.fontShiftX && x.fontShiftY == y.fontShiftY &&
                    x.outlineWidthX == y.outlineWidthX && x.outlineWidthY == y.outlineWidthY &&
                    x.shadowDepthX == y.shadowDepthX && x.shadowDepthY == y.shadowDepthY &&
                    x.fGaussianBlurX == y.fGaussianBlurX && x.fGaussianBlurY == y.fGaussianBlurY && x.fBlur == y.fBlur;
            };
            for (size_t first = 0; first < glyphs.size();)
            {
                const size_t start = first++;
                const auto& edge = glyphs[start];
                if (!edge.band) continue;
                while (first < glyphs.size() && sameBand(glyphs[first - 1], glyphs[first])) ++first;
                const auto& end = glyphs[first - 1];
                const auto& d = *edge.band;
                const auto& original = edge.word->m_style;
                const double sx = original.fontScaleX / 100 * m_scalex * 8;
                const double sy = original.fontScaleY / 100 * m_scaley * 8;
                const double left = (!start && d.extend ? (std::min)(commonLeft, edge.left) : edge.left) - d.left * sx;
                const double right = (first == glyphs.size() && end.band->extend ?
                    (std::max)(commonRight, end.inkRight) : first < glyphs.size() && glyphs[first].band &&
                    glyphs[first].left >= end.left && glyphs[first].left <= end.right + 1 ? glyphs[first].left : end.inkRight) + d.right * sx;
                if (right <= left || edge.thickness <= 0) continue;

                const KfxPaint::Rect bounds{left, edge.center - edge.thickness / 2, right, edge.center + edge.thickness / 2};
                for (size_t run = start, stop; run < first; run = stop)
                {
                    auto& selected = glyphs[run];
                    const auto& prop = *selected.band;
                    auto& source = selected.word->m_style;
                    for (stop = run + 1; stop < first && source == glyphs[stop].word->m_style; ++stop) {}
                    STSStyle style(source);
                    if (style.fontScaleX != 0 && style.fontScaleY != 0)
                    {
                        style.fontShiftX *= style.fontScaleX / style.fontScaleY;
                        style.fontShiftY *= style.fontScaleY / style.fontScaleX;
                    }
                    style.fontScaleX = style.fontScaleY = 100;
                    style.mod_horizontalSpace = style.mod_verticalSpace = 0;
                    style.borderStyle = 0;
                    style.fUnderline = style.fStrikeOut = false;
                    style.mod_distort.enabled = false;
                    style.mod_rand.clear();
#ifdef _LUA
                    style.LuaBeforeTransformHandler.Empty();
                    style.LuaCustomTransformHandler.Empty();
                    style.LuaAfterTransformHandler.Empty();
#endif
                    auto paint = style.mod_grad.paint ? std::make_shared<KfxPaint::Sources>(*style.mod_grad.paint) :
                        std::make_shared<KfxPaint::Sources>();
                    auto fill = [&](unsigned index, int value, KfxPaint::Source field) {
                        if (value < 0 && !field) return;
                        paint->parts[index] = std::move(field);
                        style.mod_grad.legacyParts &= ~(1u << index);
                        if (value >= 0)
                        {
                            if (index == 1) style.alpha[0] = BYTE(value);
                            else style.colors[0] = revcolor(value);
                        }
                    };
                    const auto* shared = source.decoration.get();
                    if (prop.color >= 0 || prop.gradient) fill(0, prop.color, prop.gradient);
                    else if (shared) fill(0, shared->color, shared->paint[0]);
                    if (prop.alpha >= 0 || prop.alphaGradient) fill(1, prop.alpha, prop.alphaGradient);
                    else if (shared) fill(1, shared->inverseAlpha, shared->paint[1]);
                    if (prop.borderColor >= 0)
                    {
                        style.colors[2] = revcolor(prop.borderColor);
                        paint->parts[4].reset();
                        style.mod_grad.legacyParts &= ~(1u << 4);
                    }
                    if (prop.borderAlpha >= 0)
                    {
                        style.alpha[2] = BYTE(prop.borderAlpha);
                        paint->parts[5].reset();
                        style.mod_grad.legacyParts &= ~(1u << 5);
                    }
                    const double effectX = 8 * (scaledBorder ? m_scalex : 1) * style.objectScale / 100;
                    const double effectY = 8 * (scaledBorder ? m_scaley : 1) * style.objectScale / 100;
                    if (prop.border != KfxPaint::InheritedDecorationEffect)
                    {
                        if (style.nativeOutline && !style.nativeOutline->layers.empty() && !style.nativeOutline->layers.front().number)
                        {
                            auto outline = std::make_shared<KfxPaint::OutlineStyle>();
                            outline->layers.push_back(style.nativeOutline->layers.front());
                            style.nativeOutline = std::move(outline);
                        }
                        else style.nativeOutline.reset();
                        style.outlineWidthX = prop.border * effectX;
                        style.outlineWidthY = prop.border * effectY;
                    }
                    if (prop.shadow != KfxPaint::InheritedDecorationEffect)
                    {
                        style.shadowDepthX = prop.shadow * effectX;
                        style.shadowDepthY = prop.shadow * effectY;
                    }
                    if (prop.blur != KfxPaint::InheritedDecorationEffect)
                        style.fGaussianBlurX = style.fGaussianBlurY = prop.blur * style.objectScale / 100;
                    // Each paint span sees the interior of the same band. Only the outer ends have an outline.
                    for (unsigned index = 0; index < 2; ++index)
                    {
                        const auto& field = paint->parts[index];
                        if (field && !field->positioned)
                        {
                            auto local = std::make_shared<KfxPaint::Paint>(*field);
                            local->segment = 0;
                            paint->parts[index] = std::move(local);
                        }
                    }
                    style.mod_grad.paint = std::move(paint);
                    style.decoration.reset();
                    style.decorationBands.reset();
                    auto path = std::make_unique<EventBoxPath>(style, m_scalex, m_scaley, bounds);
                    path->AddContour(bounds, d.radius * sx, d.radius * sy, false);
                    path->isOpaqueBox = false;
                    path->m_style = style;
                    path->m_scrollGroup = selected.word->m_scrollGroup;
                    auto line = std::make_unique<CLine>();
                    line->m_width = line->m_ascent = line->m_descent = line->m_borderX = line->m_borderY = 0;
                    line->AddTail(path.get());
                    path.release();
                    m_decorationRuns[kind].push_back({std::move(line), run == start ? INT_MIN : selected.left,
                        stop == first ? INT_MAX : glyphs[stop].left, int(std::floor(bounds.top)),
                        (std::max)(int(std::floor(bounds.top)) + 1, int(std::ceil(bounds.bottom))),
                        prop.plane ? prop.plane == 2 : kind != 0});
                }
            }
        }
    }
}

void CSubtitle::CreateEventBox(int borderStyle, int time, bool scaledBorder)
{
    m_eventBox.clear();
    if ((m_boxMode < 0 ? borderStyle != 2 : m_boxMode == 0) || IsEmpty())
        return;

    if (!m_scrollContexts.empty())
    {
        struct Section { CWord* word; double left, top, right, bottom; };
        std::vector<Section> sections;
        int y = 0;
        for (auto lines = GetHeadPosition(); lines;)
        {
            auto* line = GetNext(lines);
            int x = LineLeft(*line, 0);
            const int height = line->m_ascent + line->m_descent;
            for (auto words = line->GetHeadPosition(); words;)
            {
                auto* word = line->GetNext(words);
                const int next = x + word->m_width;
                if (!word->m_fWhiteSpaceChar && !word->m_fLineBreak && !word->m_isRubyReading &&
                    (word->m_ktype != 3 || time >= word->m_kstart) && next > x)
                {
                    if (sections.empty() || sections.back().word->m_scrollGroup != word->m_scrollGroup)
                        sections.push_back({word, double(x), double(y), double(next), double(y+height)});
                    else
                    {
                        auto& section = sections.back();
                        section.left = (std::min)(section.left, double(x));
                        section.right = (std::max)(section.right, double(next));
                        section.bottom = y + height;
                    }
                }
                x = next;
            }
            y += height;
        }
        for (auto i = sections.rbegin(); i != sections.rend(); ++i)
            AddBoxRegion(*i->word, i->left, i->top, i->right, i->bottom, scaledBorder);
        return;
    }

    CWord* canonical = nullptr;
    double left = 0, right = 0;
    POSITION lines = GetHeadPosition();
    while (lines)
    {
        auto* line = GetNext(lines);
        const double x = LineLeft(*line, 0);
        left = (std::min)(left, x);
        right = (std::max)(right, x + line->m_width);
        if (canonical) continue;
        POSITION words = line->GetHeadPosition();
        while (words && !canonical)
        {
            auto* word = line->GetNext(words);
            if (!word->m_fWhiteSpaceChar && !word->m_fLineBreak && (word->m_ktype != 3 || time >= word->m_kstart))
                canonical = word;
        }
    }
    if (!canonical || right <= left || m_rect.Height() <= 0)
        return;

    AddBoxRegion(*canonical, left, 0, right, m_rect.Height(), scaledBorder);
}

void CSubtitle::AddBoxRegion(CWord& word, double left, double top, double right, double bottom, bool scaledBorder)
{
    auto& style = word.m_style;
    const double soft = style.softScale > 0 ? style.softScale : 100;
    const double sx = std::abs(style.fontScaleX) / soft * (scaledBorder ? m_scalex : 1) * 8;
    const double sy = std::abs(style.fontScaleY) / soft * (scaledBorder ? m_scaley : 1) * 8;
    const KfxPaint::BoxShape defaults;
    const auto& box = style.boxShape ? *style.boxShape : defaults;
    const auto bounded = [](double pixels) { return (std::min)(pixels, 8192.0); };
    const double edgeX = (std::max)(0., style.shadowDepthX) + style.outlineWidthX;
    const double edgeTop = (std::max)(0., style.shadowDepthY) + m_topborder;
    const double edgeBottom = (std::max)(0., style.shadowDepthY) + m_bottomborder;
    const KfxPaint::Rect rect{left - m_annotationLeft - edgeX - bounded(box.padding[0] * sx), top - edgeTop - bounded(box.padding[2] * sy),
        right + m_annotationRight + edgeX + bounded(box.padding[1] * sx), bottom + edgeBottom + bounded(box.padding[3] * sy)};
    const double radiusX = (std::min)(bounded(box.radius * sx), (rect.right - rect.left) / 2);
    const double radiusY = (std::min)(bounded(box.radius * sy), (rect.bottom - rect.top) / 2);
    const auto expand = [&](double x, double y) {
        return KfxPaint::Rect{rect.left-x, rect.top-y, rect.right+x, rect.bottom+y};
    };
    auto fill = std::make_unique<EventBoxPath>(style, m_scalex, m_scaley, rect);
    fill->m_scrollGroup = word.m_scrollGroup;
    fill->AddContour(rect, radiusX, radiusY, false);
    m_eventBox.push_back(std::move(fill));
    double x = 0, y = 0;
    if (style.boxRings)
        for (const auto& layer : style.boxRings->layers)
        {
            if (layer.x <= 0) continue;
            const double outerX = bounded(x + layer.x * sx);
            const double outerY = bounded(y + layer.x * sy);
            if (outerX == x && outerY == y) continue;
            auto ring = std::make_unique<EventBoxPath>(style, m_scalex, m_scaley, rect);
            ring->m_scrollGroup = word.m_scrollGroup;
            ring->AddContour(expand(outerX, outerY), radiusX + outerX, radiusY + outerY, false);
            if ((layer.paint[0] && layer.paint[0]->needsContour) || (layer.paint[1] && layer.paint[1]->needsContour))
                ring->SetRingBoundary();
            ring->AddContour(expand(x, y), radiusX + x, radiusY + y, true);
            auto& paint = ring->m_style;
            paint.mod_grad.clear();
            if (layer.color >= 0) paint.colors[3] = revcolor(layer.color);
            if (layer.inverseAlpha >= 0) paint.alpha[3] = BYTE(layer.inverseAlpha);
            if (layer.paint[0] || layer.paint[1])
            {
                auto sources = std::make_shared<KfxPaint::Sources>();
                sources->parts[6] = layer.paint[0];
                sources->parts[7] = layer.paint[1];
                paint.mod_grad.paint = std::move(sources);
            }
            m_eventBox.push_back(std::move(ring));
            x = outerX;
            y = outerY;
        }
}

void CSubtitle::ArrangeChat(STSStyle& style, int frameHeight)
{
    if (IsEmpty() || m_chat->messages.empty()) return;
    auto& chat = *m_chat;
    const int pad = chat.pad;
    const int oldHeight = m_rect.Height(), oldWidth = m_rect.Width();
    const int alignX = m_scrAlignment % 3;
    const int left = alignX == 1 ? 0 : alignX == 2 ? -chat.width / 2 : -chat.width;
    const int fontHeight = (std::max)(8, int(style.fontSize * m_scaley * 8));
    chat.headerHeight = chat.title.IsEmpty() ? pad : fontHeight + pad * 2;
    struct Row { CLine* line; int top; };
    std::vector<std::vector<Row>> messageRows(chat.messages.size());
    int originalY = 0;
    for (auto at = GetHeadPosition(); at;)
    {
        auto* line = GetNext(at);
        if (!line->IsEmpty())
        {
            const auto group = line->GetHead()->m_scrollGroup;
            if (group && group <= messageRows.size())
                messageRows[group - 1].push_back({line, originalY});
        }
        originalY += line->m_ascent + line->m_descent;
    }
    auto labels = std::make_unique<CLine>();
    labels->m_width = chat.width;
    labels->m_ascent = labels->m_descent = labels->m_borderX = labels->m_borderY = 0;
    STSStyle shapes(style);
    shapes.fontAngleX = shapes.fontAngleY = shapes.fontAngleZ = 0;
    shapes.fontShiftX = shapes.fontShiftY = shapes.mod_z = 0;
    shapes.mod_distort = MOD_DISTORT();
    shapes.mod_grad.clear();
    shapes.mod_jitter = MOD_JITTER();
    const auto rect = [&](KfxPaint::Rect bounds, double rad, DWORD color, BYTE inverseAlpha, unsigned group,
                          double thickness = 0., int receipt = 0) {
        auto shape = std::make_unique<EventBoxPath>(shapes, m_scalex, m_scaley, bounds);
        shape->m_style.colors[3] = color;
        shape->m_style.alpha[3] = inverseAlpha;
        shape->m_scrollGroup = group;
        shape->m_chatReceipt = receipt;
        shape->AddContour(bounds, rad, rad, false);
        if (thickness > 0 && bounds.right - bounds.left > thickness * 2 && bounds.bottom - bounds.top > thickness * 2)
            shape->AddContour({bounds.left + thickness, bounds.top + thickness,
                bounds.right - thickness, bounds.bottom - thickness}, rad - thickness, rad - thickness, true);
        m_eventBox.push_back(std::move(shape));
    };
    const auto label = [&](const CStringW& text, int x, int y, DWORD color, BYTE inverseAlpha, unsigned group) {
        STSStyle face(shapes);
        face.fontSize = fontHeight * 6.;
        face.colors[0] = color;
        face.alpha[0] = inverseAlpha;
        face.outlineWidthX = face.outlineWidthY = face.shadowDepthX = face.shadowDepthY = 0;
        face.borderStyle = 0;
        auto word = std::make_unique<CText>(face, text, 0, 0, 0, m_scalex, m_scaley);
        word->m_scrollGroup = group;
        word->PlaceLayout(CPoint(x, y - originalY + word->m_ascent), 1, 0, 0, 0);
        word->m_width = 0;
        labels->AddTail(word.get());
        word.release();
    };
    int y = chat.headerHeight + pad;
    for (size_t i = 0; i < messageRows.size(); ++i)
    {
        auto& message = chat.messages[i];
        message.start = chat.AppearanceTime(i);
        message.top = y;
        if (messageRows[i].empty()) { message.bottom = y; continue; }
        int width = 0;
        for (const auto& row : messageRows[i]) width = (std::max)(width, row.line->m_width);
        const auto& skin = message.skin;
        const int border = (std::min)(pad * 2, int(skin.border * m_scalex * 8));
        const int bubbleWidth = (std::min)(chat.width - pad * 2, width + (pad + border) * 2);
        const int x = message.right ? chat.width - pad - bubbleWidth : pad;
        y += pad + border;
        if (message.showName && !message.name.IsEmpty())
        {
            label(message.name, x + pad + border, y, message.colors[1], message.alpha[1], unsigned(i + 1));
            y += fontHeight;
        }
        for (const auto& row : messageRows[i])
        {
            for (auto words = row.line->GetHeadPosition(); words;)
                row.line->GetNext(words)->OffsetLayout(CPoint(x + pad + border, y - row.top));
            row.line->m_width = chat.width;
            row.line->m_horizontalAnchor = -1;
            y += row.line->m_ascent + row.line->m_descent;
        }
        y += pad + border;
        message.bottom = y;
        const KfxPaint::Rect bubble{double(left + x), double(message.top), double(left + x + bubbleWidth), double(y)};
        if (message.right && message.receipt > 0)
        {
            // Small paired strokes live in the bubble's padding.
            const int right = int(bubble.right) - pad / 2;
            const int bottom = y - pad / 3;
            const auto check = [&](int dx, int stage) {
                const int length = (std::max)(8, pad / 3);
                const int weight = (std::max)(6, pad / 10);
                const int px = right - dx;
                auto draw = std::make_unique<EventBoxPath>(shapes, m_scalex, m_scaley, bubble);
                draw->AddPolygon({{double(px-2*length),double(bottom-length)}, {double(px-length),double(bottom)},
                    {double(px),double(bottom-2*length)}, {double(px-weight),double(bottom-2*length-weight)},
                    {double(px-length),double(bottom-weight)}, {double(px-2*length+weight),double(bottom-length-weight)}});
                draw->m_style.colors[3] = message.colors[0];
                draw->m_style.alpha[3] = message.alpha[0];
                draw->m_scrollGroup = unsigned(i + 1);
                draw->m_chatReceipt = stage;
                m_eventBox.push_back(std::move(draw));
            };
            if (message.receipt == 2) check(pad / 4, 2);
            check(0, 1);
        }
        if (border)
            rect(bubble, pad, skin.borderColor >= 0 ? revcolor(skin.borderColor) : 0,
                BYTE(skin.borderAlpha >= 0 ? skin.borderAlpha : 0), unsigned(i + 1), border);
        rect(bubble, pad, message.colors[2], message.alpha[2], unsigned(i + 1));
        y += pad;
    }
    chat.viewport = (std::max)(pad * 2, (std::min)(int(frameHeight * .68), y - chat.headerHeight));
    const int height = chat.headerHeight + chat.viewport;
    const DWORD panel = style.colors[3] & 0xffffff;
    const bool dark = ((panel & 255) + ((panel >> 8) & 255) + ((panel >> 16) & 255)) < 384;
    if (!chat.title.IsEmpty())
    {
        label(chat.title, pad * 2, pad, chat.headerColor >= 0 ? revcolor(chat.headerColor) :
            dark ? 0xffffff : 0, 0, 0);
        rect({double(left), 0, double(left + chat.width), double(chat.headerHeight)}, pad,
            chat.headerBackground >= 0 ? revcolor(chat.headerBackground) : dark ? 0 : 0xffffff, 0, 0);
    }
    rect({double(left), 0, double(left + chat.width), double(height)}, pad, panel, style.alpha[3], 0);
    if (!labels->IsEmpty()) { AddTail(labels.get()); labels.release(); }
    const int dx = chat.width - oldWidth, dy = height - oldHeight;
    const int xShift = alignX == 1 ? 0 : alignX == 2 ? dx / 2 : dx;
    const int yShift = m_scrAlignment <= 3 ? dy : m_scrAlignment <= 6 ? dy / 2 : 0;
    m_rect.left -= xShift;
    m_rect.right += dx - xShift;
    m_rect.top -= yShift;
    m_rect.bottom += dy - yShift;
    m_textWidth = chat.width;
}

namespace
{
unsigned FirstScalar(const CStringW& text)
{
    int index = 0;
    if (text.IsEmpty()) return 0;
    const unsigned first = text[index++];
    if (first >= 0xd800 && first <= 0xdbff && index < text.GetLength())
    {
        const unsigned second = text[index];
        if (second >= 0xdc00 && second <= 0xdfff)
            return 0x10000 + ((first - 0xd800) << 10) + second - 0xdc00;
    }
    return first;
}

bool CoreCjk(unsigned c)
{
    return (c >= 0x3040 && c <= 0x30ff) || (c >= 0x31f0 && c <= 0x31ff) ||
        (c >= 0x3400 && c <= 0x9fff) || (c >= 0xf900 && c <= 0xfaff) ||
        (c >= 0x1100 && c <= 0x11ff) || (c >= 0x3130 && c <= 0x318f) ||
        (c >= 0xac00 && c <= 0xd7af) || (c >= 0x20000 && c <= 0x323af);
}

bool Myanmar(unsigned c)
{
    return (c >= 0x1000 && c <= 0x109f) || (c >= 0xa9e0 && c <= 0xa9ff) ||
        (c >= 0xaa60 && c <= 0xaa7f);
}

bool CjkVerticalForm(unsigned c)
{
    return CoreCjk(c) || (c >= 0x3000 && c <= 0x303f) ||
        (c >= 0xfe10 && c <= 0xfe4f) || (c >= 0xff01 && c <= 0xff65);
}

enum class MyanmarPart { Other, Base, Mark, Asat, Stack, Join };

MyanmarPart MyanmarClass(unsigned c)
{
    if (c == 0x103a) return MyanmarPart::Asat;
    if (c == 0x1039) return MyanmarPart::Stack;
    if (c == 0x200c || c == 0x200d) return MyanmarPart::Join;
    if ((c >= 0x1000 && c <= 0x1021) || (c >= 0x1023 && c <= 0x1027) ||
        c == 0x1029 || c == 0x102a || c == 0x103f || c == 0x104e)
        return MyanmarPart::Base;
    if ((c >= 0x102b && c <= 0x103e) || (c >= 0x1056 && c <= 0x1059) ||
        (c >= 0x1060 && c <= 0x109d) || (c >= 0xaa7b && c <= 0xaa7d))
        return MyanmarPart::Mark;
    return MyanmarPart::Other;
}

bool MyanmarContinuation(const std::vector<ShapedWord*>& words, size_t at)
{
    const auto& current = words[at]->Text();
    const auto& previous = words[at - 1]->Text();
    const auto next = MyanmarClass(FirstScalar(current));
    if (next == MyanmarPart::Other) return false;
    if (next != MyanmarPart::Base) return true;
    const auto last = MyanmarClass(previous[previous.GetLength() - 1]);
    if (last == MyanmarPart::Stack || last == MyanmarPart::Join) return true;
    if (last == MyanmarPart::Other) return false;
    // An asat can follow tone marks on a final consonant in a later cluster.
    for (size_t i = at; i < words.size() && words[i]; ++i)
    {
        const auto& text = words[i]->Text();
        for (int j = i == at ? 1 : 0; j < text.GetLength(); ++j)
        {
            const auto part = MyanmarClass(text[j]);
            if (part == MyanmarPart::Asat) return true;
            if (part != MyanmarPart::Mark && part != MyanmarPart::Join) return false;
        }
    }
    return false;
}

struct InkBox
{
    double left = 0, top = 0, right = 0, bottom = 0;
    bool valid = false;
    void Add(double x, double y)
    {
        if (!valid) { left = right = x; top = bottom = y; valid = true; }
        else
        {
            left = (std::min)(left, x);
            right = (std::max)(right, x);
            top = (std::min)(top, y);
            bottom = (std::max)(bottom, y);
        }
    }
    void Add(const InkBox& b, double x = 0, double y = 0)
    {
        if (!b.valid) return;
        Add(b.left + x, b.top + y);
        Add(b.right + x, b.bottom + y);
    }
    void Move(double x, double y) { left += x; right += x; top += y; bottom += y; }
};

InkBox WordInk(const CWord& word, bool includeStroke)
{
    InkBox box;
    if (word.m_fWhiteSpaceChar) return box;
    if (const auto* shaped = dynamic_cast<const ShapedWord*>(&word))
        shaped->OutlinePoints([&](RenderGeometry::Point p) { box.Add(p.x, p.y); });
    else
    {
        box.Add(0, 0);
        box.Add(word.m_width, word.m_ascent + word.m_descent);
    }
    if (includeStroke && box.valid)
    {
        const auto& style = word.m_style;
        double x = style.outlineWidthX + 4, y = style.outlineWidthY + 4;
        if (style.nativeOutline)
            for (const auto& layer : style.nativeOutline->layers)
                if (layer.number) { x += layer.x; y += layer.y; }
        box.left -= x + (std::max)(0., -style.shadowDepthX);
        box.right += x + (std::max)(0., style.shadowDepthX);
        box.top -= y + (std::max)(0., -style.shadowDepthY);
        box.bottom += y + (std::max)(0., style.shadowDepthY);
    }
    return box;
}

struct VerticalUnit
{
    size_t first, last;
    double left, top, width, height, gap;
    bool sideways, canBreak;
};

VerticalUnit MeasureVerticalUnit(const std::vector<ShapedWord*>& words, size_t start, int preferred, double spacing)
{
    const auto c = FirstScalar(words[start]->Text());
    const int profile = preferred ? preferred : CjkVerticalForm(c) ? 1 : Myanmar(c) ? 3 : 2;
    const auto stopped = words[start]->m_verticalStopGroup;
    const bool sideways = !stopped && profile == 1 && c >= 0x21 && c != 0xa0 && !CjkVerticalForm(c) && !Myanmar(c);
    size_t end = start + 1;
    if (stopped)
    {
        while (end < words.size() && words[end] &&
                words[end]->m_verticalStopGroup == stopped &&
                words[end]->m_rubyGroup == words[start]->m_rubyGroup)
            ++end;
    }
    else
    {
        while (end < words.size() && words[end] && !words[end]->m_verticalStopGroup &&
                words[end - 1]->SameClusterFollows()) ++end;
        if (Myanmar(c))
            while (end < words.size() && words[end] && !words[end]->m_verticalStopGroup &&
                    words[end]->m_rubyGroup == words[start]->m_rubyGroup &&
                    (words[end - 1]->SameClusterFollows() || MyanmarContinuation(words, end)))
                ++end;
    }
    InkBox ink;
    double emX = 1, emY = 1, pen = 0;
    for (size_t i = start; i < end; ++i)
    {
        const auto& word = *words[i];
        emX = (std::max)(emX, word.m_style.fontSize / 8 * word.m_style.fontScaleX / 100);
        emY = (std::max)(emY, word.m_style.fontSize / 8 * word.m_style.fontScaleY / 100);
        word.OutlinePoints([&](RenderGeometry::Point p) {
            p.x += pen;
            if (sideways) p = {-p.y, p.x};
            ink.Add(p.x, p.y);
        });
        pen += word.m_width;
    }
    if (stopped && pen > 0)
    {
        ink.left = (std::min)(ink.left, 0.);
        ink.right = (std::max)(ink.right, pen);
    }
    const double width = (std::max)(ink.right - ink.left, emX * (stopped ? .4 : profile == 1 ? 1. : profile == 2 ? .4 : .65));
    double height = (std::max)(ink.bottom - ink.top, emY * (stopped || profile == 1 ? 1. : profile == 2 ? .36 : .55));
    if (!stopped && !ink.valid && profile != 1) height = (std::max)(height, (std::min)(pen, emY * .6));
    const double gap = (std::max)(-.9 * height, spacing + emY * (stopped || profile == 1 ? 0. : profile == 2 ? .14 : .18));
    return {start, end, (ink.left + ink.right - width) / 2, (ink.top + ink.bottom - height) / 2,
        width, height, gap, sideways, stopped || profile != 2 || words[end - 1]->m_wrapAfter};
}

struct VerticalGlyph
{
    CWord* word;
    double x, y;
    bool sideways;
    double scaleY = 1;
};

InkBox VerticalInk(const VerticalGlyph& glyph)
{
    auto bounds = WordInk(*glyph.word, true);
    if (glyph.sideways)
        bounds = {-bounds.bottom, bounds.left, -bounds.top, bounds.right, bounds.valid};
    bounds.top *= glyph.scaleY;
    bounds.bottom *= glyph.scaleY;
    bounds.Move(glyph.x, glyph.y);
    return bounds;
}
}

void CSubtitle::PlaceHorizontalRuby()
{
    PROFILE_RENDER_STAGE(NativeLayout);
    struct Line
    {
        CLine* words;
        int y;
        bool strict = false, reserve = false;
        std::vector<InkBox> occupied;
    };
    std::vector<Line> lines;
    int lineY = 0;
    const int alignX = m_scrAlignment % 3;
    const int alignY = m_scrAlignment <= 3 ? 2 : m_scrAlignment <= 6 ? 1 : 0;
    const int oldWidth = m_textWidth;
    for (auto next = GetHeadPosition(); next;)
    {
        auto* line = GetNext(next);
        lines.push_back({line, lineY, false, false, {}});
        lineY += line->m_ascent + line->m_descent;
    }
    for (size_t row = 0; row < lines.size(); ++row)
    {
        auto& info = lines[row];
        auto& line = *info.words;
        struct RubyPaint { std::vector<std::unique_ptr<CWord>>* words; InkBox bounds; double x, y; size_t side; };
        std::vector<RubyPaint> readings;
        InkBox lastSide[2];
        double pen = 0, shift = 0;
        for (auto next = line.GetHeadPosition(); next;)
        {
            const auto first = next;
            auto* word = line.GetNext(next);
            if (!word->m_rubyGroup)
            {
                if (shift) word->PlaceLayout(CPoint(LONG(std::lround(shift)), 0), 1, 0, 0, 0);
                auto area = WordInk(*word, true);
                area.Move(pen + shift, line.m_ascent - word->m_ascent);
                if (area.valid) info.occupied.push_back(area);
                pen += word->m_width;
                continue;
            }
            auto& group = m_rubyGroups[word->m_rubyGroup - 1];
            const auto& options = group.options;
            info.strict |= options.placement == 2;
            info.reserve |= options.placement == 1;
            struct Slot { POSITION position; CWord* word; double x; };
            std::vector<Slot> base{{first, word, 0}};
            double baseWidth = word->m_width;
            for (; next && line.GetAt(next)->m_rubyGroup == word->m_rubyGroup;)
            {
                const auto position = next;
                auto* glyph = line.GetNext(next);
                base.push_back({position, glyph, baseWidth});
                baseWidth += glyph->m_width;
            }
            InkBox baseInk, baseBand;
            for (const auto& glyph : base)
            {
                const double y = line.m_ascent - glyph.word->m_ascent;
                baseInk.Add(WordInk(*glyph.word, false), glyph.x, y);
                baseBand.Add(WordInk(*glyph.word, true), glyph.x, y);
            }
            const double em = word->m_style.fontSize * word->m_style.fontScaleY / 800;
            const bool manual = options.UsesManualPosition();
            const double xScale = m_scalex * word->m_style.fontScaleX * .08;
            const double yScale = m_scaley * word->m_style.fontScaleY * .08;
            const bool legacy = manual && options.legacyPosition;
            const double gap = (std::max)(8., em * .04) + ((!manual || legacy) && options.autoGap ? em * .04 : 0);
            const double manualX = options.offsetX * (legacy ? m_scalex * 8 : xScale);
            const double manualY = -options.offsetY * (legacy ? m_scaley * 8 : yScale);
            const double marginAlong = options.marginX * xScale;
            const double marginAway = options.marginY * yScale;
            const bool lower = options.outward && lines.size() == 2 ? row != 0 :
                legacy && manualY > (baseBand.bottom - baseBand.top) * .5;
            bool normalBelow = lower;
            std::vector<RubyPaint> pending;
            double room = 0;
            for (size_t reading = 0; reading < group.annotations.size(); ++reading)
            {
                auto& glyphs = group.annotations[reading];
                if (glyphs.empty() || !baseInk.valid) continue;
                auto measure = [&](bool stroke) {
                    InkBox bounds;
                    double width = 0;
                    for (const auto& glyph : glyphs)
                    {
                        bounds.Add(WordInk(*glyph, stroke), width, -glyph->m_ascent);
                        width += glyph->m_width;
                    }
                    return bounds;
                };
                auto ink = measure(false);
                const double available = baseInk.right - baseInk.left;
                if (options.style == 2 && available > 0 && ink.right - ink.left > available)
                {
                    const double fit = available / (ink.right - ink.left);
                    for (auto& glyph : glyphs)
                    {
                        glyph->m_style.fontScaleX *= fit;
                        glyph->m_width = int(std::lround(glyph->m_width * fit));
                    }
                    ink = measure(false);
                }
                auto band = measure(true);
                if (!band.valid) continue;
                const size_t side = lower ^ (reading != 0);
                const double x = pen + shift + (baseInk.left + baseInk.right - ink.left - ink.right) / 2 +
                    (manual ? manualX : marginAlong);
                const double attach = side ? baseBand.bottom + gap - band.top : baseBand.top - gap - band.bottom;
                double y = attach + (side ? marginAway : -marginAway);
                if (legacy) y = attach + (side ? (std::max)(0., manualY) : (std::min)(0., manualY));
                else if (manual) y = attach + (reading && normalBelow == bool(side) ? -manualY : manualY);
                band.Move(x, y);
                const size_t resolvedSide = manual && !legacy ?
                    size_t(band.top + band.bottom > baseBand.top + baseBand.bottom) : side;
                if (!reading) normalBelow = resolvedSide != 0;
                if (lastSide[resolvedSide].valid)
                    room = (std::max)(room, lastSide[resolvedSide].right + (std::max)(8., em * .04) - band.left);
                pending.push_back({&glyphs, band, x, y, resolvedSide});
            }
            shift += room;
            for (auto& reading : pending)
            {
                reading.x += room;
                reading.bounds.Move(room, 0);
                lastSide[reading.side] = reading.bounds;
                info.occupied.push_back(reading.bounds);
                readings.push_back(reading);
            }
            baseBand.Move(pen + shift, 0);
            if (baseBand.valid) info.occupied.push_back(baseBand);
            double durationWidth = 0;
            for (const auto& timing : group.baseTiming) durationWidth += timing.width;
            for (const auto& glyph : base)
            {
                auto& current = *glyph.word;
                current.PlaceLayout(CPoint(LONG(std::lround(shift)), 0), 1, 0, 0, 0);
                const int advance = current.m_width;
                if (durationWidth <= 0 || advance <= 0) continue;
                double begin = 0;
                for (size_t index = 0; index < group.baseTiming.size(); ++index)
                {
                    const auto& timing = group.baseTiming[index];
                    const double end = begin + timing.width * baseWidth / durationWidth;
                    const double startInWord = begin - glyph.x, endInWord = end - glyph.x;
                    begin = end;
                    if (endInWord <= 0 || startInWord >= advance) continue;
                    const bool last = endInWord >= advance - .01;
                    std::unique_ptr<CWord> copy(last ? nullptr : current.Copy());
                    auto& slice = copy ? *copy : current;
                    slice.m_ktype = timing.type;
                    slice.m_kstart = timing.start;
                    slice.m_kend = timing.end;
                    slice.ClipRubyCoverage(startInWord <= 0 ? INT_MIN : int(std::lround(startInWord)),
                        last ? INT_MAX : int(std::lround(endInWord)));
                    if (copy)
                    {
                        slice.m_width = 0;
                        line.InsertBefore(glyph.position, copy.get());
                        copy.release();
                    }
                }
            }
            pen += baseWidth;
        }
        line.m_width = int(std::lround(pen + shift));
        for (const auto& reading : readings)
        {
            double x = reading.x;
            for (const auto& source : *reading.words)
            {
                auto glyph = std::unique_ptr<CWord>(source->Copy());
                glyph->PlaceLayout(CPoint(LONG(std::lround(x - pen)),
                    LONG(std::lround(reading.y - line.m_ascent))), 1, 0, 0, 0);
                x += glyph->m_width;
                glyph->m_width = 0;
                line.AddTail(glyph.get());
                glyph.release();
            }
        }
    }
    m_textWidth = 0;
    for (const auto& line : lines) m_textWidth = (std::max)(m_textWidth, line.words->m_width);
    const int widthAdded = m_textWidth - oldWidth;
    const int widthShift = alignX == 1 ? 0 : alignX == 2 ? widthAdded / 2 : widthAdded;
    m_rect.left -= widthShift;
    m_rect.right += widthAdded - widthShift;
    InkBox previous, all, reserved;
    int added = 0;
    for (size_t index = 0; index < lines.size(); ++index)
    {
        auto& line = lines[index];
        const int x = LineLeft(*line.words, 0);
        for (auto& box : line.occupied) box.Move(x, line.y + added);
        double separation = 0;
        if (index > 0)
        {
            const bool strict = line.strict || lines[index - 1].strict || line.reserve || lines[index - 1].reserve;
            for (const auto& box : line.occupied)
            {
                if (strict && previous.valid)
                    separation = (std::max)(separation, previous.bottom - box.top + 8);
                else if (!strict)
                    for (const auto& before : lines[index - 1].occupied)
                        if (before.right > box.left && before.left < box.right)
                            separation = (std::max)(separation, before.bottom - box.top + 8);
            }
        }
        previous = {};
        const int step = int(std::ceil(separation));
        if (step > 0)
        {
            lines[index - 1].words->m_descent += step;
            added += step;
        }
        for (auto& box : line.occupied)
        {
            box.Move(0, step);
            previous.Add(box);
            all.Add(box);
            if (line.reserve) reserved.Add(box);
        }
    }
    const int top = int(std::ceil((std::max)(0., -reserved.top)));
    const int bottom = int(std::ceil((std::max)(0., reserved.bottom - (lineY + added))));
    if (lines.empty()) return;
    lines.front().words->m_ascent += top;
    lines.back().words->m_descent += bottom;
    added += top + bottom;
    const int heightShift = alignY == 2 ? added : alignY == 1 ? added / 2 : 0;
    m_rect.top -= heightShift;
    m_rect.bottom += added - heightShift;
    if (all.valid)
    {
        const int baseLeft = alignX == 1 ? 0 : alignX == 2 ? -m_rect.Width() / 2 : -m_rect.Width();
        m_annotationLeft = int(std::ceil((std::max)(0., baseLeft - all.left)));
        m_annotationRight = int(std::ceil((std::max)(0., all.right - (baseLeft + m_rect.Width()))));
        m_topborder = (std::max)(m_topborder, int(std::ceil(-all.top - top)));
        m_bottomborder = (std::max)(m_bottomborder, int(std::ceil(all.bottom + top - (lineY + added))));
    }
}

bool CSubtitle::SameColumnWidths(const SemanticColumns::GroupWidths* shared) const
{
    for (const auto& block : m_columnBlocks)
    {
        const unsigned group = block->group - 1;
        const std::vector<double> empty;
        const auto& before = m_appliedColumns ? (*m_appliedColumns)[group] : empty;
        const auto& now = shared ? (*shared)[group] : empty;
        if (before != now) return false;
    }
    return true;
}

void CSubtitle::ArrangeColumns(const SemanticColumns::GroupWidths* shared)
{
    PROFILE_RENDER_STAGE(NativeLayout);
    struct Cell
    {
        size_t first, last;
        unsigned block, column;
        double start, end, left, right;
    };
    struct Row
    {
        CLine* line;
        std::vector<CWord*> words;
        std::vector<Cell> cells;
        double width = 0;
    };
    struct Table
    {
        std::vector<double> widths, offsets;
        double left = 1e9, width = 0;
    };
    std::vector<Table> tables(m_columnBlocks.size());
    for (size_t i = 0; i < tables.size(); ++i) tables[i].widths.resize(m_columnBlocks[i]->columns.size());
    std::vector<Row> rows;
    for (auto next = GetHeadPosition(); next;)
    {
        auto* line = GetNext(next);
        rows.push_back({line, {}, {}});
        auto& row = rows.back();
        for (auto pos = line->GetHeadPosition(); pos;)
            row.words.push_back(line->GetNext(pos));
        for (size_t i = 0; i < row.words.size();)
        {
            const auto id = row.words[i]->m_columnCell;
            if (!id)
            {
                row.width += row.words[i++]->m_width;
                continue;
            }
            Cell cell{i, i, (id >> 16) - 1, id & 0xffff, row.width, row.width, row.width, row.width};
            for (; i < row.words.size() && row.words[i]->m_columnCell == id; ++i)
            {
                const auto& word = *row.words[i];
                const auto ink = WordInk(word, false);
                if (ink.valid)
                {
                    cell.left = (std::min)(cell.left, row.width + ink.left);
                    cell.right = (std::max)(cell.right, row.width + ink.right);
                }
                row.width += word.m_width;
            }
            cell.last = i;
            cell.end = row.width;
            cell.right = (std::max)(cell.right, row.width);
            auto& table = tables[cell.block];
            table.left = (std::min)(table.left, cell.start);
            table.widths[cell.column] = (std::max)(table.widths[cell.column], cell.right - cell.left);
            row.cells.push_back(cell);
        }
    }
    m_measuredColumns = std::make_unique<SemanticColumns::GroupWidths>();
    for (size_t i = 0; i < tables.size(); ++i)
    {
        auto& measured = (*m_measuredColumns)[m_columnBlocks[i]->group - 1];
        const auto& widths = tables[i].widths;
        if (measured.size() < widths.size()) measured.resize(widths.size());
        for (size_t column = 0; column < widths.size(); ++column)
            measured[column] = (std::max)(measured[column], widths[column]);
    }
    if (shared) m_appliedColumns = std::make_unique<SemanticColumns::GroupWidths>(*shared);
    for (size_t i = 0; i < tables.size(); ++i)
    {
        auto& table = tables[i];
        const auto& block = *m_columnBlocks[i];
        const auto& measured = (*m_measuredColumns)[block.group - 1];
        table.widths = measured;
        if (shared)
        {
            const auto& group = (*shared)[block.group - 1];
            if (table.widths.size() < group.size()) table.widths.resize(group.size());
            for (size_t column = 0; column < group.size(); ++column)
                table.widths[column] = (std::max)(table.widths[column], group[column]);
        }
        for (size_t column = 0; column < table.widths.size(); ++column)
        {
            table.offsets.push_back(table.width);
            table.width += table.widths[column];
            if (column + 1 < table.widths.size())
                table.width += (column < block.columns.size() ? block.columns[column].spacing : 1) * m_scalex * 8;
        }
    }
    const int oldWidth = m_textWidth;
    m_textWidth = 0;
    for (auto& row : rows)
    {
        double shift = 0, room = 0;
        size_t i = 0;
        const auto move = [&](size_t through, double offset) {
            const auto x = LONG(std::lround(offset));
            for (; i < through; ++i)
                if (x) row.words[i]->PlaceLayout(CPoint(x, 0), 1, 0, 0, 0);
        };
        for (size_t j = 0; j < row.cells.size(); ++j)
        {
            const auto& cell = row.cells[j];
            const auto& table = tables[cell.block];
            const auto& column = m_columnBlocks[cell.block]->columns[cell.column];
            const double fraction = column.alignment == 1 ? 0. : column.alignment == 2 ? .5 : 1.;
            const double alignment = (table.widths[cell.column] - (cell.right - cell.left)) * fraction;
            move(cell.first, shift);
            move(cell.last, shift + table.left + table.offsets[cell.column] + alignment - cell.left);
            if (j + 1 == row.cells.size() || row.cells[j + 1].block != cell.block)
            {
                room = (std::max)(room, shift + table.left + table.width);
                shift += table.left + table.width - cell.end;
            }
        }
        move(row.words.size(), shift);
        row.line->m_width = int(std::ceil((std::max)(room, row.width + shift)));
        m_textWidth = (std::max)(m_textWidth, row.line->m_width);
    }
    const int added = m_textWidth - oldWidth;
    const int align = m_scrAlignment % 3;
    const int shift = align == 1 ? 0 : align == 2 ? added / 2 : added;
    m_rect.left -= shift;
    m_rect.right += added - shift;
}

bool CSubtitle::MakeVerticalLines(int maxHeight, CSize& bounds)
{
    if (m_curveShapeFailed || m_words.IsEmpty()) return false;
    PROFILE_RENDER_STAGE(NativeLayout);
    std::vector<ShapedWord*> words;
    int directionScore = 0, firstDirection = 0;
    for (auto pos = m_words.GetHeadPosition(); pos;)
    {
        auto* word = m_words.GetNext(pos);
        auto* shaped = dynamic_cast<ShapedWord*>(word);
        if (!word->m_fLineBreak && !shaped) return false;
        words.push_back(shaped);
        if (!shaped) continue;
        const unsigned c = FirstScalar(shaped->Text());
        const bool latin = (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
            (c >= 0xc0 && c <= 0x2af);
        const int strength = CoreCjk(c) ? 1 : Myanmar(c) || latin ? -1 : 0;
        directionScore += strength;
        if (!firstDirection) firstDirection = strength;
    }
    if (words.size() > 8192) return false;
    const bool leftward = m_verticalDirection ? m_verticalDirection == 1 :
        directionScore > 0 || (!directionScore && firstDirection > 0);

    struct Column { size_t first, last; double width, height; int anchor; };
    std::vector<VerticalUnit> units;
    std::vector<Column> columns;
    const auto boundSpacing = [](double value) {
        return (std::max)(-65536., (std::min)(65536., value));
    };
    const auto extra = boundSpacing(m_verticalSpacing * m_scaley * m_curveScale * 8);
    const auto columnGap = boundSpacing(m_verticalColumnGap * m_scalex * m_curveScale * 8);
    const auto gapAfter = [&](size_t at) { return (std::max)(units[at].gap, units[at + 1].gap); };
    for (size_t start = 0; start < words.size();)
    {
        if (!words[start]) { ++start; continue; }
        const size_t begin = units.size();
        const auto logical = words[start]->m_logicalLine;
        const auto selected = m_lineAlignment.find(logical);
        const int alignment = selected != m_lineAlignment.end() ? selected->second.full :
            m_verticalAnchor ? m_verticalAnchor : m_scrAlignment;
        for (; start < words.size() && words[start];)
        {
            units.push_back(MeasureVerticalUnit(words, start, m_verticalProfile, extra));
            start = units.back().last;
        }

        size_t first = begin;
        while (first < units.size())
        {
            size_t last = first, legal = first;
            double width = 0, height = 0;
            for (; last < units.size(); ++last)
            {
                const auto candidate = height + units[last].height + (last == first ? 0 : gapAfter(last - 1));
                const auto group = words[units[last].first]->m_rubyGroup;
                if (last > first && m_wrapStyle != 2 &&
                    (!group || words[units[last - 1].first]->m_rubyGroup != group))
                {
                    double occupied = candidate;
                    if (group)
                        for (size_t i = last + 1; i < units.size() && words[units[i].first]->m_rubyGroup == group; ++i)
                            occupied += gapAfter(i - 1) + units[i].height;
                    if (occupied > maxHeight) break;
                }
                height = candidate;
                width = (std::max)(width, units[last].width);
                if ((units[last].canBreak || group) &&
                    (!group || last + 1 == units.size() || words[units[last + 1].first]->m_rubyGroup != group))
                    legal = last + 1;
            }
            if (last < units.size() && legal > first && legal < last)
            {
                last = legal;
                width = height = 0;
                for (size_t i = first; i < last; ++i)
                {
                    height += units[i].height + (i == first ? 0 : gapAfter(i - 1));
                    width = (std::max)(width, units[i].width);
                }
            }
            columns.push_back({first, last, width, height, alignment});
            first = last;
        }
    }
    if (columns.empty()) return false;
    const auto advanceColumn = [&](double width) { return (std::max)(width * .1, width + columnGap); };
    double width = 0, height = 0;
    for (size_t i = 0; i < columns.size(); ++i)
    {
        width += i + 1 == columns.size() ? columns[i].width : advanceColumn(columns[i].width);
        height = (std::max)(height, columns[i].height);
    }
    if (width > 4000000 || height > 4000000) return false;
    struct ColumnPlan
    {
        std::vector<VerticalGlyph> glyphs;
        InkBox band;
        bool strict = false;
    };
    std::vector<ColumnPlan> plans;
    double columnStart = 0;
    for (const auto& column : columns)
    {
        plans.emplace_back();
        auto& plan = plans.back();
        const int horizontal = column.anchor % 3;
        const double fx = horizontal == 1 ? 0 : horizontal == 2 ? .5 : 1;
        const double fy = column.anchor <= 3 ? 1 : column.anchor <= 6 ? .5 : 0;
        const double columnX = leftward ? width - columnStart - column.width : columnStart;
        double y = fy * (height - column.height);
        for (size_t i = column.first; i < column.last; ++i)
        {
            const auto& unit = units[i];
            const double x = columnX + fx * (column.width - unit.width) - unit.left;
            double pen = 0;
            for (size_t j = unit.first; j < unit.last; ++j)
            {
                plan.glyphs.push_back({words[j], x + (unit.sideways ? 0 : pen),
                    y - unit.top + (unit.sideways ? pen : 0), unit.sideways});
                pen += words[j]->m_width;
            }
            y += unit.height + (i + 1 == column.last ? 0 : gapAfter(i));
        }
        columnStart += advanceColumn(column.width);
    }
    double columnShift = 0;
    InkBox block, previous;
    bool reserve = false, previousStrict = false;
    if (!m_rubyGroups.empty())
        for (auto& plan : plans)
        {
            InkBox lastRead[2];
            const size_t baseCount = plan.glyphs.size();
            for (size_t start = 0; start < baseCount;)
            {
                const auto groupId = plan.glyphs[start].word->m_rubyGroup;
                size_t end = start + 1;
                if (groupId)
                    while (end < baseCount && plan.glyphs[end].word->m_rubyGroup == groupId) ++end;
                InkBox base;
                for (size_t i = start; i < end; ++i) base.Add(VerticalInk(plan.glyphs[i]));
                plan.band.Add(base);
                const auto* baseWord = plan.glyphs[start].word;
                start = end;
                if (!groupId || !base.valid) continue;
                auto& group = m_rubyGroups[groupId - 1];
                const auto& options = group.options;
                reserve |= options.placement == 1;
                plan.strict |= options.placement == 1 || options.placement == 2;
                const double em = baseWord->m_style.fontSize * baseWord->m_style.fontScaleX / 800;
                const bool manual = options.UsesManualPosition();
                const bool legacy = manual && options.legacyPosition;
                const double xScale = m_scalex * baseWord->m_style.fontScaleX * .08;
                const double yScale = m_scaley * baseWord->m_style.fontScaleY * .08;
                const double gap = (std::max)(8., em * .04) + ((!manual || legacy) && options.autoGap ? em * .04 : 0);
                const double offsetX = options.offsetX * (legacy ? m_scalex * 8 : xScale);
                const double offsetY = -options.offsetY * (legacy ? m_scaley * 8 : yScale);
                const double marginAlong = options.marginX * yScale;
                const double marginAway = options.marginY * xScale;
                for (size_t side = 0; side < group.annotations.size(); ++side)
                {
                    const auto& reading = group.annotations[side];
                    if (reading.empty()) continue;
                    std::vector<ShapedWord*> shaped;
                    for (const auto& source : reading) shaped.push_back(static_cast<ShapedWord*>(source.get()));
                    const auto readingStart = plan.glyphs.size();
                    double y = 0, nextGap = 0;
                    InkBox band;
                    for (size_t i = 0; i < shaped.size();)
                    {
                        const auto unit = MeasureVerticalUnit(shaped, i, m_verticalProfile,
                            options.spacing * m_scaley * m_curveScale * 8 * options.scaleY / 100);
                        if (i) y += (std::max)(nextGap, unit.gap);
                        double pen = 0;
                        for (; i < unit.last; ++i)
                        {
                            VerticalGlyph glyph{shaped[i], -unit.width / 2 - unit.left + (unit.sideways ? 0 : pen),
                                y - unit.top + (unit.sideways ? pen : 0), unit.sideways};
                            band.Add(VerticalInk(glyph));
                            plan.glyphs.push_back(glyph);
                            pen += shaped[i]->m_width;
                        }
                        y += unit.height;
                        nextGap = unit.gap;
                    }
                    if (!band.valid) continue;
                    const double span = band.bottom - band.top;
                    const double fit = options.style == 2 && span > 0 ?
                        (std::min)(1., (base.bottom - base.top) / span) : 1.;
                    band.top *= fit;
                    band.bottom *= fit;
                    const double edgeX = side ? base.left - gap - band.right : base.right + gap - band.left;
                    double x = edgeX + (side ? -marginAway : marginAway);
                    if (legacy) x = edgeX + (side ? (std::min)(0., offsetX) : (std::max)(0., offsetX));
                    else if (manual) x = edgeX + offsetX;
                    y = (base.top + base.bottom - band.top - band.bottom) / 2 + (manual ? offsetY : marginAlong);
                    if (lastRead[side].valid) y = (std::max)(y, lastRead[side].bottom + 8 - band.top);
                    for (size_t i = readingStart; i < plan.glyphs.size(); ++i)
                    {
                        auto& glyph = plan.glyphs[i];
                        glyph.x += x;
                        glyph.y = glyph.y * fit + y;
                        glyph.scaleY = fit;
                    }
                    band.Move(x, y);
                    plan.band.Add(band);
                    lastRead[side] = band;
                }
            }
            if (plan.band.valid)
            {
                double extra = 0;
                if (previous.valid && (plan.strict || previousStrict ||
                    (plan.band.top < previous.bottom && plan.band.bottom > previous.top)))
                    extra = leftward ? (std::max)(0., plan.band.right - columnShift - previous.left + 8) :
                        (std::max)(0., previous.right - plan.band.left - columnShift + 8);
                columnShift += extra;
                const double delta = leftward ? -columnShift : columnShift;
                for (auto& glyph : plan.glyphs) glyph.x += delta;
                plan.band.Move(delta, 0);
                previous = plan.band;
                previousStrict = plan.strict;
                block.Add(plan.band);
            }
        }
    double xOffset = 0;
    double yOffset = 0;
    if (reserve && block.valid)
    {
        if (leftward) xOffset = columnShift;
        width += columnShift;
        const double left = (std::min)(0., block.left + xOffset);
        width = (std::max)(width, block.right + xOffset) - left;
        xOffset -= left;
        yOffset = (std::max)(0., -block.top);
        height = (std::max)(height, block.bottom) + yOffset;
    }
    else if (block.valid)
    {
        m_annotationLeft = int(std::ceil((std::max)(0., -block.left)));
        m_annotationRight = int(std::ceil((std::max)(0., block.right - width)));
        m_topborder = int(std::ceil((std::max)(0., -block.top)));
        m_bottomborder = int(std::ceil((std::max)(0., block.bottom - height)));
    }
    if (width > 4000000 || height > 4000000) return false;
    auto line = std::make_unique<CLine>();
    line->m_width = int(std::ceil(width));
    line->m_descent = 0;
    line->m_ascent = int(std::ceil(height));
    line->m_borderX = line->m_borderY = 0;
    for (const auto& plan : plans)
    {
        std::map<unsigned, InkBox> baseBands;
        for (const auto& glyph : plan.glyphs)
            if (glyph.word->m_rubyGroup && !m_rubyGroups[glyph.word->m_rubyGroup - 1].baseTiming.empty())
                baseBands[glyph.word->m_rubyGroup].Add(VerticalInk(glyph));
        for (const auto& glyph : plan.glyphs)
        {
            auto word = std::unique_ptr<CWord>(glyph.word->Copy());
            if (glyph.sideways) word->m_style.fontScaleX *= glyph.scaleY;
            else word->m_style.fontScaleY *= glyph.scaleY;
            word->PlaceLayout(CPoint(LONG(std::lround(glyph.x + xOffset)),
                LONG(std::lround(glyph.y + yOffset - line->m_ascent + word->m_ascent))),
                glyph.sideways ? 0 : 1, glyph.sideways ? 1 : 0, 0, 0);
            word->m_width = 0;
            word->m_verticalWord = true;
            const auto band = baseBands.find(glyph.word->m_rubyGroup);
            if (band != baseBands.end() && band->second.bottom > band->second.top)
            {
                const auto& timing = m_rubyGroups[band->first - 1].baseTiming;
                const auto ink = VerticalInk(glyph);
                double total = 0;
                for (const auto& part : timing) total += part.width;
                double top = band->second.top;
                for (size_t i = 0; i < timing.size(); ++i)
                {
                    const auto& part = timing[i];
                    const double bottom = top + (band->second.bottom - band->second.top) * part.width / total;
                    if (ink.valid && bottom > ink.top && top < ink.bottom)
                    {
                        auto slice = std::unique_ptr<CWord>(word->Copy());
                        slice->m_ktype = part.type;
                        slice->m_kstart = part.start;
                        slice->m_kend = part.end;
                        slice->ClipRubyCoverage(i == 0 ? INT_MIN : int(std::lround(top - glyph.y)),
                            i + 1 == timing.size() ? INT_MAX : int(std::lround(bottom - glyph.y)));
                        line->AddTail(slice.get());
                        slice.release();
                    }
                    top = bottom;
                }
                continue;
            }
            line->AddTail(word.get());
            word.release();
        }
    }
    bounds = CSize(line->m_width, line->m_ascent);
    m_textWidth = line->m_width;
    AddTail(line.get());
    line.release();
    m_verticalLaidOut = true;
    return true;
}

void CSubtitle::CurveLines()
{
    if (m_vertical || !m_curve || m_curveShapeFailed || IsEmpty()) return;
    PROFILE_RENDER_STAGE(NativeLayout);
    using namespace RenderGeometry;
    const auto fraction = [](int align) { return align == 1 ? 0. : align == 2 ? .5 : 1.; };
    const int attach = m_curveAnchor ? m_curveAnchor : m_scrAlignment;
    const double fx = fraction(attach % 3);
    const double fy = attach <= 3 ? 1. : attach <= 6 ? .5 : 0.;
    const double sx = m_scalex * m_curveScale * 8, sy = m_scaley * m_curveScale * 8;
    if (sx <= 0 || sy <= 0) return;
    const double at = fx * m_curve->ArcLength() + m_curveX;
    const auto sample = [&](double distance) {
        const auto raw = m_curve->At(distance);
        const Point direction{raw.tangent.x * sx, raw.tangent.y * sy};
        return Curve::Sample{{raw.point.x * sx, raw.point.y * sy}, direction * (1. / Length(direction))};
    };
    const auto anchor = sample(at);
    const auto normal = Normal(anchor.tangent);
    struct Placement { ShapedWord* word; Point position, tangent, flat; double center; };
    std::vector<Placement> placed;
    double lowX = 1e30, lowY = 1e30, highX = -1e30, highY = -1e30;
    const int top = m_scrAlignment <= 3 ? -m_rect.Height() : m_scrAlignment <= 6 ? -m_rect.Height() / 2 : 0;
    int baseline = GetHead()->m_ascent;
    int y = 0;
    POSITION lines = GetHeadPosition();
    while (lines)
    {
        auto* line = GetNext(lines);
        const int align = line->m_horizontalAnchor >= 0 ? line->m_horizontalAnchor :
            m_textAnchor >= 0 ? m_textAnchor : m_scrAlignment % 3;
        const double left = fraction(align) * (m_textWidth - line->m_width) - fx * m_textWidth;
        const double rise = y + line->m_ascent - baseline + m_curveY * sy;
        int x = 0;
        POSITION words = line->GetHeadPosition();
        while (words)
        {
            auto* word = dynamic_cast<ShapedWord*>(line->GetNext(words));
            if (!word) return;
            const double center = word->Advance() * .5;
            const auto point = sample(at + (left + x + center) / sx);
            const auto localNormal = Normal(point.tangent);
            const auto position = point.point + localNormal * rise;
            placed.push_back({word, position, point.tangent,
                {double(LineLeft(*line, 0) + x), double(top + y + line->m_ascent - word->m_ascent)}, center});
            word->OutlinePoints([&](Point raw) {
                const auto mapped = position + point.tangent * (raw.x - center) + localNormal * (raw.y - word->m_ascent);
                const auto u = Dot(mapped, anchor.tangent), v = Dot(mapped, normal);
                lowX = (std::min)(lowX, u); highX = (std::max)(highX, u);
                lowY = (std::min)(lowY, v); highY = (std::max)(highY, v);
            });
            x += word->m_width;
        }
        y += line->m_ascent + line->m_descent;
    }
    if (lowX > highX || lowY > highY) return;
    const Point shift = anchor.point + normal * (m_curveY * sy) -
        (anchor.tangent * (lowX + (highX - lowX) * fx) + normal * (lowY + (highY - lowY) * fy));
    for (const auto& place : placed)
    {
        const auto offset = place.position + shift - place.flat;
        if (!std::isfinite(offset.x) || !std::isfinite(offset.y) || std::abs(offset.x) > 1000000 ||
            std::abs(offset.y) > 1000000)
            return;
    }
    for (const auto& place : placed)
    {
        const auto offset = place.position + shift - place.flat;
        place.word->PlaceLayout(CPoint(LONG(std::lround(offset.x)), LONG(std::lround(offset.y))),
            place.tangent.x, place.tangent.y, place.center * 8, place.word->m_ascent * 8.);
        place.word->MarkCurve();
    }
}

void CSubtitle::ConfigurePerspective()
{
    if (!m_perspectivePins || *m_perspectivePins == RenderGeometry::IdentityPins() ||
        m_effects[EF_SCROLL] || m_effects[EF_BANNER])
        return;
    int left = 0, right = 0;
    for (auto line = GetHeadPosition(); line;)
    {
        const auto* words = GetNext(line);
        const int x = LineLeft(*words, 0);
        left = (std::min)(left, x);
        right = (std::max)(right, x + words->m_width);
        for (auto position = words->GetHeadPosition(); position;)
        {
            const auto& style = words->GetNext(position)->m_style;
            if (style.mod_rand.X || style.mod_rand.Y || style.mod_rand.Z)
                return;
#ifdef _LUA
            if (!style.LuaBeforeTransformHandler.IsEmpty() || !style.LuaCustomTransformHandler.IsEmpty() ||
                !style.LuaAfterTransformHandler.IsEmpty() || !style.LuaRendererHandler.IsEmpty())
                return;
#endif
            m_perspectiveJitter |= style.mod_jitter.enabled;
        }
    }
    auto projection = std::make_unique<RenderGeometry::Perspective>();
    if (projection->Set(*m_perspectivePins, (right - left) * 8., m_rect.Height() * 8.))
    {
        m_perspectiveLeft = left;
        m_perspective = std::move(projection);
    }
}

void CSubtitle::ConfigureDistortion()
{
    if (!m_hasExtendedWarp && !m_warpedAnchor && !(m_hasDistortion && (m_curve || m_verticalLaidOut))) return;
    struct Glyph
    {
        CWord* word;
        CRect path;
        CPoint position;
        double sx, sy;
        bool text;
    };
    const int eventTop = m_scrAlignment <= 3 ? -m_rect.Height() :
        m_scrAlignment <= 6 ? -m_rect.Height() / 2 : 0;
    std::vector<Glyph> glyphs;
    int y = eventTop;
    bool warpedText = false, extendedText = false;
    for (auto next = GetHeadPosition(); next;)
    {
        auto* line = GetNext(next);
        int x = LineLeft(*line, 0);
        for (auto pos = line->GetHeadPosition(); pos;)
        {
            auto* word = line->GetNext(pos);
            const auto& style = word->m_style;
            const CPoint flat(x - style.mod_horizontalSpace,
                y + line->m_ascent - word->m_ascent - style.mod_verticalSpace);
            x += word->m_width;
            if (word->m_fWhiteSpaceChar || word->m_fLineBreak) continue;
            const bool text = !dynamic_cast<CPolygon*>(word);
            const double sx = style.fontScaleX / 100, sy = style.fontScaleY / 100;
            CRect box;
            if (sx <= 0 || sy <= 0 || !word->RawOutlineBounds(box)) continue;
            glyphs.push_back({word, box, word->LayoutPosition(flat), sx, sy, text});
            warpedText |= text && style.mod_distort.enabled;
            extendedText |= text && (style.mod_distort.extended || style.mod_distort.x0 != 0 || style.mod_distort.y0 != 0);
        }
        y += line->m_ascent + line->m_descent;
    }
    bool firstUnit = true;
    for (size_t start = 0; start < glyphs.size();)
    {
        const auto& first = glyphs[start];
        const auto& warp = first.word->m_style.mod_distort;
        const auto begin = start++;
        if (!first.text || !warp.enabled) continue;
        if (!warp.extended)
        {
            first.word->SetDistortionDomain(first.path);
            continue;
        }
        while (start < glyphs.size() && glyphs[start].text &&
            (glyphs[start].word->m_isRubyReading || glyphs[start].word->m_style == first.word->m_style))
            ++start;
        InkBox band;
        for (size_t i = begin; i < start; ++i)
        {
            const auto& glyph = glyphs[i];
            if (glyph.word->m_isRubyReading) continue;
            band.Add(glyph.position.x * 8 + glyph.path.left * glyph.sx, glyph.position.y * 8 + glyph.path.top * glyph.sy);
            band.Add(glyph.position.x * 8 + glyph.path.right * glyph.sx, glyph.position.y * 8 + glyph.path.bottom * glyph.sy);
        }
        if (!band.valid) continue;
        const auto local = [&](CPoint position, double sx, double sy) {
            return CRect(LONG(std::lround((band.left - position.x * 8.) / sx)),
                LONG(std::lround((band.top - position.y * 8.) / sy)),
                LONG(std::lround((band.right - position.x * 8.) / sx)),
                LONG(std::lround((band.bottom - position.y * 8.) / sy)));
        };
        for (size_t i = begin; i < start; ++i)
        {
            const auto& glyph = glyphs[i];
            if (!glyph.word->m_isRubyReading)
                glyph.word->SetDistortionDomain(local(glyph.position, glyph.sx, glyph.sy));
        }
        if (firstUnit)
            for (auto& box : m_eventBox)
                if (box->m_style.mod_distort.enabled && box->m_style.mod_distort.extended)
                    box->SetDistortionDomain(local(CPoint(0, eventTop), 1, 1));
        firstUnit = false;
    }
    if (!warpedText || (!extendedText && !m_warpedAnchor)) return;
    RenderGeometry::Point low{1e20, 1e20}, high{-1e20, -1e20};
    for (const auto& glyph : glyphs)
        if (glyph.text)
            glyph.word->AddWarpedBounds(glyph.position, low, high);
    if (low.x > high.x || low.y > high.y) return;
    const int align = m_warpedAnchor ? m_warpedAnchor : m_scrAlignment;
    const double x = align % 3 == 1 ? low.x : align % 3 == 2 ? (low.x + high.x) / 2 : high.x;
    const double yAnchor = align <= 3 ? high.y : align <= 6 ? (low.y + high.y) / 2 : low.y;
    if (std::abs(x) > 2097152 || std::abs(yAnchor) > 2097152) return;
    m_warpedShift = CPoint(LONG(std::lround(-x)), LONG(std::lround(-yAnchor)));
    for (auto next = GetHeadPosition(); next;)
    {
        auto* line = GetNext(next);
        for (auto pos = line->GetHeadPosition(); pos;)
            line->GetNext(pos)->OffsetLayout(m_warpedShift);
    }
}

void CSubtitle::PreparePerspective(CPoint anchor, CPoint origin, const CRect& bounds, REFERENCE_TIME timestamp)
{
    if (!m_perspective) return;
    const int left = anchor.x + m_perspectiveLeft;
    const CPoint relativeOrigin(origin.x - left, origin.y - bounds.top);
    if (m_perspectiveOrigin == relativeOrigin && (!m_perspectiveJitter || m_perspectiveTime == timestamp))
        return;
    PROFILE_RENDER_STAGE(NativeProjection);
    m_perspectiveOrigin = relativeOrigin;
    m_perspectiveTime = timestamp;
    int64_t area = 32 * 1024 * 1024;
    const auto project = [&](CWord& word, CPoint position) {
        if (word.m_fWhiteSpaceChar || word.m_fLineBreak) return true;
        return word.PrepareProjectedPath(*m_perspective,
            CPoint(origin.x - position.x, origin.y - position.y),
            CPoint(position.x - left, position.y - bounds.top), area);
    };
    bool valid = true;
    for (auto& box : m_eventBox)
        if (!(valid = project(*box, CPoint(anchor.x, bounds.top) + m_warpedShift))) break;
    for (auto& kind : m_decorationRuns)
        for (auto& run : kind)
        {
            auto& word = *run.line->GetHead();
            if (valid) valid = project(word, CPoint(anchor.x, bounds.top) + m_warpedShift + word.m_style.mod_jitter.getOffset(timestamp));
        }
    int y = bounds.top;
    for (auto line = GetHeadPosition(); valid && line;)
    {
        auto* words = GetNext(line);
        int x = LineLeft(*words, anchor.x);
        for (auto position = words->GetHeadPosition(); position;)
        {
            auto& word = *words->GetNext(position);
            const auto& style = word.m_style;
            const auto flat = CPoint(x - style.mod_horizontalSpace,
                y + words->m_ascent - word.m_ascent - style.mod_verticalSpace);
            if (auto* group = m_hasModernDrawing ? dynamic_cast<ModernDrawingGroup*>(&word) : nullptr)
            {
                const auto at = group->LayoutPosition(CPoint(x - group->bounds.left,
                    y + words->m_ascent - group->m_ascent - group->bounds.top));
                for (auto& component : *group->components)
                {
                    auto& shape = *component.line->GetHead();
                    const auto placed = at - CSize(shape.m_style.mod_horizontalSpace, shape.m_style.mod_verticalSpace) +
                        shape.m_style.mod_jitter.getOffset(timestamp);
                    if (!(valid = project(shape, placed) && (!component.knockout || project(*component.knockout, placed)))) break;
                }
            }
            else valid = project(word, word.LayoutPosition(flat) + word.m_style.mod_jitter.getOffset(timestamp));
            if (!valid) break;
            x += word.m_width;
        }
        y += words->m_ascent + words->m_descent;
    }
    if (!valid)
    {
        // Some words may still hold projected masks from the previous origin.
        for (auto& box : m_eventBox) box->ResetProjectedPath();
        for (auto& kind : m_decorationRuns)
            for (auto& run : kind) run.line->GetHead()->ResetProjectedPath();
        for (auto line = GetHeadPosition(); line;)
        {
            auto* words = GetNext(line);
            for (auto position = words->GetHeadPosition(); position;)
            {
                auto* word = words->GetNext(position);
                word->ResetProjectedPath();
                if (auto* group = m_hasModernDrawing ? dynamic_cast<ModernDrawingGroup*>(word) : nullptr)
                    for (auto& component : *group->components)
                    {
                        component.line->GetHead()->ResetProjectedPath();
                        if (component.knockout) component.knockout->ResetProjectedPath();
                    }
            }
        }
    }
}
#endif

// CScreenLayoutAllocator

void CScreenLayoutAllocator::Empty()
{
    m_subrects.RemoveAll();
}

void CScreenLayoutAllocator::AdvanceToSegment(int segment, const CAtlArray<int>& sa)
{
    PROFILE_RENDER_STAGE(Collision);
    POSITION pos = m_subrects.GetHeadPosition();
    while(pos)
    {
        POSITION prev = pos;

        SubRect& sr = m_subrects.GetNext(pos);

        bool fFound = false;

        if(abs(sr.segment - segment) <= 1) // using abs() makes it possible to play the subs backwards, too :)
        {
            for(ptrdiff_t i = 0; i < sa.GetCount() && !fFound; i++)
            {
                if(sa[i] == sr.entry)
                {
                    sr.segment = segment;
                    fFound = true;
                }
            }
        }

        if(!fFound) m_subrects.RemoveAt(prev);
    }
}

CRect CScreenLayoutAllocator::AllocRect(CSubtitle* s, int segment, int entry, int layer, int collisions)
{
    PROFILE_RENDER_STAGE(Collision);
    // TODO: handle collisions == 1 (reversed collisions)

#ifdef _VSMOD
    const CRect padding(s->m_annotationLeft, s->m_topborder, s->m_annotationRight, s->m_bottomborder);
#else
    const CRect padding(0, s->m_topborder, 0, s->m_bottomborder);
#endif
    POSITION pos = m_subrects.GetHeadPosition();
    while(pos)
    {
        SubRect& sr = m_subrects.GetNext(pos);
        if(sr.segment == segment && sr.entry == entry)
        {
            return sr.r - padding;
        }
    }

    CRect r = s->m_rect + padding;

    bool fSearchDown = s->m_scrAlignment > 3;

    bool fOK;

    do
    {
        fOK = true;

        pos = m_subrects.GetHeadPosition();
        while(pos)
        {
            SubRect& sr = m_subrects.GetNext(pos);

            if(layer == sr.layer && !(r & sr.r).IsRectEmpty())
            {
                if(fSearchDown)
                {
                    r.bottom = sr.r.bottom + r.Height();
                    r.top = sr.r.bottom;
                }
                else
                {
                    r.top = sr.r.top - r.Height();
                    r.bottom = sr.r.top;
                }

                fOK = false;
            }
        }
    }
    while(!fOK);

    SubRect sr;
    sr.r = r;
    sr.segment = segment;
    sr.entry = entry;
    sr.layer = layer;
    m_subrects.AddTail(sr);

    return sr.r - padding;
}

// CRenderedTextSubtitle

enum class ExtensionTag : unsigned char { None, Box, Outline, Gradient, SlideDirection, Decoration, Pattern, Layout, DecorationBand };

struct PatternTag
{
    enum Kind : unsigned char { None, Cycle, DotColor, DotDiameter, DotSpacing, Propagate };
    Kind kind = None;
    unsigned target = 0;
    int prefix = 0;
};

struct OverrideTag {
    CStringW rawCommand;
    CStringW command;
    std::vector<CStringW> parameters;
    int rawCount;
    bool parenthesized = false;
    ExtensionTag extension = ExtensionTag::None;
    bool unicodeNumber = false;
    bool extendedScalar = false;
    bool extendedArguments = false;
    PatternTag pattern;
    bool fixedTransformInput = false;
    std::array<DWORD, 4> corners{};
    bool validCorners = false;
#ifdef _VSMOD
    double STSStyle::* geometryField = nullptr;
    double geometryTarget = 0;
    bool clampScale = false;
#endif
};

using OverrideTags = std::vector<OverrideTag>;

#ifdef _VSMOD
struct ActorMetadata
{
    struct Declaration
    {
        int start, end;
        OverrideTags tags;
    };
    struct Change
    {
        int time;
        int declaration;
    };
    std::vector<Declaration> declarations;
    std::vector<Change> changes;

    void Compile()
    {
        struct Boundary
        {
            int time, declaration;
            bool start;
        };
        std::vector<Boundary> boundaries;
        boundaries.reserve(2 * declarations.size());
        for (int i = 0; i < int(declarations.size()); ++i)
        {
            const auto& declaration = declarations[i];
            if (declaration.start >= declaration.end) continue;
            boundaries.push_back({declaration.start, i, true});
            boundaries.push_back({declaration.end, i, false});
        }
        std::sort(boundaries.begin(), boundaries.end(), [](const auto& a, const auto& b) {
            return a.time < b.time;
        });
        std::set<int> active;
        for (size_t i = 0; i < boundaries.size();)
        {
            const int time = boundaries[i].time;
            do
            {
                const auto& boundary = boundaries[i++];
                if (boundary.start) active.insert(boundary.declaration);
                else active.erase(boundary.declaration);
            }
            while (i < boundaries.size() && boundaries[i].time == time);
            const int selected = active.empty() ? -1 : *active.rbegin();
            if (changes.empty() || changes.back().declaration != selected)
                changes.push_back({time, selected});
        }
    }

    const OverrideTags* At(int now, double fps) const
    {
        auto change = std::upper_bound(changes.begin(), changes.end(), now,
            [fps](int time, const Change& right) {
                // Frame-based tracks use the same conversion as TranslateStart.
                return time < (fps ? int(right.time * 1000.0 / fps) : right.time);
            });
        if (change == changes.begin() || (--change)->declaration < 0) return nullptr;
        return &declarations[change->declaration].tags;
    }
};
#endif

struct OverrideTagCache {
    std::map<CStringW, std::shared_ptr<const OverrideTags>> blocks;
    size_t characters = 0;

    std::shared_ptr<const OverrideTags> Get(const CStringW& text);
#ifdef _VSMOD
    std::array<std::map<CStringW, AssNumeric::Program>, 2> programs;
    struct Layout
    {
        const OverrideTags* actorPatch;
        AssNumeric::Context bounds;
    };
    std::map<int, Layout> layout;
    std::map<CStringW, std::shared_ptr<const RenderGeometry::Curve>> curves;
    std::map<CString, OverrideTags> styleMetadata;
    std::map<CString, ActorMetadata> actorMetadata;
    std::vector<CString> actorStyles;
    bool metadataReady = false;

    std::shared_ptr<const RenderGeometry::Curve> Curve(const CStringW& path)
    {
        const auto found = curves.find(path);
        if (found != curves.end()) return found->second;
        auto curve = std::make_shared<RenderGeometry::Curve>();
        if (!curve->Parse(path)) curve.reset();
        if (curves.size() >= 128) curves.clear();
        return curves.emplace(path, std::move(curve)).first->second;
    }

    const AssNumeric::Program& Expression(const CStringW& source, bool timing)
    {
        auto& cache = programs[timing];
        const auto existing = cache.find(source);
        if (existing != cache.end()) return existing->second;
        if (cache.size() >= 256) cache.clear();
        return cache.emplace(source, AssNumeric::Program::Compile(source, timing)).first->second;
    }
#endif
#if defined(_VSMOD) && defined(_LUA)
    bool defaultFunctionsKnown = false;
    std::set<CStringW> defaultFunctions;

    bool IsLuaFunction(CMyLua& owner, const CStringW& command)
    {
        if (owner.hasExternalLua)
            return owner.LuaHasFunction(owner.L, command);
        if (!defaultFunctionsKnown)
        {
            // Before any user code executes, the global function table comes
            // exclusively from luaL_openlibs. Snapshot its actual names once.
            const int top = lua_gettop(owner.L);
            lua_pushnil(owner.L);
            while (lua_next(owner.L, LUA_GLOBALSINDEX))
            {
                if (lua_type(owner.L, -2) == LUA_TSTRING && lua_isfunction(owner.L, -1))
                    defaultFunctions.insert(CStringW(CStringA(lua_tostring(owner.L, -2))));
                lua_pop(owner.L, 1);
            }
            lua_settop(owner.L, top);
            defaultFunctionsKnown = true;
        }
        return defaultFunctions.find(command) != defaultFunctions.end();
    }
#endif
};


CRenderedTextSubtitle::CRenderedTextSubtitle(CCritSec* pLock, STSStyle *styleOverride, bool doOverride)
    : ISubPicProviderImpl(pLock), m_doOverrideStyle(doOverride), m_pStyleOverride(styleOverride)
{
    m_size = CSize(0, 0);

}

CRenderedTextSubtitle::~CRenderedTextSubtitle()
{
    m_eventWorkers.reset();
    Deinit();

}

void CRenderedTextSubtitle::Copy(CSimpleTextSubtitle& sts)
{
    __super::Copy(sts);

    m_size = CSize(0, 0);

    if(CRenderedTextSubtitle* pRTS = dynamic_cast<CRenderedTextSubtitle*>(&sts))
    {
        m_size = pRTS->m_size;
    }
}

void CRenderedTextSubtitle::Empty()
{
    Deinit();

    __super::Empty();
}

void CRenderedTextSubtitle::OnChanged()
{
    __super::OnChanged();
    if (m_textGeometry)
        m_textGeometry->Clear();
#ifdef _VSMOD
    m_shaper.reset();
    if (m_overrideTags)
    {
        m_overrideTags->layout.clear();
        m_overrideTags->metadataReady = false;
    }
#endif

    POSITION pos = m_subtitleCache.GetStartPosition();
    while(pos)
    {
        int i;
        CSubtitle* s;
        m_subtitleCache.GetNextAssoc(pos, i, s);
        delete s;
    }

    m_subtitleCache.RemoveAll();

    m_sla.Empty();
}

bool CRenderedTextSubtitle::Init(CSize size, CRect vidrect)
{
    Deinit();

    m_size = CSize(size.cx * 8, size.cy * 8);
    m_vidrect = CRect(vidrect.left * 8, vidrect.top * 8, vidrect.right * 8, vidrect.bottom * 8);

    m_sla.Empty();

    return(true);
}

void CRenderedTextSubtitle::Deinit()
{
    m_overrideTags.reset();
    m_textGeometry.reset();
    m_textDC.reset();
#ifdef _VSMOD
    m_shaper.reset();
#endif
    POSITION pos = m_subtitleCache.GetStartPosition();
    while(pos)
    {
        int i;
        CSubtitle* s;
        m_subtitleCache.GetNextAssoc(pos, i, s);
        delete s;
    }

    m_subtitleCache.RemoveAll();

    m_sla.Empty();

    m_size = CSize(0, 0);
    m_vidrect.SetRectEmpty();
}

void CRenderedTextSubtitle::ParseEffect(CSubtitle* sub, CString str)
{
    str.Trim();
    if(!sub || str.IsEmpty()) return;

    const TCHAR* s = _tcschr(str, ';');
    if(!s)
    {
        s = (LPTSTR)(LPCTSTR)str;
        s += str.GetLength() - 1;
    }
    s++;
    CString effect = str.Left(s - str);

    if(!effect.CompareNoCase(_T("Banner;")))
    {
        int delay, lefttoright = 0, fadeawaywidth = 0;
        if(_stscanf(s, _T("%d;%d;%d"), &delay, &lefttoright, &fadeawaywidth) < 1) return;

        Effect* e = DNew Effect;
        if(!e) return;

        sub->m_effects[e->type = EF_BANNER] = e;
        e->param[0] = (int)(max(1.0 * delay / sub->m_scalex, 1));
        e->param[1] = lefttoright;
        e->param[2] = (int)(sub->m_scalex * fadeawaywidth);

        sub->m_wrapStyle = 2;
    }
    else if(!effect.CompareNoCase(_T("Scroll up;")) || !effect.CompareNoCase(_T("Scroll down;")))
    {
        int top, bottom, delay, fadeawayheight = 0;
        if(_stscanf(s, _T("%d;%d;%d;%d"), &top, &bottom, &delay, &fadeawayheight) < 3) return;

        if(top > bottom)
        {
            int tmp = top;
            top = bottom;
            bottom = tmp;
        }

        Effect* e = DNew Effect;
        if(!e) return;

        sub->m_effects[e->type = EF_SCROLL] = e;
        e->param[0] = (int)(sub->m_scaley * top * 8);
        e->param[1] = (int)(sub->m_scaley * bottom * 8);
        e->param[2] = (int)(max(1.0 * delay / sub->m_scaley, 1));
        e->param[3] = (effect.GetLength() == 12);
        e->param[4] = (int)(sub->m_scaley * fadeawayheight);
    }
}

void CRenderedTextSubtitle::ParseString(CSubtitle* sub, CStringW str, STSStyle& style)
{
    PROFILE_RENDER_STAGE(Layout);
    if(!sub) return;
#ifdef _VSMOD
    const bool bands = !sub->m_vertical && style.decorationBands &&
        ((style.fUnderline && (*style.decorationBands)[0].Active()) || (style.fStrikeOut && (*style.decorationBands)[1].Active()));
    sub->m_hasDecorationBands |= bands;
    if ((bands || sub->m_curve || sub->m_vertical || sub->m_columns || sub->m_chat || (sub->m_cycles && sub->m_cycles->active)) &&
        !sub->m_curveShapeFailed)
    {
        if (sub->m_words.IsEmpty()) sub->m_curveScale = style.objectScale / 100;
        if (ParseShapedString(sub, str, style, sub->m_vertical &&
                !sub->m_verticalStopGroup && sub->m_verticalProfile <= 1))
            return;
        sub->m_curveShapeFailed = true;
    }
#endif

    str.Replace(L"\\N", L"\n");
    str.Replace(L"\\n", (sub->m_wrapStyle < 2 || sub->m_wrapStyle == 3) ? L" " : L"\n");
    str.Replace(L"\\h", L"\x00A0");

    for(size_t i = 0, j = 0, len = str.GetLength(); j <= len; j++)
    {
        WCHAR c = str[j];

        if(c != '\n' && c != ' ' && c != '\x00A0' && c != 0)
            continue;

        if(i < j)
        {
            if(CWord* w = DNew CText(style, str.Mid(i, j - i), m_ktype, m_kstart, m_kend, sub->m_scalex, sub->m_scaley))
            {
#if defined (_VSMOD) && defined(_LUA)
                w->L = L;
                w->LuaLog = LuaLog;
                w->m_entry = m_entry;
                w->LuaRendererHandler = style.LuaRendererHandler;
#endif
                sub->AppendWord(w);
#ifdef _VSMOD
                if (!sub->m_keepRubyKaraoke && !sub->m_columns)
#endif
                    m_kstart = m_kend;
            }
        }

        if(c == '\n')
        {
            if(CWord* w = DNew CText(style, CStringW(), m_ktype, m_kstart, m_kend, sub->m_scalex, sub->m_scaley))
            {
#if defined (_VSMOD) && defined(_LUA)
                w->L = L;
                w->LuaLog = LuaLog;
                w->m_entry = m_entry;
                w->LuaRendererHandler = style.LuaRendererHandler;
#endif
                sub->AppendWord(w);
                m_kstart = m_kend;
            }
        }
        else if(c == ' ' || c == '\x00A0')
        {
            if(CWord* w = DNew CText(style, CStringW(c), m_ktype, m_kstart, m_kend, sub->m_scalex, sub->m_scaley))
            {
#if defined (_VSMOD) && defined(_LUA)
                w->L = L;
                w->LuaLog = LuaLog;
                w->m_entry = m_entry;
                w->LuaRendererHandler = style.LuaRendererHandler;
#endif
                sub->AppendWord(w);
                m_kstart = m_kend;
            }
        }

        i = j + 1;
    }

    return;
}

#ifdef _VSMOD
bool CRenderedTextSubtitle::ParseShapedString(CSubtitle* sub, const CStringW& text, STSStyle& style, bool vertical)
{
    if (!m_shaper) m_shaper = std::make_unique<ShapedText::Context>(m_attachedFonts);
    CStringW str = text;
    str.Replace(L"\\N", L"\n");
    str.Replace(L"\\n", (sub->m_wrapStyle < 2 || sub->m_wrapStyle == 3) ? L" " : L"\n");
    str.Replace(L"\\h", L"\x00A0");
    std::vector<std::pair<CStringW, std::shared_ptr<const ShapedText::Run>>> lines;
    int start = 0;
    do
    {
        int end = str.Find(L'\n', start);
        if (end < 0) end = str.GetLength();
        CStringW line = str.Mid(start, end - start);
        if (!line.IsEmpty())
        {
            auto shaped = m_shaper->Shape(line, line.GetLength(), style.fontName, float(style.fontSize / 64),
                style.fontWeight, style.fItalic, vertical);
            if (!shaped) return false;
            lines.emplace_back(std::move(line), std::move(shaped));
        }
        if (end == str.GetLength()) break;
        lines.emplace_back(CStringW(), nullptr);
        start = end + 1;
    } while (start <= str.GetLength());
    for (const auto& line : lines)
    {
        if (!line.second)
        {
            sub->AppendWord(new CText(style, CStringW(), m_ktype, m_kstart, m_kend, sub->m_scalex, sub->m_scaley));
            continue;
        }
        const int karaokeStart = m_kstart;
        auto* cycles = sub->m_cycles.get();
        const auto indices = StartCycles(cycles, *line.second);
        const bool splitGlyphs = cycles && cycles->PerGlyph();
        for (size_t i = 0; i < line.second->clusters.size(); ++i)
        {
            const auto& c = line.second->clusters[i];
            const auto startTime = m_ktype == 1 ? karaokeStart + int((m_kend-karaokeStart) *
                c.left / (std::max)(.001f, line.second->width)) : karaokeStart;
            const auto endTime = m_ktype == 1 ? karaokeStart + int((m_kend-karaokeStart) *
                (c.left+c.advance) / (std::max)(.001f, line.second->width)) : m_kend;
            const auto append = [&](STSStyle& selected, size_t glyph, bool split) {
                auto word = std::make_unique<ShapedWord>(selected, line.first.Mid(c.start, c.length), line.second, i,
                    sub->m_columns ? 0 : m_ktype, sub->m_columns ? 0 : startTime,
                    sub->m_columns ? 0 : endTime, sub->m_scalex, sub->m_scaley);
                if (split) word->SelectGlyph(glyph);
                if (sub->m_vertical) word->m_verticalStopGroup = sub->m_verticalStopGroup;
#if defined(_LUA)
                word->L = L;
                word->LuaLog = LuaLog;
                word->m_entry = m_entry;
                word->LuaRendererHandler = selected.LuaRendererHandler;
#endif
                sub->AppendWord(word.get());
                word.release();
            };
            if (indices.empty() || c.whitespace)
                append(style, 0, false);
            else
            {
                const bool split = splitGlyphs && c.glyphs.size() > 1;
                for (size_t glyph = 0; glyph < (split ? c.glyphs.size() : 1); ++glyph)
                {
                    STSStyle selected(style);
                    ApplyCycleColors(selected, cycles->Colors(indices[i], glyph));
                    append(selected, glyph, split);
                }
            }
        }
        if (!sub->m_keepRubyKaraoke && !sub->m_columns) m_kstart = m_kend;
    }
    return true;
}

bool CRenderedTextSubtitle::ParseFurigana(CSubtitle* sub, Furigana::Fields& fields, STSStyle& style)
{
    if (!m_shaper) m_shaper = std::make_unique<ShapedText::Context>(m_attachedFonts);
    if (!m_overrideTags) m_overrideTags = std::make_unique<OverrideTagCache>();
    CSubtitle::RubyGroup group;
    group.options = sub->m_rubyOptions;
    const unsigned owner = Furigana::HasText(fields.text[1]) ? 1 : 2;
    const unsigned id = unsigned(sub->m_rubyGroups.size() + 1);
    const bool verticalVariants = sub->m_vertical && sub->m_verticalProfile <= 1;
    struct Timing { int offset, type, start, end; bool explicitTag; };
    Timing current{0, m_ktype, m_kstart, m_kend, false};
    bool changedKaraoke = false;
    auto cycles = sub->m_cycles && sub->m_cycles->active ?
        std::make_unique<KfxPaint::Cycles>(*sub->m_cycles) : nullptr;
    KfxPaint::CycleIndices inherited;
    inherited.fill(-1);
    std::array<std::vector<std::unique_ptr<CWord>>, 3> output;
    for (unsigned side = 0; side < fields.text.size(); ++side)
    {
        CStringW plain;
        std::vector<Timing> timing{current};
        timing.back().offset = 0;
        auto& field = fields.text[side];
        for (int i = 0; i < field.GetLength(); ++i)
        {
            if (field[i] != L'{')
            {
                if (field[i] == L'\\' && field[i + 1] == L'h')
                {
                    plain.AppendChar(L'\x00a0');
                    ++i;
                }
                else plain.AppendChar(field[i]);
                continue;
            }
            const int close = field.Find(L'}', i + 1);
            if (close == -1) return false;
            const auto tags = side ? m_overrideTags->Get(field.Mid(i + 1, close - i - 1)) : nullptr;
            if (tags)
                for (const auto& tag : *tags)
                {
                    const auto& command = tag.command;
                    const int type = command == L"k" ? 0 : command == L"kf" || command == L"K" ? 1 :
                        command == L"ko" ? 2 : command == L"kO" ? 3 : -1;
                    if (type == -1 && command != L"kt") continue;
                    const CStringW number = tag.parameters.empty() ? CStringW() : tag.parameters[0];
                    const int value = int((std::max)(0L, (std::min)(1000000L,
                        number.IsEmpty() ? 100L : std::wcstol(number, nullptr, 10)))) * 10;
                    current.offset = plain.GetLength();
                    current.explicitTag = true;
                    if (command == L"kt")
                        current.start = current.end = value;
                    else
                    {
                        current.type = type;
                        current.start = current.end;
                        current.end = (std::min)(1000000000, current.end + value);
                    }
                    changedKaraoke = true;
                    if (timing.size() < 256) timing.push_back(current);
                }
            i = close;
        }
        if (plain.IsEmpty()) continue;
        auto run = m_shaper->Shape(plain, plain.GetLength(), style.fontName, float(style.fontSize / 64),
            style.fontWeight, style.fItalic, verticalVariants && (side || !sub->m_verticalStopGroup));
        if (!run) return false;
        STSStyle glyphStyle = style;
        const auto indices = side == 0 ? StartCycles(cycles.get(), *run) : std::vector<KfxPaint::CycleIndices>{};
        if (!indices.empty())
        {
            unsigned first = unsigned(plain.GetLength());
            for (size_t i = 0; i < run->clusters.size(); ++i)
                if (!run->clusters[i].whitespace && run->clusters[i].start < first)
                {
                    first = run->clusters[i].start;
                    inherited = cycles->Colors(indices[i], 0);
                }
        }
        if (side)
        {
            glyphStyle.fontScaleX *= group.options.scaleX / 100;
            glyphStyle.fontScaleY *= group.options.scaleY / 100;
            glyphStyle.fontSpacing = sub->m_vertical ? 0 : group.options.spacing * sub->m_scalex * 64;
            glyphStyle.mod_distort = MOD_DISTORT();
            if (cycles) ApplyCycleColors(glyphStyle, inherited);
            if (glyphStyle.mod_grad.paint && glyphStyle.mod_grad.paint->dots &&
                !glyphStyle.mod_grad.paint->dots->propagate)
            {
                auto sources = std::make_shared<KfxPaint::Sources>(*glyphStyle.mod_grad.paint);
                sources->dots.reset();
                glyphStyle.mod_grad.paint = std::move(sources);
            }
        }
        for (size_t i = 0; i < run->clusters.size(); ++i)
        {
            const auto& cluster = run->clusters[i];
            auto segment = std::upper_bound(timing.begin(), timing.end(), int(cluster.start),
                [](int offset, const Timing& value) { return offset < value.offset; });
            if (segment != timing.begin()) --segment;
            STSStyle selected(glyphStyle);
            if (!indices.empty()) ApplyCycleColors(selected, cycles->Colors(indices[i], 0));
            auto word = std::make_unique<ShapedWord>(selected, plain.Mid(cluster.start, cluster.length), run, i,
                segment->type, segment->start, segment->end, sub->m_scalex, sub->m_scaley);
            word->m_isRubyReading = side != 0;
            word->m_scrollGroup = sub->m_chat ? sub->m_chat->current : sub->m_scrollGroup;
            const double width = word->m_fWhiteSpaceChar ? 0 : (std::max)(1, word->m_width);
            if (side == owner && width && (segment->explicitTag || timing.size() > 1))
            {
                auto& base = group.baseTiming;
                if (!base.empty() && base.back().type == segment->type &&
                    base.back().start == segment->start && base.back().end == segment->end)
                    base.back().width += width;
                else
                    base.push_back({segment->type, segment->start, segment->end, width});
            }
            if (!side)
            {
                word->m_rubyGroup = id;
                if (sub->m_vertical) word->m_verticalStopGroup = sub->m_verticalStopGroup;
                word->m_wrapAfter = i + 1 == run->clusters.size();
            }
#ifdef _LUA
            word->L = L;
            word->LuaLog = LuaLog;
            word->m_entry = m_entry;
            word->LuaRendererHandler = style.LuaRendererHandler;
#endif
            if (!side || (group.options.scaleX > 0 && group.options.scaleY > 0))
                output[side].push_back(std::move(word));
        }
    }
    if (output[0].empty()) return false;
    group.annotations[0] = std::move(output[1]);
    group.annotations[1] = std::move(output[2]);
    sub->m_rubyGroups.push_back(std::move(group));
    if (cycles) sub->m_cycles = std::move(cycles);
    for (auto& word : output[0])
    {
        sub->AppendWord(word.get());
        word.release();
    }
    if (changedKaraoke)
    {
        m_ktype = current.type;
        m_kstart = current.start;
        m_kend = current.end;
        sub->m_keepRubyKaraoke = true;
        sub->m_revealKaraoke |= current.type == 3;
    }
    else if (!sub->m_keepRubyKaraoke)
        m_kstart = m_kend;
    return true;
}
#endif

void CRenderedTextSubtitle::ParsePolygon(CSubtitle* sub, CStringW str, STSStyle& style)
{
    PROFILE_RENDER_STAGE(Layout);
    if(!sub || !str.GetLength() || !m_nPolygon) return;

    if(CWord* w = DNew CPolygon(style, str, m_ktype, m_kstart, m_kend, sub->m_scalex / (1 << (m_nPolygon - 1)), sub->m_scaley / (1 << (m_nPolygon - 1)), m_polygonBaselineOffset))
    {
#if defined (_VSMOD) && defined(_LUA)
        w->L = L;
        w->LuaLog = LuaLog;
        w->m_entry = m_entry;
        w->LuaRendererHandler = style.LuaRendererHandler;
#endif
        sub->AppendWord(w);
        m_kstart = m_kend;
    }
}

#ifdef _VSMOD
void CRenderedTextSubtitle::ParseModernDrawing(CSubtitle& sub, const CStringW& str, STSStyle& style)
{
    const auto path = ExtendedDrawing(str, DRAWING_MODERN);
    if (!path || path->points.empty()) return;
    const double sx = sub.m_scalex * style.fontScaleX / 800;
    const double sy = sub.m_scaley * style.fontScaleY / 800;
    const auto& box = path->bounds;
    if (std::abs(box.x_min * sx) > (1 << 22) || std::abs(box.x_max * sx) > (1 << 22) ||
        std::abs(box.y_min * sy) > (1 << 22) || std::abs(box.y_max * sy) > (1 << 22)) return;
    CRect bounds(LONG(std::floor(box.x_min * sx)), LONG(std::floor(box.y_min * sy)),
        LONG(std::ceil(box.x_max * sx)), LONG(std::ceil(box.y_max * sy)));

    auto* group = static_cast<ModernDrawingGroup*>(sub.m_currentDrawing);
    if (!group)
    {
        group = new ModernDrawingGroup(style, sub.m_scalex, sub.m_scaley);
        sub.AppendWord(group);
        sub.m_currentDrawing = group;
        sub.m_hasModernDrawing = true;
        group->bounds = bounds;
    }
    else group->bounds |= bounds;
    group->m_width = group->bounds.Width();
    group->m_ascent = group->bounds.Height();

    auto line = std::make_unique<CLine>();
    line->m_width = line->m_ascent = line->m_descent = line->m_borderX = line->m_borderY = 0;
    auto word = std::make_unique<ModernPathWord>(style, sub.m_scalex, sub.m_scaley, path);
    word->m_scrollGroup = group->m_scrollGroup;
#ifdef _LUA
    word->L = L;
    word->LuaLog = LuaLog;
    word->m_entry = m_entry;
    word->LuaRendererHandler = style.LuaRendererHandler;
#endif
    line->AddTail(word.get());
    word.release();

    std::unique_ptr<ModernPathWord> knockout;
    if (str.Find(L'k') >= 0)
        if (auto subtract = ExtendedDrawing(str, DRAWING_KNOCKOUT))
            if (!subtract->points.empty())
            {
                STSStyle mask(style);
                mask.outlineWidthX = mask.outlineWidthY = mask.shadowDepthX = mask.shadowDepthY = 0;
                mask.fGaussianBlurX = mask.fGaussianBlurY = mask.fBlur = 0;
                mask.borderStyle = 0;
                mask.nativeOutline.reset();
                mask.mod_grad.clear();
#ifdef _LUA
                mask.LuaBeforeTransformHandler.Empty();
                mask.LuaAfterTransformHandler.Empty();
                mask.LuaCustomTransformHandler.Empty();
#endif
                knockout = std::make_unique<ModernPathWord>(mask, sub.m_scalex, sub.m_scaley, std::move(subtract));
                knockout->m_scrollGroup = group->m_scrollGroup;
            }
    group->components->push_back({std::move(line), std::move(knockout)});
}
#endif

#ifdef _LUA
void CRenderedTextSubtitle::ParseLuaTable(CSubtitle* sub, STSStyle& style)
{
    // Check "style" table:
    if(LuaIsTable(L, L"style"))
    {
        // Push table on top
        lua_getfield(L, -1, "style");
        
        // Font style
        if(LuaIsNumber(L, L"fs")) style.fontSize = LuaGetFloat(L, L"fs");
        if(LuaIsBool(L, L"bold")) style.fontWeight = (LuaGetBool(L, L"bold") ? FW_BOLD : FW_NORMAL);
        if(LuaIsBool(L, L"italic")) style.fItalic = LuaGetBool(L, L"italic");
        if(LuaIsBool(L, L"underline")) style.fUnderline = LuaGetBool(L, L"underline");
        if(LuaIsBool(L, L"strikeout")) style.fStrikeOut = LuaGetBool(L, L"strikeout");

        // Blur
        if(LuaIsNumber(L, L"blur")) style.fGaussianBlurX = style.fGaussianBlurY = LuaGetFloat(L, L"blur");
        if(LuaIsNumber(L, L"be")) style.fBlur = LuaGetFloat(L, L"be");

        // Transformation
        if(LuaIsNumber(L, L"frx")) style.fontAngleX = LuaGetFloat(L, L"frx");
        if(LuaIsNumber(L, L"fry")) style.fontAngleY = LuaGetFloat(L, L"fry");
        if(LuaIsNumber(L, L"frz")) style.fontAngleZ = LuaGetFloat(L, L"frz");
        if(LuaIsNumber(L, L"fax")) style.fontShiftX = LuaGetFloat(L, L"fax");
        if(LuaIsNumber(L, L"fay")) style.fontShiftY = LuaGetFloat(L, L"fay");
        if(LuaIsNumber(L, L"fscx")) style.fontScaleX = LuaGetFloat(L, L"fscx");
        if(LuaIsNumber(L, L"fscy")) style.fontScaleY = LuaGetFloat(L, L"fscy");
        if(LuaIsNumber(L, L"fsc")) style.fontScaleX = style.fontScaleY = LuaGetFloat(L, L"fsc");

        // Shadow and border
        if(LuaIsNumber(L, L"shadx")) style.shadowDepthX = LuaGetFloat(L, L"shadx");
        if(LuaIsNumber(L, L"shady")) style.shadowDepthY = LuaGetFloat(L, L"shady");
        if(LuaIsNumber(L, L"shad")) style.shadowDepthX = style.shadowDepthY = LuaGetFloat(L, L"shad");
        if(LuaIsNumber(L, L"bordx")) style.outlineWidthX = LuaGetFloat(L, L"bordx");
        if(LuaIsNumber(L, L"bordy")) style.outlineWidthY = LuaGetFloat(L, L"bordy");
        if(LuaIsNumber(L, L"bord")) style.outlineWidthX = style.outlineWidthY = LuaGetFloat(L, L"bord");

        // Alphas
        if(LuaIsNumber(L, L"a1")) style.alpha[0] = LuaGetInt(L, L"a1") & 0xFF;
        if(LuaIsNumber(L, L"a2")) style.alpha[1] = LuaGetInt(L, L"a2") & 0xFF;
        if(LuaIsNumber(L, L"a3")) style.alpha[2] = LuaGetInt(L, L"a3") & 0xFF;
        if(LuaIsNumber(L, L"a4")) style.alpha[3] = LuaGetInt(L, L"a4") & 0xFF;

        // Colors
        if(LuaIsNumber(L, L"c1")) style.colors[0] = LuaGetInt(L, L"c1") & 0xFFFFFF;
        if(LuaIsNumber(L, L"c2")) style.colors[1] = LuaGetInt(L, L"c2") & 0xFFFFFF;
        if(LuaIsNumber(L, L"c3")) style.colors[2] = LuaGetInt(L, L"c3") & 0xFFFFFF;
        if(LuaIsNumber(L, L"c4")) style.colors[3] = LuaGetInt(L, L"c4") & 0xFFFFFF;

        // Other
        if(LuaIsNumber(L, L"rndx")) style.mod_rand.X = LuaGetFloat(L, L"rndx");
        if(LuaIsNumber(L, L"rndy")) style.mod_rand.Y = LuaGetFloat(L, L"rndy");
        if(LuaIsNumber(L, L"rndz")) style.mod_rand.Z = LuaGetFloat(L, L"rndz");
        if(LuaIsNumber(L, L"rnds")) style.mod_rand.Seed = LuaGetFloat(L, L"rnds");
        if(LuaIsNumber(L, L"rnd"))
            style.mod_rand.X = style.mod_rand.Y = style.mod_rand.Z = LuaGetFloat(L, L"rnd");
        if(LuaIsNumber(L, L"fsp")) style.fontSpacing = LuaGetFloat(L, L"fsp");
        if(LuaIsNumber(L, L"fvsp")) style.mod_verticalSpace = LuaGetFloat(L, L"fvsp");
        if(LuaIsNumber(L, L"frs")) style.mod_fontOrient = LuaGetFloat(L, L"frs");

        // Pop table
        lua_pop(L, 1);
    }

    // Position
    // Check "pos" table:
    if(LuaIsTable(L, L"pos"))
    {
        // Push table on top
        lua_getfield(L, -1, "pos");
        if(LuaIsNumber(L, L"x") && LuaIsNumber(L, L"y"))
        {
            int X = LuaGetFloat(L, L"x") * sub->m_scalex * 8;
            int Y = LuaGetFloat(L, L"y") * sub->m_scaley * 8;

            if(Effect* e = DNew Effect)
            {
                e->param[0] = 0; // usual move
                e->param[1] = e->param[3] = X;
                e->param[2] = e->param[4] = Y;
                e->t[0] = e->t[1] = 0;

                sub->m_effects[EF_MOVE] = e;
            }
        }
        // Pop table
        lua_pop(L, 1);
    }
    // Check "org" table:
    if(LuaIsTable(L, L"org"))
    {
        // Push table on top
        lua_getfield(L, -1, "org");
        if(LuaIsNumber(L, L"x") && LuaIsNumber(L, L"y"))
        {
            int X = LuaGetFloat(L, L"x") * sub->m_scalex * 8;
            int Y = LuaGetFloat(L, L"y") * sub->m_scaley * 8;

            if(Effect* e = DNew Effect)
            {
                e->param[0] = 0; // usual move
                e->param[1] = e->param[3] = X;
                e->param[2] = e->param[4] = Y;
                e->t[0] = e->t[1] = 0;

                sub->m_effects[EF_ORG] = e;
            }
        }
        // Pop table
        lua_pop(L, 1);
    }
    // Vector clip position
    // Check "vcpos" table:
    if(LuaIsTable(L, L"vcpos"))
    {
        // Push table on top
        lua_getfield(L, -1, "vcpos");
        if(LuaIsNumber(L, L"x") && LuaIsNumber(L, L"y"))
        {
            int X = LuaGetFloat(L, L"x") * sub->m_scalex;
            int Y = LuaGetFloat(L, L"y") * sub->m_scaley;

            if(Effect* e = DNew Effect)
            {
                e->param[0] = 0; // usual move
                e->param[1] = e->param[3] = X;
                e->param[2] = e->param[4] = Y;
                e->t[0] = e->t[1] = 0;

                sub->m_effects[EF_VECTCLP] = e;
            }
        }
        // Pop table
        lua_pop(L, 1);
    }

    //  User data
    // Check "user" table:
    if(LuaIsTable(L, L"user"))
    {
        CStringA index;
        index.Format("sub_%d", m_entry);

        // Push table on top
        lua_getfield(L, -1, "user");
        lua_setglobal(L, index);
    }

    // Custom modify points before transform
    {
        CString LuaBeforeTransformHandler = CheckLuaHandler(L"beforetransform");
        CString LuaAfterTransformHandler = CheckLuaHandler(L"aftertransform");
        CString LuaCustomTransformHandler = CheckLuaHandler(L"customtransform");
        CString LuaClipStyleHandler = CheckLuaHandler(L"clipstyle");
        CString LuaRendererHandler = CheckLuaHandler(L"renderer");

        if(LuaBeforeTransformHandler.GetLength() > 0)
            style.LuaBeforeTransformHandler = LuaBeforeTransformHandler;
        if(LuaAfterTransformHandler.GetLength() > 0)
            style.LuaAfterTransformHandler = LuaAfterTransformHandler;
        if(LuaCustomTransformHandler.GetLength() > 0)
            style.LuaCustomTransformHandler = LuaCustomTransformHandler;
        if(LuaClipStyleHandler.GetLength() > 0)
            style.LuaClipStyleHandler = LuaClipStyleHandler;
        if(LuaRendererHandler.GetLength() > 0)
            style.LuaRendererHandler = LuaRendererHandler;
    }
}
#endif

#ifdef _VSMOD
namespace
{
struct PaintTag
{
    int part;
    bool slide;
    bool positioned;
    bool positionedAlpha;
    bool decoration;
    CStringW argument;
};

enum class OutlineProperty { Width, WidthX, WidthY, Color, Alpha, Blur, EdgeBlur, Corners,
    AlphaCorners, Gradient, AlphaGradient, Positioned, Slide, AlphaSlide, Waiting,
    WaitingCorners, WaitingGradient, WaitingSlide };

struct OutlineTag
{
    unsigned layer = 0;
    bool box = false;
    OutlineProperty property = OutlineProperty::Width;
    CStringW argument;
};

using AssNumeric::ReadDecimalDigit;

PatternTag ReadPatternTag(const CStringW& name)
{
    const wchar_t* begin = name;
    const wchar_t* p = begin;
    unsigned target = 0, number = 0;
    if (!(p[0] >= L'1' && p[0] <= L'9') && p[0] != L'c' && p[0] != L's' &&
        p[0] != L'p' && p[0] != L'z')
        return {};
    if (p[0] >= L'1' && p[0] <= L'9')
    {
        number = unsigned(*p++ - L'0');
        if (number == 1 && *p == L'0') { number = 10; ++p; }
    }
    const bool ring = number && *p == L'b';
    if (ring)
    {
        target = number + 1;
        ++p;
    }
    else if (number <= 3) target = number ? number - 1 : 0;
    else return {};
    const int prefix = int(p - begin);
    using P = PatternTag;
    if (!wcscmp(p, L"cyc")) return {P::Cycle, target, prefix + 3};
    if (!number && !wcscmp(p, L"scyc")) return {P::Cycle, 1, 4};
    if (!number && !wcsncmp(p, L"zpol", 4)) return {P::Propagate, 0, 4};
    if (ring)
    {
        if (!wcsncmp(p, L"pc", 2)) return {P::DotColor, target, prefix + 2};
        if (!wcsncmp(p, L"ps", 2)) return {P::DotDiameter, target, prefix + 2};
        if (!wcsncmp(p, L"sp", 2)) return {P::DotSpacing, target, prefix + 2};
    }
    else if (!wcsncmp(p, L"pol", 3))
    {
        p += 3;
        if (*p == L'c') return {P::DotColor, target, prefix + 4};
        if (*p == L's') return p[1] == L'p' ? PatternTag{P::DotSpacing, target, prefix + 5} :
            PatternTag{P::DotDiameter, target, prefix + 4};
    }
    return {};
}

bool NativeLayoutTag(const CStringW& name)
{
    switch (name[0])
    {
    case L'c': return name == L"ct" || name == L"ctan" || name == L"ctx" || name == L"cty" ||
                    name == L"col" || name == L"colan" || name == L"colsp" || name == L"chatmode";
    case L'f': return !name.Find(L"furi");
    case L'm': return name == L"mpersp";
    case L's': return name == L"scroll" || name == L"scrollt" ||
                     name == L"scrollsl" || name == L"scroll0";
    case L'v': return name == L"vert" || name == L"vtype" || name == L"vdir" ||
                    name == L"vsp" || name == L"vcolsp" || name == L"vts";
    case L'w': return name == L"wtan";
    default: return false;
    }
}

bool ReadPaintTag(const CStringW& name, PaintTag& tag)
{
    const wchar_t* p = name;
    int channel = *p >= L'1' && *p <= L'5' ? *p++ - L'0' : 0;
    if (*p >= 128 && channel == 0)
    {
        const auto* next = p;
        const int digit = ReadDecimalDigit(next);
        if (digit >= 1 && digit <= 5)
        {
            channel = digit;
            p = next;
        }
    }
    if (*p != L'g' && *p != L'v' && *p != L'p') return false;
    tag.positioned = !wcsncmp(p, L"pgrd", 4);
    tag.decoration = channel == 5;
    tag.positionedAlpha = tag.positioned && !channel && !wcsncmp(p + 4, L"alpha", 5);
    if (tag.positionedAlpha)
    {
        p += 9;
        tag.slide = *p == L's';
        if (tag.slide) ++p;
        tag.part = KfxPaint::PositionedAlphaSlidePart;
        tag.argument = p;
        tag.argument.Trim();
        return true;
    }
    const bool color = !wcsncmp(p, L"grd", 3) || tag.positioned;
    const bool alpha = !wcsncmp(p, L"gra", 3);
    if (color || (alpha && channel))
    {
        p += tag.positioned ? 4 : 3;
        tag.slide = *p == L's';
        if (tag.slide) ++p;
        tag.part = !channel && tag.slide && !tag.positioned ? -1 : ((channel ? channel : 1) - 1) * 2 + int(alpha);
        if (tag.decoration) tag.part = KfxPaint::DecorationSlideStart + int(alpha);
    }
    else if (!wcsncmp(p, L"vcs", 3) || !wcsncmp(p, L"vas", 3))
    {
        if (tag.decoration) return false;
        tag.slide = true;
        tag.part = ((channel ? channel : 1) - 1) * 2 + int(p[1] == L'a');
        p += 3;
    }
    else return false;
    tag.argument = p;
    tag.argument.Trim();
    return true;
}

bool ReadDecorationScalar(const CStringW& name, bool& inverse, CStringW& argument)
{
    const wchar_t* p = name;
    if ((*p != L'5' && *p < 128) || ReadDecimalDigit(p) != 5 || (*p != L'c' && *p != L'a'))
        return false;
    inverse = *p++ == L'a';
    argument = p;
    argument.Trim();
    return true;
}

struct DecorationBandTag
{
    enum Property { Extend, Thickness, Offset, Padding, Radius, Color, Alpha, Gradient,
        Border, BorderColor, BorderAlpha, Shadow, Blur, Separate, Plane };
    unsigned kind;
    Property property;
    CStringW argument;
};

bool ReadDecorationBandTag(const CStringW& name, DecorationBandTag& tag)
{
    const wchar_t* p = name;
    if (*p != L'u' && *p != L's') return false;
    tag.kind = *p++ == L's';
    using D = DecorationBandTag;
    static const struct { const wchar_t* name; D::Property property; } names[] = {
        {L"layer", D::Plane}, {L"bord", D::Border}, {L"shad", D::Shadow}, {L"blur", D::Blur},
        {L"pad", D::Padding}, {L"rnd", D::Radius}, {L"grd", D::Gradient}, {L"sep", D::Separate},
        {L"le", D::Extend}, {L"bc", D::BorderColor}, {L"ba", D::BorderAlpha},
        {L"t", D::Thickness}, {L"y", D::Offset}, {L"c", D::Color}, {L"a", D::Alpha},
    };
    for (const auto& entry : names)
    {
        const auto length = wcslen(entry.name);
        if (wcsncmp(p, entry.name, length)) continue;
        const auto* suffix = p + length;
        if (*suffix >= L'a' && *suffix <= L'z') return false;
        tag.property = entry.property;
        tag.argument = suffix;
        tag.argument.Trim();
        return true;
    }
    return false;
}

bool ReadOutlineTag(const CStringW& name, OutlineTag& tag)
{
    const wchar_t* p = name;
    int number = 1;
    const bool numbered = wcsncmp(p, L"bb", 2) != 0;
    if (numbered)
    {
        if ((*p < L'1' || *p > L'9') && *p < 128)
            return false;
        const int first = ReadDecimalDigit(p);
        if (first < 1 || first > 9)
            return false;
        number = first;
        const auto* next = p;
        if (first == 1 && ReadDecimalDigit(next) == 0)
        {
            number = 10;
            p = next;
        }
    }
    using P = OutlineProperty;
    if (number == 3 && *p == L's')
    {
        tag.layer = 0;
        if (!wcsncmp(p, L"sgrds", 5) || !wcsncmp(p, L"svcs", 4))
        {
            tag.property = P::WaitingSlide;
            p += p[1] == L'g' ? 5 : 4;
        }
        else if (!wcsncmp(p, L"sgrd", 4))
        {
            tag.property = P::WaitingGradient;
            p += 4;
        }
        else if (!wcsncmp(p, L"svc", 3))
        {
            tag.property = P::WaitingCorners;
            p += 3;
        }
        else if (!wcsncmp(p, L"sc", 2))
        {
            tag.property = P::Waiting;
            p += 2;
        }
        else return false;
        tag.argument = p;
        tag.argument.Trim();
        return true;
    }
    if (*p++ != L'b')
        return false;
    // Native bblur and bbe start with the same two letters as box rings.
    const bool filter = numbered && (!wcsncmp(p, L"blur", 4) || !wcsncmp(p, L"be", 2));
    tag.box = *p == L'b' && !filter;
    if (tag.box) ++p;
    static constexpr struct { const wchar_t* name; P property; } names[] = {
        {L"pgrds", P::Slide}, {L"grds", P::Slide}, {L"gas", P::AlphaSlide}, {L"vcs", P::Slide}, {L"vas", P::AlphaSlide},
        {L"pgrd", P::Positioned},
        {L"grd", P::Gradient}, {L"ga", P::AlphaGradient}, {L"blur", P::Blur},
        {L"be", P::EdgeBlur}, {L"vc", P::Corners}, {L"va", P::AlphaCorners}, {L"sc", P::Waiting},
        {L"sx", P::WidthX}, {L"sy", P::WidthY}, {L"s", P::Width}, {L"c", P::Color}, {L"a", P::Alpha},
    };
    for (const auto& entry : names)
    {
        const auto length = wcslen(entry.name);
        if (wcsncmp(p, entry.name, length))
            continue;
        const auto* argument = p + length;
        if (*argument >= L'a' && *argument <= L'z' && wcscmp(argument, L"off"))
            return false;
        if (tag.box && (entry.property == P::WidthX || entry.property == P::WidthY ||
            entry.property == P::Blur || entry.property == P::EdgeBlur || entry.property == P::Waiting ||
            *entry.name == L'p'))
            return false;
        tag.layer = number - 1;
        tag.property = entry.property;
        tag.argument = argument;
        tag.argument.Trim();
        return true;
    }
    return false;
}

bool EventBoxTag(const CStringW& name)
{
    const wchar_t* p = name;
    return !wcsncmp(p, L"box", 3) || !wcsncmp(p, L"bs", 2);
}

std::vector<CStringW> PaintArguments(const CStringW& text)
{
    std::vector<CStringW> args;
    if (text.IsEmpty())
        return args;
    int start = 0;
    do
    {
        int end = text.Find(L',', start);
        if (end < 0) end = text.GetLength();
        args.push_back(text.Mid(start, end - start).Trim());
        start = end + 1;
    } while (start <= text.GetLength() && args.size() <= 2 * KfxPaint::MaxStops + 3);
    return args;
}

bool ReadPaintNumber(const CStringW& text, double& value)
{
    if (text.IsEmpty() || text.FindOneOf(L"xXpP") >= 0)
        return false;
    wchar_t* end;
    value = wcstod(text, &end);
    return end == text.GetString() + text.GetLength() && std::isfinite(value);
}

bool ExtendedNumber(const CStringW& text)
{
    const wchar_t* p = text;
    if (*p == L'~' || *p == L'(' || wcspbrk(p, L"$*/%"))
        return true;
    for (const wchar_t* start = p; *p; ++p)
        if (*p >= 128 || (p > start && (*p == L'+' || *p == L'-') && p[-1] != L'e' && p[-1] != L'E'))
            return true;
    return false;
}

CStringW NormalizeNumericDigits(const CStringW& input)
{
    return CStringW(AssNumeric::NormalizeDigits(input).c_str());
}

bool HasOverrideAnnotations(const CStringW& text)
{
    return text.Find(L'[') >= 0 || text.Find(L"\\N") >= 0;
}

CStringW NormalizeOverrideBlock(const CStringW& text)
{
    if (!HasOverrideAnnotations(text))
        return text;
    CStringW result;
    const int length = text.GetLength();
    auto* output = result.GetBuffer(length);
    int written = 0;
    for (int i = 0; i < length;)
    {
        const wchar_t c = text[i++];
        if (c == L'[')
        {
            const int end = text.Find(L']', i);
            if (end < 0) break;
            i = end + 1;
        }
        else if (c == L'\\' && i < length && text[i] == L'N')
            ++i;
        else
            output[written++] = c;
    }
    result.ReleaseBufferSetLength(written);
    return result;
}

bool NeedsLayoutVariables(const CStringW& event)
{
    int position = 0;
    while ((position = event.Find(L'{', position)) >= 0)
    {
        const int stop = event.Find(L'}', ++position);
        if (stop < 0) return false;
        const auto block = NormalizeOverrideBlock(event.Mid(position, stop - position));
        int offset = 0;
        while ((offset = block.Find(L'$', offset)) >= 0)
        {
            const wchar_t* name = block.GetString() + ++offset;
            for (const auto* variable : {L"width", L"height", L"left", L"right", L"center", L"top", L"bottom", L"middle"})
                if (!wcsncmp(name, variable, wcslen(variable)))
                    return true;
        }
        position = stop + 1;
    }
    return false;
}

bool ReadPaintValue(const CStringW& text, bool alpha, KfxPaint::Value& result)
{
    if (!alpha)
    {
        if (!text.CompareNoCase(L"$white") || !text.CompareNoCase(L"$shiro") ||
            !text.CompareNoCase(L"$siro"))
        {
            result = 0xFFFFFF;
            return true;
        }
        if (!text.CompareNoCase(L"$black") || !text.CompareNoCase(L"$kuro"))
        {
            result = 0;
            return true;
        }
    }
    const wchar_t* p = text;
    const bool decimal = alpha && *p == L'$';
    if (decimal) ++p;
    else
    {
        while (*p == L'&' || *p == L'H' || *p == L'h') ++p;
    }
    const auto* first = p;
    unsigned value = 0;
    const unsigned limit = alpha ? 255 : 0xFFFFFF;
    while (*p && *p != L'&')
    {
        unsigned digit;
        if (decimal)
        {
            const int decoded = ReadDecimalDigit(p);
            if (decoded < 0) return false;
            digit = decoded;
        }
        else
        {
            const auto c = *p++;
            if (c >= L'0' && c <= L'9') digit = c - L'0';
            else if (c >= L'A' && c <= L'F') digit = 10 + c - L'A';
            else if (c >= L'a' && c <= L'f') digit = 10 + c - L'a';
            else return false;
        }
        value = value * (decimal ? 10 : 16) + digit;
        if (value > limit) return false;
    }
    if (p == first || (*p && (decimal || p[1])))
        return false;
    result = alpha ? value : KfxPaint::Value(revcolor(value));
    return true;
}

KfxPaint::ContourDirection ReadContourDirection(const CStringW& text)
{
    using Direction = KfxPaint::ContourDirection;
    return text == L"iso" ? Direction::InsideOut : text == L"osi" ? Direction::OutsideIn : Direction::None;
}

template<class ReadNumber>
bool ReadPaintField(const std::vector<CStringW>& args, bool alpha, KfxPaint::Paint& paint, size_t offset,
    ReadNumber read, bool border)
{
    if (args.size() < offset + 3 || !(args.size() % 2) ||
        args.size() > offset + 2 * KfxPaint::MaxStops - 1)
        return false;
    if (border) paint.contour = ReadContourDirection(args[offset]);
    paint.needsContour = paint.contour != KfxPaint::ContourDirection::None;
    if (!paint.needsContour && !read(args[offset], paint.angle)) return false;
    paint.angle = std::fmod(paint.angle, 360.0);
    paint.kind = KfxPaint::Paint::Kind::Field;
    double position = 0;
    for (size_t i = offset + 1; i + 1 < args.size(); i += 2)
    {
        KfxPaint::Value value;
        if (!ReadPaintValue(args[i], alpha, value)) return false;
        paint.stops.push_back({position, value});
        if (i + 2 == args.size()) break;
        CStringW percent = args[i + 1];
        double next;
        if (percent.IsEmpty() || percent[percent.GetLength() - 1] != L'%' ||
            !read(percent.Left(percent.GetLength() - 1).Trim(), next) ||
            next < 0 || next > 100 || next / 100 < position)
            return false;
        position = next / 100;
    }
    KfxPaint::Value last;
    if (!ReadPaintValue(args.back(), alpha, last)) return false;
    paint.stops.push_back({1, last});
    return true;
}

KfxPaint::Paint PaintCorners(const STSStyle& style, int channel, bool alpha)
{
    KfxPaint::Paint paint;
    paint.kind = KfxPaint::Paint::Kind::Corners;
    for (int i = 0; i < 4; ++i)
        paint.stops.push_back({0, alpha ? KfxPaint::Value(style.mod_grad.alpha[channel][i]) :
                                        KfxPaint::Value(style.mod_grad.color[channel][i])});
    return paint;
}

void SetPaintPart(STSStyle& style, int part, KfxPaint::Source source)
{
    auto state = style.mod_grad.paint ? std::make_shared<KfxPaint::Sources>(*style.mod_grad.paint) :
                                       std::make_shared<KfxPaint::Sources>();
    state->parts[part] = std::move(source);
    style.mod_grad.paint = std::move(state);
}

KfxPaint::Source ResolvePaintSource(CSubtitle& subtitle, KfxPaint::Source old, KfxPaint::Paint target,
    KfxPaint::Value solid, bool alpha, double progress, double width,
    KfxPaint::SlideDirection direction, bool keepCorners = false, bool animate = false, bool border = false)
{
    using namespace KfxPaint;
    if (progress <= 0)
        return old;
    const Paint* endpoint = old && old->to ? old->to.get() : old.get();
    if (animate && endpoint && endpoint->kind == Paint::Kind::Field && target.kind == Paint::Kind::Field &&
        endpoint->positioned != target.positioned)
        return old;
    if (target.positioned) target.outside = solid;
    if (target.kind != Paint::Kind::Solid) target.solid = solid;
    if (!border && direction.contour != ContourDirection::None) direction = {};
    const bool blend = width < 0 && endpoint && target.kind == Paint::Kind::Field &&
        endpoint->contour != target.contour;

    if (progress < 1 && (blend || (width >= 0 && (old || target.kind != Paint::Kind::Solid))))
    {
        if (!old)
        {
            Paint fallback;
            fallback.solid = solid;
            old = std::make_shared<const Paint>(std::move(fallback));
        }
        if (old->depth == MaxSlides) return old;
        Paint slide;
        slide.kind = blend ? Paint::Kind::Blend : Paint::Kind::Slide;
        const auto& oriented = target.kind == Paint::Kind::Field ? target : *old;
        slide.angle = oriented.angle;
        slide.contour = oriented.contour;
        if (!direction.IsSet()) direction.contour = oriented.contour;
        slide.slideDirection = direction;
        slide.needsContour = old->needsContour || target.needsContour || direction.contour != ContourDirection::None;
        slide.width = width;
        slide.progress = progress;
        slide.positioned = target.positioned || old->positioned;
        if (slide.positioned)
            slide.rect = target.positioned && old->positioned ? Unite(target.rect, old->rect) :
                target.positioned ? target.rect : old->rect;
        slide.depth = old->depth + 1;
        slide.from = old;
        slide.to = std::make_shared<const Paint>(std::move(target));
        target = std::move(slide);
    }
    else if (progress < 1)
    {
        if (old && old->to)
            old = old->to;
        const Paint* field = old && old->kind == Paint::Kind::Field ? old.get() : nullptr;
        if (target.kind == Paint::Kind::Field)
            target = Interpolate(field, target, solid, progress, alpha);
        else if (target.kind == Paint::Kind::Solid && field)
        {
            const auto value = target.solid;
            target = *field;
            target.outside = Mix(field->outside, value, progress, alpha, false);
            for (auto& stop : target.stops)
                stop.value = Mix(stop.value, value, progress, alpha, false);
        }
    }

    if (target.kind == Paint::Kind::Solid || (target.kind == Paint::Kind::Corners && !keepCorners))
        return {};
    target.segment = target.kind == Paint::Kind::Field && old && old->segment &&
        progress < 1 ? old->segment : ++subtitle.m_paintSegments;
    return std::make_shared<const Paint>(std::move(target));
}

void ApplyPaintPart(CSubtitle& subtitle, STSStyle& style, int part, KfxPaint::Paint target,
                    double progress, double width, KfxPaint::SlideDirection direction,
                    bool animate = false)
{
    using namespace KfxPaint;
    if (progress <= 0)
        return;
    const bool alpha = (part & 1) != 0;
    const int channel = part / 2;
    Source old = style.mod_grad.paint ? style.mod_grad.paint->parts[part] : Source{};
    const Value solid = alpha ? Value(style.alpha[channel]) : Value(revcolor(style.colors[channel]));
    if (!old && progress < 1 && width >= 0 && (style.mod_grad.legacyParts & (1u << part)))
        old = std::make_shared<const Paint>(PaintCorners(style, channel, alpha));
    SetPaintPart(style, part, ResolvePaintSource(subtitle, std::move(old), std::move(target),
        solid, alpha, progress, width, direction, false, animate, channel == 2));
}

KfxPaint::OutlineLayer& EditOutlineLayer(KfxPaint::OutlineStyle& state, unsigned number)
{
    const auto pos = std::lower_bound(state.layers.begin(), state.layers.end(), number,
        [](const KfxPaint::OutlineLayer& layer, unsigned n) { return layer.number < n; });
    if (pos != state.layers.end() && pos->number == number)
        return *pos;
    KfxPaint::OutlineLayer layer;
    layer.number = number;
    return *state.layers.insert(pos, std::move(layer));
}

void ApplyCycleColors(STSStyle& style, const KfxPaint::CycleIndices& colors)
{
    for (unsigned i = 0; i < 3; ++i)
        if (colors[i] >= 0)
            style.colors[i] = revcolor(colors[i]);
    std::shared_ptr<KfxPaint::OutlineStyle> rings;
    for (unsigned i = 3; i < colors.size(); ++i)
        if (colors[i] >= 0 && style.nativeOutline)
        {
            const auto& layers = style.nativeOutline->layers;
            const auto found = std::find_if(layers.begin(), layers.end(),
                [&](const KfxPaint::OutlineLayer& layer) { return layer.number == i - 2; });
            if (found == layers.end()) continue;
            if (!rings) rings = std::make_shared<KfxPaint::OutlineStyle>(*style.nativeOutline);
            rings->layers[found - layers.begin()].color = colors[i];
        }
    if (rings) style.nativeOutline = std::move(rings);
}
}
#endif

static std::shared_ptr<const OverrideTags> TokenizeOverrideTags(const CStringW& text)
{
#ifdef _VSMOD
    CStringW str = NormalizeOverrideBlock(text);
    if (str.Find(L"\\~") >= 0)
        str.Replace(L"\\~", L"~");
#else
    CStringW str = text;
#endif
    auto result = std::make_shared<OverrideTags>();
    const auto append = [&](OverrideTag tag) {
#ifdef _VSMOD
        const auto& cmd = tag.command;
        PaintTag paint{};
        OutlineTag outline;
        DecorationBandTag decorationBand;
        bool inverse;
        CStringW argument;
        if (tag.pattern.kind != PatternTag::None)
            tag.extension = ExtensionTag::Pattern;
        else if (NativeLayoutTag(cmd))
            tag.extension = ExtensionTag::Layout;
        else if (EventBoxTag(cmd))
            tag.extension = ExtensionTag::Box;
        else if (ReadOutlineTag(cmd, outline))
            tag.extension = ExtensionTag::Outline;
        else if (cmd.Left(5) == L"grdsd")
            tag.extension = ExtensionTag::SlideDirection;
        else if (ReadPaintTag(cmd, paint))
            tag.extension = ExtensionTag::Gradient;
        else if (ReadDecorationScalar(cmd, inverse, argument))
            tag.extension = ExtensionTag::Decoration;
        else if (ReadDecorationBandTag(cmd, decorationBand))
            tag.extension = ExtensionTag::DecorationBand;
        if (!tag.parameters.empty())
        {
            const auto& p = tag.parameters.front();
            const wchar_t first = p.IsEmpty() ? 0 : p[0];
            tag.unicodeNumber = (first >= 128 || first == L'+' || first == L'-' ||
                (first >= L'0' && first <= L'9')) && AssNumeric::HasNonAscii(p);
            tag.extendedScalar = first == L'~' || tag.unicodeNumber ||
                (first && tag.parenthesized && ExtendedNumber(p));
            if (cmd == L"t")
                tag.extendedArguments = std::any_of(tag.parameters.begin(), tag.parameters.end() - 1, ExtendedNumber);
            else if (cmd == L"clip" || cmd == L"iclip" || cmd == L"pos" || cmd == L"move" ||
                cmd == L"org" || cmd == L"distort")
                tag.extendedArguments = std::any_of(tag.parameters.begin(), tag.parameters.end(), ExtendedNumber);
        }
        const bool numberedCorner = cmd.GetLength() == 3 && cmd[0] >= L'1' && cmd[0] <= L'4' &&
            cmd[1] == L'v' && (cmd[2] == L'a' || cmd[2] == L'c');
        if ((numberedCorner || cmd == L"va" || cmd == L"vc") && tag.parameters.size() == 4)
        {
            tag.validCorners = true;
            for (int i = 0; i < 4; ++i)
            {
                KfxPaint::Value value;
                if (!ReadPaintValue(tag.parameters[i], cmd[cmd.GetLength() - 1] == L'a', value))
                {
                    tag.validCorners = false;
                    break;
                }
                tag.corners[i] = cmd[cmd.GetLength() - 1] == L'a' ? value : revcolor(value);
            }
        }
        tag.fixedTransformInput = !tag.extendedArguments && !tag.extendedScalar &&
            (numberedCorner || cmd == L"an" || cmd == L"frx" || cmd == L"fry" ||
             cmd == L"frz" || cmd == L"fr" || cmd == L"fscx" || cmd == L"fscy" ||
             (cmd == L"pos" && tag.parameters.size() == 2) ||
             (cmd == L"t" && !tag.parameters.empty() && tag.parameters.size() <= 4));
        // Compile integer geometry operands once. Resets, expressions and fractional
        // angles retain the general parser and its numeric conversion rules.
        if (tag.fixedTransformInput && !tag.parenthesized && tag.parameters.size() == 1 &&
            !cmd.IsEmpty() && cmd[0] == L'f')
        {
            const CStringW& value = tag.parameters.front();
            const int length = value.GetLength();
            const wchar_t* digits = value.GetString();
            if (*digits == L'-' || *digits == L'+') ++digits;
            if (*digits && length <= 8 && digits[wcsspn(digits, L"0123456789")] == 0)
            {
                if (cmd == L"frx") tag.geometryField = &STSStyle::fontAngleX;
                else if (cmd == L"fry") tag.geometryField = &STSStyle::fontAngleY;
                else if (cmd == L"fr" || cmd == L"frz") tag.geometryField = &STSStyle::fontAngleZ;
                else if (cmd == L"fscx") tag.geometryField = &STSStyle::fontScaleX;
                else if (cmd == L"fscy") tag.geometryField = &STSStyle::fontScaleY;
                tag.clampScale = cmd == L"fscx" || cmd == L"fscy";
                tag.geometryTarget = tag.clampScale ? wcstol(value, nullptr, 10) : wcstod(value, nullptr);
            }
        }
#endif
        result->push_back(std::move(tag));
    };
    for(int i = 0, j; (j = str.Find('\\', i)) >= 0; i = j)
    {
        CStringW cmd;
        for(WCHAR c = str[++j]; c && c != '(' && c != '\\'; cmd += c, c = str[++j]);
        cmd.Trim();
        if(cmd.IsEmpty()) continue;
#ifdef _VSMOD
        if (cmd[0] >= 128)
        {
            const wchar_t* start = cmd;
            const auto* next = start;
            const int number = ReadDecimalDigit(next);
            if (number >= 0)
                cmd = CStringW(wchar_t(L'0' + number)) + CStringW(next);
        }
        const auto pattern = ReadPatternTag(cmd);
#endif

        std::vector<CStringW> params;
        bool parenthesized = false;

        if(str[j] == '(')
        {
            CStringW param;
            // complex tags search
            int br = 1; // 1 bracket
            for(WCHAR c = str[++j]; c && br > 0; param += c, c = str[++j])
            {
                if(c == '(') br++;
                if(c == ')') br--;
                if(br == 0) break;
            }
            param.Trim();
            parenthesized = str[j] == L')';

#ifdef _VSMOD
            if (pattern.kind != PatternTag::None)
            {
                if (parenthesized)
                {
                    auto fields = PaintArguments(param);
                    const int count = int(fields.size());
                    OverrideTag tag{cmd, cmd, std::move(fields), count, true};
                    tag.pattern = pattern;
                    append(std::move(tag));
                }
                continue;
            }
            PaintTag paint{};
            OutlineTag outline;
            DecorationBandTag decorationBand;
            if (ReadPaintTag(cmd, paint) || ReadOutlineTag(cmd, outline) || EventBoxTag(cmd) ||
                ReadDecorationBandTag(cmd, decorationBand) ||
                cmd == L"fad" || cmd == L"distort" || cmd == L"mpersp" || cmd == L"scroll" ||
                cmd == L"furim" || cmd == L"furipos" || cmd == L"jitter")
            {
                auto fields = PaintArguments(param);
                if (cmd == L"fad" && fields.size() != 4)
                    fields.clear();
                else
                {
                    if (str[j] == L')')
                    {
                        const int count = int(fields.size());
                        append({cmd, cmd, std::move(fields), count, true});
                    }
                    continue;
                }
            }
#endif
            while(!param.IsEmpty())
            {
                int i = param.Find(','), j = param.Find('\\');

                if(i >= 0 && (j < 0 || i < j))
                {
                    CStringW s = param.Left(i).Trim();
                    if(!s.IsEmpty()) params.push_back(s);
                    param = i + 1 < param.GetLength() ? param.Mid(i + 1) : L"";
                }
                else
                {
                    param.Trim();
                    if(!param.IsEmpty()) params.push_back(param);
                    param.Empty();
                }
            }
        }

        const CStringW rawCommand = cmd;
        const int rawCount = static_cast<int>(params.size());
#ifdef _VSMOD
        if (pattern.kind != PatternTag::None)
        {
            OverrideTag tag{cmd, cmd, std::move(params), rawCount};
            tag.pattern = pattern;
            append(std::move(tag));
            continue;
        }
        OutlineTag outline;
        PaintTag paint{};
        DecorationBandTag decorationBand;
        if (ReadDecorationBandTag(cmd, decorationBand))
        {
            append({cmd, cmd, std::move(params), rawCount, parenthesized});
            continue;
        }
        if (EventBoxTag(cmd) || ReadOutlineTag(cmd, outline) ||
            (ReadPaintTag(cmd, paint) && paint.positioned))
        {
            append({cmd, cmd, std::move(params), rawCount});
            continue;
        }
        const std::pair<const wchar_t*, int> chatScalars[] = {
            {L"chatmode", 8}, {L"msgtitlegbc", 11}, {L"msgtitlec", 9}, {L"msgshowname", 11},
            {L"readmark", 8}, {L"readtime", 8}, {L"bubbc", 5}, {L"bubba", 5}, {L"bubbs", 5},
            {L"bubc", 4}, {L"buba", 4}, {L"bc", 2}, {L"ba", 2}
        };
        bool chatScalar = false;
        if (cmd[0] == L'm' || cmd[0] == L'c' || cmd[0] == L'r' || cmd[0] == L'b')
            for (const auto& item : chatScalars)
                if (!cmd.Find(item.first))
                {
                    params.push_back(cmd.Mid(item.second));
                    append({cmd, cmd.Left(item.second), std::move(params), rawCount, parenthesized});
                    chatScalar = true;
                    break;
                }
        if (chatScalar) continue;
#endif
        if(!cmd.Find(L"1c") || !cmd.Find(L"2c") || !cmd.Find(L"3c") || !cmd.Find(L"4c"))
            params.push_back(cmd.Mid(2).Trim(L"&H")), cmd = cmd.Left(2);
        else if(!cmd.Find(L"1a") || !cmd.Find(L"2a") || !cmd.Find(L"3a") || !cmd.Find(L"4a"))
            params.push_back(cmd.Mid(2).Trim(L"&H")), cmd = cmd.Left(2);
#ifdef _VSMOD // patch m010. png background
        else if(cmd == L"img" || !cmd.Find(L"1img") || !cmd.Find(L"2img") || !cmd.Find(L"3img") || !cmd.Find(L"4img"))
            ;//params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
#endif
#ifdef _VSMOD // patch m004. gradient colors
        else if (cmd == L"vc" || cmd == L"va")
            cmd = L"1" + cmd;
        else if(!cmd.Find(L"1vc") || !cmd.Find(L"2vc") || !cmd.Find(L"3vc") || !cmd.Find(L"4vc"))
            ;//params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if(!cmd.Find(L"1va") || !cmd.Find(L"2va") || !cmd.Find(L"3va") || !cmd.Find(L"4va"))
            ;//params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
#endif
        else if(!cmd.Find(L"alpha"))
            params.push_back(cmd.Mid(5).Trim(L"&H")), cmd = cmd.Left(5);
        else if(!cmd.Find(L"an"))
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
        else if(!cmd.Find(L"a"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
        else if(!cmd.Find(L"blur"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
        else if(!cmd.Find(L"bord"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
        else if(!cmd.Find(L"be"))
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
#ifdef _VSMOD
        else if (!cmd.Find(L"blend")) // vpatch v003. blending mode
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
#endif
        else if(!cmd.Find(L"b"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
#ifdef _VSMOD
        else if(cmd == L"clippos")
        {
            // Translation uses the arguments already read from the tuple.
        }
        else if (!cmd.Find(L"clips"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
#endif
        else if(!cmd.Find(L"clip"))
            ;
#ifdef _VSMOD
        else if(!cmd.Find(L"ctan"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
        else if(!cmd.Find(L"ctx") || !cmd.Find(L"cty"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if (!cmd.Find(L"colan") || !cmd.Find(L"colsp"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if (!cmd.Find(L"col"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if(cmd == L"ct")
        {
            // The event-wide path has been selected before the text pass.
        }
#endif
        else if(!cmd.Find(L"c"))
            params.push_back(cmd.Mid(1).Trim(L"&H")), cmd = cmd.Left(1);
#ifdef _VSMOD // patch m008. distort
        else if(!cmd.Find(L"distort"))
            ;
        else if (cmd.Left(4) == L"draw")
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
#endif
        else if(!cmd.Find(L"fade"))
            ;
        else if(!cmd.Find(L"fe"))
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
        else if(!cmd.Find(L"fn"))
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
#ifdef _VSMOD
        else if (cmd == L"furim" || cmd == L"furipos")
            ;
        else if (!cmd.Find(L"furichangepos"))
            params.push_back(cmd.Mid(13)), cmd = cmd.Left(13);
        else if (!cmd.Find(L"furiplaceauto"))
            params.push_back(cmd.Mid(13)), cmd = cmd.Left(13);
        else if (!cmd.Find(L"furistyle"))
            params.push_back(cmd.Mid(9)), cmd = cmd.Left(9);
        else if (!cmd.Find(L"furifsp"))
            params.push_back(cmd.Mid(7)), cmd = cmd.Left(7);
        else if (!cmd.Find(L"furisx") || !cmd.Find(L"furisy") || !cmd.Find(L"furiap"))
            params.push_back(cmd.Mid(6)), cmd = cmd.Left(6);
        else if (!cmd.Find(L"furis"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if (!cmd.Find(L"furi"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
#endif
        else if(!cmd.Find(L"frx") || !cmd.Find(L"fry") || !cmd.Find(L"frz"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
#ifdef _VSMOD // patch m007. symbol rotating
        else if(!cmd.Find(L"frs"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
#endif
        else if(!cmd.Find(L"fax") || !cmd.Find(L"fay"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if(!cmd.Find(L"fr"))
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
        else if(!cmd.Find(L"fscx") || !cmd.Find(L"fscy"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
        else if(!cmd.Find(L"fsc"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if(!cmd.Find(L"fsp"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
#ifdef _VSMOD// patch m001. Vertical fontspacing
        else if(!cmd.Find(L"fsvp"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
        else if (!cmd.Find(L"fshp"))// vpatch v002. Horizontal fontspacing
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
#endif
        else if(!cmd.Find(L"fs"))
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
        else if(!cmd.Find(L"iclip"))
            ;
        else if(!cmd.Find(L"i"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
#ifdef _VSMOD // patch m011. jitter
        else if(!cmd.Find(L"jitter"))
            ;
#endif
        else if(!cmd.Find(L"kt") || !cmd.Find(L"kf") || !cmd.Find(L"ko")
#ifdef _VSMOD
                || !cmd.Find(L"kO")
#endif
                )
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
        else if(!cmd.Find(L"k") || !cmd.Find(L"K"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
#ifdef _VSMOD // patch m012. add lua animation
        else if(!cmd.Find(L"lua"))
            ;
#endif
#ifdef _VSMOD // patch m005. add some move types
        else if(!cmd.Find(L"mover"))	// radial move
            ;
        else if(!cmd.Find(L"moves3"))	// square spline
            ;
        else if(!cmd.Find(L"moves4"))	// cubic spline
            ;
#endif
#ifdef _VSMOD // patch m006. moveable vector clip
        else if(!cmd.Find(L"movevc"))
            ;
        else if (cmd == L"mpersp")
            ;
#endif
        else if(!cmd.Find(L"move"))
            ;
        else if(!cmd.Find(L"org"))
            ;
        else if(!cmd.Find(L"pbo"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if(!cmd.Find(L"pos"))
            ;
        else if(!cmd.Find(L"p"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
        else if(!cmd.Find(L"q"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
#ifdef _VSMOD // patch m003. random text points
        else if(!cmd.Find(L"rndx") || !cmd.Find(L"rndy") || !cmd.Find(L"rndz") || !cmd.Find(L"rnds"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
        else if(!cmd.Find(L"rnd"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
#endif
        else if(!cmd.Find(L"r"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
        else if(!cmd.Find(L"shad"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
#ifdef _VSMOD
        else if (!cmd.Find(L"scrollsl"))
            params.push_back(cmd.Mid(8)), cmd = cmd.Left(8);
        else if (!cmd.Find(L"scrollt"))
            params.push_back(cmd.Mid(7)), cmd = cmd.Left(7);
        else if (cmd == L"scroll0" || cmd == L"scroll")
            ;
        else if(!cmd.Find(L"scale"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
#endif
        else if(!cmd.Find(L"s"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
#ifdef _VSMOD
        else if(!cmd.Find(L"tan"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if(!cmd.Find(L"ta"))
            params.push_back(cmd.Mid(2)), cmd = cmd.Left(2);
#endif
        else if(!cmd.Find(L"t"))
            ;
        else if(!cmd.Find(L"u"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
#ifdef _VSMOD
        else if (!cmd.Find(L"vert") || !cmd.Find(L"vdir"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
        else if (!cmd.Find(L"vtype"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if (!cmd.Find(L"vcolsp"))
            params.push_back(cmd.Mid(6)), cmd = cmd.Left(6);
        else if (!cmd.Find(L"vsp") || !cmd.Find(L"vts"))
            params.push_back(cmd.Mid(3)), cmd = cmd.Left(3);
        else if (!cmd.Find(L"wtan"))
            params.push_back(cmd.Mid(4)), cmd = cmd.Left(4);
#endif
        else if(!cmd.Find(L"xbord"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if(!cmd.Find(L"xshad"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if(!cmd.Find(L"ybord"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if(!cmd.Find(L"yshad"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if (!cmd.Find(L"xblur"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
        else if (!cmd.Find(L"yblur"))
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
#ifdef _VSMOD // patch m002. Z-coord
        else if(!cmd.Find(L"z"))
            params.push_back(cmd.Mid(1)), cmd = cmd.Left(1);
        else if(!cmd.Find(L"ortho")) // vpatch v001. ortho
            params.push_back(cmd.Mid(5)), cmd = cmd.Left(5);
#endif
        append({rawCommand, cmd, std::move(params), rawCount, parenthesized});
    }
    return result;
}

std::shared_ptr<const OverrideTags> OverrideTagCache::Get(const CStringW& text)
{
    const size_t length = text.GetLength();
    // Long karaoke blocks recur on every frame. Keep them under the same
    // aggregate character and entry budgets as shorter blocks.
    if (length > 8192)
        return TokenizeOverrideTags(text);

    const auto found = blocks.find(text);
    if (found != blocks.end())
        return found->second;

    auto tags = TokenizeOverrideTags(text);
    if (blocks.size() >= 1024 || characters + length > 128 * 1024)
    {
        blocks.clear();
        characters = 0;
    }
    blocks.emplace(text, tags);
    characters += length;
    return tags;
}

#ifdef _VSMOD
namespace
{
void BeginChatMessage(NativeChat::Scene& chat, const NativeChat::Boundary& next, STSStyle& style)
{
    if (chat.messages.size() >= 128) return;
    if (chat.beforePreset)
    {
        std::copy_n(chat.beforePreset->colors, 4, style.colors);
        std::copy_n(chat.beforePreset->alpha, 4, style.alpha);
        chat.skin = chat.beforeSkin;
        chat.beforePreset.reset();
    }
    const bool right = next.side > 0 || (!next.side && !chat.main.IsEmpty() && next.name == chat.main);
    const auto& preset = chat.presets[unsigned(right)];
    if (preset)
    {
        chat.beforePreset = std::make_unique<STSStyle>(style);
        chat.beforeSkin = chat.skin;
        const auto& p = *preset;
        for (int i = 0; i < 3; ++i)
        {
            style.colors[i] = revcolor(DWORD(p[2*i]));
            style.alpha[i] = BYTE(p[2*i+1]);
        }
        chat.skin.borderColor = int(p[6]);
        chat.skin.borderAlpha = int(p[7]);
        chat.skin.border = p[8];
        chat.skin.outlineColor = int(p[9]);
        chat.skin.outlineAlpha = int(p[10]);
        chat.skin.outline = p[11];
    }
    chat.messages.emplace_back();
    auto& message = chat.messages.back();
    message.name = next.name;
    message.right = right;
    chat.current = unsigned(chat.messages.size());
}

bool ApplyChatTag(NativeChat::Scene& chat, const OverrideTag& tag, STSStyle& style, bool animate)
{
    const auto& cmd = tag.command;
    const auto& params = tag.parameters;
    const CStringW argument = params.empty() ? CStringW{} : params[0];
    if (cmd == L"chatmode") return true;
    if (cmd == L"msg" || cmd == L"msgmarker")
    {
        if (animate) return true;
        if (cmd == L"msgmarker" && chat.mode != 1 && chat.nextBoundary < chat.boundaries.size())
            BeginChatMessage(chat, chat.boundaries[chat.nextBoundary++], style);
        else if (cmd == L"msg" && chat.mode == 1 && !argument.IsEmpty() && params.size() <= 2)
        {
            const int side = params.size() == 1 ? 0 : params[1] == L"right" ? 1 : params[1] == L"left" ? -1 : 2;
            if (side != 2) BeginChatMessage(chat, {argument, side}, style);
        }
        return true;
    }
    if (cmd == L"msgm" || cmd == L"msgtitle" || cmd == L"msgshowname" ||
        cmd == L"msgstartcount" || cmd == L"msganim" || cmd == L"readmark" || cmd == L"readtime")
    {
        if (animate) return true;
        int value;
        if (cmd == L"msgm") chat.main = argument;
        else if (cmd == L"msgtitle" && !chat.gotTitle) { chat.gotTitle = true; chat.title = argument; }
        else if (NativeScroll::Integer(argument, value) && value >= 0)
        {
            if (cmd == L"msgshowname" && value <= 1) chat.showNames = value != 0;
            if (cmd == L"msgstartcount") chat.initial = value;
            if (cmd == L"msganim") chat.slide = value;
            if (cmd == L"readmark" && value <= 2) { chat.receipt = value; chat.receiptConfigured = true; }
            if (cmd == L"readtime")
            {
                chat.readDelay = value;
                if (!chat.receiptConfigured) chat.receipt = 2;
                chat.receiptConfigured = true;
            }
        }
        return true;
    }
    if (cmd == L"msgtime")
    {
        if (animate || params.size() > 128) return true;
        std::vector<int> times;
        int previous = 0;
        for (const auto& param : params)
        {
            int time;
            if (!NativeScroll::Integer(param, time)) return true;
            time = (std::max)(previous, time);
            times.push_back(time);
            previous = time;
        }
        chat.hasTimes = true;
        chat.times = std::move(times);
        return true;
    }
    if (cmd == L"msgleft" || cmd == L"msgright")
    {
        if (animate || !tag.parenthesized) return true;
        auto& state = chat.presets[cmd == L"msgright"];
        if (params.empty()) state.reset();
        else if (params.size() == 12)
        {
            auto preset = std::make_unique<std::array<double,12>>();
            for (size_t i = 0; i < preset->size(); ++i)
            {
                if (i == 8 || i == 11)
                {
                    wchar_t* end;
                    const wchar_t* start = params[i];
                    const double size = std::wcstod(start, &end);
                    if (start == end || *end || !std::isfinite(size) || size < 0 || size > 512) return true;
                    (*preset)[i] = size;
                }
                else
                {
                    KfxPaint::Value rgb;
                    if (!ReadPaintValue(params[i], i == 10 || (i < 8 && i % 2), rgb)) return true;
                    (*preset)[i] = rgb;
                }
            }
            state = std::move(preset);
        }
        return true;
    }
    auto& skin = chat.skin;
    if (cmd == L"msgtitlec" || cmd == L"msgtitlegbc" || cmd == L"bubc" || cmd == L"buba" ||
        cmd == L"bubbc" || cmd == L"bubba" || cmd == L"bc" || cmd == L"ba")
    {
        const bool alpha = cmd[cmd.GetLength()-1] == L'a';
        KfxPaint::Value value;
        if (animate || !ReadPaintValue(argument, alpha, value)) return true;
        if (cmd == L"msgtitlec") chat.headerColor = value;
        if (cmd == L"msgtitlegbc") chat.headerBackground = value;
        if (cmd == L"bubc") style.colors[2] = revcolor(value);
        if (cmd == L"buba") style.alpha[2] = BYTE(value);
        if (cmd == L"bubbc") skin.borderColor = value;
        if (cmd == L"bubba") skin.borderAlpha = value;
        if (cmd == L"bc") skin.outlineColor = value;
        if (cmd == L"ba") skin.outlineAlpha = value;
        return true;
    }
    if (cmd == L"bubbs" || (!cmd.Find(L"bs") && cmd.GetLength() > 2))
    {
        const CStringW number = cmd == L"bubbs" ? argument : cmd.Mid(2);
        const wchar_t* start = number;
        wchar_t* end;
        const double value = std::wcstod(start, &end);
        if (!animate && start != end && !*end && std::isfinite(value))
            (cmd == L"bubbs" ? skin.border : skin.outline) = (std::max)(0., (std::min)(512., value));
        return true;
    }
    if (cmd == L"2c" && !argument.IsEmpty())
    {
        KfxPaint::Value rgb;
        if (ReadPaintValue(argument, false, rgb)) chat.headerColor = rgb;
    }
    if (cmd == L"r" && !animate)
    {
        chat.skin = {};
        chat.receipt = chat.readDelay = 0;
        chat.receiptConfigured = false;
    }
    return false;
}

bool MetadataTag(const OverrideTag& tag, bool actor)
{
    if (tag.extension == ExtensionTag::SlideDirection)
        return true;
    if (tag.extension == ExtensionTag::DecorationBand)
        return !actor;
    const auto& cmd = tag.command;
    if (tag.extension == ExtensionTag::Gradient)
    {
        PaintTag paint{};
        ReadPaintTag(cmd, paint);
        return !actor || !paint.slide;
    }
    if (tag.extension == ExtensionTag::Outline)
    {
        OutlineTag outline;
        ReadOutlineTag(cmd, outline);
        using P = OutlineProperty;
        return !actor || (!outline.box &&
            outline.property != P::Blur && outline.property != P::EdgeBlur &&
            outline.property != P::Slide && outline.property != P::AlphaSlide &&
            outline.property != P::Waiting && outline.property != P::WaitingCorners &&
            outline.property != P::WaitingGradient && outline.property != P::WaitingSlide);
    }
    if (tag.extension == ExtensionTag::Layout)
        return !actor && (!cmd.Find(L"furi") || cmd == L"vert" || cmd == L"vtype" ||
            cmd == L"vdir" || cmd == L"vsp" || cmd == L"vcolsp");
    if (!actor && (cmd == L"q" || cmd == L"ta" || cmd == L"fshp" || cmd == L"ortho" ||
        !cmd.Find(L"box")))
        return true;
    const int size = cmd.GetLength();
    if ((size == 3 && cmd[0] >= L'1' && cmd[0] <= L'4' && cmd[1] == L'v' &&
            (cmd[2] == L'c' || cmd[2] == L'a')) || cmd == L"vc" || cmd == L"va")
        return tag.parameters.size() == 4;
    return actor && (SemanticColumns::DefaultFields(cmd) || tag.extension == ExtensionTag::Decoration ||
        cmd == L"msgleft" || cmd == L"msgright" || cmd == L"readmark" || cmd == L"readtime");
}

int MetadataPaintSlot(const OverrideTag& tag)
{
    if (tag.extension == ExtensionTag::Gradient)
    {
        PaintTag paint{};
        ReadPaintTag(tag.command, paint);
        return paint.slide ? -1 : paint.part;
    }
    if (tag.extension == ExtensionTag::Outline)
    {
        OutlineTag border;
        ReadOutlineTag(tag.command, border);
        using P = OutlineProperty;
        const int base = border.box ? KfxPaint::BoxSlideStart + 2 * border.layer :
            border.layer ? KfxPaint::NativeSlideStart + 2 * (border.layer - 1) : 4;
        if (border.property == P::WaitingGradient || border.property == P::WaitingCorners)
            return KfxPaint::WaitingSlidePart;
        if (border.property == P::Gradient || border.property == P::Corners || border.property == P::Positioned)
            return base;
        if (border.property == P::AlphaGradient || border.property == P::AlphaCorners)
            return base + 1;
    }
    const auto& cmd = tag.command;
    if (cmd.GetLength() == 3 && cmd[0] >= L'1' && cmd[0] <= L'4' && cmd[1] == L'v' &&
        (cmd[2] == L'c' || cmd[2] == L'a'))
        return 2 * (cmd[0] - L'1') + (cmd[2] == L'a');
    return -1;
}
}

void CRenderedTextSubtitle::CompileMetadata()
{
    if (!m_overrideTags) m_overrideTags = std::make_unique<OverrideTagCache>();
    auto& cache = *m_overrideTags;
    if (cache.metadataReady) return;

    cache.styleMetadata.clear();
    cache.actorMetadata.clear();
    cache.actorStyles.clear();
    for (const auto& carrier : m_metadataCarriers)
    {
        const bool actor = carrier.effect == L"OBRCC";
        const bool whitelist = actor && carrier.actor == L"OBRCCS";
        OverrideTags tags;
        std::vector<CString> styles;
        const auto& source = carrier.str;
        for (int i = 0; (i = source.Find(L'{', i)) >= 0;)
        {
            const int end = source.Find(L'}', i + 1);
            if (end < 0) break;
            const auto block = source.Mid(i + 1, end - i - 1);
            if (whitelist)
            {
                if (!block.IsEmpty()) styles.emplace_back(block);
            }
            else
            {
                const auto parsed = cache.Get(block);
                for (auto tag : *parsed)
                    if (MetadataTag(tag, actor))
                    {
                        if (tag.command == L"vc" || tag.command == L"va")
                            tag.command = L"1" + tag.command;
                        tags.push_back(std::move(tag));
                    }
            }
            i = end + 1;
        }
        if (whitelist)
            cache.actorStyles = std::move(styles);
        else if (actor)
            cache.actorMetadata[carrier.actor].declarations.push_back(
                {carrier.start, carrier.end, std::move(tags)});
        else if (!tags.empty())
        {
            auto& target = cache.styleMetadata[carrier.style];
            target.insert(target.end(), std::make_move_iterator(tags.begin()), std::make_move_iterator(tags.end()));
        }
    }
    for (auto& actor : cache.actorMetadata)
        actor.second.Compile();
    cache.metadataReady = true;
}

void CRenderedTextSubtitle::ApplyMetadata(CSubtitle& sub, const CString& styleName, STSStyle& style, bool initial, bool named)
{
    const auto& cache = *m_overrideTags;
    auto& inheritedDirection = sub.m_inherited->slideDirection;
    inheritedDirection = {};
    STSStyle base(style);
    const auto select = cache.styleMetadata.find(styleName);
    if (select != cache.styleMetadata.end())
    {
        std::array<bool, KfxPaint::DecorationSlideStart + 2> chosen{};
        OverrideTags one;
        for (const auto& tag : select->second)
        {
            const auto& name = tag.command;
            if (!initial && (name == L"q" || name == L"ta" || name == L"vert" ||
                name == L"vtype" || name == L"vdir" || name == L"vsp" || name == L"vcolsp"))
                continue;
            const int slot = MetadataPaintSlot(tag);
            if (slot >= 0 && (chosen[slot] || tag.parameters.empty())) continue;
            const auto before = style.mod_grad.paint;
            const auto opacity = style.mod_grad.positionedOpacity;
            const auto outline = style.nativeOutline;
            const auto box = style.boxRings;
            const auto decor = style.decoration;
            const unsigned bits = style.mod_grad.legacyParts;
            one.assign(1, tag);
            ParseSSATag(&sub, {}, style, base, false, nullptr, &one);
            if (slot >= 0)
                chosen[slot] = before != style.mod_grad.paint || opacity != style.mod_grad.positionedOpacity ||
                    outline != style.nativeOutline || box != style.boxRings || decor != style.decoration ||
                    bits != style.mod_grad.legacyParts;
        }
    }
    if (sub.m_slideSettings) inheritedDirection = sub.m_slideSettings->direction;
    const auto* patch = sub.m_inherited->actorPatch;
    if (patch && !patch->empty() && (cache.actorStyles.empty() ? !named :
        std::find(cache.actorStyles.begin(), cache.actorStyles.end(), styleName) != cache.actorStyles.end()))
    {
        STSStyle inherited(style);
        ParseSSATag(&sub, {}, style, inherited, false, nullptr, patch);
        if (sub.m_slideSettings) inheritedDirection = sub.m_slideSettings->direction;
    }
}
#endif

bool CRenderedTextSubtitle::ParseSSATag(CSubtitle* sub, CStringW str, STSStyle& style, STSStyle& org, bool fAnimate,
    const KfxPaint::SlideSettings* inheritedSlides, const std::vector<OverrideTag>* compiled)
{
    PROFILE_RENDER_STAGE(Overrides);
    if (!sub)
        return false;

    if (!m_overrideTags)
        m_overrideTags = std::make_unique<OverrideTagCache>();
    // A nested transform can rotate the cache while this block is being applied.
    const auto tags = compiled ? std::shared_ptr<const OverrideTags>{} : m_overrideTags->Get(str);
#ifdef _VSMOD
    std::unique_ptr<KfxPaint::SlideSettings> localSlides;
    const auto slides = [&]() {
        return fAnimate ? (localSlides ? localSlides.get() : inheritedSlides) : sub->m_slideSettings.get();
    };
    const auto editSlides = [&]() -> KfxPaint::SlideSettings& {
        auto& owner = fAnimate ? localSlides : sub->m_slideSettings;
        if (!owner)
        {
            const auto* previous = slides();
            owner = previous ? std::make_unique<KfxPaint::SlideSettings>(*previous) :
                std::make_unique<KfxPaint::SlideSettings>();
        }
        return *owner;
    };
    const auto slideDirection = [&]() {
        const auto* settings = slides();
        return settings ? settings->direction : KfxPaint::SlideDirection{};
    };
    const auto defaultSlideDirection = [&]() {
        return sub->m_inherited ? sub->m_inherited->slideDirection : KfxPaint::SlideDirection{};
    };
    const auto paintProgress = [&]() { return fAnimate ? KfxPaint::Unit(CalcAnimation(1, 0, true)) : 1.0; };
    const auto stopCycle = [&](unsigned target) {
        if (sub->m_cycles && target < KfxPaint::PatternTargets &&
            (sub->m_cycles->active & (1u << target)) && paintProgress() > 0)
            sub->m_cycles->Set(target, 0, {});
    };
    const auto readOperand = [&](CStringW input, bool signedRelative, bool timing, AssNumeric::Operand& operand) {
        input.Trim();
        if (input.IsEmpty()) return false;
        bool negate = false;
        if (input[0] == L'~')
        {
            if (input.GetLength() < 3 || (input[1] != L'+' && input[1] != L'-'))
                return false;
            operand.relative = true;
            negate = input[1] == L'-';
            input = input.Mid(2).Trim();
        }
        else operand.relative = signedRelative && (input[0] == L'+' || input[0] == L'-');
        if (ExtendedNumber(input))
        {
            const auto normalized = NormalizeNumericDigits(input);
            if (!ReadPaintNumber(normalized, operand.value))
            {
                if (sub->m_measuringLayout || normalized.GetLength() > 256)
                    return false;
                AssNumeric::Context context{};
                if (sub->m_layoutVariables)
                    context = *sub->m_layoutVariables;
                else
                    std::fill(context.begin() + AssNumeric::Width, context.end(),
                        std::numeric_limits<double>::quiet_NaN());
                context[AssNumeric::End] = context[AssNumeric::Duration] = m_delay;
                context[AssNumeric::Mid] = m_delay / 2.0;
                if (!m_overrideTags->Expression(normalized, timing).Evaluate(context, operand.value))
                    return false;
            }
        }
        else if (!ReadPaintNumber(input, operand.value))
            return false;
        if (negate) operand.value = -operand.value;
        return std::abs(operand.value) <= (timing ? double(INT_MAX) + 1 : 1000000.0);
    };
    const auto readNumber = [&](const CStringW& text, double& result) {
        AssNumeric::Operand value;
        if (!readOperand(text, false, false, value) || value.relative)
            return false;
        result = value.value;
        return true;
    };
    const auto readField = [&](const std::vector<CStringW>& args, bool inverse, bool positioned, KfxPaint::Paint& field, bool border = false) {
        if (!ReadPaintField(args, inverse, field, positioned ? 4 : 0, readNumber, border))
            return false;
        if (positioned)
        {
            double coordinates[4];
            for (int i = 0; i < 4; ++i)
                if (!readNumber(args[i], coordinates[i]))
                    return false;
            const double left = sub->m_relativeTo == 1 ? m_vidrect.left / 8.0 : 0;
            const double top = sub->m_relativeTo == 1 ? m_vidrect.top / 8.0 : 0;
            field.positioned = true;
            field.rect = {coordinates[0] * sub->m_scalex + left, coordinates[1] * sub->m_scaley + top,
                coordinates[2] * sub->m_scalex + left, coordinates[3] * sub->m_scaley + top};
        }
        return true;
    };
    const auto copyOutline = [&](const std::shared_ptr<const KfxPaint::OutlineStyle>& source) {
        auto state = source ? std::make_shared<KfxPaint::OutlineStyle>(*source) :
            std::make_shared<KfxPaint::OutlineStyle>();
        state->scaleX = (m_fScaledBAS ? sub->m_scalex : 1) * 8;
        state->scaleY = (m_fScaledBAS ? sub->m_scaley : 1) * 8;
        return state;
    };
    const auto editOutlineAlpha = [&](unsigned alpha, double progress) {
        if (!style.nativeOutline || progress <= 0)
            return;
        auto state = copyOutline(style.nativeOutline);
        for (auto& layer : state->layers)
        {
            if (!layer.number) continue;
            const auto from = layer.inverseAlpha >= 0 ? unsigned(layer.inverseAlpha) : unsigned(style.alpha[2]);
            KfxPaint::Paint solid;
            solid.solid = alpha;
            const int part = KfxPaint::NativeSlideStart + int(layer.number - 1) * 2 + 1;
            layer.paint[1] = ResolvePaintSource(*sub, layer.paint[1], std::move(solid), from,
                true, progress, fAnimate && slides() && layer.paint[1] ? slides()->Width(part) : -1, slideDirection(), true, fAnimate, true);
            layer.inverseAlpha = KfxPaint::Mix(from, alpha, progress, true, false);
        }
        style.nativeOutline = std::move(state);
    };
#endif
    for (const auto& tag : compiled ? *compiled : *tags)
    {
        const auto& cmd = tag.command;
        const auto& params = tag.parameters;
#ifdef _VSMOD
        if (sub->m_reuseTransform && (!tag.fixedTransformInput ||
            (fAnimate && (cmd == L"pos" || cmd == L"t"))))
            sub->m_reuseTransform = false;
#endif
#ifdef _LUA
        // Direct function call!
        if(!compiled && !sub->m_measuringLayout && m_overrideTags->IsLuaFunction(*this, tag.rawCommand))
        {
            hasExternalLua = true;
            // Find function =D
            const CStringA Func(tag.rawCommand);
            lua_getglobal(L, Func);

            // Create line table
            lua_newtable(L);
            LuaAddIntegerField(L, "time", m_time);
            LuaAddIntegerField(L, "start", m_start);
            LuaAddIntegerField(L, "end", m_end);
            LuaAddIntegerField(L, "length", m_delay);
            LuaAddIntegerField(L, "id", m_entry);
            if(fAnimate)
                LuaAddNumberField(L, "animate", CalcAnimation(1.0, 0.0, true));

            // Saved user data
            {
                CStringA index;
                index.Format("sub_%d", m_entry);
                lua_getglobal(L, index);
                if(lua_istable(L, -1))
                    lua_setfield(L, -2, "user");
                else
                    lua_pop(L, 1);
            }
            // Push arguments
            for(int arg = 0; arg < tag.rawCount; arg++)
            {
                CStringA Param(params[arg]);
                lua_pushstring(L, Param);
            }
            if (lua_pcall(L, tag.rawCount + 1, 1, 0) != 0)
            {
                // error
                CString ErrorText = L"Error: ";
                CString LuaErrorText(lua_tostring(L, -1));
                lua_pop(L, 1);
                LuaError(ErrorText + LuaErrorText);
            }
            else
            {
                // Retrieve result
                if (!lua_istable(L, -1))
                    LuaError(L"Line function must return a table");
                else
                {
                    sub->m_fAnimated = true;
                    ParseLuaTable(sub, style);
                }
                lua_pop(L, 1);
            }
            continue;
        }
#endif
#ifdef _VSMOD
        if (sub->m_chat && ApplyChatTag(*sub->m_chat, tag, style, fAnimate)) continue;
        if (tag.geometryField)
        {
            double& field = style.*tag.geometryField;
            const double n = CalcAnimation(tag.geometryTarget, field, fAnimate);
            field = tag.clampScale && n < 0 ? 0 : n;
            continue;
        }
#endif
        CStringW p = params.size() > 0 ? params[0] : L"";

#ifdef _VSMOD
        if (tag.extension == ExtensionTag::Pattern)
        {
            using P = PatternTag;
            using namespace KfxPaint;
            const auto& pattern = tag.pattern;
            const auto suffix = cmd.Mid(pattern.prefix).Trim();
            const auto& value = tag.parenthesized ? p : suffix;
            if ((tag.parenthesized && !suffix.IsEmpty()) ||
                (pattern.kind != P::Cycle && params.size() > 1))
                continue;
            if (pattern.kind == P::Cycle)
            {
                if (fAnimate || !tag.parenthesized || params.size() < 2 || params.size() > 33) continue;
                const wchar_t* modeValue = p;
                const int mode = ReadDecimalDigit(modeValue);
                if ((mode != 1 && mode != 2) || *modeValue) continue;
                std::vector<Value> palette;
                for (size_t i = 1; i < params.size(); ++i)
                {
                    Value rgb;
                    if (!ReadPaintValue(params[i], false, rgb)) break;
                    palette.push_back(rgb);
                }
                if (palette.size() + 1 != params.size()) continue;
                if (!sub->m_cycles) sub->m_cycles = std::make_unique<Cycles>();
                sub->m_cycles->Set(pattern.target, mode, std::move(palette));
                if (pattern.target < 3)
                {
                    const unsigned part = pattern.target * 2;
                    if (style.mod_grad.paint || style.mod_grad.mode[pattern.target] == 1)
                        SetPaintPart(style, part, {});
                    style.mod_grad.legacyParts &= ~(1u << part);
                    if (style.mod_grad.mode[pattern.target] == 2) style.mod_grad.mode[pattern.target] = 0;
                }
                else if (style.nativeOutline)
                {
                    auto rings = copyOutline(style.nativeOutline);
                    EditOutlineLayer(*rings, pattern.target - 2).paint[0].reset();
                    style.nativeOutline = std::move(rings);
                }
                continue;
            }
            auto shade = style.mod_grad.paint ? std::make_shared<Sources>(*style.mod_grad.paint) :
                std::make_shared<Sources>();
            auto dots = shade->dots ? std::make_shared<DotState>(*shade->dots) : std::make_shared<DotState>();
            auto& layer = dots->layers[pattern.target];
            if (pattern.kind == P::Propagate)
            {
                if (fAnimate || (!value.IsEmpty() && value != L"0" && value != L"1")) continue;
                dots->propagate = value != L"0";
            }
            else if (pattern.kind == P::DotColor)
            {
                Value rgb;
                if (!ReadPaintValue(value, false, rgb)) continue;
                layer.color = layer.color < 0 ? int(rgb) :
                    int(Mix(Value(layer.color), rgb, paintProgress(), false, false));
            }
            else
            {
                AssNumeric::Operand number;
                if (!readOperand(value, false, false, number)) continue;
                auto& dimension = pattern.kind == P::DotDiameter ? layer.diameter : layer.spacing;
                const auto current = (std::max)(0., dimension);
                const auto target = number.Resolve(current);
                if (!std::isfinite(target) || target > 10000) continue;
                dimension = CalcAnimation((std::max)(0., target), current, fAnimate);
            }
            shade->dots = std::move(dots);
            style.mod_grad.paint = std::move(shade);
            continue;
        }
        const bool layout = tag.extension == ExtensionTag::Layout;
        if (layout && !cmd.Find(L"scroll"))
        {
            if (fAnimate || sub->m_measuringLayout || sub->m_chat) continue;
            if (cmd == L"scroll0" && params.empty())
                sub->m_scrollGroup = 0;
            else if (cmd == L"scroll" && tag.parenthesized && sub->m_scrollContexts.size() < 64)
            {
                NativeScroll::Context context;
                context.visibleRows = sub->m_scrollRows;
                if (context.Parse(params, sub->m_scrollDuration))
                {
                    sub->m_scrollContexts.push_back(std::move(context));
                    sub->m_scrollGroup = unsigned(sub->m_scrollContexts.size());
                    sub->m_curve.reset();
                }
            }
            else if (params.size() == 1)
            {
                int value;
                if (NativeScroll::Integer(p, value))
                {
                    if (cmd == L"scrollt" && value >= 0) sub->m_scrollDuration = value;
                    if (cmd == L"scrollsl" && value > 0)
                    {
                        sub->m_scrollRows = value;
                        if (sub->m_scrollGroup)
                            sub->m_scrollContexts[sub->m_scrollGroup - 1].visibleRows = value;
                    }
                }
            }
            continue;
        }
        if (layout && cmd == L"wtan")
        {
            const wchar_t* value = p;
            const int digit = ReadDecimalDigit(value);
            if (!fAnimate && !sub->m_warpedAnchor && digit >= 1 && digit <= 9 && !*value)
                sub->m_warpedAnchor = digit;
            continue;
        }
        if (layout && (cmd == L"col" || cmd == L"colan" || cmd == L"colsp"))
        {
            if (fAnimate || sub->m_vertical) continue;
            if (cmd == L"col")
            {
                const wchar_t* digit = p;
                int group = ReadDecimalDigit(digit);
                if (group == 1 && *digit && ReadDecimalDigit(digit) == 0) group = 10;
                if (group < 0 || unsigned(group) > SemanticColumns::GroupCount || *digit) continue;
                if (sub->m_columns && sub->m_columns->group != unsigned(group))
                {
                    sub->m_columns->EndCell();
                    SemanticColumns::CopyFields(style, sub->m_columns->base, SemanticColumns::All);
                    sub->m_columns = nullptr;
                }
                if (group && !sub->m_columns && sub->m_columnBlocks.size() < 64)
                {
                    auto block = std::make_unique<SemanticColumns::Block>(style, unsigned(sub->m_columnBlocks.size() + 1), unsigned(group));
                    sub->m_columns = block.get();
                    sub->m_columnBlocks.push_back(std::move(block));
                    sub->m_curve.reset();
                }
            }
            else if (sub->m_columns)
            {
                auto& column = sub->m_columns->Current();
                if (cmd == L"colan" && !column.closed)
                {
                    const wchar_t* number = p;
                    const int anchor = ReadDecimalDigit(number);
                    if (anchor >= 1 && anchor <= 9 && !*number)
                    {
                        column.alignment = (anchor - 1) % 3 + 1;
                        column.hasAlignment = true;
                    }
                }
                else if (cmd == L"colsp")
                {
                    AssNumeric::Operand spacing;
                    if (readOperand(p, false, false, spacing))
                        column.spacing = (std::max)(1., (std::min)(8192., spacing.Resolve(column.spacing)));
                }
            }
            continue;
        }
        if (sub->m_columns && (cmd == L"k" || cmd == L"K" || cmd == L"kf" || cmd == L"ko" ||
            cmd == L"kO" || cmd == L"kt"))
            continue;
        const unsigned columnFields = sub->m_columns && !fAnimate ? SemanticColumns::DefaultFields(cmd) : 0;
        struct DefaultCapture
        {
            STSStyle* snapshot;
            STSStyle& style;
            unsigned fields;
            ~DefaultCapture() { if (snapshot) SemanticColumns::CopyFields(*snapshot, style, fields); }
        } remember{columnFields ? sub->m_columns->SpliceDefault(style, columnFields) : nullptr, style, columnFields};
        if (layout && !cmd.Find(L"furi"))
        {
            auto& ruby = sub->m_rubyOptions;
            const auto defaults = !compiled && sub->m_inherited ? sub->m_inherited->ruby : Furigana::Options{};
            if (cmd == L"furim")
            {
                if (!tag.parenthesized) continue;
                const double progress = CalcAnimation(1, 0, fAnimate);
                if (!(progress > 0)) continue;
                AssNumeric::Operand x, y;
                if (params.empty())
                {
                    ruby.marginX = CalcAnimation(defaults.marginX, ruby.marginX, fAnimate);
                    ruby.marginY = CalcAnimation(defaults.marginY, ruby.marginY, fAnimate);
                    if (progress >= 1) ruby.marginSet = defaults.marginSet;
                }
                else if (params.size() == 2 && readOperand(params[0], false, false, x) &&
                    readOperand(params[1], false, false, y))
                {
                    ruby.marginX = CalcAnimation(x.Resolve(ruby.marginX), ruby.marginX, fAnimate);
                    ruby.marginY = CalcAnimation(y.Resolve(ruby.marginY), ruby.marginY, fAnimate);
                    ruby.marginSet = true;
                }
            }
            else if (cmd == L"furipos")
            {
                if (!tag.parenthesized || !(CalcAnimation(1, 0, fAnimate) > 0)) continue;
                AssNumeric::Operand x, y;
                if (params.size() == 2 && readOperand(params[0], false, false, x) &&
                    readOperand(params[1], false, false, y))
                {
                    ruby.manual = true;
                    ruby.legacyPosition = compiled != nullptr;
                    const auto bounded = [](double value) { return (std::max)(-10000., (std::min)(10000., value)); };
                    ruby.offsetX = CalcAnimation(bounded(x.Resolve(ruby.offsetX)), ruby.offsetX, fAnimate);
                    ruby.offsetY = CalcAnimation(bounded(y.Resolve(ruby.offsetY)), ruby.offsetY, fAnimate);
                }
                else if (params.empty())
                {
                    ruby.offsetX = defaults.offsetX;
                    ruby.offsetY = defaults.offsetY;
                    ruby.manual = defaults.manual;
                    ruby.legacyPosition = defaults.legacyPosition;
                }
            }
            else if (cmd == L"furis" || cmd == L"furisx" || cmd == L"furisy" || cmd == L"furifsp")
            {
                const bool spacing = cmd == L"furifsp";
                AssNumeric::Operand value;
                if (!p.IsEmpty() && !readOperand(p, false, false, value)) continue;
                const auto update = [&](double& current, double inherited) {
                    const double target = p.IsEmpty() ? inherited : value.Resolve(current);
                    current = CalcAnimation((std::max)(spacing ? -512. : 0., (std::min)(512., target)), current, fAnimate);
                };
                if (spacing) update(ruby.spacing, defaults.spacing);
                else
                {
                    if (cmd != L"furisy") update(ruby.scaleX, defaults.scaleX);
                    if (cmd != L"furisx") update(ruby.scaleY, defaults.scaleY);
                }
            }
            else if (!fAnimate)
            {
                const wchar_t* begin = p;
                wchar_t* end = nullptr;
                const long value = std::wcstol(begin, &end, 10);
                if (*end) continue;
                if (cmd == L"furi") ruby.enabled = p.IsEmpty() ? defaults.enabled : value != 0;
                if (cmd == L"furiap") ruby.autoGap = p.IsEmpty() ? defaults.autoGap : value != 0;
                if (cmd == L"furiplaceauto") ruby.outward = p.IsEmpty() ? defaults.outward : value == 1;
                if (cmd == L"furichangepos") ruby.placement = p.IsEmpty() ? defaults.placement : value == 2 ? 2 : value ? 1 : 0;
                if (cmd == L"furistyle" && value >= 0 && value <= 2) ruby.style = p.IsEmpty() ? defaults.style : int(value);
            }
            continue;
        }
        if (layout && cmd == L"mpersp")
        {
            if (!tag.parenthesized) continue;
            auto pins = RenderGeometry::IdentityPins();
            if (params.size() == pins.size())
            {
                bool valid = true;
                for (size_t i = 0; i < pins.size(); ++i)
                {
                    auto value = params[i];
                    value.Trim();
                    const wchar_t* begin = value;
                    wchar_t* end = nullptr;
                    pins[i] = std::wcstod(begin, &end);
                    if (begin == end || *end || !std::isfinite(pins[i])) { valid = false; break; }
                }
                if (!valid) continue;
            }
            else if (params.size() > 1 || !p.IsEmpty()) continue;
            const auto& from = sub->m_perspectivePins ? *sub->m_perspectivePins : RenderGeometry::IdentityPins();
            for (size_t i = 0; i < pins.size(); ++i)
                pins[i] = CalcAnimation(pins[i], from[i], fAnimate);
            sub->m_perspectivePins = std::make_unique<RenderGeometry::Pins>(pins);
            continue;
        }
        if (layout && cmd == L"vts")
        {
            if (!fAnimate && params.size() == 1)
            {
                const wchar_t* value = p;
                const int digit = ReadDecimalDigit(value);
                if (!*value && digit == 0)
                    sub->m_verticalStopGroup = 0;
                else if (!*value && digit == 1 && !sub->m_verticalStopGroup)
                    sub->m_verticalStopGroup = unsigned(sub->m_words.GetCount()) + 1;
            }
            continue;
        }
        if (layout && (cmd == L"vert" || cmd == L"vtype" || cmd == L"vdir" || cmd == L"vsp" || cmd == L"vcolsp"))
        {
            if (fAnimate || !sub->m_words.IsEmpty() || sub->m_columns) continue;
            if (cmd == L"vsp" || cmd == L"vcolsp")
            {
                AssNumeric::Operand operand;
                auto& spacing = cmd == L"vsp" ? sub->m_verticalSpacing : sub->m_verticalColumnGap;
                if (p.IsEmpty()) spacing = 0;
                else if (readOperand(p, false, false, operand)) spacing = operand.Resolve(spacing);
            }
            else
            {
                const wchar_t* value = p;
                const int digit = p.IsEmpty() ? 0 : ReadDecimalDigit(value);
                const int upper = cmd == L"vert" ? 1 : cmd == L"vdir" ? 2 : 3;
                if (digit < 0 || digit > upper || *value) continue;
                if (cmd == L"vert") sub->m_vertical = digit != 0;
                if (cmd == L"vdir") sub->m_verticalDirection = digit;
                if (cmd == L"vtype") sub->m_verticalProfile = digit;
            }
            continue;
        }
        if (layout && (cmd == L"ct" || cmd == L"ctan" || cmd == L"ctx" || cmd == L"cty"))
        {
            if (cmd == L"ctan" && !fAnimate && !sub->m_curveAnchor)
            {
                const wchar_t* value = p;
                const int digit = ReadDecimalDigit(value);
                if (digit >= 1 && digit <= 9 && !*value) sub->m_curveAnchor = digit;
            }
            else if (cmd == L"ctx" || cmd == L"cty")
            {
                AssNumeric::Operand operand;
                auto& current = cmd == L"ctx" ? sub->m_curveX : sub->m_curveY;
                if (p.IsEmpty()) current = 0;
                else if (readOperand(p, false, false, operand))
                    current = CalcAnimation(operand.Resolve(current), current, fAnimate);
            }
            continue;
        }
        if (tag.unicodeNumber && (cmd == L"an" || cmd == L"a" || cmd == L"kt" || cmd == L"k" || cmd == L"kO" ||
            cmd == L"K" || cmd == L"kf" || cmd == L"ko" || cmd == L"p" || cmd == L"q"))
            p = NormalizeNumericDigits(p);
        if (sub->m_keepRubyKaraoke && (cmd == L"k" || cmd == L"K" || cmd == L"kf" ||
            cmd == L"ko" || cmd == L"kO" || cmd == L"kt"))
            sub->m_keepRubyKaraoke = false;
        if (tag.extendedScalar)
        {
            AssNumeric::Operand operand;
            bool handled = false;
            const auto scalar = [&](double& current, double units = 1., bool nonnegative = false,
                double limit = (std::numeric_limits<double>::max)()) {
                if (!readOperand(p, false, false, operand)) return;
                const double target = operand.Resolve(current / units) * units;
                const double value = CalcAnimation(target, current, fAnimate);
                if (std::isfinite(value))
                    current = (std::min)(limit, nonnegative ? (std::max)(0., value) : value);
            };
            if (cmd == L"fs")
            {
                scalar(style.fontSize, 1., false, 4096.);
                if (style.fontSize <= 0) style.fontSize = org.fontSize;
            }
            else if (cmd == L"fscx") scalar(style.fontScaleX, 1., true);
            else if (cmd == L"fscy") scalar(style.fontScaleY, 1., true);
            else if (cmd == L"fsp") scalar(style.fontSpacing);
            else if (cmd == L"fsvp") scalar(style.mod_verticalSpace, 8.);
            else if (cmd == L"fshp") scalar(style.mod_horizontalSpace, 8.);
            else if (cmd == L"fax") scalar(style.fontShiftX);
            else if (cmd == L"fay") scalar(style.fontShiftY);
            else if (cmd == L"fr" || cmd == L"frz") scalar(style.fontAngleZ);
            else if (cmd == L"frx") scalar(style.fontAngleX);
            else if (cmd == L"fry") scalar(style.fontAngleY);
            else if (cmd == L"z") scalar(style.mod_z, 80.);
            else if (cmd == L"frs" || cmd == L"pbo")
            {
                auto& current = cmd == L"frs" ? style.mod_fontOrient : m_polygonBaselineOffset;
                double value = current;
                scalar(value, cmd == L"frs" ? 10. : 1.);
                current = int(value);
            }
            else if (cmd == L"rnd" || cmd == L"rndx" || cmd == L"rndy" || cmd == L"rndz")
            {
                auto apply = [&](int& current) {
                    double value = current;
                    scalar(value, 8.);
                    current = int(value);
                };
                if (cmd == L"rnd" || cmd == L"rndx") apply(style.mod_rand.X);
                if (cmd == L"rnd" || cmd == L"rndy") apply(style.mod_rand.Y);
                if (cmd == L"rnd" || cmd == L"rndz") apply(style.mod_rand.Z);
            }
            else if (cmd == L"bord" || cmd == L"xbord" || cmd == L"ybord")
            {
                if (cmd != L"ybord") scalar(style.outlineWidthX, 1., true, 256.);
                if (cmd != L"xbord") scalar(style.outlineWidthY, 1., true, 256.);
            }
            else if (cmd == L"shad" || cmd == L"xshad" || cmd == L"yshad")
            {
                if (cmd != L"yshad") scalar(style.shadowDepthX);
                if (cmd != L"xshad") scalar(style.shadowDepthY);
            }
            else if (cmd == L"blur" || cmd == L"xblur" || cmd == L"yblur")
            {
                if (cmd != L"yblur") scalar(style.fGaussianBlurX, 1., true, 100.);
                if (cmd != L"xblur") scalar(style.fGaussianBlurY, 1., true, 100.);
            }
            else if (cmd == L"be")
            {
                double value = style.fBlur;
                scalar(value, 1., true);
                style.fBlur = int((std::min)(127., value));
            }
            else handled = true;
            if (!handled) continue;
        }

        if (!p.IsEmpty() && p[0] == L'$')
        {
            const bool numbered = cmd.GetLength() == 2 && cmd[0] >= L'1' && cmd[0] <= L'4';
            const bool color = cmd == L"c" || (numbered && cmd[1] == L'c');
            const bool inverse = cmd == L"alpha" || (numbered && cmd[1] == L'a');
            if (color || inverse)
            {
                KfxPaint::Value value;
                if (!ReadPaintValue(p, inverse, value)) continue;
                p.Format(L"%lX", static_cast<unsigned long>(inverse ? value : revcolor(value)));
            }
        }

        if (tag.extension == ExtensionTag::DecorationBand)
        {
            using D = DecorationBandTag;
            using namespace KfxPaint;
            D d;
            ReadDecorationBandTag(cmd, d);
            if (tag.parenthesized && !d.argument.IsEmpty()) continue;
            const auto& argument = tag.parenthesized ? p : d.argument;
            const auto n = params.size();
            const bool reset = argument.IsEmpty() && n <= 1;
            if (paintProgress() <= 0) continue;
            const DecorationBandStyle empty;
            const auto& defaults = org.decorationBands ? (*org.decorationBands)[d.kind] : empty;
            auto state = style.decorationBands
                ? std::make_shared<std::array<DecorationBandStyle, 2>>(*style.decorationBands)
                : std::make_shared<std::array<DecorationBandStyle, 2>>();
            auto& band = (*state)[d.kind];
            const auto bound = [](double value, double minimum, double maximum) {
                return (std::max)(minimum, (std::min)(value, maximum));
            };
            const auto scalar = [&](const CStringW& text, double from, double& result,
                double minimum = -8192., double maximum = 8192.) {
                AssNumeric::Operand operand;
                if (!readOperand(text, false, false, operand)) return false;
                result = CalcAnimation(bound(operand.Resolve(from), minimum, maximum), from, fAnimate);
                return true;
            };
            if (d.property == D::Gradient)
            {
                Paint target;
                if (reset) band.gradient = defaults.gradient;
                else
                {
                    if (!readField(params, false, false, target)) continue;
                    auto from = band.gradient;
                    if (!from && band.color < 0 && style.decoration) from = style.decoration->paint[0];
                    if (!from && band.color < 0 && (!style.decoration || style.decoration->color < 0) && style.mod_grad.paint)
                        from = style.mod_grad.paint->parts[0];
                    const auto solid = band.color >= 0 ? band.color : style.decoration && style.decoration->color >= 0
                        ? style.decoration->color : revcolor(style.colors[0]);
                    band.gradient = ResolvePaintSource(*sub, from, std::move(target), solid, false, paintProgress(), -1, {});
                    band.color = -1;
                }
            }
            else if (d.property == D::Padding)
            {
                if (n > 2) continue;
                if (reset) { band.left = defaults.left; band.right = defaults.right; }
                else if (!scalar(argument, band.left, band.left) ||
                    !scalar(n == 2 ? params[1] : argument, band.right, band.right)) continue;
            }
            else
            {
                if (n > 1) continue;
                switch (d.property)
                {
                case D::Extend: case D::Separate: case D::Plane:
                {
                    if (fAnimate && d.property != D::Extend) continue;
                    double number = 0;
                    if (!reset && (!readNumber(argument, number) || number != std::floor(number) ||
                        number < 0 || number > (d.property == D::Plane ? 2 : 1))) continue;
                    if (d.property == D::Plane) band.plane = reset ? defaults.plane : unsigned(number);
                    else if (d.property == D::Separate) band.separate = reset ? defaults.separate : number != 0;
                    else band.extend = reset ? defaults.extend : number != 0;
                    break;
                }
                case D::Thickness:
                {
                    if (reset) { band.thickness = defaults.thickness; band.fontThickness = defaults.fontThickness; break; }
                    const bool percent = argument[argument.GetLength() - 1] == L'%';
                    AssNumeric::Operand operand;
                    if (!readOperand(percent ? argument.Left(argument.GetLength() - 1) : argument, false, false, operand)) continue;
                    const double distance = percent ? (operand.relative ? band.thickness : 0) :
                        bound(operand.Resolve(band.thickness), 0., 8192.);
                    const double relative = percent ? bound(operand.Resolve(band.fontThickness * 100) / 100, 0., 8192.) :
                        (operand.relative ? band.fontThickness : 0);
                    band.thickness = CalcAnimation(distance, band.thickness, fAnimate);
                    band.fontThickness = CalcAnimation(relative, band.fontThickness, fAnimate);
                    break;
                }
                case D::Offset: case D::Radius:
                {
                    const bool radius = d.property == D::Radius;
                    auto& value = radius ? band.radius : band.offset;
                    if (reset) value = radius ? defaults.radius : defaults.offset;
                    else if (!scalar(argument, value, value, radius ? 0. : -8192.)) continue;
                    break;
                }
                case D::Border: case D::Shadow: case D::Blur:
                {
                    const bool shadow = d.property == D::Shadow;
                    const bool blur = d.property == D::Blur;
                    auto field = shadow ? &DecorationBandStyle::shadow : blur ? &DecorationBandStyle::blur : &DecorationBandStyle::border;
                    if (reset) band.*field = defaults.*field;
                    else
                    {
                        double value;
                        const double inherited = shadow ? style.shadowDepthY : blur ? style.fGaussianBlurY : style.outlineWidthY;
                        const double from = band.*field == InheritedDecorationEffect ? inherited : band.*field;
                        if (!scalar(argument, from, value, shadow ? -8192. : 0., blur ? 100. : 8192.)) continue;
                        band.*field = value;
                    }
                    break;
                }
                case D::Color: case D::Alpha: case D::BorderColor: case D::BorderAlpha:
                {
                    const bool border = d.property == D::BorderColor || d.property == D::BorderAlpha;
                    const bool inverse = d.property == D::Alpha || d.property == D::BorderAlpha;
                    auto field = border ? (inverse ? &DecorationBandStyle::borderAlpha : &DecorationBandStyle::borderColor) :
                        (inverse ? &DecorationBandStyle::alpha : &DecorationBandStyle::color);
                    const int channel = border ? 2 : 0;
                    auto& solid = band.*field;
                    if (reset)
                    {
                        solid = defaults.*field;
                        if (!border) (inverse ? band.alphaGradient : band.gradient) = inverse ? defaults.alphaGradient : defaults.gradient;
                        break;
                    }
                    Value value = 0;
                    if (!ReadPaintValue(argument, inverse, value)) continue;
                    const int shared = border || !style.decoration ? -1 : inverse ? style.decoration->inverseAlpha : style.decoration->color;
                    const Value from = solid >= 0 ? solid : shared >= 0 ? shared : inverse ? style.alpha[channel] : revcolor(style.colors[channel]);
                    if (!border)
                    {
                        auto& fieldPaint = inverse ? band.alphaGradient : band.gradient;
                        auto previous = fieldPaint;
                        if (!previous && solid < 0 && style.decoration) previous = style.decoration->paint[int(inverse)];
                        if (!previous && solid < 0 && shared < 0 && style.mod_grad.paint) previous = style.mod_grad.paint->parts[int(inverse)];
                        Paint target;
                        target.solid = value;
                        fieldPaint = ResolvePaintSource(*sub, previous, std::move(target), from, inverse, paintProgress(), -1, {});
                    }
                    solid = int(Mix(from, value, paintProgress(), inverse, false));
                    break;
                }
                default: break;
                }
            }
            style.decorationBands = (*state)[0].Active() || (*state)[1].Active() ? std::move(state) : nullptr;
            continue;
        }

        if (tag.extension == ExtensionTag::Decoration)
        {
            using namespace KfxPaint;
            bool decorationAlpha;
            CStringW decorationArgument;
            ReadDecorationScalar(cmd, decorationAlpha, decorationArgument);
            if (params.size() > 1 || (!params.empty() && !decorationArgument.IsEmpty())) continue;
            const auto& argument = params.empty() ? decorationArgument : p;
            const auto progress = paintProgress();
            if (progress <= 0) continue;
            const bool reset = argument.IsEmpty();
            Value value = 0;
            if (!reset && !ReadPaintValue(argument, decorationAlpha, value)) continue;
            auto deco = style.decoration ? std::make_shared<DecorationPaint>(*style.decoration) :
                std::make_shared<DecorationPaint>();
            auto& solid = decorationAlpha ? deco->inverseAlpha : deco->color;
            const Value from = solid >= 0 ? Value(solid) : decorationAlpha ? style.alpha[0] : revcolor(style.colors[0]);
            auto& source = deco->paint[int(decorationAlpha)];
            Paint target;
            target.solid = value;
            source = reset ? Source{} : ResolvePaintSource(*sub, source, std::move(target), from, decorationAlpha,
                progress, fAnimate && slides() && source ? slides()->Width(DecorationSlideStart + int(decorationAlpha)) : -1,
                slideDirection());
            solid = reset ? -1 : int(Mix(from, value, progress, decorationAlpha, false));
            style.decoration = std::move(deco);
            continue;
        }

        if (tag.extension == ExtensionTag::Box)
        {
            const wchar_t* name = cmd;
            if (!wcsncmp(name, L"bs", 2))
            {
                if (!fAnimate && sub->m_borderStyleOverride < 0 && params.empty())
                {
                    if (!wcscmp(name + 2, L"1")) sub->m_borderStyleOverride = 0;
                    if (!wcscmp(name + 2, L"3")) sub->m_borderStyleOverride = 1;
                    if (!wcscmp(name + 2, L"4")) sub->m_borderStyleOverride = 2;
                    if (!wcscmp(name + 2, L"5")) sub->m_borderStyleOverride = 3;
                }
                continue;
            }
            name += 3;
            if (params.empty() && (*name == L'0' || *name == L'1') && !name[1])
            {
                if (!fAnimate || paintProgress() == 1) sub->m_boxMode = *name - L'0';
                continue;
            }
            auto box = style.boxShape ? std::make_shared<KfxPaint::BoxShape>(*style.boxShape) :
                std::make_shared<KfxPaint::BoxShape>();
            if (*name == L'r')
            {
                ++name;
                AssNumeric::Operand radius;
                if ((params.empty() && (!*name || readOperand(CStringW(name), false, false, radius))) ||
                    (!*name && params.size() == 1 && readOperand(p, false, false, radius)))
                {
                    box->radius = (std::max)(0., CalcAnimation(radius.Resolve(box->radius), box->radius, fAnimate));
                    style.boxShape = std::move(box);
                }
            }
            else if (*name == L'p')
            {
                ++name;
                const int first = *name == L'y' ? 2 : 0;
                const int count = *name == L'x' || *name == L'y' ? 2 : 4;
                if (count == 2) ++name;
                const bool tuple = !*name && params.size() == size_t(count);
                AssNumeric::Operand scalar;
                if (!tuple && (!params.empty() || !readOperand(CStringW(name), true, false, scalar)))
                    continue;
                bool valid = true;
                for (int i = 0; i < count; ++i)
                {
                    auto value = scalar;
                    if (tuple)
                    {
                        if (!readOperand(params[i], true, false, value))
                        {
                            valid = false;
                            break;
                        }
                    }
                    auto& padding = box->padding[first + i];
                    padding = (std::max)(0., CalcAnimation(value.Resolve(padding), padding, fAnimate));
                }
                if (valid) style.boxShape = std::move(box);
            }
            continue;
        }

        if (tag.extension == ExtensionTag::Outline)
        {
            using P = OutlineProperty;
            using namespace KfxPaint;
            OutlineTag outline;
            ReadOutlineTag(cmd, outline);
            const auto property = outline.property;
            const bool base = !outline.box && outline.layer == 0;
            const int channel = outline.box ? 3 : 2;
            auto& ringState = outline.box ? style.boxRings : style.nativeOutline;
            const bool inverse = property == P::Alpha || property == P::AlphaCorners ||
                property == P::AlphaGradient || property == P::AlphaSlide;
            const bool waitingField = property == P::WaitingGradient || property == P::WaitingCorners;
            const int part = waitingField || property == P::WaitingSlide ? WaitingSlidePart :
                (outline.box ? BoxSlideStart + 2 * int(outline.layer) :
                base ? 4 : NativeSlideStart + 2 * int(outline.layer - 1)) + int(inverse);
            const double progress = paintProgress();
            if (progress <= 0 || (!params.empty() && !outline.argument.IsEmpty()))
                continue;
            const auto& argument = params.empty() ? outline.argument : p;
            if (property == P::Slide || property == P::AlphaSlide || property == P::WaitingSlide)
            {
                if (params.size() > 1) continue;
                double value = 0;
                if (argument == L"off") value = -2;
                else if (!argument.IsEmpty())
                {
                    AssNumeric::Operand width;
                    if (!readOperand(argument, false, false, width)) continue;
                    value = width.Resolve(slides() ? (std::max)(0., slides()->Width(part)) : 0.);
                    if (value < 0) continue;
                    if (!value) value = -1;
                }
                auto& state = editSlides();
                (property == P::WaitingSlide ? state.waiting : outline.box ? state.box[part - BoxSlideStart] :
                    base ? state.channels[part] : state.outline[part - NativeSlideStart]) = value;
                continue;
            }
            const bool positioned = property == P::Positioned;
            const bool gradient = property == P::Gradient || property == P::AlphaGradient ||
                property == P::WaitingGradient || positioned;
            const bool corners = property == P::Corners || property == P::AlphaCorners || property == P::WaitingCorners;
            const double width = fAnimate && slides() ? slides()->Width(part) : -1;
            if (gradient || corners)
            {
                Paint target;
                const bool reset = params.empty() && (positioned ? tag.parenthesized && !fAnimate :
                    argument.IsEmpty() || argument == L"0");
                if (!reset && gradient && !readField(params, inverse, positioned, target, true))
                    continue;
                if (!reset && corners)
                {
                    if (params.size() != 4) continue;
                    target.kind = Paint::Kind::Corners;
                    for (const auto& a : params)
                    {
                        Value value;
                        if (!ReadPaintValue(a, inverse, value)) break;
                        target.stops.push_back({0, value});
                    }
                    if (target.stops.size() != 4) continue;
                }
                if (!outline.box && !inverse && !waitingField && !reset)
                    stopCycle(outline.layer + 2);
                if (waitingField)
                {
                    auto state = copyOutline(ringState);
                    auto& layer = EditOutlineLayer(*state, 0);
                    const Value solid = layer.waitingColor >= 0 ? Value(layer.waitingColor) : revcolor(style.colors[2]);
                    layer.waitingPaint = reset ? Source{} : ResolvePaintSource(*sub,
                        layer.waitingPaint, std::move(target), solid, false, progress, width, slideDirection(), true, fAnimate, true);
                    ringState = std::move(state);
                }
                else if (base)
                {
                    const Value solid = inverse ? style.alpha[2] : revcolor(style.colors[2]);
                    Source old = style.mod_grad.paint ? style.mod_grad.paint->parts[part] : Source{};
                    if (positioned && reset && (!old || !old->positioned)) continue;
                    if (!old && width >= 0 && (style.mod_grad.legacyParts & (1u << part)))
                        old = std::make_shared<const Paint>(PaintCorners(style, 2, inverse));
                    SetPaintPart(style, part, reset ? Source{} : ResolvePaintSource(*sub,
                        std::move(old), std::move(target), solid, inverse, progress, width, slideDirection(), true, fAnimate, true));
                    style.mod_grad.legacyParts &= ~(1u << part);
                }
                else
                {
                    auto state = copyOutline(ringState);
                    auto& layer = EditOutlineLayer(*state, outline.layer);
                    const int component = int(inverse);
                    if (positioned && reset && (!layer.paint[component] || !layer.paint[component]->positioned))
                        continue;
                    const int fallback = inverse ? layer.inverseAlpha : layer.color;
                    const Value solid = fallback >= 0 ? Value(fallback) :
                        inverse ? style.alpha[channel] : revcolor(style.colors[channel]);
                    layer.paint[component] = reset ? Source{} : ResolvePaintSource(*sub,
                        layer.paint[component], std::move(target), solid, inverse, progress, width, slideDirection(), true, fAnimate, true);
                    ringState = std::move(state);
                }
                continue;
            }
            if (params.size() > 1) continue;
            if (property == P::Color || property == P::Alpha || property == P::Waiting)
            {
                const bool reset = argument.IsEmpty();
                Value value = inverse ? org.alpha[channel] : revcolor(org.colors[channel]);
                if (!reset && !ReadPaintValue(argument, inverse, value)) continue;
                if (!outline.box && property == P::Color) stopCycle(outline.layer + 2);
                if (base && property != P::Waiting)
                {
                    const Value from = inverse ? style.alpha[2] : revcolor(style.colors[2]);
                    Paint target;
                    target.solid = value;
                    ApplyPaintPart(*sub, style, part, std::move(target), progress, width, slideDirection());
                    style.mod_grad.legacyParts &= ~(1u << part);
                    const Value mixed = Mix(from, value, progress, inverse, false);
                    if (inverse) style.alpha[2] = BYTE(mixed);
                    else style.colors[2] = revcolor(mixed);
                }
                else
                {
                    auto state = copyOutline(ringState);
                    auto& layer = EditOutlineLayer(*state, outline.layer);
                    auto& dest = property == P::Waiting ? layer.waitingColor : inverse ? layer.inverseAlpha : layer.color;
                    const Value from = dest >= 0 ? Value(dest) : inverse ? style.alpha[channel] : revcolor(style.colors[channel]);
                    if (property == P::Waiting)
                    {
                        Paint target;
                        target.solid = value;
                        const double waitingWidth = fAnimate && slides() ? slides()->Width(WaitingSlidePart) : -1;
                        layer.waitingPaint = reset ? Source{} : ResolvePaintSource(*sub, layer.waitingPaint,
                            std::move(target), from, false, progress, layer.waitingPaint ? waitingWidth : -1, slideDirection(), true, fAnimate, true);
                    }
                    else
                    {
                        Paint target;
                        target.solid = value;
                        auto& source = layer.paint[int(inverse)];
                        source = reset ? Source{} : ResolvePaintSource(*sub, source, std::move(target),
                            from, inverse, progress, source ? width : -1, slideDirection(), true, fAnimate, true);
                    }
                    dest = reset ? -1 : int(Mix(from, value, progress, inverse, false));
                    ringState = std::move(state);
                }
                continue;
            }

            const bool reset = argument.IsEmpty();
            AssNumeric::Operand value;
            if (!reset && !readOperand(argument, true, false, value)) continue;
            if (property == P::Blur || property == P::EdgeBlur)
            {
                auto state = copyOutline(ringState);
                auto& layer = EditOutlineLayer(*state, outline.layer);
                if (property == P::Blur)
                {
                    const double current = layer.blur >= 0 ? layer.blur : style.fGaussianBlurX;
                    layer.blur = reset ? -1 : CalcAnimation((std::max)(0., (std::min)(value.Resolve(current), 100.)),
                        current, fAnimate);
                }
                else
                {
                    const double current = layer.edgeBlur >= 0 ? layer.edgeBlur : style.fBlur;
                    layer.edgeBlur = reset ? -1 : int(CalcAnimation((std::max)(0., (std::min)(value.Resolve(current), 127.)),
                        current, fAnimate) + 0.5);
                }
                ringState = std::move(state);
                continue;
            }
            const bool applyX = property != P::WidthY;
            const bool applyY = property != P::WidthX;
            const auto animateSize = [&](double current, double fallback) {
                return (std::max)(0., CalcAnimation(reset ? fallback : value.Resolve(current), current, fAnimate));
            };
            if (base)
            {
                if (applyX) style.outlineWidthX = animateSize(style.outlineWidthX, org.outlineWidthX);
                if (applyY) style.outlineWidthY = animateSize(style.outlineWidthY, org.outlineWidthY);
            }
            else
            {
                auto state = copyOutline(ringState);
                auto& layer = EditOutlineLayer(*state, outline.layer);
                if (applyX) layer.x = animateSize(layer.x, 0.);
                if (applyY) layer.y = animateSize(layer.y, 0.);
                if (!outline.box && (layer.x > 0 || layer.y > 0))
                {
                    if (layer.color < 0) layer.color = revcolor(style.colors[2]);
                    if (layer.inverseAlpha < 0) layer.inverseAlpha = style.alpha[2];
                }
                ringState = std::move(state);
            }
            continue;
        }

        if (tag.extension == ExtensionTag::SlideDirection)
        {
            if (tag.parenthesized) continue;
            CStringW argument = cmd.Mid(5);
            argument.Trim();
            if (argument.IsEmpty())
            {
                if (slides() || defaultSlideDirection().IsSet())
                    editSlides().direction = defaultSlideDirection();
            }
            else
            {
                const auto contour = ReadContourDirection(argument);
                if (contour != KfxPaint::ContourDirection::None)
                {
                    editSlides().direction = {-1, contour};
                    continue;
                }
                double angle;
                if (!ReadPaintNumber(argument, angle)) continue;
                angle = std::fmod(angle, 360.0);
                if (angle < 0) angle += 360;
                editSlides().direction = { angle > 0 && angle < 360 ? angle : 0 };
            }
            continue;
        }

        if (tag.extension == ExtensionTag::Gradient)
        {
            PaintTag paint{};
            ReadPaintTag(cmd, paint);
            if (paint.slide)
            {
                if (params.size() > 1 || (!params.empty() && !paint.argument.IsEmpty())) continue;
                const CStringW& argument = params.empty() ? paint.argument : p;
                double setting = 0;
                if (argument == L"off") setting = -2;
                else if (!argument.IsEmpty())
                {
                    AssNumeric::Operand width;
                    if (!readOperand(argument, false, false, width)) continue;
                    const auto* state = slides();
                    const double current = !state ? 0. : paint.part < 0 ?
                        state->global : (std::max)(0., state->Width(paint.part));
                    setting = width.Resolve((std::max)(0., current));
                    if (setting < 0) continue;
                    if (setting == 0) setting = -1;
                }
                auto& state = editSlides();
                (paint.positionedAlpha ? state.positionedAlpha :
                    paint.decoration ? state.decoration[paint.part - KfxPaint::DecorationSlideStart] :
                    paint.part < 0 ? state.global : state.channels[paint.part]) = setting;
            }
            else if (paint.positionedAlpha)
            {
                if (!tag.parenthesized || !paint.argument.IsEmpty()) continue;
                auto& source = style.mod_grad.positionedOpacity;
                if (params.empty())
                {
                    if (!fAnimate) source = org.mod_grad.positionedOpacity;
                    continue;
                }
                constexpr unsigned maxScopes = 32;
                if (sub->m_positionedAlphaScopes >= maxScopes) continue;
                KfxPaint::Paint field;
                if (!readField(params, true, true, field)) continue;
                const double progress = paintProgress();
                if (progress <= 0) continue;
                source = ResolvePaintSource(*sub, source, std::move(field), 0, true, progress,
                    fAnimate && slides() ? slides()->Width(paint.part) : -1, slideDirection(), false, fAnimate);
                ++sub->m_positionedAlphaScopes;
            }
            else if (paint.decoration)
            {
                using namespace KfxPaint;
                const bool inverse = paint.part == DecorationSlideStart + 1;
                const auto progress = paintProgress();
                if (progress <= 0) continue;
                const bool reset = params.empty() && (paint.positioned ? tag.parenthesized && !fAnimate :
                    paint.argument.IsEmpty() || paint.argument == L"0");
                Paint field;
                if (!reset && (!paint.argument.IsEmpty() || !readField(params, inverse, paint.positioned, field)))
                    continue;
                auto deco = style.decoration ? std::make_shared<DecorationPaint>(*style.decoration) :
                    std::make_shared<DecorationPaint>();
                auto& source = deco->paint[int(inverse)];
                if (paint.positioned && reset && (!source || !source->positioned)) continue;
                const int own = inverse ? deco->inverseAlpha : deco->color;
                const Value solid = own >= 0 ? Value(own) : inverse ? style.alpha[0] : revcolor(style.colors[0]);
                source = reset ? Source{} : ResolvePaintSource(*sub, source, std::move(field), solid, inverse, progress,
                    fAnimate && slides() ? slides()->Width(paint.part) : -1, slideDirection(), false, fAnimate);
                style.decoration = std::move(deco);
            }
            else if (params.empty() && (paint.argument.IsEmpty() || paint.argument == L"0"))
            {
                if (!fAnimate && (!paint.positioned || (tag.parenthesized && paint.argument.IsEmpty() &&
                    style.mod_grad.paint && style.mod_grad.paint->parts[paint.part] &&
                    style.mod_grad.paint->parts[paint.part]->positioned)))
                {
                    style.mod_grad.legacyParts &= ~(1u << paint.part);
                    SetPaintPart(style, paint.part, org.mod_grad.paint ? org.mod_grad.paint->parts[paint.part] : KfxPaint::Source{});
                }
            }
            else if (paint.argument.IsEmpty())
            {
                KfxPaint::Paint field;
                if (readField(params, (paint.part & 1) != 0, paint.positioned, field, paint.part / 2 == 2))
                {
                    if (!(paint.part & 1)) stopCycle(unsigned(paint.part / 2));
                    const auto progress = paintProgress();
                    ApplyPaintPart(*sub, style, paint.part, std::move(field), progress,
                                   fAnimate && slides() ? slides()->Width(paint.part) : -1, slideDirection(), fAnimate);
                    if (progress > 0)
                    {
                        style.mod_grad.legacyParts &= ~(1u << paint.part);
                        if (!(paint.part & 1) && style.mod_grad.mode[paint.part / 2] == 2)
                            style.mod_grad.mode[paint.part / 2] = 0;
                    }
                }
            }
            continue;
        }

        // Feed ordinary paint tags into a transform only when extended paint
        // or an explicit slide setting already participates in that channel.
        const bool numbered = cmd.GetLength() >= 2 && cmd[0] >= L'1' && cmd[0] <= L'4';
        if (numbered && cmd.GetLength() == 3 && cmd[1] == L'v' && (cmd[2] == L'a' || cmd[2] == L'c'))
        {
            const int part = (cmd[0] - L'1') * 2 + int(cmd[2] == L'a');
            if (params.empty() && !fAnimate && !compiled)
            {
                if (org.mod_grad.paint && org.mod_grad.paint->parts[part])
                    SetPaintPart(style, part, org.mod_grad.paint->parts[part]);
                else if (style.mod_grad.paint && style.mod_grad.paint->parts[part])
                    SetPaintPart(style, part, {});
                const unsigned bit = 1u << part;
                style.mod_grad.legacyParts = (style.mod_grad.legacyParts & ~bit) | (org.mod_grad.legacyParts & bit);
                if (org.mod_grad.legacyParts & bit)
                {
                    const int channel = part / 2;
                    if (part & 1) std::copy_n(org.mod_grad.alpha[channel], 4, style.mod_grad.alpha[channel]);
                    else std::copy_n(org.mod_grad.color[channel], 4, style.mod_grad.color[channel]);
                    style.mod_grad.mode[channel] = 1;
                }
                continue;
            }
            if (!tag.validCorners) continue;
        }
        if (style.mod_grad.paint || slides())
        {
            const bool scalarColor = cmd == L"c" || (numbered && cmd.GetLength() == 2 && cmd[1] == L'c');
            const bool allAlpha = cmd == L"alpha";
            const bool scalarAlpha = allAlpha || (numbered && cmd.GetLength() == 2 && cmd[1] == L'a');
            if (scalarColor || scalarAlpha)
            {
                const int first = numbered ? cmd[0] - L'1' : 0;
                const auto progress = paintProgress();
                for (int channel = first; channel < (allAlpha ? 4 : first + 1); ++channel)
                {
                    const int part = channel * 2 + int(scalarAlpha);
                    const double width = fAnimate && slides() ? slides()->Width(part) : -1;
                    const auto& state = style.mod_grad.paint;
                    if ((!state || !state->parts[part]) &&
                        (width < 0 || !(style.mod_grad.legacyParts & (1u << part))))
                        continue;
                    KfxPaint::Paint solid;
                    solid.solid = scalarAlpha ? KfxPaint::Value(p.IsEmpty() ? org.alpha[channel] : wcstol(p, nullptr, 16) & 255) :
                        KfxPaint::Value(revcolor(p.IsEmpty() ? org.colors[channel] : wcstol(p, nullptr, 16) & 0xFFFFFF));
                    ApplyPaintPart(*sub, style, part, std::move(solid), progress, width, slideDirection());
                }
                if (progress <= 0)
                    continue;
            }
            if (numbered && cmd.GetLength() == 3 && cmd[1] == L'v' &&
                (cmd[2] == L'a' || cmd[2] == L'c') && tag.validCorners)
            {
                const bool inverseAlpha = cmd[2] == L'a';
                const int part = (cmd[0] - L'1') * 2 + int(inverseAlpha);
                const auto progress = paintProgress();
                if (progress <= 0) continue;
                if (!inverseAlpha) stopCycle(unsigned(part / 2));
                const double width = fAnimate && slides() ? slides()->Width(part) : -1;
                if (width >= 0 && progress < 1)
                {
                    KfxPaint::Paint corners;
                    corners.kind = KfxPaint::Paint::Kind::Corners;
                    for (int i = 0; i < 4; ++i)
                    {
                        KfxPaint::Value value;
                        if (!ReadPaintValue(params[i], inverseAlpha, value)) break;
                        corners.stops.push_back({0, value});
                    }
                    if (corners.stops.size() == 4)
                    {
                        ApplyPaintPart(*sub, style, part, std::move(corners), progress, width, slideDirection());
                        continue;
                    }
                }
                else if (style.mod_grad.paint && style.mod_grad.paint->parts[part])
                    SetPaintPart(style, part, {});
            }
        }
#endif

        if(cmd == "1c" || cmd == L"2c" || cmd == L"3c" || cmd == L"4c")
        {
            int i = cmd[0] - '1';
#ifdef _VSMOD
            stopCycle(unsigned(i));
#endif

            DWORD c = wcstol(p, NULL, 16);
            style.colors[i] = !p.IsEmpty()
                              ? (((int)CalcAnimation(c & 0xff, style.colors[i] & 0xff, fAnimate)) & 0xff
                                 | ((int)CalcAnimation(c & 0xff00, style.colors[i] & 0xff00, fAnimate)) & 0xff00
                                 | ((int)CalcAnimation(c & 0xff0000, style.colors[i] & 0xff0000, fAnimate)) & 0xff0000)
                              : org.colors[i];
#ifdef _VSMOD // patch m004. gradient colors
            style.mod_grad.colors[i] = style.colors[i];
            style.mod_grad.legacyParts &= ~(1u << (2 * i));
            if(!fAnimate)
            {
                style.mod_grad.mode[i] = style.mod_grad.paint && (style.mod_grad.legacyParts & (2u << (2 * i))) ? 1 : 0;
                for(int j = 0; j < 4; j++)
                {
                    style.mod_grad.color[i][j] = !p.IsEmpty()
                                                 ? revcolor(c & 0xffffff)
                                                 : org.mod_grad.color[i][j];
                }
            }
            else if(style.mod_grad.mode[i] != 0)
            {
                for(int j = 0; j < 4; j++)
                {
                    style.mod_grad.color[i][j] = !p.IsEmpty()
                                                 ? (((int)CalcAnimation(c & 0xff, style.mod_grad.color[i][j] & 0xff, fAnimate)) & 0xff
                                                    | ((int)CalcAnimation(c & 0xff00, style.mod_grad.color[i][j] & 0xff00, fAnimate)) & 0xff00
                                                    | ((int)CalcAnimation(c & 0xff0000, style.mod_grad.color[i][j] & 0xff0000, fAnimate)) & 0xff0000)
                                                 : org.colors[i];
                }
            }
#endif
        }
        else if(cmd == L"1a" || cmd == L"2a" || cmd == L"3a" || cmd == L"4a")
        {
            DWORD al = wcstol(p, NULL, 16) & 0xff;
            int i = cmd[0] - '1';
#ifdef _VSMOD
            if (i == 2 && style.nativeOutline)
                editOutlineAlpha(p.IsEmpty() ? org.alpha[2] : al, paintProgress());
#endif

            style.alpha[i] = !p.IsEmpty()
                             ? (BYTE)CalcAnimation(al, style.alpha[i], fAnimate)
                             : org.alpha[i];
#ifdef _VSMOD // patch m004. gradient colors
            style.mod_grad.alphas[i] = style.alpha[i];
            style.mod_grad.legacyParts &= ~(2u << (2 * i));
            style.mod_grad.b_images[i].alpha = 255 - style.alpha[i];
            if(!fAnimate)
            {
                //style.mod_grad.mode[i] = 0;
                for(int j = 0; j < 4; j++)
                {
                    style.mod_grad.alpha[i][j] = !p.IsEmpty()
                                                 ? al
                                                 : org.mod_grad.alpha[i][j];
                }
            }
            else if(style.mod_grad.mode[i] != 0)
            {
                for(int j = 0; j < 4; j++)
                {
                    style.mod_grad.alpha[i][j] = !p.IsEmpty()
                                                 ? (((int)CalcAnimation(al, style.mod_grad.alpha[i][j], fAnimate)))
                                                 : org.alpha[i];
                }
            }
#endif
        }
#ifdef _VSMOD // patch m010. png background
        else if(cmd == L"img" || cmd == L"1img" || cmd == L"2img" || cmd == L"3img" || cmd == L"4img")
        {
            const int i = cmd == L"img" ? 0 : cmd[0] - '1';

            if(params.size() >= 1)// file[,xoffset,yoffset[,angle]]
            {
                if(!fAnimate)
                {
                    CString fpath = !m_resPath.IsEmpty() ? m_resPath : m_path.Left(m_path.ReverseFind('\\') + 1);

                    bool t_init = false;
                    // buffer
                    for(ptrdiff_t k = 0, j = mod_images.GetCount(); k < j; k++)
                    {
                        MOD_PNGIMAGE t_temp = mod_images[k];
                        if(t_temp.filename == params[0]) // found buffered image
                        {
                            style.mod_grad.b_images[i] = t_temp;
                            t_init = true;
                            break;
                        }
                        if(t_temp.filename == fpath + params[0]) // found buffered image
                        {
                            style.mod_grad.b_images[i] = t_temp;
                            t_init = true;
                            break;
                        }
                    }
                    if(t_init)
                    {
                        style.mod_grad.mode[i] = 2;
                        stopCycle(unsigned(i));
                    }
                    else
                    {
                        // not found
                        MOD_PNGIMAGE t_temp;
                        if(t_temp.initImage(params[0])) // absolute path or default directory
                        {
                            style.mod_grad.mode[i] = 2;
                            stopCycle(unsigned(i));
                            style.mod_grad.b_images[i] = t_temp;
                            mod_images.Add(t_temp);
                        }
                        else
                        if(t_temp.initImage(fpath + params[0])) // path + relative path
                        {
                            style.mod_grad.mode[i] = 2;
                            stopCycle(unsigned(i));
                            style.mod_grad.b_images[i] = t_temp;
                            mod_images.Add(t_temp);
                        }
                    }
                }
                if(params.size() >= 3)
                {
                    style.mod_grad.b_images[i].xoffset = !p.IsEmpty()
                                                         ? CalcAnimation(wcstol(params[1], NULL, 10), style.mod_grad.b_images[i].xoffset, fAnimate)
                                                         : org.mod_grad.b_images[i].xoffset;
                    style.mod_grad.b_images[i].yoffset = !p.IsEmpty()
                                                         ? CalcAnimation(wcstol(params[2], NULL, 10), style.mod_grad.b_images[i].yoffset, fAnimate)
                                                         : org.mod_grad.b_images[i].yoffset;
                }
            }
        }
#endif
#ifdef _VSMOD // patch m004. gradient colors
        else if(cmd == L"1vc" || cmd == L"2vc" || cmd == L"3vc" || cmd == L"4vc")
        {
            int i = cmd[0] - '1';

            if(params.size() >= 4)
            {
                stopCycle(unsigned(i));
                style.mod_grad.legacyParts |= 1u << (2 * i);
                DWORD c;
                for(int j = 0; j < 4; j++)
                {
                    c = tag.corners[j];
                    if (!fAnimate && !p.IsEmpty())
                    {
                        style.mod_grad.color[i][j] = revcolor(c & 0xffffff);
                        continue;
                    }
                    style.mod_grad.color[i][j] = !p.IsEmpty()
                                                 ? (((int)CalcAnimation((c & 0xff0000) >> 16, style.mod_grad.color[i][j] & 0xff, fAnimate)) & 0xff
                                                    | ((int)CalcAnimation(c & 0xff00, style.mod_grad.color[i][j] & 0xff00, fAnimate)) & 0xff00
                                                    | ((int)CalcAnimation((c & 0xff) << 16, style.mod_grad.color[i][j] & 0xff0000, fAnimate)) & 0xff0000)
                                                 : org.mod_grad.color[i][j];
                }
                if (style.mod_grad.mode[i] == 0)
                {
                    for (int j = 0; j < 4; j++)
                    {
                        style.mod_grad.alpha[i][j] = style.alpha[i];
                    }
                }
                //if (!fAnimate)
                style.mod_grad.mode[i] = 1;

                if (i == 0 || i == 1)
                    style.mod_grad.mode[0] = style.mod_grad.mode[1] = 1;
            }
        }
        else if(cmd == L"1va" || cmd == L"2va" || cmd == L"3va" || cmd == L"4va")
        {
            int i = cmd[0] - '1';

            if(params.size() >= 4)
            {
                style.mod_grad.legacyParts |= 2u << (2 * i);
                int a;
                for(int j = 0; j < 4; j++)
                {
                    a = tag.corners[j];
                    style.mod_grad.alpha[i][j] = !p.IsEmpty()
                                                 ? (int)CalcAnimation(a, style.mod_grad.alpha[i][j], fAnimate) : org.mod_grad.alpha[i][j];
                }
                if(style.mod_grad.mode[i] == 0)
                {
                    for(int j = 0; j < 4; j++)
                    {
                        style.mod_grad.color[i][j] = revcolor(style.colors[i]);
                    }
                }
                //if (!fAnimate)
                style.mod_grad.mode[i] = 1;

                if (i == 0 || i == 1) {
                    style.mod_grad.mode[0] = style.mod_grad.mode[1] = 1;
                    style.mod_grad.bodyIsGradAlpha = true;
                }
            }
        }
#endif
        else if(cmd == L"alpha")
        {
#ifdef _VSMOD
            if (style.nativeOutline)
                editOutlineAlpha(p.IsEmpty() ? org.alpha[2] : wcstol(p, nullptr, 16) & 255, paintProgress());
#endif
            for(ptrdiff_t i = 0; i < 4; i++)
            {
                DWORD al = wcstol(p, NULL, 16) & 0xff;
                style.alpha[i] = !p.IsEmpty()
                                 ? (BYTE)CalcAnimation(al, style.alpha[i], fAnimate)
                                 : org.alpha[i];
#ifdef _VSMOD // patch m004. gradient colors
                style.mod_grad.alphas[i] = style.alpha[i];
                style.mod_grad.legacyParts &= ~(2u << (2 * i));
                if(!fAnimate)
                {
                    //style.mod_grad.mode[i] = 0;
                    for(int j = 0; j < 4; j++)
                    {
                        style.mod_grad.alpha[i][j] = !p.IsEmpty()
                                                     ? al
                                                     : org.mod_grad.alpha[i][j];
                        style.mod_grad.b_images[i].alpha = 255 - al;
                    }
                }
                else if(style.mod_grad.mode[i] != 0)
                {
                    for(int j = 0; j < 4; j++)
                    {
                        style.mod_grad.alpha[i][j] = !p.IsEmpty()
                                                     ? (((int)CalcAnimation(al, style.mod_grad.alpha[i][j], fAnimate)))
                                                     : org.alpha[i];
                        style.mod_grad.b_images[i].alpha = 255 - style.alpha[i];
                    }
                }
#endif
            }
        }
        else if(cmd == L"an")
        {
            int n = wcstol(p, NULL, 10);
            if(sub->m_scrAlignment < 0)
                sub->m_scrAlignment = (n > 0 && n < 10) ? n : org.scrAlignment;
        }
        else if(cmd == L"a")
        {
            int n = wcstol(p, NULL, 10);
            if(sub->m_scrAlignment < 0)
                sub->m_scrAlignment = (n > 0 && n < 12) ? ((((n - 1) & 3) + 1) + ((n & 4) ? 6 : 0) + ((n & 8) ? 3 : 0)) : org.scrAlignment;
        }
        else if(cmd == L"blur")
        {
            double dst = wcstod(p, NULL);
            double nx = CalcAnimation(dst, style.fGaussianBlurX, fAnimate);
            style.fGaussianBlurX = !p.IsEmpty()
                                  ? (nx < 0 ? 0 : nx)
                                      : org.fGaussianBlurX;
            double ny = CalcAnimation(dst, style.fGaussianBlurY, fAnimate);
            style.fGaussianBlurY = !p.IsEmpty()
                                    ? (ny < 0 ? 0 : ny)
                                      : org.fGaussianBlurY;
        }
        else if(cmd == L"bord")
        {
            double dst = wcstod(p, NULL);
            double nx = CalcAnimation(dst, style.outlineWidthX, fAnimate);
            style.outlineWidthX = !p.IsEmpty()
                                  ? (nx < 0 ? 0 : nx)
                                      : org.outlineWidthX;
            double ny = CalcAnimation(dst, style.outlineWidthY, fAnimate);
            style.outlineWidthY = !p.IsEmpty()
                                  ? (ny < 0 ? 0 : ny)
                                      : org.outlineWidthY;
        }
        else if(cmd == L"be")
        {
            int n = (int)(CalcAnimation(wcstol(p, NULL, 10), style.fBlur, fAnimate) + 0.5);
            style.fBlur = !p.IsEmpty()
                          ? n
                          : org.fBlur;
        }
        else if(cmd == L"b")
        {
            int n = wcstol(p, NULL, 10);
            style.fontWeight = !p.IsEmpty()
                               ? (n == 0 ? FW_NORMAL : n == 1 ? FW_BOLD : n >= 100 ? n : org.fontWeight)
                                   : org.fontWeight;
        }
#ifdef _VSMOD
        else if(cmd == L"clippos")
        {
            AssNumeric::Operand x, y;
            if (params.size() == 2 && tag.parenthesized &&
                readOperand(params[0], false, false, x) && readOperand(params[1], false, false, y))
            {
                sub->m_clipOffsetX = CalcAnimation(x.Resolve(sub->m_clipOffsetX), sub->m_clipOffsetX, fAnimate);
                sub->m_clipOffsetY = CalcAnimation(y.Resolve(sub->m_clipOffsetY, -1), sub->m_clipOffsetY, fAnimate);
            }
        }
        else if (cmd == L"clips")
        {
            AssNumeric::Operand scale;
            if (!tag.parenthesized && readOperand(p, false, false, scale))
            {
                const double target = scale.Resolve(sub->m_clipScale);
                if (std::isfinite(target) && target >= 0)
                    sub->m_clipScale = CalcAnimation(target, sub->m_clipScale, fAnimate);
            }
        }
#endif
        else if(cmd == L"clip" || cmd == L"iclip")
        {
            bool invert = (cmd == L"iclip");

            if ((params.size() == 1 || params.size() == 2) && !sub->m_pClipper
#ifdef _VSMOD
                && !sub->m_vectorClip
#endif
                )
            {
                const long level = params.size() == 2 ? std::wcstol(p, nullptr, 10) : 1;
                const double divisor = std::ldexp(1., int((std::max)(1L, (std::min)(level, 31L))) - 1);
#ifdef _VSMOD
#ifdef _LUA
                if (style.LuaClipStyleHandler.IsEmpty())
#endif
                {
                    if (!sub->m_measuringLayout)
                        sub->m_vectorClip = std::make_unique<CSubtitle::VectorClip>(CSubtitle::VectorClip{params.back(), divisor, invert});
                    continue;
                }
#endif           
#if defined (_VSMOD) && defined(_LUA)
                sub->m_pClipper = DNew CClipper(params.back(), CSize(m_size.cx >> 3, m_size.cy >> 3), sub->m_scalex / divisor, sub->m_scaley / divisor, invert, style.LuaClipStyleHandler, L, LuaLog, m_entry);
#else
                sub->m_pClipper = DNew CClipper(params.back(), CSize(m_size.cx >> 3, m_size.cy >> 3), sub->m_scalex / divisor, sub->m_scaley / divisor, invert);
#endif
            }
            else if(params.size() == 4)
            {
                CRect r;

                CPoint o(0, 0);

                if(sub->m_relativeTo == 1) // TODO: this should also apply to the other two clippings above
                {
                    o.x = m_vidrect.left >> 3;
                    o.y = m_vidrect.top >> 3;
                }
#ifdef _VSMOD
                if (tag.extendedArguments)
                {
                    const LONG previous[] = {sub->m_clip.left, sub->m_clip.top, sub->m_clip.right, sub->m_clip.bottom};
                    double resolved[4];
                    bool valid = true;
                    for (int i = 0; i < 4; ++i)
                    {
                        AssNumeric::Operand operand;
                        if (!readOperand(params[i], false, false, operand))
                        {
                            valid = false;
                            break;
                        }
                        const double scale = i % 2 ? sub->m_scaley : sub->m_scalex;
                        const double offset = i % 2 ? o.y : o.x;
                        const double dst = operand.relative ? previous[i] + operand.value * scale :
                            operand.value * scale + offset;
                        resolved[i] = CalcAnimation(dst, previous[i], fAnimate);
                    }
                    if (valid)
                    {
                        sub->m_hasRectClip = true;
                        sub->m_clipInverse = invert;
                        sub->m_clip.SetRect(int(resolved[0]), int(resolved[1]), int(resolved[2]), int(resolved[3]));
                    }
                    continue;
                }
                sub->m_hasRectClip = true;
#endif
                sub->m_clipInverse = invert;
                r.SetRect(
                    wcstol(params[0], NULL, 10),
                    wcstol(params[1], NULL, 10),
                    wcstol(params[2], NULL, 10),
                    wcstol(params[3], NULL, 10));

                sub->m_clip.SetRect(
                    (int)CalcAnimation(sub->m_scalex * r.left + o.x, sub->m_clip.left, fAnimate),
                    (int)CalcAnimation(sub->m_scaley * r.top + o.y, sub->m_clip.top, fAnimate),
                    (int)CalcAnimation(sub->m_scalex * r.right + o.x, sub->m_clip.right, fAnimate),
                    (int)CalcAnimation(sub->m_scaley * r.bottom + o.y, sub->m_clip.bottom, fAnimate));
            }
        }
        else if(cmd == L"c")
        {
#ifdef _VSMOD
            stopCycle(0);
#endif
            DWORD c = wcstol(p, NULL, 16);
            style.colors[0] = !p.IsEmpty()
                              ? (((int)CalcAnimation(c & 0xff, style.colors[0] & 0xff, fAnimate)) & 0xff
                                 | ((int)CalcAnimation(c & 0xff00, style.colors[0] & 0xff00, fAnimate)) & 0xff00
                                 | ((int)CalcAnimation(c & 0xff0000, style.colors[0] & 0xff0000, fAnimate)) & 0xff0000)
                              : org.colors[0];
#ifdef _VSMOD // patch m004. gradient colors
            style.mod_grad.colors[0] = style.colors[0];
            style.mod_grad.legacyParts &= ~1u;
            if(!fAnimate)
            {
                style.mod_grad.mode[0] = style.mod_grad.paint && (style.mod_grad.legacyParts & 2u) ? 1 : 0;
                for(int j = 0; j < 4; j++)
                {
                    style.mod_grad.color[0][j] = !p.IsEmpty()
                                                 ? ((int)c & 0xff
                                                    | (int)c & 0xff00
                                                    | (int)c & 0xff0000)
                                                 : org.mod_grad.color[0][j];
                }
            }
            else if(style.mod_grad.mode[0] != 0)
            {
                for(int j = 0; j < 4; j++)
                {
                    style.mod_grad.color[0][j] = !p.IsEmpty()
                                                 ? (((int)CalcAnimation(c & 0xff, style.mod_grad.color[0][j] & 0xff, fAnimate)) & 0xff
                                                    | ((int)CalcAnimation(c & 0xff00, style.mod_grad.color[0][j] & 0xff00, fAnimate)) & 0xff00
                                                    | ((int)CalcAnimation(c & 0xff0000, style.mod_grad.color[0][j] & 0xff0000, fAnimate)) & 0xff0000)
                                                 : org.colors[0];
                }
            }
#endif
        }
#ifdef _VSMOD // patch m008. distort
        else if(cmd == L"distort")
        {
            const bool extended = params.size() == 8;
            const bool legacy = params.size() == 6 || (params.size() == 7 && params.back().IsEmpty());
            if (extended || legacy)
            {
                const auto& from = style.mod_distort;
                MOD_DISTORT to = from;
                bool valid = true;
                const auto apply = [&](CStringW value, double current, double& output) {
                    value.Trim();
                    if (value.IsEmpty()) return true;
                    if (legacy && !tag.extendedArguments)
                    {
                        const double target = std::wcstod(value, nullptr);
                        if (!std::isfinite(target) || std::abs(target) > 1024) return false;
                        output = CalcAnimation(target, current, fAnimate);
                        return true;
                    }
                    AssNumeric::Operand operand;
                    if (!readOperand(value, false, false, operand)) return false;
                    const double target = operand.Resolve(current);
                    if (!std::isfinite(target) || std::abs(target) > 1024) return false;
                    output = CalcAnimation(target, current, fAnimate);
                    return true;
                };
                for (size_t j = 0; valid && j < 3; ++j)
                    valid = apply(params[2*j], from.pointsx[j], to.pointsx[j]) &&
                        apply(params[2*j+1], from.pointsy[j], to.pointsy[j]);
                if (extended && valid)
                    valid = apply(params[6], from.x0, to.x0) && apply(params[7], from.y0, to.y0);
                else if (valid)
                {
                    to.x0 = CalcAnimation(0, from.x0, fAnimate);
                    to.y0 = CalcAnimation(0, from.y0, fAnimate);
                }
                if (valid)
                {
                    to.enabled = true;
                    to.extended = extended;
                    style.mod_distort = to;
                    sub->m_hasDistortion = true;
                    sub->m_hasExtendedWarp |= extended;
                }
            }
        }
#endif
        else if(cmd == L"fade" || cmd == L"fad")
        {
            if(params.size() == 7 && !sub->m_effects[EF_FADE])// {\fade(a1=param[0], a2=param[1], a3=param[2], t1=t[0], t2=t[1], t3=t[2], t4=t[3])
            {
                if(Effect* e = DNew Effect)
                {
                    for(ptrdiff_t i = 0; i < 3; i++)
                        e->param[i] = wcstol(params[i], NULL, 10);
                    for(ptrdiff_t i = 0; i < 4; i++)
                        e->t[i] = wcstol(params[3+i], NULL, 10);

                    sub->m_effects[EF_FADE] = e;
                }
            }
            else if((params.size() == 2 || (cmd == L"fad" && params.size() == 4)) && !sub->m_effects[EF_FADE])
            {
                if(Effect* e = DNew Effect)
                {
                    e->param[0] = e->param[2] = 0xff;
                    e->param[1] = 0x00;
                    for(ptrdiff_t i = 1; i < 3; i++)
                        e->t[i] = wcstol(params[i-1], NULL, 10);
                    e->t[0] = e->t[3] = -1; // will be substituted with "start" and "end"
#ifdef _VSMOD
                    if (params.size() == 4)
                    {
                        for (int side = 0; side < 2; ++side)
                        {
                            CStringW argument = params[side + 2];
                            const int length = argument.GetLength();
                            const bool combine = length >= 2 && !argument.Right(2).CompareNoCase(L"+a");
                            if (combine) argument = argument.Left(length - 2).Trim();
                            KfxPaint::Value color;
                            if (ReadPaintValue(argument, false, color))
                            {
                                e->fadeColors[side] = color;
                                e->hasFadeColor[side] = true;
                                if (!combine) e->param[side * 2] = 0;
                            }
                        }
                    }
#endif

                    sub->m_effects[EF_FADE] = e;
                }
            }
        }
        else if(cmd == L"fax")
        {
            style.fontShiftX = !p.IsEmpty()
                               ? CalcAnimation(wcstod(p, NULL), style.fontShiftX, fAnimate)
                               : org.fontShiftX;
        }
        else if(cmd == L"fay")
        {
            style.fontShiftY = !p.IsEmpty()
                               ? CalcAnimation(wcstod(p, NULL), style.fontShiftY, fAnimate)
                               : org.fontShiftY;
        }
        else if(cmd == L"fe")
        {
            int n = wcstol(p, NULL, 10);
            style.charSet = !p.IsEmpty()
                            ? n
                            : org.charSet;
        }
        else if(cmd == L"fn")
        {
            style.fontName = (!p.IsEmpty() && p != '0')
                             ? CString(p).Trim()
                             : org.fontName;
        }
#ifdef _VSMOD // patch m007. symbol rotating
        else if(cmd == L"frs")
        {
            double dst = wcstod(p, NULL) * 10;

            style.mod_fontOrient = !p.IsEmpty()
                                   ? CalcAnimation(dst, style.mod_fontOrient, fAnimate)
                                   : org.mod_fontOrient;
        }
#endif
        else if(cmd == L"frx")
        {
            style.fontAngleX = !p.IsEmpty()
                               ? CalcAnimation(wcstod(p, NULL), style.fontAngleX, fAnimate)
                               : org.fontAngleX;
        }
        else if(cmd == L"fry")
        {
            style.fontAngleY = !p.IsEmpty()
                               ? CalcAnimation(wcstod(p, NULL), style.fontAngleY, fAnimate)
                               : org.fontAngleY;
        }
        else if(cmd == L"frz" || cmd == L"fr")
        {
            style.fontAngleZ = !p.IsEmpty()
                               ? CalcAnimation(wcstod(p, NULL), style.fontAngleZ, fAnimate)
                               : org.fontAngleZ;
        }
        else if(cmd == L"fscx")
        {
            double n = CalcAnimation(wcstol(p, NULL, 10), style.fontScaleX, fAnimate);
            style.fontScaleX = !p.IsEmpty()
                               ? ((n < 0) ? 0 : n)
                                   : org.fontScaleX;
        }
        else if(cmd == L"fscy")
        {
            double n = CalcAnimation(wcstol(p, NULL, 10), style.fontScaleY, fAnimate);
            style.fontScaleY = !p.IsEmpty()
                               ? ((n < 0) ? 0 : n)
                                   : org.fontScaleY;
        }
        else if(cmd == L"fsc")
        {
#ifdef _VSMOD
            AssNumeric::Operand operand;
            if (p.IsEmpty()) style.softScale = 100;
            else if (readOperand(p, true, false, operand))
                style.softScale = (std::max)(0., (std::min)(10000., CalcAnimation(
                    operand.Resolve(style.softScale), style.softScale, fAnimate)));
#else
            style.fontScaleX = org.fontScaleX;
            style.fontScaleY = org.fontScaleY;
#endif
        }
#ifdef _VSMOD
        else if(cmd == L"scale")
        {
            AssNumeric::Operand operand;
            if (p.IsEmpty()) style.objectScale = 100;
            else if (readOperand(p, true, false, operand))
                style.objectScale = (std::max)(0., (std::min)(10000., CalcAnimation(
                    operand.Resolve(style.objectScale), style.objectScale, fAnimate)));
        }
#endif
        else if(cmd == L"fsp")
        {
            style.fontSpacing = !p.IsEmpty()
                                ? CalcAnimation(wcstod(p, NULL), style.fontSpacing, fAnimate)
                                : org.fontSpacing;
        }
#ifdef _VSMOD // patch m001. Vertical fontspacing
        else if(cmd == L"fsvp")
        {
            double dst = wcstod(p, NULL) * 8;
            double nx = CalcAnimation(dst, style.mod_verticalSpace, fAnimate);
            style.mod_verticalSpace = !p.IsEmpty() ? nx : org.mod_verticalSpace;
        }
        // vpatch v002. Horizontal fontspacing
        else if (cmd == L"fshp")
        {
            double dst = wcstod(p, NULL) * 8;
            double nx = CalcAnimation(dst, style.mod_horizontalSpace, fAnimate);
            style.mod_horizontalSpace = !p.IsEmpty() ? nx : org.mod_horizontalSpace;
        }
#endif
        else if(cmd == L"fs")
        {
            if(!p.IsEmpty())
            {
                if(p[0] == '-' || p[0] == '+')
                {
                    double n = CalcAnimation(style.fontSize + style.fontSize * wcstol(p, NULL, 10) / 10, style.fontSize, fAnimate);
                    style.fontSize = (n > 0) ? n : org.fontSize;
                }
                else
                {
                    double n = CalcAnimation(wcstol(p, NULL, 10), style.fontSize, fAnimate);
                    style.fontSize = (n > 0) ? n : org.fontSize;
                }
            }
            else
            {
                style.fontSize = org.fontSize;
            }
        }
        else if(cmd == L"i")
        {
            int n = wcstol(p, NULL, 10);
            style.fItalic = !p.IsEmpty()
                            ? (n == 0 ? false : n == 1 ? true : org.fItalic)
                                : org.fItalic;
        }
#ifdef _VSMOD // patch m011. jitter
        else if ((cmd == L"jitter0" && !tag.parenthesized) || (cmd == L"jitter" && tag.parenthesized))
        {
            auto& jitter = style.mod_jitter;
            if (cmd == L"jitter0" || params.empty())
                jitter = MOD_JITTER();
            else if (cmd == L"jitter" && params.size() >= 4 && paintProgress() > 0)
            {
                const auto extent = [&](size_t i, LONG& current) {
                    AssNumeric::Operand operand;
                    if (!readOperand(params[i], true, false, operand)) return;
                    const double target = std::abs(operand.Resolve(current / 8.) * 8);
                    current = LONG(std::lround(CalcAnimation((std::min)(target, double(INT_MAX / 32)), current, fAnimate)));
                };
                extent(0, jitter.offset.left);
                extent(1, jitter.offset.right);
                extent(2, jitter.offset.top);
                extent(3, jitter.offset.bottom);
                jitter.enabled = true;
                AssNumeric::Operand period;
                if (params.size() >= 5 && readOperand(params[4], true, false, period))
                    jitter.period = REFERENCE_TIME(CalcAnimation((std::min)(1.e15,
                        std::abs(period.Resolve(jitter.period / 10000.) * 10000)), double(jitter.period), fAnimate));
                if (params.size() >= 6 && (paintProgress() >= 1 || !jitter.hasSeed))
                {
                    jitter.seed = std::wcstol(params[5], nullptr, 10);
                    jitter.hasSeed = true;
                }
            }
        }
#endif
        else if(cmd == L"kt")
        {
            m_kstart = !p.IsEmpty()
                       ? wcstol(p, NULL, 10) * 10
                       : 0;
            m_kend = m_kstart;
        }
        else if(cmd == L"kf" || cmd == L"K")
        {
            m_ktype = 1;
            m_kstart = m_kend;
            m_kend += !p.IsEmpty()
                      ? wcstol(p, NULL, 10) * 10
                      : 1000;
        }
#ifdef _VSMOD
        else if(cmd == L"kO")
        {
            sub->m_revealKaraoke = true;
            m_ktype = 3;
            m_kstart = m_kend;
            m_kend += !p.IsEmpty() ? wcstol(p, NULL, 10) * 10 : 1000;
        }
#endif
        else if(cmd == L"ko")
        {
            m_ktype = 2;
            m_kstart = m_kend;
            m_kend += !p.IsEmpty()
                      ? wcstol(p, NULL, 10) * 10
                      : 1000;
        }
        else if(cmd == L"k")
        {
            m_ktype = 0;
            m_kstart = m_kend;
            m_kend += !p.IsEmpty()
                      ? wcstol(p, NULL, 10) * 10
                      : 1000;
        }
#ifdef _VSMOD // patch m012. add lua animation
#ifdef _LUA
        else if(cmd == L"lua")
        {
            if (sub->m_measuringLayout) continue;
            if(params.size() > 0)
            {
                if(LuaHasFunction(L, params[0]))
                {
                    hasExternalLua = true;
                    CStringA Func(params[0]);
                    lua_getglobal(L, Func);
                    // Create line table
                    lua_newtable(L);
                    LuaAddIntegerField(L, "time", m_time);
                    LuaAddIntegerField(L, "start", m_start);
                    LuaAddIntegerField(L, "end", m_end);
                    LuaAddIntegerField(L, "length", m_delay);
                    LuaAddIntegerField(L, "id", m_entry);
                    if(fAnimate)
                        LuaAddNumberField(L, "animate", CalcAnimation(1.0, 0.0, true));
                    // Saved user data
                    {
                        CStringA index;
                        index.Format("sub_%d", m_entry);
                        lua_getglobal(L, index);
                        if(lua_istable(L, -1))
                            lua_setfield(L, -2, "user");
                        else
                            lua_pop(L, 1);
                    }
                    // Push arguments
                    for(int arg = 1; arg < params.size(); arg++)
                    {
                        CStringA Param(params[arg]);
                        lua_pushstring(L, Param); 
                    }
                    if (lua_pcall(L, params.size(), 1, 0) != 0)
                    {
                        // error
                        CString ErrorText = L"Error: ";
                        CString LuaErrorText(lua_tostring(L, -1));
                        lua_pop(L, 1);
                        LuaError(ErrorText + LuaErrorText);
                    }
                    else
                    {
                        // Retrieve result
                        if (!lua_istable(L, -1))
                            LuaError(L"Line function must return a table");
                        else
                        {
                            sub->m_fAnimated = true;
                            ParseLuaTable(sub, style);
                        }
                        lua_pop(L, 1);
                    }
                }
            }
        }
#endif
#endif
#ifdef _VSMOD // patch m005. add some move types
        else if(cmd == L"mover") // {\mover(x1,x2,x2,y2,alp1,alp2,r1,r2,t1,t2)}
        {
            if((params.size() == 8 || params.size() == 10) && !sub->m_effects[EF_MOVE])
            {
                if(Effect* e = new Effect)
                {
                    e->param[0] = 1; // Radial move
                    e->param[1] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8); // x1
                    e->param[2] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8); // y1
                    e->param[3] = (int)(sub->m_scalex * wcstod(params[2], NULL) * 8); // x2
                    e->param[4] = (int)(sub->m_scaley * wcstod(params[3], NULL) * 8); // y2
                    e->param[5] = (int)(wcstod(params[4], NULL) * 10000); // alp1
                    e->param[6] = (int)(wcstod(params[5], NULL) * 10000); // alp2
                    e->param[7] = (int)(sub->m_scalex * wcstod(params[6], NULL) * 8); // r1
                    e->param[8] = (int)(sub->m_scaley * wcstod(params[7], NULL) * 8); // r2

                    e->t[0] = e->t[1] = -1;

                    if(params.size() == 10)
                    {
                        for(int i = 0; i < 2; i++)
                            e->t[i] = wcstol(params[8+i], NULL, 10);
                    }
                    sub->m_effects[EF_MOVE] = e;
                }
            }
        }
        else if(cmd == L"moves3") // {\moves3(x1,x2,x2,y2,x3,y3[,t1,t2])}
        {
            if((params.size() == 6 || params.size() == 8) && !sub->m_effects[EF_MOVE])
            {
                if(Effect* e = new Effect)
                {
                    e->param[0] = 2; // square spline
                    e->param[1] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8); // x1
                    e->param[2] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8); // y1
                    e->param[3] = (int)(sub->m_scalex * wcstod(params[2], NULL) * 8); // x2
                    e->param[4] = (int)(sub->m_scaley * wcstod(params[3], NULL) * 8); // y2
                    e->param[5] = (int)(sub->m_scalex * wcstod(params[4], NULL) * 8); // x3
                    e->param[6] = (int)(sub->m_scaley * wcstod(params[5], NULL) * 8); // y3
                    e->t[0] = e->t[1] = -1;

                    if(params.size() == 8)
                    {
                        for(int i = 0; i < 2; i++)
                            e->t[i] = wcstol(params[6+i], NULL, 10);
                    }
                    sub->m_effects[EF_MOVE] = e;
                }
            }
        }
        else if(cmd == L"moves4") // {\moves4(x1,x2,x2,y2,x3,y3,x4,y4[,t1,t2])}
        {
            if((params.size() == 8 || params.size() == 10) && !sub->m_effects[EF_MOVE])
            {
                if(Effect* e = new Effect)
                {
                    e->param[0] = 3; // cubic spline
                    e->param[1] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8); // x1
                    e->param[2] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8); // y1
                    e->param[3] = (int)(sub->m_scalex * wcstod(params[2], NULL) * 8); // x2
                    e->param[4] = (int)(sub->m_scaley * wcstod(params[3], NULL) * 8); // y2
                    e->param[5] = (int)(sub->m_scalex * wcstod(params[4], NULL) * 8); // x3
                    e->param[6] = (int)(sub->m_scaley * wcstod(params[5], NULL) * 8); // y3
                    e->param[7] = (int)(sub->m_scalex * wcstod(params[6], NULL) * 8); // x4
                    e->param[8] = (int)(sub->m_scaley * wcstod(params[7], NULL) * 8); // y4
                    e->t[0] = e->t[1] = -1;

                    if(params.size() == 10)
                    {
                        for(int i = 0; i < 2; i++)
                            e->t[i] = wcstol(params[8+i], NULL, 10);
                    }
                    sub->m_effects[EF_MOVE] = e;
                }
            }
        }
#endif
#ifdef _VSMOD // patch m006. moveable vector clip
        else if(cmd == L"movevc")
        {
            if((params.size() == 2 || params.size() == 4 || params.size() == 6) && !sub->m_effects[EF_VECTCLP])
            {
                if(Effect* e = new Effect)
                {
                    e->param[0] = e->param[2] = (int)(sub->m_scalex * wcstod(params[0], NULL));
                    e->param[1] = e->param[3] = (int)(sub->m_scaley * wcstod(params[1], NULL));
                    e->t[0] = e->t[1] = -1;

                    if(params.size() >= 4)
                    {
                        e->param[2] = (int)(sub->m_scalex * wcstod(params[2], NULL));
                        e->param[3] = (int)(sub->m_scaley * wcstod(params[3], NULL));
                    }
                    if(params.size() == 6)
                    {
                        e->t[0] = (int)(sub->m_scalex * wcstod(params[4], NULL));
                        e->t[1] = (int)(sub->m_scaley * wcstod(params[5], NULL));
                    }
                    sub->m_effects[EF_VECTCLP] = e;
                }
            }
        }
#endif
        else if(cmd == L"move") // {\move(x1=param[0], y1=param[1], x2=param[2], y2=param[3][, t1=t[0], t2=t[1]])}
        {
#ifdef _VSMOD
            if (sub->m_motion && (sub->m_motion->shifted || sub->m_motion->hasMove))
                continue;
            if ((params.size() == 4 || params.size() == 6) && !sub->m_effects[EF_MOVE] &&
                tag.extendedArguments)
            {
                AssMotion::Move move{};
                AssNumeric::Operand* args[] = {&move.x1, &move.y1, &move.x2, &move.y2};
                bool valid = true;
                for (int i = 0; i < 4; ++i)
                {
                    valid = readOperand(params[i], false, false, *args[i]);
                    if (!valid) break;
                    args[i]->value *= i % 2 ? sub->m_scaley * (args[i]->relative ? -8 : 8) : sub->m_scalex * 8;
                }
                if (!valid) continue;
                move.end = m_delay;
                if (params.size() == 6)
                {
                    AssNumeric::Operand start, end;
                    if (!readOperand(params[4], false, true, start) || !readOperand(params[5], false, true, end) ||
                        start.relative || end.relative || start.value < INT_MIN || end.value < INT_MIN ||
                        start.value > INT_MAX || end.value > INT_MAX)
                        continue;
                    move.start = int(start.value);
                    move.end = int(end.value);
                    if (move.start > move.end) std::swap(move.start, move.end);
                    if (move.end <= 0)
                    {
                        move.start = 0;
                        move.end = m_delay;
                    }
                }
                if (!sub->m_motion) sub->m_motion = std::make_unique<AssMotion::Track>();
                sub->m_motion->hasMove = true;
                sub->m_motion->move = move;
                sub->m_fAnimated = true;
                continue;
            }
#endif
            if((params.size() == 4 || params.size() == 6) && !sub->m_effects[EF_MOVE])
            {
                if(Effect* e = DNew Effect)
                {
#ifdef _VSMOD // patch m005. add some move types
                    e->param[0] = 0; // обычный мов
                    e->param[1] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8);
                    e->param[2] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8);
                    e->param[3] = (int)(sub->m_scalex * wcstod(params[2], NULL) * 8);
                    e->param[4] = (int)(sub->m_scaley * wcstod(params[3], NULL) * 8);
#else
                    e->param[0] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8);
                    e->param[1] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8);
                    e->param[2] = (int)(sub->m_scalex * wcstod(params[2], NULL) * 8);
                    e->param[3] = (int)(sub->m_scaley * wcstod(params[3], NULL) * 8);
#endif
                    e->t[0] = e->t[1] = -1;

                    if(params.size() == 6)
                    {
                        for(ptrdiff_t i = 0; i < 2; i++)
                            e->t[i] = wcstol(params[4+i], NULL, 10);
                    }

                    sub->m_effects[EF_MOVE] = e;
                }
            }
        }
        else if(cmd == L"org") // {\org(x=param[0], y=param[1])}
        {
#ifdef _VSMOD // patch f003. moving \org for some karaoke effects. part 1
            if (params.size() == 2 && tag.extendedArguments)
            {
                std::array<AssNumeric::Operand, 2> next;
                if (!readOperand(params[0], false, false, next[0]) || !readOperand(params[1], false, false, next[1]))
                    continue;
                if ((sub->m_origin || sub->m_effects[EF_ORG]) && !next[0].relative && !next[1].relative)
                    continue;
                next[0].value *= sub->m_scalex * 8;
                next[1].value *= sub->m_scaley * (next[1].relative ? -8 : 8);
                if (!sub->m_origin)
                    sub->m_origin = std::make_unique<std::array<AssNumeric::Operand, 2>>(next);
                else
                    for (int i = 0; i < 2; ++i)
                    {
                        auto& previous = (*sub->m_origin)[i];
                        if (next[i].relative) previous.value += next[i].value;
                        else previous = next[i];
                    }
                continue;
            }
            if (sub->m_origin) continue;
            if((params.size() == 2 || params.size() == 4 || params.size() == 6) && !sub->m_effects[EF_ORG])
            {
                if(Effect* e = new Effect)
                {
                    e->param[0] = e->param[2] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8);
                    e->param[1] = e->param[3] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8);
                    e->t[0] = e->t[1] = -1;

                    if(params.size() >= 4)
                    {
                        e->param[2] = (int)(sub->m_scalex * wcstod(params[2], NULL) * 8);
                        e->param[3] = (int)(sub->m_scaley * wcstod(params[3], NULL) * 8);
                    }
                    if(params.size() == 6)
                    {
                        e->t[0] = (int)(sub->m_scalex * wcstod(params[4], NULL) * 8);
                        e->t[1] = (int)(sub->m_scaley * wcstod(params[5], NULL) * 8);
                    }
                    sub->m_effects[EF_ORG] = e;
                }
            }
#else
            if(params.size() == 2 && !sub->m_effects[EF_ORG])
            {
                if(Effect* e = DNew Effect)
                {
                    e->param[0] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8);
                    e->param[1] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8);

                    sub->m_effects[EF_ORG] = e;
                }
            }
#endif
        }
        else if(cmd == L"pbo")
        {
            m_polygonBaselineOffset = wcstol(p, NULL, 10);
        }
        else if(cmd == L"pos")
        {
#ifdef _VSMOD
            if (params.size() == 2 && (fAnimate || tag.extendedArguments))
            {
                AssNumeric::Operand x, y;
                if (!readOperand(params[0], false, false, x) || !readOperand(params[1], false, false, y))
                    continue;
                x.value *= sub->m_scalex * 8;
                y.value *= sub->m_scaley * (y.relative ? -8 : 8);
                if (fAnimate || x.relative || y.relative)
                {
                    if (!sub->m_motion) sub->m_motion = std::make_unique<AssMotion::Track>();
                    if (fAnimate)
                    {
                        const int end = m_animEnd || m_exactAnimationEnd ? m_animEnd : m_delay;
                        if (sub->m_motion->intents.size() < AssMotion::Track::Limit &&
                            std::isfinite(m_animAccel) && m_animAccel >= 0)
                            sub->m_motion->intents.push_back({x, y, m_animStart,
                                (std::max)(m_animStart, end), m_animAccel});
                    }
                    else sub->m_motion->Translate(x, y);
                    continue;
                }
                if (!sub->m_effects[EF_MOVE] && (!sub->m_motion || (!sub->m_motion->shifted && !sub->m_motion->hasMove)))
                {
                    auto* e = new Effect;
                    e->param[0] = 0;
                    e->param[1] = e->param[3] = int(x.value);
                    e->param[2] = e->param[4] = int(y.value);
                    e->t[0] = e->t[1] = 0;
                    sub->m_effects[EF_MOVE] = e;
                }
                continue;
            }
            if (sub->m_motion && (sub->m_motion->shifted || sub->m_motion->hasMove))
                continue;
#endif
            if(params.size() == 2 && !sub->m_effects[EF_MOVE])
            {
                if(Effect* e = DNew Effect)
                {
#ifdef _VSMOD // patch m005. add some move types
                    e->param[0] = 0; // usual move
                    e->param[1] = e->param[3] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8);
                    e->param[2] = e->param[4] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8);
#else
                    e->param[0] = e->param[2] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8);
                    e->param[1] = e->param[3] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8);
#endif
                    e->t[0] = e->t[1] = 0;

                    sub->m_effects[EF_MOVE] = e;
                }
            }
#ifdef _VSMOD // patch m002. Z-coord
            else if(params.size() == 3 && !sub->m_effects[EF_MOVE])
            {
                if(Effect* e = DNew Effect)
                {
                    e->param[0] = e->param[2] = (int)(sub->m_scalex * wcstod(params[0], NULL) * 8);
                    e->param[1] = e->param[3] = (int)(sub->m_scaley * wcstod(params[1], NULL) * 8);
                    e->t[0] = e->t[1] = 0;

                    sub->m_effects[EF_MOVE] = e;
                    style.mod_z = wcstod(params[2], NULL) * 80;
                }
            }
#endif
        }
#ifdef _VSMOD
        else if (cmd == L"draw")
        {
            if (fAnimate || tag.parenthesized || (p != L"0" && p != L"1")) continue;
            if (p == L"1")
            {
                sub->m_modernDrawing = true;
                m_nPolygon = 0;
            }
            else
            {
                sub->m_modernDrawing = false;
                sub->m_currentDrawing = nullptr;
            }
        }
#endif
        else if(cmd == L"p")
        {
            int n = wcstol(p, NULL, 10);
#ifdef _VSMOD
            if (sub->m_modernDrawing)
            {
                if (fAnimate || n <= 0) continue;
                sub->m_modernDrawing = false;
                sub->m_currentDrawing = nullptr;
            }
#endif
            m_nPolygon = (n <= 0 ? 0 : n);
        }
        else if(cmd == L"q")
        {
            int n = wcstol(p, NULL, 10);
            sub->m_wrapStyle = !p.IsEmpty() && (0 <= n && n <= 3)
                               ? n
#ifdef _VSMOD
                               : !compiled && sub->m_inherited ? sub->m_inherited->wrap
#endif
                               : m_defaultWrapStyle;
        }
#ifdef _VSMOD // patch m003. random text points
        else if(cmd == L"rnds")
        {
            double dst = wcstol(p, NULL, 16);
            double nx = CalcAnimation(dst, style.mod_rand.Seed, fAnimate);
            style.mod_rand.Seed = !p.IsEmpty() ? nx : org.mod_rand.Seed;
        }
        else if(cmd == L"rndx")
        {
            double dst = wcstod(p, NULL) * 8;
            double nx = CalcAnimation(dst, style.mod_rand.X, fAnimate);
            style.mod_rand.X = !p.IsEmpty() ? nx : org.mod_rand.X;
        }
        else if(cmd == L"rndy")
        {
            double dst = wcstod(p, NULL) * 8;
            double nx = CalcAnimation(dst, style.mod_rand.Y, fAnimate);
            style.mod_rand.Y = !p.IsEmpty() ? nx : org.mod_rand.Y;
        }
        else if(cmd == L"rndz")
        {
            double dst = wcstod(p, NULL) * 8;
            double nx = CalcAnimation(dst, style.mod_rand.Z, fAnimate);
            style.mod_rand.Z = !p.IsEmpty() ? nx : org.mod_rand.Z;
        }
        else if(cmd == L"rnd")
        {
            double dst = wcstod(p, NULL) * 8;
            style.mod_rand.X = !p.IsEmpty() ? CalcAnimation(dst, style.mod_rand.X, fAnimate) : org.mod_rand.X;
            style.mod_rand.Y = !p.IsEmpty() ? CalcAnimation(dst, style.mod_rand.Y, fAnimate) : org.mod_rand.Y;
            style.mod_rand.Z = !p.IsEmpty() ? CalcAnimation(dst, style.mod_rand.Z, fAnimate) : org.mod_rand.Z;
        }
#endif
        else if(cmd == L"r")
        {
#ifdef _VSMOD
            if (!fAnimate)
            {
                sub->m_boxMode = -1;
                sub->m_curveAnchor = 0;
                sub->m_curveX = sub->m_curveY = 0;
                sub->m_rubyOptions = Furigana::Options{};
                sub->m_warpedAnchor = 0;
                sub->m_cycles.reset();
                sub->m_scrollGroup = 0;
                sub->m_scrollDuration = 300;
                sub->m_scrollRows = 0;
            }
#endif
#ifdef _VSMOD
            if (slides()) editSlides() = {};
            if (fAnimate && defaultSlideDirection().IsSet())
                editSlides().direction = defaultSlideDirection();
#endif
            STSStyle* val;
#ifdef _VSMOD
            if (!fAnimate && sub->m_inherited)
            {
                auto& defaults = *sub->m_inherited;
                const bool named = !p.IsEmpty() && m_styles.Lookup(CString(p), val) && val;
                style = named ? *val : defaults.original;
                ApplyMetadata(*sub, named ? CString(p) : defaults.style, style, false, named);
                defaults.ruby = sub->m_rubyOptions;
                org = style;
                continue;
            }
#endif
            style = (!p.IsEmpty() && m_styles.Lookup(CString(p), val) && val) ? *val : org;
        }
        else if(cmd == L"shad")
        {
            double dst = wcstod(p, NULL);
            double nx = CalcAnimation(dst, style.shadowDepthX, fAnimate);
            style.shadowDepthX = !p.IsEmpty()
                                 ? (nx < 0 ? 0 : nx)
                                     : org.shadowDepthX;
            double ny = CalcAnimation(dst, style.shadowDepthY, fAnimate);
            style.shadowDepthY = !p.IsEmpty()
                                 ? (ny < 0 ? 0 : ny)
                                     : org.shadowDepthY;
        }
        else if(cmd == L"s")
        {
            int n = wcstol(p, NULL, 10);
            style.fStrikeOut = !p.IsEmpty()
                               ? (n == 0 ? false : n == 1 ? true : org.fStrikeOut)
                                   : org.fStrikeOut;
        }
#ifdef _VSMOD
        else if (cmd == L"tan" || cmd == L"ta")
        {
            if (fAnimate || p.GetLength() != 1) continue;
            const wchar_t* number = p;
            const int alignment = ReadDecimalDigit(number);
            if (alignment < 1 || alignment > 9) continue;
            const int horizontal = alignment % 3;
            if (cmd == L"tan")
            {
                sub->m_textAnchor = horizontal;
                sub->m_verticalAnchor = alignment;
            }
            else
            {
                const auto inserted = sub->m_lineAlignment.emplace(sub->m_logicalLine,
                    CSubtitle::LineAlignment{horizontal, horizontal, alignment});
                inserted.first->second.inherited = horizontal;
            }
        }
#endif
        else if(cmd == L"t") // \t([<t1>,<t2>,][<accel>,]<style modifiers>)
        {
#ifdef _VSMOD
            if (sub->m_measuringLayout && !sub->m_measuringColumns) continue;
#endif
            p.Empty();

            m_animStart = m_animEnd = 0;
            m_animAccel = 1;
            m_exactAnimationEnd = false;

            if(params.size() == 1)
            {
                p = params[0];
            }
            else if(params.size() == 2)
            {
                m_animAccel = wcstod(params[0], NULL);
                p = params[1];
            }
            else if(params.size() == 3)
            {
                m_animStart = (int)wcstod(params[0], NULL);
                m_animEnd = (int)wcstod(params[1], NULL);
                p = params[2];
            }
            else if(params.size() == 4)
            {
                m_animStart = wcstol(params[0], NULL, 10);
                m_animEnd = wcstol(params[1], NULL, 10);
                m_animAccel = wcstod(params[2], NULL);
                p = params[3];
            }

#ifdef _VSMOD
            bool valid = true;
            if (tag.extendedArguments && params.size() >= 2 && params.size() <= 4)
                for (size_t i = 0; i + 1 < params.size(); ++i)
                {
                    if (!ExtendedNumber(params[i])) continue;
                    const bool time = params.size() >= 3 && i < 2;
                    AssNumeric::Operand operand;
                    if (!readOperand(params[i], false, time, operand) || operand.relative ||
                        (time && (operand.value < INT_MIN || operand.value > INT_MAX)) ||
                        (!time && operand.value < 0))
                    {
                        valid = false;
                        break;
                    }
                    if (!time) m_animAccel = operand.value;
                    else if (i == 0) m_animStart = int(operand.value);
                    else
                    {
                        m_animEnd = int(operand.value);
                        m_exactAnimationEnd = true;
                    }
                }
            if (!valid) continue;
            // Only transform evaluation depends on the clock for the admitted
            // positioned events. Intersect all constant time intervals. Keep
            // m_fAnimated set so collision and ordering semantics are preserved.
            if (sub->m_reuseTransform) {
                const int end = m_animEnd || m_exactAnimationEnd ? m_animEnd : m_delay;
                if (m_time < m_animStart)
                    sub->m_stableThrough = (std::min)(sub->m_stableThrough, m_animStart - 1);
                else if (m_time >= end)
                    sub->m_stableFrom = (std::max)(sub->m_stableFrom, (std::max)(m_animStart, end));
                else sub->m_reuseTransform = false;
            }
            ParseSSATag(sub, p, style, org, true, slides());
#else
            ParseSSATag(sub, p, style, org, true);
#endif

            sub->m_fAnimated = true;
        }
        else if(cmd == L"u")
        {
            int n = wcstol(p, NULL, 10);
            style.fUnderline = !p.IsEmpty()
                               ? (n == 0 ? false : n == 1 ? true : org.fUnderline)
                                   : org.fUnderline;
        }
        else if(cmd == L"xbord")
        {
            double dst = wcstod(p, NULL);
            double nx = CalcAnimation(dst, style.outlineWidthX, fAnimate);
            style.outlineWidthX = !p.IsEmpty()
                                  ? (nx < 0 ? 0 : nx)
                                      : org.outlineWidthX;
        }
        else if(cmd == L"xshad")
        {
            double dst = wcstod(p, NULL);
            double nx = CalcAnimation(dst, style.shadowDepthX, fAnimate);
            style.shadowDepthX = !p.IsEmpty()
                                 ? nx
                                 : org.shadowDepthX;
        }
        else if(cmd == L"ybord")
        {
            double dst = wcstod(p, NULL);
            double ny = CalcAnimation(dst, style.outlineWidthY, fAnimate);
            style.outlineWidthY = !p.IsEmpty()
                                  ? (ny < 0 ? 0 : ny)
                                      : org.outlineWidthY;
        }
        else if(cmd == L"yshad")
        {
            double dst = wcstod(p, NULL);
            double ny = CalcAnimation(dst, style.shadowDepthY, fAnimate);
            style.shadowDepthY = !p.IsEmpty()
                                 ? ny
                                 : org.shadowDepthY;
        }
        else if (cmd == L"xblur")
        {
        double dst = wcstod(p, NULL);
        double nx = CalcAnimation(dst, style.fGaussianBlurX, fAnimate);
        style.fGaussianBlurX = !p.IsEmpty()
            ? (nx < 0 ? 0 : nx)
            : org.fGaussianBlurX;
        }
        else if (cmd == L"yblur")
        {
        double dst = wcstod(p, NULL);
        double nx = CalcAnimation(dst, style.fGaussianBlurY, fAnimate);
        style.fGaussianBlurY = !p.IsEmpty()
            ? (nx < 0 ? 0 : nx)
            : org.fGaussianBlurY;
        }
#ifdef _VSMOD // patch m002. Z-coord
        else if(cmd == L"z")
        {
            double dst = wcstod(p, NULL) * 80;
            double nx = CalcAnimation(dst, style.mod_z, fAnimate);
            style.mod_z = !p.IsEmpty() ? nx : org.mod_z;
        }
        else if (cmd == L"ortho")// vpatch v001. Orthogonal projection
        {
            int n = wcstol(p, NULL, 10);
            style.mod_ortho = !p.IsEmpty()
                ? (n == 0 ? false : n == 1 ? true : org.mod_ortho)
                : org.mod_ortho;
        }
        else if (cmd == L"blend") // vpatch v003. blending mode
        {
            MOD_BLEND mode = org.mod_blendMode;
            if (p.GetLength()>2) {
                if (p == L"over") mode = BLEND_OVERLAY;
                else if (p == L"add") mode = BLEND_ADD;
                else if (p == L"sub") mode = BLEND_SUBSTRACT;
                else if (p == L"mult") mode = BLEND_MULTIPLY;
                else if (p == L"scr") mode = BLEND_SCREEN;
                else if (p == L"diff") mode = BLEND_DIFFERENCE;
                else if (p == L"rsub") mode = BLEND_SUBSTRACT_REVERSE;
                else if (p == L"isub") mode = BLEND_SUBSTRACT_INVERSE;
            }
            else {
                mode = (MOD_BLEND)wcstol(p, NULL, 10);
            }
            style.mod_blendMode = !p.IsEmpty()
                ? mode
                : org.mod_blendMode;
        }
#endif
    }

    return true; // Preserve comments inside override blocks.
}

bool CRenderedTextSubtitle::ParseHtmlTag(CSubtitle* sub, CStringW str, STSStyle& style, STSStyle& org)
{
    PROFILE_RENDER_STAGE(Overrides);
    if(str.Find(L"!--") == 0)
        return(true);

    bool fClosing = str[0] == '/';
    str.Trim(L" /");

    int i = str.Find(' ');
    if(i < 0) i = str.GetLength();

    CStringW tag = str.Left(i).MakeLower();
    str = str.Mid(i).Trim();

    CAtlArray<CStringW> attribs, params;
    while((i = str.Find('=')) > 0)
    {
        attribs.Add(str.Left(i).Trim().MakeLower());
        str = str.Mid(i + 1);
        for(i = 0; _istspace(str[i]); i++);
        str = str.Mid(i);
        if(str[0] == '\"')
        {
            str = str.Mid(1);
            i = str.Find('\"');
        }
        else i = str.Find(' ');
        if(i < 0) i = str.GetLength();
        params.Add(str.Left(i).Trim().MakeLower());
        str = str.Mid(i + 1);
    }

    if(tag == L"text")
        ;
    else if(tag == L"b" || tag == L"strong")
        style.fontWeight = !fClosing ? FW_BOLD : org.fontWeight;
    else if(tag == L"i" || tag == L"em")
        style.fItalic = !fClosing ? true : org.fItalic;
    else if(tag == L"u")
        style.fUnderline = !fClosing ? true : org.fUnderline;
    else if(tag == L"s" || tag == L"strike" || tag == L"del")
        style.fStrikeOut = !fClosing ? true : org.fStrikeOut;
    else if(tag == L"font")
    {
        if(!fClosing)
        {
            for(i = 0; i < attribs.GetCount(); i++)
            {
                if(params[i].IsEmpty()) continue;

                int nColor = -1;

                if(attribs[i] == L"face")
                {
                    style.fontName = params[i];
                }
                else if(attribs[i] == L"size")
                {
                    if(params[i][0] == '+')
                        style.fontSize += wcstol(params[i], NULL, 10);
                    else if(params[i][0] == '-')
                        style.fontSize -= wcstol(params[i], NULL, 10);
                    else
                        style.fontSize = wcstol(params[i], NULL, 10);
                }
                else if(attribs[i] == L"color")
                {
                    nColor = 0;
                }
                else if(attribs[i] == L"outline-color")
                {
                    nColor = 2;
                }
                else if(attribs[i] == L"outline-level")
                {
                    style.outlineWidthX = style.outlineWidthY = wcstol(params[i], NULL, 10);
                }
                else if(attribs[i] == L"shadow-color")
                {
                    nColor = 3;
                }
                else if(attribs[i] == L"shadow-level")
                {
                    style.shadowDepthX = style.shadowDepthY = wcstol(params[i], NULL, 10);
                }

                if(nColor >= 0 && nColor < 4)
                {
                    CString key = WToT(params[i]).TrimLeft('#');
                    DWORD val;
                    if(g_colors.Lookup(key, val))
                        style.colors[nColor] = val;
                    else if((style.colors[nColor] = _tcstol(key, NULL, 16)) == 0)
                        style.colors[nColor] = 0x00ffffff;  // default is white
                    style.colors[nColor] = ((style.colors[nColor] >> 16) & 0xff) | ((style.colors[nColor] & 0xff) << 16) | (style.colors[nColor] & 0x00ff00);
                }
            }
        }
        else
        {
            style.fontName = org.fontName;
            style.fontSize = org.fontSize;
            memcpy(style.colors, org.colors, sizeof(style.colors));
        }
    }
    else if(tag == L"k" && attribs.GetCount() == 1 && attribs[0] == L"t")
    {
        m_ktype = 1;
        m_kstart = m_kend;
        m_kend += wcstol(params[0], NULL, 10);
    }
    else
        return(false);

    return(true);
}

double CRenderedTextSubtitle::CalcAnimation(double dst, double src, bool fAnimate)
{
    PROFILE_RENDER_STAGE(Animation);
    int s = m_animStart ? m_animStart : 0;
    int e = m_animEnd || m_exactAnimationEnd ? m_animEnd : m_delay;

    if(fAnimate && fabs(dst - src) >= 0.0001)
    {
        if(m_time < s) dst = src;
        else if(s <= m_time && m_time < e)
        {
            const double fraction = (double(m_time) - s) / (double(e) - s);
            const double t = m_animAccel == 1.0 ? fraction : pow(fraction, m_animAccel);
            dst = (1 - t) * src + t * dst;
        }
//		else dst = dst;
    }

    return(dst);
}

CSubtitle* CRenderedTextSubtitle::GetSubtitle(int entry, const OverrideTags* actorPatch, bool measuringLayout,
    bool measuringColumns, const SemanticColumns::GroupWidths* sharedColumns)
{
    PROFILE_RENDER_STAGE(Subtitle);
    CSubtitle* previous = nullptr;
    if (!measuringLayout && m_subtitleCache.Lookup(entry, previous)
#ifdef _VSMOD
        && (previous->m_inherited ? previous->m_inherited->actorPatch : nullptr) == actorPatch
        && previous->SameColumnWidths(sharedColumns)
#endif
        ) {
        if (!previous->m_fAnimated) return previous;
#ifdef _VSMOD
        if (previous->m_reuseTransform && !m_doOverrideStyle && m_ePARCompensationType == EPCTDisabled &&
            previous->m_transformDuration == m_delay && previous->m_stableFrom <= m_time &&
            m_time <= previous->m_stableThrough && m_textGeometry &&
            previous->m_fontGeneration == m_textGeometry->generation
#ifdef _LUA
            && !hasExternalLua
#endif
            ) return previous;
#endif
    }

    std::unique_ptr<CSubtitle> owned(DNew CSubtitle());
    CSubtitle* sub = owned.get();
    if(!sub) return(NULL);

#if defined (_VSMOD) && defined(_LUA)
    sub->L = L;
    sub->LuaLog = LuaLog;
#endif

    CStringW str = GetStrW(entry, true);
#ifdef _VSMOD
    sub->m_measuringLayout = measuringLayout;
    sub->m_measuringColumns = measuringColumns;
    if (!measuringLayout && str.Find(L'$') >= 0 && NeedsLayoutVariables(str)
#ifdef _LUA
        && !hasExternalLua
#endif
        )
    {
        if (!m_overrideTags)
            m_overrideTags = std::make_unique<OverrideTagCache>();
        auto& cache = m_overrideTags->layout;
        const auto existing = cache.find(entry);
        if (!m_doOverrideStyle && existing != cache.end() && existing->second.actorPatch == actorPatch)
            sub->m_layoutVariables = std::make_unique<AssNumeric::Context>(existing->second.bounds);
        else
        {
            std::unique_ptr<CSubtitle> baseline(GetSubtitle(entry, actorPatch, true));
            if (baseline && !baseline->IsEmpty() && baseline->m_scalex > 0 && baseline->m_scaley > 0)
            {
                CRect rect = baseline->m_rect;
                if (auto* motion = baseline->m_effects[EF_MOVE])
                    if (!motion->param[0])
                    {
                        const auto alignment = baseline->m_scrAlignment;
                        const auto x = alignment % 3 == 1 ? rect.left :
                            alignment % 3 == 2 ? rect.CenterPoint().x : rect.right;
                        const auto y = alignment <= 3 ? rect.bottom :
                            alignment <= 6 ? rect.CenterPoint().y : rect.top;
                        rect.OffsetRect(motion->param[1] - x, motion->param[2] - y);
                    }
                AssNumeric::Context bounds{};
                const int baseX = baseline->m_scrAlignment % 3 == 1 ? rect.left :
                    baseline->m_scrAlignment % 3 == 2 ? rect.CenterPoint().x : rect.right;
                int left = INT_MAX, right = INT_MIN;
                POSITION lines = baseline->GetHeadPosition();
                while (lines)
                {
                    const auto* line = baseline->GetNext(lines);
                    const int x = baseline->LineLeft(*line, baseX);
                    left = (std::min)(left, x);
                    right = (std::max)(right, x + line->m_width);
                }
                bounds[AssNumeric::Left] = left / (baseline->m_scalex * 8);
                bounds[AssNumeric::Top] = rect.top / (baseline->m_scaley * 8);
                bounds[AssNumeric::Right] = right / (baseline->m_scalex * 8);
                bounds[AssNumeric::Bottom] = rect.bottom / (baseline->m_scaley * 8);
                bounds[AssNumeric::Width] = bounds[AssNumeric::Right] - bounds[AssNumeric::Left];
                bounds[AssNumeric::Height] = bounds[AssNumeric::Bottom] - bounds[AssNumeric::Top];
                bounds[AssNumeric::Center] = (bounds[AssNumeric::Left] + bounds[AssNumeric::Right]) / 2;
                bounds[AssNumeric::Middle] = (bounds[AssNumeric::Top] + bounds[AssNumeric::Bottom]) / 2;
                sub->m_layoutVariables = std::make_unique<AssNumeric::Context>(bounds);
                if (!m_doOverrideStyle)
                {
                    if (cache.size() >= 256) cache.clear();
                    cache.insert_or_assign(entry, OverrideTagCache::Layout{actorPatch, bounds});
                }
            }
        }
    }
#endif

    STSStyle stss, orgstss;
    if(m_doOverrideStyle && m_pStyleOverride != NULL)
    {
        // this RTS has been signaled to ignore embedded styles, use the built-in one
        stss = *m_pStyleOverride;
    }
    else
    {
        // find the appropriate embedded style
        GetStyle(entry, stss);
    }
    if(m_ePARCompensationType == EPCTUpscale)
    {
        if(stss.fontScaleX / stss.fontScaleY == 1.0 && m_dPARCompensation != 1.0)
        {
            if(m_dPARCompensation < 1.0)
                stss.fontScaleY /= m_dPARCompensation;
            else
                stss.fontScaleX *= m_dPARCompensation;
        }
    }
    else if(m_ePARCompensationType == EPCTDownscale)
    {
        if(stss.fontScaleX / stss.fontScaleY == 1.0 && m_dPARCompensation != 1.0)
        {
            if(m_dPARCompensation < 1.0)
                stss.fontScaleX *= m_dPARCompensation;
            else
                stss.fontScaleY /= m_dPARCompensation;
        }
    }
    else if(m_ePARCompensationType == EPCTAccurateSize)
    {
        if(stss.fontScaleX / stss.fontScaleY == 1.0 && m_dPARCompensation != 1.0)
        {
            stss.fontScaleX *= m_dPARCompensation;
        }
    }

    orgstss = stss;

    sub->m_clip.SetRect(0, 0, m_size.cx >> 3, m_size.cy >> 3);
    sub->m_scrAlignment = -stss.scrAlignment;
    sub->m_wrapStyle = m_defaultWrapStyle;
    sub->m_fAnimated = false;
    sub->m_relativeTo = stss.relativeTo;
    // this whole conditional is a work-around for what happens in STS.cpp:
    // in CSimpleTextSubtitle::Open, we have m_dstScreenSize = CSize(384, 288)
    // now, files containing embedded subtitles (and with styles) set m_dstScreenSize to a correct value
    // but where no style is given, those defaults are taken - 384, 288
    if(m_doOverrideStyle && m_pStyleOverride != NULL)
    {
        // so mind the default values, stated here to increase comprehension
        sub->m_scalex = (stss.relativeTo == 1 ? m_vidrect.Width() : m_size.cx) / (384 * 8);
        sub->m_scaley = (stss.relativeTo == 1 ? m_vidrect.Height() : m_size.cy) / (288 * 8);
    }
    else
    {
        sub->m_scalex = m_dstScreenSize.cx > 0 ? 1.0 * (stss.relativeTo == 1 ? m_vidrect.Width() : m_size.cx) / (m_dstScreenSize.cx * 8) : 1.0;
        sub->m_scaley = m_dstScreenSize.cy > 0 ? 1.0 * (stss.relativeTo == 1 ? m_vidrect.Height() : m_size.cy) / (m_dstScreenSize.cy * 8) : 1.0;
    }

#if defined(_VSMOD) && defined(_LUA)
    m_entry = entry;
#endif
    m_animStart = m_animEnd = 0;
    m_animAccel = 1;
    m_exactAnimationEnd = false;
    m_ktype = m_kstart = m_kend = 0;
    m_nPolygon = 0;
    m_polygonBaselineOffset = 0;
#ifdef _VSMOD // patch m004. gradient colors
    // allow init gradient without \$vc \$va
    for (int i = 0; i < 4; i++)
    {
        COLORREF revClr = revcolor(stss.colors[i]);

        for (int j = 0; j < 4; j++)
        {
            stss.mod_grad.alpha[i][j] = stss.alpha[i];
            stss.mod_grad.color[i][j] = revClr;
        }
    }
#endif
    ParseEffect(sub, GetAt(entry).effect);
#ifdef _VSMOD
    sub->m_reuseTransform = !measuringLayout && !m_doOverrideStyle && m_ePARCompensationType == EPCTDisabled &&
        m_metadataCarriers.empty() && stss.borderStyle == 0 && !stss.mod_jitter.enabled &&
        !stss.mod_rand.X && !stss.mod_rand.Y && !stss.mod_rand.Z &&
        !sub->m_effects[EF_BANNER] && !sub->m_effects[EF_SCROLL] &&
#ifdef _LUA
        !hasExternalLua && stss.LuaBeforeTransformHandler.IsEmpty() && stss.LuaAfterTransformHandler.IsEmpty() &&
        stss.LuaCustomTransformHandler.IsEmpty() && stss.LuaRendererHandler.IsEmpty() &&
        stss.LuaClipStyleHandler.IsEmpty() &&
#endif
        str.Find(L"\\t(") >= 0 && str.FindOneOf(L"<[$") < 0;
    if (str.Find(L"chatmode") >= 0 || str.Find(L'[') >= 0)
        for (int left = 0; !sub->m_chat && (left = str.Find(L'{', left)) >= 0;)
        {
            const int right = str.Find(L'}', left + 1);
            if (right < 0) break;
            if (!m_overrideTags) m_overrideTags = std::make_unique<OverrideTagCache>();
            const auto tags = m_overrideTags->Get(str.Mid(left + 1, right - left - 1));
            for (const auto& tag : *tags)
                if (tag.command == L"chatmode" && !tag.parameters.empty())
                {
                    int value;
                    if (!NativeScroll::Integer(tag.parameters[0], value) || value < 1 || value > 3) continue;
                    sub->m_chat = std::make_unique<NativeChat::Scene>();
                    sub->m_chat->mode = value;
                    sub->m_chat->width = (std::max)(80 * 8, int(m_size.cx * .48));
                    sub->m_chat->pad = (std::max)(16, int(12 * sub->m_scalex * 8));
                    sub->m_chat->textWidth = (std::max)(64, int(sub->m_chat->width * .75) - sub->m_chat->pad * 4);
                    break;
                }
            left = right + 1;
        }
    if (sub->m_chat && sub->m_chat->mode == 2)
        str = NativeChat::LazyMessages(str, *sub->m_chat);
    else if (sub->m_chat && sub->m_chat->mode == 3)
    {
        CStringW payload;
        bool boundary = true;
        int side = -1;
        for (int i = 0; i < str.GetLength();)
        {
            if (str[i] == L'{')
            {
                const int close = str.Find(L'}', i + 1);
                if (close >= 0)
                {
                    const auto body = str.Mid(i + 1, close - i - 1);
                    bool next = boundary && body == L"|";
                    if (boundary && !next)
                    {
                        const auto tags = m_overrideTags->Get(body);
                        for (const auto& tag : *tags)
                        {
                            int value;
                            if (tag.command != L"ta" || tag.parameters.empty() ||
                                !NativeScroll::Integer(tag.parameters[0], value) || value < 1 || value > 9 || value % 3 == 2)
                                continue;
                            side = value % 3 ? -1 : 1;
                            next = true;
                            break;
                        }
                    }
                    if (next && sub->m_chat->boundaries.size() < 128)
                    {
                        if (payload.Right(2) == L"\\N") payload.Truncate(payload.GetLength() - 2);
                        sub->m_chat->boundaries.push_back({{}, side});
                        payload += L"{\\msgmarker}";
                    }
                    if (body != L"|" || !next) payload += str.Mid(i, close - i + 1);
                    i = close + 1;
                    continue;
                }
            }
            if (str[i] == L'\\' && str[i + 1] == L'N')
            {
                payload += L"\\N";
                boundary = true;
                i += 2;
            }
            else
            {
                if (!iswspace(str[i])) boundary = false;
                payload.AppendChar(str[i++]);
            }
        }
        str = std::move(payload);
    }
    if (!m_metadataCarriers.empty() && !m_doOverrideStyle)
    {
        const auto& source = GetAt(entry);
        sub->m_inherited = std::make_unique<CSubtitle::InheritedMetadata>();
        auto& defaults = *sub->m_inherited;
        defaults.style = source.style;
        defaults.original = stss;
        defaults.actorPatch = actorPatch;
        ApplyMetadata(*sub, defaults.style, stss, true, false);
        defaults.ruby = sub->m_rubyOptions;
        defaults.wrap = sub->m_wrapStyle;
        orgstss = stss;
    }
    const bool escapedAngles = str.Find(L'<') >= 0 &&
        (str.Find(L"\\<") >= 0 || str.Find(L"\\>") >= 0 || str.Find(L"\\|\\") >= 0);
    if ((str.Find(L"\\ct(") >= 0 || str.Find(L'[') >= 0 ||
         (str.Find(L"\\N") >= 0 && str.Find(L"\\c") >= 0)) &&
        !sub->m_chat && !sub->m_effects[EF_SCROLL] && !sub->m_effects[EF_BANNER]
#ifdef _LUA
        && !hasExternalLua
#endif
        )
    {
        if (!m_overrideTags) m_overrideTags = std::make_unique<OverrideTagCache>();
        for (int left = 0; !sub->m_curve && (left = str.Find(L'{', left)) >= 0;)
        {
            const int right = str.Find(L'}', left + 1);
            if (right < 0) break;
            const auto tags = m_overrideTags->Get(str.Mid(left + 1, right - left - 1));
            for (const auto& tag : *tags)
                if (tag.command == L"ct" && tag.parenthesized && tag.parameters.size() == 1)
                {
                    sub->m_curve = m_overrideTags->Curve(tag.parameters[0]);
                    if (sub->m_curve) break;
                }
            left = right + 1;
        }
    }
#endif

    while(!str.IsEmpty())
    {
        bool fParsed = false;

        int i;
#ifdef _VSMOD
        Furigana::Fields ruby;
        if (str[0] == L'<' && !m_nPolygon && !sub->m_modernDrawing && !sub->m_columns && sub->m_rubyOptions.enabled && str.Find(L'|') >= 0)
            ruby = Furigana::Read(str);
#endif

        if(str[0] == '{' && (i = str.Find(L'}')) > 0)
        {
            if(fParsed = ParseSSATag(sub, str.Mid(1, i - 1), stss, orgstss))
                str = str.Mid(i + 1);
        }
        else if(
#ifdef _VSMOD
            !ruby.length &&
#endif
            str[0] == '<' && (i = str.Find(L'>')) > 0)
        {
            if(fParsed = ParseHtmlTag(sub, str.Mid(1, i - 1), stss, orgstss))
                str = str.Mid(i + 1);
        }

        if(fParsed)
        {
#ifdef _VSMOD
            if (escapedAngles && sub->m_rubyOptions.enabled) i = Furigana::NextOverride(str, 0);
            else
#endif
                i = str.FindOneOf(L"{<");
            if(i < 0) i = str.GetLength();
            if(i == 0) continue;
        }
        else
        {
#ifdef _VSMOD
            if (escapedAngles && sub->m_rubyOptions.enabled) i = Furigana::NextOverride(str, 1);
            else
#endif
            {
                i = str.Mid(1).FindOneOf(L"{<");
                if(i < 0) i = str.GetLength() - 1;
                i++;
            }
        }

#ifdef _VSMOD
        bool columnRow = false;
        if (sub->m_columns && !m_nPolygon && !sub->m_modernDrawing)
            for (int j = 0; j < i; ++j)
            {
                if (str[j] == L'|')
                {
                    if (j == 0)
                    {
                        sub->m_columns->NextCell(stss, false);
                        str = str.Mid(1);
                    }
                    i = j;
                    break;
                }
                if (str[j] == L'\\' && str[j + 1] == L'|')
                    ++j;
                else if (str[j] == L'\\' && str[j + 1] == L'N')
                {
                    columnRow = j == 0;
                    i = columnRow ? 2 : j;
                    break;
                }
            }
        if (i == 0) continue;
#endif

        STSStyle tmp;

#ifdef _VSMOD
        if (sub->m_chat)
        {
            auto& chat = *sub->m_chat;
            if (!chat.current) BeginChatMessage(chat, {}, stss);
            auto& message = chat.messages[chat.current - 1];
            std::copy_n(stss.colors, 4, message.colors);
            std::copy_n(stss.alpha, 4, message.alpha);
            message.skin = chat.skin;
            message.showName = chat.showNames;
            message.receipt = chat.mode == 3 || message.name == chat.main ? chat.receipt : 0;
            message.readDelay = chat.readDelay;
        }
#endif
        tmp = stss;
#ifdef _VSMOD
        if (sub->m_chat)
        {
            const auto& skin = sub->m_chat->skin;
            if (skin.outlineColor >= 0) tmp.colors[2] = revcolor(skin.outlineColor);
            else tmp.colors[2] = 0;
            if (skin.outlineAlpha >= 0) tmp.alpha[2] = BYTE(skin.outlineAlpha);
            else tmp.alpha[2] = 0;
            if (skin.outline >= 0) tmp.outlineWidthX = tmp.outlineWidthY = skin.outline;
            tmp.borderStyle = 0;
        }
#endif

        tmp.fontSize = sub->m_scaley * tmp.fontSize * 64;
        tmp.fontSpacing = sub->m_scalex * tmp.fontSpacing * 64;
        tmp.outlineWidthX *= (m_fScaledBAS ? sub->m_scalex : 1) * 8;
        tmp.outlineWidthY *= (m_fScaledBAS ? sub->m_scaley : 1) * 8;
        tmp.shadowDepthX *= (m_fScaledBAS ? sub->m_scalex : 1) * 8;
        tmp.shadowDepthY *= (m_fScaledBAS ? sub->m_scaley : 1) * 8;
#ifdef _VSMOD
        if (tmp.softScale != 100 || tmp.objectScale != 100)
        {
            const double object = tmp.objectScale / 100;
            const double glyph = object * tmp.softScale / 100;
            tmp.fontScaleX *= glyph;
            tmp.fontScaleY *= glyph;
            tmp.outlineWidthX *= object;
            tmp.outlineWidthY *= object;
            tmp.shadowDepthX *= object;
            tmp.shadowDepthY *= object;
            tmp.fGaussianBlurX *= object;
            tmp.fGaussianBlurY *= object;
            tmp.mod_verticalSpace *= object;
            tmp.mod_horizontalSpace *= object;
            tmp.mod_rand.X *= object;
            tmp.mod_rand.Y *= object;
            tmp.mod_rand.Z *= object;
            if (tmp.mod_jitter.enabled)
            {
                auto& offset = tmp.mod_jitter.offset;
                offset.SetRect(int(offset.left * object), int(offset.top * object),
                    int(offset.right * object), int(offset.bottom * object));
            }
        }
#endif

#ifdef _VSMOD
        if (ruby.length && ParseFurigana(sub, ruby, tmp))
        {
            sub->m_hasDecorationBands |= !sub->m_vertical && tmp.decorationBands &&
                ((tmp.fUnderline && (*tmp.decorationBands)[0].Active()) || (tmp.fStrikeOut && (*tmp.decorationBands)[1].Active()));
            sub->m_curve.reset();
            str = str.Mid(ruby.length);
            continue;
        }
#endif
#ifdef _VSMOD
        if (sub->m_modernDrawing)
            ParseModernDrawing(*sub, str.Left(i), tmp);
        else
#endif
        if(m_nPolygon)
        {
            ParsePolygon(sub, str.Left(i), tmp);
        }
        else
        {
            auto text = str.Left(i);
#ifdef _VSMOD
            if (sub->m_vertical && sub->m_verticalStopGroup)
            {
                // Split only raw, unescaped pipes, before the ordinary ruby
                // unescape pass. Furigana candidates and drawings were handled above.
                CStringW part;
                for (int j = 0; j < text.GetLength(); ++j)
                {
                    if (text[j] == L'\\' && j + 1 < text.GetLength())
                    {
                        const auto next = text[j + 1];
                        if (next == L'|')
                        {
                            part.AppendChar(L'|');
                            ++j;
                            if (escapedAngles && sub->m_rubyOptions.enabled &&
                                    j + 1 < text.GetLength() && text[j + 1] == L'\\') ++j;
                            continue;
                        }
                        if (escapedAngles && sub->m_rubyOptions.enabled &&
                                (next == L'\\' || next == L'<' || next == L'>'))
                        {
                            part.AppendChar(next);
                            ++j;
                            continue;
                        }
                    }
                    if (text[j] == L'|')
                    {
                        if (!part.IsEmpty()) ParseString(sub, part, tmp);
                        part.Empty();
                        sub->m_verticalStopGroup = unsigned(sub->m_words.GetCount()) + 1;
                    }
                    else
                        part.AppendChar(text[j]);
                }
                if (!part.IsEmpty()) ParseString(sub, part, tmp);
                str = str.Mid(i);
                continue;
            }
            if (sub->m_columns) text.Replace(L"\\|", L"|");
            else if (escapedAngles && sub->m_rubyOptions.enabled && text.Find(L'\\') >= 0)
                Furigana::Unescape(text);
#endif
            ParseString(sub, text, tmp);
        }
#ifdef _VSMOD
        if (columnRow) sub->m_columns->NextCell(stss, true);
#endif

        str = str.Mid(i);
    }

    // just a "work-around" solution... in most cases nobody will want to use \org together with moving but without rotating the subs
    if(sub->m_effects[EF_ORG] && (sub->m_effects[EF_MOVE] || sub->m_effects[EF_BANNER] || sub->m_effects[EF_SCROLL]))
        sub->m_fAnimated = true;

    sub->m_scrAlignment = abs(sub->m_scrAlignment);

    STSEntry stse = GetAt(entry);
    CRect marginRect = stse.marginRect;
    if(marginRect.left == 0) marginRect.left = orgstss.marginRect.left;
    if(marginRect.top == 0) marginRect.top = orgstss.marginRect.top;
    if(marginRect.right == 0) marginRect.right = orgstss.marginRect.right;
    if(marginRect.bottom == 0) marginRect.bottom = orgstss.marginRect.bottom;
    marginRect.left = (int)(sub->m_scalex * marginRect.left * 8);
    marginRect.top = (int)(sub->m_scaley * marginRect.top * 8);
    marginRect.right = (int)(sub->m_scalex * marginRect.right * 8);
    marginRect.bottom = (int)(sub->m_scaley * marginRect.bottom * 8);

    if(stss.relativeTo == 1)
    {
        marginRect.left += m_vidrect.left;
        marginRect.top += m_vidrect.top;
        marginRect.right += m_size.cx - m_vidrect.right;
        marginRect.bottom += m_size.cy - m_vidrect.bottom;
    }

    if (!measuringLayout)
    {
#ifdef _VSMOD
        if (const auto& shape = sub->m_vectorClip)
        {
            const CSize size(m_size.cx >> 3, m_size.cy >> 3);
            const double x = sub->m_scalex / shape->divisor, y = sub->m_scaley / shape->divisor;
            sub->m_vectorOffsetBaked = sub->m_clipScale != 100;
            const double dx = sub->m_vectorOffsetBaked ? sub->m_clipOffsetX * sub->m_scalex * 64 : 0;
            const double dy = sub->m_vectorOffsetBaked ? sub->m_clipOffsetY * sub->m_scaley * 64 : 0;
#ifdef _LUA
            sub->m_pClipper = DNew CClipper(shape->drawing, size, x, y, shape->inverse, L"", L, LuaLog, m_entry, sub->m_clipScale / 100, dx, dy);
#else
            sub->m_pClipper = DNew CClipper(shape->drawing, size, x, y, shape->inverse, sub->m_clipScale / 100, dx, dy);
#endif
            sub->m_vectorClip.reset();
        }
#endif
        sub->CreateClippers(m_size);
    }

#ifdef _VSMOD
    const int borderStyle = sub->m_borderStyleOverride < 0 ? stss.borderStyle : sub->m_borderStyleOverride;
    const bool hasBox = sub->m_boxMode < 0 ? borderStyle == 2 : sub->m_boxMode != 0;
    if (hasBox || sub->m_borderStyleOverride >= 0 || sub->m_boxMode == 0)
    {
        POSITION words = sub->m_words.GetHeadPosition();
        while (words)
        {
            auto& style = sub->m_words.GetNext(words)->m_style;
            if (hasBox)
                style.borderStyle = 2;
            else if (sub->m_borderStyleOverride >= 0)
                style.borderStyle = sub->m_borderStyleOverride == 2 ? 0 : sub->m_borderStyleOverride;
            else if (style.borderStyle == 2)
                style.borderStyle = 0;
        }
    }
#endif
    sub->MakeLines(m_size, marginRect);
#ifdef _VSMOD
    if (!sub->m_columnBlocks.empty()) sub->ArrangeColumns(sharedColumns);
    if (!sub->m_rubyGroups.empty() && !sub->m_verticalLaidOut)
        sub->PlaceHorizontalRuby();
    sub->MeasureScrollRows();
    sub->CurveLines();
#endif
    if (measuringLayout)
        return owned.release();
#ifdef _VSMOD
    if (sub->m_chat)
        sub->ArrangeChat(stss, m_size.cy);
    else if (hasBox)
    {
        if (sub->m_revealKaraoke)
            sub->m_fAnimated = true;
        sub->CreateEventBox(borderStyle, m_time, m_fScaledBAS);
    }
    if (sub->m_hasDecorationBands) sub->CreateDecorationBands(m_fScaledBAS);
    sub->ConfigureDistortion();
    if (sub->m_scrollContexts.empty() && !sub->m_chat) sub->ConfigurePerspective();
#endif

#ifdef _VSMOD
    if (sub->m_reuseTransform) {
        sub->m_reuseTransform = sub->m_fAnimated && sub->m_effects[EF_MOVE] && !sub->m_motion &&
            !sub->m_effects[EF_ORG] && m_textGeometry;
        sub->m_transformDuration = m_delay;
        if (m_textGeometry) sub->m_fontGeneration = m_textGeometry->generation;
    }
#endif
    m_subtitleCache[entry] = sub;
    delete previous;
    return owned.release();
}

//

STDMETHODIMP CRenderedTextSubtitle::NonDelegatingQueryInterface(REFIID riid, void** ppv)
{
    CheckPointer(ppv, E_POINTER);
    *ppv = NULL;

    return
        QI(IPersist)
        QI(ISubStream)
        QI(ISubPicProvider)
        __super::NonDelegatingQueryInterface(riid, ppv);
}

// ISubPicProvider

STDMETHODIMP_(POSITION) CRenderedTextSubtitle::GetStartPosition(REFERENCE_TIME rt, double fps)
{
    int iSegment = -1;
    SearchSubs((int)(rt / 10000), fps, &iSegment, NULL);

    if(iSegment < 0) iSegment = 0;

    return(GetNext((POSITION)iSegment));
}

STDMETHODIMP_(POSITION) CRenderedTextSubtitle::GetNext(POSITION pos)
{
    int iSegment = (int)pos;

    const STSSegment* stss;
    while((stss = GetSegment(iSegment)) && stss->subs.GetCount() == 0)
        iSegment++;

    return(stss ? (POSITION)(iSegment + 1) : NULL);
}

STDMETHODIMP_(REFERENCE_TIME) CRenderedTextSubtitle::GetStart(POSITION pos, double fps)
{
    return(10000i64 * TranslateSegmentStart((int)pos - 1, fps));
}

STDMETHODIMP_(REFERENCE_TIME) CRenderedTextSubtitle::GetStop(POSITION pos, double fps)
{
    return(10000i64 * TranslateSegmentEnd((int)pos - 1, fps));
}

STDMETHODIMP_(bool) CRenderedTextSubtitle::IsAnimated(POSITION pos)
{
    return(true);
}

struct LSub
{
    int idx, layer, readorder;
    const OverrideTags* actorPatch;
};

static int lscomp(const void* ls1, const void* ls2)
{
    const auto& a = *static_cast<const LSub*>(ls1);
    const auto& b = *static_cast<const LSub*>(ls2);
    if (a.layer != b.layer)
        return a.layer < b.layer ? -1 : 1;
    return (a.readorder > b.readorder) - (a.readorder < b.readorder);
}

struct PreparedWord
{
    CWord* word;
    CPoint position;
    int layer;
};

static std::function<void()> PrepareEventGeometry(CSubtitle* subtitle, CPoint origin,
    CPoint transformOrigin, CRect rectangle, int time, REFERENCE_TIME timestamp)
{
#ifdef _VSMOD
    auto scroll = subtitle->ScrollFrame(time, rectangle.top);
    const ScrollFrameScope scrollScope(scroll);
#endif
    std::vector<PreparedWord> words;
    int y = rectangle.top;
    POSITION linePosition = subtitle->GetHeadPosition();
    while (linePosition)
    {
        CLine* line = subtitle->GetNext(linePosition);
        int x = subtitle->LineLeft(*line, origin.x);
        POSITION wordPosition = line->GetHeadPosition();
        while (wordPosition)
        {
            CWord* word = line->GetNext(wordPosition);
            if (word->m_fLineBreak)
                break;
            const auto& style = word->m_style;
            CPoint position(x, y + line->m_ascent - word->m_ascent);
            int layer = 1;
#ifdef _VSMOD
            position = word->LayoutPosition(position);
            position.x -= style.mod_horizontalSpace;
            position.y -= style.mod_verticalSpace;
            position.y += ScrollOffset(*word);
            position += word->m_style.mod_jitter.getOffset(timestamp);
#endif
            // Match the first Paint invocation, because its origin determines
            // the path transform and its subpixel phase determines rasterization.
            if (style.shadowDepthX != 0 || style.shadowDepthY != 0)
            {
                position.x += int(style.shadowDepthX + 0.5);
                position.y += int(style.shadowDepthY + 0.5);
                layer = 4;
            }
            else if (style.outlineWidthX + style.outlineWidthY > 0 &&
                !(word->m_ktype == 2 && time < word->m_kstart))
                layer = 3;
            if (word->NeedsPreparation(position)
#ifdef _VSMOD
                || subtitle->m_perspective
#endif
                )
                words.push_back({word, position, layer});
            x += word->m_width;
        }
        y += line->m_ascent + line->m_descent;
    }
    if (words.empty())
        return {};
    return [words = std::move(words), transformOrigin
#ifdef _VSMOD
        , subtitle, origin, rectangle, timestamp, scroll = std::move(scroll)
#endif
        ] {
#ifdef _VSMOD
        const ScrollFrameScope scrollScope(scroll);
        if (subtitle->m_perspective)
            subtitle->PreparePerspective(origin, transformOrigin, rectangle, timestamp);
#endif
        for (const auto& prepared : words)
        {
#ifdef _VSMOD
            const CPoint preparedOrigin(transformOrigin.x, transformOrigin.y + ScrollOffset(*prepared.word));
#else
            const CPoint preparedOrigin = transformOrigin;
#endif
#if defined(_VSMOD) && defined(_LUA)
            prepared.word->Paint(prepared.position, preparedOrigin, prepared.layer);
#else
            prepared.word->Paint(prepared.position, preparedOrigin);
#endif
        }
    };
}

struct FramePaint
{
    std::function<CRect()> paint;
    int entry;
};

#if defined(_VSMOD) && defined(_LUA)
static bool HasLuaPixelHandler(CSubtitle& subtitle)
{
    POSITION line = subtitle.GetHeadPosition();
    while (line)
    {
        auto* words = subtitle.GetNext(line);
        POSITION word = words->GetHeadPosition();
        while (word)
            if (!words->GetNext(word)->LuaRendererHandler.IsEmpty())
                return true;
    }
    return false;
}
#endif

static CRect PaintFrameBands(EventWorkerPool& pool, const std::vector<FramePaint>& events, int height)
{
    std::vector<OverlayDrawList> overlays(events.size());
    std::vector<std::function<void()>> work;
    work.reserve(events.size());
    for (size_t i = 0; i < events.size(); ++i)
    {
        work.emplace_back([&, i] {
            const OverlayCaptureScope capture(overlays[i]);
            events[i].paint();
        });
    }
    pool.Run(work, EventWorkerPool::Batch::Capture);

    struct Band
    {
        int top = 0, bottom = 0;
        uint64_t pixels = 0;
        std::vector<const OverlayDraw*> draws;
#ifdef _VSMOD
        bool positionedAlpha = false;
#endif
    };
    // Bound the number of jobs for large surfaces. Smaller bands distribute
    // overlapping effects independently of how many distinct events draw them.
    const int bandHeight = (std::max)(32, (height - 1) / 48 + 1);
    std::vector<Band> bands;
    CRect bounds(0, 0, 0, 0);
    uint64_t totalPixels = 0;
    {
        PROFILE_RENDER_STAGE(BandPlan);
        bands.resize((height - 1) / bandHeight + 1);
        for (const auto& event : overlays)
        {
            for (const auto& draw : event.draws)
            {
                bounds |= draw.bounds;
                totalPixels += uint64_t(draw.bounds.Width()) * draw.bounds.Height();
                for (int i = draw.bounds.top / bandHeight; i <= (draw.bounds.bottom - 1) / bandHeight; ++i)
                {
                    auto& band = bands[i];
                    band.top = i * bandHeight;
                    band.bottom = band.top + (std::min)(bandHeight, height - band.top);
                    const int rows = (std::min)(int(draw.bounds.bottom), band.bottom) -
                        (std::max)(int(draw.bounds.top), band.top);
                    band.pixels += uint64_t(rows) * draw.bounds.Width();
                    band.draws.push_back(&draw);
#ifdef _VSMOD
                    if (draw.gradient.positionedOpacity || draw.knockout) band.positionedAlpha = true;
#endif
                }
            }
        }
    }

    constexpr uint64_t pixelsPerWorker = 64 * 1024;
    if (totalPixels < 2 * pixelsPerWorker)
    {
        for (const auto& event : overlays)
            event.Blend();
        return bounds;
    }

    // Each band visits commands in the original event and paint order. Only
    // the scheduling order of whole, disjoint bands may change.
    {
        PROFILE_RENDER_STAGE(BandPlan);
        std::sort(bands.begin(), bands.end(), [](const Band& a, const Band& b) { return a.pixels > b.pixels; });
        work.clear();
        for (const auto& band : bands)
        {
            if (band.draws.empty())
                break;
            work.emplace_back([job = &band] {
#ifdef _VSMOD
                if (job->positionedAlpha)
                {
                    BlendCapturedBands(job->draws, job->top, job->bottom);
                    return;
                }
#endif
                for (const auto* draw : job->draws)
                    draw->Blend(job->top, job->bottom);
            });
        }
    }
    pool.Run(work, EventWorkerPool::Batch::Blend,
        unsigned((std::min)(totalPixels / pixelsPerWorker, uint64_t(bands.size()))));
    return bounds;
}

STDMETHODIMP CRenderedTextSubtitle::Render(SubPicDesc& spd, REFERENCE_TIME rt, double fps, RECT& bbox)
try
{
    PROFILE_RENDER_STAGE(Frame);
    CRect bbox2(0, 0, 0, 0);

    if(m_size != CSize(spd.w * 8, spd.h * 8) || m_vidrect != CRect(spd.vidrect.left * 8, spd.vidrect.top * 8, spd.vidrect.right * 8, spd.vidrect.bottom * 8))
        Init(CSize(spd.w, spd.h), spd.vidrect);

    int t = (int)(rt / 10000);

    int segment;
//    TRACE(_T("search started: %d"), t);
    const STSSegment* stss;
    {
        PROFILE_RENDER_STAGE(ActiveEvents);
        stss = SearchSubs(t, fps, &segment);
    }
//    TRACE(_T("search complete: %d"), t);
    if(!stss) return S_FALSE;

    if (!m_textGeometry)
        m_textGeometry = std::make_unique<TextGeometryCache>();
    if (!m_textDC)
        m_textDC = std::make_unique<TextDeviceContext>();
    const TextDeviceScope deviceScope(m_textDC->dc);
    m_textGeometry->StartFrame();
    const TextGeometryScope geometryScope(m_textGeometry.get());

    // clear any cached subs that current position is not in its bounds
    {
        PROFILE_RENDER_STAGE(Cache);
        POSITION pos = m_subtitleCache.GetStartPosition();
        while(pos)
        {
            int key;
            CSubtitle* value;
            m_subtitleCache.GetNextAssoc(pos, key, value);

            STSEntry& stse = GetAt(key);
            if (stse.end <= (t) || stse.start > (t))
            {
                delete value;
                m_subtitleCache.RemoveKey(key);
                pos = m_subtitleCache.GetStartPosition();
            }
        }
    }

    m_sla.AdvanceToSegment(segment, stss->subs);

    CAtlArray<LSub> subs;

    {
        PROFILE_RENDER_STAGE(ActiveEvents);
#ifdef _VSMOD
        const bool hasMetadata = !m_metadataCarriers.empty() && !m_doOverrideStyle;
        if (hasMetadata) CompileMetadata();
        const bool hasActors = hasMetadata && !m_overrideTags->actorMetadata.empty();
        bool collisionLayoutChanged = false;
        const double actorFps = m_mode == FRAME ? fps : 0;
#endif
        for(ptrdiff_t i = 0, j = stss->subs.GetCount(); i < j; i++)
        {
            const int index = stss->subs[i];
            const auto& entry = GetAt(index);
            const OverrideTags* actorPatch = nullptr;
#ifdef _VSMOD
            if (hasActors && !entry.actor.IsEmpty())
            {
                const auto actor = m_overrideTags->actorMetadata.find(entry.actor);
                if (actor != m_overrideTags->actorMetadata.end())
                {
                    actorPatch = actor->second.At(t, actorFps);
                    CSubtitle* previous = nullptr;
                    if (!collisionLayoutChanged && m_subtitleCache.Lookup(index, previous))
                        collisionLayoutChanged =
                            (previous->m_inherited ? previous->m_inherited->actorPatch : nullptr) != actorPatch;
                }
            }
#endif
            subs.Add({index, entry.layer, entry.readorder, actorPatch});
        }
#ifdef _VSMOD
        // Actor appearance can change geometry while the active dialogue set stays the same.
        if (collisionLayoutChanged) m_sla.Empty();
#endif
        qsort(subs.GetData(), subs.GetCount(), sizeof(LSub), lscomp);
    }

    if (!m_eventWorkers)
        m_eventWorkers = std::make_unique<EventWorkerPool>();
#ifdef _VSMOD
    const GradientCacheScope gradientScope(m_eventWorkers->callerGradient);
    const ContourCacheScope contourScope(m_eventWorkers->contourGeometry);
#endif
    bool parallel = m_eventWorkers->CanParallelize(subs.GetCount());
#if defined(_VSMOD) && defined(_LUA)
    // User scripts may observe callback order and shared Lua globals.
    parallel = parallel && !hasExternalLua;
    if (m_doOverrideStyle && m_pStyleOverride)
    {
        const auto& style = *m_pStyleOverride;
        parallel = parallel && style.LuaCustomTransformHandler.IsEmpty() &&
            style.LuaBeforeTransformHandler.IsEmpty() && style.LuaAfterTransformHandler.IsEmpty() &&
            style.LuaRendererHandler.IsEmpty();
    }
#endif
    const auto rowBytes = int64_t(spd.w) * int64_t(sizeof(DWORD));
    const bool captureOverlays = parallel && subs.GetCount() >= 8 && spd.bpp == 32 &&
        spd.w > 0 && spd.h > 0 && spd.bits &&
        (int64_t(spd.pitch) >= rowBytes || int64_t(spd.pitch) <= -rowBytes);
    std::vector<std::function<void()>> preparations;
    std::vector<FramePaint> compositions;
    if (parallel)
    {
        if (!captureOverlays)
            preparations.reserve(subs.GetCount());
        compositions.reserve(subs.GetCount());
    }
    const auto clearLuaData = [this](int entry) {
#if defined (_VSMOD) && defined(_LUA)
        CStringA index;
        index.Format("sub_%d", entry);
        lua_pushnil(L);
        lua_setglobal(L, index);
#endif
    };
    const auto finishEvents = [&](bool captureOverlays) {
        if (captureOverlays)
        {
            bbox2 |= PaintFrameBands(*m_eventWorkers, compositions, spd.h);
            for (const auto& event : compositions)
                clearLuaData(event.entry);
        }
        else
        {
            m_eventWorkers->Run(preparations);
            for (const auto& event : compositions)
            {
                bbox2 |= event.paint();
                clearLuaData(event.entry);
            }
        }
        preparations.clear();
        compositions.clear();
    };

    const SemanticColumns::GroupWidths* columnWidths = nullptr;
#ifdef _VSMOD
    std::unique_ptr<SemanticColumns::GroupWidths> sharedColumns;
    if (subs.GetCount() > 1)
    {
        std::vector<const LSub*> candidates;
        for (size_t i = 0; i < subs.GetCount(); ++i)
            if (GetAt(subs[i].idx).str.Find(L"\\col") >= 0)
                candidates.push_back(&subs[i]);
        if (candidates.size() > 1)
        {
            sharedColumns = std::make_unique<SemanticColumns::GroupWidths>();
            std::array<unsigned, SemanticColumns::GroupCount> participants{};
            for (const auto* item : candidates)
            {
                CSubtitle* existing = nullptr;
                std::unique_ptr<CSubtitle> measured;
                if (!m_subtitleCache.Lookup(item->idx, existing) || existing->m_fAnimated ||
                    (existing->m_inherited ? existing->m_inherited->actorPatch : nullptr) != item->actorPatch)
                {
                    const int start = TranslateStart(item->idx, fps);
                    m_time = t - start;
                    m_delay = TranslateEnd(item->idx, fps) - start;
                    measured.reset(GetSubtitle(item->idx, item->actorPatch, true, true));
                    existing = measured.get();
                }
                if (!existing || !existing->m_measuredColumns) continue;
                for (unsigned group = 0; group < participants.size(); ++group)
                {
                    const auto& widths = (*existing->m_measuredColumns)[group];
                    if (widths.empty()) continue;
                    ++participants[group];
                    auto& combined = (*sharedColumns)[group];
                    if (combined.size() < widths.size()) combined.resize(widths.size());
                    for (size_t i = 0; i < widths.size(); ++i)
                        combined[i] = (std::max)(combined[i], widths[i]);
                }
            }
            for (unsigned group = 0; group < participants.size(); ++group)
                if (participants[group] < 2) (*sharedColumns)[group].clear();
            columnWidths = sharedColumns.get();
        }
    }
#endif
    for(ptrdiff_t i = 0, j = subs.GetCount(); i < j; i++)
    {
        int entry = subs[i].idx;

        STSEntry stse = GetAt(entry);

        {
            int start = TranslateStart(entry, fps);
            m_time = t - start;
            m_delay = TranslateEnd(entry, fps) - start;

#if defined(_VSMOD) && defined(_LUA)
            m_start = start;
            m_end = start + m_delay;
#endif
        }

        CSubtitle* s = GetSubtitle(entry, subs[i].actorPatch, false, false, columnWidths);
        if(!s) continue;
#if defined(_VSMOD) && defined(_LUA)
        if (parallel && hasExternalLua)
        {
            finishEvents(false);
            parallel = false;
        }
#endif

        CRect clipRect = s->m_clip;
        CRect r = s->m_rect;
        CSize spaceNeeded = r.Size();

        // apply the effects

        bool fPosOverride = false, fOrgOverride = false;

        int alpha = 0x00;
#ifdef _VSMOD
        KfxPaint::Fade paintFade;
#endif

        CPoint org2;

        BYTE* pAlphaMask = s->m_pClipper ? s->m_pClipper->m_pAlphaMask : NULL;

#ifdef _VSMOD // patch m006. moveable vector clip
        const CPoint clipOffset(int(s->m_clipOffsetX * s->m_scalex), int(s->m_clipOffsetY * s->m_scaley));
        if (s->m_hasRectClip)
        {
            if (s->m_clipScale == 100)
                clipRect.OffsetRect(clipOffset);
            else
            {
                const auto edge = [&](LONG value, LONG opposite, double offset) {
                    const double center = (double(value) + opposite) * .5;
                    const double transformed = center + (value - center) * (s->m_clipScale / 100) + offset;
                    constexpr double limit = INT_MAX / 4;
                    return int(std::lround((std::max)(-limit, (std::min)(transformed, limit))));
                };
                const auto original = clipRect;
                const double dx = s->m_clipOffsetX * s->m_scalex, dy = s->m_clipOffsetY * s->m_scaley;
                clipRect.SetRect(edge(original.left, original.right, dx), edge(original.top, original.bottom, dy),
                    edge(original.right, original.left, dx), edge(original.bottom, original.top, dy));
            }
        }
        MOD_MOVEVC mod_vc;
        mod_vc.spd = CSize(spd.w, spd.h);
        //mod_vc.alphamask = pAlphaMask;
        mod_vc.size = s->m_pClipper ? s->m_pClipper->m_size : CSize(0, 0);
#endif

        for(int k = 0; k < EF_NUMBEROFEFFECTS; k++)
        {
            if(!s->m_effects[k]) continue;

            PROFILE_RENDER_STAGE(Animation);
            switch(k)
            {
            case EF_MOVE: // {\move(x1=param[0], y1=param[1], x2=param[2], y2=param[3], t1=t[0], t2=t[1])}
            {
                CPoint p;
#ifdef _VSMOD // patch m005. add some move types
                if(s->m_effects[k]->param[0] == 0)
                {
                    CPoint p1(s->m_effects[k]->param[1], s->m_effects[k]->param[2]);
                    CPoint p2(s->m_effects[k]->param[3], s->m_effects[k]->param[4]);
#else
                CPoint p1(s->m_effects[k]->param[0], s->m_effects[k]->param[1]);
                CPoint p2(s->m_effects[k]->param[2], s->m_effects[k]->param[3]);
#endif
                    int t1 = s->m_effects[k]->t[0];
                    int t2 = s->m_effects[k]->t[1];

                    if(t2 < t1)
                    {
                        int t = t1;
                        t1 = t2;
                        t2 = t;
                    }

                    if(t1 <= 0 && t2 <= 0)
                    {
                        t1 = 0;
                        t2 = m_delay;
                    }

                    if(m_time <= t1) p = p1;
                    else if(p1 == p2) p = p1;
                    else if(t1 < m_time && m_time < t2)
                    {
                        double t = 1.0 * (m_time - t1) / (t2 - t1);
                        p.x = (int)((1 - t) * p1.x + t * p2.x);
                        p.y = (int)((1 - t) * p1.y + t * p2.y);
                    }
                    else p = p2;
#ifdef _VSMOD // patch m005. add some move types
                }
                else if(s->m_effects[k]->param[0] == 1) // radial move
                {
                    CPoint p1(s->m_effects[k]->param[1], s->m_effects[k]->param[2]); // p0
                    CPoint p2(s->m_effects[k]->param[3], s->m_effects[k]->param[4]); // p1
                    CPoint r0(s->m_effects[k]->param[7], s->m_effects[k]->param[8]);
                    double alp1 = s->m_effects[k]->param[5] * PI / 1800000; // alp1
                    double alp2 = s->m_effects[k]->param[6] * PI / 1800000; // alp2
                    int t1 = s->m_effects[k]->t[0];
                    int t2 = s->m_effects[k]->t[1];

                    CPoint pr1(p1.x + cos(alp1) * r0.x, p1.y - sin(alp1) * r0.x);
                    CPoint pr2(p2.x + cos(alp2) * r0.y, p2.y - sin(alp2) * r0.y);

                    if(t2 < t1)
                    {
                        int t = t1;
                        t1 = t2;
                        t2 = t;
                    }

                    if(t1 <= 0 && t2 <= 0)
                    {
                        t1 = 0;
                        t2 = m_delay;
                    }

                    if(m_time <= t1) p = pr1;
                    //else if (p1 == p2) p = pr1; // jfs: avoid rounding error problems sometimes causing subtitles with \pos to jump around a bit
                    else if((t1 < m_time) && (m_time < t2))
                    {
                        double t = (double)(m_time - t1) / (t2 - t1);
                        double alp = ((1 - t) * alp1 + t * alp2);
                        double rt = ((1 - t) * r0.x + t * r0.y);

                        p.x = (int)((1 - t) * p1.x + t * p2.x); // origin point
                        p.y = (int)((1 - t) * p1.y + t * p2.y);
                        p.x += (int)(cos(alp) * rt);
                        p.y -= (int)(sin(alp) * rt);
                    }
                    else p = pr2;
                }
                else if(s->m_effects[k]->param[0] == 2) // square spline
                {
                    CPoint p1(s->m_effects[k]->param[1], s->m_effects[k]->param[2]);
                    CPoint p2(s->m_effects[k]->param[3], s->m_effects[k]->param[4]);
                    CPoint p3(s->m_effects[k]->param[5], s->m_effects[k]->param[6]);

                    int t1 = s->m_effects[k]->t[0];
                    int t2 = s->m_effects[k]->t[1];

                    if(t2 < t1)
                    {
                        int t = t1;
                        t1 = t2;
                        t2 = t;
                    }

                    if(t1 <= 0 && t2 <= 0)
                    {
                        t1 = 0;
                        t2 = m_delay;
                    }

                    if(m_time <= t1) p = p1;
                    else if(p1 == p2) p = p1;  // jfs: avoid rounding error problems sometimes causing subtitles with \pos to jump around a bit
                    else if(t1 < m_time && m_time < t2)
                    {
                        double t = (double)(m_time - t1) / (t2 - t1);
                        p.x = (int)((1 - t) * (1 - t) * p1.x + 2 * t * (1 - t) * p2.x + t * t * p3.x);
                        p.y = (int)((1 - t) * (1 - t) * p1.y + 2 * t * (1 - t) * p2.y + t * t * p3.y);
                    }
                    else p = p3;
                }
                else if(s->m_effects[k]->param[0] == 3) // cubic spline
                {
                    CPoint p1(s->m_effects[k]->param[1], s->m_effects[k]->param[2]);
                    CPoint p2(s->m_effects[k]->param[3], s->m_effects[k]->param[4]);
                    CPoint p3(s->m_effects[k]->param[5], s->m_effects[k]->param[6]);
                    CPoint p4(s->m_effects[k]->param[7], s->m_effects[k]->param[8]);

                    int t1 = s->m_effects[k]->t[0];
                    int t2 = s->m_effects[k]->t[1];

                    if(t2 < t1)
                    {
                        int t = t1;
                        t1 = t2;
                        t2 = t;
                    }

                    if(t1 <= 0 && t2 <= 0)
                    {
                        t1 = 0;
                        t2 = m_delay;
                    }

                    if(m_time <= t1) p = p1;
                    else if(p1 == p2) p = p1;  // jfs: avoid rounding error problems sometimes causing subtitles with \pos to jump around a bit
                    else if(t1 < m_time && m_time < t2)
                    {
                        double t = (double)(m_time - t1) / (t2 - t1);
                        p.x = (int)((1 - t) * (1 - t) * (1 - t) * p1.x + 3 * t * (1 - t) * (1 - t) * p2.x + 3 * t * t * (1 - t) * p3.x + t * t * t * p4.x);
                        p.y = (int)((1 - t) * (1 - t) * (1 - t) * p1.y + 3 * t * (1 - t) * (1 - t) * p2.y + 3 * t * t * (1 - t) * p3.y + t * t * t * p4.y);
                    }
                    else p = p4;
                }
#endif
                r = CRect(
                        CPoint((s->m_scrAlignment % 3) == 1 ? p.x : (s->m_scrAlignment % 3) == 0 ? p.x - spaceNeeded.cx : p.x - (spaceNeeded.cx + 1) / 2,
                               s->m_scrAlignment <= 3 ? p.y - spaceNeeded.cy : s->m_scrAlignment <= 6 ? p.y - (spaceNeeded.cy + 1) / 2 : p.y),
                        spaceNeeded);

                if(s->m_relativeTo == 1)
                    r.OffsetRect(m_vidrect.TopLeft());
                fPosOverride = true;
            }
            break;
            case EF_ORG: // {\org(x=param[0], y=param[1])}
            {
#ifdef _VSMOD // patch f003. moving \org for some karaoke effects
                CPoint orgA(s->m_effects[k]->param[0], s->m_effects[k]->param[1]);
                CPoint orgB(s->m_effects[k]->param[2], s->m_effects[k]->param[3]);
                int to1 = s->m_effects[k]->t[0];
                int to2 = s->m_effects[k]->t[1];

                if(to2 < to1)
                {
                    int to = to1;
                    to1 = to2;
                    to2 = to;
                }

                if(to1 <= 0 && to2 <= 0)
                {
                    to1 = 0;
                    to2 = m_delay;
                }

                if(m_time <= to1) org2 = orgA;
                else if(to1 == to2) org2 = orgA;  // jfs: avoid rounding error problems sometimes causing subtitles with \pos to jump around a bit
                else if(to1 < m_time && m_time < to2)
                {
                    double t = 1.0 * (m_time - to1) / (to2 - to1);
                    org2.x = (int)((1 - t) * orgA.x + t * orgB.x);
                    org2.y = (int)((1 - t) * orgA.y + t * orgB.y);
                }
                else org2 = orgB;
#else
                org2 = CPoint(s->m_effects[k]->param[0], s->m_effects[k]->param[1]);
#endif
                fOrgOverride = true;
            }
            break;
            case EF_FADE: // {\fade(a1=param[0], a2=param[1], a3=param[2], t1=t[0], t2=t[1], t3=t[2], t4=t[3]) or {\fad(t1=t[1], t2=t[2])
            {
                const auto* effect = s->m_effects[k];
                int t1 = s->m_effects[k]->t[0];
                int t2 = s->m_effects[k]->t[1];
                int t3 = s->m_effects[k]->t[2];
                int t4 = s->m_effects[k]->t[3];

                if(t1 == -1 && t4 == -1)
                {
                    t1 = 0;
                    t3 = m_delay - t3;
                    t4 = m_delay;
                }

                if(m_time < t1) alpha = s->m_effects[k]->param[0];
                else if(m_time >= t1 && m_time < t2)
                {
                    double t = 1.0 * (m_time - t1) / (t2 - t1);
                    alpha = (int)(s->m_effects[k]->param[0] * (1 - t) + s->m_effects[k]->param[1] * t);
                }
                else if(m_time >= t2 && m_time < t3) alpha = s->m_effects[k]->param[1];
                else if(m_time >= t3 && m_time < t4)
                {
                    double t = 1.0 * (m_time - t3) / (t4 - t3);
                    alpha = (int)(s->m_effects[k]->param[1] * (1 - t) + s->m_effects[k]->param[2] * t);
                }
                else if(m_time >= t4) alpha = s->m_effects[k]->param[2];
#ifdef _VSMOD
                if (effect->hasFadeColor[0] || effect->hasFadeColor[1])
                {
                    const bool start = m_time < t2;
                    const int side = start ? 0 : 1;
                    if (effect->hasFadeColor[side])
                    {
                        paintFade.color = effect->fadeColors[side];
                        if (start)
                            paintFade.amount = m_time < t1 ? 1.0 : 1.0 - double(m_time - t1) / (t2 - t1);
                        else if (m_time >= t3)
                            paintFade.amount = m_time >= t4 ? 1.0 : double(m_time - t3) / (t4 - t3);
                    }
                }
#endif
            }
            break;
            case EF_BANNER: // Banner;delay=param[0][;leftoright=param[1];fadeawaywidth=param[2]]
            {
                int left = s->m_relativeTo == 1 ? m_vidrect.left : 0,
                    right = s->m_relativeTo == 1 ? m_vidrect.right : m_size.cx;

                r.left = !!s->m_effects[k]->param[1]
                         ? (left/*marginRect.left*/ - spaceNeeded.cx) + (int)(m_time * 8.0 / s->m_effects[k]->param[0])
                         : (right /*- marginRect.right*/) - (int)(m_time * 8.0 / s->m_effects[k]->param[0]);

                r.right = r.left + spaceNeeded.cx;

                clipRect &= CRect(left >> 3, clipRect.top, right >> 3, clipRect.bottom);

                fPosOverride = true;
            }
            break;
            case EF_SCROLL: // Scroll up/down(toptobottom=param[3]);top=param[0];bottom=param[1];delay=param[2][;fadeawayheight=param[4]]
            {
                r.top = !!s->m_effects[k]->param[3]
                        ? s->m_effects[k]->param[0] + (int)(m_time * 8.0 / s->m_effects[k]->param[2]) - spaceNeeded.cy
                        : s->m_effects[k]->param[1] - (int)(m_time * 8.0 / s->m_effects[k]->param[2]);

                r.bottom = r.top + spaceNeeded.cy;

                CRect cr(0, (s->m_effects[k]->param[0] + 4) >> 3, spd.w, (s->m_effects[k]->param[1] + 4) >> 3);

                if(s->m_relativeTo == 1)
                    r.top += m_vidrect.top,
                             r.bottom += m_vidrect.top,
                                         cr.top += m_vidrect.top >> 3,
                                                   cr.bottom += m_vidrect.top >> 3;

                clipRect &= cr;

                fPosOverride = true;
            }
            // Scroll has no vector-clip timing fields. Falling through reads
            // uninitialized Effect::t values and enables an unintended mask move.
            break;
#ifdef _VSMOD // patch m006. moveable vector clip
            case EF_VECTCLP:
            {
                CPoint vcpos1(s->m_effects[k]->param[0], s->m_effects[k]->param[1]);
                CPoint vcpos2(s->m_effects[k]->param[2], s->m_effects[k]->param[3]);
                int to1 = s->m_effects[k]->t[0];
                int to2 = s->m_effects[k]->t[1];

                if(to2 < to1)
                {
                    int to = to1;
                    to1 = to2;
                    to2 = to;
                }

                if(to1 <= 0 && to2 <= 0)
                {
                    to1 = 0;
                    to2 = m_delay;
                }

                if(m_time <= to1) mod_vc.pos = vcpos1;
                else if(to1 == to2) mod_vc.pos = vcpos1;  // jfs: avoid rounding error problems sometimes causing subtitles with \pos to jump around a bit
                else if(to1 < m_time && m_time < to2)
                {
                    double t = 1.0 * (m_time - to1) / (to2 - to1);
                    mod_vc.pos.x = (int)((1 - t) * vcpos1.x + t * vcpos2.x);
                    mod_vc.pos.y = (int)((1 - t) * vcpos1.y + t * vcpos2.y);
                }
                else mod_vc.pos = vcpos2;
                mod_vc.enable = true;
                mod_vc.isInverse = s->m_pClipper ? s->m_pClipper->m_inverse : false;
            }
#endif
            break;
            default:
                break;
            }
        }

#ifdef _VSMOD
        if (s->m_pClipper && !s->m_vectorOffsetBaked && clipOffset != CPoint(0, 0))
        {
            mod_vc.enable = true;
            mod_vc.pos += clipOffset;
            mod_vc.isInverse = s->m_pClipper->m_inverse;
        }
        if (s->m_motion)
        {
            const CPoint origin = s->m_relativeTo == 1 ? m_vidrect.TopLeft() : CPoint(0, 0);
            const CPoint current(
                s->m_scrAlignment % 3 == 1 ? r.left : s->m_scrAlignment % 3 == 2 ? r.CenterPoint().x : r.right,
                s->m_scrAlignment <= 3 ? r.bottom : s->m_scrAlignment <= 6 ? r.CenterPoint().y : r.top);
            const auto moved = s->m_motion->At({double(current.x - origin.x), double(current.y - origin.y)}, m_time);
            const auto bounded = [](double value) { return int((std::max)(-10000000., (std::min)(value, 10000000.))); };
            r.OffsetRect(bounded(moved.x) + origin.x - current.x, bounded(moved.y) + origin.y - current.y);
            fPosOverride = true;
        }
#endif
        if(!fPosOverride && !fOrgOverride && !s->m_fAnimated
#ifdef _VSMOD
            && !s->m_origin && s->m_scrollContexts.empty() && !s->m_chat
#endif
            )
            r = m_sla.AllocRect(s, segment, entry, stse.layer, m_collisions);

        CPoint org;
        org.x = (s->m_scrAlignment % 3) == 1 ? r.left : (s->m_scrAlignment % 3) == 2 ? r.CenterPoint().x : r.right;
        org.y = s->m_scrAlignment <= 3 ? r.bottom : s->m_scrAlignment <= 6 ? r.CenterPoint().y : r.top;

        if(!fOrgOverride) org2 = org;
#ifdef _VSMOD
        if (s->m_origin)
        {
            const CPoint frameOrigin = s->m_relativeTo == 1 ? m_vidrect.TopLeft() : CPoint(0, 0);
            org2.x = LONG((*s->m_origin)[0].Resolve(org2.x - frameOrigin.x)) + frameOrigin.x;
            org2.y = LONG((*s->m_origin)[1].Resolve(org2.y - frameOrigin.y)) + frameOrigin.y;
        }
#endif

        const int eventTime = m_time;
        if (parallel && !captureOverlays)
        {
            auto prepare = PrepareEventGeometry(s, org, org2, r, eventTime, rt);
            if (prepare)
                preparations.push_back(std::move(prepare));
        }
        auto paint = [=, &spd]() mutable {
        PROFILE_RENDER_STAGE(EventPaint);
#ifdef _VSMOD
        const auto scroll = s->ScrollFrame(eventTime, r.top);
        const ScrollFrameScope scrollScope(scroll);
        if (s->m_perspective)
            s->PreparePerspective(org, org2, r, rt);
#endif
        CRect bbox2(0, 0, 0, 0);
        CPoint p, p2(0, r.top);

        POSITION pos;

        p = p2;

        // Rectangles for inverse clip
        CRect iclipRect[4];
        iclipRect[0] = CRect(0, 0, spd.w, clipRect.top);
        iclipRect[1] = CRect(0, clipRect.top, clipRect.left, clipRect.bottom);
        iclipRect[2] = CRect(clipRect.right, clipRect.top, spd.w, clipRect.bottom);
        iclipRect[3] = CRect(0, clipRect.bottom, spd.w, spd.h);

#ifdef _VSMOD
        const auto paintDecoration = [&](bool front) {
            if (!s->m_hasDecorationBands) return;
            for (const auto& kind : s->m_decorationRuns)
                for (const auto& band : kind)
                {
                    if (front != band.front) continue;
                    const CPoint at = CPoint(org.x, p2.y) + s->m_warpedShift;
                    auto& word = *band.line->GetHead();
                    const auto jitter = word.m_style.mod_jitter.getOffset(rt);
                    const auto& style = word.m_style;
                    const bool split = band.left != INT_MIN || band.right != INT_MAX;
                    const bool transformed = split && (s->m_perspective || style.fontAngleX || style.fontAngleY ||
                        style.fontAngleZ || style.fontShiftX || style.fontShiftY || style.mod_z);
                    std::shared_ptr<const DecorationSlice> slice;
                    if (transformed)
                    {
                        const int scroll = ScrollOffset(word);
                        const CPoint position = at + jitter + CSize(0, scroll);
                        const CPoint origin(org2.x, org2.y + scroll);
                        const CPoint projectionOrigin(org.x + s->m_perspectiveLeft, p2.y);
                        auto boundaries = std::make_shared<DecorationSlice>();
                        if (band.left != INT_MIN)
                            boundaries->left = word.DecorationBoundary(band.left, band.top, band.bottom, position, origin,
                                s->m_perspective.get(), projectionOrigin);
                        if (band.right != INT_MAX)
                            boundaries->right = word.DecorationBoundary(band.right, band.top, band.bottom, position, origin,
                                s->m_perspective.get(), projectionOrigin);
                        slice = std::move(boundaries);
                    }
                    const DecorationSliceScope paintSlice(slice);
                    const auto paintBand = [&](CRect clip) {
                        if (!transformed && band.left != INT_MIN)
                            clip.left = (std::max)(clip.left, (at.x + jitter.x + band.left + 4L) >> 3);
                        if (!transformed && band.right != INT_MAX)
                            clip.right = (std::min)(clip.right, (at.x + jitter.x + band.right + 4L) >> 3);
                        if (clip.IsRectEmpty()) return;
                        bbox2 |= band.line->PaintShadow(spd, clip, pAlphaMask, at, org2, eventTime, alpha, mod_vc, rt);
                        bbox2 |= band.line->PaintOutline(spd, clip, pAlphaMask, at, org2, eventTime, alpha, mod_vc, rt);
                        bbox2 |= band.line->PaintBody(spd, clip, pAlphaMask, at, org2, eventTime, alpha, mod_vc, rt);
                    };
                    if (s->m_clipInverse)
                        for (const auto& clip : iclipRect) paintBand(clip);
                    else paintBand(clipRect);
                }
        };
        if (!s->m_eventBox.empty())
        {
            for (auto i = s->m_eventBox.rbegin(); i != s->m_eventBox.rend(); ++i)
            {
                auto& box = **i;
                const auto* scrollState = WordScroll(box);
                if (scrollState && scrollState->hidden) continue;
                if (box.m_chatReceipt == 2 && s->m_chat && box.m_scrollGroup)
                {
                    const auto& message = s->m_chat->messages[box.m_scrollGroup - 1];
                    if (int64_t(eventTime) < int64_t(message.start) + message.readDelay) continue;
                }
                const int dy = ScrollOffset(box);
                const CPoint origin = CPoint(org.x, p2.y + dy) + s->m_warpedShift;
                const CPoint boxTransform(org2.x, org2.y + dy);
                auto& style = box.m_style;
#ifdef _LUA
                box.Paint(origin, boxTransform, 4);
#else
                box.Paint(origin, boxTransform);
#endif
                const DWORD opacity = MulDiv(255 - style.alpha[3], 255 - alpha, 255);
                const DWORD colors[4] = {DWORD(revcolor(style.colors[3])) | (opacity << 24), DWORD(-1), 0, 0};
                style.mod_grad.fadalpha = alpha;
                style.mod_grad.paintOffsetY = dy;
                style.mod_grad.paintGroup = box.m_scrollGroup;
                style.mod_grad.subpixx = origin.x & 7;
                style.mod_grad.subpixy = origin.y & 7;
                const auto drawBox = [&](CRect& clip) {
                    auto visible = box.RubyClip(clip, origin.x, origin.y);
                    bbox2 |= box.Draw(spd, visible, pAlphaMask, origin.x, origin.y, colors, true, false, 3,
                        style.mod_grad, mod_vc, style.mod_blendMode, false, false);
                };
                if (s->m_clipInverse)
                    for (auto& clip : iclipRect) drawBox(clip);
                else drawBox(clipRect);
            }
        }
        paintDecoration(false);
#endif
        pos = s->GetHeadPosition();
        while(pos)
        {
            CLine* l = s->GetNext(pos);

            p.x = s->LineLeft(*l, org.x);

#ifdef _VSMOD // patch m006. moveable vector clip
            if(s->m_clipInverse)
            {
                bbox2 |= l->PaintShadow(spd, iclipRect[0], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintShadow(spd, iclipRect[1], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintShadow(spd, iclipRect[2], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintShadow(spd, iclipRect[3], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
            }
            else
            {
                bbox2 |= l->PaintShadow(spd, clipRect, pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
            }
#else
            if(s->m_clipInverse)
            {
                bbox2 |= l->PaintShadow(spd, iclipRect[0], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintShadow(spd, iclipRect[1], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintShadow(spd, iclipRect[2], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintShadow(spd, iclipRect[3], pAlphaMask, p, org2, eventTime, alpha);
            }
            else
            {
                bbox2 |= l->PaintShadow(spd, clipRect, pAlphaMask, p, org2, eventTime, alpha);
            }
#endif
            p.y += l->m_ascent + l->m_descent;
        }

        p = p2;

        pos = s->GetHeadPosition();
        while(pos)
        {
            CLine* l = s->GetNext(pos);

            p.x = s->LineLeft(*l, org.x);

#ifdef _VSMOD // patch m006. moveable vector clip
            if(s->m_clipInverse)
            {
                bbox2 |= l->PaintOutline(spd, iclipRect[0], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintOutline(spd, iclipRect[1], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintOutline(spd, iclipRect[2], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintOutline(spd, iclipRect[3], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
            }
            else
            {
                bbox2 |= l->PaintOutline(spd, clipRect, pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
            }
#else
            if(s->m_clipInverse)
            {
                bbox2 |= l->PaintOutline(spd, iclipRect[0], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintOutline(spd, iclipRect[1], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintOutline(spd, iclipRect[2], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintOutline(spd, iclipRect[3], pAlphaMask, p, org2, eventTime, alpha);
            }
            else
            {
                bbox2 |= l->PaintOutline(spd, clipRect, pAlphaMask, p, org2, eventTime, alpha);
            }
#endif
            p.y += l->m_ascent + l->m_descent;
        }

        p = p2;

        pos = s->GetHeadPosition();
        while(pos)
        {
            CLine* l = s->GetNext(pos);

            p.x = s->LineLeft(*l, org.x);

#ifdef _VSMOD // patch m006. moveable vector clip
            if(s->m_clipInverse)
            {
                bbox2 |= l->PaintBody(spd, iclipRect[0], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintBody(spd, iclipRect[1], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintBody(spd, iclipRect[2], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
                bbox2 |= l->PaintBody(spd, iclipRect[3], pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
            }
            else
            {
                bbox2 |= l->PaintBody(spd, clipRect, pAlphaMask, p, org2, eventTime, alpha, mod_vc, rt);
            }
#else
            if(s->m_clipInverse)
            {
                bbox2 |= l->PaintBody(spd, iclipRect[0], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintBody(spd, iclipRect[1], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintBody(spd, iclipRect[2], pAlphaMask, p, org2, eventTime, alpha);
                bbox2 |= l->PaintBody(spd, iclipRect[3], pAlphaMask, p, org2, eventTime, alpha);
            }
            else
            {
                bbox2 |= l->PaintBody(spd, clipRect, pAlphaMask, p, org2, eventTime, alpha);
            }
#endif
            p.y += l->m_ascent + l->m_descent;
        }
#ifdef _VSMOD
        paintDecoration(true);
        if (s->m_hasModernDrawing)
        {
            p = p2;
            for (auto lines = s->GetHeadPosition(); lines;)
            {
                auto* line = s->GetNext(lines);
                p.x = s->LineLeft(*line, org.x);
                int pen = p.x;
                for (auto words = line->GetHeadPosition(); words;)
                {
                    auto* word = line->GetNext(words);
                    const auto* group = dynamic_cast<const ModernDrawingGroup*>(word);
                    if (group)
                    {
                        const CPoint at = group->LayoutPosition(CPoint(pen - group->bounds.left,
                            p.y + line->m_ascent - group->m_ascent - group->bounds.top));
                        for (const auto& component : *group->components)
                        {
                            const auto draw = [&] {
                                std::shared_ptr<const DrawingKnockout> mask;
                                if (component.knockout)
                                {
                                    const auto& style = component.knockout->m_style;
                                    const int scroll = ScrollOffset(*component.knockout);
                                    const CPoint origin = at + style.mod_jitter.getOffset(rt) -
                                        CSize(style.mod_horizontalSpace, style.mod_verticalSpace - scroll);
                                    const CPoint transform(org2.x, org2.y + scroll);
#ifdef _LUA
                                    component.knockout->Paint(origin, transform, 1);
#else
                                    component.knockout->Paint(origin, transform);
#endif
                                    mask = component.knockout->CopyDrawingKnockout(origin);
                                }
                                const DrawingKnockoutScope knockout(std::move(mask));
                                const auto drawPass = [&](auto method) {
                                    if (s->m_clipInverse)
                                        for (auto& clip : iclipRect)
                                            bbox2 |= (component.line.get()->*method)(spd, clip, pAlphaMask, at, org2, eventTime, alpha, mod_vc, rt);
                                    else
                                        bbox2 |= (component.line.get()->*method)(spd, clipRect, pAlphaMask, at, org2, eventTime, alpha, mod_vc, rt);
                                };
                                drawPass(&CLine::PaintShadow);
                                drawPass(&CLine::PaintOutline);
                                drawPass(&CLine::PaintBody);
                            };
                            if (component.knockout && !IsCapturingOverlays())
                            {
                                OverlayDrawList commands;
                                {
                                    const OverlayCaptureScope capture(commands);
                                    draw();
                                }
                                commands.Blend();
                            }
                            else draw();
                        }
                    }
                    pen += word->m_width;
                }
                p.y += line->m_ascent + line->m_descent;
            }
        }
#endif
        return bbox2;
        };
#ifdef _VSMOD
        if (s->m_paintSegments || paintFade.amount > 0)
        {
            bool collectSegments = s->m_paintSegments != 0;
#ifdef _LUA
            // A Lua pixel callback can read the destination during the draw.
            if (collectSegments && (hasExternalLua || m_doOverrideStyle))
                collectSegments = !HasLuaPixelHandler(*s);
#endif
            auto paintExtended = [=]() mutable {
                const OverlayPaintScope context(paintFade, s->m_scalex, s->m_scaley);
                if (!collectSegments || IsCapturingOverlays())
                    return paint();
                OverlayDrawList overlays;
                CRect bounds;
                {
                    const OverlayCaptureScope capture(overlays);
                    bounds = paint();
                }
                overlays.Blend();
                return bounds;
            };
            if (parallel)
                compositions.push_back({std::move(paintExtended), entry});
            else
            {
                bbox2 |= paintExtended();
                clearLuaData(entry);
            }
            continue;
        }
#endif
        if (parallel)
            compositions.push_back({std::move(paint), entry});
        else
        {
            bbox2 |= paint();
            clearLuaData(entry);
        }
    }
    if (parallel)
        finishEvents(captureOverlays);

    bbox = bbox2;

    return (subs.GetCount() && !bbox2.IsRectEmpty()) ? S_OK : S_FALSE;
}
catch (const std::bad_alloc&)
{
    Deinit();
    return E_OUTOFMEMORY;
}
catch (...)
{
    Deinit();
    return E_FAIL;
}

// IPersist

STDMETHODIMP CRenderedTextSubtitle::GetClassID(CLSID* pClassID)
{
    return pClassID ? *pClassID = __uuidof(this), S_OK : E_POINTER;
}

// ISubStream

STDMETHODIMP_(int) CRenderedTextSubtitle::GetStreamCount()
{
    return(1);
}

STDMETHODIMP CRenderedTextSubtitle::GetStreamInfo(int iStream, WCHAR** ppName, LCID* pLCID)
{
    USES_CONVERSION;
    if(iStream != 0) return E_INVALIDARG;

    if(ppName)
    {
        if(!(*ppName = (WCHAR*)CoTaskMemAlloc((m_name.GetLength() + 1) * sizeof(WCHAR))))
            return E_OUTOFMEMORY;

        wcscpy(*ppName, CStringW(m_name));

        if(pLCID)
        {
            *pLCID = ISO6391ToLcid(W2A(*ppName));
            if(*pLCID == 0)
                *pLCID = ISO6392ToLcid(W2A(*ppName));
        }
    }

    return S_OK;
}

STDMETHODIMP_(int) CRenderedTextSubtitle::GetStream()
{
    return(0);
}

STDMETHODIMP CRenderedTextSubtitle::SetStream(int iStream)
{
    return iStream == 0 ? S_OK : E_FAIL;
}

STDMETHODIMP CRenderedTextSubtitle::Reload()
{
    CFileStatus s;
    if(!CFile::GetStatus(m_path, s)) return E_FAIL;
    return !m_path.IsEmpty() && Open(m_path, DEFAULT_CHARSET) ? S_OK : E_FAIL;
}
