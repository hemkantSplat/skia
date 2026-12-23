// CPU raster drawing split over the pool's threads.
//   scenes      prints a hash per scene; it is the same for any library, thread count and threshold
//   concurrent  draws every scene from eight threads at once (the thread sanitizer run)
//   shared-tile an uncached picture shader is rasterised once per draw
//   triangles   one draw of many different triangles equals a draw each, and a clip that cuts a
//               shape into strips gives the pixels of the whole shape
//   limit       small draws start no thread, and many callers at once share one pool's size
//   measure     microseconds per draw by area; run with CF_RASTER_THREADS=1 and without, on a library
//               built with -DSK_RASTER_PARALLEL_MIN_PIXELS=1 -DSK_RASTER_PARALLEL_MIN_TRIANGLES=1
#include "include/core/SkBitmap.h"
#include "include/core/SkBlendMode.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkGraphics.h"
#include "include/core/SkImage.h"
#include "include/core/SkImageGenerator.h"
#include "include/core/SkMesh.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkPicture.h"
#include "include/core/SkPictureRecorder.h"
#include "include/core/SkRRect.h"
#include "include/core/SkSurface.h"
#include "include/core/SkVertices.h"
#include "include/effects/SkGradient.h"
#include "include/effects/SkImageFilters.h"
#include "include/effects/SkRuntimeEffect.h"
#if __has_include("src/core/SkRasterPool.h")
    #include "src/core/SkRasterPool.h"
    #define HAS_RASTER_POOL 1
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// Linked with -Wl,--wrap=pthread_create, RASTER_TEST_THREADS says how many threads the system grants.
#if defined(RASTER_TEST_WRAP_PTHREAD)
#include <cerrno>
#include <pthread.h>
extern "C" int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
extern "C" int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attributes,
                                     void* (*start)(void*), void* context) {
    static std::atomic<int> left{std::atoi(std::getenv("RASTER_TEST_THREADS"))};
    return left-- > 0 ? __real_pthread_create(thread, attributes, start, context) : EAGAIN;
}
#endif

namespace {
constexpr int kSize = 512;

SkImageInfo image_info(int width, int height, SkColorType type = kRGBA_8888_SkColorType) {
    return SkImageInfo::Make(width, height, type, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
}

sk_sp<SkShader> gradient(float length) {
    const SkPoint line[] = {{0, 0}, {length, length * .6f}};
    const SkColor4f colors[] = {{1, .2f, 0, 1}, {0, .5f, 1, .3f}, {.9f, 1, .1f, .8f}};
    return SkShaders::LinearGradient(line, SkGradient({colors, SkTileMode::kMirror}, {}));
}

sk_sp<SkShader> heavy_shader() {
    static const auto [effect, error] = SkRuntimeEffect::MakeForShader(SkString(
            "half4 main(float2 p) { float v = 0; float2 q = p * .03;"
            "  for (int i = 0; i < 6; ++i) {"
            "    q = float2(q.x * 1.6 - q.y * 1.2, q.x * 1.2 + q.y * 1.6);"
            "    v += abs(sin(q.x) + cos(q.y) + fract(q.x * .7) + floor(q.y) * .01) / float(i + 1); }"
            "  return half4(fract(v), fract(v * .7), fract(v * .3), 1); }"));
    if (!effect) {
        std::fprintf(stderr, "%s", error.c_str());
        std::exit(1);
    }
    return effect->makeShader(nullptr, {});
}

sk_sp<SkImage> checker(int size) {
    SkBitmap bitmap;
    bitmap.allocPixels(image_info(size, size));
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            *bitmap.getAddr32(x, y) = 0xff000000u | (x * 37 % 256) | (y * 91 % 256) << 8 | (x * y % 256) << 16;
        }
    }
    bitmap.setImmutable();
    return bitmap.asImage();
}

