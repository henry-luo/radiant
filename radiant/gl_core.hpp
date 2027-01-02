#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lib/webgl.h"

struct ImageSurface;
struct NativeGlContext;
struct Bound;

// native names never cross the graphics waist (D9.5.1); IDs are context branded.
struct NativeGlResource { uint64_t id; };
enum NativeGlKind { NATIVE_GL_BUFFER, NATIVE_GL_VERTEX_ARRAY, NATIVE_GL_TEXTURE,
    NATIVE_GL_PROGRAM, NATIVE_GL_TARGET, NATIVE_GL_SHADER, NATIVE_GL_FRAMEBUFFER, NATIVE_GL_RENDERBUFFER };
struct NativeGlStats {
    uint64_t generation, allocated_bytes, draws, frames;
    uint64_t gpu_bytes, cpu_bytes, shader_normalize_calls, shader_normalize_us;
    uint32_t resources;
    char driver[256], version[128], shading_language[128];
};
struct NativeGlAttribute {
    NativeGlResource buffer;
    unsigned location, components, stride, offset, divisor;
    // Without a buffer the attribute is constant: its array stays disabled and each draw sets `value`.
    float value[4];
};
// What a draw samples: a texture (native_gl_texture or native_gl_data_texture), the
// color cube of a cube target, the depth of a depth target read through a
// comparison sampler (sampler2DShadow / samplerCubeShadow), or the color of a float target.
enum NativeGlBindingKind { NATIVE_GL_BIND_TEXTURE, NATIVE_GL_BIND_CUBE, NATIVE_GL_BIND_SHADOW, NATIVE_GL_BIND_FLOAT,
    NATIVE_GL_BIND_TARGET, NATIVE_GL_BIND_MULTISAMPLE, NATIVE_GL_BIND_DEPTH_MULTISAMPLE };
struct NativeGlBinding {
    const char* sampler; // the shader's sampler uniform; a static string
    NativeGlResource resource;
    NativeGlBindingKind kind;
};
static constexpr unsigned NATIVE_GL_BINDING_LIMIT = 24;
// SH12: one draw writes at most this many targets at once, fragment output k into the k-th
static constexpr unsigned NATIVE_GL_DRAW_TARGETS = 4;
enum NativeGlDrawMode { NATIVE_GL_DRAW_FILL, NATIVE_GL_DRAW_WIREFRAME, NATIVE_GL_DRAW_LINES, NATIVE_GL_DRAW_POINTS };
struct NativeGlDraw {
    NativeGlResource program, vertices;
    unsigned count, instances;
    bool indexed, transparent;
    int side; // 0 front, 1 back, 2 double
    bool clockwise;
    bool depth_only = false;
    // fragment alpha becomes multisample coverage: cut-out edges antialias without depth sorting
    bool alpha_to_coverage = false;
    bool depth_layers = false; // shader can participate in per-pixel back-to-front compositing
    // active samplers receive checked device texture units; aliases of the same image
    // and target share a unit. A program's samplers must all be bound; absent ones are skipped.
    NativeGlBinding bindings[NATIVE_GL_BINDING_LIMIT] = {};
    unsigned binding_count = 0;
    bool depth_test = true;
    bool display_blend = false; // blend encoded sRGB output against the encoded color target
    NativeGlDrawMode mode = NATIVE_GL_DRAW_FILL;
    bool additive = false; // premultiplied color adds to the existing scene
    bool transparent_depth_write = false; // retain fragment depth during alpha blending
    bool opaque_no_depth_write = false; // suppress depth writes for an opaque color draw
};
struct NativeGlUniform { NativeGlResource program; int location; uint64_t generation; };
// Holds the context current across a run of calls (one scene frame): each call then skips
// its own switch to the context and back. Owning thread only; a no-op elsewhere.
struct NativeGlCurrent {
    void* previous;
    bool switched;
    explicit NativeGlCurrent(NativeGlContext* context);
    ~NativeGlCurrent();
    NativeGlCurrent(const NativeGlCurrent&) = delete;
    NativeGlCurrent& operator=(const NativeGlCurrent&) = delete;
};

// share_window (a GLFWwindow*) joins the context to that window presenter's share group, so the
// presenter can sample its published targets (Radiant_Design_GPU_Compositor Q7/C3).
NativeGlContext* native_gl_create(bool enabled, char* diagnostic, size_t capacity, void* share_window = nullptr,
                                  unsigned resource_slots = 0);
