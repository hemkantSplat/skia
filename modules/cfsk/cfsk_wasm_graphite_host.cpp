/* Browser GPU device admission for single-threaded Graphite. */
#include <webgpu/webgpu.h>
#include "cfsk_dawn_host.h"

static cfsk_status unavailable(const char* name) {
    CFSK_BEGIN;
    return cfsk::unsupported(name);
}

extern "C" cfsk_status cfsk_dawn_host_browser(void* device_pointer, size_t budget, cfsk_dawn_host** output) {
    CFSK_BEGIN; CFSK_OUTPUT(output); CFSK_REQUIRE(device_pointer && budget);
    auto host = std::make_unique<cfsk_dawn_host>();
    host->native = std::make_shared<cfsk::DawnDevice>();
    host->native->device = wgpu::Device(static_cast<WGPUDevice>(device_pointer));
    host->native->queue = host->native->device.GetQueue();
    host->native->instance = wgpu::Instance::Acquire(wgpuCreateInstance(nullptr));
    if (!host->native->instance || !host->native->queue) {
        return cfsk::fail(CFSK_FAILED, "browser WebGPU instance or queue unavailable");
    }
    host->native->browser_budget = budget;
    *output = host.release();
    return CFSK_OK;
}

cfsk_status cfsk::dawn_host_ready(cfsk_dawn_host* host) {
    CFSK_BEGIN; CFSK_REQUIRE(host && host->native && host->owner == std::this_thread::get_id());
    return CFSK_OK;
}

cfsk_context_options cfsk::dawn_context_options(cfsk_dawn_host* host) {
    cfsk_context_options options{};
    options.dawn_instance = host->native->instance.Get();
    options.dawn_device = host->native->device.Get();
    options.dawn_queue = host->native->queue.Get();
    options.internal_samples = 4;
    options.gpu_budget_bytes = host->native->browser_budget;
    return options;
}

cfsk_status cfsk_dawn_host_device(cfsk_dawn_host* host, void** instance, void** device, void** queue) {
    CFSK_BEGIN; CFSK_REQUIRE(instance && device && queue);
    if (auto status = cfsk::dawn_host_ready(host); status != CFSK_OK) return status;
    *instance = host->native->instance.Get();
    *device = host->native->device.Get();
    *queue = host->native->queue.Get();
    return CFSK_OK;
}

cfsk_status cfsk_dawn_host_poll(cfsk_dawn_host* host) { return cfsk::dawn_host_ready(host); }

cfsk_status cfsk_dawn_host_release(cfsk_dawn_host** host) {
    CFSK_BEGIN; CFSK_REQUIRE(host);
    delete *host;
    *host = nullptr;
    return CFSK_OK;
}
cfsk_status cfsk_dawn_adapters(cfsk_dawn_adapter_info* output, size_t capacity, size_t* required) { return unavailable("cfsk_dawn_adapters"); }
cfsk_status cfsk_dawn_host_make_selected(cfsk_bytes choice, cfsk_dawn_host** output) { return unavailable("cfsk_dawn_host_make_selected"); }
cfsk_status cfsk_dawn_host_make_validated(cfsk_bytes choice, cfsk_dawn_host** output) { return unavailable("cfsk_dawn_host_make_validated"); }
cfsk_status cfsk_dawn_host_make_cached(cfsk_bytes choice, void* user,
        cfsk_dawn_cache_load load, cfsk_dawn_cache_store store, cfsk_dawn_cache_release release,
        cfsk_dawn_host** output) { return unavailable("cfsk_dawn_host_make_cached"); }
cfsk_status cfsk_dawn_host_make_win32_selected(void* hinstance, void* hwnd, cfsk_bytes choice,
                                              cfsk_dawn_host** output) { return unavailable("cfsk_dawn_host_make_win32_selected"); }
cfsk_status cfsk_dawn_host_adapter(cfsk_dawn_host* host, cfsk_dawn_adapter_info* output) { return unavailable("cfsk_dawn_host_adapter"); }
cfsk_status cfsk_dawn_host_adopt(cfsk_dawn_host* host) { return unavailable("cfsk_dawn_host_adopt"); }
cfsk_status cfsk_dawn_host_bind_win32(cfsk_dawn_host* device_host, void* hinstance, void* hwnd,
                                     cfsk_dawn_host** output) { return unavailable("cfsk_dawn_host_bind_win32"); }
cfsk_status cfsk_dawn_host_make(cfsk_dawn_host** output) { return unavailable("cfsk_dawn_host_make"); }
cfsk_status cfsk_dawn_host_make_win32(void* hinstance, void* hwnd, cfsk_dawn_host** output) { return unavailable("cfsk_dawn_host_make_win32"); }
cfsk_status cfsk_dawn_host_configure(cfsk_dawn_host* host, uint32_t width, uint32_t height) { return unavailable("cfsk_dawn_host_configure"); }
cfsk_status cfsk_dawn_host_acquire(cfsk_dawn_host* host, void** texture, cfsk_image_info* info) { return unavailable("cfsk_dawn_host_acquire"); }
cfsk_status cfsk_dawn_host_present(cfsk_dawn_host* host) { return unavailable("cfsk_dawn_host_present"); }
