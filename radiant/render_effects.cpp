#include "render.hpp"
#include "layout.hpp"
#include "tagged.hpp"

#include "lib/log.h"

#include <math.h>
#include <stddef.h>

static RenderEffectBackdrop render_effect_empty_backdrop(RasterRenderContext* rdcon) {
    RenderEffectBackdrop backdrop = {};
    backdrop.context = lam::up(rdcon);
    return backdrop;
}

static RenderEffectBackdrop render_effect_backdrop_begin(RasterRenderContext* rdcon,
                                                         float x0, float y0,
                                                         float x1, float y1) {
    RenderEffectBackdrop backdrop = render_effect_empty_backdrop(rdcon);
    if (!rdcon || !rdcon->ui_context) {
        return backdrop;
    }
    ImageSurface* surface = rdcon->ui_context->surface;
    if (!surface || !surface->pixels) {
        return backdrop;
    }

    // a recorded subtree's coordinates belong to its capture, not the host pixel surface.
    Bound limits = rdcon->dl ? rdcon->block.clip
        : Bound{0.0f, 0.0f, (float)surface->width, (float)surface->height};
    x0 = fmaxf(x0, limits.left); y0 = fmaxf(y0, limits.top);
    x1 = fminf(x1, limits.right); y1 = fminf(y1, limits.bottom);
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1) ||
        x1 <= x0 || y1 <= y0) return backdrop;
    int bx0 = (int)floorf(x0); // INT_CAST_OK: physical backdrop pixel coverage.
    int by0 = (int)floorf(y0); // INT_CAST_OK: physical backdrop pixel coverage.
    int bx1 = (int)ceilf(x1); // INT_CAST_OK: physical backdrop pixel coverage.
    int by1 = (int)ceilf(y1); // INT_CAST_OK: physical backdrop pixel coverage.

    int width = bx1 - bx0;
    int height = by1 - by0;
    if (width <= 0 || height <= 0) {
        return backdrop;
    }

    backdrop.x = bx0;
    backdrop.y = by0;
    backdrop.width = width;
    backdrop.height = height;

    rc_save_backdrop(rdcon, bx0, by0, width, height);
    backdrop.active = true;
    return backdrop;
}

static bool render_prepare_svg_mask_image(DomDocument* document, const CssMaskPaint& mask,
        int index, ImageSurface* source, MaskLayerOptions& options) {
    BackgroundTilePlan tiles = {};
    if (!render_css_mask_tile_plan(mask, index, source, &tiles)) return false;
    if (options.svg_viewport && options.prepared_image == source->self &&
        options.prepared_generation == source->generation &&
        options.prepared_width == tiles.tile_w && options.prepared_height == tiles.tile_h) return true;
    // Other views and mask layers can use the same source at different viewport sizes.
    image_surface_destroy(options.svg_viewport);
    options.svg_viewport = nullptr;
    MemContext* memory = document ? (MemContext*)document->services.mem_ctx : nullptr;
    ImageSurface* viewport = render_surface_create_budgeted(memory, tiles.tile_w, tiles.tile_h);
    if (!viewport) return false;
    if (!render_media_draw_svg_picture(source->pic, viewport, tiles.tile_w, tiles.tile_h)) {
        image_surface_destroy(viewport);
        return false;
    }
    options.svg_viewport = lam::own(viewport);
    options.prepared_generation = source->generation;
    options.prepared_width = tiles.tile_w;
    options.prepared_height = tiles.tile_h;
    return true;
}

static void mask_set_boxes(CssMaskPaint& mask, ViewBlock* block, Rect rect) {
    const BorderProp* border = block->boundary()->border;
    const Spacing* padding = &block->boundary()->padding;
    mask.border_box = rect;
    mask.padding_box = render_geometry_adjust_box_rect(rect, CSS_VALUE_PADDING_BOX, 1.0f, border, padding);
    mask.content_box = render_geometry_adjust_box_rect(rect, CSS_VALUE_CONTENT_BOX, 1.0f, border, padding);
}