// true while `context` exists; a presenter checks producers it was handed in an earlier frame
bool native_gl_alive(NativeGlContext* context);
// Window presentation (vibe/radiant/Radiant_Design_GPU_Compositor.md, C5). Windows request the core
// profile native contexts use, so a later step can share textures between them.
void native_gl_core_profile_hints(void);
// A presenter borrows a window's own context (a GLFWwindow*); destroying it leaves the window.
NativeGlContext* native_gl_presenter_create(void* window, char* diagnostic, size_t capacity);
// A native viewport the presenter composites (C4): the producer's published color target drawn into
// dst, mapped affinely to surface pixels (top-left origin) inside a whole-pixel clip rectangle, then
// the transparent, premultiplied page segment painted above it. The presenter samples as the CPU's
// SCALE_MODE_LINEAR_EDGE does (render_image_quad_edges): bilinear between pixel centers, the quad's own
// edges covered.
static constexpr unsigned NATIVE_GL_PRESENT_LAYERS = 4; // Q12
struct NativeGlPresentLayer {
    NativeGlContext* producer;
    uint64_t producer_generation;
    NativeGlResource image;
    uint64_t publication;        // the image's publication the frame was cut against
    float dst_x, dst_y, dst_width, dst_height;
    float inverse[6];            // surface pixel to dst space: u = i0 x + i1 y + i2, v = i3 x + i4 y + i5
    float edges[4][3];           // the quad's edge lines in surface pixels: signed distance, positive inside
    float opacity;               // the opacity groups that hold nothing but this viewport
    bool upsampled;              // a capped-density image whose snapshot native_gl_upscale fills (C4)
    float clip_left, clip_top, clip_right, clip_bottom;
    // with clip shapes that cut into the layer (Q10): their coverage over the clip rectangle in the alpha
    // channel, rasterized as the CPU's clip path is; `clip_mask_key` changes whenever its pixels do
    const ImageSurface* clip_mask;
    uint64_t clip_mask_key;
    const ImageSurface* above;
    bool above_changed;
    // with above_changed: the rectangles of `above` repainted since the previous present; none uploads all
    const Bound* above_damage;
    unsigned above_damage_count;
};
struct NativeGlPresentFrame {
    const ImageSurface* page;    // segment 0: the opaque page below every layer
    const Bound* damage;         // with `partial`, the page pixels changed since the previous present
    bool partial;
    bool page_hidden;            // an opaque layer covers the page: neither uploaded nor drawn
    uint32_t background_rgba;    // clears exposed framebuffer areas (surface format)
    int present_width, present_height, framebuffer_width, framebuffer_height;
    unsigned top_down_framebuffer; // external presentation target, with row zero at the top
    const NativeGlPresentLayer* layers;
    unsigned layer_count;
    const ImageSurface* reference; // the CPU composition RADIANT_PRESENT_CHECK compares; null: the page
};
// RADIANT_PRESENT_CHECK=1: compare each presented frame with its CPU result
bool native_gl_present_check_enabled(void);
// Draws the frame at the top left of the framebuffer, the page scaled to present_width x present_height.
bool native_gl_present(NativeGlContext* presenter, const NativeGlPresentFrame* frame);
// a shared publication resolves and fences the target for the presenter. An offscreen
// publication leaves resolution to its first reader in the same context.
bool native_gl_publish(NativeGlContext* context, NativeGlResource target, bool for_presenter = true);
// a target's latest publication (0 when it has none or no longer exists)
uint64_t native_gl_publication(NativeGlContext* context, NativeGlResource target);
// The layer still shows what its frame was cut against: the producer lives in the same generation and
// its image exists, unpublished since. A scene re-rendered or reallocated after the cut (a snapshot read
// at another size) makes the composite stale.
bool native_gl_present_layer_current(const NativeGlPresentLayer* layer);
void native_gl_await_presenter(NativeGlContext* context, NativeGlResource target);
// reads a published target into an existing surface of the same size (a deferred snapshot)
bool native_gl_snapshot_into(NativeGlContext* context, NativeGlResource target, ImageSurface* surface);
void native_gl_destroy(NativeGlContext* context);
void native_gl_lose(NativeGlContext* context);
bool native_gl_stats(NativeGlContext* context, NativeGlStats* stats);
const char* native_gl_diagnostic(NativeGlContext* context);
bool native_gl_extension_supported(NativeGlContext* context, const char* name);
bool native_gl_valid(NativeGlContext* context, NativeGlResource resource, NativeGlKind kind);
void native_gl_release(NativeGlContext* context, NativeGlResource resource);
// Stable GPU compaction for small, opaque, indexed placement batches.
bool native_gl_instance_ring_supported(NativeGlContext* context);
NativeGlResource native_gl_instance_ring(NativeGlContext* context, const float* matrices, unsigned count,
                                          unsigned indices, const float ring[4]);