SkMesh particles(int count, float size, float spread) {
    using Attribute = SkMeshSpecification::Attribute;
    using Varying = SkMeshSpecification::Varying;
    static const auto spec = [] {
        const Attribute attributes[] = {
            {Attribute::Type::kFloat2, 0, SkString("corner")},
            {Attribute::Type::kFloat3, 0, SkString("place"), Attribute::Rate::kInstance}};
        const Varying varyings[] = {{Varying::Type::kFloat2, SkString("uv")}};
        return SkMeshSpecification::Make(
                attributes, sizeof(SkPoint), varyings,
                SkString("Varyings main(const Attributes a) { Varyings v; v.uv = a.corner;"
                         "  v.position = a.place.xy + a.corner * a.place.z; return v; }"),
                SkString("float2 main(const Varyings v, out half4 color) {"
                         "  half d = half(max(0, 1 - length(v.uv)));"
                         "  color = half4(half2(v.uv * .5 + .5) * d, d, d); return v.position; }"),
                SkColorSpace::MakeSRGB(), kPremul_SkAlphaType, 3 * sizeof(float)).specification;
    }();
    const SkPoint corners[] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    std::vector<float> places;
    for (int i = 0; i < count; ++i) {
        places.insert(places.end(), {std::fmod(i * 73.31f, spread), std::fmod(i * 41.77f, spread), size});
    }
    const SkMesh::Instances instances{
        SkMeshes::MakeVertexBuffer(places.data(), places.size() * sizeof(float)), 0, size_t(count)};
    return SkMesh::Make(spec, SkMesh::Mode::kTriangleStrip,
                        SkMeshes::MakeVertexBuffer(corners, sizeof(corners)), std::size(corners), 0,
                        nullptr, {}, SkRect::MakeWH(spread, spread), &instances).mesh;
}

sk_sp<SkVertices> grid(int cells, float size, bool colors, bool texture) {
    std::vector<SkPoint> positions, coordinates;
    std::vector<SkColor> tints;
    std::vector<uint16_t> indices;
    for (int y = 0; y <= cells; ++y) {
        for (int x = 0; x <= cells; ++x) {
            const float bend = ((x * 7 + y * 5) % 11 - 5) * size / cells * .06f;
            positions.push_back({x * size / cells + bend, y * size / cells - bend});
            coordinates.push_back({x * 9.f, y * 7.f});
            tints.push_back(SkColorSetARGB(255 - x * 7, x * 40 % 256, y * 60 % 256, 128));
        }
    }
    for (int y = 0; y < cells; ++y) {
        for (int x = 0; x < cells; ++x) {
            const uint16_t at = y * (cells + 1) + x, below = at + cells + 1;
            indices.insert(indices.end(), {at, uint16_t(at + 1), below, uint16_t(at + 1), below,
                                           uint16_t(below + 1)});
        }
    }
    return SkVertices::MakeCopy(SkVertices::kTriangles_VertexMode, positions.size(), positions.data(),
                                texture ? coordinates.data() : nullptr, colors ? tints.data() : nullptr,
                                indices.size(), indices.data());
}

SkPaint paint_with(sk_sp<SkShader> shader, bool antiAlias = true) {
    SkPaint paint;
    paint.setAntiAlias(antiAlias);
    paint.setShader(std::move(shader));
    return paint;
}

// Take several values in a braced list: only there is the order the same with every compiler.
struct Random {
    uint32_t seed;
    float operator()(float low, float high) {
        seed = seed * 1664525u + 1013904223u;
        return low + (high - low) * (seed >> 8) / 16777216.f;
    }
};

using Draw = std::function<void(SkCanvas*)>;
struct Scene { std::string name; Draw draw; SkColorType type = kRGBA_8888_SkColorType; };

