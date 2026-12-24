#include "render_metrics.hpp"
#include "scene3d/scene3d.hpp"
#include "svg_animation.hpp"
#include "render.hpp"
#include "layout.hpp"
#include "event.hpp"

#include "tagged.hpp"
#include "lib/mem_factory.h"
#include "lib/log.h"
#include "lib/memtrack.h"
#include "lib/file.h"
#include "lib/str.h"
#include "lib/time_util.h"
#include <pthread.h>
#include "lambda/io/image_io.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <float.h>

static RenderPool* g_render_pool = nullptr;
static pthread_mutex_t g_render_pool_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct RenderOutputClearResult {
    bool selective;
    DirtyTracker* replay_dirty;
} RenderOutputClearResult;

typedef struct RenderOutputReplayResult {
    RenderReplayStatus status;
    bool tiled;
    int tile_count;
    int thread_count;
} RenderOutputReplayResult;

static bool render_output_render_tiled_png(UiContext* uicon, ViewTree* view_tree,
                                           const char* output_file,
                                           int total_width, int total_height,
                                           bool transparent_background = false);

static void init_render_pool(int threads) {
    g_render_pool = (RenderPool*)mem_calloc(1, sizeof(RenderPool), MEM_CAT_RENDER); // OBJ_HEAP_OK: process render worker pool singleton.
    if (!g_render_pool) return;
    render_pool_init(g_render_pool, threads);
    if (!g_render_pool->thread_count) {
        log_error("[RENDER_POOL] worker startup failed");
        lam::Temp<RenderPool> failed_pool(g_render_pool);
        g_render_pool = nullptr;
    }
}

void render_pool_shutdown() {
    pthread_mutex_lock(&g_render_pool_lock);
    if (g_render_pool) {
        render_pool_destroy(g_render_pool);
        lam::Temp<RenderPool> pool(g_render_pool);  // shutdown releases the singleton
        g_render_pool = nullptr;
    }
    pthread_mutex_unlock(&g_render_pool_lock);
}

static int render_output_thread_count();

int render_output_dispatch_jobs(TileJob* jobs, int count) {
    // A tile worker cannot recursively dispatch while its host owns the pool.
    int threads = render_output_thread_count();
    if (threads == 1 || render_pool_is_worker_thread()) return 0;
    pthread_mutex_lock(&g_render_pool_lock);
    // UI teardown retires the workers; a later UI must create a fresh pool.
    if (!g_render_pool) init_render_pool(threads);
    int actual_threads = render_pool_dispatch(g_render_pool, jobs, count) ? g_render_pool->thread_count : 0;
    pthread_mutex_unlock(&g_render_pool_lock);
    return actual_threads;
}

static int render_output_thread_count() {
    static int cached = -1;
    if (cached >= 0) return cached;
    const char* env = getenv("RADIANT_RENDER_THREADS");
    if (env) {
        cached = atoi(env);
        if (cached < 0) cached = 0;
    } else {
        cached = 0;
    }
    return cached;
}

const char* render_output_path_trace_target(RenderOutputKind kind) {
    switch (kind) {
        case RENDER_OUTPUT_SCREEN: return "screen";
        case RENDER_OUTPUT_PNG: return "png";
        case RENDER_OUTPUT_JPEG: return "jpeg";
        case RENDER_OUTPUT_TILED_PNG: return "tiled_png";
        case RENDER_OUTPUT_PDF: return "pdf";
        case RENDER_OUTPUT_SVG: return "svg";
    }
    return "unknown";
}

static void render_output_trace_backend_caps(RenderPathTrace* trace, const RenderBackendCaps* caps) {
    if (!trace || !caps) return;
    trace->backend_name = caps->backend_name;
    trace->backend_vector_paths = caps->vector_paths;
    trace->backend_gradients = caps->gradients;
    trace->backend_nested_clips = caps->nested_clips;
    trace->backend_picture_svg = caps->picture_svg;
    trace->backend_opacity_group = caps->opacity_group;
    trace->backend_blend_modes = caps->blend_modes;
    trace->backend_gaussian_blur = caps->gaussian_blur;
    trace->backend_color_matrix_filters = caps->color_matrix_filters;
    trace->backend_native_text_runs = caps->native_text_runs;
    trace->backend_vector_batching = caps->vector_batching;
    trace->backend_tile_offsets = caps->tile_offsets;
}

static void render_output_trace_retained_stats(RenderPathTrace* trace,
                                               RetainedDisplayListCache* cache) {
    if (!trace || !cache) return;
    RetainedDisplayListStats stats = retained_dl_cache_stats(cache);
    trace->retained_capture_candidates = stats.capture_candidates;
    trace->retained_captured = stats.captured;
    trace->retained_skipped_non_retainable = stats.skipped_non_retainable;
    trace->retained_copy_failed = stats.copy_failed;
    trace->retained_reuse_hits = stats.reuse_hits;
    trace->retained_reuse_misses = stats.reuse_misses;
    trace->retained_reuse_rejected_resources = stats.reuse_rejected_resources;
    trace->retained_reuse_rejected_dirty = stats.reuse_rejected_dirty;
}

struct RenderFrameKey {
    uint64_t generations[9];
    uint64_t selection_revision;
    const UiContext* ui;
    const View* root;
    uint32_t mutation_epoch, style_content_epoch, style_query_epoch;
    float scale;
    int width, height;
};

struct RenderFrameCache {
    RdtVector vector;
    lam::Own<DisplayResourceSummary> resources{};
    ValidatedDisplayList recording;
    RenderFrameKey key;
    bool valid;
    // dirty recording can cull contributors only after a complete frame established locality.
    bool local_damage;
    uint32_t damage_style_epoch;
};

static constexpr size_t RENDER_FRAME_RECORDING_BUDGET = (size_t)8 << 20;
static constexpr size_t RENDER_FRAME_SHARED_ARRAY_BUDGET = (size_t)1 << 20;

static bool render_frame_recording_bytes(const DisplayList* list, bool inspect_commands, size_t* bytes) {
    *bytes = list->capacity() * sizeof(DisplayItem) + arena_total_allocated(list->arena.arena) +
        dl_shared_array_bytes(list);
    if (!inspect_commands) return true;
    for (const DisplayItem& item : *list) {
        if (!dl_item_is_retainable_for_fragment(&item)) {
            if (render_pipeline_metrics) log_notice("[RENDER_RECORDING] rejected_op=%d", item.op);
            return false;
        }
        if (item.op == DL_DRAW_FRAGMENT) {
            const DisplayPayloadOwner* owner = item.draw_fragment.owner;
            if (!owner || owner->retained_bytes > SIZE_MAX - *bytes) return false;
            *bytes += owner->retained_bytes;
        }
        const DisplayOpDescriptor* descriptor = dl_op_descriptor(item.op);
        if (descriptor && descriptor->owned_payload_kind == DL_OWNED_PAYLOAD_PATH) {
            const RdtPath* path = *(RdtPath* const*)((const char*)&item + descriptor->owned_payload_offset);
            // shared path buffers remain conservatively charged per reference; native picture bytes are untracked.
            size_t path_bytes = rdt_path_storage_bytes(path);
            if (path_bytes > SIZE_MAX - *bytes) return false;
            *bytes += path_bytes;
        }
    }
    return true;
}

static void render_frame_cache_invalidate(RenderFrameCache* cache) {
    cache->valid = false;
    cache->recording = {};
    dl_resource_summary_destroy(cache->resources);
    cache->resources = nullptr;
}

void render_frame_cache_destroy(RenderFrameCache* cache) {
    if (!cache) return;
    render_frame_cache_invalidate(cache);
    rdt_vector_destroy(&cache->vector);
    cache->~RenderFrameCache(); mem_free(cache);
}