NativeGlResource native_gl_buffer(NativeGlContext* context, const void* data, size_t bytes, bool retain_index_data=true);
// bounded writes retain the allocation/VAO identity and refresh any indexed-draw validation copy.
bool native_gl_buffer_update(NativeGlContext *context, NativeGlResource buffer, const void *data, size_t bytes,
                             size_t offset = 0);
NativeGlResource native_gl_vertices(NativeGlContext* context, const NativeGlAttribute* attributes,
    unsigned count, NativeGlResource indices);
struct NativeGlSampler {
    unsigned wrap_s=0x812f,wrap_t=0x812f; // CLAMP_TO_EDGE
    unsigned min_filter=0x2601,mag_filter=0x2601; // LINEAR
    unsigned max_size=4096; // bound the uploaded resolution without changing the source image
    float anisotropy=1.0f; // 0 uses the GPU maximum; unsupported devices use 1
    bool srgb=true; // false for data maps (normals, roughness, occlusion), sampled without sRGB decoding
};
NativeGlResource native_gl_texture(NativeGlContext* context, const ImageSurface* image,
    const NativeGlSampler& sampler = {}, const ImageSurface* const* levels = nullptr, unsigned level_count = 0);
// A float data texture a shader reads with texelFetch: `height` records of
// `width` RGBA32F texels, nearest-sampled and clamped, or linearly filtered
// when `filtered` (a lookup table read with texture()). Contents arrive through
// native_gl_data_texture_update, a whole number of records at a time.
NativeGlResource native_gl_data_texture(NativeGlContext* context, unsigned width, unsigned height, bool filtered = false);
bool native_gl_data_texture_update(NativeGlContext* context, NativeGlResource texture,
    const float* rgba, unsigned rows);
NativeGlResource native_gl_program(NativeGlContext* context, const char* vertex, const char* fragment);
unsigned native_gl_uniform_count(NativeGlContext* context, NativeGlResource program);
bool native_gl_uniform_info(NativeGlContext* context, NativeGlResource program, unsigned index,
    char* name, size_t capacity, unsigned* type, int* size);
NativeGlUniform native_gl_uniform(NativeGlContext* context, NativeGlResource program, const char* name);
bool native_gl_uniform_set(NativeGlContext* context, NativeGlUniform uniform,
    const float* values, unsigned components, unsigned count = 1);
NativeGlResource native_gl_target(NativeGlContext* context, unsigned width, unsigned height,
                                  unsigned samples = 4, bool hdr = false, bool sampled_depth = false);
// draw display-encoded color directly into the sRGB texture that consumers sample.
NativeGlResource native_gl_color_target(NativeGlContext* context, unsigned width, unsigned height);
unsigned native_gl_target_samples(NativeGlContext* context, NativeGlResource target);
// a null background resumes an initialized buffer while preserving its color/depth samples.
bool native_gl_begin(NativeGlContext* context, NativeGlResource target, const float background[4]);
// transfer opaque visibility to the display target before forward transparent draws.
bool native_gl_copy_depth(NativeGlContext* context, NativeGlResource source, NativeGlResource target);
// A color-only sRGB copy of a drawing buffer at another size, stored top-down: native_gl_upscale fills
// it with linear filtering (an exact copy at the same size), and its snapshot needs neither a multisample
// resolve nor a row flip.
NativeGlResource native_gl_upscale_target(NativeGlContext* context, unsigned width, unsigned height);
bool native_gl_upscale(NativeGlContext* context, NativeGlResource source, NativeGlResource target);
// A depth texture to render shadow casters into: `size` square, or six faces when
// `cube`. It samples with depth comparison; outside its edges it reads as lit.
NativeGlResource native_gl_depth_target(NativeGlContext* context, unsigned size, bool cube);
// An RGBA16F cube map with `levels` mip levels and a depth buffer, for rendering
// and prefiltering environments. Its values are linear and may exceed 1.
NativeGlResource native_gl_cube_target(NativeGlContext* context, unsigned size, unsigned levels);
// Begin drawing into one `face` (0..5 as +X −X +Y −Y +Z −Z; 0 for a 2D depth
// target) at mip `level` of a depth or cube target. A depth target clears depth
// only and ignores `background`; a cube target clears to it.
bool native_gl_begin_layer(NativeGlContext* context, NativeGlResource target, unsigned face, unsigned level,
    const float background[4]);