std::vector<Scene> scenes() {
    std::vector<Scene> all;
    const SkRect big = SkRect::MakeLTRB(3.3f, 7.7f, 501.4f, 498.6f);
    for (auto [name, type] : {std::pair{"8888", kRGBA_8888_SkColorType}, {"f16", kRGBA_F16_SkColorType}}) {
        const std::string suffix = std::string(" ") + name;
        all.push_back({"paint" + suffix, [](SkCanvas* c) { c->drawPaint(paint_with(gradient(300))); }, type});
        all.push_back({"rect" + suffix, [=](SkCanvas* c) { c->drawRect(big, paint_with(heavy_shader())); }, type});
        all.push_back({"hard rect" + suffix,
                       [=](SkCanvas* c) { c->drawRect(big, paint_with(gradient(200), false)); }, type});
        all.push_back({"clipped rect" + suffix, [=](SkCanvas* c) {
            c->clipRRect(SkRRect::MakeRectXY(SkRect::MakeLTRB(20.5f, 9, 480, 470.2f), 90, 60), true);
            c->clipPath(SkPathBuilder().addCircle(250, 250, 90).detach(), SkClipOp::kDifference, true);
            c->drawRect(big, paint_with(heavy_shader()));
        }, type});
        for (bool antiAlias : {false, true}) {
            all.push_back({std::string("region clipped rect") + (antiAlias ? " aa" : "") + suffix, [=](SkCanvas* c) {
                for (int y = 10; y < 500; y += 61) {
                    c->clipPath(SkPathBuilder().addCircle(6, y, 21).addCircle(498, y + 9, 25).detach(),
                                SkClipOp::kDifference, false);
                }
                c->drawRect(big, paint_with(gradient(200), antiAlias));
            }, type});
        }
        all.push_back({"shader clip" + suffix, [=](SkCanvas* c) {
            c->clipShader(gradient(150));
            c->drawRect(big, paint_with(heavy_shader()));
        }, type});
        for (bool colors : {false, true}) {
            for (bool texture : {false, true}) {
                all.push_back({std::string("vertices") + (colors ? " colors" : "") +
                               (texture ? " texture" : "") + suffix, [=](SkCanvas* c) {
                    c->drawVertices(grid(12, 480, colors, texture), SkBlendMode::kModulate,
                                    paint_with(checker(64)->makeShader(SkTileMode::kRepeat, SkTileMode::kMirror,
                                                                       SkSamplingOptions(SkFilterMode::kLinear))));
                }, type});
            }
        }
        all.push_back({"wide vertices" + suffix, [](SkCanvas* c) {
            c->scale(1, .15f);
            c->drawVertices(grid(9, 500, true, true), SkBlendMode::kScreen, paint_with(gradient(80)));
        }, type});
        all.push_back({"particles" + suffix, [](SkCanvas* c) {
            c->drawMesh(particles(900, 21, 500), SkBlender::Mode(SkBlendMode::kSrc), paint_with(gradient(200)));
        }, type});
        all.push_back({"perspective particles" + suffix, [](SkCanvas* c) {
            SkMatrix tilt;
            tilt.setAll(1, .1f, 0, .05f, 1, 0, .0004f, .0006f, 1);
            c->concat(tilt);
            c->drawMesh(particles(200, 25, 500), SkBlender::Mode(SkBlendMode::kSrc), paint_with(gradient(200)));
        }, type});
        for (float sigma : {1.4f, 9.f, 70.f}) {
            all.push_back({"blur " + std::to_string(int(sigma)) + suffix, [=](SkCanvas* c) {
                SkPaint paint = paint_with(gradient(90));
                paint.setImageFilter(SkImageFilters::Blur(sigma, sigma * .7f, nullptr));
                c->drawRect(SkRect::MakeLTRB(90, 80, 420, 400), paint);
            }, type});
        }
    }

    // A strip of a clip with gaps can hold a single covered row, and scan converters may treat one row
    // or column in their own way.
    const auto pale = [] {
        const SkPoint line[] = {{0, 0}, {512, 512}};
        const SkColor4f colors[] = {{1, .98f, 1, 1}, {.97f, 1, .99f, 1}};
        return SkShaders::LinearGradient(line, SkGradient({colors, SkTileMode::kClamp}, {}));
    };
    all.push_back({"gapped clip rect", [=](SkCanvas* c) {
        c->clear(SK_ColorBLACK);
        c->clipPath(SkPathBuilder().addRect(SkRect::MakeLTRB(10, 20, 500, 201))
                                   .addRect(SkRect::MakeLTRB(10, 259, 500, 500)).detach(), true);
        c->drawRect(SkRect::MakeLTRB(20.5f, 5, 480.5f, 505), paint_with(pale()));
    }});
    for (int seed = 1; seed <= 120; ++seed) {
        const std::string name = "random clip " + std::to_string(seed) + " ";
        const auto clip = [=](SkCanvas* c) {
            Random random{uint32_t(seed)};
            SkPathBuilder path;
            for (int i = 0, parts = 2 + seed % 5; i < parts; ++i) {
                // Every third part is a sliver of a row or a column.
                const float left = random(-9, 400), top = random(-9, 460);
                const float width = i % 3 == 2 ? random(.3f, 3) : random(30, 500);
                const float height = i % 3 == 1 ? random(.3f, 3) : random(8, 240);
                SkRect part = SkRect::MakeXYWH(left, top, width, height);
                if (seed % 2) part = SkRect::Make(part.round());
                if (i % 4 == 3) path.addOval(part); else path.addRect(part);
            }
            c->clear(SK_ColorBLACK);
            c->clipPath(path.detach(), seed % 4 != 0);
        };
        Random random{uint32_t(seed) * 77};
        const SkRect rect{random(-5, 60), random(-5, 60), random(300, 520), random(400, 520)};
        const auto add = [&](const char* kind, Draw draw) {
            all.push_back({name + kind, [=](SkCanvas* c) { clip(c); draw(c); }});
        };
        add("aa rect", [=](SkCanvas* c) { c->drawRect(rect, paint_with(pale())); });
        add("rect", [=](SkCanvas* c) { c->drawRect(rect, paint_with(pale(), false)); });
        add("paint", [=](SkCanvas* c) { c->drawPaint(paint_with(pale())); });
        add("turned rect", [=](SkCanvas* c) { c->rotate(4); c->drawRect(rect, paint_with(pale())); });
        add("rounded rect", [=](SkCanvas* c) { c->drawRRect(SkRRect::MakeRectXY(rect, 30, 20), paint_with(pale())); });
        add("vertices", [=](SkCanvas* c) {
            c->drawVertices(grid(9, 480, true, true), SkBlendMode::kModulate, paint_with(pale()));
        });
        add("mesh", [=](SkCanvas* c) {
            c->drawMesh(particles(300, 33, 500), SkBlender::Mode(SkBlendMode::kSrc), paint_with(pale()));
        });
        add("blur", [=](SkCanvas* c) {
            SkPaint paint = paint_with(pale());
            paint.setImageFilter(SkImageFilters::Blur(5, 3, nullptr));
            c->drawRect(rect, paint);
        });
    }

    // Coordinates no int holds. Splitting must not change what the unsplit draw gives.
    for (float far : {2e4f, 1e5f, 3e9f, 1e30f, std::numeric_limits<float>::max()}) {
        const std::string suffix = " " + std::to_string(far);
        all.push_back({"far rect" + suffix, [=](SkCanvas* c) {
            c->drawRect(SkRect::MakeLTRB(-far, 10.4f, far, 300.6f), paint_with(gradient(300)));
        }});
        all.push_back({"far triangles" + suffix, [=](SkCanvas* c) {
            const SkPoint points[] = {{10, 10}, {far, 200}, {40, 480}, {-far, 30}, {400, -far}, {300, 505},
                                      {20.5f, 30}, {440, 70}, {200, 470}, {far, far}, {far * .9f, far},
                                      {far, far * .9f}};
            c->drawVertices(SkVertices::MakeCopy(SkVertices::kTriangles_VertexMode, std::size(points),
                                                 points, nullptr, nullptr),
                            SkBlendMode::kModulate, paint_with(heavy_shader()));
        }});
        all.push_back({"far particles" + suffix, [=](SkCanvas* c) {
            c->drawMesh(particles(300, 30, 500), SkBlender::Mode(SkBlendMode::kSrc), paint_with(gradient(99)));
            c->drawMesh(particles(70, far, 500), SkBlender::Mode(SkBlendMode::kSrc), paint_with(gradient(99)));
        }});
    }
    return all;
}

