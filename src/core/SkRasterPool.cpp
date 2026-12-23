#include "src/core/SkRasterPool.h"

#include "include/private/SkFeatures.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#if defined(SK_BUILD_FOR_WIN)
    #include "src/core/SkLeanWindows.h"
    #include <process.h>
#elif !defined(__EMSCRIPTEN__)
    #include <pthread.h>
#endif

namespace {

thread_local bool gParticipating = false;

class RasterPool {
public:
    static RasterPool& Get() {
        static RasterPool* pool = new RasterPool();
        return *pool;
    }

    int workers() const { return fWorkers; }

    void run(int participants, void (*fn)(void*), void* ctx) {
        if (gParticipating || fWorkers == 0) {
            fn(ctx);
            return;
        }
        Job job{fn, ctx};
        int granted;
        {
            // Every engine shares these workers, and gets fewer the more engines are drawing.
            std::lock_guard<std::mutex> lock(fMutex);
            granted = std::clamp(fLimit - fDrawing - 1, 0, std::min(participants - 1, fWorkers));
            fDrawing += 1 + granted;
            if (granted > 0) {
                job.openSlots = granted;
                fJobs.push_back(&job);
            }
        }
        if (granted == 1) {
            fWake.notify_one();
        } else if (granted > 1) {
            fWake.notify_all();
        }

        // The caller works too, so a job finishes even when no pool thread is free.
        gParticipating = true;
        fn(ctx);
        gParticipating = false;

        std::unique_lock<std::mutex> lock(fMutex);
        if (granted > 0) {
            fJobs.erase(std::find(fJobs.begin(), fJobs.end(), &job));
            job.done.wait(lock, [&] { return job.running == 0; });
        }
        fDrawing -= 1 + granted;
    }

private:
    struct Job {
        void (*fn)(void*);
        void* ctx;
        int openSlots = 0;
        int running = 0;
        std::condition_variable done;
    };

    RasterPool() {
#if !defined(__EMSCRIPTEN__)
        // CF_RASTER_THREADS is for hosts whose CPU quota the core count does not show.
        const char* asked = std::getenv("CF_RASTER_THREADS");
        const int cores = static_cast<int>(std::thread::hardware_concurrency());
        fLimit = std::max(1, asked ? std::atoi(asked) : std::min(16, cores));
#endif
        while (fWorkers < fLimit - 1 && this->startThread()) {
            ++fWorkers;
        }
        fLimit = fWorkers + 1;  // what callers share is what started
    }

    // std::thread aborts when the system refuses a thread, because Skia builds without exceptions.
    bool startThread() {
#if defined(SK_BUILD_FOR_WIN)
        auto entry = [](void* pool) -> unsigned {
            static_cast<RasterPool*>(pool)->workerLoop();
            return 0;
        };
        const uintptr_t thread = _beginthreadex(nullptr, 0, entry, this, 0, nullptr);
        if (thread == 0) {
            return false;
        }
        CloseHandle(reinterpret_cast<HANDLE>(thread));
        return true;
#elif defined(__EMSCRIPTEN__)
        return false;
#else
        auto entry = [](void* pool) -> void* {
            static_cast<RasterPool*>(pool)->workerLoop();
            return nullptr;
        };
        pthread_t thread;
        if (pthread_create(&thread, nullptr, entry, this) != 0) {
            return false;
        }
        pthread_detach(thread);
        return true;
#endif
    }

    void workerLoop() {
        gParticipating = true;
        std::unique_lock<std::mutex> lock(fMutex);
        for (;;) {
            auto open = std::find_if(fJobs.begin(), fJobs.end(), [](Job* j) { return j->openSlots > 0; });
            if (open == fJobs.end()) {
                fWake.wait(lock);
                continue;
            }
            Job* job = *open;
            job->openSlots--;
            job->running++;
            lock.unlock();
            job->fn(job->ctx);
            lock.lock();
            // Notified under the lock: the caller frees the job as soon as it can take it.
            if (--job->running == 0) {
                job->done.notify_one();
            }
        }
    }

    int fLimit = 1;
    int fWorkers = 0;
    std::mutex fMutex;
    std::condition_variable fWake;
    std::vector<Job*> fJobs;  // guarded by fMutex, as are each job's counts
    int fDrawing = 0;         // guarded by fMutex: callers in run() and the workers granted to them
};

}  // namespace

namespace skcpu {

int RasterPoolWorkers() { return gParticipating ? 0 : RasterPool::Get().workers(); }

void RasterPoolRun(int participants, void (*fn)(void*), void* ctx) {
    if (participants <= 1) {
        fn(ctx);  // without starting the pool
        return;
    }
    RasterPool::Get().run(participants, fn, ctx);
}

}  // namespace skcpu
