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

#pragma once

#include <memory>
#include <array>
#include <map>
#include <vector>
#include "..\SubPic\ISubPic.h"
#ifdef _VSMOD // patch m004. gradient colors
#include "STS.h"
#endif

#ifdef _VSMOD // patch m006. moveable vector clip
class MOD_MOVEVC
{
public:
    // movevc
    bool enable;
    CSize size;
    CPoint pos;

    //CSize canvas;	// canvas size
    CSize spd;		// output canvas size
    CPoint curpos;  // output origin point
    int hfull;		// full height
    byte* alphamask;
    bool isInverse;

    MOD_MOVEVC();

    byte GetAlphaValue(int wx, int wy) const;
    void clear();
};
#endif

#define PT_MOVETONC 0xfe
#define PT_BSPLINETO 0xfc
#define PT_BSPLINEPATCHTO 0xfa

class RasterizerNfo
{
public:
    int w;
    int h;
    int rowOffset = 0;
    int overlayp;
    int pitch;

    int xo;

    DWORD sw[4];
    byte* s;
    byte* src;
    DWORD* dst;
    MOD_BLEND mod_blendMode = BLEND_NORMAL;
};

struct OverlayDrawList;

#ifdef _VSMOD
struct DrawingKnockout
{
    CRect bounds;
    std::vector<BYTE> coverage;
};

class DrawingKnockoutScope
{
    std::shared_ptr<const DrawingKnockout> previous;
public:
    explicit DrawingKnockoutScope(std::shared_ptr<const DrawingKnockout> mask);
    ~DrawingKnockoutScope();
};

struct DecorationSlice
{
    KfxPaint::PaintBoundary left, right;

    bool Contains(int x, int y) const
    {
        const auto value = [=](const KfxPaint::PaintBoundary& p) { return (x + .5) * p.x + (y + .5) * p.y; };
        return (!left.Active() || value(left) >= left.offset) && (!right.Active() || value(right) < right.offset);
    }
};

class DecorationSliceScope
{
    const std::shared_ptr<const DecorationSlice>* previous;
public:
    explicit DecorationSliceScope(const std::shared_ptr<const DecorationSlice>& slice);
    ~DecorationSliceScope();
};
#endif

struct OverlayDraw
{
    CRect bounds;
    RasterizerNfo info;
    bool body;
    BYTE* alphaMask;

#ifdef _VSMOD
    int colorType;
    MOD_GRADIENT gradient;
    MOD_MOVEVC maskPosition;
    const std::map<uint64_t, CRect>* paintSegments = nullptr;
    CRect paintBounds{0, 0, 0, 0};
    KfxPaint::Fade paintFade;
    KfxPaint::PaintBoundary boundary;
    std::shared_ptr<const KfxPaint::ContourField> contour;
    std::shared_ptr<const DrawingKnockout> knockout;
    std::shared_ptr<const DecorationSlice> decorationSlice;
    double paintScaleX = 1, paintScaleY = 1;
    bool reversePaint = false;
    const OverlayDrawList* captureOwner = nullptr;
#else
    int maskPitch;
#endif

    void Blend(int top, int bottom) const;
};

struct OverlayDrawList
{
    std::vector<OverlayDraw> draws;
    // A word can replace its coverage mask between the shadow and outline.
    // Keep earlier phases alive until all bands have read them.
    std::vector<std::unique_ptr<BYTE[]>> retiredMasks;
    std::map<uint64_t, CRect> paintSegments;
#ifdef _VSMOD
    bool hasPositionedAlpha = false;
#endif
    void Blend() const;
};

#ifdef _VSMOD
void BlendCapturedBands(const std::vector<const OverlayDraw*>& draws, int top, int bottom);

class ContourGeometryCache
{
    struct Storage;
    std::unique_ptr<Storage> storage;
    friend class Rasterizer;

public:
    ContourGeometryCache();
    ~ContourGeometryCache();
};

class ContourCacheScope
{
    ContourGeometryCache* previous;

public:
    explicit ContourCacheScope(ContourGeometryCache& cache);
    ~ContourCacheScope();
    ContourCacheScope(const ContourCacheScope&) = delete;
    ContourCacheScope& operator=(const ContourCacheScope&) = delete;
};
#endif

#ifdef _VSMOD
class OverlayPaintScope
{
    const OverlayPaintScope* previous;

public:
    const KfxPaint::Fade fade;
    const double scaleX, scaleY;
    OverlayPaintScope(KfxPaint::Fade fade, double sx, double sy);
    ~OverlayPaintScope();
    OverlayPaintScope(const OverlayPaintScope&) = delete;
    OverlayPaintScope& operator=(const OverlayPaintScope&) = delete;
};

bool IsCapturingOverlays();
#endif

class OverlayCaptureScope
{
    OverlayDrawList* previous;

public:
    explicit OverlayCaptureScope(OverlayDrawList& list);
    ~OverlayCaptureScope();
    OverlayCaptureScope(const OverlayCaptureScope&) = delete;
    OverlayCaptureScope& operator=(const OverlayCaptureScope&) = delete;
};

