#include <limits.h>
#include <psyz.h>
#include <psyz/overlay.h>
#include <psyz/overlay_sdl3_gpu.h>
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include "../internal.h"
#include <SDL3/SDL.h>
#include <webp/decode.h>
#ifdef PE_PS5_GPU_NATIVE
static bool native_quit_in_progress;
static bool native_app_shutdown_requested;
static void (*native_shutdown_callback)(void);
void Psyz_VideoSetShutdownCallback(void (*callback)(void)) {
    native_shutdown_callback = callback;
}
#endif
#include "sdl3_common.h"
#include "rasterizer.h"
static bool headless_renderer;
static bool hidden_gpu_renderer;
#ifdef PE_PS5
static bool ps5_interactive_software;
#endif
static bool UseSoftwareBackend(void);
#define PSYZ_SOFTWARE_ROUTING
static const void* interpolation_packet_current;
#define PSYZ_CAPTURE_INTERPOLATION(v, n)                                       \
    InterpCapture(interpolation_packet_current, v, n)
#include "sdl3_draw.h"

#if defined(_WIN32)
#include "shaders/psx_vert_dxil.h"
#include "shaders/psx_frag_dxil.h"
#include "shaders/clear_vert_dxil.h"
#include "shaders/clear_frag_dxil.h"
#define psx_vert psx_vert_dxil
#define psx_vert_len psx_vert_dxil_len
#define psx_frag psx_frag_dxil
#define psx_frag_len psx_frag_dxil_len
#define clear_vert clear_vert_dxil
#define clear_vert_len clear_vert_dxil_len
#define clear_frag clear_frag_dxil
#define clear_frag_len clear_frag_dxil_len
#elif defined(__APPLE__)
#include "shaders/psx_vert_msl.h"
#include "shaders/psx_frag_msl.h"
#include "shaders/clear_vert_msl.h"
#include "shaders/clear_frag_msl.h"
#define psx_vert psx_vert_msl
#define psx_vert_len psx_vert_msl_len
#define psx_frag psx_frag_msl
#define psx_frag_len psx_frag_msl_len
#define clear_vert clear_vert_msl
#define clear_vert_len clear_vert_msl_len
#define clear_frag clear_frag_msl
#define clear_frag_len clear_frag_msl_len
#else
#include "shaders/psx_vert_spv.h"
#include "shaders/psx_frag_spv.h"
#include "shaders/clear_vert_spv.h"
#include "shaders/clear_frag_spv.h"
#define psx_vert psx_vert_spv
#define psx_vert_len psx_vert_spv_len
#define psx_frag psx_frag_spv
#define psx_frag_len psx_frag_spv_len
#define clear_vert clear_vert_spv
#define clear_vert_len clear_vert_spv_len
#define clear_frag clear_frag_spv
#define clear_frag_len clear_frag_spv_len
#endif

typedef struct {
    int x, y;
} Posi;

#define VRAM_BYTES (VRAM_W * VRAM_H * 4)

static SDL_GPUDevice* device = NULL;
static bool swapchain_ok = false;
static SDL_GPUPresentMode swapchain_present_mode = SDL_GPU_PRESENTMODE_VSYNC;
static int swapchain_window_w, swapchain_window_h;
static SDL_WindowFlags swapchain_window_fullscreen;
static SDL_AtomicInt swapchain_resize_pending;
static bool SDLCALL WatchSwapchainResize(void* userdata, SDL_Event* event) {
    (void)userdata;
    if (event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED && sdl3_window &&
        event->window.windowID == SDL_GetWindowID(sdl3_window))
        SDL_SetAtomicInt(&swapchain_resize_pending, 1);
    return true;
}
/* Sticky until process restart. A failed SDL submission is consumed even when
 * Vulkan fails before queue admission, or after admission during presentation.
 * Never cancel/retry that pointer or destroy its dependency graph. */
static bool gpu_failed, gpu_retirement_uncertain;
static char gpu_first_error[512];
static SDL_GPUCommandBuffer* quarantined_cmd;
static SDL_GPUFence* quarantined_fence;
int Psyz_GpuFailed(void) { return gpu_failed; }
const char* Psyz_GpuFirstError(void) { return gpu_first_error; }
int Psyz_GpuRetirementUncertain(void) { return gpu_retirement_uncertain; }

#ifdef PE_PS5
extern void CPE_GPUTrace(const char*, long long, unsigned long long,
                         unsigned long long) __attribute__((weak));
#define GPU_TRACE(s, r, a, b)                                                  \
    do {                                                                       \
        if (CPE_GPUTrace)                                                      \
            CPE_GPUTrace(s, r, a, b);                                          \
    } while (0)
#else
#define GPU_TRACE(s, r, a, b) ((void)0)
#endif
static bool GpuFail(const char* stage, bool uncertain) {
    gpu_retirement_uncertain |= uncertain;
    if (!gpu_failed) {
        SDL_snprintf(gpu_first_error, sizeof(gpu_first_error), "%s: %s", stage,
                     SDL_GetError());
        gpu_failed = true;
        GPU_TRACE(gpu_first_error, -1, uncertain, 0);
        ERRORF("GPU stopped; first error=%s; retirement_uncertain=%d",
               gpu_first_error, gpu_retirement_uncertain);
        /* Existing SDL event loop receives an explicit terminal request; the
         * public sticky API remains authoritative if event enqueue fails. */
        SDL_Event event = {0};
        event.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&event);
    }
    return false;
}
static SDL_GPUTexture* vram_render = NULL;
static SDL_GPUTexture* rgb24_display = NULL;
static SDL_GPUTexture* presentation_display = NULL;
static Uint32 presentation_width, presentation_height;
static bool display_rgb24;
static bool display_double_height;
static SDL_GPUTexture* vram_sample = NULL;
static SDL_GPUTexture* blend_sample = NULL;
static SDL_GPUTexture* scaled_blend_sample = NULL;
static SDL_GPUSampler* vram_sampler = NULL;
static SDL_GPUTexture* scaled_vram_render = NULL;
/* Physical raster scale; public resolution excludes the SSAA factor. */
static unsigned internal_res = 1;
/* Source-private CPU configuration: independent of GPU resolution/PGXP/HD. */
static unsigned cpu_geometry_scale = 1, cpu_geometry_effective = 1;
static uint64_t cpu_geometry_frames[9], cpu_geometry_reasons[8];
static unsigned cpu_geometry_summaries;
static bool CpuGeometryScaleValid(unsigned s) {
    return s == 1 || s == 2 || s == 4 || s == 6 || s == 8;
}
int Psyz_CpuGeometryAvailable(void);
int Psyz_CpuGeometryConfigure(unsigned scale);
unsigned Psyz_CpuGeometryRequested(void) { return cpu_geometry_scale; }
unsigned Psyz_CpuGeometryEffective(void) { return cpu_geometry_effective; }
uint64_t Psyz_CpuGeometryFrames(unsigned scale) {
    return scale < 9 ? cpu_geometry_frames[scale] : 0;
}
uint64_t Psyz_CpuGeometryFallbacks(unsigned reason) {
    return reason < 8 ? cpu_geometry_reasons[reason] : 0;
}
static void CpuGeometryCount(unsigned effective, unsigned reason) {
    cpu_geometry_effective = effective;
    if (cpu_geometry_frames[effective] != UINT64_MAX)
        ++cpu_geometry_frames[effective];
    if (reason && reason < 8 && cpu_geometry_reasons[reason] != UINT64_MAX)
        ++cpu_geometry_reasons[reason];
    uint64_t total = 0;
    for (unsigned i = 1; i < 9; ++i)
        total += cpu_geometry_frames[i] / 600;
    if (cpu_geometry_summaries < 8 || total >= cpu_geometry_summaries - 7) {
        ++cpu_geometry_summaries;
        INFOF(
            "CPU geometry requested=%u effective=%u frames native=%llu 2=%llu "
            "4=%llu 6=%llu 8=%llu reasons unsupported=%llu bounds=%llu "
            "allocation=%llu page=%llu config=%llu rgb24=%llu empty=%llu; "
            "ordered field materials (2x samples), canonical VRAM textures",
            cpu_geometry_scale, effective,
            (unsigned long long)cpu_geometry_frames[1],
            (unsigned long long)cpu_geometry_frames[2],
            (unsigned long long)cpu_geometry_frames[4],
            (unsigned long long)cpu_geometry_frames[6],
            (unsigned long long)cpu_geometry_frames[8],
            (unsigned long long)cpu_geometry_reasons[1],
            (unsigned long long)cpu_geometry_reasons[2],
            (unsigned long long)cpu_geometry_reasons[3],
            (unsigned long long)cpu_geometry_reasons[4],
            (unsigned long long)cpu_geometry_reasons[5],
            (unsigned long long)cpu_geometry_reasons[6],
            (unsigned long long)cpu_geometry_reasons[7]);
    }
}
static bool antialiasing, set_antialiasing;
static bool model_filtering, set_model_filtering;
static bool sprite_filtering, set_sprite_filtering;
static SDL_GPUTexture* antialias_display;
static Uint32 antialias_width, antialias_height;
static SDL_GPUTexture* prescale_display;
static Uint32 prescale_width, prescale_height;
static unsigned set_internal_res = 1;
static bool geometry_correction = false;
static bool dynamic_lighting = false;
static bool effect_geometry_correction = false;
static bool set_effect_geometry_correction = false;
static bool set_geometry_correction = false;
static unsigned pgxp_trace_budget;
static unsigned long long pgxp_mixed_polygons, pgxp_none_polygons;
static unsigned long long pgxp_valid_polygons, pgxp_fallback_polygons,
    pgxp_nonfinite_polygons;
static SDL_GPUBuffer* vbuf = NULL;
static SDL_GPUBuffer* ibuf = NULL;
static SDL_GPUBuffer* clear_vbuf = NULL;
static SDL_GPUTransferBuffer* vtx_transfer = NULL;
static SDL_GPUTransferBuffer* tex_upload_transfer = NULL;
static SDL_GPUTransferBuffer* tex_download_transfer = NULL;
static SDL_GPUGraphicsPipeline* pipe_tri[BLEND_COUNT];
static SDL_GPUGraphicsPipeline* pipe_clear = NULL;
static SDL_GPUCommandBuffer* pending_cmd = NULL;
/* SDL D3D12 has 2048 sampler descriptors per command buffer. Keep half
 * available for presentation/overlays and never roll its heaps mid-draw. */
static unsigned command_descriptor_limit, command_descriptors;
static bool descriptor_rollover_reported;

static SDL_GPUCommandBuffer* AcquireCmd(void);
static SDL_GPUTexture* GetRenderTarget(void);
static bool SubmitCmdAndWait(void);
static bool InterpEnsureTarget(void);
/* Presentation-only geometry history. Packet pairs belong to the original
 * double buffers; UI packets are deliberately never registered. */
#define INTERP_PAIRS                                                           \
    262144u /* big PC-side models (skins) register one pair per face */
#define INTERP_MAP 1048576u
typedef struct {
    const void* address;
    unsigned pair, serial;
} InterpAddress;
typedef struct {
    const void *a, *b;
    unsigned serial, frame, count;
    bool background;
    uint64_t signature;
    float position[6][3];
} InterpPair;
static InterpAddress interp_addresses[INTERP_MAP], interp_queue[INTERP_MAP];
static InterpPair interp_pairs[INTERP_PAIRS];
static unsigned interp_serial, interp_frame, interp_phase, interp_matches;
static unsigned interp_camera_frame;
static int interp_camera_x, interp_camera_y;
static float interp_camera_half_x, interp_camera_half_y;
static bool interp_camera_previous;
static int interp_next_y = -1;
static bool interpolation_requested;
static bool interpolation_enabled, interp_present_mid, interp_pair_ready;
static SDL_GPUTexture* interpolated_vram;
/* Failed submission/wait is not a completion witness. Retain until idle. */
static SDL_GPUTexture* interp_unwitnessed;
static unsigned interpolated_scale;
static Vertex interpolated_vertices[MAX_VERTEX_COUNT];
static unsigned long long interpolated_present_count;
static bool present_commit_pending, present_commit_mid;
static bool driver_present_pending;
static Uint64 present_window_start;
static unsigned present_window_frames, present_window_mid;
static float actual_present_fps;
float Psyz_GpuGetPresentedFps(void) { return actual_present_fps; }
static void RecordPresentedCommit(void) {
    if (!present_commit_pending)
        return;
    present_commit_pending = false;
    Uint64 now = SDL_GetTicks();
    if (!present_window_start) {
        present_window_start = now;
        return;
    }
    ++present_window_frames;
    if (present_commit_mid)
        ++present_window_mid;
    Uint64 elapsed = now - present_window_start;
    if (elapsed >= 1000) {
        actual_present_fps = 1000.0f * present_window_frames / (float)elapsed;
        INFOF("[Presentation FPS] actual=%.1f midpoint=%.1f requested=%d "
              "effective=%d logic=original elapsed_ms=%llu",
              actual_present_fps, 1000.0f * present_window_mid / (float)elapsed,
              interpolation_requested, interpolation_enabled,
              (unsigned long long)elapsed);
        present_window_start = now;
        present_window_frames = present_window_mid = 0;
    }
}

static unsigned InterpHash(const void* p) {
    uintptr_t n = (uintptr_t)p;
    return (unsigned)(((n >> 2) ^ (n >> 16) ^ (n >> 30)) & (INTERP_MAP - 1));
}
static InterpAddress* InterpFind(InterpAddress* map, const void* p) {
    unsigned h = InterpHash(p);
    for (unsigned i = 0; i < 4; ++i) {
        InterpAddress* e = &map[(h + i) & (INTERP_MAP - 1)];
        if (e->address == p)
            return e;
    }
    return NULL;
}
static void InterpMap(
    InterpAddress* map, const void* p, unsigned pair, unsigned serial) {
    unsigned h = InterpHash(p);
    InterpAddress* e = InterpFind(map, p);
    if (!e) {
        e = &map[h];
        for (unsigned i = 0; i < 4; ++i)
            if (!map[(h + i) & (INTERP_MAP - 1)].address) {
                e = &map[(h + i) & (INTERP_MAP - 1)];
                break;
            }
    }
    *e = (InterpAddress){p, pair, serial};
}
void Psyz_GpuRegisterInterpolationPair(const void* a, const void* b) {
    if (!a || !b)
        return;
    unsigned serial = ++interp_serial;
    if (!serial)
        serial = ++interp_serial;
    unsigned index = serial & (INTERP_PAIRS - 1);
    interp_pairs[index] = (InterpPair){.a = a, .b = b, .serial = serial};
    InterpMap(interp_addresses, a, index, serial);
    InterpMap(interp_addresses, b, index, serial);
}
void Psyz_GpuRegisterInterpolationBackgroundPair(const void* a, const void* b) {
    Psyz_GpuRegisterInterpolationPair(a, b);
    InterpAddress* e = InterpFind(interp_addresses, a);
    if (e && interp_pairs[e->pair].serial == e->serial)
        interp_pairs[e->pair].background = true;
}
void Psyz_GpuEnsureInterpolationPair(const void* a, const void* b) {
    InterpAddress *x = InterpFind(interp_addresses, a),
                  *y = InterpFind(interp_addresses, b);
    if (x && y && x->pair == y->pair && x->serial == y->serial && x->serial &&
        interp_pairs[x->pair].serial == x->serial)
        return;
    Psyz_GpuRegisterInterpolationPair(a, b);
}
void Psyz_GpuEnsureInterpolationBackgroundPair(const void* a, const void* b) {
    Psyz_GpuEnsureInterpolationPair(a, b);
    InterpAddress* e = InterpFind(interp_addresses, a);
    if (e && interp_pairs[e->pair].serial == e->serial)
        interp_pairs[e->pair].background = true;
}
void Psyz_GpuCopyInterpolationPacket(const void* from, const void* to) {
    if (!interpolation_enabled)
        return;
    InterpAddress* e = InterpFind(interp_addresses, from);
    if (e && interp_pairs[e->pair].serial == e->serial)
        InterpMap(interp_queue, to, e->pair, e->serial);
    else {
        e = InterpFind(interp_queue, to);
        if (e)
            e->serial = 0;
    }
}
void Psyz_GpuResetInterpolation(void) {
    for (unsigned i = 0; i < INTERP_PAIRS; ++i)
        interp_pairs[i].frame = 0;
    memset(interp_queue, 0, sizeof(interp_queue));
    interp_pair_ready = false;
    interp_next_y = -1;
    interp_phase = 0;
    interp_present_mid = false;
    interp_matches = 0;
    interp_camera_frame = 0;
    interp_camera_previous = false;
}
void Psyz_GpuClearInterpolationPackets(void) {
    Psyz_GpuResetInterpolation();
    memset(interp_addresses, 0, sizeof(interp_addresses));
    memset(interp_pairs, 0, sizeof(interp_pairs));
}
int Psyz_GpuSetFrameInterpolation(int enabled) {
    interpolation_requested = enabled != 0;
    static int logged_requested = -1, logged_effective = -1;
    if (interpolation_enabled != (enabled != 0)) {
        Draw_FlushBuffer();
        interpolation_enabled = enabled != 0;
        Psyz_GpuResetInterpolation();
    }
    if (interpolation_enabled && device && !InterpEnsureTarget()) {
        interpolation_enabled = false;
        Psyz_GpuResetInterpolation();
        WARNF("60 Hz interpolation admission failed; staying at original "
              "cadence: %s",
              SDL_GetError());
    }
    if (!interpolation_enabled && device && SubmitCmdAndWait() &&
        SDL_WaitForGPUIdle(device)) {
        if (interp_unwitnessed) {
            SDL_ReleaseGPUTexture(device, interp_unwitnessed);
            interp_unwitnessed = NULL;
        }
        if (interpolated_vram) {
            SDL_ReleaseGPUTexture(device, interpolated_vram);
            interpolated_vram = NULL;
        }
        interpolated_scale = 0;
    }
    Psyz_PgxpSetActive(
        !headless_renderer &&
        (set_geometry_correction || set_effect_geometry_correction ||
         set_model_filtering || interpolation_enabled));
    Psyz_PgxpSetCulling(set_geometry_correction);
    Psyz_PgxpSetEffectEnabled(set_effect_geometry_correction);
    if (logged_requested != (enabled != 0) ||
        logged_effective != interpolation_enabled) {
        INFOF("60 Hz presentation requested=%d effective=%d scale=%u target=%s "
              "simulation=original rendered=unobserved",
              enabled != 0, interpolation_enabled, internal_res,
              interpolated_vram ? "admitted" : "none");
        logged_requested = enabled != 0;
        logged_effective = interpolation_enabled;
    }
    return 0;
}
int Psyz_GpuGetFrameInterpolationRequested(void) {
    return interpolation_requested;
}
int Psyz_GpuGetFrameInterpolation(void) { return interpolation_enabled; }
unsigned long long Psyz_GpuGetInterpolatedPresentCount(void) {
    return interpolated_present_count;
}
/* Admission is transactional: failed allocation/copy leaves normal VRAM intact
 * and reports original cadence through the actual getter. No resolution bump.
 */
static bool InterpEnsureTarget(void) {
    if (!device || UseSoftwareBackend())
        return false;
    if (interpolated_vram && interpolated_scale == internal_res)
        return true;
    if (!SubmitCmdAndWait() || !SDL_WaitForGPUIdle(device))
        return false;
    if (interp_unwitnessed) {
        SDL_ReleaseGPUTexture(device, interp_unwitnessed);
        interp_unwitnessed = NULL;
    }
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage =
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = VRAM_W * internal_res,
        .height = VRAM_H * internal_res,
        .layer_count_or_depth = 1,
        .num_levels = 1};
    SDL_GPUTexture* candidate = SDL_CreateGPUTexture(device, &info);
    if (!candidate)
        return false;
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    SDL_GPUCopyPass* copy = cmd ? SDL_BeginGPUCopyPass(cmd) : NULL;
    if (!copy) {
        SDL_ReleaseGPUTexture(device, candidate);
        return false;
    }
    const SDL_GPUTextureLocation from = {.texture = GetRenderTarget()},
                                 to = {.texture = candidate};
    SDL_CopyGPUTextureToTexture(copy, &from, &to, VRAM_W * internal_res,
                                VRAM_H * internal_res, 1, false);
    SDL_EndGPUCopyPass(copy);
    if (!SubmitCmdAndWait()) {
        interp_unwitnessed = candidate;
        return false;
    }
    if (interpolated_vram)
        SDL_ReleaseGPUTexture(device, interpolated_vram);
    interpolated_vram = candidate;
    interpolated_scale = internal_res;
    Psyz_GpuResetInterpolation();
    return true;
}
void Psyz_GpuBeginInterpolationFrame(void) {
    interp_matches = 0;
    ++interp_frame;
    if (!interp_frame) {
        Psyz_GpuResetInterpolation();
        interp_frame = 1;
    }
    if (!interpolation_enabled || !device || UseSoftwareBackend())
        return;
    if (!InterpEnsureTarget()) {
        WARNF("60 Hz interpolation target unavailable; original 30 Hz "
              "presentation retained: %s",
              SDL_GetError());
        interpolation_enabled = false;
        Psyz_GpuResetInterpolation();
        Psyz_PgxpSetActive(
            !headless_renderer &&
            (set_geometry_correction || set_effect_geometry_correction ||
             set_model_filtering));
    }
}
void Psyz_GpuSetInterpolationCamera(int x, int y) {
    interp_camera_previous =
        interp_camera_frame && interp_camera_frame + 1 == interp_frame;
    int dx = x - interp_camera_x, dy = y - interp_camera_y;
    if (interp_camera_previous && (abs(dx) > 32 || abs(dy) > 32)) {
        Psyz_GpuResetInterpolation();
        interp_camera_previous = false;
    }
    interp_camera_half_x = interp_camera_previous ? dx * 0.5f : 0;
    interp_camera_half_y = interp_camera_previous ? dy * 0.5f : 0;
    interp_camera_x = x;
    interp_camera_y = y;
    interp_camera_frame = interp_frame;
}
void Psyz_GpuPrepareInterpolatedPresent(int next_y) {
    interp_next_y = next_y;
    interp_phase = 0;
    interp_pair_ready = interpolation_enabled && interpolated_vram &&
                        interp_matches > 0 && next_y >= 0 && next_y < VRAM_H;
}
static void InterpCapture(const void* packet, Vertex* v, unsigned count) {
    unsigned offset = (unsigned)(v - vertex_buf);
    memcpy(interpolated_vertices + offset, v, count * sizeof(*v));
    for (unsigned i = 0; i < count; ++i)
        if (!((geometry_correction || effect_geometry_correction) &&
              internal_res > 1 && (v[i].t & TPAGE_POLYGON) &&
              v[i].pgxp_pos[2] > 0.0f))
            interpolated_vertices[offset + i].pgxp_pos[2] = -1;
    if (!interpolation_enabled ||
        (!interpolated_vram && interpolated_scale == internal_res) || count > 6)
        return;
    InterpAddress* e = InterpFind(interp_queue, packet);
    if (!e)
        e = InterpFind(interp_addresses, packet);
    if (!e || !e->serial)
        return;
    InterpPair* p = &interp_pairs[e->pair];
    if (p->serial != e->serial)
        return;
    uint64_t signature = 14695981039346656037ULL;
    for (unsigned i = 0; i < count; ++i) {
        /* Textureless primitives do not write UV/CLUT fields. Those slots
         * retain the previous batch's texture data, which is not identity:
         * hashing it drops their midpoint while textured neighbours move. */
        const unsigned char* s = (const void*)&v[i].u;
        unsigned bytes = 8;
        if (v[i].t & TPAGE_NOTEXTURE) {
            s = (const void*)&v[i].t;
            bytes = sizeof(v[i].t);
        }
        for (unsigned j = 0; j < bytes; ++j)
            signature = (signature ^ s[j]) * 1099511628211ULL;
    }
    bool valid = p->frame && p->frame + 1 == interp_frame &&
                 p->count == count && p->signature == signature;
    float position[6][3];
    for (unsigned i = 0; i < count; ++i) {
        bool projected = (geometry_correction || effect_geometry_correction) &&
                         internal_res > 1 && (v[i].t & TPAGE_POLYGON) &&
                         v[i].pgxp_pos[2] > 0;
        float bias =
            (v[i].t & TPAGE_POLYGON) && internal_res == 1 ? 0.5f : 0.0f;
        position[i][0] = projected ? v[i].pgxp_pos[0] : (float)v[i].x + bias;
        position[i][1] = projected ? v[i].pgxp_pos[1] : (float)v[i].y + bias;
        position[i][2] = projected ? v[i].pgxp_pos[2] : 1;
        if (SDL_fabsf(position[i][0] - p->position[i][0]) > 32 ||
            SDL_fabsf(position[i][1] - p->position[i][1]) > 32)
            valid = false;
    }
    /* An authored animation may switch to another tile entry this frame.
     * Keep that image intact, but move it with the same interpolated camera
     * as its static neighbours so patch boundaries cannot separate. */
    bool camera_fallback = !valid && p->background && interp_camera_previous;
    if (valid || camera_fallback)
        ++interp_matches;
    if (valid || camera_fallback)
        for (unsigned i = 0; i < count; ++i) {
            Vertex* out = interpolated_vertices + offset + i;
            out->pgxp_pos[0] =
                valid ? (position[i][0] + p->position[i][0]) * 0.5f
                      : position[i][0] + interp_camera_half_x;
            out->pgxp_pos[1] =
                valid ? (position[i][1] + p->position[i][1]) * 0.5f
                      : position[i][1] + interp_camera_half_y;
            /* A half-native-pixel camera step lands between render pixels at
             * odd scales. Align all tiles to the same target pixel so raster
             * interpolation cannot alternate UV rounding across their rows. */
            if (p->background && internal_res > 1 && (internal_res & 1)) {
                out->pgxp_pos[0] =
                    SDL_floorf(out->pgxp_pos[0] * internal_res + 0.5f) /
                    internal_res;
                out->pgxp_pos[1] =
                    SDL_floorf(out->pgxp_pos[1] * internal_res + 0.5f) /
                    internal_res;
            }
            out->pgxp_pos[2] =
                valid
                    ? 2.0f / (1.0f / position[i][2] + 1.0f / p->position[i][2])
                    : position[i][2];
        }
    memcpy(p->position, position, count * sizeof(position[0]));
    p->frame = interp_frame;
    p->count = count;
    p->signature = signature;
}

/* Optional room-local atlas cache: bounded storage, no native VRAM changes. */
typedef struct SpriteAtlas {
    uint64_t key;
    unsigned columns, rows, first_cell;
    bool authored_coverage, static_hd_coverage, selective_hd_coverage;
} SpriteAtlas;
static SpriteAtlas sprite_atlases[512];
static unsigned sprite_atlas_count;
static size_t sprite_atlas_bytes;
static SpriteAtlas* next_sprite_atlas;
static int next_sprite_tile_u = -1,
           next_sprite_tile_v; /* polygon tile origin, -1: sprites only */
/* Psyz_GpuSetPageHd: up to 8 texture pages shown from HD pictures kept in
 * reserved regions of the shared atlas.  Regular atlas cells keep rows
 * 0..PAGE_HD_ROW0-1 once any page is active (PAGE_HD_ROW0 = 28).  A 2048x2048
 * page lives in the 31x31-cell corner at PAGE_HD_COL0 / PAGE_HD_LARGE_Y0; up
 * to 13 1024x1024 pages live in 16x16-cell regions in rows 28..43. */
#define PAGE_HD_ROW0 28u
#define PAGE_HD_COL0 209u
#define PAGE_HD_MAX 8u
#define PAGE_HD_SMALL_MAX 13u
#define PAGE_HD_LARGE_Y0 (29u * 68u)
#define PAGE_HD_SMALL_Y0 (PAGE_HD_ROW0 * 68u)
#define PAGE_HD_LARGE_SIDE (31u * 68u)
#define PAGE_HD_SMALL_SIDE (16u * 68u)
typedef struct {
    bool active, full_coverage;
    unsigned tpage, clut_y0, clut_y1, size, region;
    /* Optional windows: palette k of the page (16 per CLUT row from clut_y0)
     * shows the square x,y,size of the picture, so 8-bit UVs address it at
     * size/256 pixels per step. */
    unsigned short wins[128][3];
    unsigned win_count;
} PageHd;
static PageHd page_hd[PAGE_HD_MAX];
static int page_hd_current = -1;
static bool page_hd_reserved;
static void PageHdRegion(unsigned region, unsigned* x, unsigned* y,
                         unsigned* side) {
    if (region == 0) {
        *x = PAGE_HD_COL0 * 68u;
        *y = PAGE_HD_LARGE_Y0;
        *side = PAGE_HD_LARGE_SIDE;
    } else {
        *x = (region - 1u) * PAGE_HD_SMALL_SIDE;
        *y = PAGE_HD_SMALL_Y0;
        *side = PAGE_HD_SMALL_SIDE;
    }
}
static bool PageHdRegionUsed(unsigned region, int ignore) {
    for (unsigned i = 0; i < PAGE_HD_MAX; ++i)
        if ((int)i != ignore && page_hd[i].active &&
            page_hd[i].region == region)
            return true;
    return false;
}
static PageHd* PageHdFind(unsigned tpage, unsigned clut) {
    const unsigned row = clut >> 6;
    for (unsigned i = 0; i < PAGE_HD_MAX; ++i) {
        PageHd* ph = &page_hd[i];
        if (ph->active && (tpage & 31u) == ph->tpage && row >= ph->clut_y0 &&
            row <= ph->clut_y1)
            return ph;
    }
    return NULL;
}
static SDL_GPUTexture* sprite_atlas_texture;
static unsigned sprite_atlas_cells;
#define HD_ATLAS_COLUMNS 240u
#define HD_ATLAS_ROWS 60u
#define HD_ATLAS_WIDTH (HD_ATLAS_COLUMNS * 68u)
#define HD_ATLAS_HEIGHT (HD_ATLAS_ROWS * 136u)
/* Bit0: authored alpha; bit1: explicitly selected static coverage. */
static u8 sprite_atlas_cell_alpha[HD_ATLAS_COLUMNS * HD_ATLAS_ROWS];
static unsigned next_sprite_cell;
/* 1: HD underlay in any aspect; 2: widescreen-only side art. */
static unsigned next_sprite_extension;
static bool sprite_atlases_enabled = true;
static SDL_GPUSampler* sprite_atlas_sampler;
typedef struct {
    SDL_GPUTexture *texture, *quarantine_texture;
    SDL_GPUSampler* sampler;
    SDL_GPUTransferBuffer* quarantine_transfer;
    int enabled, valid;
} NativeFontGpu;
/* 0 and 1: the two fonts; UI_SHEET: Psyz_GpuLoadUiSheet's picture, drawn the
 * same way from any rectangle. */
#define UI_SHEET 2
static NativeFontGpu native_fonts[3];
static bool ui_next;
static float ui_next_rect[4], ui_sheet_size[2];
static int dialogue_next_glyph = -1, dialogue_next_context = -1;
static unsigned dialogue_next_crop, dialogue_next_width;
static int dialogue_font_batch = -1;

static Posi display_area = {0, 0};
static Posi display_size = {256, 240};
static Posi cur_display_size = {-1, -1};
static Posi draw_offset = {0, 0};
static Posi draw_area_start = {0, 0};
static Posi draw_area_end = {0x10000, 0x10000};
static SDL_Rect scissor_rect = {0, 0, VRAM_W, VRAM_H};

/* Widescreen (Psyz_VideoSetWidescreen). 3/4 keeps every game pixel a whole
 * number of render pixels wide at 4x and 8x (3 and 6), so scrolling
 * backgrounds do not shimmer. ws_picture holds the game's picture span per
 * display buffer, keyed by the buffer's VRAM row, and the shift (game
 * pixels) of the 16:9 view from the screen's centre chosen for it. */
#define WS_SQUEEZE 0.75f
static bool widescreen;
/* Rendered-frame capture uses the same final widescreen crop and scaling as
 * presentation, into an offscreen texture even when the window is hidden. */
static SDL_GPUTexture* ws_capture;
static SDL_GPUTexture* ws_black;
static Uint32 ws_capture_width, ws_capture_height;
static bool ws_capture_active;
static struct {
    int y;
    int left, right;
    int shift;
    /* Psyz_VideoSetWidescreenPictureShifted: where the room belongs past
     * where it is drawn, in game pixels relative to the view (ex, ey), the
     * camera it is drawn for, and whether the picture's ends move with it */
    bool field, ends_move;
    float ex, ey;
    int camera_x;
} ws_picture[2] = {{-1, 0, 0, 0, false, false, 0.0f, 0.0f, 0},
                   {-1, 0, 0, 0, false, false, 0.0f, 0.0f, 0}};
static float ws_mid_shift[2], ws_mid_qx[2], ws_mid_qy[2], ws_mid_ex[2],
    ws_mid_ey[2], ws_mid_left[2], ws_mid_right[2];
/* Psyz_VideoSetWidescreenCentred: drawing ignores the view's shift. */
static bool ws_centred;
/* Psyz_VideoSetWidescreenField: drawing is the room, it follows ex, ey. */
static bool ws_field;

static unsigned resolution_trace_budget;
static char resolution_trace_phase[32];
static Posi resolution_before_size, resolution_before_area;
static int resolution_before_horiz, resolution_before_vert,
    resolution_before_rgb;