uint64_t draw_and_hash(const Scene& scene) {
    auto surface = SkSurfaces::Raster(image_info(kSize, kSize, scene.type));
    surface->getCanvas()->clear(SK_ColorLTGRAY);
    scene.draw(surface->getCanvas());
    SkPixmap pixels;
    surface->peekPixels(&pixels);
    uint64_t hash = 1469598103934665603u;
    for (int y = 0; y < pixels.height(); ++y) {
        const auto* row = static_cast<const uint8_t*>(pixels.addr(0, y));
        for (size_t i = 0; i < pixels.info().minRowBytes(); ++i) hash = (hash ^ row[i]) * 1099511628211u;
    }
    return hash;
}

int concurrent() {
    const auto all = scenes();
    std::vector<uint64_t> expected;
    for (const Scene& scene : all) expected.push_back(draw_and_hash(scene));
    std::atomic<int> different{0};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (size_t i = 0; i < all.size(); ++i) {
                const size_t at = (i * 5 + t * 7) % all.size();
                if (draw_and_hash(all[at]) != expected[at]) {
                    std::printf("DIFFER %s on thread %zu\n", all[at].name.c_str(), t);
                    ++different;
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    std::printf("%zu scenes on 8 threads, %d differ\n", all.size(), different.load());
    return different ? 1 : 0;
}

// With no resource cache an image decodes every time the picture that holds it is rasterised.
std::atomic<int> gDecodes{0};
class CountingImage : public SkImageGenerator {
public:
    CountingImage() : SkImageGenerator(image_info(64, 64)) {}
    bool onGetPixels(const SkImageInfo& info, void* pixels, size_t rowBytes, const Options&) override {
        ++gDecodes;
        return checker(64)->readPixels(nullptr, SkPixmap(info, pixels, rowBytes), 0, 0);
    }
};

int shared_tile() {
    SkGraphics::SetResourceCacheTotalByteLimit(0);
    SkPictureRecorder recorder;
    recorder.beginRecording(100, 100)->drawImage(
            SkImages::DeferredFromGenerator(std::make_unique<CountingImage>()), 7, 9);
    const auto picture = recorder.finishRecordingAsPicture();
    const auto shader = [&] {
        return picture->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, SkFilterMode::kLinear);
    };
    const std::vector<Scene> draws = {
        {"paint", [&](SkCanvas* c) { c->drawPaint(paint_with(shader())); }},
        {"rect", [&](SkCanvas* c) { c->drawRect(SkRect::MakeWH(500, 500), paint_with(shader())); }},
        {"vertices", [&](SkCanvas* c) {
            c->drawVertices(grid(12, 480, true, true), SkBlendMode::kModulate, paint_with(shader()));
        }},
    };
    int failures = 0;
    for (const Scene& scene : draws) {
        for (int i = 0; i < 20; ++i) {
            gDecodes = 0;
            draw_and_hash(scene);
            if (gDecodes != 1) {
                std::printf("%s rasterised its picture %d times\n", scene.name.c_str(), gDecodes.load());
                ++failures;
                break;
            }
        }
    }
    std::printf("shared tile: %d failures\n", failures);
    return failures ? 1 : 0;
}

struct Corner { SkPoint at, uv; float tint[4]; };

SkMesh corner_mesh(SkSpan<const Corner> corners) {
    using Attribute = SkMeshSpecification::Attribute;
    using Varying = SkMeshSpecification::Varying;
    static const auto spec = [] {
        const Attribute attributes[] = {
            {Attribute::Type::kFloat2, offsetof(Corner, at), SkString("at")},
            {Attribute::Type::kFloat2, offsetof(Corner, uv), SkString("uv")},
            {Attribute::Type::kFloat4, offsetof(Corner, tint), SkString("tint")}};
        const Varying varyings[] = {{Varying::Type::kFloat2, SkString("uv")},
                                    {Varying::Type::kHalf4, SkString("tint")}};
        return SkMeshSpecification::Make(
                attributes, sizeof(Corner), varyings,
                SkString("Varyings main(const Attributes a) { Varyings v; v.position = a.at;"
                         "  v.uv = a.uv; v.tint = half4(a.tint); return v; }"),
                SkString("float2 main(const Varyings v, out half4 color) {"
                         "  color = half4(v.tint.rgb * v.tint.a, v.tint.a); return v.uv; }"),
                SkColorSpace::MakeSRGB(), kPremul_SkAlphaType).specification;
    }();
    return SkMesh::Make(spec, SkMesh::Mode::kTriangles,
                        SkMeshes::MakeVertexBuffer(corners.data(), corners.size_bytes()), corners.size(),
                        0, nullptr, {}, SkRect::MakeWH(kSize, kSize)).mesh;
}

sk_sp<SkVertices> corner_vertices(SkSpan<const Corner> corners) {
    std::vector<SkPoint> at, uv;
    std::vector<SkColor> tints;
    for (const Corner& corner : corners) {
        at.push_back(corner.at);
        uv.push_back(corner.uv);
        tints.push_back(SkColor4f{corner.tint[0], corner.tint[1], corner.tint[2], corner.tint[3]}.toSkColor());
    }
    return SkVertices::MakeCopy(SkVertices::kTriangles_VertexMode, at.size(), at.data(), uv.data(), tints.data());
}

std::vector<uint32_t> draw_pixels(const Draw& draw) {
    std::vector<uint32_t> pixels(kSize * kSize);
    auto surface = SkSurfaces::WrapPixels(image_info(kSize, kSize), pixels.data(), kSize * 4);
    surface->getCanvas()->clear(SK_ColorLTGRAY);
    draw(surface->getCanvas());
    return pixels;
}

int triangles() {
    int failures = 0;
    Random random{7};
    const auto check = [&](const std::string& name, const std::vector<uint32_t>& got,
                           const std::vector<uint32_t>& wanted) {
        size_t different = 0;
        for (size_t i = 0; i < got.size(); ++i) different += got[i] != wanted[i];
        if (different) {
            std::printf("DIFFER %s: %zu pixels\n", name.c_str(), different);
            ++failures;
        }
    };

    // Flat triangles invite a pipeline to fold their value; each must still show its own.
    for (bool flat : {true, false}) {
        std::vector<Corner> corners;
        constexpr int kCells = 16, kCell = kSize / kCells;
        for (int i = 0; i < kCells * kCells; ++i) {
            const float x = i % kCells * kCell, y = i / kCells * kCell;
            const Corner first{{}, {random(0, 60), random(0, 60)},
                               {random(0, 1), random(0, 1), random(0, 1), random(.3f, .9f)}};
            for (SkPoint at : {SkPoint{x, y}, {x + 1.4f * kCell, y + 3}, {x + 5, y + 1.3f * kCell}}) {
                Corner corner = first;
                corner.at = at;
                if (!flat) {
                    corner.uv += {random(5, 60), random(5, 60)};
                    corner.tint[i % 3] = random(0, 1);
                }
                corners.push_back(corner);
            }
        }
        for (SkBlendMode mode : {SkBlendMode::kModulate, SkBlendMode::kDst, SkBlendMode::kSrc}) {
            const SkPaint paint = paint_with(checker(64)->makeShader(
                    SkTileMode::kRepeat, SkTileMode::kRepeat, SkSamplingOptions(SkFilterMode::kLinear)));
            const auto mesh = [&](SkCanvas* c, SkSpan<const Corner> part) {
                c->drawMesh(corner_mesh(part), SkBlender::Mode(mode), paint);
            };
            const auto vertices = [&](SkCanvas* c, SkSpan<const Corner> part) {
                c->drawVertices(corner_vertices(part), mode, paint);
            };
            for (auto [kind, draw] : {std::pair<const char*, std::function<void(SkCanvas*, SkSpan<const Corner>)>>
                                      {"mesh", mesh}, {"vertices", vertices}}) {
                const std::string name = std::string(kind) + (flat ? " flat " : " varying ") + SkBlendMode_Name(mode);
                const auto together = draw_pixels([&](SkCanvas* c) { draw(c, corners); });
                check(name, together, draw_pixels([&](SkCanvas* c) {
                    for (size_t i = 0; i < corners.size(); i += 3) draw(c, SkSpan(corners).subspan(i, 3));
                }));
                int same = 0;
                for (int i = 1; i < kCells * kCells; ++i) {
                    const auto inside = [&](int cell) {
                        return together[(cell / kCells * kCell + 9) * kSize + cell % kCells * kCell + 10];
                    };
                    same += inside(i) == inside(i - 1);
                }
                std::printf("%s: %d of %d neighbours look alike\n", name.c_str(), same, kCells * kCells - 1);
                if (same > 5) ++failures;
            }
        }
    }

    // A strip clip cuts the shape at whole rows or columns.
    int cuts = 0;
    for (int i = 0; i < 400; ++i) {
        const float reach = i % 4 == 0 ? 6000 : 300;
        std::vector<Corner> corners(3);
        for (Corner& corner : corners) {
            corner = {{random(256 - reach, 256 + reach), random(256 - reach, 256 + reach)},
                      {random(0, 200), random(0, 200)}, {random(0, 1), random(0, 1), random(0, 1), .7f}};
        }
        const SkRect rect{random(-9, 250), random(-9, 250), random(251, 520), random(251, 520)};
        const bool columns = i % 2, softClip = i % 3 == 0, regionClip = i % 3 == 1;
        // AntiFillRect rounds a rect of one row or column differently, so the library cuts rects into
        // strips of at least 8, and draws an anti-aliased one whole under any clip but a rect.
        SkIRect area = rect.roundOut();
        area.intersect(SkIRect::MakeWH(kSize, kSize));
        const int rectLength = columns ? area.width() : area.height();
        const int rectStrips = std::clamp(rectLength / 8, 1, 1 + i % 60);
        const int thickness = 1 + static_cast<int>(random(0, 60));
        for (bool antiAlias : {false, true}) {
            const SkPaint paint = paint_with(gradient(130), antiAlias);
            const auto compare = [&](const char* kind, bool soft, bool region, int start, int length, int strips,
                                     const Draw& shape) {
                const auto clip = [&](SkCanvas* c) {
                    if (soft || region) {
                        c->clipPath(SkPathBuilder().addCircle(250.3f, 160.2f, 141.7f)
                                                   .addRect(SkRect::MakeLTRB(30, 311, 470.4f, 312))
                                                   .addRect(SkRect::MakeLTRB(90, 340, 91, 480))
                                                   .addOval(SkRect::MakeLTRB(130, 350.5f, 505, 490)).detach(), soft);
                    }
                };
                const auto whole = draw_pixels([&](SkCanvas* c) { clip(c); shape(c); });
                check(std::string("cut ") + kind + " " + std::to_string(i) + (antiAlias ? " aa" : ""),
                      draw_pixels([&](SkCanvas* c) {
                    clip(c);
                    for (int strip = 0; strip < strips; ++strip) {
                        const int from = start + length * strip / strips, to = start + length * (strip + 1) / strips;
                        SkAutoCanvasRestore restore(c, true);
                        c->clipIRect(columns ? SkIRect::MakeLTRB(from, 0, to, kSize)
                                             : SkIRect::MakeLTRB(0, from, kSize, to));
                        shape(c);
                    }
                }), whole);
                cuts += strips > 1 && whole != draw_pixels([](SkCanvas*) {});
            };
            compare("mesh", softClip, regionClip, 0, kSize, 1 + kSize / thickness, [&](SkCanvas* c) {
                c->drawMesh(corner_mesh(corners), SkBlender::Mode(SkBlendMode::kModulate), paint);
            });
            compare("vertices", softClip, regionClip, 0, kSize, 1 + kSize / thickness, [&](SkCanvas* c) {
                c->drawVertices(corner_vertices(corners), SkBlendMode::kModulate, paint);
            });
            compare("rect", softClip && !antiAlias, regionClip && !antiAlias, columns ? area.left() : area.top(), rectLength, rectStrips,
                    [&](SkCanvas* c) { c->drawRect(rect, paint); });
        }
    }
    std::printf("triangles: %d cut shapes drew something, %d failures\n", cuts, failures);
    return failures || cuts < 1500 ? 1 : 0;
}

int threads_now() {
    int threads = -1;
#if defined(__linux__)
    if (FILE* status = std::fopen("/proc/self/status", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), status) && std::sscanf(line, "Threads: %d", &threads) != 1) {}
        std::fclose(status);
    }
