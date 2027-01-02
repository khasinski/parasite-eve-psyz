#include <psyz.h>
#include <psyz/overlay.h>
#include <psyz/overlay_sdl3_gl.h>
#include <assert.h>
/* The experimental atlas path currently targets SDL_GPU only. */
int Psyz_GpuLoadSpriteAtlas(uint64_t key, const char* path) {
    (void)key;
    (void)path;
    return 0;
}
int Psyz_GpuLoadSpriteAtlasPixels(
    uint64_t key, const void* rgba, int width, int height, int pitch) {
    (void)key;
    (void)rgba;
    (void)width;
    (void)height;
    (void)pitch;
    return 0;
}
void Psyz_GpuSelectSpriteAtlas(uint64_t key, unsigned int cell) {
    (void)key;
    (void)cell;
}
void Psyz_GpuSelectSpriteAtlasTile(
    uint64_t key, unsigned int cell, unsigned int u0, unsigned int v0) {
    (void)key;
    (void)cell;
    (void)u0;
    (void)v0;
}
int Psyz_GpuSetPageHdWindows(const unsigned short* xys, int count) {
    (void)xys;
    (void)count;
    return 0;
}
int Psyz_GpuClearPageHd(unsigned int tpage) {
    (void)tpage;
    return 0;
}
int Psyz_GpuSetPageHdEx(
    unsigned int tpage, unsigned int clut_y0, unsigned int clut_y1,
    const void* rgba, const void* ref, int width, int height, int pitch,
    unsigned int flags) {
    (void)tpage;
    (void)clut_y0;
    (void)clut_y1;
    (void)rgba;
    (void)ref;
    (void)width;
    (void)height;
    (void)pitch;
    (void)flags;
    return 0;
}
int Psyz_GpuSetPageHd(
    unsigned int tpage, unsigned int clut_y0, unsigned int clut_y1,
    const void* rgba, const void* ref, int width, int height, int pitch) {
    return Psyz_GpuSetPageHdEx(tpage, clut_y0, clut_y1, rgba, ref, width,
                               height, pitch, 0);
}
int Psyz_GpuLoadUiSheet(const void* rgba, int width, int height) {
    (void)width;
    (void)height;
    return !rgba;
}
int Psyz_GpuHasUiSheet(void) { return 0; }
void Psyz_GpuSelectUiSheet(float x0, float y0, float x1, float y1) {
    (void)x0;
    (void)y0;
    (void)x1;
    (void)y1;
}
int Psyz_GpuGetSpriteAtlasesEnabled(void) { return 0; }
void Psyz_GpuSetSpriteAtlasesEnabled(int enabled) { (void)enabled; }
void Psyz_GpuResetSpriteAtlases(void) {}
const char* Psyz_VideoInitError(void) { return ""; }
int Psyz_VideoSetMovieFrame(int y, const char* path) {
    (void)y;
    (void)path;
    return 0;
}
int Psyz_VideoPrefetchMovieFrame(const char* path) {
    (void)path;
    return 0;
}
int Psyz_VideoSetRgb24Backdrop(
    const char* p, const unsigned char* r, int w, int h, int t, int b) {
    (void)p;
    (void)r;
    (void)w;
    (void)h;
    (void)t;
    (void)b;
    return 0;
}
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stddef.h>
#include <libetc.h>
#include "../internal.h"
#include <SDL3/SDL.h>
#if defined(__EMSCRIPTEN__)
#include <GLES3/gl3.h>
#elif defined(_MSC_VER) || defined(__MINGW32__) || defined(__APPLE__)
#include "glad/glad.h"
#else
#include <SDL3/SDL_opengl.h>
#include <GLES3/gl3.h>
#endif

#ifdef _MSC_VER
#define ALIGNAS(n) __declspec(align(n))
#else
#include <stdalign.h>
#define ALIGNAS(n) alignas(n)
#endif

#include "sdl3_common.h"

static bool hidden_gl_renderer;
#include "sdl3_draw.h"

// selected at runtime based on the active GL profile; the shader bodies are
// shared and must stay legal in both GLSL 330 core and GLSL ES 3.00 (the
// latter has no implicit int-to-float conversions)
static const char shader_prologue_core[] = {"#version 330 core\n"};
static const char shader_prologue_es[] = {
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "precision highp sampler2D;\n"
    "precision highp sampler2DArray;\n"};

static const char vertex_shader_body[] = {
    "layout(location = 0) in vec2 pos;\n"
    "layout(location = 1) in vec4 tex;\n"
    "layout(location = 2) in vec4 color;\n"
    "layout(location = 3) in vec4 twin;\n"
    "layout(location = 4) in vec2 polygonUV;\n"
    "layout(location = 6) in vec3 polygonRGB;\n"
    "layout(location = 7) in uvec4 gradientRG;\n"
    "layout(location = 8) in uvec2 gradientB;\n"
    "layout(location = 5) in uvec4 gradientUV;\n"
    "uniform bool nativeGrid;\n"
    "flat out uvec3 rgbOrigin;\n"
    "flat out uvec3 rgbDx;\n"
    "flat out uvec3 rgbDy;\n"
    "flat out uvec4 uvGradient;\n"
    "flat out ivec4 uvOrigin;\n"
    "uniform vec2 resolution;\n"
    "uniform vec2 drawOffset;\n"
    "out vec4 vertexColor;\n"
    "out vec2 rawUV;\n"
    "flat out uint tpage;\n"
    "flat out uint clut;\n"
    "flat out uint bank;\n"
    // Pre-computed pixel shader parameters
    "flat out uint textureMode;\n"  // 0=untextured, 1=16-bit, 2=indexed
    "flat out uint subPixelMask;\n" // Sub-pixel mask (8-bit:1, 4-bit:3)
    "flat out uint texelShift;\n"   // Right shift for texel X
    "flat out uint indexShift;\n"   // Shift for index extraction
    "flat out uint indexMask;\n"    // Mask for color index
    "flat out uint polygon;\n"
    "flat out uint dither;\n"     // 1 when this primitive dithers
    "flat out ivec2 pageBase;\n"  // texture page origin, in VRAM pixels
    "flat out uvec4 texWindow;\n" // GP0(E2h) as {and.xy, or.zw}
    "\n"
    "void main() {\n"
    "    polygon = uint(tex.w) & 0x2000u;\n"
    "    float bias = polygon != 0u && nativeGrid ? 0.5 : 0.0;\n"
    "    rgbOrigin = uvec3(ivec3(polygonRGB * 4096.0));\n"
    "    rgbDx = uvec3(gradientRG.xz, gradientB.x);\n"
    "    rgbDy = uvec3(gradientRG.yw, gradientB.y);\n"
    "    uvGradient = gradientUV;\n"
    "    uvOrigin = ivec4(ivec2(pos + drawOffset), ivec2(polygonUV * "
    "4096.0));\n"
    "    float x = ((bias + pos.x + drawOffset.x) / (1024.0 / 2.0)) - 1.0;\n"
    "    float y = ((bias + pos.y + drawOffset.y) / (512.0 / 2.0)) - 1.0;\n"
    "    gl_Position = vec4(x, y, 0.0, 1.0);\n"
    // gouraud colors
    "    vertexColor = color;\n"
    "    if (polygon != 0u) vertexColor.rgb = polygonRGB / 255.0;\n"
    // select the right texture coords based on the tpage
    "    clut = uint(tex.z) & 0x7FFFu;\n"
    "    uint texWord = uint(tex.w);\n"
    "    tpage = texWord & 0x1FFu;\n"
    "    bank = (texWord >> 9u) & 7u;\n"
    "    dither = (texWord & 0x4000u) != 0u ? 1u : 0u;\n"
    "    rawUV = polygon != 0u ? polygonUV - (nativeGrid ? 0.0 : 0.5) : "
    "tex.xy;\n"
    // Determine texture mode and pre-compute parameters
    "    subPixelMask = 0u;\n"
    "    texelShift = 0u;\n"
    "    indexShift = 0u;\n"
    "    indexMask = 0u;\n"
    "    if ((texWord & 0x8000u) != 0u) {\n"
    "        textureMode = 0u;\n" // untextured
    "    } else if ((tpage & 0x180u) >= 0x100u) {\n"
    "        textureMode = 1u;\n" // 16-bit direct
    "        vertexColor.rgb *= 2.0;\n"
    "    } else {\n"
    "        textureMode = 2u;\n" // indexed
    "        vertexColor.rgb *= 2.0;\n"
    "        if ((tpage & 0x80u) != 0u) {\n" // 8-bit indexed
    "            subPixelMask = 1u;\n"
    "            texelShift = 1u;\n"
    "            indexShift = 8u;\n"
    "            indexMask = 0xFFu;\n"
    "        } else {\n" // 4-bit indexed
    "            subPixelMask = 3u;\n"
    "            texelShift = 2u;\n"
    "            indexShift = 4u;\n"
    "            indexMask = 0xFu;\n"
    "        }\n"
    "    }\n"
    "    pageBase = ivec2(int((tpage % 32u) % 16u) * 64,\n"
    "                     int((tpage % 32u) / 16u) * 256);\n"
    "    texWindow = uvec4(twin);\n"
    "}\n"};

