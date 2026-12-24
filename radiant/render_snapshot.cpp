// paint and display-list snapshots share scale handling and a private raster target.
#include "render.hpp"
#include "layout.hpp"
#include "layout_paged.hpp"
#include "page_document.hpp"
#include "event.hpp"
#include "render_glyph_run_raster_lower.hpp"
#include "render_effect_raster_fallback.hpp"
#include "lib/base64.h"
#include "lib/file.h"
#include "lib/log.h"
#include "lib/mem_factory.h"
#include "lib/memtrack.h"
#include "lib/hash.h"
#include <math.h>

bool render_paint_raster_resource(PaintList* destination, UiContext* ui, const RenderContext* source,
        void (*painter)(RasterRenderContext*, void*), void* data) {
    if (!destination || !ui || !source || !painter) return false;
    OffscreenRenderArenas arenas;
    if (!arenas.init("render.resource", "render.resource.list", "render.resource.scratch")) return false;
    DisplayList display = {}; dl_init(&display, arenas.list_arena);
    PaintList paint;
    RasterRenderContext raster = {};
    static_cast<RenderContext&>(raster) = *source;
    raster.ui_context = lam::up(ui);
    float density = ui_context_raster_scale(ui);
    raster.raster_scale = density;
    raster.block.x *= density; raster.block.y *= density;
    raster.block.clip = {source->block.clip.left * density, source->block.clip.top * density,
        source->block.clip.right * density, source->block.clip.bottom * density};
    raster.dl = lam::up(&display); raster.paint_list = lam::up(&paint);
    scratch_init(&raster.scratch, arenas.scratch_arena);
    painter(&raster, data);
    Bound ink = dl_content_bounds(&display);
    bool ok = !raster.paint_failed && dl_validate_or_log(&display, "bounded raster resource");
    // A fully clipped painter can retain balanced clip commands without any ink.
    bool has_ink = ink.right > ink.left && ink.bottom > ink.top;
    ImageSurface* image = ok && has_ink
        ? render_display_list_snapshot(&display, mem_context_process(MEM_ROLE_RENDER), ink, density, Color{}) : nullptr;
    if (image) {
        size_t before = destination->size();
        paint_draw_image_resource(destination, image, ink.left / density, ink.top / density,
            (ink.right - ink.left) / density, (ink.bottom - ink.top) / density,
            255, nullptr, image_surface_destroy);
        ok = destination->size() == before + 1;
        if (!ok) image_surface_destroy(image);
    } else if (has_ink) ok = false;
    scratch_release(&raster.scratch); dl_destroy(&display); arenas.destroy();
    return ok;
}

static void render_output_prepare_paint_lowerers() {
    render_svg_inline_register_paint_ir_lowerers();
    paint_ir_register_glyph_run_raster_lowerer(render_glyph_run_raster_lower);
}

bool render_paint_ink_bounds(const PaintList* paint, const RdtMatrix* transform, Bound* bounds) {
    if (!paint || !bounds) return false;
    OffscreenRenderArenas arenas;
    if (!arenas.init("render.paint.ink", "render.paint.ink.list", "render.paint.ink.scratch")) return false;
    DisplayList display = {}; dl_init(&display, arenas.list_arena);
    render_output_prepare_paint_lowerers();
    paint_ir_lower_raster_transformed(paint, &display, transform);
    bool valid = dl_validate_or_log(&display, "render.paint.ink");
    if (valid) *bounds = dl_content_bounds(&display);
    dl_destroy(&display); arenas.destroy();
    return valid;
}

bool render_paint_snapshot(const PaintList* paint, Bound bounds, float viewport_width,
        float viewport_height, float density, ImageSurface** surface, Rect* placement,
        DisplayList* backdrop, const RdtMatrix* transform) {
    if (!surface || !placement) return false;
    *surface = nullptr;
    render_output_prepare_paint_lowerers();
    RenderEffectRasterImage image = {};
    Bound page_clip = {0.0f, 0.0f, viewport_width * density, viewport_height * density};
    if (!render_effect_rasterize_paint_list(paint, backdrop, &bounds, viewport_width,
            viewport_height, false, density, &image, "PDF_SCHEMA_RASTER", transform, &page_clip)) return false;
    *surface = image.surface;
    *placement = {image.x, image.y, image.width, image.height};
    return true;
}

