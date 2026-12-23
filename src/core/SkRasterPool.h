/* CPU raster threads: every surface in the process shares one pool. */
#ifndef SkRasterPool_DEFINED
#define SkRasterPool_DEFINED

#include "include/core/SkRect.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

// Waking the pool costs about 0.1 ms: that is 65536 pixels of the cheapest shader, or 256 triangles.
// `raster_parallel measure` (modules/cfsk/tests) gives the data; 1 sends every draw to the pool.
#if !defined(SK_RASTER_PARALLEL_MIN_PIXELS)
    #define SK_RASTER_PARALLEL_MIN_PIXELS 65536
#endif
#if !defined(SK_RASTER_PARALLEL_MIN_TRIANGLES)
    #define SK_RASTER_PARALLEL_MIN_TRIANGLES 256
#endif

namespace skcpu {

// Threads that can help the calling thread now: 0 on a pool thread or when none could start. The first
// call starts them, so ask only once a draw is large enough.
int RasterPoolWorkers();
void RasterPoolRun(int participants, void (*fn)(void*), void* ctx);

inline bool RasterWorthSplitting(int64_t pixels) {
    return pixels >= SK_RASTER_PARALLEL_MIN_PIXELS && RasterPoolWorkers() > 0;
}
inline bool RasterWorthSplittingTriangles(int64_t pixels, size_t triangles) {
    return (pixels >= SK_RASTER_PARALLEL_MIN_PIXELS || triangles >= SK_RASTER_PARALLEL_MIN_TRIANGLES) &&
           RasterPoolWorkers() > 0;
}
inline bool RasterWorthSplitting(const SkIRect& area) {
    return RasterWorthSplitting(area.width64() * area.height64());
}

// Strips for `length` rows or columns, none thinner than `thinnest`.
inline int RasterStripCount(int length, int thinnest) {
    const int workers = RasterPoolWorkers();
    return workers == 0 ? 1 : std::clamp(length / thinnest, 1, 3 * (workers + 1));
}
// One of `strips` rows (or columns) of `area`.
inline SkIRect RasterStrip(SkIRect area, int strips, int strip, bool columns = false) {
    const auto edge = [&](int start, int length, int i) {
        return start + static_cast<int>(static_cast<int64_t>(length) * i / strips);
    };
    return columns ? SkIRect::MakeLTRB(edge(area.left(), area.width(), strip), area.top(),
                                       edge(area.left(), area.width(), strip + 1), area.bottom())
                   : SkIRect::MakeLTRB(area.left(), edge(area.top(), area.height(), strip),
                                       area.right(), edge(area.top(), area.height(), strip + 1));
}

/* Calls strip(state, i) once for each i in [0, strips), on the caller and any free pool threads.
   prepare(state) builds one participant's own blitter. The caller's is built before the others start
   and lives until they finish, so an image it rasterised or decoded is there for them to share. A
   participant that cannot prepare takes no strip; returns false if the caller's cannot. */
template <typename State, typename Prepare, typename Strip>
bool RasterParallel(int strips, Prepare&& prepare, Strip&& strip) {
    State first;
    if (!prepare(first)) {
        return false;
    }
    std::atomic<int> next{0};
    std::atomic<bool> firstTaken{false};
    auto work = [&](State& state) {
        for (int i = next.fetch_add(1); i < strips; i = next.fetch_add(1)) {
            strip(state, i);
        }
    };
    auto participate = [&] {
        if (!firstTaken.exchange(true)) {
            work(first);
        } else if (next.load() < strips) {
            State own;
            if (prepare(own)) {
                work(own);
            }
        }
    };
    RasterPoolRun(strips,
                  [](void* ctx) { (*static_cast<decltype(participate)*>(ctx))(); },
                  &participate);
    return true;
}

}  // namespace skcpu

#endif