static struct {
    int y, left, right, hd_available, hd_left, hd_right, status;
    unsigned tiles, group, cells;
    unsigned long long key;
} resolution_room[2] = {{.y = -1}, {.y = -1}};
void Psyz_GpuTraceResolutionRoom(
    int buffer_y, unsigned tiles, int left, int right, int hd_available,
    int hd_left, int hd_right, unsigned long long key, unsigned group,
    unsigned cells, int sidecar_status) {
    if (!resolution_trace_budget)
        return;
    int i = resolution_room[0].y == buffer_y   ? 0
            : resolution_room[1].y == buffer_y ? 1
            : resolution_room[0].y < 0         ? 0
                                               : 1;
    resolution_room[i].y = buffer_y;
    resolution_room[i].tiles = tiles;
    resolution_room[i].left = left;
    resolution_room[i].right = right;
    resolution_room[i].hd_available = hd_available;
    resolution_room[i].hd_left = hd_left;
    resolution_room[i].hd_right = hd_right;
    resolution_room[i].key = key;
    resolution_room[i].group = group;
    resolution_room[i].cells = cells;
    resolution_room[i].status = sidecar_status;
}
static char aspect_trace_phase[32];
void Psyz_GpuTraceAspectOnce(const char* phase) {
    SDL_strlcpy(aspect_trace_phase, phase ? phase : "selection",
                sizeof(aspect_trace_phase));
    SDL_strlcpy(resolution_trace_phase, phase ? phase : "selection",
                sizeof(resolution_trace_phase));
    resolution_trace_budget = 8;
    resolution_before_size = display_size;
    resolution_before_area = display_area;
    resolution_before_horiz = set_disp_horiz;
    resolution_before_vert = set_disp_vert;
    resolution_before_rgb = display_rgb24;
    resolution_room[0].y = resolution_room[1].y = -1;
}
static void TraceAspectViewport(
    SDL_Rect dst, WndSize win, bool rgb24, bool wide_view) {
    if (resolution_trace_budget) {
        int p = -1, m = -1;
        for (int i = 0; i < 2; ++i) {
            if (ws_picture[i].y == display_area.y)
                p = i;
            if (resolution_room[i].y == display_area.y)
                m = i;
        }
        float ga = GetCurrentGameAspectRatio(display_size.x, display_size.y);
        float half =
            ga > 0 ? SDL_floorf(SDL_min(display_size.x * (16.0f / 9.0f) / ga,
                                        display_size.x / WS_SQUEEZE) *
                                .5f)
                   : 0;
        float centre = display_size.x * .5f,
              shift = p >= 0 ? ws_picture[p].shift : 0;
        float available_l = centre + shift - centre / WS_SQUEEZE,
              available_r = centre + shift + centre / WS_SQUEEZE;
        if (p >= 0 && ws_picture[p].left < ws_picture[p].right) {
            float ends = (ws_picture[p].field && ws_picture[p].ends_move)
                             ? ws_picture[p].ex
                             : 0;
            available_l = SDL_max(available_l, ws_picture[p].left + ends);
            available_r = SDL_min(available_r, ws_picture[p].right + ends);
        }
        float shown_l = SDL_max(centre + shift - half, available_l);
        float shown_r =
            SDL_max(shown_l, SDL_min(centre + shift + half, available_r));
        INFOF(
            "RESOLUTION transition phase=%s sample=%u "
            "wide_requested_effective=%d aspect=%d output=%dx%d "
            "before_mode=%dx%d/rgb%d before_range=%dx%d before_buffer=%d,%d "
            "now_mode=%dx%d/rgb%d now_range=%dx%d now_buffer=%d,%d "
            "requested_scale=%u physical_scale=%u game_aspect=%.6f "
            "full_view=%.3f..%.3f shown=%.3f..%.3f shift=%.3f "
            "published=%d/%.3f..%.3f dest=%d,%d/%dx%d wide_view=%d",
            resolution_trace_phase, 9 - resolution_trace_budget, widescreen,
            aspect_mode, win.w, win.h, resolution_before_size.x,
            resolution_before_size.y, resolution_before_rgb,
            resolution_before_horiz, resolution_before_vert,
            resolution_before_area.x, resolution_before_area.y, display_size.x,
            display_size.y, display_rgb24, set_disp_horiz, set_disp_vert,
            display_area.x, display_area.y, set_internal_res, internal_res, ga,
            centre + shift - half, centre + shift + half, shown_l, shown_r,
            shift, p, p >= 0 ? (double)ws_picture[p].left : 0,
            p >= 0 ? (double)ws_picture[p].right : 0, dst.x, dst.y, dst.w,
            dst.h, wide_view);
        if (m >= 0)
            INFOF(
                "RESOLUTION room buffer_y=%d geometry=%016llx group=%u "
                "original_tiles=%u original_bounds=%d..%d hd_available=%d "
                "hd_bounds=%d..%d hd_cells=%u sidecar_status=%d "
                "(0notattempted1openfailed2invalid3loaded) camera_x=%d "
                "field=%d ex=%.5f ey=%.5f ends_move=%d "
                "coverage_policy=intersect_no_stretch",
                resolution_room[m].y, resolution_room[m].key,
                resolution_room[m].group, resolution_room[m].tiles,
                resolution_room[m].left, resolution_room[m].right,
                resolution_room[m].hd_available, resolution_room[m].hd_left,
                resolution_room[m].hd_right, resolution_room[m].cells,
                resolution_room[m].status, p >= 0 ? ws_picture[p].camera_x : 0,
                p >= 0 ? ws_picture[p].field : 0,
                p >= 0 ? (double)ws_picture[p].ex : 0,
                p >= 0 ? (double)ws_picture[p].ey : 0,
                p >= 0 ? ws_picture[p].ends_move : 0);
        else
            INFOF("RESOLUTION room metadata=unpublished_for_current_buffer; "
                  "preview_coverage_unestablished=1");
        --resolution_trace_budget;
    }
    if (!*aspect_trace_phase)
        return;
    int picture = -1;
    for (int i = 0; i < 2; ++i)
        if (ws_picture[i].y == display_area.y)
            picture = i;
    /* A changed wide selection has no room metadata in the paused preview.
     * Wait for a real field picture before labeling a resume viewport. */
    if (widescreen && wide_view && !rgb24 && picture < 0 &&
        !SDL_strcmp(aspect_trace_phase, "menu_resume"))
        return;
    INFOF("GPU aspect prepared phase=%s runtime_aspect=%d runtime_wide=%d "
          "rgb24=%d wide_view=%d output=%dx%d viewport=%d,%d/%dx%d "
          "room_picture=%d room_bounds=%d..%d rendered=unobserved",
          aspect_trace_phase, aspect_mode, widescreen, rgb24, wide_view, win.w,
          win.h, dst.x, dst.y, dst.w, dst.h, picture,
          picture >= 0 ? ws_picture[picture].left : 0,
          picture >= 0 ? ws_picture[picture].right : 0);
    aspect_trace_phase[0] = 0;
}

/* The drawing area is inside the display's VRAM columns and the first two
 * display heights of rows, where double buffers are stacked. */
static bool DisplayBufferDraw(void) {
    return !display_rgb24 && display_size.x > 0 && display_size.y > 0 &&
           draw_area_start.x >= display_area.x &&
           draw_area_end.x < display_area.x + display_size.x &&
           draw_area_start.y >= 0 && draw_area_end.y < 2 * display_size.y;
}

#ifdef PE_PS5_GPU_NATIVE
#include "committed_presentation.h"
#endif

static bool WidescreenDraw(void) { return widescreen && DisplayBufferDraw(); }

/* Half the 16:9 view's width in whole game pixels, for the screen's pixel
 * aspect (199 for 320x224), so its edges meet the picture's ends exactly;
 * never wider than the squeezed buffer. */
static float WidescreenViewHalf(float game_aspect) {
    const float w = (float)display_size.x;
    return SDL_floorf(
        SDL_min(w * (16.0f / 9.0f) / game_aspect, w / WS_SQUEEZE) * 0.5f);
}

/* The picture of the buffer the drawing area is in, or -1. */
static int WidescreenDrawPicture(void) {
    for (int i = 0; i < 2; ++i) {
        if (ws_picture[i].y >= 0 && draw_area_start.y >= ws_picture[i].y &&
            draw_area_start.y < ws_picture[i].y + display_size.y)
            return i;
    }
    return -1;
}

/* The view's shift for the buffer the drawing area is in. */
static int WidescreenDrawShift(void) {
    const int picture = WidescreenDrawPicture();
    return picture >= 0 ? ws_picture[picture].shift : 0;
}

/* The part of a picture's room shift drawn into the buffer at scale n: the
 * squeezed room moves by whole buffer pixels from frame to frame, so its
 * texels keep their shape, and the presenter shows the rest (under half a
 * buffer pixel). The room's grid is at whole game pixels from the camera,
 * and the view's shift moves it 3/4 pixel per pixel in the buffer. */
static void WidescreenFieldStep(int picture, float n, float* qx, float* qy) {
    *qx = *qy = 0.0f;
    if (picture < 0 || !ws_picture[picture].field)
        return;
    const float sx = WS_SQUEEZE * n;
    const float base =
        (float)(ws_picture[picture].camera_x + ws_picture[picture].shift);
    *qx = SDL_roundf((ws_picture[picture].ex - base) * sx) / sx + base;
    *qy = SDL_roundf(ws_picture[picture].ey * n) / n;
}

/* The dither matrix's origin, as passMode.w bits 8-11 of the triangle passes:
 * the room's step (WidescreenFieldStep) in buffer pixels across and down,
 * mod 4. The matrix is anchored to the buffer, so a room moved by part of a
 * game pixel took another dither each frame, and dithered parts of one model
 * (a chest's lid and body) shifted against each other by a pixel at 8x while
 * a camera panned. With the matrix moved along, the step moves the room's
 * picture as a whole. Drawing not moved (and all without widescreen) keeps
 * the matrix where it was. */
static u32 WidescreenDitherOrigin(float step_x, float step_y, unsigned scale) {
    if (!widescreen)
        return 0;
    const int x = (int)SDL_lroundf(step_x * (float)scale);
    const int y = (int)SDL_lroundf(step_y * (float)scale);
    return ((u32)(x & 3) | ((u32)(y & 3) << 2)) << 8;
}

/* The squeeze's fixed point. It moves 3 pixels against each pixel of view
 * shift, so the buffer holds the shifted view around its own centre: game x
 * centre + shift lands on the buffer's centre. */
static float WidescreenPivot(float shift) {
    return (float)display_size.x * 0.5f -
           (float)shift * WS_SQUEEZE / (1.0f - WS_SQUEEZE);
}

static float WidescreenCentre(void) {
    return (float)display_area.x +
           WidescreenPivot(ws_centred ? 0 : WidescreenDrawShift());
}

static int WidescreenMargin(void) { return (display_size.x + 5) / 6; }

/* An untextured fill across the whole screen width (fades, flashes, dimmed
 * backdrops) is stretched by the margin on both sides, so it covers the
 * extra picture too. */
static void WidenFullWidthFill(Vertex* v, int n) {
    if (!WidescreenDraw()) {
        return;
    }
    int origin = draw_offset.x - display_area.x;
    int min_x = v[0].x, max_x = v[0].x;
    for (int i = 1; i < n; ++i) {
        min_x = SDL_min(min_x, v[i].x);
        max_x = SDL_max(max_x, v[i].x);
    }
    if (origin + min_x > 0 || origin + max_x < display_size.x) {
        return;
    }
    /* plus the room's step (WidescreenFieldStep) */
    int margin = WidescreenMargin() + SDL_abs(WidescreenDrawShift()) +
                 (ws_field ? 3 : 0);
    for (int i = 0; i < n; ++i) {
        int shift = v[i].x == min_x ? -margin : (v[i].x == max_x ? margin : 0);
        v[i].x = (short)(v[i].x + shift);
        v[i].pgxp_pos[0] += (float)shift;
    }
}

static PsyzOverlayInitCB_SDL3GPU overlay_init_cb;
PsyzOverlayInitCB_SDL3GPU Psyz_OverlayInit_SDL3GPU(
    PsyzOverlayInitCB_SDL3GPU cb) {
    const PsyzOverlayInitCB_SDL3GPU prev = overlay_init_cb;
    overlay_init_cb = cb;
    if (is_platform_init_successful && cb && sdl3_window && device) {
        cb(sdl3_window, device);
    }
    return prev;
}

static PsyzOverlayRenderCB_SDL3GPU overlay_render_cb;
PsyzOverlayRenderCB_SDL3GPU Psyz_OverlayRender_SDL3GPU(
    PsyzOverlayRenderCB_SDL3GPU cb) {
    const PsyzOverlayRenderCB_SDL3GPU prev = overlay_render_cb;
    overlay_render_cb = cb;
    return prev;
}

static SDL_GPUCommandBuffer* AcquireCmd(void) {
    if (gpu_failed || !device)
        return NULL;
    if (!pending_cmd) {
        command_descriptors = 0;
        pending_cmd = SDL_AcquireGPUCommandBuffer(device);
        if (!pending_cmd) {
            GpuFail("SDL_AcquireGPUCommandBuffer", false);
        }
    }
    return pending_cmd;
}

static bool SubmitCmd(void) {
    if (gpu_failed)
        return false;
    if (pending_cmd) {
        SDL_GPUCommandBuffer* cmd = pending_cmd;
        pending_cmd = NULL; /* consumed by SDL on both results */
        if (driver_present_pending) {
            driver_present_pending = false;
            PaceDriverPresent();
        }
        if (!SDL_SubmitGPUCommandBuffer(cmd)) {
            quarantined_cmd = cmd; /* evidence only; never dereference */
            present_commit_pending = false;
            return GpuFail("SDL_SubmitGPUCommandBuffer", true);
        }
        RecordPresentedCommit();
    }
    return true;
}
static bool RetireGpu(void) {
    if (gpu_retirement_uncertain)
        return false;
    if (!SubmitCmd()) {
        /* Acquisition failure can leave a previously recorded buffer. Do not
         * erase or reclaim that graph on a terminal backend failure. */
        gpu_retirement_uncertain = true;
        return false;
    }
    if (!SDL_WaitForGPUIdle(device))
        return GpuFail("SDL_WaitForGPUIdle", true);
    return true;
}

#include "dialogue_font_generation.h"
#include "dialogue_font_gpu.h"

int Psyz_GpuGetSpriteAtlasesEnabled(void) { return sprite_atlases_enabled; }

void Psyz_GpuSetSpriteAtlasesEnabled(int enabled) {
    if (sprite_atlases_enabled != (enabled != 0)) {
        if (device)
            Draw_FlushBuffer();
        sprite_atlases_enabled = enabled != 0;
    }
}

static void CpuMaterialReset(void);
static void DuckAtlasReset(void);

void Psyz_GpuResetSpriteAtlases(void) {
    if (UseSoftwareBackend()) {
        CpuMaterialReset();
        return;
    }
    if (!device || UseSoftwareBackend())
        return;
    /* A room transition may still have queued draws reading the old cells.
     * Retire those reads before another room uploads into the same storage. */
    Draw_FlushBuffer();
    if (!RetireGpu())
        return; /* preserve all atlas keys/cells on uncertainty */
    DuckAtlasReset();
    sprite_atlas_count = 0;
    sprite_atlas_cells = 0;
    sprite_atlas_bytes = 0;
    next_sprite_atlas = NULL;
    next_sprite_cell = 0;
    next_sprite_tile_u = -1;
}

/* The lossy material and lossless native-reference plane are deliberately
 * separate: changing reference colors would break palette fallback. */
static SDL_Surface* LoadHdImage(const char* filename) {
    const char* extension = SDL_strrchr(filename, '.');
    if (!extension || SDL_strcasecmp(extension, ".webp"))
        return extension && !SDL_strcasecmp(extension, ".png")
                   ? SDL_LoadPNG(filename)
                   : SDL_LoadBMP(filename);
    size_t bytes = 0;
    void* data = SDL_LoadFile(filename, &bytes);
    if (!data)
        return NULL;
    int width, height;
    if (!WebPGetInfo(data, bytes, &width, &height) || width <= 0 ||
        height <= 0 || width > 4096 || height > 16384 ||
        (uint64_t)width * height > 32u * 1024u * 1024u) {
        SDL_free(data);
        return NULL;
    }
    SDL_Surface* surface =
        SDL_CreateSurface(width, height, SDL_PIXELFORMAT_RGBA32);
    if (surface &&
        !WebPDecodeRGBAInto(data, bytes, surface->pixels,
                            (size_t)surface->pitch * height, surface->pitch)) {
        SDL_DestroySurface(surface);
        surface = NULL;
    }
    SDL_free(data);
    return surface;
}

#include "cpu-material-adapter.h"
#include "movie_prefetch.h"

/* Reference alpha is unused by RGB555 matching. For a reviewed matte,
 * store a nearby colored reference texel there so black RGB cannot by itself
 * authorize a fringe after the original palette disappears. */
static void SpriteCoverageWitnesses(u8* reference) {
    u16 nearest[256], queue[256];
    unsigned head = 0, tail = 0;
    for (unsigned i = 0; i < 256; ++i) {
        const u8* pixel =
            reference +
            ((size_t)(4 + (i / 16) * 4) * 68 + 4 + (i % 16) * 4) * 4;
        nearest[i] = 0xffff;
        if (pixel[0] >= 5 || pixel[1] >= 5 || pixel[2] >= 5) {
            nearest[i] = (u16)i;
            queue[tail++] = (u16)i;
        }
    }
    while (head < tail) {
        int i = queue[head++], next[4] = {i - 16, i + 16, i % 16 ? i - 1 : -1,
                                          i % 16 < 15 ? i + 1 : -1};
        for (unsigned n = 0; n < 4; ++n)
            if (next[n] >= 0 && next[n] < 256 && nearest[next[n]] == 0xffff) {
                nearest[next[n]] = nearest[i];
                queue[tail++] = (u16)next[n];
            }
    }
    for (int y = 0; y < 68; ++y)
        for (int x = 0; x < 68; ++x) {
            unsigned i = (unsigned)(SDL_clamp((y - 2) / 4, 0, 15) * 16 +
                                    SDL_clamp((x - 2) / 4, 0, 15));
            reference[((size_t)y * 68 + x) * 4 + 3] =
                nearest[i] == 0xffff ? 0 : (u8)nearest[i];
        }
}

static int UploadSpriteAtlas(
    uint64_t key, SDL_Surface* source, const char* name);

/* The shared atlas texture and its sampler, made on first use. */
static SDL_GPUTexture* EnsureSpriteAtlasTexture(void) {
    SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = HD_ATLAS_WIDTH,
        .height = HD_ATLAS_HEIGHT,
        .layer_count_or_depth = 1,
        .num_levels = 1};
    if (!sprite_atlas_texture)
        sprite_atlas_texture = SDL_CreateGPUTexture(device, &info);
    if (!sprite_atlas_sampler) {
        SDL_GPUSamplerCreateInfo sampler = {
            .min_filter = SDL_GPU_FILTER_LINEAR,
            .mag_filter = SDL_GPU_FILTER_LINEAR,
            .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
            .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
            .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
            .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE};
        sprite_atlas_sampler = SDL_CreateGPUSampler(device, &sampler);
    }
    return sprite_atlas_texture && sprite_atlas_sampler
               ? sprite_atlas_texture
               : NULL;
}

static unsigned SpriteAtlasRows(void);
static bool BankHdLeavesPageCorner(void);
static void BankHdChanged(int bank, int x, int y, int w, int h);

int Psyz_GpuSetPageHdEx(
    unsigned tpage, unsigned clut_y0, unsigned clut_y1, const void* rgba,
    const void* ref, int width, int height, int pitch, unsigned int flags) {
    if (flags & ~PSYZ_PAGE_HD_FULL_COVERAGE)
        return -1;
    const bool full_coverage = (flags & PSYZ_PAGE_HD_FULL_COVERAGE) != 0;
    if (!rgba) {
        memset(page_hd, 0, sizeof page_hd);
        page_hd_current = -1;
        return 1;
    }
    if (UseSoftwareBackend() || gpu_failed || !device)
        return 0;
    if (!ref || (width != 1024 && width != 2048) || height != width ||
        pitch < width * 4)
        return -1;
    const unsigned key = tpage & 31u;
    int target = -1;
    for (unsigned i = 0; i < PAGE_HD_MAX; ++i)
        if (page_hd[i].active && page_hd[i].tpage == key) {
            target = (int)i;
            break;
        }
    if (target < 0) {
        for (unsigned i = 0; i < PAGE_HD_MAX; ++i)
            if (!page_hd[i].active) {
                target = (int)i;
                break;
            }
        if (target < 0)
            return 0;
    }
    unsigned region = 0;
    bool have_region = false;
    if (target >= 0 && page_hd[target].active) {
        unsigned rx, ry, rs;
        PageHdRegion(page_hd[target].region, &rx, &ry, &rs);
        if (rs >= (unsigned)width + 4u) {
            region = page_hd[target].region;
            have_region = true;
        }
    }
    if (!have_region) {
        if (width == 2048) {
            if (!PageHdRegionUsed(0, target)) {
                region = 0;
                have_region = true;
            }
        } else {
            for (unsigned r = 1; r <= PAGE_HD_SMALL_MAX; ++r)
                if (!PageHdRegionUsed(r, target)) {
                    region = r;
                    have_region = true;
                    break;
                }
        }
    }
    if (!have_region)
        return 0;
    /* the page regions must stay free of ordinary atlas cells and bank HD */
    if (!page_hd_reserved &&
        (sprite_atlas_cells > HD_ATLAS_COLUMNS * PAGE_HD_ROW0 ||
         !BankHdLeavesPageCorner()))
        return 0;
    SDL_GPUTexture* texture = EnsureSpriteAtlasTexture();
    if (!texture)
        return 0;
    Draw_FlushBuffer(); /* draws queued so far keep the old picture */
    const unsigned side = (unsigned)width + 4u;
    /* picture in the material half, native colours at the same place in the
     * reference half */
    SDL_GPUTransferBufferCreateInfo upload_info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size = 2u * side * side * 4u};
    SDL_GPUTransferBuffer* upload =
        SDL_CreateGPUTransferBuffer(device, &upload_info);
    u8* mapped =
        upload ? (u8*)SDL_MapGPUTransferBuffer(device, upload, false) : NULL;
    if (!mapped) {
        if (upload)
            SDL_ReleaseGPUTransferBuffer(device, upload);
        return 0;
    }
    for (unsigned plane = 0; plane < 2; ++plane) {
        const u8* base = (const u8*)(plane ? ref : rgba);
        for (unsigned y = 0; y < side; ++y) {
            const unsigned sy =
                y < 2u ? 0u : y >= side - 2u ? (unsigned)width - 1u : y - 2u;
            const u8* src = base + (size_t)sy * (size_t)pitch;
            u8* dst = mapped + ((size_t)plane * side + y) * side * 4u;
            for (unsigned x = 0; x < side; ++x) {
                const unsigned sx =
                    x < 2u ? 0u : x >= side - 2u ? (unsigned)width - 1u : x - 2u;
                /* Full-coverage pages keep the material plane's authored
                 * alpha; the default page keeps it opaque so mode 1 only
                 * refines pixels inside the native texel coverage. */
                if (plane == 0 && full_coverage) {
                    memcpy(dst + x * 4u, src + (size_t)sx * 4u, 4);
                } else {
                    memcpy(dst + x * 4u, src + (size_t)sx * 4u, 3);
                    dst[x * 4u + 3] = 255;
                }
            }
        }
    }
    SDL_UnmapGPUTransferBuffer(device, upload);
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    SDL_GPUCopyPass* copy = cmd ? SDL_BeginGPUCopyPass(cmd) : NULL;
    if (!copy) {
        SDL_ReleaseGPUTransferBuffer(device, upload);
        return 0;
    }
    unsigned rx, ry, rs;
    PageHdRegion(region, &rx, &ry, &rs);
    for (unsigned plane = 0; plane < 2; ++plane) {
        SDL_GPUTextureTransferInfo from = {
            .transfer_buffer = upload,
            .offset = plane * side * side * 4u,
            .pixels_per_row = side,
            .rows_per_layer = side};
        SDL_GPUTextureRegion to = {
            .texture = texture,
            .x = rx,
            .y = ry + plane * HD_ATLAS_HEIGHT / 2u,
            .w = side,
            .h = side,
            .d = 1};
        SDL_UploadToGPUTexture(copy, &from, &to, false);
    }
    SDL_EndGPUCopyPass(copy);
    SDL_ReleaseGPUTransferBuffer(device, upload);
    PageHd* ph = &page_hd[target];
    memset(ph, 0, sizeof *ph);
    ph->active = true;
    ph->tpage = key;
    ph->clut_y0 = clut_y0;
    ph->clut_y1 = clut_y1;
    ph->size = (unsigned)width;
    ph->full_coverage = full_coverage;
    ph->region = region;
    page_hd_reserved = true;
    page_hd_current = target;
    INFOF("HD page %u (VRAM %u,%u) for CLUT rows %u-%u", ph->tpage,
          (ph->tpage & 15u) * 64u, ((ph->tpage >> 4) & 1u) * 256u,
          clut_y0, clut_y1);
    return 1;
}

int Psyz_GpuSetPageHd(
    unsigned tpage, unsigned clut_y0, unsigned clut_y1, const void* rgba,
    const void* ref, int width, int height, int pitch) {
    return Psyz_GpuSetPageHdEx(tpage, clut_y0, clut_y1, rgba, ref, width,
                               height, pitch, 0);
}

int Psyz_GpuClearPageHd(unsigned int tpage) {
    if (UseSoftwareBackend() || gpu_failed || !device)
        return 0;
    const unsigned key = tpage & 31u;
    int removed = 0;
    for (unsigned i = 0; i < PAGE_HD_MAX; ++i)
        if (page_hd[i].active && page_hd[i].tpage == key) {
            memset(&page_hd[i], 0, sizeof page_hd[i]);
            if (page_hd_current == (int)i)
                page_hd_current = -1;
            removed = 1;
        }
    return removed;
}

int Psyz_GpuSetPageHdWindows(const unsigned short* xys, int count) {
    PageHd* ph = page_hd_current >= 0 && page_hd_current < (int)PAGE_HD_MAX &&
                         page_hd[page_hd_current].active
                     ? &page_hd[page_hd_current]
                     : NULL;
    if (!xys || count <= 0) {
        if (ph)
            ph->win_count = 0;
        return 1;
    }
    if (count > 128)
        count = 128;
    Draw_FlushBuffer();
    if (ph) {
        memcpy(ph->wins, xys, (size_t)count * 3u * sizeof(unsigned short));
        ph->win_count = (unsigned)count;
    }
    INFOF("HD page windows: %d", count);
    return 1;
}

int Psyz_GpuLoadSpriteAtlas(uint64_t key, const char* filename) {
    if (UseSoftwareBackend())
        return CpuMaterialLoad(key, filename);
    if (gpu_failed || !key || !filename || !device || UseSoftwareBackend())
        return 0;
    for (unsigned i = 0; i < sprite_atlas_count; ++i)
        if (sprite_atlases[i].key == key)
            return 1;
    const char* extension = SDL_strrchr(filename, '.');
    SDL_Surface* source = LoadHdImage(filename);
    if (source && extension && !SDL_strcasecmp(extension, ".webp")) {
        char reference_path[4096];
        size_t prefix = (size_t)(extension - filename);
        if (prefix + sizeof(".ref.png") > sizeof(reference_path)) {
            SDL_DestroySurface(source);
            return -1;
        }
        memcpy(reference_path, filename, prefix);
        memcpy(reference_path + prefix, ".ref.png", sizeof(".ref.png"));
        SDL_Surface* reference = SDL_LoadPNG(reference_path);
        if (!reference || source->w != reference->w ||
            source->h != reference->h || source->w % 68 || source->h % 68 ||
            source->h > 8192) {
            if (reference)
                SDL_DestroySurface(reference);
            SDL_DestroySurface(source);
            return -1;
        }
        SDL_SetSurfaceBlendMode(source, SDL_BLENDMODE_NONE);
        SDL_SetSurfaceBlendMode(reference, SDL_BLENDMODE_NONE);
        SDL_Surface* combined =
            SDL_CreateSurface(source->w, source->h * 2, SDL_PIXELFORMAT_RGBA32);
        SDL_Rect bottom = {0, source->h, source->w, source->h};
        if (combined &&
            (!SDL_BlitSurface(source, NULL, combined, NULL) ||
             !SDL_BlitSurface(reference, NULL, combined, &bottom))) {
            SDL_DestroySurface(combined);
            combined = NULL;
        }
        SDL_DestroySurface(reference);
        SDL_DestroySurface(source);
        source = combined;
    }
    if (!source)
        return 0;
    return UploadSpriteAtlas(key, source, filename);
}

/* Like Psyz_GpuLoadSpriteAtlas, from RGBA32 pixels in memory laid out as a
 * PNG/BMP atlas: material cells in the upper half, references in the lower. */
int Psyz_GpuLoadSpriteAtlasPixels(
    uint64_t key, const void* rgba, int width, int height, int pitch) {
    if (UseSoftwareBackend() || gpu_failed || !key || !rgba || !device)
        return 0;
    for (unsigned i = 0; i < sprite_atlas_count; ++i)
        if (sprite_atlases[i].key == key)
            return 1;
    if (width <= 0 || width > 16 * 68 || height <= 0 || height > 16384 ||
        pitch < width * 4)
        return -1;
    SDL_Surface* view = SDL_CreateSurfaceFrom(
        width, height, SDL_PIXELFORMAT_RGBA32, (void*)rgba, pitch);
    if (!view)
        return -1;
    return UploadSpriteAtlas(key, view, "(memory)");
}

/* Uploads one two-plane atlas into the shared cells; takes source. */
static int UploadSpriteAtlas(
    uint64_t key, SDL_Surface* source, const char* name) {
    int w = source->w, h = source->h;
    size_t bytes = (size_t)w * (size_t)h * 4;
    /* cells stop above the rows kept for the HD page and the extra banks'
     * pictures, once those are used */
    unsigned capacity = HD_ATLAS_COLUMNS * SpriteAtlasRows();
    if (w <= 0 || h <= 0 || w % 68 || h % 136 || w > 16 * 68 || h > 16384 ||
        sprite_atlas_count >= 512 || sprite_atlas_cells > capacity ||
        (unsigned)(w / 68) * (unsigned)(h / 136) >
            capacity - sprite_atlas_cells) {
        SDL_DestroySurface(source);
        WARNF("Invalid or over-budget HD sprite atlas: %s", name);
        return -1;
    }
    SDL_Surface* rgba = SDL_ConvertSurface(source, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(source);
    if (!rgba)
        return -1;
    SDL_GPUTexture* texture = EnsureSpriteAtlasTexture();
    SDL_GPUTransferBufferCreateInfo upload_info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)bytes};
    SDL_GPUTransferBuffer* upload =
        (texture && sprite_atlas_sampler)
            ? SDL_CreateGPUTransferBuffer(device, &upload_info)
            : NULL;
    void* mapped =
        upload ? SDL_MapGPUTransferBuffer(device, upload, false) : NULL;
    if (!texture || !sprite_atlas_sampler || !mapped) {
        if (mapped)
            SDL_UnmapGPUTransferBuffer(device, upload);
        if (upload)
            SDL_ReleaseGPUTransferBuffer(device, upload);
        SDL_DestroySurface(rgba);
        return -1;
    }
    unsigned columns = (unsigned)w / 68, rows = (unsigned)h / 136,
             cells = columns * rows;
    bool authored_coverage = false;
    /* Explicit opt-in for a reviewed STATIC foreground mask and its coherent
     * backdrop. Unmarked/invalid metadata retains strict native coverage. */
    bool static_hd_coverage = false;
    bool selective_hd_coverage = false;
    u8 selected_cells[(HD_ATLAS_COLUMNS * HD_ATLAS_ROWS + 7) / 8] = {0};
    const char* extension = SDL_strrchr(name, '.');
    if (extension) {
        char marker[4096];
        size_t prefix = (size_t)(extension - name);
        if (prefix + sizeof("-matte.bin") <= sizeof(marker)) {
            memcpy(marker, name, prefix);
            memcpy(marker + prefix, "-matte.bin", sizeof("-matte.bin"));
            SDL_IOStream* file = SDL_IOFromFile(marker, "rb");
            if (file) {
                char magic[4], extra;
                size_t size = SDL_ReadIO(file, magic, sizeof(magic));
                if (size == 4 && !memcmp(magic, "PEM1", 4))
                    static_hd_coverage =
                        SDL_ReadIO(file, &extra, 1) == 0 &&
                        SDL_GetIOStatus(file) == SDL_IO_STATUS_EOF;
                else if (size == 4 && !memcmp(magic, "PEM2", 4)) {
                    size_t bytes = (cells + 7) / 8;
                    if (SDL_ReadIO(file, selected_cells, bytes) == bytes &&
                        SDL_ReadIO(file, &extra, 1) == 0 &&
                        SDL_GetIOStatus(file) == SDL_IO_STATUS_EOF) {
                        unsigned any = 0;
                        for (size_t i = 0; i < bytes; ++i)
                            any |= selected_cells[i];
                        unsigned valid_last =
                            cells % 8 ? (1u << (cells % 8)) - 1u : 255u;
                        selective_hd_coverage =
                            any && !(selected_cells[bytes - 1] & ~valid_last);
                    }
                }
                SDL_CloseIO(file);
            }
        }
    }
    /* This SDL revision's Metal uploader uses destination width for row
     * pitch. Pack every cell contiguously instead of relying on row strides. */
    for (unsigned cell = 0; cell < cells; ++cell)
        for (unsigned reference = 0; reference < 2; ++reference) {
            unsigned sx = (cell % columns) * 68,
                     sy = (cell / columns) * 68 + reference * (unsigned)h / 2;
            u8* target =
                (u8*)mapped + (size_t)(cell * 2 + reference) * 68 * 68 * 4;
            for (unsigned row = 0; row < 68; ++row)
                memcpy(target + (size_t)row * 68 * 4,
                       (u8*)rgba->pixels + (size_t)(sy + row) * rgba->pitch +
                           sx * 4,
                       68 * 4);
            if (reference == 0) {
                u8 solid[68][68];
                bool cell_authored_coverage = false;
                for (unsigned row = 0; row < 68; ++row) {
                    u8* line = target + (size_t)row * 68 * 4;
                    for (unsigned col = 0; col < 68; ++col) {
                        /* Fractional coverage still owns valid straight RGB.
                         * Extrude only fully transparent material texels. */
                        solid[row][col] = line[col * 4 + 3] != 0;
                        cell_authored_coverage |= line[col * 4 + 3] != 255;
                    }
                    for (unsigned col = 1; col < 68; ++col) {
                        if (!solid[row][col] && solid[row][col - 1]) {
                            memcpy(line + col * 4, line + (col - 1) * 4, 3);
                            solid[row][col] = 1;
                        }
                    }
                    for (unsigned col = 67; col > 0; --col) {
                        if (!solid[row][col - 1] && solid[row][col]) {
                            memcpy(line + (col - 1) * 4, line + col * 4, 3);
                            solid[row][col - 1] = 1;
                        }
                    }
                }
                for (unsigned col = 0; col < 68; ++col) {
                    for (unsigned row = 1; row < 68; ++row) {
                        if (!solid[row][col] && solid[row - 1][col]) {
                            memcpy(target + ((size_t)row * 68 + col) * 4,
                                   target + ((size_t)(row - 1) * 68 + col) * 4,
                                   3);
                            solid[row][col] = 1;
                        }
                    }
                    for (unsigned row = 67; row > 0; --row) {
                        if (!solid[row - 1][col] && solid[row][col]) {
                            memcpy(target + ((size_t)(row - 1) * 68 + col) * 4,
                                   target + ((size_t)row * 68 + col) * 4, 3);
                            solid[row - 1][col] = 1;
                        }
                    }
                }
                sprite_atlas_cell_alpha[sprite_atlas_cells + cell] =
                    cell_authored_coverage |
                    ((selective_hd_coverage &&
                      (selected_cells[cell / 8] & (1u << (cell % 8))))
                         ? 2
                         : 0);
                authored_coverage |= cell_authored_coverage;
            } else if (static_hd_coverage ||
                       (selective_hd_coverage &&
                        (selected_cells[cell / 8] & (1u << (cell % 8))))) {
                SpriteCoverageWitnesses(target);
            }
        }
    static_hd_coverage &= authored_coverage;
    selective_hd_coverage &= authored_coverage;
    SDL_UnmapGPUTransferBuffer(device, upload);
    SDL_DestroySurface(rgba);
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
        SDL_ReleaseGPUTransferBuffer(device, upload);
        return -1;
    }
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) {
        SDL_ReleaseGPUTransferBuffer(device, upload);
        return -1;
    }
    for (unsigned cell = 0; cell < cells; ++cell)
        for (unsigned reference = 0; reference < 2; ++reference) {
            unsigned target_cell = sprite_atlas_cells + cell;
            SDL_GPUTextureTransferInfo from = {
                .transfer_buffer = upload,
                .offset = (cell * 2 + reference) * 68 * 68 * 4,
                .pixels_per_row = 68,
                .rows_per_layer = 68};
            SDL_GPUTextureRegion to = {
                .texture = texture,
                .x = (target_cell % HD_ATLAS_COLUMNS) * 68,
                .y = (target_cell / HD_ATLAS_COLUMNS) * 68 +
                     reference * HD_ATLAS_HEIGHT / 2,
                .w = 68,
                .h = 68,
                .d = 1};
            SDL_UploadToGPUTexture(copy, &from, &to, false);
        }
    SDL_EndGPUCopyPass(copy);
    SDL_ReleaseGPUTransferBuffer(device, upload);
    sprite_atlases[sprite_atlas_count++] = (SpriteAtlas){
        key,
        columns,
        rows,
        sprite_atlas_cells,
        authored_coverage,
        static_hd_coverage,
        selective_hd_coverage};
    sprite_atlas_cells += cells;
    sprite_atlas_bytes += bytes;
    INFOF("HD sprite atlas %016llx: %dx%d (%zu MiB cached)",
          (unsigned long long)key, w, h, sprite_atlas_bytes / (1024 * 1024));
    return 1;
}

#include "duck_models.h"

void Psyz_GpuSelectSpriteAtlas(uint64_t key, unsigned cell) {
    next_sprite_atlas = NULL;
    next_sprite_tile_u = -1;
    next_sprite_extension = (cell >> 22) & 3u;
    if (UseSoftwareBackend()) {
        CpuMaterialSelect(key, cell);
        return;
    }
    cell &= 0x3fffffu;
    for (unsigned i = 0; i < sprite_atlas_count; ++i) {
        SpriteAtlas* atlas = &sprite_atlases[i];
        if (atlas->key == key && cell < atlas->columns * atlas->rows) {
            next_sprite_atlas = atlas;
            next_sprite_cell = cell;
            return;
        }
    }
}