static void mask_prepare_images(UiContext* ui, ViewBlock* block, const CssMaskPaint& mask) {
    MaskProp* style = block->boundary()->mask;
    // prepare URL images on the producer, before borrowing the view mask for replay.
    for (int index = 0; index < style->image_count; ++index) {
        MaskLayerOptions& options = style->options(index);
        const char* source = style->image(index).image;
        // SVG mask elements supply their own region and units instead of a CSS image tile.
        options.svg_mask = source && strchr(source, '#') && strncmp(source, "data:", 5) != 0;
        if (options.svg_mask) {
            ImageSurface* coverage = render_css_svg_mask(ui, block->doc, source, mask.border_box, options);
            image_surface_destroy(options.svg_viewport);
            options.svg_viewport = lam::own(coverage);
            options.prepared_image = {};
            continue;
        }
        ImageSurface* image = source && *source && *source != '#' ? load_document_image(block->doc, ui, source) : nullptr;
        bool ready = false;
        if (image && image->width > 0 && image->height > 0) {
            if (image->format == IMAGE_FORMAT_SVG) {
                ready = render_prepare_svg_mask_image(block->doc, mask, index, image, options);
            } else {
                image_surface_ensure_decoded(image, image->width, image->height);
                ready = image->pixels != nullptr;
            }
        }
        options.prepared_image = ready ? image->self : lam::Handle<ImageSurface>{};
    }
}

CssMaskPaint render_prepare_css_mask(UiContext* ui, ViewBlock* block, Rect rect,
                                    const RdtMatrix& frame, bool single_fragment) {
    CssMaskPaint mask = {};
    MaskProp* style = block && block->bound ? block->boundary()->mask.get() : nullptr;
    if (!style || !style->active()) return mask;
    mask.style = lam::up(style);
    mask.invertible = rdt_matrix_inverse(&frame, &mask.inverse);
    mask_set_boxes(mask, block, rect);
    if (style->fragments) view_release_mask_fragments(style);
    if (!single_fragment && block->view_type == RDT_VIEW_INLINE) {
        struct Slice { RdtLogicalRect rect; float offset, extent; };
        lam::ArrayList<Slice> slices{MEM_CAT_RENDER, 0};
        auto collect = [](void* data, RdtLogicalRect line, bool first, bool last, float offset, float extent) {
            return (first && last) || static_cast<lam::ArrayList<Slice>*>(data)->append({line, offset, extent});
        };
        if (!layout_inline_visit_fragments(lam::view_require<RDT_VIEW_INLINE>(block), collect, &slices)) {
            mask.invertible = false;
            return mask;
        }
        if (!slices.empty()) {
            // sliced lines sample one continuous decoration. Cloned lines each have their own viewport.
            bool clone = block->blk && block->block()->rare().box_decoration_break == CSS_VALUE_CLONE;
            auto* fragments = (MaskFragment*)mem_calloc(slices.size(), sizeof(MaskFragment), MEM_CAT_RENDER);
            if (!fragments) { mask.invertible = false; return mask; }
            style->fragments = lam::own_arr(fragments);
            style->fragment_count = slices.size();
            for (size_t i = 0; i < slices.size(); i++) {
                const Slice& slice = slices[i];
                MaskFragment& fragment = fragments[i];
                fragment.clip = {rect.x - block->x + slice.rect.x, rect.y - block->y + slice.rect.y,
                    slice.rect.width, slice.rect.height};
                Rect area = fragment.clip;
                if (!clone) { area.x -= slice.offset; area.width = slice.extent; }
                fragment.paint.style = mask.style;
                mask_set_boxes(fragment.paint, block, area);
                // SVG coverage is local to the viewport. Reuse it across equal-sized slices.
                const Rect& previous = fragments[i ? i - 1 : 0].paint.border_box;
                if (i && previous.width == area.width && previous.height == area.height) {
                    fragment.source = fragments[i - 1].source;
                    continue;
                }
                fragment.source = i;
                mask_prepare_images(ui, block, fragment.paint);
                for (int layer = 0; layer < style->image_count; layer++) {
                    MaskLayerOptions& options = style->options(layer);
                    if (!options.svg_viewport) continue;
                    if (!fragment.viewports) {
                        auto* images = (lam::Own<ImageSurface>*)mem_calloc(style->image_count,
                            sizeof(lam::Own<ImageSurface>), MEM_CAT_RENDER);
                        if (!images) { mask.invertible = false; return mask; }
                        fragment.viewports = lam::own_arr(images);
                    }
                    fragment.viewports[layer] = options.svg_viewport;
                    options.svg_viewport = nullptr;
                }
            }
            mask.fragmented = true;
            return mask;
        }
    }
    mask_prepare_images(ui, block, mask);
    return mask;
}