static const char fragment_shader_body[] = {
    "in vec4 vertexColor;\n"
    "in vec2 rawUV;\n"
    "out vec4 FragColor;\n"
    "flat in uint clut;\n"
    "flat in uint tpage;\n"
    "flat in uint bank;\n"
    "flat in uint textureMode;\n"
    "flat in uint subPixelMask;\n"
    "flat in uint texelShift;\n"
    "flat in uint indexShift;\n"
    "flat in uint indexMask;\n"
    "flat in uint dither;\n"
    "flat in ivec2 pageBase;\n"
    "flat in uvec4 texWindow;\n"
    "uniform sampler2D texVram;\n"
    "uniform sampler2DArray texExtra;\n"
    "flat in uvec3 rgbOrigin;\n"
    "flat in uvec3 rgbDx;\n"
    "flat in uvec3 rgbDy;\n"
    "flat in uvec4 uvGradient;\n"
    "flat in ivec4 uvOrigin;\n"
    "flat in uint polygon;\n"
    "uniform bool nativeGrid;\n"
    "uniform sampler2D background;\n"
    "uniform ivec2 backgroundOrigin;\n"
    "uniform bool fullColor;\n"
    "\n"
    "uvec2 resolveTexel() {\n"
    "    vec2 uv = rawUV - 0.5 * (dFdx(rawUV) + dFdy(rawUV)) + 1.0 / 512.0;\n"
    "    if (polygon != 0u) {\n"
    /* scaled: as polygonTexelBias in shaders/psx.frag.glsl */
    "        uv = rawUV + 1.0 / 256.0;\n"
    "        if (nativeGrid) {\n"
    "            uvec2 d = uvec2(ivec2(gl_FragCoord.xy) - uvOrigin.xy);\n"
    "            uvec2 q = uvec2(uvOrigin.zw) + uvGradient.xz * d.x + "
    "uvGradient.yw * d.y;\n"
    "            uv = vec2(ivec2(q) >> 12);\n"
    "        }\n"
    "    }\n"
    "    uvec2 texel = uvec2(clamp(floor(uv), vec2(0.0), vec2(255.0)));\n"
    "    return (texel & texWindow.xy) | texWindow.zw;\n"
    "}\n"
    "\n"
    "uint rgb5551ToU16(vec4 c) {\n"
    "    uint r = uint(c.r * 31.0 + 0.5);\n"
    "    uint g = uint(c.g * 31.0 + 0.5);\n"
    "    uint b = uint(c.b * 31.0 + 0.5);\n"
    "    uint a = uint(c.a + 0.5);\n"
    "    return r | (g << 5u) | (b << 10u) | (a << 15u);\n"
    "}\n"
    "const mat4 ditherMatrix = mat4("
    "    -4.0, +0.0, -3.0, +1.0,"
    "    +2.0, -2.0, +3.0, -1.0,"
    "    -3.0, +1.0, -4.0, +0.0,"
    "    +3.0, -1.0, +2.0, -2.0);\n"
    "vec3 applyDither(vec3 c) {\n"
    "    if (fullColor) return clamp(c, 0.0, 1.0);\n"
    "    if (dither == 0u) return clamp(floor(c * 255.0 / 8.0), 0.0, 31.0) / "
    "31.0;\n"
    "    int dx = int(gl_FragCoord.x) & 3;\n"
    "    int dy = int(gl_FragCoord.y) & 3;\n"
    "    float off = ditherMatrix[dy][dx];\n"
    "    vec3 c8 = c * 255.0 + off;\n"
    "    vec3 c5 = clamp(floor(c8 / 8.0), 0.0, 31.0);\n"
    "    return c5 / 31.0;\n"
    "}\n"
    "\n"
    "vec4 fetchVram(ivec2 pos) {\n"
    "    if (bank != 0u)\n"
    "        return texelFetch(texExtra, ivec3(pos, int(bank) - 1), 0);\n"
    "    return texelFetch(texVram, pos, 0);\n"
    "}\n"
    "\n"
    "void main() {\n"
    "    vec4 texColor;\n"
    "    if (textureMode == 0u) {\n" // untextured
    "        texColor = vec4(1, 1, 1, 2);\n"
    "    } else if (textureMode == 1u) {\n" // 16-bit bitmap
    "        texColor = fetchVram(pageBase + ivec2(resolveTexel()));\n"
    "    } else {\n" // indexed
    "        ivec2 texel = ivec2(resolveTexel());\n"
    "        uint subPixel = uint(texel.x) & subPixelMask;\n"
    "        ivec2 texelPos =\n"
    "            pageBase + ivec2(texel.x >> texelShift, texel.y);\n"
    "        uint word16 = rgb5551ToU16(fetchVram(texelPos));\n"
    "        uint colorIdx = (word16 >> (subPixel * indexShift)) & indexMask;\n"
    "        ivec2 clutBase = ivec2((clut % 64u) * 16u, clut / 64u);\n"
    "        texColor = fetchVram(clutBase + ivec2(colorIdx, 0));\n"
    "    }\n"
    // check for full transparency
    "    if (texColor == vec4(0, 0, 0, 0)) {\n"
    "        discard;\n"
    "    }\n"
    // check for setSemiTrans(p, 1)
    "    bool isSemiTrans = vertexColor.a < 0.75;"
    // when a color has the 0x8000 bit left then it has the semitrans flag on
    "    bool colorSemiTrans = texColor.a > 0.0;"
    // PS1-accurate texture-color modulation: (tex5 * col8) >> 7
    "    vec3 color8 = vertexColor.rgb * (textureMode == 0u ? 255.0 : 127.5);\n"
    "    float bias = polygon == 0u ? 0.5 : 0.0;\n"
    "    if (polygon != 0u && nativeGrid) {\n"
    "        uvec2 delta = uvec2(ivec2(gl_FragCoord.xy) - uvOrigin.xy);\n"
    "        color8 = vec3(ivec3(rgbOrigin + rgbDx * delta.x + rgbDy * "
    "delta.y)) / 4096.0;\n"
    "        bias = 1.0 / 8192.0;\n"
    "    }\n"
    "    vec3 modColor;\n"
    "    if (textureMode == 0u) {\n"
    // untextured: PS1 uses color directly, no modulation
    "        modColor = (color8 + (polygon != 0u ? bias : 0.0)) / 255.0;\n"
    "    } else {\n"
    "        vec3 tex5 = floor(texColor.rgb * 31.0 + 0.5);\n"
    "        vec3 col8 = min(floor(color8 + bias), "
    "vec3(255.0));\n"
    "        vec3 prod8 = min(tex5 * col8 / 16.0, vec3(255.0));\n"
    "        modColor = dither != 0u ? prod8 / 255.0\n"
    "                                : floor(prod8 / 8.0) / 31.0;\n"
    "    }\n"
    "    if (fullColor && textureMode != 0u) modColor = texColor.rgb * "
    "vertexColor.rgb;\n"
    "    modColor = applyDither(modColor);\n"
    "    if (isSemiTrans && colorSemiTrans) {\n"
    "        vec3 dst = texelFetch(background, ivec2(gl_FragCoord.xy) - "
    "backgroundOrigin, 0).rgb;\n"
    "        uint mode = (tpage >> 5u) & 3u;\n"
    "        if (fullColor) {\n"
    "            if (mode == 0u) modColor = (dst + modColor) * 0.5;\n"
    "            else if (mode == 1u) modColor = dst + modColor;\n"
    "            else if (mode == 2u) modColor = dst - modColor;\n"
    "            else modColor = dst + modColor * 0.25;\n"
    "        } else {\n"
    "            ivec3 b = ivec3(floor(dst * 31.0 + 0.5));\n"
    "            ivec3 f = ivec3(floor(modColor * 31.0 + 0.5));\n"
    "            if (mode == 0u) f = (b + f) >> 1;\n"
    "            else if (mode == 1u) f = b + f;\n"
    "            else if (mode == 2u) f = b - f;\n"
    "            else f = b + (f >> 2);\n"
    "            modColor = vec3(clamp(f, ivec3(0), ivec3(31))) / 31.0;\n"
    "        }\n"
    "    }\n"
    "    FragColor = vec4(modColor, textureMode == 0u ? 0.0 : texColor.a);\n"
    "}\n"};