void Psyz_GpuSelectSpriteAtlasTile(
    uint64_t key, unsigned cell, unsigned u0, unsigned v0) {
    if (UseSoftwareBackend()) {
        next_sprite_atlas = NULL;
        next_sprite_tile_u = -1;
        return;
    }
    Psyz_GpuSelectSpriteAtlas(key, cell & 0x7fffffu);
    if (next_sprite_atlas) {
        next_sprite_tile_u = (int)(u0 & 255u);
        next_sprite_tile_v = (int)(v0 & 255u);
    }
}

/* Call only between passes: submitted uploads remain ordered before subsequent
 * draws, and SDL tracks their resources until the submitted buffer completes.
 */
static SDL_GPUCommandBuffer* ReserveDrawDescriptors(unsigned count) {
    if (command_descriptor_limit &&
        (count > command_descriptor_limit ||
         command_descriptors > command_descriptor_limit - count)) {
        SubmitCmd();
        if (!descriptor_rollover_reported) {
            INFOF("GPU descriptor batch rollover (budget %u)",
                  command_descriptor_limit);
            descriptor_rollover_reported = true;
        }
    }
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (cmd)
        command_descriptors += count;
    return cmd;
}

// FIX: the fence mechanic solves a out-of-memory on Windows when running a
// game with SDL_VIDEODRIVER=offscreen and PSYZ_VSYNC_LIMITLESS when the CPU
// accumulates graphics buffers to submit than what the GPU can process.
// This is especially relevant when running game replays on GH Actions.
#define MAX_FRAMES_IN_FLIGHT 2
static SDL_GPUFence* frame_fences[MAX_FRAMES_IN_FLIGHT];
static unsigned frame_fence_idx = 0;
static void SubmitFrame(void) {
    if (gpu_failed)
        return;
    if (!pending_cmd) {
        return;
    }
    if (swapchain_ok && frame_presented) {
        if (!SubmitCmd())
            frame_presented = false;
        return;
    }
    SDL_GPUFence* old_fence = frame_fences[frame_fence_idx];
    if (old_fence) {
        if (!SDL_WaitForGPUFences(device, true, &old_fence, 1)) {
            quarantined_fence = old_fence;
            GpuFail("frame SDL_WaitForGPUFences", true);
            return;
        }
    }
    SDL_GPUCommandBuffer* cmd = pending_cmd;
    pending_cmd = NULL;
    if (driver_present_pending) {
        driver_present_pending = false;
        PaceDriverPresent();
    }
    SDL_GPUFence* new_fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    /* Release the waited fence only after submitting cmd. SDL3's Metal backend
     * cleans completed command buffers during Submit (not WaitForFences), so
     * releasing before Submit returns the fence to a LIFO pool where the next
     * Submit reuses it and hides the completed command buffer from cleanup. */
    if (old_fence) {
        SDL_ReleaseGPUFence(device, old_fence);
    }
    frame_fences[frame_fence_idx] = new_fence;
    if (!new_fence) {
        quarantined_cmd = cmd;
        GpuFail("frame submit/fence", true);
        return;
    }
    RecordPresentedCommit();
    frame_fence_idx = (frame_fence_idx + 1) % MAX_FRAMES_IN_FLIGHT;
}
static void ReleaseFrameFences(void) {
    for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (frame_fences[i]) {
            SDL_ReleaseGPUFence(device, frame_fences[i]);
            frame_fences[i] = NULL;
        }
    }
}

static bool SubmitCmdAndWait(void) {
    if (gpu_failed)
        return false;
    if (!pending_cmd) {
        return true;
    }
    SDL_GPUCommandBuffer* cmd = pending_cmd;
    pending_cmd = NULL;
    if (driver_present_pending) {
        driver_present_pending = false;
        PaceDriverPresent();
    }
    /* Submit without acquiring a fence and wait for idle so Metal cleans
     * submitted command buffers and releases transient transfer buffers
     * immediately instead of leaking a recycled fence slot. */
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        quarantined_cmd = cmd;
        return GpuFail("SDL_SubmitGPUCommandBuffer", true);
    }
    if (!SDL_WaitForGPUIdle(device)) {
        return GpuFail("SDL_WaitForGPUIdle", true);
    }
    RecordPresentedCommit();
    return true;
}

static SDL_GPUShader* CreateShader(
    const unsigned char* code, unsigned int code_len, SDL_GPUShaderStage stage,
    Uint32 num_samplers, Uint32 num_uniform_buffers) {
    const SDL_GPUShaderCreateInfo info = {
        .code = code,
        .code_size = code_len,
#if defined(_WIN32)
        .format = SDL_GPU_SHADERFORMAT_DXIL,
        .entrypoint = "main",
#elif defined(__APPLE__)
        .format = SDL_GPU_SHADERFORMAT_MSL,
        .entrypoint = "main0",
#else
        .format = SDL_GPU_SHADERFORMAT_SPIRV,
        .entrypoint = "main",
#endif
        .stage = stage,
        .num_samplers = num_samplers,
        .num_uniform_buffers = num_uniform_buffers,
    };
    SDL_GPUShader* shader = SDL_CreateGPUShader(device, &info);
    GPU_TRACE("psyz_shader_created", shader ? 0 : -1, code_len, stage);
    if (!shader) {
        GpuFail("resource initialization", false);
        ERRORF("SDL_CreateGPUShader: %s", SDL_GetError());
    }
    return shader;
}

static SDL_GPUGraphicsPipeline* CreatePsxPipeline(
    SDL_GPUShader* vs, SDL_GPUShader* fs, BlendMode mode) {
    const SDL_GPUVertexBufferDescription vb_desc = {
        .slot = 0,
        .pitch = sizeof(Vertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX,
    };
    const SDL_GPUVertexAttribute attribs[] = {
        {.location = 0,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_SHORT2,
         .offset = offsetof(Vertex, x)},
        {.location = 1,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_USHORT4,
         .offset = offsetof(Vertex, u)},
        {.location = 2,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM,
         .offset = offsetof(Vertex, r)},
        {.location = 3,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4,
         .offset = offsetof(Vertex, twin)},
        {.location = 4,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
         .offset = offsetof(Vertex, polygon_uv)},
        {.location = 5,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset = offsetof(Vertex, polygon_rgb)},
        {.location = 6,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset = offsetof(Vertex, pgxp_pos)},
        {.location = 7,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4,
         .offset = offsetof(Vertex, uv_bounds)},
        {.location = 8,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
         .offset = offsetof(Vertex, hd_uv)},
        {.location = 9,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT4,
         .offset = offsetof(Vertex, polygon_gradient)},
        {.location = 10,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT4,
         .offset =
             offsetof(Vertex, polygon_gradient) + 4 * sizeof(unsigned int)},
        {.location = 11,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT2,
         .offset =
             offsetof(Vertex, polygon_gradient) + 8 * sizeof(unsigned int)},
        {.location = 12,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_SHORT4,
         .offset = offsetof(Vertex, polygon_coverage)},
        {.location = 13,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_SHORT4,
         .offset = offsetof(Vertex, polygon_coverage) + 4 * sizeof(short)},
    };
    // the shader outputs alpha 0 on B-F texels and alpha 1 on opaque ones
    static const SDL_GPUColorTargetBlendState blend[BLEND_COUNT] = {
        [BLEND_ADD] =
            {
                .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                .dst_color_blendfactor =
                    SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                .color_blend_op = SDL_GPU_BLENDOP_ADD,
                .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                .dst_alpha_blendfactor =
                    SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
                .enable_blend = true,
            },
        [BLEND_SUB] =
            {
                .src_color_blendfactor =
                    SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                .color_blend_op = SDL_GPU_BLENDOP_REVERSE_SUBTRACT,
                .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO,
                .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
                .enable_blend = true,
            },
        [BLEND_SUB_OPAQUE] =
            {
                .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
                .dst_color_blendfactor =
                    SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                .color_blend_op = SDL_GPU_BLENDOP_ADD,
                .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
                .dst_alpha_blendfactor =
                    SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
                .enable_blend = true,
            },
    };
    SDL_GPUColorTargetBlendState blend_state = blend[mode];
    if (mode == BLEND_MASK) {
        blend_state.color_write_mask = SDL_GPU_COLORCOMPONENT_A;
        blend_state.enable_color_write_mask = true;
    }
    const SDL_GPUColorTargetDescription target = {
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .blend_state = blend_state,
    };
    const SDL_GPUGraphicsPipelineCreateInfo info = {
        .vertex_shader = vs,
        .fragment_shader = fs,
        .vertex_input_state =
            {
                .vertex_buffer_descriptions = &vb_desc,
                .num_vertex_buffers = 1,
                .vertex_attributes = attribs,
                .num_vertex_attributes = LENU(attribs),
            },
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .rasterizer_state = {.enable_depth_clip = true},
        .target_info =
            {
                .color_target_descriptions = &target,
                .num_color_targets = 1,
            },
    };
    SDL_GPUGraphicsPipeline* pipe =
        SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!pipe) {
        ERRORF("SDL_CreateGPUGraphicsPipeline: %s", SDL_GetError());
    }
    return pipe;
}

// used only for a fast hardware ClearImage
static SDL_GPUGraphicsPipeline* CreateClearPipeline(
    SDL_GPUShader* vs, SDL_GPUShader* fs) {
    const SDL_GPUVertexBufferDescription vb_desc = {
        .slot = 0,
        .pitch = sizeof(Vertex),
        .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX,
    };
    const SDL_GPUVertexAttribute attribs[] = {
        {.location = 0,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_SHORT2,
         .offset = offsetof(Vertex, x)},
        {.location = 1,
         .buffer_slot = 0,
         .format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM,
         .offset = offsetof(Vertex, r)},
    };
    // blending disabled: the clear color (including alpha 0, the PS1 mask
    // bit) is written as-is, matching glClearColor(r, g, b, 0) + glClear
    const SDL_GPUColorTargetDescription target = {
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
    };
    const SDL_GPUGraphicsPipelineCreateInfo info = {
        .vertex_shader = vs,
        .fragment_shader = fs,
        .vertex_input_state =
            {
                .vertex_buffer_descriptions = &vb_desc,
                .num_vertex_buffers = 1,
                .vertex_attributes = attribs,
                .num_vertex_attributes = LENU(attribs),
            },
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP,
        .rasterizer_state = {.enable_depth_clip = true},
        .target_info =
            {
                .color_target_descriptions = &target,
                .num_color_targets = 1,
            },
    };
    SDL_GPUGraphicsPipeline* pipe =
        SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!pipe) {
        ERRORF("SDL_CreateGPUGraphicsPipeline: %s", SDL_GetError());
    }
    return pipe;
}

static void ExtraTextureReloadAll(void);

static bool CreateGpuResources(void) {
    const SDL_GPUTextureCreateInfo render_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage =
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = VRAM_W,
        .height = VRAM_H,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    vram_render = SDL_CreateGPUTexture(device, &render_info);
    SDL_GPUTextureCreateInfo sample_info = render_info;
    sample_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    sample_info.height = VRAM_H * (1 + PSYZ_EXTRA_BANKS);
    vram_sample = SDL_CreateGPUTexture(device, &sample_info);
    ExtraTextureReloadAll();
    sample_info.height = VRAM_H;
    blend_sample = SDL_CreateGPUTexture(device, &sample_info);
    if (!vram_render || !vram_sample || !blend_sample) {
        ERRORF("SDL_CreateGPUTexture: %s", SDL_GetError());
        return false;
    }

    const SDL_GPUSamplerCreateInfo sampler_info = {
        .min_filter = SDL_GPU_FILTER_NEAREST,
        .mag_filter = SDL_GPU_FILTER_NEAREST,
        .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
    };
    vram_sampler = SDL_CreateGPUSampler(device, &sampler_info);
    if (!vram_sampler) {
        ERRORF("SDL_CreateGPUSampler: %s", SDL_GetError());
        return false;
    }

    const SDL_GPUBufferCreateInfo vbuf_info = {
        .usage = SDL_GPU_BUFFERUSAGE_VERTEX,
        .size = MAX_VERTEX_COUNT * sizeof(Vertex),
    };
    vbuf = SDL_CreateGPUBuffer(device, &vbuf_info);
    const SDL_GPUBufferCreateInfo ibuf_info = {
        .usage = SDL_GPU_BUFFERUSAGE_INDEX,
        .size = MAX_INDEX_COUNT * sizeof(u16),
    };
    ibuf = SDL_CreateGPUBuffer(device, &ibuf_info);
    const SDL_GPUBufferCreateInfo clear_vbuf_info = {
        .usage = SDL_GPU_BUFFERUSAGE_VERTEX,
        .size = 4 * sizeof(Vertex),
    };
    clear_vbuf = SDL_CreateGPUBuffer(device, &clear_vbuf_info);
    if (!vbuf || !ibuf || !clear_vbuf) {
        ERRORF("SDL_CreateGPUBuffer: %s", SDL_GetError());
        return false;
    }

    const SDL_GPUTransferBufferCreateInfo vtx_transfer_info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size =
            MAX_VERTEX_COUNT * sizeof(Vertex) + MAX_INDEX_COUNT * sizeof(u16),
    };
    vtx_transfer = SDL_CreateGPUTransferBuffer(device, &vtx_transfer_info);
    const SDL_GPUTransferBufferCreateInfo upload_info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size = VRAM_BYTES,
    };
    tex_upload_transfer = SDL_CreateGPUTransferBuffer(device, &upload_info);
    const SDL_GPUTransferBufferCreateInfo download_info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
        .size = VRAM_BYTES,
    };
    tex_download_transfer = SDL_CreateGPUTransferBuffer(device, &download_info);
    if (!vtx_transfer || !tex_upload_transfer || !tex_download_transfer) {
        ERRORF("SDL_CreateGPUTransferBuffer: %s", SDL_GetError());
        return false;
    }

    SDL_GPUShader* psx_vs =
        CreateShader(psx_vert, psx_vert_len, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    SDL_GPUShader* psx_fs = CreateShader(
        psx_frag, psx_frag_len, SDL_GPU_SHADERSTAGE_FRAGMENT, 3, 1);
    SDL_GPUShader* clear_vs = CreateShader(
        clear_vert, clear_vert_len, SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    SDL_GPUShader* clear_fs = CreateShader(
        clear_frag, clear_frag_len, SDL_GPU_SHADERSTAGE_FRAGMENT, 0, 0);
    bool shaders_ok = psx_vs && psx_fs && clear_vs && clear_fs;
    if (shaders_ok) {
        for (int i = 0; i < BLEND_COUNT; i++) {
            pipe_tri[i] = CreatePsxPipeline(psx_vs, psx_fs, (BlendMode)i);
        }
        pipe_clear = CreateClearPipeline(clear_vs, clear_fs);
    }
    if (psx_vs) {
        SDL_ReleaseGPUShader(device, psx_vs);
    }
    if (psx_fs) {
        SDL_ReleaseGPUShader(device, psx_fs);
    }
    if (clear_vs) {
        SDL_ReleaseGPUShader(device, clear_vs);
    }
    if (clear_fs) {
        SDL_ReleaseGPUShader(device, clear_fs);
    }
    for (int i = 0; i < BLEND_COUNT; i++) {
        shaders_ok = shaders_ok && pipe_tri[i];
    }
    if (!shaders_ok || !pipe_clear)
        return false;
#ifdef PE_PS5_GPU_NATIVE
    /* New GPU texture contents are undefined. Establish native black/mask0
     * BEFORE any upscaled target or display can sample it; no game upload
     * exists yet. */
    SDL_GPUCommandBuffer* initial = AcquireCmd();
    if (!initial)
        return false;
    const SDL_GPUColorTargetInfo black = {
        .texture = vram_render,
        .clear_color = {0, 0, 0, 0},
        .load_op = SDL_GPU_LOADOP_CLEAR,
        .store_op = SDL_GPU_STOREOP_STORE};
    SDL_GPURenderPass* clear_pass =
        SDL_BeginGPURenderPass(initial, &black, 1, NULL);
    if (!clear_pass)
        return GpuFail("initial native VRAM black clear", false);
    SDL_EndGPURenderPass(clear_pass);
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(initial);
    if (!copy)
        return GpuFail("initial native VRAM sampler copy", false);
    const SDL_GPUTextureLocation source = {.texture = vram_render},
                                 sample = {.texture = vram_sample},
                                 blend = {.texture = blend_sample};
    SDL_CopyGPUTextureToTexture(
        copy, &source, &sample, VRAM_W, VRAM_H, 1, false);
    SDL_CopyGPUTextureToTexture(
        copy, &source, &blend, VRAM_W, VRAM_H, 1, false);
    SDL_EndGPUCopyPass(copy);
    if (!SubmitCmdAndWait())
        return false;
    INFOF("Startup VRAM initialized: native=1024x512 black/mask0 "
          "sampler_copies=2 completion=fence; first_present_pending=1");
#endif
    return true;
}

#ifdef PE_PS5
/* Snapshot before later boot/audio calls can replace SDL's thread error. */
static char ps5_platform_init_error[1024];
int Psyz_PS5PlatformReady(void) {
    return !gpu_failed && is_platform_init_successful &&
#ifdef PE_PS5_GPU_NATIVE
           device && sdl3_window && swapchain_ok && vram_render;
#else
           (!ps5_interactive_software || sdl3_window != NULL);
#endif
}
const char* Psyz_PS5PlatformInitError(void) {
    return ps5_platform_init_error[0]
               ? ps5_platform_init_error
               : "platform did not complete initialization";
}
#endif

static SDL_GPUDevice* CreatePsyzGpuDevice(void) {
#ifdef PE_PS5
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props)
        return NULL;
    SDL_GPUDevice* created = NULL;
    if (SDL_SetBooleanProperty(
            props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true) &&
        SDL_SetBooleanProperty(
            props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, false) &&
        SDL_SetBooleanProperty(
            props, CPE_PROP_GPU_DEVICE_CREATE_PS5_RADV_NONCONFORMANT_BOOLEAN,
            true)) {
        GPU_TRACE("ps5_radv_nonconformant_opt_in_requested", 0, 1, 0);
        created = SDL_CreateGPUDeviceWithProperties(props);
    }
    /* Preserve the actual creation/property error across property teardown. */
    char first[512];
    if (!created)
        SDL_strlcpy(first, SDL_GetError(), sizeof(first));
    SDL_DestroyProperties(props);
    if (!created)
        SDL_SetError("%s", first);
    return created;
#else
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props)
        return NULL;
#if defined(_WIN32)
    SDL_SetBooleanProperty(
        props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN, true);
#elif defined(__APPLE__)
    SDL_SetBooleanProperty(
        props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN, true);
#else
    SDL_SetBooleanProperty(
        props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
#endif
    SDL_SetBooleanProperty(
        props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, false);
    /* SDL requires these Vulkan features unless told otherwise, and then finds
     * no usable device on GPUs without them, such as Android's Mali. Nothing
     * here uses them. Without depth clamping every pipeline, the overlays'
     * too, must set enable_depth_clip. */
    SDL_SetBooleanProperty(
        props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
    SDL_SetBooleanProperty(
        props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN,
        false);
    SDL_SetBooleanProperty(
        props,
        SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN,
        false);
    SDL_SetBooleanProperty(
        props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, false);
    SDL_GPUDevice* created = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props); /* keeps SDL_GetError */
    return created;
#endif
}

static char platform_init_error[512];
const char* Psyz_VideoInitError(void) { return platform_init_error; }

static bool PlatformInitFailed(const char* step) {
    SDL_snprintf(platform_init_error, sizeof(platform_init_error), "%s: %s",
                 step, SDL_GetError());
    ERRORF("%s", platform_init_error);
    return false;
}

bool InitPlatform() {
    if (gpu_failed)
        return false;
    if (is_platform_initialized) {
        return is_platform_init_successful;
    }
    is_platform_initialized = true; // don't re-initialize on failures

    const char* headless = SDL_getenv("PSYZ_HEADLESS");
    headless_renderer = headless && strcmp(headless, "1") == 0;
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (headless && strcmp(headless, "gpu") == 0) {
        SDL_strlcpy(
            ps5_platform_init_error,
            "PS5 GPU headless mode is unavailable in the software build",
            sizeof(ps5_platform_init_error));
        ERRORF("%s", ps5_platform_init_error);
        return false;
    }
    ps5_interactive_software = !headless_renderer;
    if (ps5_interactive_software) {
        // PE_PS5 software presentation uses the existing CPU PS1 rasterizer.
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) {
            SDL_strlcpy(ps5_platform_init_error, SDL_GetError(),
                        sizeof(ps5_platform_init_error));
            ERRORF("SDL_Init: %s", ps5_platform_init_error);
            return false;
        }
        sdl3_window = SDL_CreateWindow(window_title, 640, 480, 0);
        if (!sdl3_window || !SDL_GetWindowSurface(sdl3_window)) {
            SDL_strlcpy(ps5_platform_init_error, SDL_GetError(),
                        sizeof(ps5_platform_init_error));
            ERRORF("PS5 software window: %s", ps5_platform_init_error);
            return false;
        }
        headless_renderer =
            true; // routes primitives to the software rasterizer
        hidden_gpu_renderer = false;
        SoftwareRasterizer_Reset();
        vsync_mode =
            PSYZ_VSYNC_OFF; // common timing code paces the CPU renderer
        Sdl3Common_TimingInit();
        is_window_visible = true;
        is_platform_init_successful = true;
        return true;
    }
#endif
    hidden_gpu_renderer = headless && strcmp(headless, "gpu") == 0;
    if (headless_renderer) {
        if (!SDL_Init(SDL_INIT_EVENTS)) {
#ifdef PE_PS5
            SDL_strlcpy(ps5_platform_init_error, SDL_GetError(),
                        sizeof(ps5_platform_init_error));
#endif
            return false;
        }
        SoftwareRasterizer_Reset();
        vsync_mode = PSYZ_VSYNC_LIMITLESS;
        Sdl3Common_TimingInit();
        is_platform_init_successful = true;
        return true;
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        return PlatformInitFailed("SDL_Init");
    }

    GPU_TRACE("requested_SDL_GPU_SPIRV", 0, internal_res, 0);
    device = CreatePsyzGpuDevice();
    if (!device) {
        return PlatformInitFailed("SDL_CreateGPUDevice");
    }
    const SDL_PropertiesID gpu = SDL_GetGPUDeviceProperties(device);
    INFOF(
        "SDL_GPU with driver %s: %s, %s %s", SDL_GetGPUDeviceDriver(device),
        SDL_GetStringProperty(gpu, SDL_PROP_GPU_DEVICE_NAME_STRING, "?"),
        SDL_GetStringProperty(gpu, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, ""),
        SDL_GetStringProperty(
            gpu, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING,
            SDL_GetStringProperty(
                gpu, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, "")));
    command_descriptor_limit =
        !strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") ? 1024u : 0u;
    /* Exercise the same command boundaries with other backends in headless
     * tests. */
    const char* descriptor_limit =
        SDL_getenv("PSYZ_GPU_COMMAND_DESCRIPTOR_LIMIT");
    if (descriptor_limit) {
        int value = SDL_atoi(descriptor_limit);
        if (value >= 4 && value <= 1024)
            command_descriptor_limit = (unsigned)value;
    }

#ifdef PLATFORM_IOS
    const SDL_WindowFlags window_flags =
        SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#else
    const SDL_WindowFlags window_flags =
        SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE |
        SDL_WINDOW_HIGH_PIXEL_DENSITY;
#endif
    sdl3_window = SDL_CreateWindow(
        window_title, DEFAULT_FRONT_W, DEFAULT_FRONT_H, window_flags);
    if (!sdl3_window) {
        return PlatformInitFailed("SDL_CreateWindow");
    }

    // useful for offscreen rendering with SDL_VIDEODRIVER=offscreen
    swapchain_ok = !hidden_gpu_renderer &&
                   SDL_ClaimWindowForGPUDevice(device, sdl3_window);
    if (swapchain_ok) {
        swapchain_present_mode = SDL_GPU_PRESENTMODE_VSYNC;
    } else if (!hidden_gpu_renderer) {
#ifdef PE_PS5_GPU_NATIVE
        SDL_strlcpy(ps5_platform_init_error, SDL_GetError(),
                    sizeof(ps5_platform_init_error));
        ERRORF("Native GPU swapchain unavailable: %s", ps5_platform_init_error);
        return false;
#endif
        WARNF("no swapchain, presentation disabled: %s", SDL_GetError());
    }

    SDL_SetAtomicInt(&swapchain_resize_pending, 0);
    SDL_AddEventWatch(WatchSwapchainResize, NULL);
    SDL_GetWindowSizeInPixels(
        sdl3_window, &swapchain_window_w, &swapchain_window_h);
    swapchain_window_fullscreen =
        SDL_GetWindowFlags(sdl3_window) & SDL_WINDOW_FULLSCREEN;

    if (!CreateGpuResources()) {
        return PlatformInitFailed("GPU resources");
    }

    cur_tpage = 0;
    if (hidden_gpu_renderer)
        vsync_mode = PSYZ_VSYNC_LIMITLESS;
    Sdl3Common_TimingInit();

    is_platform_init_successful = true;
    if (overlay_init_cb) {
        overlay_init_cb(sdl3_window, device);
    }
    return true;
}

static bool UseSoftwareBackend(void) {
    if (!is_platform_initialized)
        InitPlatform();
#ifdef PE_PS5
    /* CPU mode remains CPU even when initialization failed. Readiness is
     * reported separately; never route a failed CPU boot to GPU. */
    return ps5_interactive_software || headless_renderer;
#else
    return headless_renderer;
#endif
}