static bool render_effect_backdrop_active(const RenderEffectBackdrop* backdrop) {
    return backdrop && backdrop->active && backdrop->width > 0 && backdrop->height > 0;
}

static void render_effect_backdrop_finish_opacity(RenderEffectBackdrop* backdrop,
                                                  float opacity, const CssMaskPaint* mask = nullptr) {
    if (!render_effect_backdrop_active(backdrop)) {
        return;
    }
    RasterRenderContext* rdcon = backdrop->context;
    // vector replay produces premultiplied source pixels, including transparent SVG HTML captures.
    bool premultiplied = rdcon->ui_context && rdcon->ui_context->surface &&
        rdcon->ui_context->surface->alpha_mode == IMAGE_ALPHA_PREMULTIPLIED;
    rc_composite_opacity(rdcon, backdrop->x, backdrop->y,
                         backdrop->width, backdrop->height, opacity, premultiplied, mask);
    backdrop->active = false;
}

static void render_effect_backdrop_finish_source_over(RenderEffectBackdrop* backdrop) {
    render_effect_backdrop_finish_opacity(backdrop, 1.0f);
}

static void render_effect_backdrop_finish_blend(RenderEffectBackdrop* backdrop,
                                                CssEnum blend_mode) {
    if (!render_effect_backdrop_active(backdrop)) {
        return;
    }
    RasterRenderContext* rdcon = backdrop->context;
    rc_apply_blend_mode(rdcon, backdrop->x, backdrop->y,
                        backdrop->width, backdrop->height, (int)blend_mode);
    backdrop->active = false;
}

static void render_effect_filter_backdrop_info(const FilterProp* filter,
                                               bool* has_backdrop,
                                               float* expand) {
    *has_backdrop = false;
    *expand = 0;
    if (!filter || !filter->functions) {
        return;
    }

    bool has_drop_shadow = false;
    float ds_offset_x = 0;
    float ds_offset_y = 0;
    float ds_blur = 0;
    float filter_blur_max = 0;

    FilterFunction* ff = filter->functions;
    while (ff) {
        if (ff->type == FILTER_DROP_SHADOW) {
            has_drop_shadow = true;
            ds_offset_x = ff->params.drop_shadow.offset_x;
            ds_offset_y = ff->params.drop_shadow.offset_y;
            ds_blur = ff->params.drop_shadow.blur_radius;
        } else if (ff->type == FILTER_BLUR) {
            if (ff->params.blur_radius > filter_blur_max) {
                filter_blur_max = ff->params.blur_radius;
            }
        }
        ff = ff->next;
    }

    // Every filter consumes the isolated subtree, including transparent pixels;
    // filtering the destination rectangle also changes unrelated backdrop paint.
    *has_backdrop = true;

    float ds_expand = has_drop_shadow ?
        (ceilf(fabsf(ds_offset_x)) +
         ceilf(fabsf(ds_offset_y)) +
         ceilf(ds_blur) + 2) : 0;
    float blur_expand = ceilf(filter_blur_max * 2.0f);
    *expand = ds_expand > blur_expand ? ds_expand : blur_expand;
}

static Rect render_effect_project_rect(RasterRenderContext* context, Rect rect) {
    if (!context->has_transform) return rect;
    float left, top, right, bottom;
    if (!rdt_matrix_project_rect_bounds(&context->transform, rect.x, rect.y,
        rect.x + rect.width, rect.y + rect.height, &left, &top, &right, &bottom)) {
        // viewer-plane crossings are unbounded until the viewport clips them.
        const Bound& clip = context->block.clip;
        return {clip.left, clip.top, clip.right - clip.left, clip.bottom - clip.top};
    }
    return {left, top, right - left, bottom - top};
}

bool render_effect_has_visible_backdrop(View* view, const FilterProp* filter) {
    // backdrop sampling belongs to the visible box; visible descendants of
    // a hidden parent still retain their own filters and opacity groups.
    return view && render_filter_effective(filter) &&
        !view_visibility_is_hidden(view) && !view_backface_is_hidden(view);
}

