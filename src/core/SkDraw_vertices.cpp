/*
 * Copyright 2017 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "include/core/SkAlphaType.h"
#include "include/core/SkBlendMode.h"
#include "include/core/SkBlender.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkColorType.h"
#include "include/core/SkData.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkPoint.h"
#include "include/core/SkPoint3.h"
#include "include/core/SkRect.h"
#include "include/core/SkRefCnt.h"
#include "include/core/SkScalar.h"
#include "include/core/SkShader.h"
#include "include/core/SkSurfaceProps.h"
#include "include/core/SkTypes.h"
#include "include/core/SkVertices.h"
#include "include/private/SkFloatingPoint.h"
#include "include/private/SkTo.h"
#include "src/core/SkArenaAlloc.h"
#include "src/core/SkBlenderBase.h"
#include "src/core/SkColorData.h"
#include "src/core/SkConvertPixels.h"
#include "src/core/SkCoreBlitters.h"
#include "src/core/SkDraw.h"
#include "src/core/SkRasterClip.h"
#include "src/core/SkRasterPool.h"
#include "src/core/SkScan.h"
#include "src/core/SkSurfacePriv.h"
#include "src/core/SkVertState.h"
#include "src/core/SkVerticesPriv.h"
#include "src/shaders/SkShaderBase.h"
#include "src/shaders/SkTransformShader.h"
#include "src/shaders/SkTriColorShader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

class SkBlitter;

std::optional<SkMatrix> texture_to_matrix(const VertState& state, const SkPoint verts[],
                                          const SkPoint texs[]) {
    SkPoint src[3], dst[3];

    src[0] = verts[state.f0];
    src[1] = verts[state.f1];
    src[2] = verts[state.f2];
    dst[0] = texs[state.f0];
    dst[1] = texs[state.f1];
    dst[2] = texs[state.f2];
    return SkMatrix::PolyToPoly(src, dst);
}

// Convert the SkColors into float colors. The conversion depends on some conditions:
// - If the pixmap has a dst colorspace, we have to be "color-correct".
//   Do we map into dst-colorspace before or after we interpolate?
// - We have to decide when to apply per-color alpha (before or after we interpolate)
//
// For now, we will take a simple approach, but recognize this is just a start:
// - convert colors into dst colorspace before interpolation (matches gradients)
// - apply per-color alpha before interpolation (matches old version of vertices)
//
static SkPMColor4f* convert_colors(const SkColor src[],
                                   int count,
                                   SkColorSpace* deviceCS,
                                   SkArenaAlloc* alloc,
                                   bool skipColorXform) {
    SkPMColor4f* dst = alloc->makeArray<SkPMColor4f>(count);

    // Passing `nullptr` for the destination CS effectively disables color conversion.
    auto dstCS = skipColorXform ? nullptr : sk_ref_sp(deviceCS);
    SkImageInfo srcInfo = SkImageInfo::Make(
            count, 1, kBGRA_8888_SkColorType, kUnpremul_SkAlphaType, SkColorSpace::MakeSRGB());
    SkImageInfo dstInfo =
            SkImageInfo::Make(count, 1, kRGBA_F32_SkColorType, kPremul_SkAlphaType, dstCS);
    SkAssertResult(SkConvertPixels(dstInfo, dst, 0, srcInfo, src, 0));
    return dst;
}

static bool compute_is_opaque(const SkColor colors[], int count) {
    uint32_t c = ~0;
    for (int i = 0; i < count; ++i) {
        c &= colors[i];
    }
    return SkColorGetA(c) == 0xFF;
}

static void fill_triangle_2(const VertState& state, SkBlitter* blitter, const SkRasterClip& rc,
                            const SkPoint dev2[]) {
    SkPoint tmp[] = {
        dev2[state.f0], dev2[state.f1], dev2[state.f2]
    };
    SkScan::FillTriangle(tmp, rc, blitter);
}

static constexpr int kMaxClippedTrianglePointCount = 4;
static void fill_triangle_3(const VertState& state, SkBlitter* blitter, const SkRasterClip& rc,
                            const SkPoint3 dev3[]) {
    // Compute the crossing point (across zero) for the two values, expressed as a
    // normalized 0...1 value. If curr is 0, returns 0. If next is 0, returns 1.
    auto computeT = [](float curr, float next) {
        // Check that 0 is between next and curr.
        SkASSERT((next <= 0 && 0 < curr) || (curr <= 0 && 0 < next));
        float t = curr / (curr - next);
        SkASSERT(0 <= t && t <= 1);
        return t;
    };

    auto lerp = [](SkPoint3 curr, SkPoint3 next, float t) {
        return curr + t * (next - curr);
    };

    constexpr float tol = 0.05f;
    // tol is the nudge away from zero, to keep the numerics nice.
    // Think of it as our near-clipping-plane (or w-plane).
    auto clip = [&](SkPoint3 curr, SkPoint3 next) {
        // Return the point between curr and next where the fZ value crosses tol.
        // To be (really) perspective correct, we should be computing based on 1/Z, not Z.
        // For now, this is close enough (and faster).
        return lerp(curr, next, computeT(curr.fZ - tol, next.fZ - tol));
    };

    // Clip a triangle (based on its homogeneous W values), and return the projected polygon.
    // Since we only clip against one "edge"/plane, the max number of points in the clipped
    // polygon is 4.
    auto clipTriangle = [&](SkPoint dst[], const int idx[3], const SkPoint3 pts[]) -> int {
        SkPoint3 outPoints[kMaxClippedTrianglePointCount];
        SkPoint3* outP = outPoints;

        for (int i = 0; i < 3; ++i) {
            int curr = idx[i];
            int next = idx[(i + 1) % 3];
            if (pts[curr].fZ > tol) {
                *outP++ = pts[curr];
                if (pts[next].fZ <= tol) { // curr is IN, next is OUT
                    *outP++ = clip(pts[curr], pts[next]);
                }
            } else {
                if (pts[next].fZ > tol) { // curr is OUT, next is IN
                    *outP++ = clip(pts[curr], pts[next]);
                }
            }
        }

        const int count = SkTo<int>(outP - outPoints);
        SkASSERT(count == 0 || count == 3 || count == 4);
        for (int i = 0; i < count; ++i) {
            float scale = sk_ieee_float_divide(1.0f, outPoints[i].fZ);
            dst[i].set(outPoints[i].fX * scale, outPoints[i].fY * scale);
        }
        return count;
    };

    SkPoint tmp[kMaxClippedTrianglePointCount];
    int idx[] = { state.f0, state.f1, state.f2 };
    if (int n = clipTriangle(tmp, idx, dev3)) {
        // TODO: SkScan::FillConvexPoly(tmp, n, ...);
        SkASSERT(n == 3 || n == 4);
        SkScan::FillTriangle(tmp, rc, blitter);
        if (n == 4) {
            tmp[1] = tmp[2];
            tmp[2] = tmp[3];
            SkScan::FillTriangle(tmp, rc, blitter);
        }
    }
}

static void fill_triangle(const VertState& state, SkBlitter* blitter, const SkRasterClip& rc,
                          const SkPoint dev2[], const SkPoint3 dev3[]) {
    if (dev3) {
        fill_triangle_3(state, blitter, rc, dev3);
    } else {
        fill_triangle_2(state, blitter, rc, dev2);
    }
}

namespace skcpu {
// SkScan::FillTriangle clips anything larger geometrically, which moves edges when the clip is a strip.
static bool fits_strips(const SkRect& devBounds) {
    constexpr float kLimit = SK_MaxS16 >> 1;
    return SkRect::MakeLTRB(-kLimit, -kLimit, kLimit, kLimit).contains(devBounds);
}

// About how many pixels a triangle fills inside `area`.
static int64_t covered_pixels(const SkRect& bounds, const SkIRect& area) {
    SkRect inside = SkRect::Make(area);
    return inside.intersect(bounds) ? static_cast<int64_t>(inside.width() * inside.height() / 2) : 0;
}

// Strips of `area` and, in draw order, the triangles that reach each one.
struct TriangleStrips {
    TriangleStrips(const SkIRect& area, bool columns)
            : fArea(area)
            , fColumns(columns)
            , fIds(columns ? RasterStripCount(area.width(), 16)
                           : RasterStripCount(area.height(), 8)) {}

    int count() const { return static_cast<int>(fIds.size()); }
    SkIRect strip(int i) const { return RasterStrip(fArea, this->count(), i, fColumns); }

    // `bounds` passed fits_strips, so it converts to int; the extra pixel each way covers rounding.
    void add(int id, const SkRect& bounds) {
        const int start = fColumns ? fArea.left() : fArea.top();
        const int length = fColumns ? fArea.width() : fArea.height();
        const int first = static_cast<int>(std::floor(fColumns ? bounds.fLeft : bounds.fTop)) - 1;
        const int end = static_cast<int>(std::ceil(fColumns ? bounds.fRight : bounds.fBottom)) + 1;
        for (int i = static_cast<int>(static_cast<int64_t>(std::max(first - start, 0)) * this->count() / length);
             i < this->count() && (fColumns ? this->strip(i).left() : this->strip(i).top()) < end;
             ++i) {
            fIds[i].push_back(id);
        }
    }

    const SkIRect fArea;
    const bool fColumns;
    std::vector<std::vector<int>> fIds;
};

void Draw::drawFixedVertices(const SkVertices* vertices,
                             sk_sp<SkBlender> blender,
                             const SkPaint& paint,
                             const SkMatrix& ctmInverse,
                             const SkPoint* dev2,
                             const SkPoint3* dev3,
                             SkArenaAlloc* outerAlloc,
                             bool skipColorXform) const {
    SkVerticesPriv info(vertices->priv());

    const int vertexCount = info.vertexCount();
    const int indexCount = info.indexCount();
    const SkPoint* positions = info.positions();
    const SkPoint* texCoords = info.texCoords();
    const uint16_t* indices = info.indices();
    const SkColor* colors = info.colors();

    SkShader* paintShader = paint.getShader();

    if (paintShader) {
        if (!texCoords) {
            texCoords = positions;
        }
    } else {
        texCoords = nullptr;
    }

    bool blenderIsDst = false;
    // We can simplify things for certain blend modes. This is for speed, and SkShader_Blend
    // itself insists we don't pass kSrc or kDst to it.
    if (std::optional<SkBlendMode> bm = as_BB(blender)->asBlendMode(); bm.has_value() && colors) {
        switch (*bm) {
            case SkBlendMode::kSrc:
                colors = nullptr;
                break;
            case SkBlendMode::kDst:
                blenderIsDst = true;
                texCoords = nullptr;
                paintShader = nullptr;
                break;
            default: break;
        }
    }

    // There is a paintShader iff there is texCoords.
    SkASSERT((texCoords != nullptr) == (paintShader != nullptr));

    // Explicit texture coords can't contain perspective - only the CTM can.
    const bool usePerspective = fCTM->hasPerspective();

    SkPMColor4f* dstColors = nullptr;
    bool colorsAreOpaque = false;
    if (colors) {
        dstColors =
                convert_colors(colors, vertexCount, fDst.colorSpace(), outerAlloc, skipColorXform);
        colorsAreOpaque = compute_is_opaque(colors, vertexCount);
    }

    // Combines per-vertex colors with 'shader' using 'blender'.
    auto applyShaderColorBlend = [&](SkShader* shader,
                                     SkTriColorShader* triColorShader) -> sk_sp<SkShader> {
        if (!colors) {
            return sk_ref_sp(shader);
        }
        if (blenderIsDst) {
            return sk_ref_sp(triColorShader);
        }
        sk_sp<SkShader> shaderWithWhichToBlend;
        if (!shader) {
            // When there is no shader then the blender applies to the vertex colors and opaque
            // paint color.
            shaderWithWhichToBlend = SkShaders::Color(paint.getColor4f().makeOpaque(), nullptr);
        } else {
            shaderWithWhichToBlend = sk_ref_sp(shader);
        }
        return SkShaders::Blend(blender,
                                sk_ref_sp(triColorShader),
                                std::move(shaderWithWhichToBlend));
    };

    // If there are separate texture coords then we need to insert a transform shader to update
    // a matrix derived from each triangle's coords. In that case we will fold the CTM into
    // each update and use an identity matrix.
    const bool useTransformShader = texCoords && texCoords != positions;
    const SkMatrix* ctm = useTransformShader ? &SkMatrix::I() : fCTM;
    SkSurfaceProps props = SkSurfacePropsCopyOrDefault(fProps);

    // One thread's blitter, and the shaders it reads that change with every triangle.
    struct Filler {
        SkSTArenaAlloc<4096> alloc;
        SkTriColorShader* triColorShader = nullptr;
        SkTransformShader* transformShader = nullptr;
        SkPaint paint;
        SkBlitter* blitter = nullptr;
    };
    auto prepare = [&](Filler& filler) {
        SkShader* shader = paintShader;
        if (colors) {
            filler.triColorShader =
                    filler.alloc.make<SkTriColorShader>(colorsAreOpaque, usePerspective);
        }
        if (useTransformShader) {
            shader = filler.transformShader =
                    filler.alloc.make<SkTransformShader>(*as_SB(paintShader), usePerspective);
        }
        filler.paint = paint;
        filler.paint.setShader(applyShaderColorBlend(shader, filler.triColorShader));
        filler.blitter = SkCreateRasterPipelineBlitter(fDst,
                                                       filler.paint,
                                                       *ctm,
                                                       &filler.alloc,
                                                       fRC->clipShader(),
                                                       props,
                                                       SkRect::MakeEmpty());
        return filler.blitter != nullptr;
    };
    auto fill = [&](Filler& filler, const VertState& state, const SkRasterClip& clip) {
        if (filler.triColorShader && !filler.triColorShader->update(ctmInverse, positions, dstColors,
                                                                    state.f0, state.f1, state.f2)) {
            return;
        }

        std::optional<SkMatrix> localM;
        if (!filler.transformShader ||
            ((localM = texture_to_matrix(state, positions, texCoords)) &&
             filler.transformShader->update(SkMatrix::Concat(*localM, ctmInverse)))) {
            fill_triangle(state, filler.blitter, clip, dev2, dev3);
        }
    };

    VertState state(vertexCount, indices, indexCount);
    VertState::Proc vertProc = state.chooseProc(info.mode());

    if (paintShader && dev2) {
        const SkRect bounds = SkRect::BoundsOrEmpty({dev2, static_cast<size_t>(vertexCount)});
        SkIRect area = bounds.roundOut();
        const auto boundsOf = [&](int f0, int f1, int f2) {
            const SkPoint corners[] = {dev2[f0], dev2[f1], dev2[f2]};
            return SkRect::BoundsOrEmpty(corners);
        };
        int64_t covered = 0;
        size_t count = 0;
        if (fits_strips(bounds) && area.intersect(fRC->getBounds())) {
            VertState each(vertexCount, indices, indexCount);
            for (; vertProc(&each); ++count) {
                covered += covered_pixels(boundsOf(each.f0, each.f1, each.f2), area);
            }
        }
        if (RasterWorthSplittingTriangles(covered, count)) {
            TriangleStrips strips(area, area.width() > 2 * area.height());
            std::vector<std::array<int, 3>> triangles;
            triangles.reserve(count);
            VertState each(vertexCount, indices, indexCount);
            while (vertProc(&each)) {
                strips.add(static_cast<int>(triangles.size()), boundsOf(each.f0, each.f1, each.f2));
                triangles.push_back({each.f0, each.f1, each.f2});
            }
            RasterParallel<Filler>(strips.count(), prepare, [&](Filler& filler, int i) {
                SkRasterClip clip(*fRC);
                clip.op(strips.strip(i), SkClipOp::kIntersect);
                VertState triangle(vertexCount, indices, indexCount);
                for (int id : strips.fIds[i]) {
                    triangle.f0 = triangles[id][0];
                    triangle.f1 = triangles[id][1];
                    triangle.f2 = triangles[id][2];
                    fill(filler, triangle, clip);
                }
            });
            return;
        }
    }

    Filler filler;
    if (!prepare(filler)) {
        return;
    }
    while (vertProc(&state)) {
        fill(filler, state, *fRC);
    }
}

void Draw::drawVertices(const SkVertices* vertices,
                        sk_sp<SkBlender> blender,
                        const SkPaint& paint,
                        bool skipColorXform) const {
    SkVerticesPriv info(vertices->priv());
    const size_t vertexCount = info.vertexCount();
    const size_t indexCount = info.indexCount();

    // abort early if there is nothing to draw
    if (vertexCount < 3 || (indexCount > 0 && indexCount < 3) || fRC->isEmpty()) {
        return;
    }
    auto ctmInv = fCTM->invert();
    if (!ctmInv) {
        return;
    }

    constexpr size_t kDefVertexCount = 16;
    constexpr size_t kOuterSize = sizeof(SkTriColorShader) +
                                  (2 * sizeof(SkPoint) + sizeof(SkColor4f)) * kDefVertexCount;
    SkSTArenaAlloc<kOuterSize> outerAlloc;

    SkPoint*  dev2 = nullptr;
    SkPoint3* dev3 = nullptr;

    if (fCTM->hasPerspective()) {
        dev3 = outerAlloc.makeArray<SkPoint3>(vertexCount);
        fCTM->mapPointsToHomogeneous({dev3, vertexCount}, {info.positions(), vertexCount});
        // similar to the bounds check for 2d points (below)
        if (!SkIsFinite((const SkScalar*)dev3, vertexCount * 3)) {
            return;
        }
    } else {
        dev2 = outerAlloc.makeArray<SkPoint>(vertexCount);
        fCTM->mapPoints({dev2, vertexCount}, {info.positions(), vertexCount});

        if (SkRect::BoundsOrEmpty({dev2, vertexCount}).isEmpty()) {
            return;
        }
    }

    this->drawFixedVertices(
            vertices, std::move(blender), paint, *ctmInv, dev2, dev3, &outerAlloc, skipColorXform);
}

void Draw::drawTriangles(SkSpan<const SkPoint> positions,
                         const SkData& uniforms,
                         const std::function<SkPaint(sk_sp<SkData>)>& makePaint,
                         const std::function<void(int, void*)>& writeTriangle) const {
    if (fRC->isEmpty() || !fCTM->invert()) {
        return;
    }
    const SkSurfaceProps props = SkSurfacePropsCopyOrDefault(fProps);

    struct Filler {
        SkSTArenaAlloc<4096> alloc;
        void* uniforms = nullptr;
        SkPaint paint;
        SkBlitter* blitter = nullptr;
    };
    auto prepare = [&](Filler& filler) {
        // The paint's shader owns these bytes and reads them again for every triangle.
        sk_sp<SkData> own = SkData::MakeWithCopy(uniforms.data(), uniforms.size());
        filler.uniforms = own->writable_data();
        filler.paint = makePaint(std::move(own));
        filler.blitter = SkCreateRasterPipelineBlitter(fDst,
                                                       filler.paint,
                                                       *fCTM,
                                                       &filler.alloc,
                                                       fRC->clipShader(),
                                                       props,
                                                       SkRect::MakeEmpty());
        return filler.blitter != nullptr;
    };
    auto fill = [&](Filler& filler, int id, const SkRasterClip& clip,
                    const SkPoint dev2[], const SkPoint3 dev3[]) {
        VertState corners(3, nullptr, 0);
        corners.f0 = 0;
        corners.f1 = 1;
        corners.f2 = 2;
        writeTriangle(id, filler.uniforms);
        fill_triangle(corners, filler.blitter, clip, dev2, dev3);
    };

    const int count = SkToInt(positions.size() / 3);
    if (fCTM->hasPerspective()) {
        Filler filler;
        if (!prepare(filler)) {
            return;
        }
        for (int id = 0; id < count; ++id) {
            SkPoint3 dev3[3];
            fCTM->mapPointsToHomogeneous({dev3, 3}, positions.subspan(3 * id, 3));
            if (SkIsFinite((const SkScalar*)dev3, 3 * 3)) {
                fill(filler, id, *fRC, nullptr, dev3);
            }
        }
        return;
    }

    struct Triangle {
        SkPoint dev2[3];
        int id;
    };
    std::vector<Triangle> visible;
    visible.reserve(count);
    const SkRect clipBounds = SkRect::Make(fRC->getBounds().makeOutset(1, 1));
    SkRect bounds = SkRect::MakeEmpty();
    bool fits = true;
    for (int id = 0; id < count; ++id) {
        Triangle triangle{{}, id};
        fCTM->mapPoints({triangle.dev2, 3}, positions.subspan(3 * id, 3));
        // drawVertices drops an empty triangle too; one outside the clip would fill nothing.
        const SkRect b = SkRect::BoundsOrEmpty(triangle.dev2);
        if (!b.isEmpty() && SkRect::Intersects(b, clipBounds)) {
            visible.push_back(triangle);
            bounds.join(b);
            fits = fits && fits_strips(b);
        }
    }

    SkIRect area = bounds.roundOut();
    int64_t covered = 0;
    for (const Triangle& triangle : visible) {
        covered += covered_pixels(SkRect::BoundsOrEmpty(triangle.dev2), fRC->getBounds());
    }
    if (fits && area.intersect(fRC->getBounds()) &&
        RasterWorthSplittingTriangles(covered, visible.size())) {
        TriangleStrips strips(area, /*columns=*/false);
        for (size_t i = 0; i < visible.size(); ++i) {
            strips.add(static_cast<int>(i), SkRect::BoundsOrEmpty(visible[i].dev2));
        }
        RasterParallel<Filler>(strips.count(), prepare, [&](Filler& filler, int i) {
            SkRasterClip clip(*fRC);
            clip.op(strips.strip(i), SkClipOp::kIntersect);
            for (int index : strips.fIds[i]) {
                fill(filler, visible[index].id, clip, visible[index].dev2, nullptr);
            }
        });
        return;
    }

    Filler filler;
    if (visible.empty() || !prepare(filler)) {
        return;
    }
    for (const Triangle& triangle : visible) {
        fill(filler, triangle.id, *fRC, triangle.dev2, nullptr);
    }
}
}  // namespace skcpu
