// wgpu instance, surface and adapter selection for wgpu_linux.c.
// Vulkan is tried alone first so the EGL/GLES backend stays unloaded; every backend is enabled
// only when no usable Vulkan adapter or surface exists.
#pragma once

#include "wgpu_linux_internal.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { WGPUAdapter adapter; bool done; } AdapterWait;
static void on_adapter(WGPURequestAdapterStatus st, WGPUAdapter a, WGPUStringView msg, void *u1, void *u2) {
    (void)u2; AdapterWait *w = (AdapterWait *)u1;
    if (st == WGPURequestAdapterStatus_Success) w->adapter = a;
    else fprintf(stderr, "wgpu adapter err (%d): %.*s\n", (int)st, (int)msg.length, msg.data ? msg.data : "");
    w->done = true;
}

static WGPUSurface create_surface(WGPUInstance inst, const Gui2LinuxSurfaceDesc *sd) {
    if (!sd || sd->kind == GUI2_LINUX_SURFACE_HEADLESS) return NULL;
    WGPUSurfaceDescriptor sdesc = WGPU_SURFACE_DESCRIPTOR_INIT;
    WGPUSurfaceSourceWaylandSurface wl = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
    WGPUSurfaceSourceXCBWindow xcb = WGPU_SURFACE_SOURCE_XCB_WINDOW_INIT;
    if (sd->kind == GUI2_LINUX_SURFACE_WAYLAND) {
        wl.display = sd->display_or_conn;
        wl.surface = sd->wl_surface;
        sdesc.nextInChain = &wl.chain;
        return wgpuInstanceCreateSurface(inst, &sdesc);
    }
    if (sd->kind == GUI2_LINUX_SURFACE_XCB) {
        xcb.connection = sd->display_or_conn;
        xcb.window = sd->xcb_window;
        sdesc.nextInChain = &xcb.chain;
        return wgpuInstanceCreateSurface(inst, &sdesc);
    }
    return NULL;
}

static WGPUInstance create_instance(WGPUInstanceBackend backends) {
    // Allow Vulkan drivers reporting conformance major version 0 (e.g. development Mesa /
    // Asahi builds) so wgpu does not hide the hardware GPU; WGPU_* env vars still override.
    WGPUInstanceExtras iextras = { 0 };
    iextras.chain.sType = (WGPUSType)WGPUSType_InstanceExtras;
    iextras.backends = backends;
    iextras.flags = WGPUInstanceFlag_Default |
                    WGPUInstanceFlag_AllowUnderlyingNoncompliantAdapter |
                    WGPUInstanceFlag_WithEnv;
    WGPUInstanceDescriptor idesc = WGPU_INSTANCE_DESCRIPTOR_INIT;
    idesc.nextInChain = &iextras.chain;
    return wgpuCreateInstance(&idesc);
}

static WGPUAdapter request_adapter(WGPUInstance inst, WGPUBackendType backend, WGPUSurface surface) {
    WGPURequestAdapterOptions aopts = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    aopts.backendType = backend;
    aopts.compatibleSurface = surface;
    AdapterWait aw = { 0 };
    WGPURequestAdapterCallbackInfo aci = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    aci.mode = WGPUCallbackMode_AllowSpontaneous;
    aci.callback = on_adapter; aci.userdata1 = &aw;
    wgpuInstanceRequestAdapter(inst, &aopts, aci);
    return aw.adapter;
}

// Layout of VkExtensionProperties; the build doesn't require Vulkan headers.
typedef struct { char name[256]; uint32_t spec_version; } SbVkExtension;
typedef int32_t (*SbVkEnumExtensionsFn)(const char *layer, uint32_t *count, SbVkExtension *out);

// Whether the Vulkan loader offers the WSI extension `sd` needs. wgpu enables it whenever it is
// offered, and wgpuInstanceCreateSurface aborts when no enabled backend can make the surface.
static bool vulkan_has_wsi(const Gui2LinuxSurfaceDesc *sd) {
    const char *want = sd->kind == GUI2_LINUX_SURFACE_WAYLAND ? "VK_KHR_wayland_surface"
                     : sd->kind == GUI2_LINUX_SURFACE_XCB     ? "VK_KHR_xcb_surface" : NULL;
    if (!want) return false;
    void *lib = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) lib = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return false;
    SbVkEnumExtensionsFn enum_ext = (SbVkEnumExtensionsFn)dlsym(lib, "vkEnumerateInstanceExtensionProperties");
    bool found = false;
    uint32_t n = 0;
    if (enum_ext && enum_ext(NULL, &n, NULL) == 0 && n > 0) {
        SbVkExtension *exts = (SbVkExtension *)calloc(n, sizeof(SbVkExtension));
        if (exts && enum_ext(NULL, &n, exts) >= 0) { // VK_SUCCESS or VK_INCOMPLETE
            for (uint32_t i = 0; i < n && !found; i++) found = strcmp(exts[i].name, want) == 0;
        }
        free(exts);
    }
    dlclose(lib);
    return found;
}

static void drop_backend(Gui2LinuxGpu *g) {
    if (g->adapter)  { wgpuAdapterRelease(g->adapter);   g->adapter = NULL; }
    if (g->surface)  { wgpuSurfaceRelease(g->surface);   g->surface = NULL; }
    if (g->instance) { wgpuInstanceRelease(g->instance); g->instance = NULL; }
}

static bool open_vulkan(Gui2LinuxGpu *g, const Gui2LinuxSurfaceDesc *surf) {
    g->instance = create_instance(WGPUInstanceBackend_Vulkan);
    if (!g->instance) return false;
    // Probe before creating a surface: without a Vulkan driver that call would abort.
    g->adapter = request_adapter(g->instance, WGPUBackendType_Vulkan, NULL);
    if (!g->adapter) return false;
    if (g->headless) return true;
    if (!vulkan_has_wsi(surf)) return false;
    wgpuAdapterRelease(g->adapter);
    g->adapter = NULL;
    g->surface = create_surface(g->instance, surf);
    if (!g->surface) return false;
    g->adapter = request_adapter(g->instance, WGPUBackendType_Vulkan, g->surface);
    return g->adapter != NULL;
}

// Fill g->instance, g->surface and g->adapter. On failure the caller destroys `g`.
static bool open_backend(Gui2LinuxGpu *g, const Gui2LinuxSurfaceDesc *surf) {
    if (open_vulkan(g, surf)) return true;
    // A surface belongs to the instance that made it, so the fallback instance gets its own.
    drop_backend(g);

    // Fall back to any available backend (e.g. OpenGL ES) on systems without a Vulkan ICD.
    g->instance = create_instance(WGPUInstanceBackend_All);
    if (!g->instance) return false;
    if (!g->headless) {
        g->surface = create_surface(g->instance, surf);
        if (!g->surface) return false;
    }
    g->adapter = request_adapter(g->instance, WGPUBackendType_Undefined, g->surface);
    if (!g->adapter) {
        fprintf(stderr, "switchblade: no Vulkan or OpenGL adapter found; install a Vulkan driver (e.g. mesa-vulkan-drivers)\n");
        return false;
    }
    return true;
}