BackdropFilterClip render_effect_backdrop_box(const ViewBlock* block, Rect border, float scale) {
    BackdropFilterClip box = {};
    box.border = border;
    const BorderProp* style = block->bound ? block->boundary()->border.get() : nullptr;
    if (style) {
        box.radius = radiant_corner_scaled(&style->radius, scale);
        constrain_corner_radii(&box.radius, border.width, border.height);
    }
    return box;
}

RenderEffectGroup render_effect_group_begin(RasterRenderContext* rdcon,
                                            ViewBlock* block,
                                            const BlockBlot* parent_block) {
    RenderEffectGroup group = {};
    group.context = lam::up(rdcon);
    if (!rdcon || !block || !parent_block) {
        return group;
    }

    group.mix_blend_mode = (block->in_line && block->inl()->mix_blend_mode &&
                            block->inl()->mix_blend_mode != CSS_VALUE_NORMAL)
                           ? block->inl()->mix_blend_mode : (CssEnum)0;
    // a paint layer's root opacity is applied when its layer is drawn, so the layer stays
    // valid while that opacity is animated (render_paint_layer.cpp)
    bool layer_root = rdcon->paint_layer_capturing && rdcon->paint_layer_root == block;
    group.has_opacity_group = block->in_line && !layer_root &&
        block->inl()->opacity < 1.0f && block->inl()->opacity >= 0.0f;
    group.opacity = group.has_opacity_group ? block->inl()->opacity : 1.0f;
    group.has_filter = render_filter_effective(block->filter_prop());
    group.has_backdrop_filter = render_effect_has_visible_backdrop(block, block->backdrop_filter_prop());

    group.recording_start = rdcon->dl ? rdcon->dl->item_count() : 0;
    float scale = rdcon->raster_scale;
    float x0 = parent_block->x + block->x * scale;
    float y0 = parent_block->y + block->y * scale;
    float x1 = x0 + block->width * scale;
    float y1 = y0 + block->height * scale;
    if (block->bound && block->boundary()->mask && block->boundary()->mask->active()) {
        // masks cover the entire flattened subtree, then opacity composites once.
        RdtMatrix frame = rdcon->transform;
        RdtMatrix density = {scale, 0, 0, 0, scale, 0, 0, 0, 1};
        frame = rdt_matrix_multiply(&frame, &density);
        group.mask = render_prepare_css_mask(rdcon->ui_context, block,
            {x0 / scale, y0 / scale, block->width, block->height}, frame);
        group.has_opacity_group = true;
    }
    float visual_overflow = render_geometry_block_visual_overflow(block, scale) * scale;
    float effect_x0 = x0 - visual_overflow;
    float effect_y0 = y0 - visual_overflow;
    float effect_x1 = x1 + visual_overflow;
    float effect_y1 = y1 + visual_overflow;
    Rect effect_rect = render_effect_project_rect(rdcon,
        {effect_x0, effect_y0, effect_x1 - effect_x0, effect_y1 - effect_y0});
    if (group.has_filter) {
        render_filter_prepare_urls(rdcon, block->filter_prop());
        float expand = render_geometry_filter_effect_expand(block->filter_prop(), scale) * scale;
        Rect border = render_geometry_block_border_rect(parent_block, block, scale);
        expand = fmaxf(expand, render_filter_reference_box(block->filter_prop(), border,
            render_state_current_transform(rdcon)));
        float backdrop_expand = 0;
        render_effect_filter_backdrop_info(block->filter_prop(), &group.has_filter_backdrop, &backdrop_expand);
        group.filter_rect = render_effect_project_rect(rdcon,
            view_geometry_expand_rect(border, fmaxf(expand, backdrop_expand * scale)));
        float left = fminf(effect_rect.x, group.filter_rect.x), top = fminf(effect_rect.y, group.filter_rect.y);
        float right = fmaxf(effect_rect.x + effect_rect.width, group.filter_rect.x + group.filter_rect.width);
        float bottom = fmaxf(effect_rect.y + effect_rect.height, group.filter_rect.y + group.filter_rect.height);
        effect_rect = {left, top, right - left, bottom - top};
        if (render_filter_is_color_only(block->filter_prop()->functions)) {
            // Pointwise filters need no samples beyond the visible clip. Large
            // viewer-crossing boxes must not isolate a whole viewport per plane.
            Rect visible = render_painter_projection_viewport(rdcon);
            Bound bound = view_geometry_intersect_bound_rect(
                {effect_rect.x, effect_rect.y, right, bottom}, visible);
            effect_rect = {bound.left, bound.top, max(0.0f, bound.right - bound.left),
                max(0.0f, bound.bottom - bound.top)};
            group.filter_rect = effect_rect;
        }
    }
    effect_x0 = effect_rect.x; effect_y0 = effect_rect.y;
    effect_x1 = effect_rect.x + effect_rect.width; effect_y1 = effect_rect.y + effect_rect.height;

    group.capture_bounds = {effect_x0, effect_y0, effect_x1, effect_y1};
    if (group.mix_blend_mode) {
        group.mix_blend_backdrop = render_effect_backdrop_begin(rdcon,
            effect_x0, effect_y0, effect_x1, effect_y1);
        if (group.mix_blend_backdrop.pixels) {
        }
    }

    if (group.has_opacity_group) {
        group.opacity_backdrop = render_effect_backdrop_begin(rdcon,
            effect_x0, effect_y0, effect_x1, effect_y1);
        if (group.opacity_backdrop.pixels) {
        }
    }

    if (group.has_filter) {
        if (group.has_filter_backdrop) {
            group.filter_backdrop = render_effect_backdrop_begin(rdcon,
                effect_x0, effect_y0, effect_x1, effect_y1);
            if (group.filter_backdrop.pixels) {
            }
        }
    }

    if (group.has_backdrop_filter) {
        Rect border = render_geometry_block_border_rect(parent_block, block, scale);
        BackdropFilterClip box = render_effect_backdrop_box(block, border, scale);
        if (render_geometry_project_backdrop_box(&box, render_state_current_transform(rdcon), &border)) {
            rc_apply_filter(rdcon, border.x, border.y, border.width, border.height,
                            block->backdrop_filter_prop(), &rdcon->block.clip, &box);
        }
    }

    group.source_start = rdcon->dl ? rdcon->dl->item_count() : 0;
    return group;
}