static RenderFrameKey render_frame_key(UiContext* ui, ViewTree* tree, uint32_t background, bool transparent) {
    DomDocument* doc = ui->document;
    RenderFrameKey key = {};
    key.ui = ui; key.root = tree->root; key.scale = ui_context_raster_scale(ui);
    key.width = ui->surface->width; key.height = ui->surface->height;
    key.generations[7] = background;
    // a parity render with paint layers held or suspended must not replay a layered recording
    key.generations[8] = (uint64_t)transparent | ((uint64_t)render_paint_layer_current_override() << 1);
    if (!doc) return key;
    key.mutation_epoch = doc->mutation_epoch;
    key.style_content_epoch = doc->style_content_epoch;
    key.style_query_epoch = doc->style_query_epoch;
    DocState* state = doc->state;
    key.generations[0] = doc_state_content_version(state);
    // A document range paints inline. The collapsed caret is a separate overlay.
    if (state && state->sel.kind == EDIT_SEL_DOM_RANGE &&
        !dom_selection_is_collapsed(state->dom_selection))
        key.selection_revision = state->selection_mutation_seq;
    key.generations[1] = font_context_glyph_cache_generation(ui->font_ctx);
    key.generations[2] = font_context_resource_generation(ui->font_ctx);
    key.generations[3] = image_cache_resource_generation(ui);
    key.generations[4] = svg_animation_generation(doc);
    key.generations[5] = tree->layout_generation;
    key.generations[6] = doc->state ? doc->state->video_frame_generation : 0;
    return key;
}

static bool render_frame_key_equal(const RenderFrameKey& a, const RenderFrameKey& b) {
    return a.ui == b.ui && a.root == b.root && a.scale == b.scale &&
        a.width == b.width && a.height == b.height &&
        a.mutation_epoch == b.mutation_epoch && a.style_content_epoch == b.style_content_epoch &&
        a.style_query_epoch == b.style_query_epoch && a.selection_revision == b.selection_revision &&
        memcmp(a.generations, b.generations, sizeof(a.generations)) == 0;
}

static bool render_frame_can_retain(UiContext* ui) {
    const char* setting = getenv("RADIANT_RECORDING_CACHE");
    if (setting && strcmp(setting, "off") == 0) return false;
    DomDocument* doc = ui->document;
    if (!doc) return false;
    DocState* state = doc->state;
    // native/GPU and child-document producers do not yet publish a complete paint dependency stamp.
    return state && !state->needs_reflow && !state->dirty_tracker.full_reflow &&
        !doc->services.scene3d_registry && !doc->services.canvas_registry &&
        !ui->webview_mgr && (!state->animation_scheduler || state->animation_scheduler->count == 0) &&
        memtrack_get_pressure_level() < MEM_PRESSURE_HIGH;
}

struct RenderOverlayRecordingScope {
    DisplayList* list;
    int start;
    uint64_t arrays;
    ScratchMark scratch;
    explicit RenderOverlayRecordingScope(DisplayList* recording)
        : list(recording), start(recording->item_count()), arrays(dl_shared_array_checkpoint(recording)),
          scratch(scratch_mark(&recording->arena)) {}
    ~RenderOverlayRecordingScope() { restore(); }
    void restore() {
        if (!list) return;
        // retained document payloads precede the checkpoint; transient overlays cannot accumulate between hits.
        dl_truncate(list, start);
        dl_shared_array_rewind(list, arrays);
        scratch_restore(&list->arena, scratch);
        list = nullptr;
    }
};

static void render_output_init_context(RasterRenderContext* rdcon, UiContext* uicon, ViewTree* view_tree,
                                       RenderProfiler* profiler, Arena* scratch_backing, RenderFrameCache* cache) {
    memset(rdcon, 0, sizeof(RasterRenderContext));
    const char* html_box_cache = getenv("RADIANT_HTML_PLACEMENT_CACHE");
    rdcon->html_box_cache_enabled = !html_box_cache || strcmp(html_box_cache, "off") != 0;
    rdcon->ui_context = lam::up(uicon);
    rdcon->profiler = lam::up(profiler);
    render_svg_begin_paint_pass();
    if (uicon && uicon->document && uicon->document->state) {
        rdcon->retained_dl_cache = lam::up(uicon->document->state->retained_dl_cache);
    }

    mem_scratch_init(NULL, &rdcon->scratch, scratch_backing, MEM_ROLE_RENDER, "render.scratch");
    // Semantic paint IR target: routes the rc_* primitive gateway through the
    // PaintBuilder during recording (Phase C). Reused (cleared) per primitive.
    rdcon->paint_list = lam::up((PaintList*)mem_calloc(1, sizeof(PaintList), MEM_CAT_RENDER));
    if (rdcon->paint_list) {
        new (rdcon->paint_list) PaintList();
        paint_list_init(rdcon->paint_list, nullptr);
    } else rdcon->paint_failed = true;
    if (cache && cache->vector.impl) {
        rdcon->vec.impl = cache->vector.impl; cache->vector.impl = nullptr;
        rdt_vector_set_target(&rdcon->vec, (uint32_t*)uicon->surface->pixels,
            uicon->surface->width, uicon->surface->height, uicon->surface->width);
        rdt_vector_set_tile_offset_x(&rdcon->vec, 0); rdt_vector_set_tile_offset_y(&rdcon->vec, 0);
    } else {
        rdt_vector_init(&rdcon->vec, (uint32_t*)uicon->surface->pixels,
            uicon->surface->width, uicon->surface->height, uicon->surface->width);
    }
    rdcon->transform = rdt_matrix_identity();
    rdcon->has_transform = false;
    rdcon->raster_scale = ui_context_raster_scale(uicon);
    // retire changed generations before retained ancestors can bypass media traversal.
    if (uicon->document) {
        scene3d_prepare_document(uicon->document,uicon,rdcon->raster_scale);
        radiant_canvas_prepare_document(uicon->document, ui_context_gpu_compositor(uicon));
    }

    FontProp* default_font = view_tree->html_version == HTML5 ? &uicon->default_font : &uicon->legacy_default_font;
    setup_font(uicon, &rdcon->font, default_font);
    rdcon->block.clip = {0, 0, (float)uicon->surface->width, (float)uicon->surface->height};
    rdcon->color.c = 0xFF000000;
}

static void render_output_cleanup_context(RasterRenderContext* rdcon) {
    rdcon->content_bounds_cache = nullptr;
    if (rdcon->paint_list) {
        lam::Temp<PaintList> owned(rdcon->paint_list);  // this context created its paint list
        paint_list_destroy(rdcon->paint_list);
        rdcon->paint_list->~PaintList();
        rdcon->paint_list = nullptr;
    }
#ifndef NDEBUG
    size_t live_scratch = scratch_live_count(&rdcon->scratch);
    if (live_scratch) log_error("[SCRATCH_PASS_EXIT] render pass ended with %zu live scratch blocks", live_scratch);
#endif
    scratch_release(&rdcon->scratch);
    rdt_vector_destroy(&rdcon->vec);
}