typedef struct {
    GLint x, y, w, h;
} GLrecti;
typedef struct {
    GLint x, y;
} GLposi; // this is custom

static int glVer_required_major = 3;
static int glVer_required_minor = 3;
static bool use_gles = false;

static SDL_GLContext glContext = NULL;
static int glVer_major = 0;
static int glVer_minor = 0;
static GLuint shader_program = 0;
static GLint uniform_resolution = 0;
static GLint uniform_tex_vram = 0;
static GLint uniform_draw_offset = 0;
static GLint uniform_full_color = -1, uniform_native_grid = -1;
static GLuint vram_texture;
static GLuint rgb24_texture, rgb24_fbo;
static bool display_rgb24;
static bool display_double_height;
static GLuint vram_fbo = 0;
static GLuint blend_texture;
static int blend_width, blend_height;
static GLint uniform_background_origin;
static GLuint scratch_texture = 0;
static GLuint scratch_fbo = 0;
static GLuint scaled_vram_texture = 0;
static GLuint scaled_vram_fbo = 0; // it's vram_fbo * internal_res
enum { PSYZ_EXTRA_BANKS = 7 };
static u16* extra_texture_pixels[PSYZ_EXTRA_BANKS + 1];
static struct {
    int first, last;
} extra_texture_dirty[PSYZ_EXTRA_BANKS + 1];
static GLuint extra_texture = 0;
static bool extra_texture_allocated = false;
static unsigned int VAO = (unsigned int)-1, VBO = (unsigned int)-1,
                    EBO = (unsigned int)-1;
static unsigned internal_res = 1;
static unsigned set_internal_res = 1;
static GLposi display_area = {0, 0};
static GLposi display_size = {256, 240};
static GLposi cur_display_size = {-1, -1};
static GLposi draw_offset = {0, 0};
static GLposi draw_area_start = {0, 0};
static GLposi draw_area_end = {0x10000, 0x10000};

static bool CreateScaledVramFbo(int n);

static bool HasSeparateDrawTarget(void) { return scaled_vram_fbo != 0; }

static void ExtraTextureReloadAll(void) {
    for (int bank = 1; bank <= PSYZ_EXTRA_BANKS; ++bank) {
        extra_texture_dirty[bank].first = 0;
        extra_texture_dirty[bank].last =
            extra_texture_pixels[bank] ? VRAM_H : 0;
    }
}

static u16 ExtraTextureBits(u16 tpage) {
    const u16 bits = tpage & PSYZ_TPAGE_BANK_MASK;
    return extra_texture_pixels[bits >> 9] ? bits : 0;
}

static void ExtraTextureUpload(void) {
    if (!extra_texture)
        return;
    bool any_dirty = false;
    for (int bank = 1; bank <= PSYZ_EXTRA_BANKS; ++bank) {
        if (extra_texture_pixels[bank] &&
            extra_texture_dirty[bank].last > extra_texture_dirty[bank].first) {
            any_dirty = true;
            break;
        }
    }
    if (!any_dirty)
        return;
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, extra_texture);
    if (!extra_texture_allocated) {
        while (glGetError() != GL_NO_ERROR) {
        }
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, VRAM_W, VRAM_H,
                     PSYZ_EXTRA_BANKS, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            ERRORF("extra texture array allocation failed: 0x%X", err);
            glActiveTexture(GL_TEXTURE0);
            return;
        }
        extra_texture_allocated = true;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    for (int bank = 1; bank <= PSYZ_EXTRA_BANKS; ++bank) {
        const int first = extra_texture_dirty[bank].first;
        const int rows = extra_texture_dirty[bank].last - first;
        if (rows <= 0 || !extra_texture_pixels[bank])
            continue;
        const size_t pixels = (size_t)rows * VRAM_W;
        u8* buf = GetVramConvertBuffer(pixels * 4);
        if (!buf) {
            glActiveTexture(GL_TEXTURE0);
            return;
        }
        ConvertRgb5551ToRgba8888(
            extra_texture_pixels[bank] + (size_t)first * VRAM_W, buf, pixels);
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, first, bank - 1, VRAM_W,
                        rows, 1, GL_RGBA, GL_UNSIGNED_BYTE, buf);
        extra_texture_dirty[bank].first = extra_texture_dirty[bank].last = 0;
    }
    glActiveTexture(GL_TEXTURE0);
}

int Psyz_GpuGetExtraTextureBankCount(void) { return PSYZ_EXTRA_BANKS; }

int Psyz_GpuLoadExtraTexture(
    int bank, int x, int y, int w, int h, const unsigned short* pixels) {
    if (bank < 1 || bank > PSYZ_EXTRA_BANKS || !pixels || x < 0 || y < 0 ||
        w <= 0 || h <= 0 || x > VRAM_W - w || y > VRAM_H - h)
        return -1;
    Psyz_GpuFlushQueued();
    if (!extra_texture_pixels[bank]) {
        extra_texture_pixels[bank] = calloc(VRAM_W * VRAM_H, sizeof(u16));
        if (!extra_texture_pixels[bank])
            return -1;
        extra_texture_dirty[bank].first = 0;
        extra_texture_dirty[bank].last = VRAM_H;
    }
    for (int row = 0; row < h; ++row)
        memcpy(extra_texture_pixels[bank] + (size_t)(y + row) * VRAM_W + x,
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
    free(extra_texture_pixels[bank]);
    extra_texture_pixels[bank] = NULL;
    extra_texture_dirty[bank].first = extra_texture_dirty[bank].last = 0;
    return 0;
}

/* HD pictures need the SDL_GPU renderer. */
int Psyz_GpuSetExtraTextureHd(
    int bank, int x, int y, int w, int h, unsigned int clut, const void* rgba,
    int width, int height, int pitch) {
    (void)bank, (void)x, (void)y, (void)w, (void)h, (void)clut, (void)rgba;
    (void)width, (void)height, (void)pitch;
    return 0;
}
int Psyz_GpuHasExtraTextureHd(int id) { return (void)id, 0; }
void Psyz_GpuReleaseExtraTextureHd(int id) { (void)id; }

static GLuint Init_CompileShader(const char* source, GLenum kind) {
    const char* sources[2] = {
        use_gles ? shader_prologue_es : shader_prologue_core, source};
    GLuint shader = glCreateShader(kind);
    glShaderSource(shader, 2, sources, NULL);
    glCompileShader(shader);

    int success;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char compilerLog[512];
        glGetShaderInfoLog(shader, 512, NULL, compilerLog);
        switch (kind) {
        case GL_VERTEX_SHADER:
            ERRORF("vertex shader compilation failed:\n%s", compilerLog);
            break;
        case GL_FRAGMENT_SHADER:
            ERRORF("fragment shader compilation failed:\n%s", compilerLog);
            break;
        default:
            ERRORF("shader compilation failed:\n%s", compilerLog);
        }
    }
    return shader;
}