static bool render_effect_group_has_filter_rect(const RenderEffectGroup* group) {
    return group && group->has_filter;
}

static bool render_effect_group_apply_filter(RenderEffectGroup* group,
                                             ViewBlock* block,
                                             Bound* clip) {
    if (!group || !group->has_filter || !group->context || !block || !block->filter_prop()) {
        return false;
    }
    RasterRenderContext* rdcon = group->context;
    Rect filter_rect = group->filter_rect;
    Bound source_clip = *clip;
    if (render_effect_backdrop_active(&group->filter_backdrop)) {
        // spatial filters must not sample or overwrite the saved backdrop
        // outside their transparent isolated subtree.
        const auto& source = group->filter_backdrop;
        source_clip = view_geometry_intersect_bound_rect(source_clip,
            {(float)source.x, (float)source.y, (float)source.width, (float)source.height});
    }
    rc_apply_filter(rdcon, filter_rect.x, filter_rect.y,
                    filter_rect.width, filter_rect.height,
                    block->filter_prop(), &source_clip);
    return true;
}

static bool render_effect_group_finish_filter_backdrop(RenderEffectGroup* group,
                                                       ViewBlock* block) {
    (void)block;
    if (!group || !group->has_filter_backdrop ||
        !render_effect_backdrop_active(&group->filter_backdrop)) {
        return false;
    }
    render_effect_backdrop_finish_source_over(&group->filter_backdrop);
    return true;
}

static bool render_effect_group_finish_opacity(RenderEffectGroup* group,
                                               ViewBlock* block) {
    if (!group || !group->has_opacity_group ||
        !render_effect_backdrop_active(&group->opacity_backdrop)) {
        return false;
    }
    render_effect_backdrop_finish_opacity(&group->opacity_backdrop, group->opacity, &group->mask);
    return true;
}

static bool render_effect_group_finish_blend(RenderEffectGroup* group,
                                             ViewBlock* block) {
    if (!group || !group->mix_blend_mode ||
        !render_effect_backdrop_active(&group->mix_blend_backdrop)) {
        return false;
    }
    render_effect_backdrop_finish_blend(&group->mix_blend_backdrop,
                                        group->mix_blend_mode);
    return true;
}