RenderFrameScope::RenderFrameScope(RasterRenderContext* r, UiContext* uicon, ViewTree* view_tree,
                                   RenderProfiler* profiler, bool reuse_recording)
    : rdcon(r), display_list{}, storage_owner(nullptr), active_list(nullptr),
      context_active(false), display_list_active(false) {
    if (!rdcon || !view_tree) return;
    bool nested = view_tree->render_list_in_use;
    if (!nested && !view_tree->render_frame_cache) {
        RenderFrameCache* cache = (RenderFrameCache*)mem_calloc(1, sizeof(RenderFrameCache), MEM_CAT_RENDER);
        if (cache) { new (cache) RenderFrameCache(); view_tree->render_frame_cache = lam::own(cache); }
    }
    RenderFrameCache* cache = nested ? nullptr : view_tree->render_frame_cache.get();
    if (!reuse_recording && cache) {
        render_frame_cache_invalidate(cache);
        if (view_tree->render_list) dl_clear(view_tree->render_list);
    }
    Arena* scratch_backing = nested ? mem_arena_create(view_tree->mem_ctx, MEM_ROLE_RENDER,
        "render.nested_scratch") : view_tree->render_scratch_arena;
    render_output_init_context(rdcon, uicon, view_tree, profiler, scratch_backing, cache);
    rdcon->content_bounds_cache = &content_bounds;
    context_active = true;
    if (!view_tree->render_list_in_use) {
        if (!view_tree->render_list) {
            DisplayList* cached = (DisplayList*)mem_alloc(sizeof(DisplayList), MEM_CAT_RENDER);
            if (cached) {
                new (cached) DisplayList();
                dl_init(cached, view_tree->display_list_arena);
                cached->shared_array_reuse_budget = RENDER_FRAME_SHARED_ARRAY_BUDGET;
                view_tree->render_list = lam::own(cached);
            }
        }
        if (view_tree->render_list) {
            storage_owner = lam::up(view_tree);
            view_tree->render_list_in_use = true;
            active_list = lam::up(view_tree->render_list.get());
        }
    }
    if (!active_list) {
        // nested frames own both scratch stacks; a null backing arena cannot store gradient/clip payloads.
        Arena* list_arena = mem_arena_create(view_tree->mem_ctx, MEM_ROLE_RENDER, "render.nested_list");
        if (!nested) {
            // a failed cache allocation also needs a privately owned scratch stack.
            scratch_backing = mem_arena_create(view_tree->mem_ctx, MEM_ROLE_RENDER, "render.nested_scratch");
            scratch_release(&rdcon->scratch);
            mem_scratch_init(nullptr, &rdcon->scratch, scratch_backing, MEM_ROLE_RENDER, "render.nested_scratch");
        }
        dl_init(&display_list, list_arena);
        if (!list_arena || !scratch_backing) rdcon->paint_failed = true;
        active_list = lam::up(&display_list);
    }
    display_list_active = true;
    rdcon->dl = active_list;
}

RenderFrameScope::~RenderFrameScope() {
    if (content_bounds) hashmap_free(content_bounds);
    if (memtrack_get_pressure_level() >= MEM_PRESSURE_HIGH) preserved_commands = -1;
    Arena* nested_scratch = context_active && !storage_owner ? rdcon->scratch.arena : nullptr;
    if (display_list_active && storage_owner) {
        size_t used = active_list->size();
        if (preserved_commands >= 0) dl_truncate(active_list, preserved_commands);
        else dl_clear(active_list);
        // a small job following a large one returns excess idle command storage.
        if (preserved_commands < 0 && (memtrack_get_pressure_level() >= MEM_PRESSURE_HIGH ||
            (active_list->capacity() > DL_INITIAL_CAPACITY && used < active_list->capacity() / 4))
            ) active_list->lam::ArrayList<DisplayItem>::release();
        RenderFrameCache* cache = storage_owner->render_frame_cache.get();
        if (cache && memtrack_get_pressure_level() < MEM_PRESSURE_HIGH) {
            rdt_vector_flush_batch(&rdcon->vec);
            cache->vector.impl = rdcon->vec.impl; rdcon->vec.impl = nullptr;
        }
        if (cache && preserved_commands < 0) render_frame_cache_invalidate(cache);
        storage_owner->render_list_in_use = false;
    } else if (display_list_active) {
        Arena* nested_list = display_list.arena.arena;
        dl_destroy(&display_list);
        if (nested_list) mem_arena_destroy(nested_list);
    }
    if (context_active) render_output_cleanup_context(rdcon);
    if (nested_scratch) mem_arena_destroy(nested_scratch);
}

static uint32_t render_output_canvas_background(View* root_view) {
    return render_document_output_background(root_view).c;
}

static RenderOutputClearResult render_output_clear_surface(RasterRenderContext* rdcon, ViewTree* view_tree,
                                                           DocState* state, uint32_t canvas_bg) {
    RenderOutputClearResult result = {};
    if (!rdcon || !rdcon->ui_context || !rdcon->ui_context->surface || !view_tree) {
        return result;
    }

    bool force_full = state && state->is_dirty;
    if (!force_full && state && !state->dirty_tracker.full_repaint &&
        dirty_has_regions(&state->dirty_tracker)) {
        DirtyRect* dr = state->dirty_tracker.dirty_list;
        float scale = rdcon->raster_scale;
        while (dr) {
            Rect dirty_rect = {dr->x * scale, dr->y * scale, dr->width * scale, dr->height * scale};
            RasterPaintContext raster = raster_paint_context(rdcon->ui_context->surface, &rdcon->block.clip, nullptr, 0);
            raster_fill_rect(&raster, &dirty_rect, canvas_bg);
            dr = dr->next;
        }

        rdcon->dirty_tracker = lam::up(&state->dirty_tracker);
        Bound dirty_bounds = {};
        dirty_tracker_bounds(&state->dirty_tracker, &dirty_bounds, 1.0f);
        rdcon->dirty_union = dirty_bounds;
        rdcon->has_dirty_union = true;
        result.selective = true;
        result.replay_dirty = &state->dirty_tracker;
        return result;
    }

    RasterPaintContext raster = raster_paint_context(rdcon->ui_context->surface, &rdcon->block.clip, nullptr, 0);
    raster_fill_rect(&raster, NULL, canvas_bg);
    return result;
}

static void render_output_render_view_tree(RasterRenderContext* rdcon, ViewTree* view_tree) {
    if (!rdcon || !view_tree) {
        return;
    }

    render_raster_view_tree(rdcon, view_tree);
}

// A filter needs source pixels from neighboring partitions. Record its footprint once,
// then walk backwards so a later blur includes the input of any earlier blur it reads.
struct RenderReplaySamples {
    struct Effect { Bound output; float support; };
    lam::ArrayList<Effect> effects{MEM_CAT_RENDER, 0};

    bool collect(const ValidatedDisplayList& recording) {
        if (!recording.content().samples_neighbors) return true;
        DisplayListCursor cursor(recording.get());
        while (const DisplayItem* item = cursor.next()) {
            float support = 0.0f;
            if (item->op == DL_APPLY_FILTER) {
                const FilterProp* filter = item->apply_filter.filter;
                for (const FilterFunction* fn = filter ? filter->functions.get() : nullptr; fn; fn = fn->next) {
                    if (fn->type == FILTER_BLUR) {
                        support += render_filter_blur_support(fn->params.blur_radius);
                    } else if (fn->type == FILTER_DROP_SHADOW) {
                        const auto& shadow = fn->params.drop_shadow;
                        support += fmaxf(fabsf(shadow.offset_x), fabsf(shadow.offset_y)) +
                            3.0f * render_box_blur_half_width(shadow.blur_radius);
                    }
                }
            } else if (item->op == DL_BOX_BLUR_REGION || item->op == DL_BOX_BLUR_INSET) {
                float radius = item->op == DL_BOX_BLUR_REGION
                    ? item->box_blur_region.blur_radius : item->box_blur_inset.blur_radius;
                support = 3.0f * render_box_blur_half_width(radius);
            }
            if (support <= 0.0f) continue;
            Bound output = {item->bounds[0], item->bounds[1],
                item->bounds[0] + item->bounds[2], item->bounds[1] + item->bounds[3]};
            if (!effects.append({output, ceilf(support)})) return false;
        }
        return !cursor.failed;
    }