static GLuint Init_SetupShader() {
    GLuint vertShader =
        Init_CompileShader(vertex_shader_body, GL_VERTEX_SHADER);
    GLuint fragShader =
        Init_CompileShader(fragment_shader_body, GL_FRAGMENT_SHADER);
    GLuint program = glCreateProgram();
    glAttachShader(program, vertShader);
    glAttachShader(program, fragShader);
    glLinkProgram(program);

    int success = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    if (!success) {
        char compilerLog[512];
        glGetShaderInfoLog(program, 512, NULL, compilerLog);
        ERRORF("shader linking failed:\n%s", compilerLog);
    }
    glDeleteShader(vertShader);
    glDeleteShader(fragShader);
    return program;
}

static PsyzOverlayInitCB_SDL3GL overlay_init_cb;
PsyzOverlayInitCB_SDL3GL Psyz_OverlayInit_SDL3GL(PsyzOverlayInitCB_SDL3GL cb) {
    const PsyzOverlayInitCB_SDL3GL prev = overlay_init_cb;
    overlay_init_cb = cb;
    return prev;
}

static void ResolveGlProfile(void) {
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    bool es = true;
#elif defined(_WIN32)
    bool es = false;
#elif defined(__APPLE__)
    bool es = false;
#else
    bool es = false;
    const char* env = SDL_getenv("PSYZ_VIDEO_GLES");
    if (env) {
        if (!SDL_strcasecmp(env, "1")) {
            es = true;
        }
    }
#endif
    use_gles = es;
    glVer_required_major = 3;
    glVer_required_minor = use_gles ? 0 : 3;
}

bool InitPlatform() {
    if (is_platform_initialized) {
        return is_platform_init_successful;
    }
    // avoid re-initializing it continuously on failures
    is_platform_initialized = true;
    const char* headless = SDL_getenv("PSYZ_HEADLESS");
    hidden_gl_renderer = headless && strcmp(headless, "gpu") == 0;

#if defined(__EMSCRIPTEN__)
    // avoid yielding twice per frame
    SDL_SetHint(SDL_HINT_EMSCRIPTEN_ASYNCIFY, "0");
#endif

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        ERRORF("SDL_Init: %s", SDL_GetError());
        return false;
    }

    ResolveGlProfile();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, glVer_required_major);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, glVer_required_minor);
    if (use_gles) {
        SDL_GL_SetAttribute(
            SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    } else {
        SDL_GL_SetAttribute(
            SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    }
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 0);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);
    sdl3_window = SDL_CreateWindow(
        window_title, DEFAULT_FRONT_W, DEFAULT_FRONT_H,
        SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE |
            SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!sdl3_window) {
        ERRORF("SDL_CreateWindow: %s", SDL_GetError());
        return false;
    }

    glContext = SDL_GL_CreateContext(sdl3_window);
    if (!glContext) {
        ERRORF("opengl init failed: %s", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(sdl3_window, glContext);

#if defined(_WIN32) || defined(__APPLE__)
    if (!gladLoadGL()) {
        ERRORF("gladLoadGL failed");
        return false;
    }
#endif

    const char* glStrVersion = (const char*)glGetString(GL_VERSION);
    const char* glStrVersionNum = glStrVersion;
    while (*glStrVersionNum &&
           (*glStrVersionNum < '0' || *glStrVersionNum > '9')) {
        glStrVersionNum++;
    }
#ifdef _MSC_VER
    sscanf_s(glStrVersionNum, "%d.%d", &glVer_major, &glVer_minor);
#else
    sscanf(glStrVersionNum, "%d.%d", &glVer_major, &glVer_minor);
#endif
    const char* profile_name = use_gles ? "opengl es" : "opengl";
    if (glVer_major < glVer_required_major ||
        (glVer_major == glVer_required_major &&
         glVer_minor < glVer_required_minor)) {
        ERRORF("%s %d.%d not supported (%d.%d or above is required)",
               profile_name, glVer_major, glVer_minor, glVer_required_major,
               glVer_required_minor);
        return false;
    }

    INFOF("%s %d.%d initialized", profile_name, glVer_major, glVer_minor);
    INFOF("renderer: %s", (const char*)glGetString(GL_RENDERER));
    shader_program = Init_SetupShader();
    if (!shader_program) {
        ERRORF("failed to compile shaders: %s", SDL_GetError());
        return false;
    }
    glUseProgram(shader_program);
    uniform_resolution = glGetUniformLocation(shader_program, "resolution");
    uniform_tex_vram = glGetUniformLocation(shader_program, "texVram");
    uniform_draw_offset = glGetUniformLocation(shader_program, "drawOffset");
    glUniform1i(glGetUniformLocation(shader_program, "background"), 1);
    glUniform1i(glGetUniformLocation(shader_program, "texExtra"), 2);
    uniform_background_origin =
        glGetUniformLocation(shader_program, "backgroundOrigin");
    uniform_native_grid = glGetUniformLocation(shader_program, "nativeGrid");
    uniform_full_color = glGetUniformLocation(shader_program, "fullColor");

    glUniform1i(uniform_tex_vram, 0);
    glUniform2f(uniform_draw_offset, 0, 0);
    glGenTextures(1, &extra_texture);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, extra_texture);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    {
        const u8 zero[4] = {0, 0, 0, 0};
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 1, 1, 1, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, zero);
    }
    extra_texture_allocated = false;
    ExtraTextureReloadAll();

    glGenTextures(1, &vram_texture);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, vram_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_BLEND);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, VRAM_W, VRAM_H, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);

    glGenFramebuffers(1, &vram_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, vram_fbo);
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, vram_texture, 0);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        ERRORF("VRAM FBO creation failed");
        return false;
    }

#if defined(__EMSCRIPTEN__)
    // webgl won't let us read a texture we are drawing to. keep a separate
    // target
    if (!CreateScaledVramFbo(1)) {
        return false;
    }
#endif

    glBindFramebuffer(
        GL_FRAMEBUFFER, HasSeparateDrawTarget() ? scaled_vram_fbo : vram_fbo);
    glViewport(0, 0, VRAM_W, VRAM_H);

    cur_tpage = 0;
    if (hidden_gl_renderer)
        vsync_mode = PSYZ_VSYNC_LIMITLESS;
    Sdl3Common_TimingInit();

    is_platform_init_successful = true;
    if (overlay_init_cb) {
        overlay_init_cb(sdl3_window, glContext);
    }
    return true;
}

static bool PlatformBackend_SetDriverVsync(bool enable) {
    return SDL_GL_SetSwapInterval(enable ? 1 : 0) && enable;
}

static void UpdateScissor(void);

static GLuint GetDrawFbo(void) {
    return HasSeparateDrawTarget() ? scaled_vram_fbo : vram_fbo;
}

static void BindDrawFbo(void) {
    glBindFramebuffer(GL_FRAMEBUFFER, GetDrawFbo());
    glViewport(0, 0, VRAM_W * internal_res, VRAM_H * internal_res);
}

// mirror a native VRAM region into the scaled draw target
static void SyncNativeVramToScaled(int x, int y, int w, int h) {
    if (!HasSeparateDrawTarget() || w <= 0 || h <= 0) {
        return;
    }
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, vram_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scaled_vram_fbo);
    glBlitFramebuffer(x, y, x + w, y + h, x * internal_res, y * internal_res,
                      (x + w) * internal_res, (y + h) * internal_res,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, scaled_vram_fbo);
    glEnable(GL_SCISSOR_TEST);
}