static bool render_display_list_replay_surface(DisplayList* list, MemContext* memory,
        ImageSurface* surface, Bound physical_bounds, float raster_scale, Color backdrop,
        DisplayList* backdrop_list = nullptr) {
    if (!list || !isfinite(raster_scale) || raster_scale <= 0.0f ||
        !isfinite(physical_bounds.left) || !isfinite(physical_bounds.top) ||
        !isfinite(physical_bounds.right) || !isfinite(physical_bounds.bottom) ||
        !surface || !dl_validate_or_log(list, "render_display_list_replay_surface") ||
        (backdrop_list && !dl_validate_or_log(backdrop_list, "render_display_list_snapshot_backdrop"))) return false;
    RasterPaintContext raster = raster_paint_context(surface, nullptr, nullptr, 0);
    raster_fill_rect(&raster, nullptr, render_pixel_premultiply_abgr(backdrop.c));
    RdtVector vec = {};
    rdt_vector_init(&vec, (uint32_t*)surface->pixels, surface->width, surface->height, surface->width);
    if (!vec.impl || vec.failed) { rdt_vector_destroy(&vec); return false; }
    Arena* scratch_arena = mem_arena_create(memory, MEM_ROLE_RENDER, "render.snapshot.scratch");
    if (!scratch_arena) { rdt_vector_destroy(&vec); return false; }
    ScratchArena scratch = {};
    // filters and saved backdrops allocate through scratch; a null backing silently drops both.
    mem_scratch_init(memory, &scratch, scratch_arena, MEM_ROLE_RENDER, "render.snapshot.replay");
    // backdrop capture and foreground are distinct passes; their vector batches cannot merge.
    if (backdrop_list) dl_replay_tile(backdrop_list, &vec, surface, &scratch,
        physical_bounds.left, physical_bounds.top, (float)surface->width, (float)surface->height, raster_scale);
    if (!vec.failed) dl_replay_tile(list, &vec, surface, &scratch, physical_bounds.left, physical_bounds.top,
        (float)surface->width, (float)surface->height, raster_scale);
    rdt_vector_flush_batch(&vec); rdt_vector_destroy(&vec); scratch_release(&scratch);
    mem_arena_destroy(scratch_arena);
    if (vec.failed) return false;
    // encoders and snapshot callers consume straight channels; vector replay writes premultiplied ABGR.
    render_pixel_unpremultiply_row((uint32_t*)surface->pixels, (const uint32_t*)surface->pixels,
        (size_t)surface->width * (size_t)surface->height);
    surface->alpha_mode = IMAGE_ALPHA_STRAIGHT;
    return true;
}

ImageSurface* render_display_list_snapshot(DisplayList* list, MemContext* memory,
        Bound physical_bounds, float raster_scale, Color backdrop) {
    return render_display_list_snapshot_with_backdrop(list, memory, physical_bounds, raster_scale, backdrop, nullptr);
}

ImageSurface* render_display_list_snapshot_with_backdrop(DisplayList* list, MemContext* memory,
        Bound physical_bounds, float raster_scale, Color backdrop, DisplayList* backdrop_list) {
    ImageSurface* surface = render_surface_create_budgeted(memory,
        physical_bounds.right - physical_bounds.left, physical_bounds.bottom - physical_bounds.top);
    if (!surface) return nullptr;
    if (!render_display_list_replay_surface(list, memory, surface, physical_bounds, raster_scale, backdrop, backdrop_list)) {
        image_surface_destroy(surface);
        return nullptr;
    }
    return surface;
}

static bool render_secondary_snapshot_paint(ViewTree* tree, const ViewPageBox* page,
        PaintList* paint, RdtLogicalRect* bounds, const RdtLogicalRect* clip = nullptr) {
    if (!view_tree_model_source_valid(tree) || !tree->model->committed) return false;
    *bounds = page ? RdtLogicalRect{0, 0, page->node.rect.width, page->node.rect.height} : tree->model->root->rect;
    return page ? layout_secondary_paint_page(tree, page, paint) : layout_secondary_paint_root(tree, paint, clip);
}

static bool render_secondary_raster_record(ViewTree* tree, const ViewPageBox* page,
        float scale, const RdtLogicalRect* clip, PaintList* paint, DisplayList* list, RdtLogicalRect* bounds) {
    // replay consumes physical coordinates; apply density once for both snapshots and window previews.
    RdtMatrix density = rdt_matrix_scale(scale, scale);
    paint_push_transform(paint, &density);
    bool ok = render_secondary_snapshot_paint(tree, page, paint, bounds, clip);
    paint_pop_transform(paint);
    if (!ok || !paint_ir_validate_or_log(paint, "secondary raster")) return false;
    render_output_prepare_paint_lowerers();
    paint_ir_lower_raster(paint, list);
    return true;
}