int Psyz_CpuGeometryAvailable(void) {
#ifdef PE_PS5
    return is_platform_init_successful && ps5_interactive_software &&
           sdl3_window;
#else
    return 0;
#endif
}
int Psyz_CpuGeometryConfigure(unsigned scale) {
    if (!CpuGeometryScaleValid(scale))
        return -1;
    /* Before initialization retain a valid request. Ready-gating is repeated by
     * the presenter and Host_ApplyOptions after Boot_InitSystem. */
#ifdef PE_PS5
    if (is_platform_initialized && !Psyz_CpuGeometryAvailable() && scale != 1)
        return -1;
    if (scale != cpu_geometry_scale)
        SoftwareRasterizer_Reject2x();
    cpu_geometry_scale = scale;
    return 0;
#else
    return scale == 1 ? 0 : -1;
#endif
}
static bool PlatformBackend_SetDriverVsync(bool enable) {
    if (!device || !swapchain_ok) {
        return false;
    }
    SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;
    if (!enable) {
        if (SDL_WindowSupportsGPUPresentMode(
                device, sdl3_window, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
            mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
        } else if (SDL_WindowSupportsGPUPresentMode(
                       device, sdl3_window, SDL_GPU_PRESENTMODE_MAILBOX)) {
            mode = SDL_GPU_PRESENTMODE_MAILBOX;
        }
    }
    if (mode != swapchain_present_mode) {
        if (!SDL_SetGPUSwapchainParameters(
                device, sdl3_window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode)) {
            ERRORF("could not set swapchain present mode: %s", SDL_GetError());
            SDL_ReleaseWindowFromGPUDevice(device, sdl3_window);
            swapchain_ok = false;
            return false;
        }
        swapchain_present_mode = mode;
    }
    return enable && mode == SDL_GPU_PRESENTMODE_VSYNC;
}

static void UpdateScissor(void);

static SDL_GPUTexture* GetRenderTarget(void) {
    return scaled_vram_render ? scaled_vram_render : vram_render;
}

static SDL_Rect vram_dirty = {0, 0, 0, 0};
static void MarkVramDirty(SDL_Rect r) {
    DuckDirty(r);
    if (r.w <= 0 || r.h <= 0) {
        return;
    }
    int x0 = CLAMP(r.x, 0, VRAM_W);
    int y0 = CLAMP(r.y, 0, VRAM_H);
    int x1 = CLAMP(r.x + r.w, 0, VRAM_W);
    int y1 = CLAMP(r.y + r.h, 0, VRAM_H);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    DialogueFontDirty((SDL_Rect){x0, y0, x1 - x0, y1 - y0});
    if (vram_dirty.w <= 0 || vram_dirty.h <= 0) {
        vram_dirty = (SDL_Rect){x0, y0, x1 - x0, y1 - y0};
        return;
    }
    int ux0 = x0 < vram_dirty.x ? x0 : vram_dirty.x;
    int uy0 = y0 < vram_dirty.y ? y0 : vram_dirty.y;
    int ux1 =
        x1 > vram_dirty.x + vram_dirty.w ? x1 : vram_dirty.x + vram_dirty.w;
    int uy1 =
        y1 > vram_dirty.y + vram_dirty.h ? y1 : vram_dirty.y + vram_dirty.h;
    vram_dirty = (SDL_Rect){ux0, uy0, ux1 - ux0, uy1 - uy0};
}
static void ResetVramDirty(void) { vram_dirty = (SDL_Rect){0, 0, 0, 0}; }

/* Extra texture banks live in vram_sample below the VRAM. Their pixels are kept
 * in memory too, for the software renderer and to fill a new texture after a
 * reset. [first, last) is the range of rows the GPU doesn't have yet. */
static struct {
    int first, last;
} extra_texture_dirty[PSYZ_EXTRA_BANKS + 1];

static void ExtraTextureReloadAll(void) {
    for (int bank = 1; bank <= PSYZ_EXTRA_BANKS; ++bank) {
        extra_texture_dirty[bank].first = 0;
        extra_texture_dirty[bank].last = psyz_extra_texture[bank] ? VRAM_H : 0;
    }
}

/* The bank bits of a tpage, or 0 when nothing is loaded there. */
static u16 ExtraTextureBits(u16 tpage) {
    const u16 bits = tpage & PSYZ_TPAGE_BANK_MASK;
    return psyz_extra_texture[bits >> 9] ? bits : 0;
}

static void ExtraTextureUpload(SDL_GPUCopyPass* copy) {
    for (int bank = 1; bank <= PSYZ_EXTRA_BANKS; ++bank) {
        const int first = extra_texture_dirty[bank].first;
        const int rows = extra_texture_dirty[bank].last - first;
        if (rows <= 0 || !psyz_extra_texture[bank])
            continue;
        u8* map = SDL_MapGPUTransferBuffer(device, tex_upload_transfer, true);
        if (!map) {
            ERRORF("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
            return;
        }
        ConvertRgb5551ToRgba8888(psyz_extra_texture[bank] + first * VRAM_W, map,
                                 (size_t)rows * VRAM_W);
        SDL_UnmapGPUTransferBuffer(device, tex_upload_transfer);
        const SDL_GPUTextureTransferInfo src = {
            .transfer_buffer = tex_upload_transfer,
            .pixels_per_row = VRAM_W,
            .rows_per_layer = (Uint32)rows};
        const SDL_GPUTextureRegion dst = {
            .texture = vram_sample,
            .y = (Uint32)(bank * VRAM_H + first),
            .w = VRAM_W,
            .h = (Uint32)rows,
            .d = 1};
        SDL_UploadToGPUTexture(copy, &src, &dst, false);
        extra_texture_dirty[bank].first = extra_texture_dirty[bank].last = 0;
    }
}

int Psyz_GpuGetExtraTextureBankCount(void) { return PSYZ_EXTRA_BANKS; }

int Psyz_GpuLoadExtraTexture(
    int bank, int x, int y, int w, int h, const unsigned short* pixels) {
    if (bank < 1 || bank > PSYZ_EXTRA_BANKS || !pixels || x < 0 || y < 0 ||
        w <= 0 || h <= 0 || x > VRAM_W - w || y > VRAM_H - h)
        return -1;
    Psyz_GpuFlushQueued(); // queued primitives keep what they were drawn with
    if (!psyz_extra_texture[bank]) {
        psyz_extra_texture[bank] = calloc(VRAM_W * VRAM_H, sizeof(u16));
        if (!psyz_extra_texture[bank])
            return -1;
        extra_texture_dirty[bank].first = 0;
        extra_texture_dirty[bank].last = VRAM_H;
    }
    BankHdChanged(bank, x, y, w, h);
    for (int row = 0; row < h; ++row)
        memcpy(psyz_extra_texture[bank] + (y + row) * VRAM_W + x,
               pixels + (size_t)row * w, (size_t)w * sizeof(u16));
    if (extra_texture_dirty[bank].last <= extra_texture_dirty[bank].first) {
        extra_texture_dirty[bank].first = y;
        extra_texture_dirty[bank].last = y + h;
    } else {
        extra_texture_dirty[bank].first =
            SDL_min(extra_texture_dirty[bank].first, y);
        extra_texture_dirty[bank].last =
            SDL_max(extra_texture_dirty[bank].last, y + h);
    }
    return 0;
}

int Psyz_GpuClearExtraTextureBank(int bank) {
    if (bank < 1 || bank > PSYZ_EXTRA_BANKS)
        return -1;
    Psyz_GpuFlushQueued();
    BankHdChanged(bank, 0, 0, VRAM_W, VRAM_H);
    free(psyz_extra_texture[bank]);
    psyz_extra_texture[bank] = NULL;
    extra_texture_dirty[bank].first = extra_texture_dirty[bank].last = 0;
    return 0;
}

#include "bank_hd.h"

// mirror a native VRAM region into the scaled render target
static void SyncNativeVramToScaled(int x, int y, int w, int h) {
    if ((!scaled_vram_render && !interpolated_vram) || w <= 0 || h <= 0) {
        return;
    }
    SDL_GPUCommandBuffer* cmd = ReserveDrawDescriptors(2);
    if (!cmd) {
        return;
    }
    SDL_GPUTexture* targets[] = {
        scaled_vram_render,
        interpolated_scale == internal_res ? interpolated_vram : NULL};
    for (unsigned i = 0; i < 2; ++i) {
        if (!targets[i])
            continue;
        const SDL_GPUBlitInfo blit = {
            .source = {.texture = vram_render,
                       .x = (Uint32)x,
                       .y = (Uint32)y,
                       .w = (Uint32)w,
                       .h = (Uint32)h},
            .destination = {.texture = targets[i],
                            .x = (Uint32)(x * internal_res),
                            .y = (Uint32)(y * internal_res),
                            .w = (Uint32)(w * internal_res),
                            .h = (Uint32)(h * internal_res)},
            .load_op = SDL_GPU_LOADOP_LOAD,
            .filter = SDL_GPU_FILTER_NEAREST,
        };
        SDL_BlitGPUTexture(cmd, &blit);
    }
}

static void ReleaseTransientDisplayTextures(void) {
    if (!device)
        return;
    if (interpolated_vram) {
        if (!SubmitCmdAndWait() || !SDL_WaitForGPUIdle(device))
            return;
        SDL_ReleaseGPUTexture(device, interpolated_vram);
        interpolated_vram = NULL;
    }
    interpolated_scale = 0;
    Psyz_GpuResetInterpolation();
    if (presentation_display) {
        SDL_ReleaseGPUTexture(device, presentation_display);
        presentation_display = NULL;
        presentation_width = presentation_height = 0;
    }
    if (antialias_display) {
        SDL_ReleaseGPUTexture(device, antialias_display);
        antialias_display = NULL;
        antialias_width = antialias_height = 0;
    }
    if (prescale_display) {
        SDL_ReleaseGPUTexture(device, prescale_display);
        prescale_display = NULL;
        prescale_width = prescale_height = 0;
    }
}

static bool CreateScaledVramTarget(unsigned n) {
    /* Settings changes can otherwise leave several generations resident on
     * a small/shared GPU. Finish the old work before allocating a new pair. */
    ReleaseTransientDisplayTextures();
    if (!SubmitCmdAndWait() || !SDL_WaitForGPUIdle(device))
        return false;
    const SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage =
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = VRAM_W * n,
        .height = VRAM_H * n,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture* render = SDL_CreateGPUTexture(device, &info);
    SDL_GPUTextureCreateInfo sample_info = info;
    sample_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    SDL_GPUTexture* sample =
        render ? SDL_CreateGPUTexture(device, &sample_info) : NULL;
    if (!render || !sample) {
        ERRORF(
            "scaled VRAM texture creation failed (%dx): %s", n, SDL_GetError());
        if (render)
            SDL_ReleaseGPUTexture(device, render);
        if (sample)
            SDL_ReleaseGPUTexture(device, sample);
        /* Release partial allocations before the next draw needs uniforms. */
        SDL_WaitForGPUIdle(device);
        return false;
    }
    if (scaled_vram_render)
        SDL_ReleaseGPUTexture(device, scaled_vram_render);
    if (scaled_blend_sample)
        SDL_ReleaseGPUTexture(device, scaled_blend_sample);
    scaled_vram_render = render;
    scaled_blend_sample = sample;
    SDL_WaitForGPUIdle(device);
    return true;
}

// ensure scaled VRAM does not exceed max allowed texture size
static unsigned AdjustInternalRes(unsigned scale) {
    unsigned n = scale;
    const unsigned max_dim = 16384; // max theoretical texture size
    unsigned vram_dim = VRAM_W > VRAM_H ? VRAM_W : VRAM_H;
    while (n > 1 && vram_dim * n > max_dim) {
        n--;
    }
    if (n != scale) {
        WARNF("internal resolution %dx exceeds max texture size, "
              "fallback to internal resolution %dx",
              scale, n);
    }
    return n;
}

static void ApplyPendingInternalRes(void) {
    unsigned n =
        AdjustInternalRes(set_internal_res * (set_antialiasing ? 2u : 1u));
    bool want_scaled =
        n > 1 || set_geometry_correction || set_effect_geometry_correction ||
        set_model_filtering || set_sprite_filtering;
    bool have_scaled = scaled_vram_render != NULL;
    if (n == internal_res && set_geometry_correction == geometry_correction &&
        set_effect_geometry_correction == effect_geometry_correction &&
        set_antialiasing == antialiasing &&
        set_model_filtering == model_filtering &&
        set_sprite_filtering == sprite_filtering &&
        want_scaled == have_scaled) {
        return;
    }
    if (!sdl3_window || !is_platform_init_successful) {
        return;
    }
    Draw_FlushBuffer(); // render pending prims with the old multiplier
    Psyz_GpuResetInterpolation();
    if (want_scaled && (n != internal_res || !have_scaled)) {
        bool created = CreateScaledVramTarget(n);
        if (!created) {
            /* Keep the working target and AA mode, rather than losing the
             * framebuffer and retrying an impossible size on each setting. */
            unsigned requested_n = n;
            n = internal_res;
            set_antialiasing = antialiasing;
            set_internal_res = n / (antialiasing ? 2u : 1u);
            if (!have_scaled && requested_n > 1 &&
                (set_geometry_correction || set_effect_geometry_correction ||
                 set_model_filtering || set_sprite_filtering) &&
                CreateScaledVramTarget(1)) {
                have_scaled = true;
                created = true;
            }
            if (!have_scaled) {
                set_geometry_correction = set_effect_geometry_correction =
                    set_model_filtering = set_sprite_filtering = false;
            }
            want_scaled = have_scaled;
        }
        if (created) {
            // upscale the whole native VRAM into the freshly created scaled
            // target
            SDL_GPUCommandBuffer* cmd = ReserveDrawDescriptors(1);
            if (cmd) {
                const SDL_GPUBlitInfo blit = {
                    .source = {.texture = vram_render,
                               .w = VRAM_W,
                               .h = VRAM_H},
                    .destination = {.texture = scaled_vram_render,
                                    .w = VRAM_W * n,
                                    .h = VRAM_H * n},
                    .load_op = SDL_GPU_LOADOP_DONT_CARE,
                    .filter = SDL_GPU_FILTER_NEAREST,
                };
                SDL_BlitGPUTexture(cmd, &blit);
            }
        }
    } else if (!want_scaled && scaled_vram_render) {
        ReleaseTransientDisplayTextures();
        SDL_ReleaseGPUTexture(device, scaled_vram_render);
        scaled_vram_render = NULL;
        if (scaled_blend_sample) {
            SDL_ReleaseGPUTexture(device, scaled_blend_sample);
            scaled_blend_sample = NULL;
        }
    }
    if (!set_antialiasing && antialias_display) {
        SDL_ReleaseGPUTexture(device, antialias_display);
        antialias_display = NULL;
        antialias_width = antialias_height = 0;
    }
    internal_res = n;
    geometry_correction = set_geometry_correction;
    if (geometry_correction || set_effect_geometry_correction) {
        pgxp_trace_budget = 4;
        pgxp_mixed_polygons = pgxp_none_polygons = 0;
        Psyz_PgxpTraceReasonsEnable(1);
        pgxp_valid_polygons = pgxp_fallback_polygons = pgxp_nonfinite_polygons =
            0;
    }
    effect_geometry_correction = set_effect_geometry_correction;
    antialiasing = set_antialiasing;
    model_filtering = set_model_filtering;
    sprite_filtering = set_sprite_filtering;
    if (!geometry_correction && !effect_geometry_correction)
        Psyz_PgxpTraceReasonsEnable(0);
    Psyz_PgxpSetActive(!UseSoftwareBackend() &&
                       (geometry_correction || effect_geometry_correction ||
                        model_filtering || interpolation_enabled));
    Psyz_PgxpSetCulling(geometry_correction);
    Psyz_PgxpSetEffectEnabled(effect_geometry_correction);
    UpdateScissor();
    INFOF("internal resolution set to %dx (%dx%d), geometry_correction=%d", n,
          VRAM_W * n, VRAM_H * n, (int)geometry_correction);
}

/* Display-only title material. Native RGB24 pixels remain the UI authority. */
static SDL_Surface *title_image, *title_base, *title_output;
static u8* title_reference;
static int title_width, title_height;
static char title_path[4096];
static uint64_t title_hash;
typedef struct {
    SDL_GPUTexture* texture;
    SDL_GPUTransferBuffer* transfer;
    unsigned width, height, generation;
} DisplayImage;

static DisplayImage title_gpu;
static unsigned title_generation;

static void ReleaseDisplayImage(DisplayImage* image) {
    if (image->texture)
        SDL_ReleaseGPUTexture(device, image->texture);
    if (image->transfer)
        SDL_ReleaseGPUTransferBuffer(device, image->transfer);
    *image = (DisplayImage){0};
}
static bool title_present_active;

/* CPU title enhancement is explicitly opt-in and never grants GPU atlas
 * support. */
static bool Ps5CpuTitleEnabled(void) {
#ifdef PE_PS5
    const char* enabled = SDL_getenv("PE_PS5_HD_TITLE");
    return ps5_interactive_software && !headless_renderer && sdl3_window &&
           is_platform_init_successful && enabled && !strcmp(enabled, "1");
#else
    return false;
#endif
}

int Psyz_VideoSetRgb24Backdrop(
    const char* filename, const unsigned char* reference, int width, int height,
    int top, int bottom) {
    if (filename && reference &&
        (width <= 0 || width > 1024 || height <= 0 || top < 0 || bottom < 0 ||
         height > 512 || top > 512 - height || bottom > 512 - height - top ||
         strlen(filename) >= sizeof(title_path)))
        return -1;
    if (filename && title_image && !strcmp(filename, title_path) && reference &&
        width == title_width && top + height + bottom == title_height &&
        top >= 0 && height > 0 && top + height <= title_height &&
        !memcmp(title_reference + (size_t)top * width * 3, reference,
                (size_t)width * height * 3))
        return 1;
    if (title_image)
        SDL_DestroySurface(title_image);
    if (title_base)
        SDL_DestroySurface(title_base);
    if (title_output)
        SDL_DestroySurface(title_output);
    title_image = title_base = title_output = NULL;
    free(title_reference);
    title_reference = NULL;
    title_path[0] = 0;
    title_hash = 0;
    if (!filename || !reference ||
        (UseSoftwareBackend() && !Ps5CpuTitleEnabled()))
        return 0;
    if (width <= 0 || width > 1024 || height <= 0 || top < 0 || bottom < 0 ||
        height > 512 || top > 512 - height || bottom > 512 - height - top ||
        strlen(filename) >= sizeof(title_path))
        return -1;
    SDL_Surface* source = LoadHdImage(filename);
    if (!source)
        return 0;
    if (source->w <= 0 || source->w > 4096 || source->h <= 0 ||
        source->h > 4096) {
        SDL_DestroySurface(source);
        return -1;
    }
    title_image = SDL_ConvertSurface(source, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(source);
    title_width = width;
    title_height = top + height + bottom;
    title_reference = calloc((size_t)width * title_height, 3);
    if (!title_image || !title_reference) {
        if (title_image)
            SDL_DestroySurface(title_image);
        title_image = NULL;
        free(title_reference);
        title_reference = NULL;
        return -1;
    }
    memcpy(title_reference + (size_t)top * width * 3, reference,
           (size_t)width * height * 3);
    SDL_strlcpy(title_path, filename, sizeof(title_path));
    return 1;
}

static SDL_Surface* BuildTitleDisplay(const u8* rgb) {
    if ((!sprite_atlases_enabled && !Ps5CpuTitleEnabled()) || !title_image ||
        display_size.x != title_width || display_size.y != title_height)
        return NULL;
    unsigned n = SDL_clamp((unsigned)(title_image->h / title_height), 1u, 4u);
    const bool title_wide = widescreen && !Ps5CpuTitleEnabled();
    unsigned h = title_height * n,
             w = title_wide ? (h * 16u + 8u) / 9u : title_width * n;
    if (!title_output || title_output->w != (int)w ||
        title_output->h != (int)h) {
        if (title_base)
            SDL_DestroySurface(title_base);
        if (title_output)
            SDL_DestroySurface(title_output);
        title_base = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
        title_output = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
        if (!title_base || !title_output) {
            if (title_base)
                SDL_DestroySurface(title_base);
            if (title_output)
                SDL_DestroySurface(title_output);
            title_base = title_output = NULL;
            return NULL;
        }
        SDL_Rect source = {0, 0, title_image->w, title_image->h};
        if (!title_wide) {
            source.w = SDL_min(source.w, source.h * 4 / 3);
            source.x = (title_image->w - source.w) / 2;
            if (Ps5CpuTitleEnabled()) {
                source.h = SDL_min(source.h, source.w * 3 / 4);
                source.y = (title_image->h - source.h) / 2;
            }
        }
        if (!SDL_BlitSurfaceScaled(
                title_image, &source, title_base, NULL, SDL_SCALEMODE_LINEAR))
            return NULL;
        title_hash = 0;
    }
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < (size_t)title_width * title_height * 3; ++i)
        hash = (hash ^ rgb[i]) * UINT64_C(1099511628211);
    if (title_hash == hash)
        return title_output;
    if (!SDL_BlitSurface(title_base, NULL, title_output, NULL))
        return NULL;
    int margin = ((int)w - title_width * (int)n) / 2;
    for (int y = 0; y < title_height; ++y)
        for (int x = 0; x < title_width; ++x) {
            size_t at = ((size_t)y * title_width + x) * 3;
            if (!memcmp(rgb + at, title_reference + at, 3))
                continue;
            u8 color[4] = {rgb[at], rgb[at + 1], rgb[at + 2], 255};
            u32 value;
            memcpy(&value, color, 4);
            for (unsigned dy = 0; dy < n; ++dy) {
                u32* row = (u32*)((u8*)title_output->pixels +
                                  (y * n + dy) * title_output->pitch) +
                           margin + x * n;
                for (unsigned dx = 0; dx < n; ++dx)
                    row[dx] = value;
            }
        }
    title_hash = hash;
    ++title_generation;
    return title_output;
}

static SDL_GPUTexture* UploadDisplayImage(
    DisplayImage* image, SDL_Surface* surface, unsigned generation) {
    unsigned width = surface->w, height = surface->h;
    /* Direct3D 12 wants 256-byte rows. Otherwise SDL copies the picture again
     * for each upload, reading it back from slow write-combined memory. */
    const unsigned row = (width + 63) & ~63u;
    if (!image->texture || image->width != width || image->height != height) {
        ReleaseDisplayImage(image);
        SDL_GPUTextureCreateInfo info = {
            .type = SDL_GPU_TEXTURETYPE_2D,
            .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
            .width = width,
            .height = height,
            .layer_count_or_depth = 1,
            .num_levels = 1};
        SDL_GPUTransferBufferCreateInfo transfer = {
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
            .size = row * height * 4};
        image->texture = SDL_CreateGPUTexture(device, &info);
        image->transfer = SDL_CreateGPUTransferBuffer(device, &transfer);
        if (!image->texture || !image->transfer) {
            ReleaseDisplayImage(image);
            return NULL;
        }
        image->width = width;
        image->height = height;
    } else if (image->generation == generation) {
        return image->texture;
    }

    u8* mapped = SDL_MapGPUTransferBuffer(device, image->transfer, true);
    if (!mapped)
        return NULL;
    for (unsigned y = 0; y < height; ++y)
        memcpy(mapped + (size_t)y * row * 4,
               (u8*)surface->pixels + (size_t)y * surface->pitch, width * 4);
    SDL_UnmapGPUTransferBuffer(device, image->transfer);
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd)
        return NULL;
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy)
        return NULL;
    SDL_GPUTextureTransferInfo src = {.transfer_buffer = image->transfer,
                                      .pixels_per_row = row,
                                      .rows_per_layer = height};
    SDL_GPUTextureRegion dst = {
        .texture = image->texture, .w = width, .h = height, .d = 1};
    SDL_UploadToGPUTexture(copy, &src, &dst, false);
    SDL_EndGPUCopyPass(copy);
    image->generation = generation;
    return image->texture;
}

typedef struct {
    int y;
    SDL_Surface* surface;
    DisplayImage gpu;
    unsigned generation;
} MovieFrame;

static MovieFrame movie_frames[2];

static MovieFrame* FindMovieFrame(int y) {
    for (unsigned i = 0; i < 2; ++i)
        if (movie_frames[i].surface && movie_frames[i].y == y)
            return &movie_frames[i];
    return NULL;
}

int Psyz_VideoSetMovieFrame(int page_y, const char* filename) {
    if (page_y < 0) {
        for (unsigned i = 0; i < 2; ++i) {
            SDL_DestroySurface(movie_frames[i].surface);
            ReleaseDisplayImage(&movie_frames[i].gpu);
            movie_frames[i] = (MovieFrame){0};
        }
        StopMoviePrefetch();
        return 0;
    }
    MovieFrame* frame = FindMovieFrame(page_y);
    if (!frame) {
        if (!filename)
            return 0;
        for (unsigned i = 0; i < 2; ++i)
            if (!movie_frames[i].surface) {
                frame = &movie_frames[i];
                break;
            }
    }
    if (!frame)
        return 0;
    SDL_DestroySurface(frame->surface);
    frame->surface = NULL;
    if (!filename || UseSoftwareBackend())
        return 0;
    frame->surface = TakeMovieImage(filename);
    if (!frame->surface)
        return 0;
    frame->y = page_y;
    ++frame->generation;
    return 1;
}

static SDL_GPUTexture* PrepareRgb24Display(void) {
    u8* rgb = Sdl3Common_ReadRgb24(
        display_area.x, display_area.y, display_size.x, display_size.y);
    title_present_active = false;
    if (!rgb)
        return NULL;
    SDL_Surface* enhanced = BuildTitleDisplay(rgb);
    if (enhanced) {
        SDL_GPUTexture* texture =
            UploadDisplayImage(&title_gpu, enhanced, title_generation);
        if (texture) {
            free(rgb);
            title_present_active = true;
            return texture;
        }
    }
    if (!rgb24_display) {
        SDL_GPUTextureCreateInfo info = {
            .type = SDL_GPU_TEXTURETYPE_2D,
            .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
            .width = VRAM_W,
            .height = VRAM_H,
            .layer_count_or_depth = 1,
            .num_levels = 1};
        rgb24_display = SDL_CreateGPUTexture(device, &info);
    }
    u8* mapped =
        rgb24_display
            ? SDL_MapGPUTransferBuffer(device, tex_upload_transfer, true)
            : NULL;
    if (!mapped) {
        free(rgb);
        return NULL;
    }
    for (int i = 0; i < display_size.x * display_size.y; ++i) {
        memcpy(mapped + i * 4, rgb + i * 3, 3);
        mapped[i * 4 + 3] = 255;
    }
    free(rgb);
    SDL_UnmapGPUTransferBuffer(device, tex_upload_transfer);
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd)
        return NULL;
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureTransferInfo src = {.transfer_buffer = tex_upload_transfer,
                                      .pixels_per_row = display_size.x,
                                      .rows_per_layer = display_size.y};
    SDL_GPUTextureRegion dst = {.texture = rgb24_display,
                                .w = display_size.x,
                                .h = display_size.y,
                                .d = 1};
    SDL_UploadToGPUTexture(copy, &src, &dst, false);
    SDL_EndGPUCopyPass(copy);
    return rgb24_display;
}

/* Normalize both framebuffer origins before scaling. SSAA is resolved here,
 * at the requested render resolution, so integer-aligned 2D texels stay sharp.
 */
static SDL_GPUBlitRegion PrepareDisplayTexture(
    SDL_GPUCommandBuffer* cmd, SDL_GPUBlitRegion src) {
    if (!presentation_display || presentation_width != src.w ||
        presentation_height != src.h) {
        if (presentation_display)
            SDL_ReleaseGPUTexture(device, presentation_display);
        const SDL_GPUTextureCreateInfo info = {
            .type = SDL_GPU_TEXTURETYPE_2D,
            .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
            .width = src.w,
            .height = src.h,
            .layer_count_or_depth = 1,
            .num_levels = 1,
        };
        presentation_display = SDL_CreateGPUTexture(device, &info);
        presentation_width = presentation_display ? src.w : 0;
        presentation_height = presentation_display ? src.h : 0;
    }
    if (!presentation_display)
        return src;
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    const SDL_GPUTextureLocation from = {
        .texture = src.texture, .x = src.x, .y = src.y};
    const SDL_GPUTextureLocation to = {.texture = presentation_display};
    SDL_CopyGPUTextureToTexture(copy, &from, &to, src.w, src.h, 1, false);
    SDL_EndGPUCopyPass(copy);
    src.texture = presentation_display;
    src.x = src.y = 0;
    if (antialiasing) {
        Uint32 width = src.w / 2, height = src.h / 2;
        if (!antialias_display || antialias_width != width ||
            antialias_height != height) {
            if (antialias_display)
                SDL_ReleaseGPUTexture(device, antialias_display);
            const SDL_GPUTextureCreateInfo info = {
                .type = SDL_GPU_TEXTURETYPE_2D,
                .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                .width = width,
                .height = height,
                .layer_count_or_depth = 1,
                .num_levels = 1,
            };
            antialias_display = SDL_CreateGPUTexture(device, &info);
            antialias_width = antialias_display ? width : 0;
            antialias_height = antialias_display ? height : 0;
        }
        if (antialias_display) {
            const SDL_GPUBlitInfo resolve = {
                .source = src,
                .destination = {.texture = antialias_display,
                                .w = width,
                                .h = height},
                .load_op = SDL_GPU_LOADOP_DONT_CARE,
                .filter = SDL_GPU_FILTER_LINEAR};
            SDL_BlitGPUTexture(cmd, &resolve);
            src = (SDL_GPUBlitRegion){
                .texture = antialias_display, .w = width, .h = height};
        }
    }
    return src;
}

/* Sharp bilinear for the widescreen stretch: a whole-number nearest prescale
 * (kx, ky) of the buffer, so the final linear blit only shrinks and pixel
 * edges stay crisp. x0..x1, y0..y1 is the part to show, in buffer pixels
 * from the buffer's corner: the whole pixels around it are prescaled and
 * the returned region picks it out to 1/k of a pixel, so the room can be
 * shown less than a buffer pixel from where it is drawn. */
static SDL_GPUBlitRegion PrescaleWidescreen(
    SDL_GPUCommandBuffer* cmd, SDL_GPUBlitRegion src, float x0, float y0,
    float x1, float y1, Uint32 kx, Uint32 ky) {
    x0 = SDL_clamp(x0, 0.0f, (float)src.w);
    x1 = SDL_clamp(x1, x0, (float)src.w);
    y0 = SDL_clamp(y0, 0.0f, (float)src.h);
    y1 = SDL_clamp(y1, y0, (float)src.h);
    const Uint32 ix0 = (Uint32)SDL_floorf(x0), ix1 = (Uint32)SDL_ceilf(x1);
    const Uint32 iy0 = (Uint32)SDL_floorf(y0), iy1 = (Uint32)SDL_ceilf(y1);
    if (ix1 <= ix0 || iy1 <= iy0)
        return src;
    kx = SDL_max(kx, 1u);
    ky = SDL_max(ky, 1u);
    const SDL_GPUBlitRegion whole = {
        .texture = src.texture,
        .x = src.x + (Uint32)SDL_lroundf(x0),
        .y = src.y + (Uint32)SDL_lroundf(y0),
        .w = SDL_max((Uint32)SDL_lroundf(x1 - x0), 1u),
        .h = SDL_max((Uint32)SDL_lroundf(y1 - y0), 1u)};
    if (kx <= 1 && ky <= 1)
        return whole;
    const Uint32 width = src.w * kx, height = src.h * ky;
    if (!prescale_display || prescale_width != width ||
        prescale_height != height) {
        if (prescale_display)
            SDL_ReleaseGPUTexture(device, prescale_display);
        const SDL_GPUTextureCreateInfo info = {
            .type = SDL_GPU_TEXTURETYPE_2D,
            .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
            .width = width,
            .height = height,
            .layer_count_or_depth = 1,
            .num_levels = 1,
        };
        prescale_display = SDL_CreateGPUTexture(device, &info);
        prescale_width = prescale_display ? width : 0;
        prescale_height = prescale_display ? height : 0;
    }
    if (!prescale_display)
        return whole;
    const Uint32 pw = (ix1 - ix0) * kx, ph = (iy1 - iy0) * ky;
    const SDL_GPUBlitInfo prescale = {
        .source = {.texture = src.texture,
                   .x = src.x + ix0,
                   .y = src.y + iy0,
                   .w = ix1 - ix0,
                   .h = iy1 - iy0},
        .destination = {.texture = prescale_display, .w = pw, .h = ph},
        .load_op = SDL_GPU_LOADOP_DONT_CARE,
        .filter = SDL_GPU_FILTER_NEAREST};
    SDL_BlitGPUTexture(cmd, &prescale);
    const Uint32 px =
        SDL_min((Uint32)SDL_lroundf((x0 - (float)ix0) * (float)kx), pw - 1);
    const Uint32 py =
        SDL_min((Uint32)SDL_lroundf((y0 - (float)iy0) * (float)ky), ph - 1);
    return (SDL_GPUBlitRegion){
        .texture = prescale_display,
        .x = px,
        .y = py,
        .w = SDL_clamp((Uint32)SDL_lroundf((x1 - x0) * (float)kx), 1u, pw - px),
        .h =
            SDL_clamp((Uint32)SDL_lroundf((y1 - y0) * (float)ky), 1u, ph - py)};
}

/* Clip room ends after scaling the complete view. Cropping the source and
 * independently rounding a smaller destination changes the sample grid of
 * the original picture whenever optional side artwork changes its bounds. */
static void MaskWidescreenEnds(
    SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* target, SDL_Rect dst, float left,
    float right) {
    if (left <= 0.0f && right >= 1.0f)
        return;
    if (!ws_black) {
        const SDL_GPUTextureCreateInfo info = {
            .type = SDL_GPU_TEXTURETYPE_2D,
            .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
            .width = 1,
            .height = 1,
            .layer_count_or_depth = 1,
            .num_levels = 1};
        ws_black = SDL_CreateGPUTexture(device, &info);
        if (!ws_black)
            return;
        SDL_GPUColorTargetInfo clear = {
            .texture = ws_black,
            .load_op = SDL_GPU_LOADOP_CLEAR,
            .store_op = SDL_GPU_STOREOP_STORE,
            .clear_color = {0, 0, 0, 1}};
        SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &clear, 1, NULL);
        SDL_EndGPURenderPass(pass);
    }
    const int ends[2] = {SDL_clamp((int)SDL_lroundf(left * dst.w), 0, dst.w),
                         SDL_clamp((int)SDL_lroundf(right * dst.w), 0, dst.w)};
    for (int side = 0; side < 2; ++side) {
        int start = side ? ends[1] : 0,
            width = side ? dst.w - ends[1] : ends[0];
        if (width <= 0)
            continue;
        const SDL_GPUBlitInfo mask = {
            .source = {.texture = ws_black, .w = 1, .h = 1},
            .destination = {.texture = target,
                            .x = (Uint32)(dst.x + start),
                            .y = (Uint32)dst.y,
                            .w = (Uint32)width,
                            .h = (Uint32)dst.h},
            .load_op = SDL_GPU_LOADOP_LOAD,
            .filter = SDL_GPU_FILTER_NEAREST};
        SDL_BlitGPUTexture(cmd, &mask);
    }
}

/* A shift of the widescreen view's source, in buffer pixels, as whole
 * pixels of the output it is shown on (per_pixel of them a buffer pixel),
 * picked out by the nearest whole pixels of its k times prescale. */
static float WidescreenRestOnOutput(float shift, float per_pixel, Uint32 k) {
    if (!(per_pixel > 0.0f))
        return shift;
    k = SDL_max(k, 1u);
    const float output = SDL_roundf(shift * per_pixel);
    return SDL_roundf(output / per_pixel * (float)k) / (float)k;
}

#ifdef PE_PS5
/* Unsqueezed CPU equivalent of WidescreenFieldStep. Quantize at the actual
 * destination grid; retain the fractional remainder for presentation. */
static void CpuWideStep(int picture, int scale, float* qx, float* qy) {
    *qx = *qy = 0;
    if (picture < 0 || !ws_picture[picture].field)
        return;
    float base =
        (float)(ws_picture[picture].camera_x + ws_picture[picture].shift);
    *qx = SDL_roundf((ws_picture[picture].ex - base) * scale) / scale + base;
    *qy = SDL_roundf(ws_picture[picture].ey * scale) / scale;
}
static void CpuWideContext(void) {
    int slot = WidescreenDraw() ? WidescreenDrawPicture() : -1;
    float qx = 0, qy = 0;
    CpuWideStep(slot, (int)cpu_geometry_scale, &qx, &qy);
    SoftwareRasterizer_WideContext(
        slot, ws_centred, ws_field, WidescreenDrawShift(), qx, qy);
}
static bool CpuWideRects(int scale, int sw, int sh, SDL_Surface* dst,
                         SDL_Rect* src, SDL_Rect* target) {
    int picture = -1;
    for (int i = 0; i < 2; ++i)
        if (ws_picture[i].y == display_area.y)
            picture = i;
    if (picture < 0)
        return false;
    float aspect = GetCurrentGameAspectRatio(display_size.x, display_size.y);
    if (!(aspect > 0))
        return false;
    float half = WidescreenViewHalf(aspect), centre = display_size.x * 0.5f;
    float qx, qy;
    CpuWideStep(picture, scale, &qx, &qy);
    float rx = ws_picture[picture].field ? ws_picture[picture].ex - qx : 0;
    float ry = ws_picture[picture].field ? ws_picture[picture].ey - qy : 0;
    float ends = ws_picture[picture].ends_move ? ws_picture[picture].ex : 0;
    int shift = ws_picture[picture].shift;
    float vl = centre + shift - half, vr = centre + shift + half;
    float l = SDL_max(vl, ws_picture[picture].left + ends),
          r = SDL_min(vr, ws_picture[picture].right + ends);
    if (ws_picture[picture].left >= ws_picture[picture].right || r <= l)
        return false;
    WndSize win = {dst->w, dst->h};
    *target = FitGameToWindow(16.0f / 9.0f, win);
    int dx0 = target->x + (int)SDL_lroundf((l - vl) / (2 * half) * target->w);
    int dx1 = target->x + (int)SDL_lroundf((r - vl) / (2 * half) * target->w);
    int margin = (432 - display_size.x) / 2;
    int sx0 = (int)SDL_lroundf((l - shift - rx + margin) * scale);
    int sx1 = (int)SDL_lroundf((r - shift - rx + margin) * scale);
    // Native GPU trims one game row at each edge for fractional vertical
    // motion.
    int sy0 = (int)SDL_lroundf((1 - ry) * scale),
        sy1 = (int)SDL_lroundf((display_size.y - 1 - ry) * scale);
    sx0 = SDL_clamp(sx0, 0, sw);
    sx1 = SDL_clamp(sx1, 0, sw);
    sy0 = SDL_clamp(sy0, 0, sh);
    sy1 = SDL_clamp(sy1, 0, sh);
    *src = (SDL_Rect){sx0, sy0, sx1 - sx0, sy1 - sy0};
    target->x = dx0;
    target->w = dx1 - dx0;
    return src->w > 0 && src->h > 0 && target->w > 0;
}
static void CpuWideSummary(int ready, int reason) {
    static Uint64 last;
    static unsigned long long prepared, fallback;
    if (ready)
        ++prepared;
    else
        ++fallback;
    Uint64 now = SDL_GetTicks();
    if (now - last < 10000)
        return;
    last = now;
    INFOF("CPU wide requested=%d prepared=%llu fallback=%llu last_reason=%d "
          "room_span=%d:%d/%d:%d scale_requested=%u (prepared is successful "
          "blit, limited native0.8 pack rooms; unsupported uses canonical)",
          widescreen, prepared, fallback, reason, ws_picture[0].left,
          ws_picture[0].right, ws_picture[1].left, ws_picture[1].right,
          cpu_geometry_scale);
}
#endif
#ifdef PE_PS5_GPU_NATIVE
#include "present_fsr1.h"
#include "movie_blur.h"
#include "movie_cleanup/present_movie_cleanup.h"
#endif

/* SDL's D3D12 ResizeBuffers failure path frees the old views before it knows
 * whether resizing succeeded. Recreate the claimed swapchain at a frame
 * boundary instead, while its old views are still valid. Keep VRAM intact. */
static bool RefreshWindowSwapchain(void) {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(sdl3_window, &w, &h);
    SDL_WindowFlags fullscreen =
        SDL_GetWindowFlags(sdl3_window) & SDL_WINDOW_FULLSCREEN;
    if (w <= 0 || h <= 0)
        return false;
    if (swapchain_ok && !SDL_GetAtomicInt(&swapchain_resize_pending) &&
        w == swapchain_window_w && h == swapchain_window_h &&
        fullscreen == swapchain_window_fullscreen)
        return true;
    Draw_FlushBuffer();
    if (!SubmitCmdAndWait() || !SDL_WaitForGPUIdle(device))
        return false;
    if (swapchain_ok)
        SDL_ReleaseWindowFromGPUDevice(device, sdl3_window);
    SDL_SetAtomicInt(&swapchain_resize_pending, 0);
    swapchain_ok = SDL_ClaimWindowForGPUDevice(device, sdl3_window);
    if (!swapchain_ok) {
        ERRORF("could not recreate window swapchain: %s", SDL_GetError());
        return false;
    }
    swapchain_present_mode = SDL_GPU_PRESENTMODE_VSYNC;
    swapchain_window_w = w;
    swapchain_window_h = h;
    swapchain_window_fullscreen = fullscreen;
    PlatformBackend_SetDriverVsync(use_driver_vsync);
    return swapchain_ok;
}