static bool CreateScaledVramFbo(int n) {
    if (scaled_vram_texture) {
        glDeleteTextures(1, &scaled_vram_texture);
        scaled_vram_texture = 0;
    }
    if (scaled_vram_fbo) {
        glDeleteFramebuffers(1, &scaled_vram_fbo);
        scaled_vram_fbo = 0;
    }
    glGenTextures(1, &scaled_vram_texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, scaled_vram_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, VRAM_W * n, VRAM_H * n, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &scaled_vram_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, scaled_vram_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           scaled_vram_texture, 0);
    bool ok =
        glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindTexture(GL_TEXTURE_2D, vram_texture);
    if (!ok) {
        ERRORF("scaled VRAM FBO creation failed (%dx)", n);
        glDeleteTextures(1, &scaled_vram_texture);
        scaled_vram_texture = 0;
        glDeleteFramebuffers(1, &scaled_vram_fbo);
        scaled_vram_fbo = 0;
    }
    return ok;
}

// ensure scaled VRAM does not exceed max allowed texture size
static unsigned AdjustInternalRes(unsigned scale) {
    unsigned n = scale;
    GLint vram_size = VRAM_W > VRAM_H ? VRAM_W : VRAM_H;
    GLint max_tex_size = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex_size);
    while (n > 1 && (GLint)(vram_size * n) > max_tex_size) {
        n--;
    }
    if (n != scale) {
        WARNF("internal resolution %dx exceeds GL_MAX_TEXTURE_SIZE=%d, "
              "fallback to internal resolution %dx",
              scale, max_tex_size, n);
    }
    return n;
}

static void ApplyPendingInternalRes(void) {
    if (set_internal_res == internal_res) {
        return;
    }
    if (!sdl3_window || !is_platform_init_successful) {
        return;
    }
    unsigned n = AdjustInternalRes(set_internal_res);
    if (n == internal_res) {
        return;
    }
    Draw_FlushBuffer(); // render pending prims with the old multiplier
    bool need_separate_target = n > 1;
#if defined(__EMSCRIPTEN__)
    need_separate_target = true;
#endif
    if (need_separate_target && !CreateScaledVramFbo(n)) {
        n = 1;
        set_internal_res = 1;
    }
    if (need_separate_target && HasSeparateDrawTarget()) {
        // scale native VRAM to scaled VRAM according to internal resolution
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, vram_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scaled_vram_fbo);
        glBlitFramebuffer(0, 0, VRAM_W, VRAM_H, 0, 0, VRAM_W * n, VRAM_H * n,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glEnable(GL_SCISSOR_TEST);
    } else if (HasSeparateDrawTarget() || scaled_vram_texture) {
        glDeleteTextures(1, &scaled_vram_texture);
        scaled_vram_texture = 0;
        glDeleteFramebuffers(1, &scaled_vram_fbo);
        scaled_vram_fbo = 0;
    }
    internal_res = n;
    BindDrawFbo();
    UpdateScissor();
    INFOF("internal resolution set to %dx (%dx%d)", n, VRAM_W * n, VRAM_H * n);
}

static void PlatformBackend_Present(void) {
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    ApplyPendingInternalRes();
    if (present_skip) {
        finish_time = SDL_GetPerformanceCounter();
        return;
    }

    int n = (int)internal_res;
    GLuint source_fbo = GetDrawFbo();
    bool rgb24 = disp_on && display_rgb24 && !debug_show_vram;
    if (rgb24) {
        u8* pixels = Sdl3Common_ReadRgb24(
            display_area.x, display_area.y, display_size.x, display_size.y);
        if (pixels) {
            if (!rgb24_texture)
                glGenTextures(1, &rgb24_texture);
            if (!rgb24_fbo)
                glGenFramebuffers(1, &rgb24_fbo);
            glBindTexture(GL_TEXTURE_2D, rgb24_texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, display_size.x,
                         display_size.y, 0, GL_RGB, GL_UNSIGNED_BYTE, pixels);
            free(pixels);
            glBindFramebuffer(GL_FRAMEBUFFER, rgb24_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, rgb24_texture, 0);
            source_fbo = rgb24_fbo;
            n = 1;
        } else
            rgb24 = false;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);

    SDL_Rect src = {display_area.x, display_area.y, display_size.x,
                    display_size.y};
    if (rgb24)
        src.x = src.y = 0;
    float game_aspect =
        GetCurrentGameAspectRatio(display_size.x, display_size.y);
    if (debug_show_vram) {
        src = (SDL_Rect){0, 0, VRAM_W, VRAM_H};
        game_aspect = (float)VRAM_W / (float)VRAM_H;
    }

    WndSize win;
    SDL_GetWindowSizeInPixels(sdl3_window, &win.w, &win.h);
    SDL_Rect dst = FitGameToWindow(game_aspect, win);

    glViewport(0, 0, win.w, win.h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    if (disp_on) {
        glBlitFramebuffer(src.x * n, (src.y + src.h) * n, (src.x + src.w) * n,
                          src.y * n, dst.x, dst.y, dst.x + dst.w, dst.y + dst.h,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    if (overlay_frame_cb) {
        overlay_frame_cb();
    }
    glFinish(); // fix: black screen on Windows+Nvidia
    finish_time = SDL_GetPerformanceCounter();
    SDL_GL_SwapWindow(sdl3_window);

    BindDrawFbo();
    glBindTexture(GL_TEXTURE_2D, vram_texture);
    glViewport(0, 0, VRAM_W, VRAM_H);
    glEnable(GL_SCISSOR_TEST);
}

static void QuitPlatform(void) {
    if (rgb24_texture) {
        glDeleteTextures(1, &rgb24_texture);
        rgb24_texture = 0;
    }
    if (rgb24_fbo) {
        glDeleteFramebuffers(1, &rgb24_fbo);
        rgb24_fbo = 0;
    }
    Sdl3Common_Shutdown();
    if (overlay_destroy_cb) {
        overlay_destroy_cb();
    }
    if (glContext) {
        SDL_GL_DestroyContext(glContext);
        glContext = NULL;
    }
    if (sdl3_window) {
        SDL_DestroyWindow(sdl3_window);
        sdl3_window = NULL;
        is_window_visible = false;
    }
    SDL_Quit();
    is_platform_initialized = false;
    is_platform_init_successful = false;
}

void ResetPlatform(void) {
    cur_tpage = 0;
    if (shader_program) {
        glDeleteProgram(shader_program);
        shader_program = 0;
    }
    if (vram_texture) {
        glDeleteTextures(1, &vram_texture);
        vram_texture = 0;
    }
    if (vram_fbo) {
        glDeleteFramebuffers(1, &vram_fbo);
        vram_fbo = 0;
    }
    if (blend_texture) {
        glDeleteTextures(1, &blend_texture);
        blend_texture = 0;
        blend_width = blend_height = 0;
    }
    if (scratch_texture) {
        glDeleteTextures(1, &scratch_texture);
        scratch_texture = 0;
    }
    if (scratch_fbo) {
        glDeleteFramebuffers(1, &scratch_fbo);
        scratch_fbo = 0;
    }
    if (scaled_vram_texture) {
        glDeleteTextures(1, &scaled_vram_texture);
        scaled_vram_texture = 0;
    }
    if (scaled_vram_fbo) {
        glDeleteFramebuffers(1, &scaled_vram_fbo);
        scaled_vram_fbo = 0;
    }
    if (extra_texture) {
        glDeleteTextures(1, &extra_texture);
        extra_texture = 0;
    }
    extra_texture_allocated = false;
    ExtraTextureReloadAll();
    if (VAO != (unsigned int)-1) {
        glDeleteVertexArrays(1, &VAO);
        VAO = (unsigned int)-1;
    }
    if (VBO != (unsigned int)-1) {
        glDeleteBuffers(1, &VBO);
        VBO = (unsigned int)-1;
    }
    if (EBO != (unsigned int)-1) {
        glDeleteBuffers(1, &EBO);
        EBO = (unsigned int)-1;
    }
    internal_res = 1;
    free(vram_convert_buf);
    vram_convert_buf = NULL;
    vram_convert_cap = 0;
    QuitPlatform();
}

static unsigned char* AllocRgb888FboRegion(
    GLuint fbo, int x, int y, int w, int h) {
    if (fbo == 0) {
        ERRORF("FBO not initialized");
        return NULL;
    }

    unsigned char* pixels = malloc((size_t)w * h * 3);
    if (!pixels) {
        return NULL;
    }

    while (glGetError() != GL_NO_ERROR) {
    }

    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);

    size_t count = (size_t)w * h;
    u8* rgba = GetVramConvertBuffer(count * 4);
    if (!rgba) {
        free(pixels);
        return NULL;
    }
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    for (size_t i = 0; i < count; i++) {
        pixels[i * 3 + 0] = rgba[i * 4 + 0];
        pixels[i * 3 + 1] = rgba[i * 4 + 1];
        pixels[i * 3 + 2] = rgba[i * 4 + 2];
    }

    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        ERRORF("glReadPixels failed: 0x%X (x=%d, y=%d, w=%d, h=%d)", err, x, y,
               w, h);
        free(pixels);
        return NULL;
    }

    return pixels;
}

unsigned char* Psyz_VideoAllocCapturedFrame(int* w, int* h) {
    *w = display_size.x;
    *h = display_size.y;
    if (display_rgb24)
        return Sdl3Common_ReadRgb24(display_area.x, display_area.y, *w, *h);
    return AllocRgb888FboRegion(
        vram_fbo, display_area.x, display_area.y, *w, *h);
}

unsigned char* Psyz_VideoAllocVramDump(int* w, int* h) {
    *w = VRAM_W;
    *h = VRAM_H;
    return AllocRgb888FboRegion(vram_fbo, 0, 0, VRAM_W, VRAM_H);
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
    ApplyPendingInternalRes();
    if (!display_rgb24 &&
        (display_area.x < 0 || display_area.y < 0 || display_size.x <= 0 ||
         display_size.y <= 0 || display_area.x > VRAM_W - display_size.x ||
         display_area.y > VRAM_H - display_size.y))
        return NULL;
    if (display_rgb24 || internal_res == 1) {
        unsigned char* pixels = Psyz_VideoAllocCapturedFrame(w, h);
        if (!pixels)
            *w = *h = 0;
        return pixels;
    }
    if (!scaled_vram_fbo || display_area.x < 0 || display_area.y < 0 ||
        display_size.x <= 0 || display_size.y <= 0 ||
        display_area.x > VRAM_W - display_size.x ||
        display_area.y > VRAM_H - display_size.y)
        return NULL;
    GLint read_fbo;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    unsigned char* pixels = AllocRgb888FboRegion(
        scaled_vram_fbo, display_area.x * internal_res,
        display_area.y * internal_res, display_size.x * internal_res,
        display_size.y * internal_res);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_fbo);
    if (pixels) {
        *w = display_size.x * internal_res;
        *h = display_size.y * internal_res;
    }
    return pixels;
}