    bool prepare(TileJob& job, int columns, int rows) const {
        if (!effects.size()) return true;
        const Tile& tile = *job.tile;
        Bound input = {tile.x, tile.y, tile.x + tile.w, tile.y + tile.h};
        for (size_t i = effects.size(); i > 0; --i) {
            const Effect& effect = effects[i - 1];
            if (!view_geometry_bounds_intersect(input, effect.output)) continue;
            float pad = effect.support;
            input.left = fminf(input.left, fmaxf(input.left, effect.output.left) - pad);
            input.top = fminf(input.top, fmaxf(input.top, effect.output.top) - pad);
            input.right = fmaxf(input.right, fminf(input.right, effect.output.right) + pad);
            input.bottom = fmaxf(input.bottom, fminf(input.bottom, effect.output.bottom) + pad);
        }
        // even origins preserve half-pixel image rounding. Keep the antialias margin
        // on damage tiles, including margins already outside the page.
        input.left = fmaxf(fminf(tile.x, 0.0f), floorf(input.left * 0.5f) * 2.0f);
        input.top = fmaxf(fminf(tile.y, 0.0f), floorf(input.top * 0.5f) * 2.0f);
        input.right = fminf(fmaxf(tile.x + tile.w, (float)columns), input.right);
        input.bottom = fminf(fmaxf(tile.y + tile.h, (float)rows), input.bottom);
        if (input.left == tile.x && input.top == tile.y &&
                input.right == tile.x + tile.w && input.bottom == tile.y + tile.h) return true;
        return dl_effect_bounds_to_region(&input, &job.sample);
    }
};

int render_output_dispatch_tiles(const ValidatedDisplayList& recording, TileJob* jobs,
                                        int count, const ImageSurface* page) {
    RenderReplaySamples samples;
    if (!samples.collect(recording)) return 0;
    for (int i = 0; i < count; i++)
        if (!samples.prepare(jobs[i], page->width, page->height)) return 0;
    if (count == 1 && render_output_thread_count() == 1) {
        WorkerState local = {};
        local.init(jobs->tile);
        bool done = local.initialized && render_replay_tile_job(jobs, &local.vec, &local.scratch);
        local.destroy();
        return done ? 1 : 0;
    }
    return render_output_dispatch_jobs(jobs, count);
}

// The tile that replays the pixel box [x0, x1) x [y0, y1) on its own, with a margin so a culled
// neighbour's antialiased fringe still lands. Its origin is even: ThorVG places a merely shifted image
// at nearbyint() of its offset, which rounds halves to even, so only an even shift of the origin places
// a half-pixel image where a whole replay does.
IRect render_output_region_tile(int x0, int y0, int x1, int y1) {
    const int margin = 4;
    int left = x0 - margin, top = y0 - margin;
    left -= left & 1;
    top -= top & 1;
    return {left, top, x1 + margin - left, y1 + margin - top};
}

static RenderOutputReplayResult render_output_replay_display_list(RasterRenderContext* rdcon,
                                                                  const ValidatedDisplayList& recording,
                                                                  uint32_t canvas_bg,
                                                                  DirtyTracker* replay_dirty) {
    RenderOutputReplayResult result = {};
    result.status = REPLAY_FAILED;
    result.thread_count = 1;
    DisplayList* display_list = recording.get();
    if (!rdcon || !display_list || !rdcon->ui_context || !rdcon->ui_context->surface) {
        return result;
    }

    rdcon->dl = nullptr;

    int render_threads = render_output_thread_count();
    int item_count = dl_item_count(display_list);
    if (!item_count) {
        result.status = REPLAY_EMPTY;
        return result;
    }
    // the sole caller validates document and overlay streams before this read-only replay.
    if (!replay_dirty && render_threads != 1 && item_count > 0 && !recording.content().has_glyphs) {
        ImageSurface* surface = rdcon->ui_context->surface;
        TileGrid grid;
        tile_grid_init(&grid, surface->width, surface->height, rdcon->raster_scale);
        if (grid.total <= 0) {
            log_error("[RENDER] tile grid initialization failed for %dx%d surface",
                      surface->width, surface->height);
            return result;
        }
        tile_grid_clear(&grid, canvas_bg);

        // Render jobs are frame-scoped; scratch allocation prevents queue storage from outliving dispatch.
        ScratchScope jobs_scope(&rdcon->scratch);
        TileJob* jobs = jobs_scope.array_zero<TileJob>((size_t)grid.total);
        if (!jobs) {
            log_error("[RENDER] failed to allocate %d tile jobs", grid.total);
            tile_grid_destroy(&grid);
            return result;
        }
        for (int i = 0; i < grid.total; i++) {
            jobs[i].tile = lam::up(&grid.tiles[i]);
            jobs[i].display_list = lam::up(display_list);
            jobs[i].raster_scale = rdcon->raster_scale;
            jobs[i].bg_color = canvas_bg;
        }

        result.thread_count = render_output_dispatch_tiles(recording, jobs, grid.total, surface);
        if (!result.thread_count) { tile_grid_destroy(&grid); return result; }
        tile_grid_composite(&grid, surface);

        result.status = REPLAY_COMPLETED;
        result.tiled = true;
        result.tile_count = grid.total;

        jobs_scope.end();
        tile_grid_destroy(&grid);
        return result;
    }

    dl_replay_validated(recording, &rdcon->vec, rdcon->ui_context->surface,
              &rdcon->block.clip, &rdcon->scratch, rdcon->raster_scale, replay_dirty);
    if (!rdcon->vec.failed) result.status = REPLAY_COMPLETED;
    return result;
}

// Replays one region (device px) as a single tile and copies it into the surface. The tile's
// own edges clip the drawing, so the region's pixels match a full replay exactly; a dirty-clip
// replay instead blends through a vector clip mask, which shifts repeating-gradient phase and
// rounding inside the region (Radiant_Design_Animation_Repaint §3 A2). A local worker
// uses the same input and output rectangles in single-threaded mode.
static bool render_output_replay_region(RasterRenderContext* rdcon, const ValidatedDisplayList& recording,
                                        uint32_t canvas_bg, Bound region) {
    ImageSurface* surface = rdcon->ui_context->surface;
    int x0 = (int)fmaxf(0.0f, floorf(region.left)); // INT_CAST_OK: pixel index
    int y0 = (int)fmaxf(0.0f, floorf(region.top)); // INT_CAST_OK: pixel index
    int x1 = (int)fminf((float)surface->width, ceilf(region.right)); // INT_CAST_OK: pixel index
    int y1 = (int)fminf((float)surface->height, ceilf(region.bottom)); // INT_CAST_OK: pixel index
    if (x1 <= x0 || y1 <= y0) return true;
    // the tile culls items by their recorded bounds, so it replays a margin and copies back only the region
    IRect area = render_output_region_tile(x0, y0, x1, y1);
    int tx0 = area.x, ty0 = area.y, w = area.w, h = area.h;
    uint32_t* pixels = (uint32_t*)mem_alloc((size_t)w * (size_t)h * sizeof(uint32_t), MEM_CAT_RENDER);
    if (!pixels) return false;
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) pixels[i] = canvas_bg;
    Tile tile = {};
    tile.x = (float)tx0; tile.y = (float)ty0; tile.w = (float)w; tile.h = (float)h;
    tile.pixels = lam::up(pixels);
    tile.pixel_w = w; tile.pixel_h = h; tile.stride = w;
    TileJob job = {};
    job.tile = lam::up(&tile);
    job.display_list = lam::up(recording.get());
    job.raster_scale = rdcon->raster_scale;
    job.bg_color = canvas_bg;
    bool done = render_output_dispatch_tiles(recording, &job, 1, surface) > 0;
    if (done) {
        for (int y = y0; y < y1; y++) {
            memcpy((uint8_t*)surface->pixels + (size_t)(y - surface->tile_offset_y) * surface->pitch + (size_t)x0 * 4,
                pixels + (size_t)(y - ty0) * w + (x0 - tx0), (size_t)(x1 - x0) * 4);
        }
    }
    mem_free(pixels);
    return done;
}