static void PlatformBackend_Present(void) {
    frame_presented = false;
    present_commit_pending = false;
    driver_present_pending = false;
    if (host_clock_pause_depth || SDL_GetAtomicInt(&app_in_background)) {
        present_window_start = 0;
        present_window_frames = present_window_mid = 0;
        actual_present_fps = 0;
        Psyz_GpuResetInterpolation();
    }
    if (gpu_failed)
        return;
    if (UseSoftwareBackend()) {
#ifdef PE_PS5
        // Reuse existing 15-bit VRAM and RGB24 conversion for display.
        if (ps5_interactive_software && sdl3_window && !present_skip) {
            SDL_Surface* dst = SDL_GetWindowSurface(sdl3_window);
            if (dst) {
                SDL_FillSurfaceRect(dst, NULL, 0);
                if (disp_on) {
                    int w, h;
                    unsigned char* pixels = NULL;
                    unsigned scale =
                        Psyz_CpuGeometryAvailable() ? cpu_geometry_scale : 1;
                    int raster_enabled = scale > 1 || CpuMaterialEnabled();
                    bool wide_ready = false;
                    unsigned effective = 1, reason = 0;
                    if (widescreen && !display_rgb24) {
                        pixels = SoftwareRasterizer_WideOutput(
                            display_area.x, display_area.y, display_size.x,
                            display_size.y, (int)scale, &w, &h);
                        if (pixels) {
                            wide_ready = true;
                            effective = scale;
                        } else
                            reason = 1;
                    }
                    if (!widescreen && !display_rgb24 && raster_enabled) {
                        pixels = SoftwareRasterizer_Alloc2x(
                            display_area.x, display_area.y, display_size.x,
                            display_size.y, (int)scale);
                        if (pixels) {
                            w = display_size.x * (int)scale;
                            h = display_size.y * (int)scale;
                            effective = scale;
                        } else
                            reason = SoftwareRasterizer_GeometryReason();
                    }
                    if (CpuMaterialEnabled() && !display_rgb24) {
                        unsigned long long covered = 0, total = 0;
                        SoftwareRasterizer_MaterialCoverage(&covered, &total);
                        if (pixels && covered)
                            CmCount(&cm_present);
                        else
                            CmCount(&cm_fallback);
                        CpuMaterialSummary(0);
                    }
                    if (raster_enabled && display_rgb24)
                        reason = 6;
                    if (!pixels)
                        pixels = Psyz_VideoAllocCapturedFrame(&w, &h);
                    /* Canonical current display page seeds the NEXT epoch.
                     * Unsupported current epochs always present canonical 1x.
                     */
                    SoftwareRasterizer_Begin2x(
                        display_area.x, display_area.y, display_size.x,
                        display_size.y,
                        raster_enabled && !display_rgb24 ? (int)scale : 0);
                    if (pixels && w > 0 && h > 0) {
                        SDL_Surface* enhanced =
                            display_rgb24 && Ps5CpuTitleEnabled()
                                ? BuildTitleDisplay(pixels)
                                : NULL;
                        SDL_Surface* src =
                            enhanced ? enhanced
                                     : SDL_CreateSurfaceFrom(
                                           w, h, SDL_PIXELFORMAT_RGB24, pixels,
                                           w * 3);
                        /* A high-resolution SDL wrapper can fail independently
                         * of the pixel allocation. Retry only the canonical
                         * frame, never a smaller falsely-labelled geometry
                         * size. */
                        if (!src && (effective > 1 || wide_ready)) {
                            wide_ready = false;
                            SoftwareRasterizer_ReleaseGeometryFrame(pixels);
                            pixels = Psyz_VideoAllocCapturedFrame(&w, &h);
                            effective = 1;
                            reason = 3;
                            if (pixels && w > 0 && h > 0)
                                src = SDL_CreateSurfaceFrom(
                                    w, h, SDL_PIXELFORMAT_RGB24, pixels, w * 3);
                        }
                        if (src) {
                            /* Display only: never modify native VRAM or
                             * captured pixels. Classic 4:3 title fits the real
                             * surface, including letterbox. */
                            WndSize win = {dst->w, dst->h};
                            SDL_Rect target = FitGameToWindow(
                                GetCurrentGameAspectRatio(
                                    display_size.x, display_size.y),
                                win);
                            SDL_Rect wide_src = {0, 0, w, h};
                            if (wide_ready &&
                                !CpuWideRects((int)scale, w, h, dst, &wide_src,
                                              &target)) {
                                // Geometry without a valid room crop must not
                                // be called wide.
                                wide_ready = false;
                                effective = 1;
                                reason = 4;
                                SDL_DestroySurface(src);
                                SoftwareRasterizer_ReleaseGeometryFrame(pixels);
                                pixels = Psyz_VideoAllocCapturedFrame(&w, &h);
                                src = pixels ? SDL_CreateSurfaceFrom(
                                                   w, h, SDL_PIXELFORMAT_RGB24,
                                                   pixels, w * 3)
                                             : NULL;
                                target = FitGameToWindow(
                                    GetCurrentGameAspectRatio(
                                        display_size.x, display_size.y),
                                    win);
                            }
                            if (enhanced) {
                                if ((int64_t)dst->w * 3 > (int64_t)dst->h * 4) {
                                    target.w = dst->h * 4 / 3;
                                    target.x = (dst->w - target.w) / 2;
                                } else {
                                    target.h = dst->w * 3 / 4;
                                    target.y = (dst->h - target.h) / 2;
                                }
                            }
                            if (src && SDL_BlitSurfaceScaled(
                                           src, wide_ready ? &wide_src : NULL,
                                           dst, &target,
                                           enhanced ? SDL_SCALEMODE_LINEAR
                                                    : SDL_SCALEMODE_NEAREST)) {
                                CpuGeometryCount(effective, reason);
                                if (widescreen)
                                    CpuWideSummary(wide_ready, reason);
                            }
                            /* enhanced belongs to the backdrop cache, never
                             * this frame. */
                            if (!enhanced)
                                SDL_DestroySurface(src);
                        }
                    }
                    SoftwareRasterizer_ReleaseGeometryFrame(pixels);
                }
#ifdef PE_PS5_PLUGINS
                /* Presentation only: captured PS1 frames stay game-only. */
                extern void pe_ps5_mods_present(SDL_Surface*);
                pe_ps5_mods_present(dst);
#endif
                if (!SDL_UpdateWindowSurface(sdl3_window))
                    ERRORF("PS5 present: %s", SDL_GetError());
            }
        }
#endif
        finish_time = SDL_GetPerformanceCounter();
        return;
    }
    if (!sdl3_window && !InitPlatform()) {
        finish_time = SDL_GetPerformanceCounter();
        return;
    }
    if (!ws_capture_active && Sdl3Common_IsInBackground()) {
        finish_time = SDL_GetPerformanceCounter();
        return;
    }

    Draw_FlushBuffer();
    ApplyPendingInternalRes();
    bool can_present = swapchain_ok && !present_skip;
    if (!ws_capture_active && !hidden_gpu_renderer &&
        !SDL_strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") &&
        !RefreshWindowSwapchain()) {
        can_present = false;
    }
    /* A widescreen readback redraws the already selected display image.
     * Preserve its midpoint without advancing presentation phase or counts. */
    if (!ws_capture_active) {
        interp_present_mid =
            interp_pair_ready && interpolation_enabled && interpolated_vram &&
            interpolated_scale == internal_res && interp_next_y >= 0 &&
            interp_next_y <= VRAM_H - display_size.y && !display_rgb24 &&
#ifdef PE_PS5_GPU_NATIVE
            !native_movie_active &&
#endif
            !debug_show_vram && game_speed == 1;
        if (interp_present_mid) {
            /* Keep the midpoint on extra display refreshes (e.g. 60 Hz
             * presentation against the original 59.94 Hz game clock).
             * Returning to the old display buffer would reverse motion. */
            interp_present_mid = interp_phase != 0;
            interp_phase = 1;
        }
        if (interp_present_mid)
            ++interpolated_present_count;
    }

    if (display_rgb24 ||
#ifdef PE_PS5_GPU_NATIVE
        native_movie_active ||
#endif
        game_speed != 1)
        Psyz_GpuResetInterpolation();
    MovieFrame* movie =
        disp_on && !debug_show_vram ? FindMovieFrame(display_area.y) : NULL;
    SDL_GPUTexture* rgb24 = NULL;
    bool replacing_movie = false;
    if (disp_on && !debug_show_vram && (ws_capture_active || can_present)) {
        if (movie) {
            rgb24 = UploadDisplayImage(
                &movie->gpu, movie->surface, movie->generation);
            replacing_movie = rgb24 != NULL;
        }
        if (!rgb24 && display_rgb24)
            rgb24 = PrepareRgb24Display();
    }
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
        finish_time = SDL_GetPerformanceCounter();
        return;
    }
    // a skipped frame still submits its drawing, without a swapchain image
    if (ws_capture_active || can_present) {
        SDL_GPUTexture* swapchain = NULL;
        Uint32 sc_w = 0, sc_h = 0;
        if (ws_capture_active) {
            swapchain = ws_capture;
            sc_w = ws_capture_width;
            sc_h = ws_capture_height;
        } else if (!SDL_WaitAndAcquireGPUSwapchainTexture(
                       cmd, sdl3_window, &swapchain, &sc_w, &sc_h)) {
#ifdef PE_PS5_GPU_NATIVE
            GpuFail("SDL_WaitAndAcquireGPUSwapchainTexture", true);
            return; /* retain the acquired graph; no silent unseen advance */
#else
            WARNF("SDL_WaitAndAcquireGPUSwapchainTexture: %s", SDL_GetError());
#endif
        }
        if (swapchain) {
            if (!ws_capture_active) {
                driver_present_pending = true;
                frame_presented = true;
                present_commit_pending = !host_clock_pause_depth;
                present_commit_mid = interp_present_mid;
            }
            if (!disp_on) {
                const SDL_GPUColorTargetInfo blank_target = {
                    .texture = swapchain,
                    .clear_color = {0.0f, 0.0f, 0.0f, 1.0f},
                    .load_op = SDL_GPU_LOADOP_CLEAR,
                    .store_op = SDL_GPU_STOREOP_STORE,
                };
                SDL_GPURenderPass* blank_pass =
                    SDL_BeginGPURenderPass(cmd, &blank_target, 1, NULL);
                SDL_EndGPURenderPass(blank_pass);
            } else {
#ifdef PE_PS5_GPU_NATIVE
                PresentationScope committed_scope = BeginCommittedPresentation(
                    rgb24 == NULL && !debug_show_vram && !native_movie_active);
#endif
                const Uint32 n = internal_res;
                SDL_GPUBlitRegion src = {
                    .texture = interp_present_mid ? interpolated_vram
                                                  : GetRenderTarget(),
                    .x = (Uint32)display_area.x * n,
                    .y = (Uint32)(interp_present_mid ? interp_next_y
                                                     : display_area.y) *
                         n,
                    .w = (Uint32)display_size.x * n,
                    .h = (Uint32)display_size.y * n,
                };
                if (rgb24)
                    src = (SDL_GPUBlitRegion){
                        .texture = rgb24,
                        .w = replacing_movie        ? movie->gpu.width
                             : title_present_active ? title_gpu.width
                                                    : display_size.x,
                        .h = replacing_movie        ? movie->gpu.height
                             : title_present_active ? title_gpu.height
                                                    : display_size.y};
                float game_aspect =
                    GetCurrentGameAspectRatio(display_size.x, display_size.y);
                if (replacing_movie)
                    game_aspect = 4.0f / 3.0f;
                else if (rgb24 && title_present_active && widescreen)
                    game_aspect = 16.0f / 9.0f;
#ifdef PE_PS5_GPU_NATIVE
                if (native_movie_active)
                    game_aspect =
                        4.0f / 3.0f; /* Original PS1 video display aspect,
                                        independent of scene-wide mode. */
#endif
                if (debug_show_vram) {
                    src.x = 0;
                    src.y = 0;
                    src.w = VRAM_W * n;
                    src.h = VRAM_H * n;
                    game_aspect = (float)VRAM_W / (float)VRAM_H;
                }

                if (!rgb24 && !debug_show_vram)
                    src = PrepareDisplayTexture(cmd, src);

                WndSize win = {(int)sc_w, (int)sc_h};
                SDL_Rect dst = FitGameToWindow(game_aspect, win);
                bool ws_view = false;
                float ws_clip_left = 0.0f, ws_clip_right = 1.0f;
#ifdef PE_PS5_GPU_NATIVE
                bool fsr_wide_crop = false;
                SDL_GPUBlitRegion fsr_wide_source = {0};
                float fsr_sx0 = 0, fsr_sx1 = 0, fsr_sy0 = 0, fsr_sy1 = 0;
                Uint32 fsr_kx = 1, fsr_ky = 1;
#endif

                /* Widescreen: the buffer holds 4/3 of the screen's width,
                 * around the screen's centre plus the view's shift (see
                 * Psyz_VideoSetWidescreenPicture). A 16:9 window of it (for
                 * the screen's pixel aspect) is shown around that point. Past
                 * the picture the swapchain clear leaves black; a room
                 * narrower than the window shows 4:3, with even bars. */
                if (widescreen && !rgb24 && !debug_show_vram &&
#ifdef PE_PS5_GPU_NATIVE
                    !native_movie_active &&
#endif
                    game_aspect > 0.0f) {
                    const float w = (float)display_size.x, centre = w * 0.5f;
                    const float buffer_half = centre / WS_SQUEEZE;
                    const float half = WidescreenViewHalf(game_aspect);
                    int picture = -1;
                    for (int i = 0; i < 2; ++i) {
                        if (ws_picture[i].y ==
                            (interp_present_mid ? interp_next_y
                                                : display_area.y))
                            picture = i;
                    }
                    const float shift =
                        picture >= 0 ? (interp_present_mid
                                            ? ws_mid_shift[picture]
                                            : (float)ws_picture[picture].shift)
                                     : 0;
                    const float pivot = WidescreenPivot(shift);
                    /* the room is shown where it belongs: the rest of its
                     * shift past the step drawn (WidescreenFieldStep) */
                    float rest_x = 0.0f, rest_y = 0.0f, ends_x = 0.0f;
                    if (picture >= 0 && ws_picture[picture].field) {
                        float qx, qy;
                        WidescreenFieldStep(picture, (float)n, &qx, &qy);
                        if (interp_present_mid) {
                            qx = ws_mid_qx[picture];
                            qy = ws_mid_qy[picture];
                        }
                        float ex = interp_present_mid ? ws_mid_ex[picture]
                                                      : ws_picture[picture].ex;
                        float ey = interp_present_mid ? ws_mid_ey[picture]
                                                      : ws_picture[picture].ey;
                        rest_x = ex - qx;
                        rest_y = ey - qy;
                        if (ws_picture[picture].ends_move)
                            ends_x = ex;
                    }
                    float left = centre + (float)shift - buffer_half;
                    float right = centre + (float)shift + buffer_half;
                    if (picture >= 0 &&
                        ws_picture[picture].left < ws_picture[picture].right) {
                        left = SDL_max(
                            left, (interp_present_mid
                                       ? ws_mid_left[picture]
                                       : (float)ws_picture[picture].left) +
                                      ends_x);
                        right = SDL_min(
                            right, (interp_present_mid
                                        ? ws_mid_right[picture]
                                        : (float)ws_picture[picture].right) +
                                       ends_x);
                    }
                    const float view_l = centre + (float)shift - half;
                    const float view_r = centre + (float)shift + half;
                    const float shown_l = SDL_max(view_l, left);
                    const float shown_r =
                        SDL_max(shown_l, SDL_min(view_r, right));
                    ws_clip_left = SDL_clamp(
                        (shown_l - view_l) / (2.0f * half), 0.0f, 1.0f);
                    ws_clip_right = SDL_clamp(
                        (shown_r - view_l) / (2.0f * half), 0.0f, 1.0f);
                    /* game x -> fraction of the squeezed buffer */
                    const float f0 =
                        (pivot + (view_l - rest_x - pivot) * WS_SQUEEZE) / w;
                    const float f1 =
                        (pivot + (view_r - rest_x - pivot) * WS_SQUEEZE) / w;
                    dst = FitGameToWindow(16.0f / 9.0f, win);
                    /* whole prescale factors from the view's size, so they
                     * hold while a picture end moves through the view */
                    const float view_w =
                        2.0f * half * WS_SQUEEZE / w * (float)src.w;
                    const Uint32 kx = (Uint32)SDL_max(
                        1.0f, SDL_ceilf((float)dst.w / view_w - 0.001f));
                    const Uint32 ky =
                        src.h > 2 ? ((Uint32)dst.h + src.h - 3) / (src.h - 2)
                                  : 1;
                    float sx0 = f0 * (float)src.w, sx1 = f1 * (float)src.w;
                    /* a buffer pixel off the top and bottom leaves room to
                     * show the room up to half a pixel up or down */
                    float sy = rest_y * (float)n;
                    /* The view is sharp: a shift by part of an output row
                     * shows as a whole row in some bands of the screen and
                     * as none or a blend in others, so things a few bands
                     * apart shook against each other while a camera panned
                     * (a chest's lid on its body). Shown by whole output
                     * rows, the picture moves as one. Across, the 4/3
                     * stretch moves edges unevenly for whole-pixel pans as
                     * much, so the rest keeps its finer steps there. */
                    if (src.h > 2)
                        sy = WidescreenRestOnOutput(
                            sy, (float)dst.h / (float)(src.h - 2), ky);
                    ws_view = true;
#ifdef PE_PS5_GPU_NATIVE
                    fsr_wide_crop = fsr1_requested;
                    fsr_wide_source = src;
                    fsr_sx0 = sx0;
                    fsr_sx1 = sx1;
                    fsr_sy0 = 1.0f - sy;
                    fsr_sy1 = (float)src.h - 1.0f - sy;
                    fsr_kx = kx;
                    fsr_ky = ky;
#endif
                    src = PrescaleWidescreen(
                        cmd, src, sx0, 1.0f - sy, sx1, (float)src.h - 1.0f - sy,
#ifdef PE_PS5_GPU_NATIVE
                        fsr1_requested ? 1u : kx, fsr1_requested ? 1u : ky
#else
                        kx, ky
#endif
                    );
                }

#ifdef PE_PS5_GPU_NATIVE
                /* Owner presentation policy: fill the physical TV for gameplay,
                 * after genuine-wide/room crop has selected its source. This
                 * final stretch is independent of native window fullscreen and
                 * does not alter GTE geometry, source art or saved aspect
                 * choice. RGB24 movies/stills follow their independent
                 * persisted movie policy. */
                SDL_Rect policy_before = dst;
                if (!debug_show_vram &&
                    ((!native_movie_active && gameplay_fill) ||
                     (native_movie_active && movie_presentation == 0)))
                    dst = (SDL_Rect){0, 0, win.w, win.h};
                MovieBlurOutputPolicyTrace(
                    src, win, policy_before, dst, rgb24 != NULL);
                src = MovieCleanupPresent(cmd, src);
#endif
                TraceAspectViewport(dst, win, rgb24 != NULL, ws_view);
#ifdef PE_PS5_GPU_NATIVE
                bool movieBackdrop = MovieBlurPresent(
                    cmd, src, swapchain, win, dst, rgb24 != NULL);
#endif
#ifdef PE_PS5_GPU_NATIVE
                SDL_GPUBlitRegion fsr_filtered = Fsr1Present(cmd, src, dst);
                if (fsr_filtered.texture == src.texture && fsr_wide_crop)
                    src = PrescaleWidescreen(
                        cmd, fsr_wide_source, fsr_sx0, fsr_sy0, fsr_sx1,
                        fsr_sy1, fsr_kx, fsr_ky);
                else
                    src = fsr_filtered;
#endif

                const SDL_GPUBlitInfo blit = {
                    .source = src,
                    .destination =
                        {
                            .texture = swapchain,
                            .x = (Uint32)dst.x,
                            .y = (Uint32)dst.y,
                            .w = (Uint32)dst.w,
                            .h = (Uint32)dst.h,
                        },
                    // clear the swapchain to black first so the horizontal or
                    // vertical bars around the game output are black
                    .load_op =
#ifdef PE_PS5_GPU_NATIVE
                        movieBackdrop ? SDL_GPU_LOADOP_LOAD :
#endif
                                      SDL_GPU_LOADOP_CLEAR,
                    .clear_color = {0.0f, 0.0f, 0.0f, 1.0f},
                    // the widescreen stretch is 4/3 per game pixel: nearest
                    // would make every third column wider, so the view is
                    // prescaled and only this last step is linear
                    .filter = ws_view ? SDL_GPU_FILTER_LINEAR
                                      : SDL_GPU_FILTER_NEAREST,
                };
                SDL_BlitGPUTexture(cmd, &blit);
                if (ws_view)
                    MaskWidescreenEnds(
                        cmd, swapchain, dst, ws_clip_left, ws_clip_right);
#ifdef PE_PS5_GPU_NATIVE
                EndCommittedPresentation(&committed_scope);
#endif
            }
            if (!ws_capture_active && overlay_frame_cb) {
                overlay_frame_cb();
            }
            if (!ws_capture_active && overlay_render_cb) {
                SDL_GPUColorTargetInfo target = {
                    .texture = swapchain,
                    .load_op = SDL_GPU_LOADOP_LOAD,
                    .store_op = SDL_GPU_STOREOP_STORE,
                };
                SDL_GPURenderPass* pass =
                    SDL_BeginGPURenderPass(cmd, &target, 1, NULL);
                overlay_render_cb(cmd, pass);
                SDL_EndGPURenderPass(pass);
            }
        } else if (!ws_capture_active && overlay_frame_cb) {
            overlay_frame_cb();
        }
    } else if (overlay_frame_cb) {
        overlay_frame_cb();
    }
    finish_time = SDL_GetPerformanceCounter();
    if (pgxp_trace_budget && (pgxp_valid_polygons || pgxp_fallback_polygons)) {
        INFOF("GPU precision sample requested_scale=%u physical_scale=%u AA=%d "
              "geometry_requested=%d geometry_effective=%d effect_requested=%d "
              "effect_effective=%d filtering=%d polygons_precision=%llu "
              "polygons_fallback=%llu polygons_nonfinite=%llu (fallback also "
              "includes ordinary2D polygons; model jitter cause unconfirmed)",
              set_internal_res, internal_res, antialiasing,
              set_geometry_correction, geometry_correction,
              set_effect_geometry_correction, effect_geometry_correction,
              model_filtering, pgxp_valid_polygons, pgxp_fallback_polygons,
              pgxp_nonfinite_polygons);
        PsyzPgxpReasons reasons;
        Psyz_PgxpTraceReasonsTake(&reasons);
        INFOF(
            "GPU precision reasons matrix_high=%llu matrix_integer=%llu "
            "xy_clip=%llu xy_disagree=%llu lookup_hit=%llu lookup_miss=%llu "
            "copy_hit=%llu copy_miss=%llu polygon_mixed=%llu polygon_none=%llu "
            "(lookups include ordinary2D; model identity unobserved)",
            reasons.matrix_high, reasons.matrix_integer, reasons.xy_clip,
            reasons.xy_disagree, reasons.lookup_hit, reasons.lookup_miss,
            reasons.copy_hit, reasons.copy_miss, pgxp_mixed_polygons,
            pgxp_none_polygons);
        for (unsigned i = 0; i < reasons.samples; ++i)
            INFOF("GPU precision rejection sample=%u reason_bits=%u "
                  "projected=%.5f,%.5f integer=%.5f,%.5f depth=%.5f (clip=1 "
                  "disagreement=2)",
                  i, reasons.sample[i].reason, reasons.sample[i].expected_x,
                  reasons.sample[i].expected_y, reasons.sample[i].actual_x,
                  reasons.sample[i].actual_y, reasons.sample[i].depth);
        pgxp_mixed_polygons = pgxp_none_polygons = 0;
        --pgxp_trace_budget;
        if (!pgxp_trace_budget)
            Psyz_PgxpTraceReasonsEnable(0);
        pgxp_valid_polygons = pgxp_fallback_polygons = pgxp_nonfinite_polygons =
            0;
    }
    SubmitFrame();
}

static void QuitPlatform(void) {
#ifdef PE_PS5_GPU_NATIVE
    SDL_Log("[Native quit] stage=retire-begin device=%d", device != NULL);
#endif
    SDL_RemoveEventWatch(WatchSwapchainResize, NULL);
    StopMoviePrefetch();
    SoftwareRasterizer_SetMaterialSampler(NULL);
    CpuMaterialReset();
    if (device) {
        /* Retire before overlay destroy, window release, SDL_Quit or any GPU
         * dependency destruction. Failure preserves the entire graph. */
        if (!RetireGpu()) {
            is_platform_init_successful = false;
            ERRORF("GPU cleanup quarantined; first=%s; no "
                   "device/window/overlay destruction",
                   gpu_first_error);
            return;
        }
        Draw_ResetBuffer();
    }
#ifdef PE_PS5_GPU_NATIVE
    if ((native_app_shutdown_requested || Psyz_QuitRequested()) &&
        native_shutdown_callback) {
        void (*callback)(void) = native_shutdown_callback;
        native_shutdown_callback = NULL;
        SDL_Log("[Native quit] stage=application-cleanup-begin");
        callback();
        SDL_Log("[Native quit] stage=application-cleanup-end");
        /* A cleanup callback may have submitted final release work. */
        if (device && !RetireGpu()) {
            ERRORF("Application cleanup retirement failed; graph retained");
            return;
        }
    }
    SDL_Log("[Native quit] stage=platform-release requested=%d",
            native_app_shutdown_requested || Psyz_QuitRequested());
#endif
    Sdl3Common_Shutdown();
    if (overlay_destroy_cb) {
        overlay_destroy_cb();
    }
    if (device) {
        ReleaseFrameFences(); /* global idle already established */
#ifdef PE_PS5_GPU_NATIVE
        Fsr1Destroy();
        MovieCleanupDestroy();
        MovieBlurDestroy();
#endif
        DuckQuit();
        DialogueFontDestroy();
        if (sprite_atlas_texture)
            SDL_ReleaseGPUTexture(device, sprite_atlas_texture);
        sprite_atlas_texture = NULL;
        sprite_atlas_cells = 0;
        memset(page_hd, 0, sizeof page_hd);
        page_hd_current = -1;
        page_hd_reserved = false;
        BankHdQuit();
        sprite_atlas_count = 0;
        sprite_atlas_bytes = 0;
        next_sprite_atlas = NULL;
        if (sprite_atlas_sampler)
            SDL_ReleaseGPUSampler(device, sprite_atlas_sampler);
        sprite_atlas_sampler = NULL;
        if (ws_capture)
            SDL_ReleaseGPUTexture(device, ws_capture);
        ws_capture = NULL;
        if (ws_black)
            SDL_ReleaseGPUTexture(device, ws_black);
        ws_black = NULL;
        ws_capture_width = ws_capture_height = 0;
        ws_capture_active = false;
        for (int i = 0; i < BLEND_COUNT; i++) {
            if (pipe_tri[i]) {
                SDL_ReleaseGPUGraphicsPipeline(device, pipe_tri[i]);
                pipe_tri[i] = NULL;
            }
        }
        if (pipe_clear) {
            SDL_ReleaseGPUGraphicsPipeline(device, pipe_clear);
            pipe_clear = NULL;
        }
        Psyz_VideoSetRgb24Backdrop(NULL, NULL, 0, 0, 0, 0);
        Psyz_VideoSetMovieFrame(-1, NULL);
        ReleaseDisplayImage(&title_gpu);
        title_generation = 0;
        ReleaseTransientDisplayTextures();
        Psyz_GpuResetInterpolation();
        if (rgb24_display) {
            SDL_ReleaseGPUTexture(device, rgb24_display);
            rgb24_display = NULL;
        }
        if (vram_render) {
            SDL_ReleaseGPUTexture(device, vram_render);
            vram_render = NULL;
        }
        if (vram_sample) {
            SDL_ReleaseGPUTexture(device, vram_sample);
            vram_sample = NULL;
        }
        if (blend_sample) {
            SDL_ReleaseGPUTexture(device, blend_sample);
            blend_sample = NULL;
        }
        if (scaled_blend_sample) {
            SDL_ReleaseGPUTexture(device, scaled_blend_sample);
            scaled_blend_sample = NULL;
        }
        if (scaled_vram_render) {
            SDL_ReleaseGPUTexture(device, scaled_vram_render);
            scaled_vram_render = NULL;
        }
        if (vram_sampler) {
            SDL_ReleaseGPUSampler(device, vram_sampler);
            vram_sampler = NULL;
        }
        if (vbuf) {
            SDL_ReleaseGPUBuffer(device, vbuf);
            vbuf = NULL;
        }
        if (ibuf) {
            SDL_ReleaseGPUBuffer(device, ibuf);
            ibuf = NULL;
        }
        if (clear_vbuf) {
            SDL_ReleaseGPUBuffer(device, clear_vbuf);
            clear_vbuf = NULL;
        }
        if (vtx_transfer) {
            SDL_ReleaseGPUTransferBuffer(device, vtx_transfer);
            vtx_transfer = NULL;
        }
        if (tex_upload_transfer) {
            SDL_ReleaseGPUTransferBuffer(device, tex_upload_transfer);
            tex_upload_transfer = NULL;
        }
        if (tex_download_transfer) {
            SDL_ReleaseGPUTransferBuffer(device, tex_download_transfer);
            tex_download_transfer = NULL;
        }
        if (swapchain_ok) {
            SDL_ReleaseWindowFromGPUDevice(device, sdl3_window);
            swapchain_ok = false;
        }
        SDL_DestroyGPUDevice(device);
        device = NULL;
        command_descriptors = 0;
        descriptor_rollover_reported = false;
    }
    if (sdl3_window) {
        SDL_DestroyWindow(sdl3_window);
        sdl3_window = NULL;
        is_window_visible = false;
    }
    SoftwareRasterizer_FreeGeometry();
    SDL_Quit();
    is_platform_initialized = false;
    is_platform_init_successful = false;
}

#ifdef PE_PS5_GPU_NATIVE
void Psyz_VideoShutdown(void) {
    native_app_shutdown_requested = true;
    native_quit_in_progress = true;
    QuitPlatform();
}
#endif

void ResetPlatform(void) {
    cur_tpage = 0;
    internal_res = 1;
    geometry_correction = false;
    set_geometry_correction = false;
    sprite_filtering = set_sprite_filtering = false;
    antialiasing = set_antialiasing = model_filtering = set_model_filtering =
        false;
    Psyz_PgxpSetActive(0);
    QuitPlatform();
}

static bool DownloadVramRegionAsRGBA8888(int x, int y, int w, int h, u8* out) {
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x >= VRAM_W || y >= VRAM_H ||
        w > VRAM_W - x || h > VRAM_H - y)
        return false;
    if (UseSoftwareBackend()) {
        u16* words = malloc((size_t)w * h * sizeof(*words));
        if (!words)
            return false;
        PS1_RECT region = {x, y, w, h};
        software_rasterizer.store_image(&region, (u_long*)words);
        ConvertRgb5551ToRgba8888(words, out, (size_t)w * h);
        free(words);
        return true;
    }
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
        return false;
    }
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    const SDL_GPUTextureRegion region = {
        .texture = vram_render,
        .x = (Uint32)x,
        .y = (Uint32)y,
        .w = (Uint32)w,
        .h = (Uint32)h,
        .d = 1,
    };
    const SDL_GPUTextureTransferInfo transfer = {
        .transfer_buffer = tex_download_transfer,
    };
    SDL_DownloadFromGPUTexture(copy, &region, &transfer);
    SDL_EndGPUCopyPass(copy);
    if (!SubmitCmdAndWait())
        return false;

    const u8* map =
        SDL_MapGPUTransferBuffer(device, tex_download_transfer, false);
    if (!map) {
        ERRORF("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
        return false;
    }
    memcpy(out, map, (size_t)w * h * 4);
    SDL_UnmapGPUTransferBuffer(device, tex_download_transfer);
    return true;
}

static unsigned char* AllocRgb888Region(int x, int y, int w, int h) {
    if (!UseSoftwareBackend() && (!device || !vram_render)) {
        ERRORF("GPU device not initialized");
        return NULL;
    }

    unsigned char* pixels = malloc((size_t)w * h * 3);
    u8* rgba = malloc((size_t)w * h * 4);
    if (!pixels || !rgba) {
        free(pixels);
        free(rgba);
        return NULL;
    }

    if (!DownloadVramRegionAsRGBA8888(x, y, w, h, rgba)) {
        free(pixels);
        free(rgba);
        return NULL;
    }
    const u8* src = rgba;
    unsigned char* dst = pixels;
    for (int i = 0; i < w * h; i++) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst += 3;
        src += 4;
    }
    free(rgba);
    return pixels;
}

unsigned char* Psyz_VideoAllocCapturedFrame(int* w, int* h) {
    *w = display_size.x;
    *h = display_size.y;
    if (display_rgb24)
        return Sdl3Common_ReadRgb24(display_area.x, display_area.y, *w, *h);
    return AllocRgb888Region(display_area.x, display_area.y, *w, *h);
}

unsigned char* Psyz_VideoAllocVramDump(int* w, int* h) {
    *w = VRAM_W;
    *h = VRAM_H;
    return AllocRgb888Region(0, 0, VRAM_W, VRAM_H);
}

unsigned char* Psyz_VideoAllocRenderedFrame(int* w, int* h) {
    if (w)
        *w = 0;
    if (h)
        *h = 0;
    if (!w || !h)
        return NULL;
    if (!InitPlatform())
        return NULL;
    Draw_FlushBuffer();
    if (!UseSoftwareBackend())
        ApplyPendingInternalRes();
    MovieFrame* movie =
        disp_on && !debug_show_vram ? FindMovieFrame(display_area.y) : NULL;
    if (!movie && !UseSoftwareBackend() && display_rgb24 && title_image) {
        u8* native = Sdl3Common_ReadRgb24(
            display_area.x, display_area.y, display_size.x, display_size.y);
        SDL_Surface* enhanced = native ? BuildTitleDisplay(native) : NULL;
        free(native);
        if (enhanced) {
            u8* pixels = malloc((size_t)enhanced->w * enhanced->h * 3);
            if (!pixels)
                return NULL;
            for (int y = 0; y < enhanced->h; ++y)
                for (int x = 0; x < enhanced->w; ++x)
                    memcpy(pixels + ((size_t)y * enhanced->w + x) * 3,
                           (u8*)enhanced->pixels + (size_t)y * enhanced->pitch +
                               x * 4,
                           3);
            *w = enhanced->w;
            *h = enhanced->h;
            return pixels;
        }
    }
    if (!movie &&
        (UseSoftwareBackend() || display_rgb24 ||
         (!scaled_vram_render && !widescreen && !interp_present_mid))) {
        unsigned char* pixels = Psyz_VideoAllocCapturedFrame(w, h);
        if (!pixels)
            *w = *h = 0;
        return pixels;
    }
    if ((!movie && !scaled_vram_render && !widescreen && !interp_present_mid) ||
        display_area.x < 0 || display_area.y < 0 || display_size.x <= 0 ||
        display_size.y <= 0 || display_area.x > VRAM_W - display_size.x ||
        display_area.y > VRAM_H - display_size.y)
        return NULL;
    unsigned output_scale = Psyz_VideoGetInternalResolution();
    unsigned width = (unsigned)display_size.x * output_scale;
    unsigned height = (unsigned)display_size.y * output_scale;
    bool capture_widescreen = widescreen && !debug_show_vram;
    if (capture_widescreen || movie) {
        if (movie) {
            height = movie->surface->h;
            width =
                (height * (widescreen ? 16u : 4u) + (widescreen ? 4u : 1u)) /
                (widescreen ? 9u : 3u);
        } else {
            width = (height * 16u + 4u) / 9u;
        }
        if (!ws_capture || ws_capture_width != width ||
            ws_capture_height != height) {
            if (ws_capture)
                SDL_ReleaseGPUTexture(device, ws_capture);
            ws_capture_width = width;
            ws_capture_height = height;
            const SDL_GPUTextureCreateInfo capture_info = {
                .type = SDL_GPU_TEXTURETYPE_2D,
                .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                .width = width,
                .height = height,
                .layer_count_or_depth = 1,
                .num_levels = 1};
            ws_capture = SDL_CreateGPUTexture(device, &capture_info);
        }
        if (!ws_capture)
            return NULL;
        ws_capture_active = true;
        PlatformBackend_Present();
        ws_capture_active = false;
    }
    size_t count = (size_t)width * height;
    unsigned char* pixels = malloc(count * 3);
    SDL_GPUTransferBufferCreateInfo info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
        .size = (Uint32)(count * 4)};
    SDL_GPUTransferBuffer* transfer =
        SDL_CreateGPUTransferBuffer(device, &info);
    if (!pixels || !transfer) {
        free(pixels);
        if (transfer)
            SDL_ReleaseGPUTransferBuffer(device, transfer);
        return NULL;
    }
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
        free(pixels);
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        return NULL;
    }
    SDL_GPUBlitRegion visible = {
        .texture = interp_present_mid ? interpolated_vram : GetRenderTarget(),
        .x = (Uint32)display_area.x * internal_res,
        .y = (Uint32)(interp_present_mid ? interp_next_y : display_area.y) *
             internal_res,
        .w = (Uint32)display_size.x * internal_res,
        .h = (Uint32)display_size.y * internal_res};
    if (capture_widescreen || movie)
        visible =
            (SDL_GPUBlitRegion){.texture = ws_capture, .w = width, .h = height};
    else if (antialiasing) {
        visible = PrepareDisplayTexture(cmd, visible);
        if (visible.w != width || visible.h != height) {
            SubmitCmdAndWait();
            free(pixels);
            SDL_ReleaseGPUTransferBuffer(device, transfer);
            return NULL;
        }
    }
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) {
        free(pixels);
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        return NULL;
    }
    SDL_GPUTextureRegion region = {
        .texture = visible.texture,
        .x = visible.x,
        .y = visible.y,
        .w = width,
        .h = height,
        .d = 1};
    SDL_GPUTextureTransferInfo destination = {.transfer_buffer = transfer};
    SDL_DownloadFromGPUTexture(copy, &region, &destination);
    SDL_EndGPUCopyPass(copy);
    if (!SubmitCmdAndWait()) {
        free(pixels);
        /* transfer remains referenced by an uncertain submitted readback. */
        if (!gpu_retirement_uncertain)
            SDL_ReleaseGPUTransferBuffer(device, transfer);
        return NULL;
    }
    const u8* rgba = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (rgba) {
        for (size_t i = 0; i < count; ++i)
            memcpy(pixels + i * 3, rgba + i * 4, 3);
        SDL_UnmapGPUTransferBuffer(device, transfer);
        *w = (int)width;
        *h = (int)height;
    } else {
        free(pixels);
        pixels = NULL;
    }
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return pixels;
}

static void UpdateScissor() {
    int width = draw_area_end.x - draw_area_start.x + 1;
    int height = draw_area_end.y - draw_area_start.y + 1;
    if (width <= 0 || height <= 0) {
        // Draw_SetAreaStart gets called before Draw_SetAreaEnd, it happens
        // that either width or height are zero. Just ignore the call.
        return;
    }

    if (!sdl3_window || !InitPlatform()) {
        return;
    }
    Draw_FlushBuffer();

    scissor_rect.x = draw_area_start.x;
    scissor_rect.y = draw_area_start.y;
    scissor_rect.w = width;
    scissor_rect.h = height;
}

unsigned Psyz_VideoGetInternalResolution(void) {
    return internal_res / (antialiasing ? 2u : 1u);
}

int Psyz_VideoSetInternalResolution(unsigned multiplier) {
    if (gpu_failed)
        return -1;
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (multiplier != 1)
        return -1;
#endif
    if (multiplier < 1) {
        return -1;
    }
    if (multiplier > PSYZ_INTERNAL_RES_MAX) {
        WARNF("internal resolution %dx exceeds maximum value of %dx",
              multiplier, PSYZ_INTERNAL_RES_MAX);
        return -1;
    }
    set_internal_res = multiplier;
    if (sdl3_window && is_platform_init_successful) {
        ApplyPendingInternalRes();
    }
    return 0;
}

int Psyz_VideoGetGeometryCorrection(void) {
    return set_geometry_correction ? 1 : 0;
}