unsigned Psyz_VideoGetInternalResolution(void) { return internal_res; }

int Psyz_VideoSetAntialiasing(int enabled) { return enabled ? -1 : 0; }
int Psyz_VideoGetAntialiasing(void) { return 0; }
int Psyz_VideoSetModelFiltering(int enabled) { return enabled ? -1 : 0; }
int Psyz_VideoGetModelFiltering(void) { return 0; }
int Psyz_VideoSetWidescreen(int enabled) { return enabled ? -1 : 0; }
int Psyz_VideoGetWidescreen(void) { return 0; }
void Psyz_VideoSetWidescreenPicture(int buffer_y, int left, int right) {
    (void)buffer_y;
    (void)left;
    (void)right;
}
void Psyz_VideoSetWidescreenPictureShifted(
    int buffer_y, int left, int right, float dx, float dy, int camera_x) {
    (void)buffer_y;
    (void)left;
    (void)right;
    (void)dx;
    (void)dy;
    (void)camera_x;
}
void Psyz_VideoSetWidescreenCentred(int enabled) { (void)enabled; }
void Psyz_VideoSetWidescreenField(int enabled) { (void)enabled; }

int Psyz_VideoGetGeometryCorrection(void) { return 0; }

int Psyz_VideoSetGeometryCorrection(int enabled) {
    (void)enabled;
    return 0;
}

int Psyz_VideoSetInternalResolution(unsigned multiplier) {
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

static void UpdateScissor(void) {
    int width = draw_area_end.x - draw_area_start.x + 1;
    int height = draw_area_end.y - draw_area_start.y + 1;
    if (width <= 0 || height <= 0) {
        // Draw_SetAreaStart gets called before Draw_SetAreaEnd, it happens
        // that either width or height are zero. Just ignore the call.
        return;
    }

    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    Draw_FlushBuffer();

    int sx = draw_area_start.x * internal_res;
    int sy = draw_area_start.y * internal_res;
    int sw = width * internal_res;
    int sh = height * internal_res;
    glEnable(GL_SCISSOR_TEST);
    glScissor(sx, sy, sw, sh);
}
static void ApplyDisplayPendingChanges() {
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    ApplyPendingInternalRes();
    if (cur_display_size.x != display_size.x ||
        cur_display_size.y != display_size.y || !is_window_visible) {
        if (!is_window_visible) {
            SetWindowSizeInPixels(DEFAULT_FRONT_W, DEFAULT_FRONT_H);
        }

        cur_display_size = display_size;
        glUniform2f(
            uniform_resolution, (float)display_size.x, (float)display_size.y);
        BindDrawFbo();
    }
    if (!is_window_visible) {
        if (!hidden_gl_renderer)
            SDL_ShowWindow(sdl3_window);
        is_window_visible = true;
#ifdef __APPLE__
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
        }
        SDL_GL_SwapWindow(sdl3_window);
#endif
    }
    if (cur_disp_horiz != set_disp_horiz || cur_disp_vert != set_disp_vert) {
        cur_disp_horiz = set_disp_horiz;
        cur_disp_vert = set_disp_vert;
    }
}

void Draw_Reset() { NOT_IMPLEMENTED; }

void Draw_DisplayEnable(unsigned int on) {
    disp_on = on;
    if (on) {
        ApplyDisplayPendingChanges();
    }
}

void Draw_DisplayArea(unsigned int x, unsigned int y) {
    display_area.x = (GLint)x;
    display_area.y = (GLint)y;

    Draw_FlushBuffer();
    ApplyDisplayPendingChanges();
    BindDrawFbo();
}

void Draw_DisplayHorizontalRange(unsigned int start, unsigned int end) {
    set_disp_horiz = (int)(end - start) / 10;
    ApplyDisplayPendingChanges();
}

void Draw_DisplayVerticalRange(unsigned int start, int unsigned end) {
    set_disp_vert = (int)(end - start);
    display_size.y = set_disp_vert * (display_double_height ? 2 : 1);
    ApplyDisplayPendingChanges();
}

void Draw_SetDisplayMode(DisplayMode* mode) {
    // TODO the interlace flag is ignored
    display_rgb24 = mode->rgb24;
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
    ApplyDisplayPendingChanges();

    double new_target_fps = mode->pal ? VSYNC_PAL : VSYNC_NTSC;
    if (new_target_fps != target_frame_rate) {
        UpdateTargetFramerate(new_target_fps);
    }
}

int Draw_ExequeSync() { return 0; }