#endif
    return threads;
}

int limit() {
#if defined(HAS_RASTER_POOL)
    int failures = 0;
#if SK_RASTER_PARALLEL_MIN_PIXELS > 60000 && SK_RASTER_PARALLEL_MIN_TRIANGLES > 100
    const int before = threads_now();
    draw_and_hash({"", [](SkCanvas* c) {
        c->drawVertices(grid(2, 90, true, true), SkBlendMode::kModulate, paint_with(gradient(80)));
        c->drawMesh(particles(9, 20, 500), SkBlender::Mode(SkBlendMode::kSrc), paint_with(gradient(80)));
        c->drawRect(SkRect::MakeWH(100, 100), paint_with(gradient(80)));
        SkPaint paint = paint_with(gradient(80));
        paint.setImageFilter(SkImageFilters::Blur(3, 3, nullptr));
        c->drawRect(SkRect::MakeWH(50, 50), paint);
    }});
    std::printf("threads before and after small draws: %d, %d\n", before, threads_now());
    failures += threads_now() != before;
#endif

    // Callers join one by one and every strip waits, so what each was granted can be counted. Two
    // threads a job until `size` are drawing makes size / 2 helpers; later callers draw alone.
    struct Nothing {};
    const auto prepare = [](Nothing&) { return true; };
    const int size = skcpu::RasterPoolWorkers() + 1;
    std::atomic<int> helpers{0}, callersIn{0}, strips{0};
    std::atomic<bool> release{false};
    std::vector<std::thread> callers;
    for (int t = 0; t < 2 * size; ++t) {
        callers.emplace_back([&] {
            const auto caller = std::this_thread::get_id();
            std::atomic<bool> entered{false};
            skcpu::RasterParallel<Nothing>(2, prepare, [&](Nothing&, int) {
                ++strips;
                if (std::this_thread::get_id() != caller) ++helpers;
                else if (!entered.exchange(true)) ++callersIn;
                while (!release) std::this_thread::sleep_for(std::chrono::microseconds(100));
            });
        });
        while (callersIn <= t) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));  // for a helper to wake
    }
    const int held = helpers;
    release = true;
    for (auto& caller : callers) caller.join();
    std::printf("pool %d, callers %d, helpers %d of %d, strips %d of %d\n", size, 2 * size, held, size / 2,
                strips.load(), 4 * size);
    failures += held != size / 2 || strips != 4 * size;

    // Every strip still runs once when callers come and go together.
    strips = 0;
    callers.clear();
    for (int t = 0; t < 2 * size; ++t) {
        callers.emplace_back([&] {
            for (int i = 0; i < 50; ++i) {
                skcpu::RasterParallel<Nothing>(64, prepare, [&](Nothing&, int) { ++strips; });
            }
        });
    }
    for (auto& caller : callers) caller.join();
    failures += strips != 2 * size * 50 * 64;
    std::printf("limit: strips %d of %d, %d failures\n", strips.load(), 2 * size * 50 * 64, failures);
    return failures ? 1 : 0;