int Psyz_VideoSetGeometryCorrection(int enabled) {
    if (gpu_failed)
        return -1;
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (enabled && !Psyz_CpuGeometryAvailable())
        return -1;
#endif
    set_geometry_correction = enabled != 0;
    if (sdl3_window && is_platform_init_successful) {
        ApplyPendingInternalRes();
    } else {
        geometry_correction = set_geometry_correction;
        Psyz_PgxpSetActive(
            !headless_renderer &&
            (set_geometry_correction || set_effect_geometry_correction ||
             set_model_filtering || interpolation_enabled));
        Psyz_PgxpSetCulling(set_geometry_correction);
    }
    return 0;
}

int Psyz_VideoSetAntialiasing(int enabled) {
    if (gpu_failed)
        return -1;
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (enabled)
        return -1;
#endif
    set_antialiasing = enabled != 0;
    if (sdl3_window && is_platform_init_successful)
        ApplyPendingInternalRes();
    return 0;
}
int Psyz_VideoGetAntialiasing(void) { return set_antialiasing; }
int Psyz_VideoSetModelFiltering(int enabled) {
    if (gpu_failed)
        return -1;
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (enabled)
        return -1;
#endif
    set_model_filtering = enabled != 0;
    if (sdl3_window && is_platform_init_successful)
        ApplyPendingInternalRes();
    else {
        model_filtering = set_model_filtering;
        Psyz_PgxpSetActive(
            !headless_renderer &&
            (set_geometry_correction || set_effect_geometry_correction ||
             set_model_filtering || interpolation_enabled));
    }
    return 0;
}
int Psyz_VideoGetModelFiltering(void) { return set_model_filtering; }
int Psyz_VideoSetSpriteFiltering(int enabled) {
    if (gpu_failed)
        return -1;
    set_sprite_filtering = enabled != 0;
    if (sdl3_window && is_platform_init_successful)
        ApplyPendingInternalRes();
    else
        sprite_filtering = set_sprite_filtering;
    return set_sprite_filtering == (enabled != 0) ? 0 : -1;
}
int Psyz_VideoGetSpriteFiltering(void) { return set_sprite_filtering; }

int Psyz_VideoSetDynamicLighting(int enabled) {
    if (gpu_failed)
        return -1;
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (enabled)
        return -1;
#endif
    dynamic_lighting = enabled != 0;
    return 0;
}
int Psyz_VideoGetDynamicLighting(void) { return dynamic_lighting ? 1 : 0; }
int Psyz_VideoSetEffectGeometryCorrection(int enabled) {
    if (gpu_failed)
        return -1;
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (enabled)
        return -1;
#endif
    set_effect_geometry_correction = enabled != 0;
    Psyz_PgxpSetEffectEnabled(set_effect_geometry_correction);
    if (sdl3_window && is_platform_init_successful) {
        ApplyPendingInternalRes();
    } else {
        effect_geometry_correction = set_effect_geometry_correction;
        Psyz_PgxpSetActive(
            !headless_renderer &&
            (set_geometry_correction || set_effect_geometry_correction ||
             set_model_filtering || interpolation_enabled));
    }
    return 0;
}
int Psyz_VideoGetEffectGeometryCorrection(void) {
    return set_effect_geometry_correction ? 1 : 0;
}

int Psyz_VideoSetWidescreen(int enabled) {
#if defined(PE_PS5) && !defined(PE_PS5_GPU_NATIVE)
    if (enabled)
        return -1;
#endif
    if ((enabled != 0) != widescreen) {
        Draw_FlushBuffer();
        widescreen = enabled != 0;
#ifdef PE_PS5
        SoftwareRasterizer_WideReset();
        INFOF("CPU experimental wide=%d; room-span bounded crop; native0.8 "
              "pack extends limited rooms",
              widescreen);
#endif
        ws_picture[0].y = ws_picture[1].y = -1;
        ws_centred = false;
        if (!widescreen && device) {
            if (prescale_display) {
                SDL_ReleaseGPUTexture(device, prescale_display);
                prescale_display = NULL;
                prescale_width = prescale_height = 0;
            }
            if (ws_capture) {
                SDL_ReleaseGPUTexture(device, ws_capture);
                ws_capture = NULL;
                ws_capture_width = ws_capture_height = 0;
            }
        }
    }
    return 0;
}
int Psyz_VideoGetWidescreen(void) { return widescreen; }
void Psyz_VideoSetWidescreenCentred(int enabled) {
    if ((enabled != 0) != ws_centred) {
        Draw_FlushBuffer();
        ws_centred = enabled != 0;
    }
}
void Psyz_VideoSetWidescreenField(int enabled) {
    if ((enabled != 0) != ws_field) {
        Draw_FlushBuffer();
        ws_field = enabled != 0;
    }
}
static void SetWidescreenPicture(int buffer_y, int left, int right, bool field,
                                 float dx, float dy, int camera_x);
void Psyz_VideoSetWidescreenPicture(int buffer_y, int left, int right) {
    SetWidescreenPicture(buffer_y, left, right, false, 0.0f, 0.0f, 0);
}
void Psyz_VideoSetWidescreenPictureShifted(
    int buffer_y, int left, int right, float dx, float dy, int camera_x) {
    SetWidescreenPicture(buffer_y, left, right, true, dx, dy, camera_x);
}
static void SetWidescreenPicture(int buffer_y, int left, int right, bool field,
                                 float dx, float dy, int camera_x) {
    int slot = ws_picture[0].y == buffer_y
                   ? 0
                   : (ws_picture[1].y == buffer_y ? 1 : -1);
    if (slot < 0) {
        slot = ws_picture[0].y < 0 ? 0 : 1;
    }
    if (ws_picture[slot].y != buffer_y && ws_picture[0].y >= 0 &&
        ws_picture[1].y >= 0) {
        /* a third buffer: forget both, the presenter falls back to all */
        ws_picture[1].y = -1;
        slot = 0;
    }
    /* The view slides towards the side that has picture at a room's end, so
     * the end of the picture lines up with the view's edge, but never so far
     * that the game's own screen leaves the view. A picture narrower than
     * the view is shown within its available span, unshifted, with uncovered
     * bars. A partially extended picture retains its real bounds without
     * stretching. Drawing into the buffer squeezes around the shifted point
     * from here on, so the buffer holds the shifted view. */
    Draw_FlushBuffer();
    ws_centred = false;
    ws_field = false;
    const float centre = (float)display_size.x * 0.5f;
    const float half = WidescreenViewHalf(
        GetCurrentGameAspectRatio(display_size.x, display_size.y));
    const float max_shift = SDL_max(0.0f, half - centre);
    float shift = 0.0f;
    /* the view as it would be for the room where it belongs */
    float exact_shift = 0.0f;
    bool ends_move = false;
    dx = SDL_clamp(dx, -2.0f, 2.0f);
    dy = SDL_clamp(dy, -2.0f, 2.0f);
    /* A room can have real side art without covering an entire16:9 view.
     * Keep that span: the presenter already intersects it with the view and
     * clears uncovered pixels. Collapsing384px art to320 loses valid geometry
     * and also makes metadata depend on stale title/display dimensions. */
    if (left < right && (float)(right - left) >= 2.0f * half) {
        /* whole pixels, rounded towards the picture so no sliver of black shows
         */
        if (centre - half < (float)left) {
            shift = SDL_ceilf((float)left - (centre - half));
        } else if (centre + half > (float)right) {
            shift = SDL_floorf((float)right - (centre + half));
        }
        if (centre - half < (float)left + dx) {
            exact_shift = (float)left + dx - (centre - half);
        } else if (centre + half > (float)right + dx) {
            exact_shift = (float)right + dx - (centre + half);
        }
        ends_move = true;
    }
    shift = SDL_clamp(shift, -max_shift, max_shift);
    exact_shift = SDL_clamp(exact_shift, -max_shift, max_shift);
    ws_picture[slot].y = buffer_y;
    ws_picture[slot].left = left;
    ws_picture[slot].right = right;
    ws_picture[slot].shift = (int)shift;
    /* A view that follows the picture's end to the fraction keeps the room
     * still on screen: only the room's shift past that is left to show. */
    ws_picture[slot].field = field;
    ws_picture[slot].ends_move = ends_move;
    ws_picture[slot].ex = field ? dx - (exact_shift - shift) : 0.0f;
    ws_picture[slot].ey = field ? dy : 0.0f;
    ws_picture[slot].camera_x = camera_x;
    int previous = 1 - slot;
    float qx, qy, px, py;
    WidescreenFieldStep(slot, (float)internal_res, &qx, &qy);
    bool pair =
        ws_picture[previous].y >= 0 && ws_picture[previous].field == field;
    if (!pair)
        previous = slot;
    WidescreenFieldStep(previous, (float)internal_res, &px, &py);
    ws_mid_qx[slot] = (qx + px) * 0.5f;
    ws_mid_qy[slot] = (qy + py) * 0.5f;
    ws_mid_shift[slot] =
        (ws_picture[slot].shift + ws_picture[previous].shift) * 0.5f;
    ws_mid_ex[slot] = (ws_picture[slot].ex + ws_picture[previous].ex) * 0.5f;
    ws_mid_ey[slot] = (ws_picture[slot].ey + ws_picture[previous].ey) * 0.5f;
    ws_mid_left[slot] =
        (ws_picture[slot].left + ws_picture[previous].left) * 0.5f;
    ws_mid_right[slot] =
        (ws_picture[slot].right + ws_picture[previous].right) * 0.5f;
#ifdef PE_PS5
    if (widescreen && !display_rgb24)
        SoftwareRasterizer_WideBegin(
            slot, display_area.x, buffer_y, display_size.x, display_size.y,
            (int)cpu_geometry_scale);
#endif
}

static void ApplyDisplayPendingChanges() {
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    ApplyPendingInternalRes();
    if (cur_display_size.x != display_size.x ||
        cur_display_size.y != display_size.y ||
        (!is_window_visible && !hidden_gpu_renderer)) {
        if (!is_window_visible) {
#ifdef PLATFORM_IOS
            SDL_GetWindowSizeInPixels(
                sdl3_window, &wnd_size_in_pixels.w, &wnd_size_in_pixels.h);
#else
            SetWindowSizeInPixels(DEFAULT_FRONT_W, DEFAULT_FRONT_H);
#endif
        }
        cur_display_size = display_size;
    }
    if (!is_window_visible && !hidden_gpu_renderer) {
        SDL_ShowWindow(sdl3_window);
        is_window_visible = true;
#ifdef PLATFORM_IOS
        SDL_GetWindowSizeInPixels(
            sdl3_window, &wnd_size_in_pixels.w, &wnd_size_in_pixels.h);
        Psyz_IosAttachWindow(sdl3_window);
#endif
    }
    if (cur_disp_horiz != set_disp_horiz || cur_disp_vert != set_disp_vert) {
        cur_disp_horiz = set_disp_horiz;
        cur_disp_vert = set_disp_vert;
    }
}

void Draw_Reset() {
    if (UseSoftwareBackend()) {
        software_rasterizer.reset();
        return;
    }
    NOT_IMPLEMENTED;
}

void Draw_DisplayEnable(unsigned int on) {
    if (UseSoftwareBackend()) {
#ifdef PE_PS5
        /* Interactive software presentation still obeys the PS1 display mask.
         */
        if (ps5_interactive_software)
            disp_on = on;
#endif
        return;
    }
    disp_on = on;
    if (on) {
        ApplyDisplayPendingChanges();
    }
}

void Draw_DisplayArea(unsigned int x, unsigned int y) {
#ifdef PE_PS5_GPU_NATIVE
    /* Queued geometry belongs to the old display contract and metadata. */
    Draw_FlushBuffer();
#endif
    if (UseSoftwareBackend() &&
        (x != (unsigned)display_area.x || y != (unsigned)display_area.y))
        SoftwareRasterizer_Reject2x();
    /* A buffer's picture span lasts until the display leaves it: the next
     * frame drawn there sets a new one, or draws without one (all shown). */
    if ((int)y != display_area.y) {
        for (int i = 0; i < 2; ++i) {
            if (ws_picture[i].y == display_area.y)
                ws_picture[i].y = -1;
        }
    }
    display_area.x = (int)x;
    display_area.y = (int)y;
    if (UseSoftwareBackend())
        return;

    Draw_FlushBuffer();
    ApplyDisplayPendingChanges();
}

void Draw_DisplayHorizontalRange(unsigned int start, unsigned int end) {
#ifdef PE_PS5_GPU_NATIVE
    /* Queued geometry belongs to the old display contract and metadata. */
    Draw_FlushBuffer();
#endif
    if (UseSoftwareBackend())
        return;
    set_disp_horiz = (int)(end - start) / 10;
    ApplyDisplayPendingChanges();
}

void Draw_DisplayVerticalRange(unsigned int start, int unsigned end) {
#ifdef PE_PS5_GPU_NATIVE
    /* Queued geometry belongs to the old display contract and metadata. */
    Draw_FlushBuffer();
#endif
    if (UseSoftwareBackend() && (int)(end - start) != set_disp_vert)
        SoftwareRasterizer_Reject2x();
    set_disp_vert = (int)(end - start);
    display_size.y = set_disp_vert * (display_double_height ? 2 : 1);
    if (UseSoftwareBackend())
        return;
    ApplyDisplayPendingChanges();
}

void Draw_SetDisplayMode(DisplayMode* mode) {
#ifdef PE_PS5_GPU_NATIVE
    /* Queued geometry belongs to the old display contract and metadata. */
    Draw_FlushBuffer();
#endif
    if (UseSoftwareBackend())
        SoftwareRasterizer_Reject2x();
    display_rgb24 = mode->rgb24;
    // TODO the interlace flag is ignored
    if (mode->reversed) {
        WARNF("reverse mode not supported");
    }
    is_pal = mode->pal;
    if (mode->horizontal_resolution_368) {
        display_size.x = 368;
    } else {
        switch (mode->horizontal_resolution) {
        case 0:
            display_size.x = 256;
            break;
        case 1:
            display_size.x = 320;
            break;
        case 2:
            display_size.x = 512;
            break;
        case 3:
            display_size.x = 640;
            break;
        default:
            break;
        }
    }
    display_double_height = mode->vertical_resolution;
    display_size.y = set_disp_vert * (display_double_height ? 2 : 1);
    if (!UseSoftwareBackend())
        ApplyDisplayPendingChanges();

    double new_target_fps = mode->pal ? VSYNC_PAL : VSYNC_NTSC;
    if (new_target_fps != target_frame_rate) {
        UpdateTargetFramerate(new_target_fps);
    }
}

int Draw_ExequeSync() { return 0; }

// optimization to avoid sampling the VRAM on an untextured batch draw
static bool batch_has_texture = false;
/* A future ownership-aware software consumer calls Take exactly once before
 * dispatch; these wrappers expose real data without enabling presentation. */
int Psyz_CpuMaterialSample2x(
    unsigned px, unsigned py, uint16_t native, uint16_t out[4]) {
    return CpuMaterialSample2x(cpu_material_next, px, py, native, out);
}
void Psyz_CpuMaterialEndPrimitive(void) { (void)CpuMaterialTake(); }

/* Whether the next primitive (`code`) shows the rectangle picked on the UI
 * sheet; the pick is used up either way. */
static bool UiSheetTake(int code, int max_len) {
    const bool picked = ui_next;
    ui_next = false;
    return picked && Psyz_GpuHasUiSheet() &&
           ((code == 0x64 && max_len >= 4) || (code == 0x2c && max_len >= 9));
}
static void UiSheetApply(Vertex* v) {
    for (int i = 0; i < 4; ++i) {
        v[i].hd_uv[0] = ui_next_rect[(i & 1) ? 2 : 0] / ui_sheet_size[0];
        v[i].hd_uv[1] = ui_next_rect[(i & 2) ? 3 : 1] / ui_sheet_size[1];
        v[i].hd_uv[2] = 4.0f;
    }
    dialogue_font_batch = UI_SHEET;
}

int Draw_PushPrim(u_long* packets, int max_len) {
    int dialogue_glyph = dialogue_next_glyph,
        font_context = dialogue_next_context;
    unsigned font_crop = dialogue_next_crop, font_width = dialogue_next_width;
    dialogue_next_glyph = dialogue_next_context = -1;
    if (UseSoftwareBackend()) {
        /* Underlays are scaled GPU presentation only. Never feed their
         * placeholder PS1 texture into the native software framebuffer. */
        if (next_sprite_extension == 1) {
            next_sprite_extension = 0;
            Psyz_CpuMaterialEndPrimitive();
            return max_len >= 3 && (((unsigned)packets[0] >> 24) & ~3u) == 0x7cu
                       ? 3
                       : 0;
        }
#ifdef PE_PS5
        CpuWideContext();
        if (next_sprite_extension &&
            (max_len < 3 || (((unsigned)packets[0] >> 24) & ~3u) != 0x7cu))
            SoftwareRasterizer_WideReject();
        SoftwareRasterizer_SetExtensionSampler(
            next_sprite_extension && max_len >= 3 &&
                    (((unsigned)packets[0] >> 24) & ~3u) == 0x7cu
                ? CpuExtensionSample
                : NULL);
#endif
        SoftwareRasterizer_SetMaterialSampler(
            CpuMaterialEnabled() && !next_sprite_extension
                ? Psyz_CpuMaterialSample2x
                : NULL);
        int consumed = software_rasterizer.push_prim(packets, max_len);
        Psyz_CpuMaterialEndPrimitive();
        next_sprite_extension = false;
#ifdef PE_PS5
        SoftwareRasterizer_SetExtensionSampler(NULL);
#endif
        return consumed;
    }
    interpolation_packet_current = packets;
    int len = max_len;
    int code = (int)(*packets >> 24) & 0xFF;
    const bool ui = UiSheetTake(code, max_len);
    if (font_context < 0 || font_context > 1 || dialogue_glyph < 0 ||
        dialogue_glyph >= 78 || !native_fonts[font_context].valid ||
        !native_fonts[font_context].enabled ||
        !native_fonts[font_context].texture ||
        !native_fonts[font_context].sampler || !scaled_vram_render ||
        internal_res < 2 || font_crop > 11 || !font_width ||
        font_width > 12 - font_crop ||
        !((font_context == 0 && code == 0x64 && max_len >= 4 &&
           (packets[3] & 65535u) == 12u &&
           ((packets[3] >> 16) & 65535u) == 12u) ||
          (font_context == 1 && code == 0x2c && max_len >= 9)))
        dialogue_glyph = -1;
    /* Keep contiguous tagged glyphs together. Split before any ordinary
     * primitive so its atlas sampler can never inherit the font sheet. */
    if ((ui                    ? UI_SHEET
         : dialogue_glyph >= 0 ? font_context
                               : -1) != dialogue_font_batch)
        Draw_FlushBuffer();
    bool isPoly = !(code & 0x40);
    bool isLine = (code & 0x40) && !(code & 0x20);
    bool isTile = (code & 0x40) && (code & 0x20);
    bool isTextured = (code & TEXTURED) != 0;
    bool isGouraud = (code & GOURAUD) != 0;
    SpriteAtlas* atlas =
        (isTile && isTextured && (code & ~3) == 0x7C && next_sprite_tile_u < 0)
            ? next_sprite_atlas
            : NULL;
    SpriteAtlas* poly_atlas =
        (isPoly && isTextured && next_sprite_tile_u >= 0)
            ? next_sprite_atlas
            : NULL;
    int poly_tile_u = next_sprite_tile_u, poly_tile_v = next_sprite_tile_v;
    unsigned atlas_cell = next_sprite_cell;
    unsigned atlas_extension = next_sprite_extension;
    next_sprite_atlas = NULL;
    next_sprite_extension = false;
    next_sprite_tile_u = -1;
    /* One shared atlas: selecting a replacement must not split PS1 batches. */

    bool isShadeTex = !((code & 1) && isTextured && !isLine);
    u16 tpage = -1, clut = -1, pad2, pad3;
    Vertex* v;

    // A quad has two independent attribute planes, hence six vertices.
    // This also covers Gouraud's fifth-slot colour read-ahead.
    Draw_EnsureBufferWillNotOverflow(6, 6);
    v = vertex_cur;
    for (int i = 0; i < 6; ++i) {
        memset(v[i].polygon_gradient, 0, sizeof(v[i].polygon_gradient));
        memset(v[i].polygon_coverage, 0, sizeof(v[i].polygon_coverage));
        v[i].hd_uv[0] = v[i].hd_uv[1] = 0;
        v[i].hd_uv[2] = (atlas_extension && !atlas && isTile && isTextured &&
                         (code & ~3) == 0x7c)
                            ? 3
                            : 0;
        v[i].pgxp_pos[0] = 0.0f;
        v[i].pgxp_pos[1] = 0.0f;
        v[i].pgxp_pos[2] = -1.0f;
        v[i].t = 0;
    }
    if (isShadeTex) {
        v->r = (unsigned char)(*packets >> 0);
        v->g = (unsigned char)(*packets >> 8);
        v->b = (unsigned char)(*packets >> 16);
    } else {
        v->r = v->g = v->b = 0x80;
    }
    v->a = code & SEMITRANSP ? 0x80 : 0xFF;
    packets++;
    len--;
    if (isPoly) {
        if (code & TRIANGLE) {
            int wr, nVertices, nIndices;
            wr = writePacket(v++, code, len, packets, &clut);
            packets += wr;
            len -= wr;
            wr = writePacket(v++, code, len, packets, &tpage);
            packets += wr;
            len -= wr;
            wr = writePacket(v++, code, len, packets, &pad2);
            packets += wr;
            len -= wr;

            index_cur[0] = n_vertices + 0;
            index_cur[1] = n_vertices + 1;
            index_cur[2] = n_vertices + 2;
            if (code & EXTRA_VERTEX) {
                index_cur[3] = n_vertices + 1;
                index_cur[4] = n_vertices + 3;
                index_cur[5] = n_vertices + 2;
                nVertices = 4;
                nIndices = 6;
                wr = writePacket(v, code, len, packets, &pad3);
                packets += wr;
                len -= wr;
            } else {
                nVertices = 3;
                nIndices = 3;
            }
            if (isGouraud && wr == 2 + isTextured) {
                packets--;
                len++;
            }

            if (!isTextured) {
                clut = -1;
                tpage = cur_tpage | TPAGE_NOTEXTURE;
            }
            if (CanPolyDither(isGouraud, isTextured, isShadeTex)) {
                tpage |= TPAGE_DITHER;
            }
            if (!isGouraud || !isShadeTex) {
                VRGBA(vertex_cur[1]) = VRGBA(vertex_cur[2]) =
                    VRGBA(vertex_cur[3]) = VRGBA(vertex_cur[0]);
            }
            if (!isTextured) {
                WidenFullWidthFill(vertex_cur, nVertices);
            }

            {
                bool pgxp_valid = true;
                float min_w = 1e30f;
                float max_w = 0.0f;
                for (int i = 0; i < nVertices; ++i) {
                    float w = vertex_cur[i].pgxp_pos[2];
                    if (w <= 0.0f) {
                        pgxp_valid = false;
                        break;
                    }
                    if (w < min_w) {
                        min_w = w;
                    }
                    if (w > max_w) {
                        max_w = w;
                    }
                }
                if ((geometry_correction || effect_geometry_correction) &&
                    pgxp_trace_budget) {
                    bool finite = true;
                    for (int i = 0; i < nVertices; ++i)
                        for (int k = 0; k < 3; ++k)
                            if (SDL_isnanf(vertex_cur[i].pgxp_pos[k]) ||
                                SDL_isinff(vertex_cur[i].pgxp_pos[k]))
                                finite = false;
                    if (pgxp_valid)
                        ++pgxp_valid_polygons;
                    else
                        ++pgxp_fallback_polygons;
                    unsigned positive = 0;
                    for (int i = 0; i < nVertices; ++i)
                        if (vertex_cur[i].pgxp_pos[2] > 0.0f)
                            ++positive;
                    if (!positive)
                        ++pgxp_none_polygons;
                    else if (positive < (unsigned)nVertices)
                        ++pgxp_mixed_polygons;
                    if (!finite)
                        ++pgxp_nonfinite_polygons;
                }
                if (!pgxp_valid) {
                    for (int i = 0; i < nVertices; ++i) {
                        vertex_cur[i].pgxp_pos[2] = -1.0f;
                    }
                } else if (max_w > min_w * 8.0f) {
                    for (int i = 0; i < nVertices; ++i) {
                        vertex_cur[i].pgxp_pos[2] = 1.0f;
                    }
                }
            }

            {
                bool is_model_poly = true;
                for (int i = 0; i < nVertices; ++i) {
                    if (!(vertex_cur[i].t & TPAGE_MODEL) ||
                        vertex_cur[i].pgxp_pos[2] <= 0.0f) {
                        is_model_poly = false;
                        break;
                    }
                }
                if (is_model_poly) {
                    tpage |= TPAGE_MODEL;
                    if (!geometry_correction) {
                        for (int i = 0; i < nVertices; ++i) {
                            vertex_cur[i].pgxp_pos[2] = -1.0f;
                        }
                    }
                }
            }
#ifdef PE_PS5_GPU_NATIVE
            /* Match the original shadow FT4 signature only. This is a trace,
             * not ownership inference for filtering or replacement. */
            if (code == 0x2e && nVertices == 4 && (tpage & 511u) == 0xcbu &&
                clut == 0x7210u) {
                static unsigned shadow_trace_count;
                if (shadow_trace_count < 24) {
                    ++shadow_trace_count;
                    int64_t a = (int64_t)(vertex_cur[1].x - vertex_cur[0].x) *
                                    (vertex_cur[2].y - vertex_cur[0].y) -
                                (int64_t)(vertex_cur[1].y - vertex_cur[0].y) *
                                    (vertex_cur[2].x - vertex_cur[0].x);
                    int64_t z = (int64_t)(vertex_cur[3].x - vertex_cur[1].x) *
                                    (vertex_cur[2].y - vertex_cur[1].y) -
                                (int64_t)(vertex_cur[3].y - vertex_cur[1].y) *
                                    (vertex_cur[2].x - vertex_cur[1].x);
                    SDL_Log(
                        "[Shadow copied] trace=%u page=%u clut=%u abr=%u "
                        "xy=%d,%d/%d,%d/%d,%d/%d,%d area=%lld/%lld "
                        "modelbits=%u/%u/%u/%u "
                        "pgxp=%g,%g,%g/%g,%g,%g/%g,%g,%g/%g,%g,%g precision=%d "
                        "effect_precision=%d filter=%d code=2e "
                        "source-match=signature-only",
                        shadow_trace_count, (unsigned)tpage, (unsigned)clut,
                        (tpage >> 5) & 3u, vertex_cur[0].x, vertex_cur[0].y,
                        vertex_cur[1].x, vertex_cur[1].y, vertex_cur[2].x,
                        vertex_cur[2].y, vertex_cur[3].x, vertex_cur[3].y,
                        (long long)a, (long long)z,
                        !!(vertex_cur[0].t & TPAGE_MODEL),
                        !!(vertex_cur[1].t & TPAGE_MODEL),
                        !!(vertex_cur[2].t & TPAGE_MODEL),
                        !!(vertex_cur[3].t & TPAGE_MODEL),
                        (double)vertex_cur[0].pgxp_pos[0],
                        (double)vertex_cur[0].pgxp_pos[1],
                        (double)vertex_cur[0].pgxp_pos[2],
                        (double)vertex_cur[1].pgxp_pos[0],
                        (double)vertex_cur[1].pgxp_pos[1],
                        (double)vertex_cur[1].pgxp_pos[2],
                        (double)vertex_cur[2].pgxp_pos[0],
                        (double)vertex_cur[2].pgxp_pos[1],
                        (double)vertex_cur[2].pgxp_pos[2],
                        (double)vertex_cur[3].pgxp_pos[0],
                        (double)vertex_cur[3].pgxp_pos[1],
                        (double)vertex_cur[3].pgxp_pos[2], geometry_correction,
                        effect_geometry_correction, model_filtering);
                }
            }
#endif
            tpage =
                (tpage & (u16)~PSYZ_TPAGE_BANK_MASK) | ExtraTextureBits(tpage);
            /* A polygon cut from a 16x16 sprite: each corner samples the HD
             * cell where its texel sits in the tile (texels past 255 wrap, as
             * the u8 UVs do). */
            if (poly_atlas && sprite_atlases_enabled) {
                unsigned cell = atlas_cell + poly_atlas->first_cell;
                float left = (float)((cell % HD_ATLAS_COLUMNS) * 68 + 2),
                      top = (float)((cell / HD_ATLAS_COLUMNS) * 68 + 2);
                for (int i = 0; i < nVertices; ++i) {
                    int du = ((int)vertex_cur[i].u - poly_tile_u) & 255,
                        dv = ((int)vertex_cur[i].v - poly_tile_v) & 255;
                    if (du > 16)
                        du = 0;
                    if (dv > 16)
                        dv = 0;
                    vertex_cur[i].hd_uv[0] =
                        (left + du * 4.0f) / (float)HD_ATLAS_WIDTH;
                    vertex_cur[i].hd_uv[1] =
                        (top + dv * 4.0f) / (float)HD_ATLAS_HEIGHT;
                    vertex_cur[i].hd_uv[2] = 1.0f;
                }
            } else if (sprite_atlases_enabled && isTextured &&
                       cur_twin == TWIN_PACK(0xFF, 0xFF, 0x00, 0x00) &&
                       !(tpage & PSYZ_TPAGE_BANK_MASK) &&
                       PageHdFind(tpage, clut) != NULL) {
                /* A polygon from an HD page: each corner samples the picture
                 * where its texel sits (mode 1, as HD sprite tiles: the picture
                 * where the texel matches its reference). Texture-window draws
                 * (e.g. Draw_AllocColorGradient's tiled swatch) keep the native
                 * path so per-texel window wrapping stays intact. */
                PageHd* page = PageHdFind(tpage, clut);
                unsigned rx, ry, rs;
                PageHdRegion(page->region, &rx, &ry, &rs);
                float left = (float)rx + 2.0f, top = (float)ry + 2.0f;
                for (int i = 0; i < nVertices; ++i) {
                    float k = (float)page->size / 256.0f, ox = 0.0f,
                          oy = 0.0f;
                    unsigned w =
                        (((unsigned)clut >> 6) - page->clut_y0) * 16u +
                        ((unsigned)clut & 15u);
                    if (w < page->win_count) {
                        ox = page->wins[w][0];
                        oy = page->wins[w][1];
                        k = (float)page->wins[w][2] / 256.0f;
                    }
                    vertex_cur[i].hd_uv[0] =
                        (left + ox +
                         ((float)(vertex_cur[i].u & 255u) + 0.5f) * k) /
                        (float)HD_ATLAS_WIDTH;
                    vertex_cur[i].hd_uv[1] =
                        (top + oy +
                         ((float)(vertex_cur[i].v & 255u) + 0.5f) * k) /
                        (float)HD_ATLAS_HEIGHT;
                    /* Full-coverage pages opt into mode 8; the default
                     * page keeps strict mode 1 reference matching. */
                    vertex_cur[i].hd_uv[2] =
                        page->full_coverage ? 8.0f : 1.0f;
                }
            }
            if (isTextured && !(tpage & PSYZ_TPAGE_BANK_MASK))
                DuckApply(vertex_cur, (unsigned)nVertices, tpage, clut);
            else if (isTextured)
                BankHdApply(vertex_cur, (unsigned)nVertices, tpage, clut);
            if (dialogue_glyph >= 0 && font_context == 1 && nVertices == 4 &&
                tpage == 5 && clut == 0x089c) {
                unsigned u = (dialogue_glyph % 21) * 12 + font_crop,
                         vv = (dialogue_glyph / 21) * 12;
                int valid = 1;
                for (int i = 0; i < 4; i++)
                    if (vertex_cur[i].u != u + ((i & 1) ? font_width : 0) ||
                        vertex_cur[i].v != vv + ((i & 2) ? 12 : 0))
                        valid = 0;
                if (valid) {
                    float left = (dialogue_glyph % 8) * 52 + 2 + font_crop * 4,
                          top = (dialogue_glyph / 8) * 52 + 2;
                    for (int i = 0; i < 4; i++) {
                        vertex_cur[i].hd_uv[0] =
                            (left + ((i & 1) ? font_width * 4 : 0)) / 416.0f;
                        vertex_cur[i].hd_uv[1] =
                            (top + ((i & 2) ? 48 : 0)) / 520.0f;
                        vertex_cur[i].hd_uv[2] = 4.0f;
                    }
                    dialogue_font_batch = font_context;
                }
            }
            if (ui)
                UiSheetApply(vertex_cur);
            if (nVertices == 4) {
                Vertex second[3] = {vertex_cur[1], vertex_cur[3],
                                    vertex_cur[2]};
                if (code & SEMITRANSP) {
                    second[0].a = 0x81;
                }
                memcpy(vertex_cur + 3, second, sizeof(second));
                index_cur[3] = n_vertices + 3;
                index_cur[4] = n_vertices + 4;
                index_cur[5] = n_vertices + 5;
                nVertices = 6;
                SetPolygonAttributes(vertex_cur + 3);
            }
            SetPolygonAttributes(vertex_cur);
            for (int i = 0; i < nVertices; ++i) {
                SET_TC(&vertex_cur[i], tpage | TPAGE_POLYGON, clut);
            }
            Draw_EnqueueBuffer(nVertices, nIndices);
        } else {
            // shouldn't happen on a normal PSX application
            WARNF("code %02X not supported", code);
        }
    } else if (isLine) {
        bool padding = true;
        int nPoints = ((code >> 2) & 3) + 1;
        if (nPoints == 1) {
            padding = false;
            nPoints++; // don't ask, have faith
        }

        // accumulate line points first, then convert them to triangles
        short px[4], py[4];
        unsigned char cr[4], cg[4], cb[4], ca[4];
        int parsed = 0;
        cr[0] = v->r;
        cg[0] = v->g;
        cb[0] = v->b;
        ca[0] = v->a;
        for (int i = 0; len > 0 && i < nPoints; i++) {
            px[i] = s11(((short*)packets)[0]);
            py[i] = s11(((short*)packets)[1]);
            packets++;
            len--;
            parsed = i + 1;
            if (len > 0 && i + 1 < nPoints && isGouraud) {
                cr[i + 1] = ((u8*)packets)[0];
                cg[i + 1] = ((u8*)packets)[1];
                cb[i + 1] = ((u8*)packets)[2];
                ca[i + 1] = code & SEMITRANSP ? 0x80 : 0xFF;
                packets++;
                len--;
            }
        }
        if (!isGouraud) {
            for (int i = 1; i < parsed; i++) {
                cr[i] = cr[0];
                cg[i] = cg[0];
                cb[i] = cb[0];
                ca[i] = ca[0];
            }
        }
        if (padding) {
            len--;
        }

        int nSegments = parsed - 1;
        if (nSegments >= 1) {
            // for LINE_*4: 12 verts, 18 indices
            Draw_EnsureBufferWillNotOverflow(nSegments * 4, nSegments * 6);
            for (int s = 0; s < nSegments; s++) {
                short x0 = px[s];
                short y0 = py[s];
                short x1 = px[s + 1];
                short y1 = py[s + 1];
                int dx = x1 - x0;
                int dy = y1 - y0;

                // decides to thicken horizontally or vertically
                short ox, oy, ex, ey;
                if ((dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy)) {
                    ox = 0;
                    oy = 1;
                    ex = dx >= 0 ? 1 : -1;
                    ey = 0;
                } else {
                    ox = 1;
                    oy = 0;
                    ex = 0;
                    ey = dy >= 0 ? 1 : -1;
                }

                Vertex* q = vertex_cur;
                unsigned short base = n_vertices;
                q[0].x = x0;
                q[0].y = y0;
                q[1].x = (short)(x1 + ex);
                q[1].y = (short)(y1 + ey);
                q[2].x = (short)(x1 + ex + ox);
                q[2].y = (short)(y1 + ey + oy);
                q[3].x = (short)(x0 + ox);
                q[3].y = (short)(y0 + oy);
                q[0].r = cr[s];
                q[0].g = cg[s];
                q[0].b = cb[s];
                q[0].a = ca[s];
                q[3].r = cr[s];
                q[3].g = cg[s];
                q[3].b = cb[s];
                q[3].a = (code & SEMITRANSP) ? 0x81 : ca[s];
                q[1].r = cr[s + 1];
                q[1].g = cg[s + 1];
                q[1].b = cb[s + 1];
                q[1].a = ca[s + 1];
                q[2].r = cr[s + 1];
                q[2].g = cg[s + 1];
                q[2].b = cb[s + 1];
                q[2].a = ca[s + 1];
                u16 lt = cur_tpage | TPAGE_NOTEXTURE;
                if (CanLineDither()) {
                    lt |= TPAGE_DITHER;
                }
                for (int k = 0; k < 4; k++) {
                    q[k].hd_uv[0] = q[k].hd_uv[1] = q[k].hd_uv[2] = 0;
                    q[k].pgxp_pos[0] = (float)q[k].x;
                    q[k].pgxp_pos[1] = (float)q[k].y;
                    q[k].pgxp_pos[2] = -1.0f;
                    SET_TC(&q[k], lt, -1);
                }
                index_cur[0] = base + 0;
                index_cur[1] = base + 1;
                index_cur[2] = base + 2;
                index_cur[3] = base + 3;
                index_cur[4] = base + 0;
                index_cur[5] = base + 2;
                Draw_EnqueueBuffer(4, 6);
            }
        }
    } else if (isTile) {
        int x, y, w, h, tu, tv;
        x = s11(((short*)packets)[0]);
        y = s11(((short*)packets)[1]);
        packets++;
        len--;
        if (isTextured) {
            tu = ((u8*)packets)[0];
            tv = ((u8*)packets)[1];
            clut = ((s16*)packets)[1];
            tpage = cur_tpage;
            packets++;
            len--;
        } else {
            clut = -1;
            tpage = cur_tpage | TPAGE_NOTEXTURE;
        }
        switch (code & ~3) {
        case 0x60: // TILE
        case 0x64: // SPRT
            w = ((s16*)packets)[0];
            h = ((s16*)packets)[1];
            packets++;
            len--;
            break;
        case 0x68: // TILE_1
        case 0x6C:
            w = 1;
            h = 1;
            break;
        case 0x70: // TILE_8
        case 0x74: // SPRT_8
            w = 8;
            h = 8;
            break;
        case 0x78: // TILE_16
        case 0x7C: // SPRT_16
            w = 16;
            h = 16;
            break;
        default:
            // TODO warn about unrecognized code
            break;
        }
        vertex_cur[0].x = (short)(x);
        vertex_cur[0].y = (short)(y);
        vertex_cur[1].x = (short)(x + w);
        vertex_cur[1].y = (short)(y);
        vertex_cur[2].x = (short)(x);
        vertex_cur[2].y = (short)(y + h);
        vertex_cur[3].x = (short)(x + w);
        vertex_cur[3].y = (short)(y + h);
        if (isTextured) {
            vertex_cur[0].u = tu;
            vertex_cur[0].v = tv;
            vertex_cur[1].u = tu + w;
            vertex_cur[1].v = tv;
            vertex_cur[2].u = tu;
            vertex_cur[2].v = tv + h;
            vertex_cur[3].u = tu + w;
            vertex_cur[3].v = tv + h;
            /* Widescreen: a squeezed sprite reads only its own texels
             * (psx.frag.glsl); otherwise the bounds hold anything. */
            const bool own_texels = WidescreenDraw();
            for (int i = 0; i < 4; ++i) {
                vertex_cur[i].uv_bounds[0] = own_texels ? (float)tu : -32768.0f;
                vertex_cur[i].uv_bounds[1] = own_texels ? (float)tv : -32768.0f;
                vertex_cur[i].uv_bounds[2] =
                    own_texels ? (float)(tu + w - 1) : 32767.0f;
                vertex_cur[i].uv_bounds[3] =
                    own_texels ? (float)(tv + h - 1) : 32767.0f;
            }
        }
        VRGBA(vertex_cur[1]) = VRGBA(vertex_cur[2]) = VRGBA(vertex_cur[3]) =
            VRGBA(vertex_cur[0]);
        if (code & SEMITRANSP) {
            vertex_cur[3].a = 0x81;
        }
        if (!isTextured) {
            WidenFullWidthFill(vertex_cur, 4);
        }
        index_cur[0] = n_vertices + 0;
        index_cur[1] = n_vertices + 1;
        index_cur[2] = n_vertices + 2;
        index_cur[3] = n_vertices + 3;
        index_cur[4] = n_vertices + 2;
        index_cur[5] = n_vertices + 1;
        if (atlas) {
            float width = (float)HD_ATLAS_WIDTH,
                  height = (float)HD_ATLAS_HEIGHT;
            atlas_cell += atlas->first_cell;
            float left = (float)((atlas_cell % HD_ATLAS_COLUMNS) * 68 + 2),
                  top = (float)((atlas_cell / HD_ATLAS_COLUMNS) * 68 + 2);
            unsigned alpha = sprite_atlas_cell_alpha[atlas_cell];
            unsigned coverage =
                (atlas->static_hd_coverage ||
                 (atlas->selective_hd_coverage && (alpha & 2)))
                    ? 7
                : (alpha & 1) ? 6
                              : 1;
            for (int i = 0; i < 4; ++i) {
                vertex_cur[i].hd_uv[0] =
                    (left + ((i & 1) ? 64.0f : 0.0f)) / width;
                vertex_cur[i].hd_uv[1] =
                    (top + ((i & 2) ? 64.0f : 0.0f)) / height;
                if (atlas_extension) {
                    // Presentation-only margins do not consume native UV
                    // bounds. Keep their interpolated UVs local to the cell;
                    // carry the exact integer atlas origin without
                    // interpolation.
                    vertex_cur[i].hd_uv[0] = (i & 1) ? 64.0f : 0.0f;
                    vertex_cur[i].hd_uv[1] = (i & 2) ? 64.0f : 0.0f;
                    vertex_cur[i].uv_bounds[0] = left;
                    vertex_cur[i].uv_bounds[1] = top;
                }
                vertex_cur[i].hd_uv[2] =
                    atlas_extension
                        ? ((widescreen || atlas_extension == 1) &&
                                   sprite_atlases_enabled
                               ? 2
                               : 3)
                        : (sprite_atlases_enabled ? coverage : 0);
            }
        } else if (sprite_atlases_enabled && isTextured &&
                   cur_twin == TWIN_PACK(0xFF, 0xFF, 0x00, 0x00) &&
                   !(tpage & PSYZ_TPAGE_BANK_MASK) &&
                   PageHdFind(tpage, clut) != NULL) {
            /* A HUD/UI sprite drawn from an HD page: sample the same page
             * picture using the sprite corner UVs (as the polygon path does).
             * Texture-window draws (Draw_AllocColorGradient's tiled swatch)
             * stay on the native path to preserve per-texel wrapping. */
            PageHd* page = PageHdFind(tpage, clut);
            unsigned rx, ry, rs;
            PageHdRegion(page->region, &rx, &ry, &rs);
            float left = (float)rx + 2.0f, top = (float)ry + 2.0f;
            for (int i = 0; i < 4; ++i) {
                float k = (float)page->size / 256.0f, ox = 0.0f, oy = 0.0f;
                unsigned wi =
                    (((unsigned)clut >> 6) - page->clut_y0) * 16u +
                    ((unsigned)clut & 15u);
                if (wi < page->win_count) {
                    ox = page->wins[wi][0];
                    oy = page->wins[wi][1];
                    k = (float)page->wins[wi][2] / 256.0f;
                }
                /* Sprites interpolate rawUV across their native texel edges;
                 * the +0.5 used for polygon texel centres shifts the page
                 * picture by half a native texel. Map the edges directly.
                 * Keep the raw u16 corner so a sprite ending exactly at 256
                 * (the 24x24 target pointer) reaches the strip's right edge
                 * instead of wrapping to 0 through the 8-bit UV mask. */
                vertex_cur[i].hd_uv[0] =
                    (left + ox + (float)vertex_cur[i].u * k) /
                    (float)HD_ATLAS_WIDTH;
                vertex_cur[i].hd_uv[1] =
                    (top + oy + (float)vertex_cur[i].v * k) /
                    (float)HD_ATLAS_HEIGHT;
                vertex_cur[i].hd_uv[2] =
                    page->full_coverage ? 8.0f : 1.0f;
            }
        }
        for (int i = 0; i < 4; ++i) {
            vertex_cur[i].pgxp_pos[0] = (float)vertex_cur[i].x;
            vertex_cur[i].pgxp_pos[1] = (float)vertex_cur[i].y;
            vertex_cur[i].pgxp_pos[2] = -1.0f;
        }
        if (dialogue_glyph >= 0 && w == 12 && h == 12) {
            float left = (float)((dialogue_glyph % 8) * 52 + 2),
                  top = (float)((dialogue_glyph / 8) * 52 + 2);
            for (int i = 0; i < 4; i++) {
                vertex_cur[i].hd_uv[0] =
                    (left + ((i & 1) ? 48.0f : 0.0f)) / 416.0f;
                vertex_cur[i].hd_uv[1] =
                    (top + ((i & 2) ? 48.0f : 0.0f)) / 520.0f;
                vertex_cur[i].hd_uv[2] = 4.0f;
            }
            dialogue_font_batch = font_context;
        } else
            dialogue_glyph = -1;
        if (ui)
            UiSheetApply(vertex_cur);
        SET_TC_ALL(vertex_cur, tpage, clut);
        Draw_EnqueueBuffer(4, 6);
    }
    batch_has_texture |= isTextured;
    return max_len - len;
}