int render_paged_window(UiContext* ui) {
    if (!ui || !ui->surface) return 1;
    if ((!view_tree_model_source_valid(ui->paged_view) || !ui->paged_view->model->committed) &&
        !render_paged_window_compose(ui)) return 1;
    ViewTree* tree = ui->paged_view;
    render_paged_window_scroll(ui, ui->paged_scroll_x, ui->paged_scroll_y);
    float scale = ui->device_scale;
    RdtLogicalRect viewport = {ui->paged_scroll_x, ui->paged_scroll_y, ui->viewport_width, ui->viewport_height};
    OffscreenRenderArenas arenas;
    if (!arenas.init("render.paged.window", "render.paged.window.list", "render.paged.window.scratch")) return 1;
    PaintList paint = {}; paint_list_init(&paint, nullptr);
    DisplayList list = {}; dl_init(&list, arenas.list_arena);
    RdtLogicalRect bounds = {};
    bool ok = render_secondary_raster_record(tree, nullptr, scale, &viewport, &paint, &list, &bounds);
    if (ok) {
        // replay into the existing framebuffer: memory stays bounded by the window, not the book.
        ok = render_display_list_replay_surface(&list, (MemContext*)tree->model->document->services.mem_ctx,
            ui->surface, {viewport.x * scale, viewport.y * scale,
                (viewport.x + viewport.width) * scale, (viewport.y + viewport.height) * scale},
            scale, Color{.c = 0xffd0d0d0});
    }
    dl_destroy(&list); paint_list_destroy(&paint); arenas.destroy();
    return ok ? 0 : 1;
}

static ImageSurface* render_secondary_snapshot(ViewTree* tree, const ViewPageBox* page,
        float raster_scale, Color backdrop) {
    if (!view_tree_model_source_valid(tree) || !tree->model->committed ||
        !isfinite(raster_scale) || raster_scale <= 0.0f) return nullptr;
    OffscreenRenderArenas arenas;
    if (!arenas.init("render.paged.snapshot", "render.paged.snapshot.list", "render.paged.snapshot.scratch")) return nullptr;
    PaintList paint = {}; paint_list_init(&paint, nullptr);
    // SVG stops, dashes and captured metadata must survive recording through replay (D5.5.1).
    DisplayList list = {}; dl_init(&list, arenas.list_arena);
    ImageSurface* surface = nullptr;
    RdtLogicalRect bounds = {};
    if (render_secondary_raster_record(tree, page, raster_scale, nullptr, &paint, &list, &bounds)) {
        MemContext* memory = (MemContext*)tree->model->document->services.mem_ctx;
        surface = render_display_list_snapshot(&list, memory,
            {bounds.x * raster_scale, bounds.y * raster_scale,
             (bounds.x + bounds.width) * raster_scale, (bounds.y + bounds.height) * raster_scale},
            raster_scale, backdrop);
    }
    dl_destroy(&list); paint_list_destroy(&paint); arenas.destroy();
    return surface;
}

ImageSurface* render_secondary_view_snapshot(ViewTree* tree, float raster_scale, Color backdrop) {
    return render_secondary_snapshot(tree, nullptr, raster_scale, backdrop);
}

ViewPageBox* render_secondary_page(ViewTree* tree, uint32_t number) {
    if (!view_tree_model_source_valid(tree) || !tree->model->committed || !number ||
        number > tree->model->page_count) return nullptr;
    ViewPageBox* page = tree->model->pages.get()[number - 1];
    return page && page->page_number == number && view_tree_node_resolve(tree, page->node.ref) == &page->node
        ? page : nullptr;
}

ImageSurface* render_secondary_page_snapshot(ViewTree* tree, uint32_t page_number,
        float raster_scale, Color backdrop) {
    ViewPageBox* page = render_secondary_page(tree, page_number);
    return page ? render_secondary_snapshot(tree, page, raster_scale, backdrop) : nullptr;
}

struct RenderPageSnapshotEntry {
    LayoutViewRef page;
    uint64_t resources, fonts;
    uint32_t source_epoch;
    float scale;
    Color backdrop;
    size_t bytes;
    lam::Own<ImageSurface> surface;
    lam::Up<RenderPageSnapshotEntry> previous, next;
};