bool render_output_save_surface(ImageSurface* surface, const char* output_file,
        RenderOutputKind kind, int quality, bool new_file) {
    if (!surface || !output_file) {
        return false;
    }

    if (kind == RENDER_OUTPUT_JPEG) {
        return save_surface_to_jpeg(surface, output_file, quality > 0 ? quality : 85);
    } else {
        StrBuf* encoded = render_encode_surface_png(surface);
        bool ok = encoded && (new_file
            ? write_binary_file_atomic_new(output_file, encoded->str, encoded->length)
            : write_binary_file(output_file, encoded->str, encoded->length)) == 0;
        if (encoded) strbuf_free(encoded);
        return ok;
    }
}

// the document may be retained only after replay, output and overlay restoration succeed.
struct RasterFrameJob {
    RasterRenderContext& rdcon;
    RenderFrameScope& frame;
    UiContext* uicon;
    ViewTree* view_tree;
    RenderOutputTarget* target;
    DisplayList& display_list = *frame.list();
    DocState* state = uicon->document ? (DocState*)uicon->document->state : nullptr;
    RenderFrameCache* cache = nullptr;
    RenderFrameKey key = {};
    uint32_t canvas_bg = 0;
    RenderOutputClearResult clear_result = {};
    RenderCompositorFrame compositor_frame = {};
    RenderOutputReplayResult replay_result = {};
    ValidatedDisplayList document_recording = {}, replay_recording = {};
    int document_commands = 0;
    bool presentation = false, selective = false, compositing = false, page_partial = false;
    bool can_retain = false, reused = false, complete_recording = false, resources_captured = false;
    struct CapturedResources {
        DisplayResourceSummary* value = nullptr;
        DisplayList commands;
        ~CapturedResources() { dl_destroy(&commands); dl_resource_summary_destroy(value); }
    } captured_resources;

    void prepare();
    bool record_document();
    bool append_overlays();
    void capture();
    bool replay();
    void publish();
    int run(RenderPipelineMeasurement& measurement, uint64_t t_start);
};

void RasterFrameJob::prepare() {
    // image compositions request alpha explicitly; document exports retain their opaque default.
    canvas_bg = target->transparent_background
        ? render_document_canvas_background(view_tree->root).c
        : render_output_canvas_background(view_tree->root);
    bool window_frame = target->kind == RENDER_OUTPUT_SCREEN && !target->output_file;
    // a composited page surface omits its GPU viewports and upper segments, so a later
    // partial CPU replay cannot retain its undamaged pixels.
    if (window_frame && state && uicon->compositor && uicon->compositor->count &&
        !state->is_dirty && !state->dirty_tracker.full_repaint &&
        (state->presentation_damage.pending || dirty_has_regions(&state->dirty_tracker)))
        state->dirty_tracker.full_repaint = true;
    // A presentation-only frame (paint-only commit, §3 A1 of Radiant_Design_Animation_Repaint)
    // records before it clears: its damage includes the new bounds the recording reveals,
    // and the recording itself must see the whole tree, not just the old bounds.
    presentation = state && !target->output_file && state->presentation_damage.pending &&
        !state->is_dirty && !state->dirty_tracker.full_repaint;
    if (!presentation) clear_result = render_output_clear_surface(&rdcon, view_tree, state, canvas_bg);
    selective = clear_result.selective;
    // A full live-window frame may cut up to four native viewports out of the page for the GPU presenter
    // (vibe/radiant/Radiant_Design_GPU_Compositor.md); every other window frame presents the page alone.
    if (window_frame && uicon->compositor) uicon->compositor->count = 0;
    compositor_frame.list = &display_list;
    compositing = window_frame && !presentation && !selective && ui_context_gpu_compositor(uicon);
    if (compositing) rdcon.compositor = lam::up(&compositor_frame);

    cache = frame.storage_owner ? view_tree->render_frame_cache.get() : nullptr;
    // Documents with native producers never retain (render_frame_can_retain); a frame that cuts a viewport
    // anyway keeps its recording to itself below, since the recording omits that viewport's pixels.
    can_retain = cache && !target->coarse_text && !selective && !presentation && render_frame_can_retain(uicon);
    key = render_frame_key(uicon, view_tree, canvas_bg, target->transparent_background);
    // a filter may read a sibling outside the damage. keep the output union for replay,
    // but record all possible contributors until a local-only frame is established.
    if (selective && (!cache || !cache->local_damage || cache->damage_style_epoch != key.style_content_epoch)) {
        rdcon.has_dirty_union = false;
        rdcon.dirty_tracker = nullptr;
    }
    reused = can_retain && cache->valid && cache->recording.get() == &display_list &&
        render_frame_key_equal(cache->key, key) &&
        dl_resource_summary_current(cache->resources, key.generations[6], key.generations[1]);
    if (cache) cache->valid = false; // only a completed render can publish another reusable recording.
    if (!reused) {
        if (cache) render_frame_cache_invalidate(cache);
        dl_clear(&display_list);
    }
    else RENDER_METRIC_ADD(full_frame_reuses, 1);

    retained_dl_cache_begin_frame(rdcon.retained_dl_cache);
    if (state && !target->output_file) {
        // every screen recording refreshes the tracked elements' painted bounds
        presentation_damage_frame_begin(&state->presentation_damage);
        rdcon.presentation_damage = lam::up(&state->presentation_damage);
        rdcon.presentation_damage_list = lam::up((const DisplayList*)&display_list);
    }
}

bool RasterFrameJob::record_document() {
    if (!reused) {
        rdcon.document_list = lam::up(&display_list);
        render_output_render_view_tree(&rdcon, view_tree);
        rdcon.document_list = nullptr;
    }
    document_commands = display_list.item_count();
    return !rdcon.paint_failed;
}

bool RasterFrameJob::append_overlays() {
    // validate the document prefix and overlay suffix in the same profiling phase.
    if (reused) document_recording = cache->recording;
    else if (!dl_validate_recording(&display_list, document_commands, &document_recording,
            "render_output_document")) return false;
    if (state) render_ui_overlays(&rdcon, state);
    if (rdcon.paint_failed) return false;
    if (!dl_validate_append(&display_list, &document_recording, &replay_recording, "render_output_overlays")) {
        return false;
    }
    if (state && !target->output_file) {
        bool regions = presentation_damage_frame_end(state, uicon->document, rdcon.raster_scale, presentation);
        if (presentation) {
            // video blits after replay and an unbounded plane have no region: repaint in full
            if (!regions || replay_recording.content().has_video) state->dirty_tracker.full_repaint = true;
            if (!state->dirty_tracker.full_repaint && !dirty_has_regions(&state->dirty_tracker)) {
                // nothing changed on screen (an idle paint-layer capture frame): keep every pixel
                clear_result = {};
                clear_result.selective = true;
                rdcon.dirty_union = {};
                rdcon.has_dirty_union = true;
            } else {
                clear_result = render_output_clear_surface(&rdcon, view_tree, state, canvas_bg);
            }
            selective = clear_result.selective;
            state->presentation_damage.last_selective = selective;
            state->presentation_damage.last_union = selective ? rdcon.dirty_union : Bound{};
            if (selective) {
                float share = (rdcon.dirty_union.right - rdcon.dirty_union.left) *
                    (rdcon.dirty_union.bottom - rdcon.dirty_union.top) /
                    fmaxf(1.0f, uicon->viewport_width * uicon->viewport_height);
                log_info("[PRESENTATION_DAMAGE] union=(%.1f,%.1f,%.1f,%.1f) share=%.3f",
                    rdcon.dirty_union.left, rdcon.dirty_union.top, rdcon.dirty_union.right,
                    rdcon.dirty_union.bottom, share);
            }
        }
    }
    rdcon.presentation_damage = nullptr;
    return true;
}