#else
    std::puts("SKIPPED: this library has no raster pool");
    return 77;
#endif
}

void measure() {
    struct Kind { const char* name; std::function<Draw(int)> draw; };
    const auto image = checker(256);
    const Kind kinds[] = {
        {"gradient rect", [](int size) -> Draw {
            return [paint = paint_with(gradient(200)), size](SkCanvas* c) {
                c->drawRect(SkRect::MakeWH(size, size), paint);
            };
        }},
        {"image rect", [&](int size) -> Draw {
            return [paint = paint_with(image->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat,
                                                         SkSamplingOptions(SkFilterMode::kLinear))), size](SkCanvas* c) {
                c->drawRect(SkRect::MakeWH(size, size), paint);
            };
        }},
        {"heavy rect", [](int size) -> Draw {
            return [paint = paint_with(heavy_shader()), size](SkCanvas* c) {
                c->drawRect(SkRect::MakeWH(size, size), paint);
            };
        }},
        {"image vertices", [&](int size) -> Draw {
            return [paint = paint_with(image->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat,
                                                         SkSamplingOptions(SkFilterMode::kLinear))),
                    quad = grid(1, size, false, true)](SkCanvas* c) {
                c->drawVertices(quad, SkBlendMode::kDst, paint);
            };
        }},
        {"blur", [](int size) -> Draw {
            SkPaint paint = paint_with(gradient(200));
            paint.setImageFilter(SkImageFilters::Blur(6, 6, SkTileMode::kClamp, nullptr, SkRect::MakeWH(size, size)));
            return [paint, size](SkCanvas* c) { c->drawRect(SkRect::MakeWH(size, size), paint); };
        }},
    };
    auto time = [](const Draw& draw) {
        auto surface = SkSurfaces::Raster(image_info(kSize, kSize));
        double best = 1e30;
        for (int batch = 0; batch < 15; ++batch) {
            const auto start = std::chrono::steady_clock::now();
            int draws = 0;
            double elapsed = 0;
            do {
                draw(surface->getCanvas());
                ++draws;
                elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
            } while (elapsed < 4000);
            best = std::min(best, elapsed / draws);
        }
        return best;
    };
    for (const Kind& kind : kinds) {
        for (int size : {32, 48, 64, 96, 128, 181, 256, 362, 512}) {
            std::printf("%s\t%d\t%.2f\n", kind.name, size * size, time(kind.draw(size)));
        }
    }
    for (int count : {1, 4, 8, 16, 32, 64, 128, 256, 512, 2048}) {
        const SkMesh mesh = particles(count, 5, 500);
        std::printf("particles\t%d\t%.2f\n", count, time([&](SkCanvas* c) {
            c->drawMesh(mesh, SkBlender::Mode(SkBlendMode::kSrc), paint_with(gradient(200)));
        }));
    }
}
}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
#if defined(HAS_RASTER_POOL)
    SkGraphics::Init();  // cfsk does this now; before the pool it drew with the SSE2 stages.
#endif
    if (mode == "scenes") {
        for (const Scene& scene : scenes()) {
            std::printf("%016llx %s\n", static_cast<unsigned long long>(draw_and_hash(scene)), scene.name.c_str());
        }
        return 0;
    }
    if (mode == "concurrent") return concurrent();
    if (mode == "shared-tile") return shared_tile();
    if (mode == "triangles") return triangles();
    if (mode == "limit") return limit();
    if (mode == "measure") {
        measure();
        return 0;
    }
    std::fputs("usage: raster_parallel scenes|concurrent|shared-tile|triangles|limit|measure\n", stderr);
    return 2;
}
