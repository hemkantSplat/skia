/* Native Dawn ownership and the single device policy shared by both context routes. */
#ifndef CFSK_DAWN_HOST_H
#define CFSK_DAWN_HOST_H
#include "cfsk_internal.h"
#if defined(__EMSCRIPTEN__)
#include <webgpu/webgpu_cpp.h>
#include <thread>
#else
#include "dawn/native/DawnNative.h"
#endif
#include <atomic>
#include <memory>

namespace cfsk {
enum class DawnValidation { Engine, Enabled };
struct DawnErrors { std::atomic<bool> lost{false}, failed{false}; };
struct DawnDevice {
    std::shared_ptr<DawnErrors> errors = std::make_shared<DawnErrors>();
    std::shared_ptr<void> blob_cache;
#if defined(__EMSCRIPTEN__)
    wgpu::Instance instance;
    size_t browser_budget = 0;
#else
    std::unique_ptr<dawn::native::Instance> instance;
#endif
    wgpu::Adapter adapter;
    cfsk_dawn_adapter_info info{};
    wgpu::Device device;
    wgpu::Queue queue;
};
}
struct cfsk_dawn_host {
    std::shared_ptr<cfsk::DawnDevice> native;
    std::thread::id owner = std::this_thread::get_id();
    wgpu::Surface surface;
    void* hinstance = nullptr;
    void* hwnd = nullptr;
    bool surface_lost = false;
    wgpu::Texture texture;
    wgpu::SurfaceConfiguration config;
    bool suspended = true, suboptimal = false;
};
namespace cfsk {
cfsk_status dawn_host_ready(cfsk_dawn_host* host);
cfsk_context_options dawn_context_options(cfsk_dawn_host* host);
}
#endif