struct RenderPageSnapshotCache {
    lam::Own<Pool> pool;
    lam::Up<RenderPageSnapshotEntry> entries;
    lam::Up<RenderPageSnapshotEntry> first, last;
    size_t max_entries, max_bytes;
    RenderPageSnapshotCacheStats stats;
};

RenderPageSnapshotCache* render_page_snapshot_cache_create(size_t max_entries, size_t max_bytes) {
    if (!max_entries || max_entries > SIZE_MAX / sizeof(RenderPageSnapshotEntry) || !max_bytes) return nullptr;
    Pool* pool = mem_pool_create(nullptr, MEM_ROLE_RENDER, "render.page_snapshot_cache");
    if (!pool) return nullptr;
    RenderPageSnapshotCache* cache = (RenderPageSnapshotCache*)pool_calloc(pool, sizeof(RenderPageSnapshotCache));
    RenderPageSnapshotEntry* entries = (RenderPageSnapshotEntry*)pool_calloc(pool,
        max_entries * sizeof(RenderPageSnapshotEntry));
    if (!cache || !entries) { mem_pool_destroy(pool); return nullptr; }
    cache->pool = lam::own(pool); cache->entries = lam::up(entries);
    cache->max_entries = max_entries; cache->max_bytes = max_bytes;
    return cache;
}

static void render_page_snapshot_unlink(RenderPageSnapshotCache* cache, RenderPageSnapshotEntry* entry) {
    if (entry->previous) entry->previous->next = entry->next; else cache->first = entry->next;
    if (entry->next) entry->next->previous = entry->previous; else cache->last = entry->previous;
    entry->previous = entry->next = nullptr;
}

static void render_page_snapshot_remove(RenderPageSnapshotCache* cache, RenderPageSnapshotEntry* entry) {
    render_page_snapshot_unlink(cache, entry);
    cache->stats.bytes -= entry->bytes; cache->stats.entries--;
    image_surface_destroy(entry->surface);
    *entry = {};
}

static void render_page_snapshot_promote(RenderPageSnapshotCache* cache, RenderPageSnapshotEntry* entry) {
    entry->previous = nullptr; entry->next = cache->first;
    if (cache->first) cache->first->previous = lam::up(entry); else cache->last = lam::up(entry);
    cache->first = lam::up(entry);
}

void render_page_snapshot_cache_clear(RenderPageSnapshotCache* cache) {
    if (cache) while (cache->last) render_page_snapshot_remove(cache, cache->last);
}

void render_page_snapshot_cache_destroy(RenderPageSnapshotCache* cache) {
    if (!cache) return;
    render_page_snapshot_cache_clear(cache);
    mem_pool_destroy(cache->pool);
}

RenderPageSnapshotCacheStats render_page_snapshot_cache_stats(const RenderPageSnapshotCache* cache) {
    return cache ? cache->stats : RenderPageSnapshotCacheStats{};
}