static void Draw_InitBuffer() {
    glGenVertexArrays(1, &VAO);
    glBindVertexArray(VAO);

    glGenBuffers(1, &VBO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(
        GL_ARRAY_BUFFER, sizeof(vertex_buf), vertex_buf, GL_DYNAMIC_DRAW);

    glGenBuffers(1, &EBO);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, EBO);
    glBufferData(
        GL_ELEMENT_ARRAY_BUFFER, sizeof(index_buf), index_buf, GL_DYNAMIC_DRAW);

    glVertexAttribPointer(
        0, 2, GL_SHORT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, x));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_SHORT, GL_FALSE, sizeof(Vertex),
                          (void*)offsetof(Vertex, u));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex),
                          (void*)offsetof(Vertex, r));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Vertex),
                          (void*)offsetof(Vertex, twin));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                          (void*)offsetof(Vertex, polygon_uv));
    glEnableVertexAttribArray(4);
    glVertexAttribIPointer(5, 4, GL_UNSIGNED_INT, sizeof(Vertex),
                           (void*)offsetof(Vertex, polygon_gradient));
    glEnableVertexAttribArray(5);
    glVertexAttribPointer(6, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                          (void*)offsetof(Vertex, polygon_rgb));
    glEnableVertexAttribArray(6);
    glVertexAttribIPointer(
        7, 4, GL_UNSIGNED_INT, sizeof(Vertex),
        (void*)(offsetof(Vertex, polygon_gradient) + 4 * sizeof(unsigned)));
    glEnableVertexAttribArray(7);
    glVertexAttribIPointer(
        8, 2, GL_UNSIGNED_INT, sizeof(Vertex),
        (void*)(offsetof(Vertex, polygon_gradient) + 8 * sizeof(unsigned)));
    glEnableVertexAttribArray(8);
    glBindVertexArray(0);
}

int Draw_PushPrim(u_long* packets, int max_len) {
    int len = max_len;
    int code = (int)(*packets >> 24) & 0xFF;
    bool isPoly = !(code & 0x40);
    bool isLine = (code & 0x40) && !(code & 0x20);
    bool isTile = (code & 0x40) && (code & 0x20);
    bool isTextured = (code & TEXTURED) != 0;
    bool isGouraud = (code & GOURAUD) != 0;
    bool isShadeTex = !((code & 1) && isTextured && !isLine);
    u16 tpage = -1, clut = -1, pad2, pad3;
    Vertex* v;

    // to ensure we always have space, we pretend we want to allocate a quad
    // A quad needs separate interpolation gradients for its two triangles.
    Draw_EnsureBufferWillNotOverflow(6, 6);
    v = vertex_cur;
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
            } else {
                tpage = (u16)((tpage & 0x1FF) | ExtraTextureBits(tpage));
            }
            if (CanPolyDither(isGouraud, isTextured, isShadeTex)) {
                tpage |= TPAGE_DITHER;
            }
            if (!isGouraud || !isShadeTex) {
                VRGBA(vertex_cur[1]) = VRGBA(vertex_cur[2]) =
                    VRGBA(vertex_cur[3]) = VRGBA(vertex_cur[0]);
            }

            if (nVertices == 4) {
                Vertex second[3] = {vertex_cur[1], vertex_cur[3],
                                    vertex_cur[2]};
                memcpy(vertex_cur + 3, second, sizeof(second));
                for (int i = 3; i < 6; ++i)
                    index_cur[i] = n_vertices + i;
                nVertices = 6;
                SetPolygonAttributes(vertex_cur + 3);
            }
            SetPolygonAttributes(vertex_cur);
            for (int i = 0; i < nVertices; ++i)
                SET_TC(&vertex_cur[i], tpage | TPAGE_POLYGON, clut);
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
                q[3].a = ca[s];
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
                    SET_TC(&q[k], lt, -1);
                }
                index_cur[0] = base + 0;
                index_cur[1] = base + 1;
                index_cur[2] = base + 2;
                index_cur[3] = base + 0;
                index_cur[4] = base + 2;
                index_cur[5] = base + 3;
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
        }
        VRGBA(vertex_cur[1]) = VRGBA(vertex_cur[2]) = VRGBA(vertex_cur[3]) =
            VRGBA(vertex_cur[0]);
        index_cur[0] = n_vertices + 0;
        index_cur[1] = n_vertices + 1;
        index_cur[2] = n_vertices + 2;
        index_cur[3] = n_vertices + 1;
        index_cur[4] = n_vertices + 3;
        index_cur[5] = n_vertices + 2;
        SET_TC_ALL(vertex_cur, tpage, clut);
        Draw_EnqueueBuffer(4, 6);
    }
    return max_len - len;
}

void Draw_SetAreaStart(int x, int y) {
    draw_area_start.x = x;
    draw_area_start.y = y;
}
void Draw_SetAreaEnd(int x, int y) {
    draw_area_end.x = x;
    draw_area_end.y = y;
    UpdateScissor();
}
void Draw_SetOffset(int x, int y) {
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
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    glUniform2f(uniform_draw_offset, (float)x, (float)y);
}