static bool render_effect_group_defer_backdrops(RenderEffectGroup* group, const IRect& region) {
    RasterRenderContext* context = group->context;
    if (!context || !context->dl) return false;
    RenderEffectBackdrop* levels[] = {&group->mix_blend_backdrop, &group->opacity_backdrop, &group->filter_backdrop};
    const bool required[] = {group->mix_blend_mode != 0, group->has_opacity_group,
        group->has_filter && group->has_filter_backdrop};
    int count = 0;
    for (size_t i = 0; i < 3; i++) {
        if (levels[i]->active) return false;
        if (required[i]) count++;
    }
    if (!count) return false;
    Arena* arena = mem_arena_create(mem_context_process(MEM_ROLE_RENDER), MEM_ROLE_RENDER,
        "render.effect.deferred");
    if (!arena) return false;
    DisplayList prefix;
    dl_init(&prefix, arena);
    for (int i = 0; i < count; i++) dl_save_backdrop(&prefix, region.x, region.y, region.w, region.h);
    // empty border boxes acquire descendant ink late; isolate that ink before replay paints it.
    bool success = prefix.item_count() == count &&
        dl_prepend_tail(context->dl, group->recording_start, &prefix);
    if (success) {
        group->source_start += count;
        for (size_t i = 0; i < 3; i++) if (required[i]) {
            *levels[i] = render_effect_empty_backdrop(context);
            levels[i]->x = region.x; levels[i]->y = region.y;
            levels[i]->width = region.w; levels[i]->height = region.h;
            levels[i]->active = true;
        }
    } else log_error("RENDER_EFFECT_DEFERRED: cannot publish descendant backdrop prefix");
    dl_destroy(&prefix); mem_arena_destroy(arena);
    return success;
}

bool render_effect_group_finish(RenderEffectGroup* group,
                                ViewBlock* block,
                                Bound* clip) {
    if (!group || !group->context) {
        return false;
    }

    RasterRenderContext* rdcon = group->context;
    bool finished = false;

    if ((group->has_filter || group->has_opacity_group || group->mix_blend_mode) && rdcon->dl) {
        Bound bounds = group->capture_bounds;
        float padding = group->has_filter
            ? render_geometry_filter_effect_expand(block->filter_prop(), rdcon->raster_scale) * rdcon->raster_scale : 0.0f;
        bounds = dl_effect_capture_bounds(rdcon->dl, group->source_start, rdcon->dl->item_count(), bounds, padding);
        bounds = view_geometry_intersect_bound_rect(bounds,
            {clip->left, clip->top, clip->right - clip->left, clip->bottom - clip->top});
        IRect region = {};
        if (!(bounds.right > bounds.left && bounds.bottom > bounds.top)) {
            // the clip removed all ink: filter an empty rect, never an inverted one
            group->filter_rect = {};
        } else if (dl_effect_bounds_to_region(&bounds, &region)) {
            render_effect_group_defer_backdrops(group, region);
            if (!dl_resize_saved_backdrops(rdcon->dl, group->recording_start, group->source_start, &bounds)) return false;
            // saved sources and final compositing must cover the same completed ink extent.
            RenderEffectBackdrop* levels[] = {&group->filter_backdrop, &group->opacity_backdrop, &group->mix_blend_backdrop};
            for (RenderEffectBackdrop* level : levels) if (level->active) {
                level->x = region.x; level->y = region.y;
                level->width = region.w; level->height = region.h;
            }
            group->filter_rect = {bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top};
        }
    }

    if (render_effect_group_has_filter_rect(group)) {
        double start_ms = render_profiler_now_ms();
        finished = render_effect_group_apply_filter(group, block, clip) || finished;
        render_profiler_add_sample(rdcon->profiler, RENDER_PROFILE_FILTER,
                                   render_profiler_now_ms() - start_ms);
    }

    finished = render_effect_group_finish_filter_backdrop(group, block) || finished;

    if (render_effect_backdrop_active(&group->opacity_backdrop)) {
        double start_ms = render_profiler_now_ms();
        finished = render_effect_group_finish_opacity(group, block) || finished;
        render_profiler_add_sample(rdcon->profiler, RENDER_PROFILE_OPACITY,
                                   render_profiler_now_ms() - start_ms);
    }

    if (render_effect_backdrop_active(&group->mix_blend_backdrop)) {
        double start_ms = render_profiler_now_ms();
        finished = render_effect_group_finish_blend(group, block) || finished;
        render_profiler_add_sample(rdcon->profiler, RENDER_PROFILE_BLEND,
                                   render_profiler_now_ms() - start_ms);
    }

    return finished;
}