void RasterFrameJob::capture() {
    // a live window composites by default, but only a frame that cut a viewport has an incomplete recording
    complete_recording = !compositor_frame.count;
    if (!reused && complete_recording) {
        if (can_retain && !rdcon.has_foreign_paint_dependencies && !rdcon.svg_capture_pending)
            resources_captured = retained_dl_cache_capture_resources(rdcon.retained_dl_cache,
                &display_list, document_commands, &captured_resources.value, &captured_resources.commands);
        else retained_dl_cache_capture(rdcon.retained_dl_cache, &display_list);
    }
}

bool RasterFrameJob::replay() {
    replay_result.thread_count = 1;
    float region_scale = rdcon.raster_scale > 0.0f ? rdcon.raster_scale : 1.0f;
    // serial dirty clipping would filter previously composited pixels a second time.
    bool region = selective && (presentation || replay_recording.content().samples_neighbors);
    if (region && !render_output_replay_region(&rdcon, replay_recording,
        canvas_bg, {rdcon.dirty_union.left * region_scale, rdcon.dirty_union.top * region_scale,
                    rdcon.dirty_union.right * region_scale, rdcon.dirty_union.bottom * region_scale})) return false;
    if (region) replay_result.status = REPLAY_COMPLETED;
    else if (compositing)
        replay_result.status = render_compositor_replay(rdcon, replay_recording, canvas_bg, compositor_frame, page_partial);
    rdcon.compositor = nullptr;
    if (replay_result.status == REPLAY_NOT_SELECTED)
        replay_result = render_output_replay_display_list(&rdcon, replay_recording, canvas_bg, clear_result.replay_dirty);
    // only a completed replay can consume damage or publish a frame.
    return !rdcon.vec.failed &&
        (replay_result.status == REPLAY_COMPLETED || replay_result.status == REPLAY_EMPTY);
}

void RasterFrameJob::publish() {
    doc_state_clear_video_frame_pending(state);
    if (state) doc_state_clear_render_flags(state);
    if (cache && (!selective || !rdcon.has_dirty_union || replay_recording.content().samples_neighbors)) {
        cache->local_damage = complete_recording && !replay_recording.content().samples_neighbors;
        cache->damage_style_epoch = key.style_content_epoch;
    }
    // only successful complete observations replace the previous document's pending set.
    if (frame.storage_owner && !reused && !selective && !presentation && complete_recording)
        render_svg_layers_commit(uicon->document, rdcon.svg_capture_pending);
    // overlays always record afresh; retain only document commands with independently owned payloads.
    bool same_key = (can_retain || render_pipeline_metrics) &&
        render_frame_key_equal(key, render_frame_key(uicon, view_tree, canvas_bg, target->transparent_background));
    if (render_pipeline_metrics) {
        log_notice("[RENDER_RECORDING] eligible=%d foreign=%d pending_layers=%d key_changed=%d",
            can_retain, rdcon.has_foreign_paint_dependencies, render_svg_layers_pending(uicon->document),
            !same_key);
    }
    if (can_retain && complete_recording && !rdcon.has_foreign_paint_dependencies &&
        same_key && !render_svg_layers_pending(uicon->document)) {
        dl_trim_empty_arena(&display_list);
        size_t proposed_bytes = 0;
        size_t arena_bytes = arena_total_allocated(display_list.arena.arena);
        size_t summary_bytes = dl_resource_summary_bytes(captured_resources.value);
        size_t reusable_arrays = captured_resources.commands.shared_arrays ? 0 :
            dl_shared_array_reuse_bytes(&display_list);
        // a shared graph can exceed frame admission even when the flat recording fits; check before retirement.
        if (!reused && resources_captured && captured_resources.commands.size() < display_list.size() &&
            render_frame_recording_bytes(&captured_resources.commands, true, &proposed_bytes) &&
            proposed_bytes <= RENDER_FRAME_RECORDING_BUDGET &&
            arena_bytes <= RENDER_FRAME_RECORDING_BUDGET - proposed_bytes &&
            summary_bytes <= RENDER_FRAME_RECORDING_BUDGET - proposed_bytes - arena_bytes &&
            reusable_arrays <= RENDER_FRAME_RECORDING_BUDGET - proposed_bytes - arena_bytes - summary_bytes &&
            dl_adopt_recording(&display_list, &captured_resources.commands, &document_recording,
                "render_output_shared_document")) {
            document_commands = display_list.item_count();
            dl_trim_empty_arena(&display_list);
            RENDER_METRIC_ADD(frame_chunk_recordings, 1);
        }
        size_t recording_bytes = 0;
        bool retainable = render_frame_recording_bytes(&display_list, !reused, &recording_bytes);
        if (!reused && retainable && recording_bytes <= RENDER_FRAME_RECORDING_BUDGET) {
            DisplayResourceSummary* resources = nullptr;
            if (resources_captured) {
                // capture already copied document dependencies; overlays never enter the frame snapshot.
                resources = captured_resources.value;
                captured_resources.value = nullptr;
                if (dl_resource_summary_bytes(resources) > RENDER_FRAME_RECORDING_BUDGET - recording_bytes) {
                    // flat recording order may coalesce repeated stamps into a smaller allocation.
                    dl_resource_summary_destroy(resources); resources = nullptr; resources_captured = false;
                }
            }
            if (!resources_captured) retainable = dl_resource_summary_capture(&display_list, &resources,
                RENDER_FRAME_RECORDING_BUDGET - recording_bytes);
            cache->resources = lam::own(resources);
            recording_bytes += dl_resource_summary_bytes(resources);
        }
        if (render_pipeline_metrics)
            log_notice("[RENDER_RECORDING] bytes=%zu arena_used=%zu arena_reserved=%zu retainable=%d reused=%d",
                recording_bytes, arena_total_used(display_list.arena.arena),
                arena_total_allocated(display_list.arena.arena), retainable, reused);
        if (retainable && (reused || recording_bytes <= RENDER_FRAME_RECORDING_BUDGET)) {
            cache->recording = document_recording;
            cache->key = key; cache->valid = true;
            frame.preserved_commands = document_commands;
        }
    }
}