void Draw_SetAreaStart(int x, int y) {
    if (UseSoftwareBackend()) {
        software_rasterizer.area_start(x, y);
        draw_area_start.x = x;
        draw_area_start.y = y;
        return;
    }
    draw_area_start.x = x;
    draw_area_start.y = y;
}
void Draw_SetAreaEnd(int x, int y) {
    if (UseSoftwareBackend()) {
        software_rasterizer.area_end(x, y);
        draw_area_end.x = x;
        draw_area_end.y = y;
        return;
    }
    draw_area_end.x = x;
    draw_area_end.y = y;
    UpdateScissor();
}
void Draw_SetOffset(int x, int y) {
    if (UseSoftwareBackend()) {
        software_rasterizer.offset(x, y);
        return;
    }
    Draw_FlushBuffer();

    x = x % VRAM_W;
    y = y % VRAM_H;
    if (x < 0) {
        x += VRAM_W;
    }
    if (y < 0) {
        y += VRAM_H;
    }
    draw_offset.x = x;
    draw_offset.y = y;
}

void Draw_ClearImage(PS1_RECT* rect, u_char r, u_char g, u_char b) {
    if (UseSoftwareBackend()) {
        software_rasterizer.clear_image(rect, r, g, b);
        return;
    }
    if (rect->w == 0 || rect->h == 0) {
        return;
    }
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
        return;
    }

    Vertex quad[4] = {0};
    quad[0].x = rect->x;
    quad[0].y = rect->y;
    quad[1].x = (short)(rect->x + rect->w);
    quad[1].y = rect->y;
    quad[2].x = rect->x;
    quad[2].y = (short)(rect->y + rect->h);
    quad[3].x = (short)(rect->x + rect->w);
    quad[3].y = (short)(rect->y + rect->h);
    /* The fill writes RGB555 before any later polygon blends with VRAM. */
    for (int i = 0; i < 4; i++) {
        quad[i].r = color_5to8(r >> 3);
        quad[i].g = color_5to8(g >> 3);
        quad[i].b = color_5to8(b >> 3);
        quad[i].a = 0;
    }

    Vertex* map = SDL_MapGPUTransferBuffer(device, vtx_transfer, true);
    if (!map) {
        ERRORF("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
        return;
    }
    memcpy(map, quad, sizeof(quad));
    SDL_UnmapGPUTransferBuffer(device, vtx_transfer);

    cmd = ReserveDrawDescriptors(1);
    if (!cmd)
        return;
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    const SDL_GPUTransferBufferLocation src = {.transfer_buffer = vtx_transfer};
    const SDL_GPUBufferRegion dst = {
        .buffer = clear_vbuf, .size = sizeof(quad)};
    SDL_UploadToGPUBuffer(copy, &src, &dst, true);
    SDL_EndGPUCopyPass(copy);

    const SDL_GPUColorTargetInfo target = {
        .texture = vram_render,
        .load_op = SDL_GPU_LOADOP_LOAD,
        .store_op = SDL_GPU_STOREOP_STORE,
    };
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, NULL);
    SDL_BindGPUGraphicsPipeline(pass, pipe_clear);
    const SDL_GPUBufferBinding vb = {.buffer = clear_vbuf};
    SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
    SDL_DrawGPUPrimitives(pass, 4, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    MarkVramDirty((SDL_Rect){rect->x, rect->y, rect->w, rect->h});
    SyncNativeVramToScaled(rect->x, rect->y, rect->w, rect->h);
}

bool Psyz_BlitToScaledVram_SDL3GPU(
    SDL_GPUTexture* src_texture, int src_x, int src_y, int src_w, int src_h,
    int vram_x, int vram_y, int vram_w, int vram_h, bool linear_filter) {
    if (!src_texture || src_x < 0 || src_y < 0 || src_w <= 0 || src_h <= 0 ||
        vram_x < 0 || vram_y < 0 || vram_w <= 0 || vram_h <= 0 ||
        vram_x + vram_w > VRAM_W || vram_y + vram_h > VRAM_H) {
        return false;
    }
    if (gpu_failed || !is_platform_init_successful || UseSoftwareBackend() ||
        !device || !vram_render) {
        return false;
    }
    Draw_FlushBuffer();
    const bool blit_scaled = scaled_vram_render && internal_res > 1u;
    const bool blit_interp =
        interpolated_vram && interpolated_scale == internal_res &&
        internal_res > 1u;
    SDL_GPUCommandBuffer* cmd = ReserveDrawDescriptors(
        1u + (blit_scaled ? 1u : 0u) + (blit_interp ? 1u : 0u));
    if (!cmd) {
        return false;
    }
    const SDL_GPUFilter filter =
        linear_filter ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    const SDL_GPUBlitInfo native_blit = {
        .source = {.texture = src_texture,
                   .x = (Uint32)src_x,
                   .y = (Uint32)src_y,
                   .w = (Uint32)src_w,
                   .h = (Uint32)src_h},
        .destination = {.texture = vram_render,
                        .x = (Uint32)vram_x,
                        .y = (Uint32)vram_y,
                        .w = (Uint32)vram_w,
                        .h = (Uint32)vram_h},
        .load_op = SDL_GPU_LOADOP_LOAD,
        .filter = filter,
    };
    SDL_BlitGPUTexture(cmd, &native_blit);
    if (blit_scaled) {
        const SDL_GPUBlitInfo scaled_blit = {
            .source = native_blit.source,
            .destination = {.texture = scaled_vram_render,
                            .x = (Uint32)vram_x * internal_res,
                            .y = (Uint32)vram_y * internal_res,
                            .w = (Uint32)vram_w * internal_res,
                            .h = (Uint32)vram_h * internal_res},
            .load_op = SDL_GPU_LOADOP_LOAD,
            .filter = filter,
        };
        SDL_BlitGPUTexture(cmd, &scaled_blit);
    }
    if (blit_interp) {
        const SDL_GPUBlitInfo interp_blit = {
            .source = native_blit.source,
            .destination = {.texture = interpolated_vram,
                            .x = (Uint32)vram_x * internal_res,
                            .y = (Uint32)vram_y * internal_res,
                            .w = (Uint32)vram_w * internal_res,
                            .h = (Uint32)vram_h * internal_res},
            .load_op = SDL_GPU_LOADOP_LOAD,
            .filter = filter,
        };
        SDL_BlitGPUTexture(cmd, &interp_blit);
    }
    MarkVramDirty((SDL_Rect){vram_x, vram_y, vram_w, vram_h});
    return true;
}

void Draw_LoadImage(PS1_RECT* rect, u_long* p) {
    if (UseSoftwareBackend()) {
        software_rasterizer.load_image(rect, p);
        return;
    }
    if (rect->w == 0 || rect->h == 0) {
        return;
    }
    if (rect->x < 0 || rect->y < 0 || rect->w < 0 || rect->h < 0 ||
        rect->x + rect->w > VRAM_W || rect->y + rect->h > VRAM_H) {
        WARNF("rect (%d,%d %dx%d) is out of bound %dx%d, skipping upload",
              rect->x, rect->y, rect->w, rect->h, VRAM_W, VRAM_H);
        return;
    }
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
        return;
    }
    u8* map = SDL_MapGPUTransferBuffer(device, tex_upload_transfer, true);
    if (!map) {
        ERRORF("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
        return;
    }
    ConvertRgb5551ToRgba8888((const u16*)p, map, (size_t)rect->w * rect->h);
    SDL_UnmapGPUTransferBuffer(device, tex_upload_transfer);

    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    const SDL_GPUTextureTransferInfo src = {
        .transfer_buffer = tex_upload_transfer,
        .pixels_per_row = rect->w,
        .rows_per_layer = rect->h,
    };
    const SDL_GPUTextureRegion dst = {
        .texture = vram_render,
        .x = (Uint32)rect->x,
        .y = (Uint32)rect->y,
        .w = rect->w,
        .h = rect->h,
        .d = 1,
    };
    SDL_UploadToGPUTexture(copy, &src, &dst, false);
    SDL_EndGPUCopyPass(copy);
    MarkVramDirty((SDL_Rect){rect->x, rect->y, rect->w, rect->h});
    DuckUpload((SDL_Rect){rect->x, rect->y, rect->w, rect->h},
               (const unsigned short*)p);
    int max_x = SDL_max(640, SDL_max(display_area.x + display_size.x,
                                     scissor_rect.x + scissor_rect.w));
    int max_y = SDL_max(480, SDL_max(display_area.y + display_size.y,
                                     scissor_rect.y + scissor_rect.h));
    if (rect->x < max_x && rect->y < max_y) {
        SyncNativeVramToScaled(
            rect->x, rect->y, SDL_min(rect->w, max_x - rect->x),
            SDL_min(rect->h, max_y - rect->y));
    }
}

void Draw_StoreImage(PS1_RECT* rect, u_long* p) {
    if (UseSoftwareBackend()) {
        software_rasterizer.store_image(rect, p);
        return;
    }
    if (rect->w == 0 || rect->h == 0) {
        return;
    }
    if (rect->x < 0 || rect->y < 0 || rect->w < 0 || rect->h < 0 ||
        rect->x + rect->w > VRAM_W || rect->y + rect->h > VRAM_H) {
        WARNF("rect (%d,%d %dx%d) is out of bound %dx%d, skipping download",
              rect->x, rect->y, rect->w, rect->h, VRAM_W, VRAM_H);
        return;
    }
    if (!device || !vram_render) {
        return;
    }
    bool overlap_pending =
        n_vertices > 0 && rect->x < scissor_rect.x + scissor_rect.w &&
        scissor_rect.x < rect->x + rect->w &&
        rect->y < scissor_rect.y + scissor_rect.h &&
        scissor_rect.y < rect->y + rect->h;
    if (overlap_pending) {
        Draw_FlushBuffer();
    }
    bool all_known = true;
    for (int y = 0; y < rect->h && all_known; ++y) {
        size_t o = (size_t)(rect->y + y) * VRAM_W + rect->x;
        for (int x = 0; x < rect->w; ++x) {
            if (!duck_known[o + x]) {
                all_known = false;
                break;
            }
        }
    }
    if (all_known) {
        u16* dst = (u16*)p;
        for (int y = 0; y < rect->h; ++y) {
            memcpy(dst + (size_t)y * rect->w,
                   duck_words + (size_t)(rect->y + y) * VRAM_W + rect->x,
                   (size_t)rect->w * sizeof(u16));
        }
        return;
    }
    Draw_FlushBuffer(); // flush primitives before operating with the VRAM

    const size_t pixels = (size_t)rect->w * rect->h;
    u8* rgba = malloc(pixels * 4);
    if (!rgba) {
        return;
    }
    if (DownloadVramRegionAsRGBA8888(
            rect->x, rect->y, rect->w, rect->h, rgba)) {
        ConvertRgba8888ToRgb5551(rgba, (u16*)p, pixels);
    }
    free(rgba);
}

int Psyz_GpuReadDialogueFont(unsigned page, unsigned clut,
                             unsigned short* texels, unsigned short* palette) {
    if (!texels || !palette || page > 65535 || (page & 0x180) || clut > 65535 ||
        !device || !vram_render || UseSoftwareBackend() || gpu_failed)
        return 0;
    int x = (page & 15) * 64, y = (page & 16) ? 256 : 0, cx = (clut % 64) * 16,
        cy = clut / 64;
    if (x + 64 > VRAM_W || y + 48 > VRAM_H || cx + 16 > VRAM_W || cy >= VRAM_H)
        return 0;
    u8 pixels[64 * 48 * 4], colors[16 * 4];
    Draw_FlushBuffer();
    if (Psyz_GpuExeque() < 0 || gpu_failed)
        return 0;
    if (!DownloadVramRegionAsRGBA8888(x, y, 64, 48, pixels) ||
        !DownloadVramRegionAsRGBA8888(cx, cy, 16, 1, colors))
        return 0;
    ConvertRgba8888ToRgb5551(pixels, texels, 64 * 48);
    ConvertRgba8888ToRgb5551(colors, palette, 16);
    return 1;
}

void Draw_MoveImage(PS1_RECT* rect, unsigned int x, unsigned int y) {
    if (UseSoftwareBackend()) {
        software_rasterizer.move_image(rect, x, y);
        return;
    }
    if (rect->x == x && rect->y == y) {
        return;
    }
    Draw_FlushBuffer(); // flush primitives before operating with the VRAM

    int src_x = CLAMP(rect->x, 0, VRAM_W - 1);
    int src_y = CLAMP(rect->y, 0, VRAM_H - 1);
    int src_w = CLAMP(rect->w, 0, VRAM_W - src_x);
    int src_h = CLAMP(rect->h, 0, VRAM_H - src_y);
    int dst_x = CLAMP((int)x, 0, VRAM_W - 1);
    int dst_y = CLAMP((int)y, 0, VRAM_H - 1);
    int copy_w = CLAMP(src_w, 0, VRAM_W - dst_x);
    int copy_h = CLAMP(src_h, 0, VRAM_H - dst_y);

    if (src_x != rect->x || src_y != rect->y || src_w != rect->w ||
        src_h != rect->h || dst_x != (int)x || dst_y != (int)y ||
        copy_w != src_w || copy_h != src_h) {
        WARNF("params out of bounds: src=(%d,%d,%d,%d)->(%d,%d,%d,%d) "
              "dst=(%d,%d)->(%d,%d)",
              rect->x, rect->y, rect->w, rect->h, src_x, src_y, src_w, src_h,
              (int)x, (int)y, dst_x, dst_y);
    }

    if (copy_w <= 0 || copy_h <= 0) {
        WARNF("nothing to copy");
        return;
    }

    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
        return;
    }
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    if (!RectsOverlap(src_x, src_y, dst_x, dst_y, copy_w, copy_h)) {
        const SDL_GPUTextureLocation src = {
            .texture = vram_render, .x = (Uint32)src_x, .y = (Uint32)src_y};
        const SDL_GPUTextureLocation bounce = {
            .texture = vram_sample, .x = (Uint32)src_x, .y = (Uint32)src_y};
        const SDL_GPUTextureLocation dst = {
            .texture = vram_render, .x = (Uint32)dst_x, .y = (Uint32)dst_y};
        SDL_CopyGPUTextureToTexture(
            copy, &src, &bounce, (Uint32)copy_w, (Uint32)copy_h, 1, false);
        SDL_CopyGPUTextureToTexture(
            copy, &bounce, &dst, (Uint32)copy_w, (Uint32)copy_h, 1, false);
    } else {
        // Slow-path, simulating real hardware behaviour
        // This behaviour is tested via move_image_overlap
        for (int row = 0; row < copy_h; row++) {
            const SDL_GPUTextureLocation src = {.texture = vram_render,
                                                .x = (Uint32)src_x,
                                                .y = (Uint32)(src_y + row)};
            const SDL_GPUTextureLocation dst = {.texture = vram_render,
                                                .x = (Uint32)dst_x,
                                                .y = (Uint32)(dst_y + row)};
            SDL_CopyGPUTextureToTexture(
                copy, &src, &dst, (Uint32)copy_w, 1, 1, false);
        }
    }
    SDL_EndGPUCopyPass(copy);
    MarkVramDirty((SDL_Rect){dst_x, dst_y, copy_w, copy_h});
    MarkVramDirty((SDL_Rect){src_x, src_y, copy_w, copy_h});
    SyncNativeVramToScaled(dst_x, dst_y, copy_w, copy_h);
}

void Draw_ResetBuffer(void) {
    dialogue_font_batch = -1;
    if (UseSoftwareBackend()) {
        software_rasterizer.reset_buffer();
        return;
    }
    n_vertices = 0;
    n_indices = 0;
    vertex_cur = vertex_buf;
    index_cur = index_buf;
    batch_has_texture = false;
}

typedef struct {
    int rx0, ry0, rx1, ry1;
    float x[3], y[3];
} SemiTri;

static SemiTri ComputeSemiTri(
    int tri_start, bool midpoint, unsigned target_index, unsigned target_scale,
    float sub_x, float sub_y, float grid_scale_x, float target_centre,
    float ws_squeeze) {
    SemiTri t;
    for (int k = 0; k < 3; ++k) {
        const Vertex* v =
            midpoint ? &interpolated_vertices[index_buf[tri_start + k]]
                     : &vertex_buf[index_buf[tri_start + k]];
        float bias =
            ((v->t & TPAGE_POLYGON) && target_scale == 1) ? 0.5f : 0.0f;
        bool use_pgxp =
            (midpoint || (target_index &&
                          (geometry_correction || effect_geometry_correction) &&
                          (v->t & TPAGE_POLYGON))) &&
            v->pgxp_pos[2] > 0.0f;
        float vx = (use_pgxp ? v->pgxp_pos[0] : (float)v->x) + sub_x;
        float vy = (use_pgxp ? v->pgxp_pos[1] : (float)v->y) + sub_y;
        float x = draw_offset.x + (vx + bias) * grid_scale_x;
        x = (target_centre + (x - target_centre) * ws_squeeze) * target_scale;
        float y = (draw_offset.y + vy + bias) * target_scale;
        t.x[k] = x;
        t.y[k] = y;
    }
    float min_x = SDL_min(t.x[0], SDL_min(t.x[1], t.x[2]));
    float max_x = SDL_max(t.x[0], SDL_max(t.x[1], t.x[2]));
    float min_y = SDL_min(t.y[0], SDL_min(t.y[1], t.y[2]));
    float max_y = SDL_max(t.y[0], SDL_max(t.y[1], t.y[2]));
    t.rx0 = (int)SDL_floorf(min_x);
    t.ry0 = (int)SDL_floorf(min_y);
    t.rx1 = (int)SDL_ceilf(max_x);
    t.ry1 = (int)SDL_ceilf(max_y);
    return t;
}

static bool SemiTrisDisjoint(const SemiTri* a, const SemiTri* b) {
    if (a->rx1 <= b->rx0 || b->rx1 <= a->rx0 || a->ry1 <= b->ry0 ||
        b->ry1 <= a->ry0) {
        return true;
    }
    int shared_a[2], shared_b[2], n_shared = 0;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            if (a->x[i] == b->x[j] && a->y[i] == b->y[j]) {
                if (n_shared < 2) {
                    shared_a[n_shared] = i;
                    shared_b[n_shared] = j;
                }
                n_shared++;
                break;
            }
        }
    }
    if (n_shared == 2) {
        int oa = 3 - shared_a[0] - shared_a[1];
        int ob = 3 - shared_b[0] - shared_b[1];
        float px = a->x[shared_a[0]], py = a->y[shared_a[0]];
        float dx = a->x[shared_a[1]] - px, dy = a->y[shared_a[1]] - py;
        float ca = dx * (a->y[oa] - py) - dy * (a->x[oa] - px);
        float cb = dx * (b->y[ob] - py) - dy * (b->x[ob] - px);
        if ((ca > 0.0f && cb < 0.0f) || (ca < 0.0f && cb > 0.0f)) {
            return true;
        }
    }
    const SemiTri* pairs[2][2] = {{a, b}, {b, a}};
    for (int p = 0; p < 2; ++p) {
        const SemiTri* t1 = pairs[p][0];
        const SemiTri* t2 = pairs[p][1];
        for (int i = 0; i < 3; ++i) {
            int j = (i + 1) % 3;
            int k = (i + 2) % 3;
            float px = t1->x[i], py = t1->y[i];
            float dx = t1->x[j] - px, dy = t1->y[j] - py;
            float c_in = dx * (t1->y[k] - py) - dy * (t1->x[k] - px);
            if (c_in == 0.0f)
                continue;
            if (c_in < 0.0f) {
                dx = -dx;
                dy = -dy;
            }
            float margin = -(SDL_fabsf(dx) + SDL_fabsf(dy));
            if (dx * (t2->y[0] - py) - dy * (t2->x[0] - px) <= margin &&
                dx * (t2->y[1] - py) - dy * (t2->x[1] - px) <= margin &&
                dx * (t2->y[2] - py) - dy * (t2->x[2] - px) <= margin) {
                return true;
            }
        }
    }
    return false;
}

static void MergeSemiCopyRect(
    SDL_Rect* copy_rects, int* num_rects, SDL_Rect r, unsigned target_scale) {
    bool merged = true;
    int64_t pad_area = (int64_t)1024 * target_scale * target_scale;
    while (merged) {
        merged = false;
        for (int i = 0; i < *num_rects; ++i) {
            int ux0 = SDL_min(r.x, copy_rects[i].x);
            int uy0 = SDL_min(r.y, copy_rects[i].y);
            int ux1 = SDL_max(r.x + r.w, copy_rects[i].x + copy_rects[i].w);
            int uy1 = SDL_max(r.y + r.h, copy_rects[i].y + copy_rects[i].h);
            bool overlaps = r.x < copy_rects[i].x + copy_rects[i].w &&
                            copy_rects[i].x < r.x + r.w &&
                            r.y < copy_rects[i].y + copy_rects[i].h &&
                            copy_rects[i].y < r.y + r.h;
            int64_t union_area = (int64_t)(ux1 - ux0) * (uy1 - uy0);
            int64_t sum_area =
                (int64_t)r.w * r.h +
                (int64_t)copy_rects[i].w * copy_rects[i].h + pad_area;
            if (overlaps || union_area <= sum_area) {
                r = (SDL_Rect){ux0, uy0, ux1 - ux0, uy1 - uy0};
                copy_rects[i] = copy_rects[--(*num_rects)];
                merged = true;
                break;
            }
        }
    }
    copy_rects[(*num_rects)++] = r;
}