#if defined (_VSMOD) && defined(_LUA)
class Rasterizer : public CMyLua
#else
class Rasterizer
#endif
{
    bool fFirstSet;
    CPoint firstp, lastp;

protected:
    BYTE* mpPathTypes;
    POINT* mpPathPoints;
    size_t mPathPoints;
    bool CopyPath(const POINT* points, const BYTE* types, size_t count);

private:
    int mWidth, mHeight;

    typedef std::pair<unsigned __int64, unsigned __int64> tSpan;
    typedef std::vector<tSpan> tSpanBuffer;

    tSpanBuffer mOutline;
    tSpanBuffer mWideOutline;
    int mWideBorder;
#ifdef _VSMOD
    struct ContourShapes;
    std::unique_ptr<ContourShapes> m_contourShapes;
    std::shared_ptr<const KfxPaint::ContourField> m_contourField;
    bool m_primaryContour = false;
    void RasterizeContour(int xsub, int ysub);
    struct ContourEdge { LONG x0, y0, x1, y1; unsigned contour; };
    std::unique_ptr<std::vector<ContourEdge>> m_geometricEdges;
    unsigned m_geometricContour = 0;
    bool CreateMiteredRegion(int rx, int ry);
    static void SubtractOutlineSpans(const tSpanBuffer& outer, const tSpanBuffer& inner,
        tSpanBuffer& output, uint64_t offset);
#endif

    struct Edge
    {
        int next;
        int posandflag;
    } *mpEdgeBuffer = nullptr;
    size_t mEdgeHeapSize;
    size_t mEdgeNext;

    size_t* mpScanBuffer = nullptr;

    typedef unsigned char byte;

protected:
    int mPathOffsetX, mPathOffsetY;
    int mOffsetX, mOffsetY;
    int mOverlayWidth, mOverlayHeight;
    byte *mpOverlayBuffer;
    void _TrashPath();

private:
    void _TrashOverlay();
    void _TrashScanBuffers();
    void _ReallocEdgeBuffer(size_t edges);
    void _EvaluateBezier(int ptbase, bool fBSpline);
    void _EvaluateLine(int pt1idx, int pt2idx);
    void _EvaluateLine(int x0, int y0, int x1, int y1);
    static void _OverlapRegion(tSpanBuffer& dst, tSpanBuffer& scratch,
        tSpanBuffer::const_iterator first, tSpanBuffer::const_iterator last, int dx, int dy);
    bool WidenOutlineByRow(int rx, int ry);
public:
#if defined (_VSMOD) && defined(_LUA)
    int     m_entry; // id
    int     m_layer;
    CString LuaRendererHandler;
#endif

    Rasterizer();
    virtual ~Rasterizer();

    bool BeginPath(HDC hdc);
    bool EndPath(HDC hdc);
    bool PartialBeginPath(HDC hdc, bool bClearPath);
    bool PartialEndPath(HDC hdc, long dx, long dy);
    bool ScanConvert(bool geometric = false);
    // Owned by a renderer's text context (one per preparation worker).
    // Each slot admits at most 64 KiB of path and span data.
    class OutlineCache
    {
        friend class Rasterizer;
        struct Entry
        {
            std::vector<POINT> points;
            std::vector<BYTE> types;
            tSpanBuffer fill, border;
            int rx, ry, width, height, offsetX, offsetY;
        };
        struct Slot
        {
            uint64_t lastProbe = 0;
            std::unique_ptr<Entry> entry;
        };
        std::array<Slot, 64> slots{};
    };
    bool PrepareOutline(OutlineCache& cache, int rx, int ry);
    bool CreateWidenedRegion(int borderX, int borderY);
#ifdef _VSMOD
    struct OutlineTarget
    {
        int x, y;
        Rasterizer* mask;
        bool contour;
    };
    void UsePrimaryContour(bool active);
    void PrepareBoxContour(size_t split);
    std::shared_ptr<const DrawingKnockout> CopyDrawingKnockout(CPoint position) const;
    bool CreateOutlineRings(const std::vector<OutlineTarget>& layers, Rasterizer* shadow);
    bool CreateDecorationMask(const Rasterizer& decorated, const Rasterizer& glyphs);
#endif
    void DeleteOutlines();
    bool Rasterize(int xsub, int ysub, int fBlur, double fGaussianBlurX, double fGaussianBlurY,
        bool separateMask = false);
    int getOverlayWidth();
#ifdef _VSMOD // patch m004. gradient colors
    CRect Draw(SubPicDesc& spd, CRect& clipRect, byte* pAlphaMask, int xsub, int ysub, const DWORD* switchpts, bool fBody, bool fBorder, int typ, MOD_GRADIENT& mod_grad, MOD_MOVEVC& mod_vc, MOD_BLEND mod_blendMode, bool reversePaint = false, bool applyPositionedAlpha = true,
        const KfxPaint::PaintBoundary* boundary = nullptr);
#else
    CRect Draw(SubPicDesc& spd, CRect& clipRect, byte* pAlphaMask, int xsub, int ysub, const DWORD* switchpts, bool fBody, bool fBorder);
#endif
    void FillSolidRect(SubPicDesc& spd, int x, int y, int nWidth, int nHeight, DWORD lColor);
};