const ImageSurface* render_page_snapshot_cache_get(RenderPageSnapshotCache* cache, ViewTree* tree,
        uint32_t page_number, float raster_scale, Color backdrop) {
    if (!cache || !tree || !tree->model) return nullptr;
    // instance roots key the immutable material page, including its retained font owner.
    if (tree->model->page_instances) {
        tree = view_tree_page_content_owner(tree);
        if (!tree) return nullptr;
    }
    ViewTreeModel* model = tree->model;
    uint64_t fonts = model->css ? font_context_resource_generation(model->css->fonts) : 0;
    // a presentation generation changes placement only; page content uses the layout/resource generations.
    for (size_t i = 0; i < cache->max_entries; i++) {
        RenderPageSnapshotEntry* entry = cache->entries.get() + i;
        if (entry->surface && entry->page.tree_id == model->tree_id &&
            (!view_tree_model_source_valid(tree) || !model->committed ||
             entry->page.generation != tree->layout_generation || entry->source_epoch != model->source_epoch ||
             entry->resources != model->environment.resource_generation || entry->fonts != fonts))
            render_page_snapshot_remove(cache, entry);
    }
    ViewPageBox* page = render_secondary_page(tree, page_number);
    size_t bytes = 0;
    if (!page || !isfinite(raster_scale) || raster_scale <= 0.0f ||
        !render_surface_allocation_size(page->node.rect.width * raster_scale,
            page->node.rect.height * raster_scale, &bytes) || bytes > cache->max_bytes) return nullptr;
    RenderPageSnapshotEntry* free_entry = nullptr;
    for (size_t i = 0; i < cache->max_entries; i++) {
        RenderPageSnapshotEntry* entry = cache->entries.get() + i;
        if (!entry->surface) { free_entry = entry; continue; }
        if (entry->page.tree_id == page->node.ref.tree_id && entry->page.generation == page->node.ref.generation &&
            entry->page.node_id == page->node.ref.node_id && entry->scale == raster_scale && entry->backdrop.c == backdrop.c) {
            render_page_snapshot_unlink(cache, entry); render_page_snapshot_promote(cache, entry);
            cache->stats.hits++;
            return entry->surface;
        }
    }
    while (cache->stats.entries == cache->max_entries || cache->stats.bytes > cache->max_bytes - bytes) {
        free_entry = cache->last;
        render_page_snapshot_remove(cache, free_entry); cache->stats.evictions++;
    }
    ImageSurface* surface = render_secondary_snapshot(tree, page, raster_scale, backdrop);
    if (!surface) return nullptr;
    free_entry->page = page->node.ref; free_entry->source_epoch = model->source_epoch;
    free_entry->resources = model->environment.resource_generation;
    free_entry->fonts = model->css ? font_context_resource_generation(model->css->fonts) : 0;
    free_entry->scale = raster_scale; free_entry->backdrop = backdrop; free_entry->bytes = bytes;
    free_entry->surface = lam::own(surface);
    render_page_snapshot_promote(cache, free_entry);
    cache->stats.entries++; cache->stats.bytes += bytes; cache->stats.renders++;
    return surface;
}

bool render_secondary_view_to_png(ViewTree* tree, const char* filename, float raster_scale, Color backdrop) {
    if (!filename) return false;
    ImageSurface* surface = render_secondary_view_snapshot(tree, raster_scale, backdrop);
    if (!surface) return false;
    StrBuf* png = render_encode_surface_png(surface);
    image_surface_destroy(surface);
    if (!png) return false;
    bool written = write_binary_file(filename, png->str, png->length) == 0;
    strbuf_free(png);
    return written;
}

bool render_secondary_view_to_svg(ViewTree* tree, const char* filename, float output_scale,
        uint32_t thumbnail_page, Color backdrop) {
    if (!filename || !view_tree_model_source_valid(tree) || !tree->model->committed ||
        !isfinite(output_scale) || output_scale <= 0.0f) return false;
    const ViewPageBox* page = thumbnail_page ? render_secondary_page(tree, thumbnail_page) : nullptr;
    if (thumbnail_page && !page) return false;
    RdtLogicalRect bounds = page ? RdtLogicalRect{0, 0, page->node.rect.width, page->node.rect.height} : tree->model->root->rect;
    if (!isfinite(bounds.width * output_scale) || !isfinite(bounds.height * output_scale) ||
        bounds.width * output_scale <= 0.0f || bounds.height * output_scale <= 0.0f) return false;
    PaintList paint = {}; paint_list_init(&paint, nullptr);
    paint_fill_rect(&paint, bounds.x, bounds.y, bounds.width, bounds.height, backdrop);
    bool painted = render_secondary_snapshot_paint(tree, page, &paint, &bounds);
    StrBuf* svg = strbuf_new();
    bool ok = false;
    if (svg && painted && paint_ir_validate_or_log(&paint, "secondary SVG preview")) {
        strbuf_append_format(svg, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%.6g\" height=\"%.6g\" viewBox=\"%.6g %.6g %.6g %.6g\">\n",
            bounds.width * output_scale, bounds.height * output_scale, bounds.x, bounds.y, bounds.width, bounds.height);
        PaintSvgLoweringOptions options = {}; options.indent_level = 1;
        options.caps = lam::up(render_export_target_get_caps(RENDER_EXPORT_TARGET_SVG));
        PaintSvgLoweringStats stats = {};
        render_svg_inline_register_paint_ir_lowerers();
        paint_ir_lower_svg(&paint, svg, &options, &stats);
        strbuf_append_str(svg, "</svg>\n");
        ok = !stats.unsupported_count && write_binary_file(filename, svg->str, svg->length) == 0;
    }
    if (svg) strbuf_free(svg);
    paint_list_destroy(&paint);
    return ok;
}