void Draw_FlushBuffer(void) {
    if (UseSoftwareBackend()) {
        software_rasterizer.flush_buffer();
        return;
    }
    if (n_vertices == 0) {
        return;
    }
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd) {
#ifdef PE_PS5_GPU_NATIVE
        MovieLifecycleFlushFailed();
#endif
        Draw_ResetBuffer();
        return;
    }

    u8* map = SDL_MapGPUTransferBuffer(device, vtx_transfer, true);
    if (!map) {
        ERRORF("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
#ifdef PE_PS5_GPU_NATIVE
        MovieLifecycleFlushFailed();
#endif
        Draw_ResetBuffer();
        return;
    }
    const Uint32 vtx_size = (Uint32)(sizeof(Vertex) * n_vertices);
    const Uint32 idx_size = (Uint32)(sizeof(*index_buf) * n_indices);
    const Uint32 idx_offset = MAX_VERTEX_COUNT * sizeof(Vertex);
    memcpy(map, vertex_buf, vtx_size);
    memcpy(map + idx_offset, index_buf, idx_size);
    SDL_UnmapGPUTransferBuffer(device, vtx_transfer);

    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    const SDL_GPUTransferBufferLocation vtx_src = {
        .transfer_buffer = vtx_transfer};
    const SDL_GPUBufferRegion vtx_dst = {.buffer = vbuf, .size = vtx_size};
    SDL_UploadToGPUBuffer(copy, &vtx_src, &vtx_dst, true);
    const SDL_GPUTransferBufferLocation idx_src = {
        .transfer_buffer = vtx_transfer, .offset = idx_offset};
    const SDL_GPUBufferRegion idx_dst = {.buffer = ibuf, .size = idx_size};
    SDL_UploadToGPUBuffer(copy, &idx_src, &idx_dst, true);
    if (batch_has_texture && vram_dirty.w > 0 && vram_dirty.h > 0) {
        const SDL_GPUTextureLocation vram_src = {.texture = vram_render,
                                                 .x = (Uint32)vram_dirty.x,
                                                 .y = (Uint32)vram_dirty.y};
        const SDL_GPUTextureLocation vram_dst = {.texture = vram_sample,
                                                 .x = (Uint32)vram_dirty.x,
                                                 .y = (Uint32)vram_dirty.y};
        SDL_CopyGPUTextureToTexture(
            copy, &vram_src, &vram_dst, (Uint32)vram_dirty.w,
            (Uint32)vram_dirty.h, 1, false);
        ResetVramDirty();
    }
    if (batch_has_texture)
        ExtraTextureUpload(copy);
    SDL_EndGPUCopyPass(copy);

    /* Widescreen squeezes X around the display buffer's centre. A clip
     * narrower than the screen (a menu list) is squeezed with its contents;
     * the full-width one is kept, so what lies past the screen's edges stays.
     */
    const float wide_squeeze = WidescreenDraw() ? WS_SQUEEZE : 1.0f;
    const float wide_centre = WidescreenCentre();
    /* Widescreen: the room moves by its whole-pixel step (WidescreenFieldStep)
     * in the shown picture; native VRAM under a high-resolution one keeps
     * the game's own picture for read-backs. */
    const int field_picture =
        ws_field && WidescreenDraw() ? WidescreenDrawPicture() : -1;

    /* Native VRAM is independently rasterized: gameplay readback and texture
     * feedback must not depend on high-resolution sample positions. */
    for (unsigned target_index = 0;
         target_index < (scaled_vram_render ? 2u : 1u) +
                            (interpolation_enabled && interpolated_vram &&
                                     interpolated_scale == internal_res
                                 ? 1u
                                 : 0u);
         ++target_index) {
        bool midpoint = interpolation_enabled && interpolated_vram &&
                        target_index == (scaled_vram_render ? 2u : 1u);
        SDL_GPUTexture* render_target =
            midpoint ? interpolated_vram
                     : (target_index ? scaled_vram_render : vram_render);
        if (midpoint) {
            u8* mid_map = SDL_MapGPUTransferBuffer(device, vtx_transfer, true);
            if (!mid_map) {
                interp_pair_ready = false;
                interp_matches = 0;
                GpuFail("interpolation transfer map", false);
                Draw_ResetBuffer();
                return;
            }
            memcpy(mid_map, interpolated_vertices, vtx_size);
            SDL_UnmapGPUTransferBuffer(device, vtx_transfer);
            cmd = AcquireCmd();
            if (!cmd) {
                interp_pair_ready = false;
                interp_matches = 0;
                Draw_ResetBuffer();
                return;
            }
            SDL_GPUCopyPass* mid_copy = SDL_BeginGPUCopyPass(cmd);
            if (!mid_copy) {
                interp_pair_ready = false;
                interp_matches = 0;
                GpuFail("interpolation copy pass", false);
                Draw_ResetBuffer();
                return;
            }
            SDL_UploadToGPUBuffer(mid_copy, &vtx_src, &vtx_dst, true);
            SDL_EndGPUCopyPass(mid_copy);
        }
        /* The high-resolution picture owns framing. The independent native
         * target must retain original coordinates and clipping for StoreImage
         * and texture feedback, including when the view slides at a room edge.
         */
        const bool native_reference = scaled_vram_render && target_index == 0;
        const float ws_squeeze = native_reference ? 1.0f : wide_squeeze;
        const float target_centre =
            native_reference
                ? (float)display_area.x + (float)display_size.x * 0.5f
                : (midpoint && !ws_centred && WidescreenDrawPicture() >= 0
                       ? (float)display_area.x +
                             WidescreenPivot(
                                 ws_mid_shift[WidescreenDrawPicture()])
                       : wide_centre);
        SDL_Rect clip = scissor_rect;
        if (ws_squeeze < 1.0f && clip.w < display_size.x) {
            float x0 = wide_centre + ((float)clip.x - wide_centre) * ws_squeeze;
            float x1 = wide_centre +
                       ((float)(clip.x + clip.w) - wide_centre) * ws_squeeze;
            clip.x = (int)SDL_floorf(x0);
            clip.w = (int)SDL_ceilf(x1) - clip.x;
        }
        unsigned target_scale = target_index ? internal_res : 1;
        float sub_x = 0.0f, sub_y = 0.0f;
        if (target_index || !scaled_vram_render)
            WidescreenFieldStep(
                field_picture, (float)target_scale, &sub_x, &sub_y);
        if (midpoint && field_picture >= 0) {
            sub_x = ws_mid_qx[field_picture];
            sub_y = ws_mid_qy[field_picture];
        }
        SDL_GPUTexture* destination_sample =
            target_index && scaled_blend_sample
                ? scaled_blend_sample
                : blend_sample;
        enum { MAX_SEMI_BATCH_TRIS = 256 };
        SemiTri batch_tris[MAX_SEMI_BATCH_TRIS];
        SDL_Rect copy_rects[MAX_SEMI_BATCH_TRIS];
        const int clip_x0 = SDL_max(0, clip.x) * (int)target_scale;
        const int clip_y0 = SDL_max(0, clip.y) * (int)target_scale;
        const int clip_x1 =
            SDL_min(VRAM_W, clip.x + clip.w) * (int)target_scale;
        const int clip_y1 =
            SDL_min(VRAM_H, clip.y + clip.h) * (int)target_scale;
        const float grid_scale_x = GetDrawGridXScale();
        const u32 dither_origin = WidescreenDitherOrigin(
            sub_x * grid_scale_x * ws_squeeze, sub_y, target_scale);
        int start = 0;
        while (start < n_indices) {
            bool semi = vertex_buf[index_buf[start]].a != 0xFF;
            int end = start + 3;
            int num_batch_tris = 0;
            int num_copy_rects = 0;
            if (!semi) {
                while (end < n_indices && vertex_buf[index_buf[end]].a == 0xFF)
                    end += 3;
            } else {
                int p_start = start;
                while (p_start < n_indices &&
                       vertex_buf[index_buf[p_start]].a != 0xFF) {
                    int p_end = p_start + 3;
                    while (p_end < n_indices &&
                           vertex_buf[index_buf[p_end]].a == 0x81)
                        p_end += 3;
                    int prim_tris = (p_end - p_start) / 3;
                    if (p_start > start &&
                        (prim_tris > 2 ||
                         num_batch_tris + prim_tris > MAX_SEMI_BATCH_TRIS)) {
                        break;
                    }
                    SemiTri cand[2];
                    int px0 = clip_x1, py0 = clip_y1, px1 = clip_x0,
                        py1 = clip_y0;
                    bool overlap = false;
                    for (int t = 0; t < prim_tris; ++t) {
                        SemiTri st = ComputeSemiTri(
                            p_start + t * 3, midpoint, target_index,
                            target_scale, sub_x, sub_y, grid_scale_x,
                            target_centre, ws_squeeze);
                        px0 = SDL_min(px0, st.rx0 - 1);
                        py0 = SDL_min(py0, st.ry0 - 1);
                        px1 = SDL_max(px1, st.rx1 + 1);
                        py1 = SDL_max(py1, st.ry1 + 1);
                        if (p_start > start && prim_tris <= 2) {
                            for (int b = 0; b < num_batch_tris; ++b) {
                                if (!SemiTrisDisjoint(&st, &batch_tris[b])) {
                                    overlap = true;
                                    break;
                                }
                            }
                            if (overlap)
                                break;
                        }
                        if (t < 2)
                            cand[t] = st;
                    }
                    if (overlap)
                        break;
                    px0 = SDL_max(px0, clip_x0);
                    py0 = SDL_max(py0, clip_y0);
                    px1 = SDL_min(px1, clip_x1);
                    py1 = SDL_min(py1, clip_y1);
                    if (px1 > px0 && py1 > py0) {
                        for (int t = 0; t < prim_tris && t < 2 &&
                                        num_batch_tris < MAX_SEMI_BATCH_TRIS;
                             ++t) {
                            batch_tris[num_batch_tris++] = cand[t];
                        }
                        MergeSemiCopyRect(
                            copy_rects, &num_copy_rects,
                            (SDL_Rect){px0, py0, px1 - px0, py1 - py0},
                            target_scale);
                    }
                    end = p_end;
                    p_start = p_end;
                }
                if (num_copy_rects == 0) {
                    start = end;
                    continue;
                }
            }
            /* Three sampled textures, up to two draws (color and mask). Reserve
             * both heaps' worst-case sampler use before any destination copy.
             */
            cmd = ReserveDrawDescriptors(6);
            if (!cmd) {
                Draw_ResetBuffer();
                return;
            }
            if (semi) {
                SDL_GPUCopyPass* blend_copy = SDL_BeginGPUCopyPass(cmd);
                for (int i = 0; i < num_copy_rects; ++i) {
                    SDL_GPUTextureLocation from = {
                        .texture = render_target,
                        .x = (Uint32)copy_rects[i].x,
                        .y = (Uint32)copy_rects[i].y};
                    SDL_GPUTextureLocation to = from;
                    to.texture = destination_sample;
                    SDL_CopyGPUTextureToTexture(
                        blend_copy, &from, &to, (Uint32)copy_rects[i].w,
                        (Uint32)copy_rects[i].h, 1, false);
                }
                SDL_EndGPUCopyPass(blend_copy);
            }
            const SDL_GPUColorTargetInfo target = {
                .texture = render_target,
                .load_op = SDL_GPU_LOADOP_LOAD,
                .store_op = SDL_GPU_STOREOP_STORE,
            };
            SDL_GPURenderPass* pass =
                SDL_BeginGPURenderPass(cmd, &target, 1, NULL);
            {
                const float grid_scale_x = GetDrawGridXScale();
                const float render_scale = (float)target_scale;
                const SDL_GPUViewport grid_viewport = {
                    .x = (float)draw_offset.x * render_scale *
                         (1.0f - grid_scale_x),
                    .y = 0.0f,
                    .w = (float)VRAM_W * render_scale * grid_scale_x,
                    .h = (float)VRAM_H * render_scale,
                    .min_depth = 0.0f,
                    .max_depth = 1.0f,
                };
                SDL_SetGPUViewport(pass, &grid_viewport);
            }
            SDL_Rect scaled_scissor = {
                clip.x * (int)target_scale, clip.y * (int)target_scale,
                clip.w * (int)target_scale, clip.h * (int)target_scale};
            SDL_SetGPUScissor(pass, &scaled_scissor);
            const SDL_GPUBufferBinding vb = {.buffer = vbuf};
            SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
            const SDL_GPUBufferBinding ib = {.buffer = ibuf};
            SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_16BIT);
            const SDL_GPUTextureSamplerBinding sampler_binding[3] = {
                {.texture = vram_sample, .sampler = vram_sampler},
                {.texture = destination_sample, .sampler = vram_sampler},
                {.texture = dialogue_font_batch >= 0
                                ? native_fonts[dialogue_font_batch].texture
                            : (sprite_atlas_texture && sprite_atlas_sampler)
                                ? sprite_atlas_texture
                                : vram_sample,
                 .sampler = dialogue_font_batch >= 0
                                ? native_fonts[dialogue_font_batch].sampler
                            : (sprite_atlas_texture && sprite_atlas_sampler)
                                ? sprite_atlas_sampler
                                : vram_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, sampler_binding, 3);
            /* The viewport maps shader x to offset * (1 - grid) + x * grid;
             * the shader squeezes around the centre in its own space, so
             * VRAM x = centre + (offset + x * grid - centre) * squeeze. */
            const float grid_x = GetDrawGridXScale();
            const float offset_ubo[8] = {
                (float)draw_offset.x,
                (float)draw_offset.y,
                ((target_index != 0 &&
                  (geometry_correction || effect_geometry_correction))
                     ? 1.0f
                     : 0.0f) +
                    (midpoint ? 2.0f : 0.0f) +
                    (draw_grid_source_width != draw_grid_target_width ? 4.0f
                                                                      : 0.0f),
                target_scale > 1 ? 1.0f : 0.0f,
                ws_squeeze,
                (target_centre - (float)draw_offset.x * (1.0f - grid_x)) /
                    grid_x,
                sub_x,
                sub_y};
            SDL_PushGPUVertexUniformData(
                cmd, 0, offset_ubo, sizeof(offset_ubo));
            const u32 color_pass[4] = {
                semi ? 2u : 0u, target_scale,
                draw_grid_source_width == draw_grid_target_width,
                (target_index && model_filtering ? 1u : 0u) |
                    (target_index && sprite_filtering ? 4u : 0u) |
                    (dither_mode == PSYZ_DITHER_OFF ? 2u : 0u) | dither_origin};
            SDL_PushGPUFragmentUniformData(
                cmd, 0, color_pass, sizeof(color_pass));

            SDL_BindGPUGraphicsPipeline(
                pass, pipe_tri[semi ? BLEND_DIRECT : BLEND_ADD]);
            SDL_DrawGPUIndexedPrimitives(
                pass, (Uint32)(end - start), 1, (Uint32)start, 0, 0);
            /* Blend factors use source alpha as an operation selector. Write
             * the actual PS1 mask bit separately, without changing the color
             * result. */
            if (!semi) {
                const u32 mask_pass[4] = {
                    1, target_scale,
                    draw_grid_source_width == draw_grid_target_width,
                    (target_index && model_filtering ? 1u : 0u) |
                        (target_index && sprite_filtering ? 4u : 0u) |
                        (dither_mode == PSYZ_DITHER_OFF ? 2u : 0u) |
                        dither_origin};
                SDL_PushGPUFragmentUniformData(
                    cmd, 0, mask_pass, sizeof(mask_pass));
                SDL_BindGPUGraphicsPipeline(pass, pipe_tri[BLEND_MASK]);
                SDL_DrawGPUIndexedPrimitives(
                    pass, (Uint32)(end - start), 1, (Uint32)start, 0, 0);
            }
            SDL_EndGPURenderPass(pass);
            start = end;
        }
    }
    MarkVramDirty(scissor_rect);
#ifdef PE_PS5_GPU_NATIVE
    CommitDrawPresentation();
#endif
    Draw_ResetBuffer();
}

#if PE_NATIVE_STATE_CPU_COMPONENTS
#include "psyz/state_gpu.h"
static SDL_ThreadID pe_state_gpu_thread;
static int pe_state_gpu_owned;
int Psyz_StateGpuBegin(void) {
    if (pe_state_gpu_owned || UseSoftwareBackend() || gpu_failed || !device ||
        !vram_render || n_vertices || n_indices)
        return 0;
    /* Native64 OT submission copies commands into libgpu's CPU queue. Drain
     * it BEFORE fencing/reading VRAM, with direct vertices initially empty:
     * Psyz_GpuExeque resets that direct buffer before replaying copied words.
     * No old native command may survive a successful capture or restore. */
    if (Psyz_GpuExeque() < 0 || gpu_failed || n_vertices || n_indices)
        return 0;
    if (gpu_failed || n_vertices || !SubmitCmdAndWait() ||
        !SDL_WaitForGPUIdle(device))
        return 0;
    pe_state_gpu_thread = SDL_GetCurrentThreadID();
    pe_state_gpu_owned = 1;
    return 1;
}
static int pe_state_gpu_valid(void) {
    return pe_state_gpu_owned &&
           pe_state_gpu_thread == SDL_GetCurrentThreadID() && !gpu_failed &&
           device && vram_render;
}
int Psyz_StateGpuCapture(unsigned char* out, size_t bytes) {
    if (!out || bytes != PSYZ_STATE_NATIVE_VRAM_BYTES || !pe_state_gpu_valid())
        return 0;
    return DownloadVramRegionAsRGBA8888(0, 0, VRAM_W, VRAM_H, out) &&
           !gpu_failed;
}
int Psyz_StateGpuRestore(const unsigned char* in, size_t bytes) {
    if (!in || bytes != PSYZ_STATE_NATIVE_VRAM_BYTES || !pe_state_gpu_valid() ||
        n_vertices || n_indices)
        return 0;
    /* Ownership already drained/fenced in Begin. Invalidate eligibility even
     * if a subsequent transfer fails, so rollback cannot show old midpoint
     * pixels. */
    Psyz_GpuResetInterpolation();
    u8* map = SDL_MapGPUTransferBuffer(device, tex_upload_transfer, true);
    if (!map)
        return 0;
    memcpy(map, in, bytes);
    SDL_UnmapGPUTransferBuffer(device, tex_upload_transfer);
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    if (!cmd)
        return 0;
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy)
        return 0;
    const SDL_GPUTextureTransferInfo src = {
        .transfer_buffer = tex_upload_transfer,
        .pixels_per_row = VRAM_W,
        .rows_per_layer = VRAM_H};
    const SDL_GPUTextureRegion dst = {
        .texture = vram_render, .w = VRAM_W, .h = VRAM_H, .d = 1};
    SDL_UploadToGPUTexture(copy, &src, &dst, false);
    SDL_EndGPUCopyPass(copy);
    MarkVramDirty((SDL_Rect){0, 0, VRAM_W, VRAM_H});
    /* Rebuild derived high-resolution surface from native VRAM. Exact prior
     * high-res pixels are NOT restored. */
    SyncNativeVramToScaled(0, 0, VRAM_W, VRAM_H);
    if (!SubmitCmdAndWait() || !SDL_WaitForGPUIdle(device))
        return 0;
    /* Native bytes and derived high-res copy have completed above. Discard
     * ALL old geometry/pair-address history; actual model/background draw seams
     * lazily register the restored packet pairs before any midpoint can recur.
     * This does not free textures, release quarantine, reset simulation or
     * restore user interpolation preference. */
    Psyz_GpuClearInterpolationPackets();
    Psyz_StateInvalidatePgxp();
    return !gpu_failed;
}
void Psyz_StateGpuEnd(void) {
    if (pe_state_gpu_owned && pe_state_gpu_thread == SDL_GetCurrentThreadID()) {
        pe_state_gpu_owned = 0;
        pe_state_gpu_thread = 0;
    }
}
#endif

#if PE_NATIVE_STATE_CPU_COMPONENTS
/* Project-authored typed GPU environment. No device handles, raw structs or
 * preference mutation. */
static uint32_t StateGpuGet32(const unsigned char* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}
static void StateGpuPut32(unsigned char* p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++)
        p[i] = (unsigned char)(v >> (i * 8));
}
static uint64_t StateGpuAtlasIdentity(void) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < sprite_atlas_count; i++) {
        const SpriteAtlas* a = &sprite_atlases[i];
        uint64_t values[4] = {a->key, a->columns, a->rows, a->first_cell};
        for (unsigned j = 0; j < 4; j++)
            for (unsigned k = 0; k < 8; k++) {
                h ^= (values[j] >> (k * 8)) & 255;
                h *= 1099511628211ull;
            }
        /* Preserve legacy identities; queued mode7 vertices require the same
         * explicitly marked atlas when a typed GPU environment is restored. */
        if (a->static_hd_coverage) {
            h ^= 0x50454d3100000007ull;
            h *= 1099511628211ull;
        }
        if (a->selective_hd_coverage) {
            h ^= 0x50454d3200000007ull;
            h *= 1099511628211ull;
            for (unsigned cell = 0; cell < a->columns * a->rows; ++cell) {
                h ^= (sprite_atlas_cell_alpha[a->first_cell + cell] & 2) != 0;
                h *= 1099511628211ull;
            }
        }
    }
    return h;
}
static uint32_t StateGpuPreferences(void) {
    return (widescreen ? 1u : 0u) | ((unsigned)aspect_mode << 1) |
           (is_pal ? 16u : 0u) | (antialiasing ? 32u : 0u) |
           (model_filtering ? 64u : 0u) | (geometry_correction ? 128u : 0u) |
           (effect_geometry_correction ? 256u : 0u) |
           (dynamic_lighting ? 512u : 0u) |
           (sprite_atlases_enabled ? 1024u : 0u) | (internal_res << 16);
}
uint32_t Psyz_StateGpuControlBlockers(void) {
    uint32_t bits = 0;
    if (host_clock_pause_depth)
        bits |= 1u;
    if (SDL_GetAtomicInt(&quit_requested))
        bits |= 2u;
    if (SDL_GetAtomicInt(&app_in_background))
        bits |= 4u;
    if (UseSoftwareBackend())
        bits |= 8u;
    if (gpu_failed)
        bits |= 16u;
    if (!device || !vram_render)
        bits |= 32u;
    if (n_vertices || n_indices)
        bits |= 64u;
    if (display_rgb24)
        bits |= 128u;
    if (native_movie_active)
        bits |= 256u;
    if (ws_capture_active)
        bits |= 512u;
    if (next_sprite_atlas || next_sprite_extension)
        bits |= 1024u;
    if (internal_res !=
        AdjustInternalRes(set_internal_res * (set_antialiasing ? 2u : 1u)))
        bits |= 2048u;
    if (sprite_filtering != set_sprite_filtering)
        bits |= 4096u;
    if (antialiasing != set_antialiasing)
        bits |= 8192u;
    if (model_filtering != set_model_filtering)
        bits |= 16384u;
    if (geometry_correction != set_geometry_correction)
        bits |= 32768u;
    if (effect_geometry_correction != set_effect_geometry_correction)
        bits |= 65536u;
    if (!Psyz_GpuDialogueStateIdle())
        bits |= 131072u;
    return bits;
}
static int StateGpuControlSafe(void) {
    return Psyz_StateGpuControlBlockers() == 0;
}
extern int PeShadow_GetStyle(
    void); /* exact readonly optional shadow preference */
extern int Render_GetModelFillLighting(
    void); /* readonly game compatibility; never restored */
static int StateGpuControlWalk(
    const unsigned char* in, unsigned char* out, int apply) {
    size_t at = 32;
#define STATE_FIELD(value, kind)                                               \
    do {                                                                       \
        uint64_t v = 0;                                                        \
        if (out) {                                                             \
            if (kind == 5) {                                                   \
                uint32_t bits;                                                 \
                float fl = (float)(value);                                     \
                memcpy(&bits, &fl, 4);                                         \
                v = bits;                                                      \
            } else                                                             \
                v = (uint64_t)(value);                                         \
        } else                                                                 \
            v = StateGpuGet32(in + at);                                        \
        if (kind == 6) {                                                       \
            if (out) {                                                         \
                StateGpuPut32(out + at, (uint32_t)v);                          \
                StateGpuPut32(out + at + 4, (uint32_t)(v >> 32));              \
            } else {                                                           \
                v |= (uint64_t)StateGpuGet32(in + at + 4) << 32;               \
                if (apply)                                                     \
                    (value) = (__typeof__(value))v;                            \
            }                                                                  \
            at += 8;                                                           \
        } else {                                                               \
            if (kind == 7 && (!v || v > 1024))                                 \
                return 0;                                                      \
            if (kind == 8 && v > 1048576)                                      \
                return 0;                                                      \
            if (kind == 9 && v > 1)                                            \
                return 0;                                                      \
            if (kind == 1 && v > 1)                                            \
                return 0;                                                      \
            if (kind == 2 && v > 65535)                                        \
                return 0;                                                      \
            if (kind == 4 && (!v || v > 65536))                                \
                return 0;                                                      \
            if (kind == 0 && ((int32_t)v < -1048576 || (int32_t)v > 1048576))  \
                return 0;                                                      \
            if (kind == 5) {                                                   \
                uint32_t bits = (uint32_t)v;                                   \
                float fl;                                                      \
                memcpy(&fl, &bits, 4);                                         \
                if ((bits & 0x7f800000u) == 0x7f800000u || fl > 1048576.0f ||  \
                    fl < -1048576.0f)                                          \
                    return 0;                                                  \
                if (apply)                                                     \
                    (value) = (__typeof__(value))fl;                           \
            } else if (apply)                                                  \
                (value) = (__typeof__(value))v;                                \
            if (out)                                                           \
                StateGpuPut32(out + at, (uint32_t)v);                          \
            at += 4;                                                           \
        }                                                                      \
    } while (0)
    STATE_FIELD(display_area.x, 0);
    STATE_FIELD(display_area.y, 0);
    STATE_FIELD(display_size.x, 7);
    STATE_FIELD(display_size.y, 7);
    STATE_FIELD(cur_display_size.x, 0);
    STATE_FIELD(cur_display_size.y, 0);
    STATE_FIELD(draw_offset.x, 0);
    STATE_FIELD(draw_offset.y, 0);
    STATE_FIELD(draw_area_start.x, 0);
    STATE_FIELD(draw_area_start.y, 0);
    STATE_FIELD(draw_area_end.x, 0);
    STATE_FIELD(draw_area_end.y, 0);
    STATE_FIELD(scissor_rect.x, 0);
    STATE_FIELD(scissor_rect.y, 0);
    STATE_FIELD(scissor_rect.w, 8);
    STATE_FIELD(scissor_rect.h, 8);
    STATE_FIELD(disp_on, 1);
    STATE_FIELD(display_double_height, 1);
    STATE_FIELD(ws_centred, 1);
    STATE_FIELD(ws_field, 1);
    STATE_FIELD(set_disp_horiz, 0);
    STATE_FIELD(set_disp_vert, 0);
    STATE_FIELD(cur_disp_horiz, 0);
    STATE_FIELD(cur_disp_vert, 0);
    STATE_FIELD(s_dither, 0);
    STATE_FIELD(cur_tpage, 2);
    STATE_FIELD(cur_twin, 3);
    STATE_FIELD(draw_grid_source_width, 4);
    STATE_FIELD(draw_grid_target_width, 4);
    STATE_FIELD(ws_picture[0].y, 0);
    STATE_FIELD(ws_picture[0].left, 0);
    STATE_FIELD(ws_picture[0].right, 0);
    STATE_FIELD(ws_picture[0].shift, 0);
    STATE_FIELD(ws_picture[0].camera_x, 0);
    STATE_FIELD(ws_picture[0].field, 1);
    STATE_FIELD(ws_picture[0].ends_move, 1);
    STATE_FIELD(ws_picture[0].ex, 5);
    STATE_FIELD(ws_picture[0].ey, 5);
    STATE_FIELD(resolution_room[0].y, 0);
    STATE_FIELD(resolution_room[0].left, 0);
    STATE_FIELD(resolution_room[0].right, 0);
    STATE_FIELD(resolution_room[0].hd_available, 0);
    STATE_FIELD(resolution_room[0].hd_left, 0);
    STATE_FIELD(resolution_room[0].hd_right, 0);
    STATE_FIELD(resolution_room[0].status, 0);
    STATE_FIELD(resolution_room[0].tiles, 0);
    STATE_FIELD(resolution_room[0].group, 0);
    STATE_FIELD(resolution_room[0].cells, 0);
    STATE_FIELD(resolution_room[0].key, 6);
    STATE_FIELD(ws_picture[1].y, 0);
    STATE_FIELD(ws_picture[1].left, 0);
    STATE_FIELD(ws_picture[1].right, 0);
    STATE_FIELD(ws_picture[1].shift, 0);
    STATE_FIELD(ws_picture[1].camera_x, 0);
    STATE_FIELD(ws_picture[1].field, 1);
    STATE_FIELD(ws_picture[1].ends_move, 1);
    STATE_FIELD(ws_picture[1].ex, 5);
    STATE_FIELD(ws_picture[1].ey, 5);
    STATE_FIELD(resolution_room[1].y, 0);
    STATE_FIELD(resolution_room[1].left, 0);
    STATE_FIELD(resolution_room[1].right, 0);
    STATE_FIELD(resolution_room[1].hd_available, 0);
    STATE_FIELD(resolution_room[1].hd_left, 0);
    STATE_FIELD(resolution_room[1].hd_right, 0);
    STATE_FIELD(resolution_room[1].status, 0);
    STATE_FIELD(resolution_room[1].tiles, 0);
    STATE_FIELD(resolution_room[1].group, 0);
    STATE_FIELD(resolution_room[1].cells, 0);
    STATE_FIELD(resolution_room[1].key, 6);
    for (unsigned i = 0; i < 2; i++) {
        CommittedPresentation* f = &committed_presentation[i];
        __typeof__(ws_picture) pictures;
        __typeof__(resolution_room) rooms;
        memcpy(pictures, f->picture, sizeof pictures);
        memcpy(rooms, f->room, sizeof rooms);
        STATE_FIELD(f->valid, 1);
        STATE_FIELD(f->wide, 1);
        STATE_FIELD(f->pal, 1);
        STATE_FIELD(f->aspect, 9);
        STATE_FIELD(f->x, 0);
        STATE_FIELD(f->y, 0);
        STATE_FIELD(f->w, 0);
        STATE_FIELD(f->h, 0);
        STATE_FIELD(f->horiz, 0);
        STATE_FIELD(f->vert, 0);
        STATE_FIELD(f->serial, 6);
        for (unsigned j = 0; j < 2; j++) {
            STATE_FIELD(pictures[j].y, 0);
            STATE_FIELD(pictures[j].left, 0);
            STATE_FIELD(pictures[j].right, 0);
            STATE_FIELD(pictures[j].shift, 0);
            STATE_FIELD(pictures[j].field, 1);
            STATE_FIELD(pictures[j].ends_move, 1);
            STATE_FIELD(pictures[j].ex, 5);
            STATE_FIELD(pictures[j].ey, 5);
            STATE_FIELD(pictures[j].camera_x, 0);
            STATE_FIELD(rooms[j].y, 0);
            STATE_FIELD(rooms[j].left, 0);
            STATE_FIELD(rooms[j].right, 0);
            STATE_FIELD(rooms[j].hd_available, 0);
            STATE_FIELD(rooms[j].hd_left, 0);
            STATE_FIELD(rooms[j].hd_right, 0);
            STATE_FIELD(rooms[j].status, 0);
            STATE_FIELD(rooms[j].tiles, 0);
            STATE_FIELD(rooms[j].group, 0);
            STATE_FIELD(rooms[j].cells, 0);
            STATE_FIELD(rooms[j].key, 6);
        }
        if (apply) {
            memcpy(f->picture, pictures, sizeof pictures);
            memcpy(f->room, rooms, sizeof rooms);
        }
    }
    STATE_FIELD(committed_draw_serial, 6);
#undef STATE_FIELD
    /* Fixed readonly preference tail: compatibility only; never restore user
     * preferences. */
    if (at > 960)
        return 0;
    for (; at < 960; at++)
        if (in && in[at])
            return 0;
    const uint32_t preferences[] = {
        (uint32_t)sprite_filtering,
        (uint32_t)gameplay_fill,
        (uint32_t)movie_presentation,
        (uint32_t)movie_blur_requested,
        (uint32_t)movie_cleanup_requested,
        (uint32_t)fsr1_requested,
        (uint32_t)fsr1_sharpness,
        (uint32_t)Render_GetModelFillLighting(),
        (uint32_t)PeShadow_GetStyle(),
        (uint32_t)Psyz_GpuGetFrameInterpolationRequested(),
        (uint32_t)Psyz_GpuGetFrameInterpolation()};
    for (unsigned i = 0; i < sizeof preferences / sizeof preferences[0];
         i++, at += 4) {
        if (in && StateGpuGet32(in + at) != preferences[i])
            return 0;
        if (out)
            StateGpuPut32(out + at, preferences[i]);
    }
    for (; at < PSYZ_STATE_GPU_CONTROL_BYTES; at++)
        if (in && in[at])
            return 0;
    return 1;
}
int Psyz_StateGpuControlValidate(const unsigned char* in, size_t bytes) {
    if (!in || bytes != PSYZ_STATE_GPU_CONTROL_BYTES ||
        !StateGpuControlSafe() || memcmp(in, "PEGPUC05", 8) ||
        StateGpuGet32(in + 8) != StateGpuPreferences() ||
        StateGpuGet32(in + 12) != sprite_atlas_count ||
        StateGpuGet32(in + 16) != (uint32_t)StateGpuAtlasIdentity() ||
        StateGpuGet32(in + 20) != (uint32_t)(StateGpuAtlasIdentity() >> 32) ||
        StateGpuGet32(in + 24) != DuckStateFieldCells() ||
        StateGpuGet32(in + 28) != 0)
        return 0;
    return StateGpuControlWalk(in, 0, 0);
}
int Psyz_StateGpuControlCapture(unsigned char* out, size_t bytes) {
    if (!out || bytes != PSYZ_STATE_GPU_CONTROL_BYTES ||
        !pe_state_gpu_valid() || !StateGpuControlSafe())
        return 0;
    memset(out, 0, bytes);
    memcpy(out, "PEGPUC05", 8);
    StateGpuPut32(out + 8, StateGpuPreferences());
    StateGpuPut32(out + 12, sprite_atlas_count);
    uint64_t id = StateGpuAtlasIdentity();
    StateGpuPut32(out + 16, (uint32_t)id);
    StateGpuPut32(out + 20, (uint32_t)(id >> 32));
    StateGpuPut32(out + 24, DuckStateFieldCells());
    return StateGpuControlWalk(0, out, 0) &&
           Psyz_StateGpuControlValidate(out, bytes);
}
int Psyz_StateGpuControlRestore(const unsigned char* in, size_t bytes) {
    if (!pe_state_gpu_valid() || !Psyz_StateGpuControlValidate(in, bytes))
        return 0; /* Full preflight above precedes every metadata write. */
    return StateGpuControlWalk(in, 0, 1);
}
#endif

#if PE_NATIVE_STATE_CPU_COMPONENTS
_Static_assert(
    DUCK_STATE_BYTES == PSYZ_STATE_DUCK_BYTES, "Duck explicit payload bound");
int Psyz_StateDuckCapture(
    unsigned char* out, size_t n, const unsigned char* rgba, size_t bytes) {
    return pe_state_gpu_valid() && DuckStateCapture(out, n, rgba, bytes);
}
int Psyz_StateDuckValidate(const unsigned char* in, size_t n) {
    return DuckStateValidate(in, n);
}
int Psyz_StateDuckRestore(const unsigned char* in, size_t n,
                          const unsigned char* rgba, size_t bytes) {
    return pe_state_gpu_valid() && DuckStateRestore(in, n, rgba, bytes);
}
#endif

#if PE_NATIVE_STATE_CPU_COMPONENTS
int Psyz_StateDialogueReset(void) {
    if (!pe_state_gpu_valid() || !Psyz_GpuDialogueStateIdle())
        return 0;
    /* Old OT markers retain their native glyph links until normal retirement.
     * Reject their replacement selection until restored source is rebuilt. */
    for (unsigned i = 0; i < 2; i++)
        native_fonts[i].valid = 0;
    dialogue_next_glyph = dialogue_next_context = -1;
    dialogue_font_batch = -1;
    Psyz_GpuInvalidateDialogueFont();
    return !dialogue_watches[0].overflow && !dialogue_watches[1].overflow;
}
#endif

#ifdef PE_PS5_GPU_NATIVE
/* Read only actual upload-proven native source words. No optional pack index,
 * download, palette write, texture allocation or assumed opaque texel. */
int Psyz_GpuOriginalShadowSample(unsigned* out) {
    if (out)
        *out = 0;
    if (!out || gpu_failed || UseSoftwareBackend())
        return 0;
    unsigned at = 96u * 1024u + 704u + 31u / 2u;
    if (!duck_known[at])
        return 0;
    unsigned index = (duck_words[at] >> 8) & 255u,
             color = 456u * 1024u + 256u + index;
    if (!duck_known[color])
        return 0;
    unsigned word = duck_words[color];
    *out = word;
    unsigned r = word & 31u, g = (word >> 5) & 31u, b = (word >> 10) & 31u;
    return (word & 32768u) && r >= 8 && r == g && g == b;
}
#endif

#ifdef PE_PS5_GPU_NATIVE
/* Shared read-only admission, retaining each source family's exact ABR,
 * indexed-mode and footprint policy. No readback or pixel mutation. */
static int ParticleLuminousSource(
    unsigned page, unsigned clut, unsigned u, unsigned v, unsigned width,
    unsigned height, unsigned abr, unsigned limit, int allow8) {
    unsigned kind = (page >> 7) & 3;
    if (gpu_failed || UseSoftwareBackend() || ((page >> 5) & 3) != abr ||
        kind > (allow8 ? 1u : 0u) || !width || !height || width > limit ||
        height > limit || u > 255 || v > 255 || width > 256 - u ||
        height > 256 - v || clut > 65535)
        return 0;
    unsigned px = (page & 15) * 64, py = ((page >> 4) & 1) * 256,
             cx = (clut & 63) * 16, cy = clut >> 6, entries = kind ? 256 : 16,
             visible = 0;
    if (cx + entries > 1024 || cy >= 512)
        return 0;
    for (unsigned i = 0; i < entries; i++) {
        unsigned at = cy * 1024 + cx + i;
        if (!duck_known[at] || (duck_words[at] && !(duck_words[at] & 0x8000)))
            return 0;
    }
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++) {
            unsigned shift = kind ? 1 : 2, tx = px + ((u + x) >> shift),
                     ty = py + v + y;
            if (ty >= 512 || tx >= 1024)
                return 0;
            unsigned at = ty * 1024 + tx;
            if (!duck_known[at])
                return 0;
            unsigned index =
                (duck_words[at] >>
                 (((u + x) & ((1u << shift) - 1)) * (kind ? 8 : 4))) &
                (entries - 1);
            if (duck_words[cy * 1024 + cx + index])
                visible = 1;
        }
    return visible;
}
int Psyz_GpuParticleGlowSource(unsigned page, unsigned clut, unsigned u,
                               unsigned v, unsigned width, unsigned height) {
    return ParticleLuminousSource(page, clut, u, v, width, height, 3, 32, 0);
}
int Psyz_GpuCrossFlareSource(unsigned page, unsigned clut, unsigned u,
                             unsigned v, unsigned width, unsigned height) {
    return ParticleLuminousSource(page, clut, u, v, width, height, 1, 64, 1);
}
unsigned long long Psyz_GpuAuthoredFlareGeneration(void) {
    return !gpu_failed && !UseSoftwareBackend() && duck_generation != ~0ull
               ? duck_generation
               : 0;
}
/* Source-indexed additive tint only, weighted by the actual known texels.
 * Normalize hue, then caller preserves original packet RGB/fade intensity.
 * No GPU readback, palette edit, allocation or retained derived state. */
int Psyz_GpuAuthoredFlareTint(
    unsigned page, unsigned clut, unsigned u, unsigned v, unsigned width,
    unsigned height, unsigned out[3]) {
    if (!out ||
        !ParticleLuminousSource(page, clut, u, v, width, height, 1, 64, 1))
        return 0;
    unsigned kind = (page >> 7) & 3, shift = kind ? 1 : 2,
             entries = kind ? 256 : 16, px = (page & 15) * 64,
             py = ((page >> 4) & 1) * 256, cx = (clut & 63) * 16,
             cy = clut >> 6;
    uint64_t sum[3] = {0, 0, 0};
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++) {
            unsigned tx = px + ((u + x) >> shift), ty = py + v + y,
                     index =
                         (duck_words[ty * 1024 + tx] >>
                          (((u + x) & ((1u << shift) - 1)) * (kind ? 8 : 4))) &
                         (entries - 1),
                     color = duck_words[cy * 1024 + cx + index];
            if (!color)
                continue;
            sum[0] += color & 31;
            sum[1] += (color >> 5) & 31;
            sum[2] += (color >> 10) & 31;
        }
    uint64_t maximum = sum[0] > sum[1] ? sum[0] : sum[1];
    if (sum[2] > maximum)
        maximum = sum[2];
    if (!maximum)
        return 0;
    for (unsigned j = 0; j < 3; j++)
        out[j] = (unsigned)((sum[j] * 255u + maximum / 2) / maximum);
    return 1;
}

#endif