void Draw_ClearImage(PS1_RECT* rect, u_char r, u_char g, u_char b) {
    if (rect->w == 0 || rect->h == 0) {
        return;
    }
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    Draw_FlushBuffer();
    /* PS1 clears truncate each input channel to five bits before storage. */
    glClearColor((float)(r >> 3) / 31.0f, (float)(g >> 3) / 31.0f,
                 (float)(b >> 3) / 31.0f, 0.0f);
    glBindFramebuffer(GL_FRAMEBUFFER, vram_fbo);
    glScissor(rect->x, rect->y, rect->w, rect->h);
    glClear(GL_COLOR_BUFFER_BIT);
    if (HasSeparateDrawTarget()) {
        glBindFramebuffer(GL_FRAMEBUFFER, scaled_vram_fbo);
        glScissor(rect->x * internal_res, rect->y * internal_res,
                  rect->w * internal_res, rect->h * internal_res);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    BindDrawFbo();
    UpdateScissor();
}
void Draw_LoadImage(PS1_RECT* rect, u_long* p) {
    if (rect->w == 0 || rect->h == 0) {
        return;
    }
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    Draw_FlushBuffer();
    size_t count = (size_t)rect->w * rect->h;
    u8* buf = GetVramConvertBuffer(count * 4);
    if (!buf) {
        return;
    }
    ConvertRgb5551ToRgba8888((const u16*)p, buf, count);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, vram_texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, rect->x, rect->y, rect->w, rect->h,
                    GL_RGBA, GL_UNSIGNED_BYTE, buf);
    SyncNativeVramToScaled(rect->x, rect->y, rect->w, rect->h);
}
void Draw_StoreImage(PS1_RECT* rect, u_long* p) {
    if (rect->w == 0 || rect->h == 0) {
        return;
    }
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    size_t count = (size_t)rect->w * rect->h;
    u8* buf = GetVramConvertBuffer(count * 4);
    if (!buf) {
        return;
    }
    Draw_FlushBuffer(); // flush primitives before operating with the VRAM
    glBindFramebuffer(GL_READ_FRAMEBUFFER, vram_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(
        rect->x, rect->y, rect->w, rect->h, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    ConvertRgba8888ToRgb5551(buf, (u16*)p, count);
    BindDrawFbo();
}

static bool EnsureScratchFbo(void) {
    if (scratch_fbo) {
        return true;
    }
    glGenTextures(1, &scratch_texture);
    glBindTexture(GL_TEXTURE_2D, scratch_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, VRAM_W, VRAM_H, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &scratch_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, scratch_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           scratch_texture, 0);
    bool ok =
        glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, vram_fbo);
    glBindTexture(GL_TEXTURE_2D, vram_texture);
    if (!ok) {
        ERRORF("scratch FBO creation failed");
        glDeleteTextures(1, &scratch_texture);
        scratch_texture = 0;
        glDeleteFramebuffers(1, &scratch_fbo);
        scratch_fbo = 0;
    }
    return ok;
}
void Draw_MoveImage(PS1_RECT* rect, unsigned int x, unsigned int y) {
    if (rect->x == x && rect->y == y) {
        return;
    }
    if (!sdl3_window && !InitPlatform()) {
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

    // same-FBO blit work-around for MESA and macOS
    if (!EnsureScratchFbo()) {
        return;
    }
    glDisable(GL_SCISSOR_TEST);
    if (!RectsOverlap(src_x, src_y, dst_x, dst_y, copy_w, copy_h)) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, vram_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scratch_fbo);
        glBlitFramebuffer(src_x, src_y, src_x + copy_w, src_y + copy_h, 0, 0,
                          copy_w, copy_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, scratch_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, vram_fbo);
        glBlitFramebuffer(0, 0, copy_w, copy_h, dst_x, dst_y, dst_x + copy_w,
                          dst_y + copy_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    } else {
        // Slow-path, simulating real hardware behaviour
        // This behaviour is tested via move_image_overlap
        for (int row = 0; row < copy_h; row++) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, vram_fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scratch_fbo);
            glBlitFramebuffer(
                src_x, src_y + row, src_x + copy_w, src_y + row + 1, 0, 0,
                copy_w, 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, scratch_fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, vram_fbo);
            glBlitFramebuffer(
                0, 0, copy_w, 1, dst_x, dst_y + row, dst_x + copy_w,
                dst_y + row + 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
    }
    SyncNativeVramToScaled(dst_x, dst_y, copy_w, copy_h);
    BindDrawFbo();
    glEnable(GL_SCISSOR_TEST);
}
void Draw_ResetBuffer(void) {
    n_vertices = 0;
    n_indices = 0;
    vertex_cur = vertex_buf;
    index_cur = index_buf;
}

static void DrawIndices(int start, int end) {
    glDrawElements(GL_TRIANGLES, end - start, GL_UNSIGNED_SHORT,
                   (const GLvoid*)((uintptr_t)start * sizeof(unsigned short)));
}

/* Copy the triangle's destination before blending. A later overlapping triangle
 * must see this draw's result, including five-bit saturation and rounding. */
static void DrawBlendedTriangle(int start, int scale, const GLint clip[4]) {
    int left = clip[0] + clip[2], right = clip[0];
    int bottom = clip[1] + clip[3], top = clip[1];
    float grid = GetDrawGridXScale();
    for (int i = 0; i < 3; ++i) {
        const Vertex* v = &vertex_buf[index_buf[start + i]];
        float x = (draw_offset.x + v->x * grid) * scale;
        float y = (draw_offset.y + v->y) * scale;
        left = SDL_min(left, (int)floorf(x) - 2);
        right = SDL_max(right, (int)ceilf(x) + 2);
        bottom = SDL_min(bottom, (int)floorf(y) - 2);
        top = SDL_max(top, (int)ceilf(y) + 2);
    }
    left = SDL_max(left, SDL_max(0, clip[0]));
    bottom = SDL_max(bottom, SDL_max(0, clip[1]));
    right = SDL_min(right, SDL_min(VRAM_W * scale, clip[0] + clip[2]));
    top = SDL_min(top, SDL_min(VRAM_H * scale, clip[1] + clip[3]));
    int width = right - left, height = top - bottom;
    if (width <= 0 || height <= 0)
        return;
    glActiveTexture(GL_TEXTURE1);
    if (!blend_texture)
        glGenTextures(1, &blend_texture);
    glBindTexture(GL_TEXTURE_2D, blend_texture);
    if (width > blend_width || height > blend_height) {
        blend_width = SDL_max(blend_width, width);
        blend_height = SDL_max(blend_height, height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, blend_width, blend_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, left, bottom, width, height);
    glActiveTexture(GL_TEXTURE0);
    glUniform2i(uniform_background_origin, left, bottom);
    DrawIndices(start, start + 3);
}

static void DrawBatchAtScale(int scale) {
    glUniform1i(uniform_native_grid, scale == 1 && GetDrawGridXScale() == 1.0f);
    {
        const float grid_scale_x = GetDrawGridXScale();
        const float render_scale = (float)scale;
        const GLint viewport_x = (GLint)lroundf(
            (float)draw_offset.x * render_scale * (1.0f - grid_scale_x));
        const GLsizei viewport_w =
            (GLsizei)lroundf((float)VRAM_W * render_scale * grid_scale_x);
        glViewport(viewport_x, 0, viewport_w, VRAM_H * (GLsizei)scale);
    }
    GLint clip[4];
    glGetIntegerv(GL_SCISSOR_BOX, clip);
    glDisable(GL_BLEND);
    for (int start = 0; start < n_indices;) {
        bool semi = vertex_buf[index_buf[start]].a != 0xFF;
        if (semi) {
            DrawBlendedTriangle(start, scale, clip);
            start += 3;
        } else {
            int end = start + 3;
            while (end < n_indices && vertex_buf[index_buf[end]].a == 0xFF)
                end += 3;
            DrawIndices(start, end);
            start = end;
        }
    }
    glEnable(GL_BLEND);
}

void Draw_FlushBuffer(void) {
    if (n_vertices == 0) {
        return;
    }
    if (VBO == (unsigned int)-1) {
        Draw_InitBuffer();
    }

    glUseProgram(shader_program);
    glUniform1i(uniform_full_color, dither_mode == PSYZ_DITHER_OFF);
    ExtraTextureUpload();
    if (extra_texture) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D_ARRAY, extra_texture);
        glActiveTexture(GL_TEXTURE0);
    }
    glBindVertexArray(VAO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferSubData(
        GL_ARRAY_BUFFER, 0, (GLsizeiptr)(sizeof(Vertex) * (size_t)n_vertices),
        vertex_buf);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, EBO);
    glBufferSubData(
        GL_ELEMENT_ARRAY_BUFFER, 0,
        (GLsizeiptr)(sizeof(*index_buf) * (size_t)n_indices), index_buf);
    glBindVertexArray(VAO);
    if (HasSeparateDrawTarget()) {
        DrawBatchAtScale(internal_res);
    }
    /* Native reads and texture feedback must use the original sampling grid. */
    GLint clip[4];
    glGetIntegerv(GL_SCISSOR_BOX, clip);
    bool textured = false;
    for (int i = 0; i < n_indices && !textured; i += 3)
        textured = !is_untextured(&vertex_buf[index_buf[i]]);
    if (textured) {
        if (!EnsureScratchFbo()) {
            BindDrawFbo();
            Draw_ResetBuffer();
            return;
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, vram_fbo);
        glBindTexture(GL_TEXTURE_2D, scratch_texture);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, VRAM_W, VRAM_H);
    } else {
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, vram_fbo);
    glScissor(clip[0] / internal_res, clip[1] / internal_res,
              clip[2] / internal_res, clip[3] / internal_res);
    DrawBatchAtScale(1);
    glBindTexture(GL_TEXTURE_2D, vram_texture);
    BindDrawFbo();
    glScissor(clip[0], clip[1], clip[2], clip[3]);
    Draw_ResetBuffer();
}

int Psyz_GpuSetFrameInterpolation(int enabled) {
    (void)enabled;
    return -1;
}
int Psyz_GpuGetFrameInterpolation(void) { return 0; }
int Psyz_GpuGetFrameInterpolationRequested(void) { return 0; }
float Psyz_GpuGetPresentedFps(void) { return 0.0f; }
unsigned long long Psyz_GpuGetInterpolatedPresentCount(void) { return 0; }
void Psyz_GpuRegisterInterpolationPair(const void* a, const void* b) {
    (void)a;
    (void)b;
}
void Psyz_GpuCopyInterpolationPacket(const void* a, const void* b) {
    (void)a;
    (void)b;
}
void Psyz_GpuResetInterpolation(void) {}
void Psyz_GpuBeginInterpolationFrame(void) {}
void Psyz_GpuPrepareInterpolatedPresent(int y) { (void)y; }

void Psyz_GpuClearInterpolationPackets(void) {}

void Psyz_GpuEnsureInterpolationPair(const void* a, const void* b) {
    (void)a;
    (void)b;
}
void Psyz_GpuEnsureInterpolationBackgroundPair(const void* a, const void* b) {
    (void)a;
    (void)b;
}

void Psyz_GpuRegisterInterpolationBackgroundPair(const void* a, const void* b) {
    (void)a;
    (void)b;
}
void Psyz_GpuSetInterpolationCamera(int x, int y) {
    (void)x;
    (void)y;
}
int Psyz_VideoSetDynamicLighting(int enabled) {
    (void)enabled;
    return -1;
}
int Psyz_VideoGetDynamicLighting(void) { return 0; }
int Psyz_VideoSetEffectGeometryCorrection(int enabled) {
    (void)enabled;
    return -1;
}
int Psyz_VideoGetEffectGeometryCorrection(void) { return 0; }