// An RGBA16F 2D texture drawn region by region and sampled linearly (an atlas such as
// a prefiltered environment), with a depth buffer when `depth`. With `mipmaps` it has a
// full mip chain, sampled trilinearly once native_gl_float_target_mipmaps fills it.
NativeGlResource native_gl_float_target(NativeGlContext* context, unsigned width, unsigned height, bool depth,
    bool exact = false, bool mipmaps = false);
// manual simulation storage with one, two or four 32-bit lanes per texel.
NativeGlResource native_gl_field_target(NativeGlContext* context, unsigned width, unsigned height, unsigned channels, bool linear);
void native_gl_configure_scene_budget(NativeGlContext* context);
// Rebuild a mipmapped float target's smaller levels from its first.
bool native_gl_float_target_mipmaps(NativeGlContext* context, NativeGlResource target);
// `exact` targets hold RGBA32F records sampled nearest (GPU simulation state); this replaces
// the whole color image with `width` × `height` RGBA float records.
bool native_gl_float_target_update(NativeGlContext* context, NativeGlResource target, const float* rgba);
bool native_gl_float_target_update_region(NativeGlContext *context, NativeGlResource target, unsigned x, unsigned y,
                                          unsigned width, unsigned height, const float *rgba, size_t values);
// explicit device inspection; simulation kernels never need a readback to advance.
bool native_gl_float_target_read(NativeGlContext *context, NativeGlResource target, unsigned x, unsigned y,
                                 unsigned width, unsigned height, float *rgba, size_t values);
// Begin drawing into one region of a float target: the viewport and scissor cover it,
// and with a `background` the region's color (and depth) is cleared to it.
bool native_gl_begin_region(NativeGlContext* context, NativeGlResource target, unsigned x, unsigned y,
    unsigned width, unsigned height, const float* background);
// Begin drawing into 1 to NATIVE_GL_DRAW_TARGETS float targets of one size at once, over the whole
// of each: fragment output k writes targets[k]. A draw may sample none of them.
bool native_gl_begin_records(NativeGlContext* context, const NativeGlResource* targets, unsigned count, unsigned rows = 0);
// submit the participating transparent draws in their stable tie order. A zero
// count releases the target's layer storage when the mode is disabled.
using NativeGlLayerDraw = bool (*)(void*, unsigned);
bool native_gl_depth_layers(NativeGlContext* context, NativeGlResource target, unsigned count,
                            NativeGlLayerDraw submit, void* batch, uint64_t* layers);
bool native_gl_draw(NativeGlContext* context, const NativeGlDraw* draw);
ImageSurface* native_gl_snapshot(NativeGlContext* context, NativeGlResource target);

char* native_gl_shader_source(const char* source, bool fragment);
bool native_gl_webgl_init(NativeGlContext*, unsigned, unsigned, const WebGlOptions*);
bool native_gl_webgl_resize(NativeGlContext*, unsigned, unsigned);
bool native_gl_webgl_call(NativeGlContext*, const WebGlCommand*, WebGlReply*);
void native_gl_webgl_error(NativeGlContext*, unsigned);
ImageSurface* native_gl_webgl_snapshot(NativeGlContext*);
// GPU compositing of a WebGL canvas (Radiant_Design_GPU_Compositor §7): the presenter samples the drawing
// buffer's presented copy, so presenting consumes a frame by the same preserveDrawingBuffer rules as a
// snapshot, and the copy keeps the frame after the buffer moves on. Publishing copies the buffer's latest
// frame unless the copy holds it already, and returns the unfilled snapshot that stands for the copy;
// null when nothing was copied (a frame still dirty after a failure is left for native_gl_webgl_snapshot).
ImageSurface* native_gl_webgl_publish(NativeGlContext*);
// the presented copy while it holds the buffer's latest presented frame; none otherwise
NativeGlResource native_gl_webgl_presented(NativeGlContext*);
// fills the snapshot of the copy's latest publication, normalized as native_gl_webgl_snapshot's
bool native_gl_webgl_snapshot_into(NativeGlContext*, ImageSurface*);

// the native provider owns these declarations; the runtime only registers them.
#define RADIANT_WEBGL_DECLARE(result, name, parameters) extern "C" result radiant_webgl_##name parameters;
WEBGL_ENGINE_OPERATIONS(RADIANT_WEBGL_DECLARE)
#undef RADIANT_WEBGL_DECLARE
extern "C" bool radiant_webgl_stats(void* canvas, NativeGlStats* stats);