int RasterFrameJob::run(RenderPipelineMeasurement& measurement, uint64_t t_start) {
    prepare();
    uint64_t t_init = time_now_ns();
    measurement.checkpoint("setup_clear");
    if (!record_document()) return 1;
    uint64_t t_render = time_now_ns();
    measurement.checkpoint("record_lower");
    log_info("[TIMING] render_block_view (record): %.1fms, %d display list items",
             time_elapsed_ms_f(t_init, t_render), dl_item_count(&display_list));
    render_profiler_log(rdcon.profiler);

    double render_ms = time_elapsed_ms_f(t_init, t_render);
    render_profiler_write_record_stderr(render_ms, uicon->surface->width,
        uicon->surface->height, dl_item_count(&display_list));
    render_profiler_write_counters_stderr(rdcon.profiler);

    RenderOverlayRecordingScope overlays(&display_list);
    if (!append_overlays()) return 1;
    uint64_t t_capture = time_now_ns();
    measurement.checkpoint("overlays_validate");
    capture();
    uint64_t t_captured = time_now_ns();
    measurement.checkpoint("retained_capture");
    if (render_pipeline_metrics) {
        log_notice("[RENDER_METRICS] setup_ms=%.3f record_ms=%.3f overlays_validate_ms=%.3f retained_capture_ms=%.3f command_size=%zu command_count=%zu command_capacity_bytes=%zu paint_capacity_bytes=%zu",
            time_elapsed_ms_f(t_start, t_init), render_ms, time_elapsed_ms_f(t_render, t_capture),
            time_elapsed_ms_f(t_capture, t_captured), sizeof(DisplayItem), display_list.size(),
            display_list.capacity() * sizeof(DisplayItem), rdcon.paint_list->capacity() * sizeof(PaintCmd));
    }

    uint64_t t_replay_start = time_now_ns();

    int item_count = dl_item_count(&display_list);
    if (!replay()) return 1;
    uint64_t t_replay_end = time_now_ns();
    measurement.checkpoint("replay");
    double replay_ms = time_elapsed_ms_f(t_replay_start, t_replay_end);
    if (replay_result.tiled) {
        log_info("[TIMING] dl_replay_tiled: %.1fms (%d items, %d tiles, %d threads)",
                 replay_ms, item_count, replay_result.tile_count, replay_result.thread_count);
        render_profiler_write_tiled_replay_stderr(replay_ms, item_count,
            replay_result.tile_count, replay_result.thread_count);
    } else {
        log_info("[TIMING] dl_replay: %.1fms (%d items)",
                 replay_ms, item_count);
        render_profiler_write_replay_stderr(replay_ms, item_count);
    }

    // selective non-video frames upload their replay damage; media still selects a full repaint.
    if (selective && !target->output_file && !replay_recording.content().has_video) {
        float s = rdcon.raster_scale > 0.0f ? rdcon.raster_scale : 1.0f;
        ui_context_add_present_damage(uicon, {rdcon.dirty_union.left * s, rdcon.dirty_union.top * s,
                                              rdcon.dirty_union.right * s, rdcon.dirty_union.bottom * s});
    } else if (!page_partial) {
        // a composited page keeps its upload to the damage the segment diff added
        uicon->present_partial = false;
    }

    uint64_t t_sync = time_now_ns();
    measurement.checkpoint("media_trace");
    log_info("[TIMING] render complete: %.1fms", time_elapsed_ms_f(t_render, t_sync));
    render_profiler_emit_event(rdcon.profiler, uicon, state, render_ms, replay_ms,
        time_elapsed_ms_f(t_start, t_sync), item_count, selective,
        replay_result.tiled, replay_result.tile_count, replay_result.thread_count);
    RenderPathTrace trace = {};
    trace.target = lam::up(render_output_path_trace_target(target->kind));
    trace.replay_mode = lam::up(replay_result.tiled ? "display_list_tiled" : "display_list_single");
    trace.display_list_recorded = true;
    trace.paint_ir_enabled = rdcon.paint_list != nullptr;
    trace.selective = selective;
    trace.tiled_replay = replay_result.tiled;
    trace.large_tiled_export = false;
    trace.display_list_items = item_count;
    trace.tile_count = replay_result.tile_count;
    trace.thread_count = replay_result.thread_count;
    trace.surface_width = uicon->surface ? uicon->surface->width : 0;
    trace.surface_height = uicon->surface ? uicon->surface->height : 0;
    render_output_trace_backend_caps(&trace, render_backend_get_caps(&rdcon.vec));
    render_output_trace_retained_stats(&trace, rdcon.retained_dl_cache);
    render_profiler_emit_path_trace(rdcon.profiler, uicon, state, &trace);

    // Encoder and write failures must reach procedural callers and CLI exit status.
    if (target->output_file && !render_output_save_surface(rdcon.ui_context->surface, target->output_file,
        target->kind, target->jpeg_quality)) {
        return 1;
    }

    uint64_t t_save = time_now_ns();
    measurement.checkpoint("encode_write");
    if (target->output_file) {
        log_info("[TIMING] save_to_file: %.1fms", time_elapsed_ms_f(t_sync, t_save));
    }

    overlays.restore();
    publish();
    uint64_t t_end = time_now_ns();
    log_info("[TIMING] render_html_doc total: %.1fms%s",
        time_elapsed_ms_f(t_start, t_end), selective ? " (selective)" : "");
    return 0;
}

static int render_output_render_raster_target(UiContext* uicon, ViewTree* view_tree,
                                              RenderOutputTarget* target) {
    RenderPipelineMeasurement measurement;
    uint64_t t_start = time_now_ns();

    if (!uicon || !uicon->surface || !view_tree || !target) {
        log_error("render_output_render_raster_target: invalid render job");
        return 1;
    }

    RenderProfiler profiler;
    render_profiler_reset(&profiler);
    RasterRenderContext rdcon;
    RenderFrameScope frame(&rdcon, uicon, view_tree, &profiler, true);
    if (rdcon.paint_failed || rdcon.vec.failed || !rdcon.vec.impl || !rdcon.paint_list) return 1;
    rdcon.coarse_text = target->coarse_text;
    RasterFrameJob job{rdcon, frame, uicon, view_tree, target};
    return job.run(measurement, t_start);
}

int render_output_render_view_tree_to_target(UiContext* uicon, ViewTree* view_tree,
                                             RenderOutputTarget* target) {
    if (!target) {
        log_error("render_output_render_view_tree_to_target: missing output target");
        return 1;
    }
    // a scroll since the last layout moved sticky boxes (CSS Position 3)
    layout_resolve_scrolled_sticky(view_tree);

    switch (target->kind) {
        case RENDER_OUTPUT_SCREEN:
        case RENDER_OUTPUT_PNG:
        case RENDER_OUTPUT_JPEG:
        case RENDER_OUTPUT_TILED_PNG: {
            if (!uicon || !view_tree) return 1;
            uicon->render_failed = false;
            int status = target->kind == RENDER_OUTPUT_TILED_PNG
                ? (render_output_render_tiled_png(uicon, view_tree, target->output_file,
                    target->width, target->height, target->transparent_background) ? 0 : 1)
                : render_output_render_raster_target(uicon, view_tree, target);
            if (status) {
                uicon->render_failed = true;
                if (uicon->compositor) uicon->compositor->count = 0;
                if (uicon->document && uicon->document->state) doc_state_mark_dirty(uicon->document->state);
            }
            return status;
        }
        case RENDER_OUTPUT_PDF:
        case RENDER_OUTPUT_SVG:
            log_error("render_output_render_view_tree_to_target: PDF/SVG targets require file-level export");
            return 1;
    }

    log_error("render_output_render_view_tree_to_target: unknown output target kind %d", target->kind);
    return 1;
}

/**
 * Render a large output image in horizontal PNG strips.
 *
 * The caller passes the full physical output size. The view tree is walked
 * once to record a single full-page display list; each horizontal strip is then
 * produced by replaying that list through dl_replay_tile() with the strip as the
 * tile region. This is the same record-once / replay-many pipeline used by
 * normal raster output and threaded tiled replay, so strip output matches
 * screen/PNG output instead of diverging through a separate per-strip walk.
 *
 * Streaming rows through the common encoder keeps pixel memory bounded by the strip
 * height rather than the full page height.
 */
struct RenderStripRows {
    DisplayList* display;
    RasterRenderContext* context;
    ImageSurface* recording;
    ImageSurface* tile;
    int width, height, strip_height, tile_y, tile_height;
    uint32_t background;
    RenderReplaySamples samples;
};

static ImageStatus render_output_strip_row(void* user, uint32_t row_index, uint8_t* row, size_t size) {
    RenderStripRows* strips = (RenderStripRows*)user;
    // each strip is replayed once; the common encoder requests rows in ascending order.
    int y = (int)row_index; // INT_CAST_OK: raster row index fits the admitted image dimensions.
    if (!strips->tile || y >= strips->tile_y + strips->tile_height) {
        if (strips->tile && strips->tile != strips->recording) image_surface_destroy(strips->tile);
        strips->tile_y = y;
        strips->tile_height = strips->height - y < strips->strip_height
            ? strips->height - y : strips->strip_height;
        strips->tile = y == 0 ? strips->recording : image_surface_create(strips->width, strips->tile_height);
        if (!strips->tile) return IMAGE_OUT_OF_MEMORY;
        Bound clip = {0, 0, (float)strips->width, (float)strips->tile_height};
        RasterPaintContext raster = raster_paint_context(strips->tile, &clip, nullptr, 0);
        raster_fill_rect(&raster, NULL, strips->background);
        strips->tile->tile_offset_y = 0;
        Tile tile = {};
        tile.y = (float)y;
        tile.w = (float)strips->width;
        tile.h = (float)strips->tile_height;
        tile.pixel_w = strips->width;
        tile.pixel_h = strips->tile_height;
        tile.stride = strips->tile->pitch / 4;
        tile.pixels = lam::up((uint32_t*)strips->tile->pixels);
        TileJob job = {};
        job.tile = lam::up(&tile);
        job.display_list = lam::up(strips->display);
        job.bg_color = strips->background;
        job.alpha_mode = strips->tile->alpha_mode;
        job.raster_scale = strips->context->raster_scale;
        if (!strips->samples.prepare(job, strips->width, strips->height) ||
            !render_replay_tile_job(&job, &strips->context->vec, &strips->context->scratch))
            return IMAGE_OUT_OF_MEMORY;
    }
    const uint8_t* source = (const uint8_t*)strips->tile->pixels + (size_t)(y - strips->tile_y) * strips->tile->pitch;
    if (strips->tile->alpha_mode == IMAGE_ALPHA_STRAIGHT) memcpy(row, source, size);
    else image_unpremultiply_rgba_row(row, source, (size_t)strips->width);
    if (y + 1 == strips->tile_y + strips->tile_height)
        log_info("IMAGE_EXPORT: tile y=%d..%d done", strips->tile_y, y + 1);
    return IMAGE_OK;
}

static bool render_output_render_tiled_png(UiContext* uicon, ViewTree* view_tree,
                                           const char* output_file,
                                           int total_width, int total_height,
                                           bool transparent_background) {
    uint64_t t_start = time_now_ns();

    // physical pixels per strip; overridable for parity testing against normal PNG.
    int TILE_H = 4096;
    if (const char* env = getenv("RADIANT_TILE_STRIP_H")) {
        int v = atoi(env);
        if (v > 0) TILE_H = v;
    }
    if (!output_file || total_width <= 0 || total_height <= 0 || total_width > INT_MAX / 4) return false;
    int tile_count = 1 + (total_height - 1) / TILE_H;
    log_info("render_output_render_tiled_png: %dx%d px -> %s (%d tiles of %d px)",
        total_width, total_height, output_file,
        tile_count, TILE_H);

    uint32_t canvas_bg = transparent_background
        ? render_document_canvas_background(view_tree->root).c
        : render_output_canvas_background(view_tree->root);


    int first_h = total_height < TILE_H ? total_height : TILE_H;

    // Recording surface: render_output_init_context() needs a surface for vector
    // backend setup, but recording never touches its pixels (rdcon.dl is set).
    // Size it to the first strip; the vector backend is rebound per strip below.
    ImageSurface* rec_surf = image_surface_create(total_width, first_h);
    if (!rec_surf) {
        log_error("render_output_render_tiled_png: failed to allocate recording surface %dx%d",
            total_width, first_h);
        return false;
    }

    // the temporary target outlives the frame and its final vector flush, including failed setup.
    struct StripTargetScope {
        UiContext* ui;
        ImageSurface* saved;
        int window_height;
        ~StripTargetScope() {
            image_surface_destroy(ui->surface);
            ui->surface = lam::up(saved);
            ui->window_height = window_height;
        }
    } restore{uicon, uicon->surface, uicon->window_height};
    uicon->surface = lam::up(rec_surf);
    uicon->window_height = first_h;

    RenderProfiler profiler;
    render_profiler_reset(&profiler);
    RasterRenderContext rdcon;
    RenderFrameScope frame(&rdcon, uicon, view_tree, &profiler);
    if (rdcon.paint_failed || !rdcon.paint_list || rdcon.vec.failed || !rdcon.vec.impl) return false;
    DisplayList& display_list = *frame.list();

    // Record the full page once. Use the whole page as the root clip so nothing
    // is culled at record time; per-strip culling happens during replay.
    rdcon.block.clip = {0, 0, (float)total_width, (float)total_height};

    uint64_t t_record_start = time_now_ns();
    render_output_render_view_tree(&rdcon, view_tree);
    rdcon.dl = nullptr;
    uint64_t t_record_end = time_now_ns();
    log_info("[TIMING] render_output_render_tiled_png record: %.1fms, %d display list items",
        time_elapsed_ms_f(t_record_start, t_record_end),
        dl_item_count(&display_list));
    RenderStripRows strips = {&display_list, &rdcon, rec_surf, nullptr,
        total_width, total_height, TILE_H, 0, 0, canvas_bg, {}};
    ValidatedDisplayList recording;
    if (rdcon.paint_failed || rdcon.vec.failed ||
        !dl_validate_recording(&display_list, display_list.item_count(), &recording, "render_output_tiled_png") ||
        !strips.samples.collect(recording)) {
        return false;
    }

    ImageRowSource rows = {render_output_strip_row, &strips, (uint32_t)total_width,
        (uint32_t)total_height, 4, false};
    ImageEncodeOptions options;
    image_encode_options_init(&options, IMAGE_CODEC_PNG);
    ImageError error = {};
    bool complete = image_io_save_rows_path(nullptr, output_file, &rows, &options, &error) == IMAGE_OK;
    if (!complete) log_error("IMAGE_EXPORT: tiled PNG %s: %s", image_status_name(error.code), error.message);
    if (strips.tile && strips.tile != rec_surf) image_surface_destroy(strips.tile);

    DocState* rstate = uicon->document ? uicon->document->state : nullptr;
    RenderPathTrace trace = {};
    trace.target = lam::up("tiled_png");
    trace.replay_mode = lam::up("display_list_strip");
    trace.display_list_recorded = true;
    trace.paint_ir_enabled = rdcon.paint_list != nullptr;
    trace.selective = false;
    trace.tiled_replay = true;
    trace.large_tiled_export = true;
    trace.display_list_items = dl_item_count(&display_list);
    trace.tile_count = tile_count;
    trace.thread_count = 1;
    trace.surface_width = total_width;
    trace.surface_height = total_height;
    render_output_trace_backend_caps(&trace, render_backend_get_caps(&rdcon.vec));
    render_output_trace_retained_stats(&trace, rdcon.retained_dl_cache);
    render_profiler_emit_path_trace(rdcon.profiler, uicon, rstate, &trace);

    uint64_t t_end = time_now_ns();
    log_info("[TIMING] render_output_render_tiled_png total: %.1fms (%dx%d)",
        time_elapsed_ms_f(t_start, t_end), total_width, total_height);
    return complete;
}

void render_html_doc_tiled(UiContext* uicon, ViewTree* view_tree,
                           const char* output_file,
                           int total_width, int total_height) {
    if (!render_output_render_tiled_png(uicon, view_tree, output_file, total_width, total_height))
        uicon->render_failed = true;
}
