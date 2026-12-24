#include "layout.hpp"
#include "render.hpp"
#include "view.hpp"
#include "radiant.hpp"
#include "tagged.hpp"
#include "lambda/input/css/dom_element.hpp"
extern "C" {
#include "lib/log.h"
}

// ============================================================================
// Shared render-tree walker
//
// Traverses the View tree in document order, dispatching drawing operations
// through a RenderBackend vtable. Used by SVG and PDF output backends to
// avoid duplicating the walk/dispatch/context-propagation logic.
// ============================================================================

typedef struct RenderWalkBlockPhase {
    float pa_x;
    float pa_y;
    FontBox pa_font;
    Color pa_color;
    RdtMatrix pa_clip_transform;
    bool pa_has_clip_transform;
    bool opened_transform;
    bool opened_clip;
    bool opened_legacy_clip;
    bool opened_effect_group;
    bool stop_after_self;
} RenderWalkBlockPhase;

typedef struct RenderWalkBlockDriver : RenderPaintBlockDriver {
    RenderBackend* backend;
    RenderWalkState* state;
    RenderWalkBlockPhase phase;
} RenderWalkBlockDriver;

static void render_walk_view(RenderBackend* backend, RenderWalkState* state, View* view);

static bool render_walk_aborted(RenderBackend* backend) {
    return backend && backend->should_abort && backend->should_abort(backend->ctx);
}

static bool render_walk_begin_contents_clip(RenderBackend* backend, RenderWalkState* state,
        ViewBlock* block) {
    return backend->begin_clip && backend->end_clip &&
        backend->begin_clip(backend->ctx, block, state->x, state->y, RENDER_CLIP_CONTENTS);
}

static void render_walk_end_contents_clip(RenderBackend* backend, bool clipped) {
    if (clipped) backend->end_clip(backend->ctx);
}

static float render_walk_css_opacity(const InlineProp* in_line) {
    if (!in_line) return 1.0f;
    float opacity = in_line->opacity;
    if (opacity < 0.0f) return 1.0f;
    if (opacity > 1.0f) return 1.0f;
    return opacity;
}

static bool render_walk_blend_mode_effective(CssEnum mode) {
    return mode && mode != CSS_VALUE_NORMAL;
}

static bool render_walk_block_effect_group(ViewBlock* block, float abs_x, float abs_y,
                                           PaintEffectGroup* group, UiContext* ui) {
    if (!block || !group) return false;
    *group = {};
    float opacity = render_walk_css_opacity(block->in_line);
    CssEnum blend = (block->in_line &&
                     render_walk_blend_mode_effective(block->inl()->mix_blend_mode))
                    ? block->inl()->mix_blend_mode : (CssEnum)0;
    bool has_filter = render_filter_effective(block->filter_prop());
    bool has_backdrop_filter = render_effect_has_visible_backdrop(block, block->backdrop_filter_prop());
    bool has_shadow = block->bound && block->boundary_mut()->box_shadow;
    bool has_mask = block->bound && block->boundary()->mask && block->boundary()->mask->active();
    if (opacity >= 0.9995f && !blend && !has_filter &&
        !has_backdrop_filter && !has_shadow && !has_mask) {
        return false;
    }

    float density = ui_context_raster_scale(ui);
    float visual_overflow = render_geometry_block_visual_overflow(block, density);
    group->bounds.left = abs_x - visual_overflow;
    group->bounds.top = abs_y - visual_overflow;
    group->bounds.right = abs_x + block->width + visual_overflow;
    group->bounds.bottom = abs_y + block->height + visual_overflow;
    group->opacity = opacity;
    group->blend_mode = (int)blend; // INT_CAST_OK: CssEnum is serialized through PaintIR as an integer enum value.
    group->filter = lam::up(has_filter ? block->filter_prop() : NULL);
    group->backdrop = has_backdrop_filter;
    group->backdrop_filter = lam::up(has_backdrop_filter ? block->backdrop_filter_prop() : NULL);
    if (has_backdrop_filter) {
        group->backdrop_clip = render_effect_backdrop_box(block,
            {abs_x, abs_y, block->width, block->height}, 1.0f);
    }
    group->shadow = has_shadow;
    if (has_mask) {
        // export captures the same subtree mask before opacity composites the flattened children.
        group->mask = render_prepare_css_mask(ui, block, {abs_x, abs_y, block->width, block->height},
            rdt_matrix_scale(1.0f, 1.0f));
    }
    return true;
}

static bool render_walk_inline_effect_group(ViewSpan* span, PaintEffectGroup* group) {
    if (!span || !group) return false;
    *group = {};
    float opacity = render_walk_css_opacity(span->in_line);
    CssEnum blend = (span->in_line &&
                     render_walk_blend_mode_effective(span->inl()->mix_blend_mode))
                    ? span->inl()->mix_blend_mode : (CssEnum)0;
    bool has_filter = render_filter_effective(span->filter_prop());
    bool has_backdrop_filter = render_effect_has_visible_backdrop(span, span->backdrop_filter_prop());
    if (opacity >= 0.9995f && !blend && !has_filter && !has_backdrop_filter) {
        return false;
    }

    group->opacity = opacity;
    group->blend_mode = (int)blend; // INT_CAST_OK: CssEnum is serialized through PaintIR as an integer enum value.
    group->filter = lam::up(has_filter ? span->filter_prop() : NULL);
    group->backdrop = has_backdrop_filter;
    group->backdrop_filter = lam::up(has_backdrop_filter ? span->backdrop_filter_prop() : NULL);
    return true;
}

static bool render_walk_block_begin(RenderPaintBlockDriver* ctx, ViewBlock* block, void** phase) {
    RenderWalkBlockDriver* driver = static_cast<RenderWalkBlockDriver*>(ctx);
    if (!driver || !driver->backend || !driver->state || !block || !phase) return false;

    RenderBackend* backend = driver->backend;
    if (render_walk_aborted(backend)) return false;
    RenderWalkState* state = driver->state;
    RenderWalkBlockPhase* p = &driver->phase;
    *p = {};
    p->pa_x = state->x;
    p->pa_y = state->y;
    p->pa_font = state->font;
    p->pa_color = state->color;
    p->pa_clip_transform = backend->ctx->overflow_clip_transform;
    p->pa_has_clip_transform = backend->ctx->has_overflow_clip_transform;

    if (block->font) {
        setup_font(state->ui_context, &state->font, block->font);
        if (backend->on_font_change) {
            backend->on_font_change(backend->ctx, block->font);
        }
    }

    RdtLogicalPoint fixed = view_geometry_positioned_scroll_adjustment(block);
    state->x = p->pa_x + block->x + fixed.x;
    state->y = p->pa_y + block->y + fixed.y;
    // semantic export visits occur once, even when box paint scopes have several phases.
    if (render_paint_phase_has_content(backend->ctx->paint_phase) && backend->visit_element) {
        backend->visit_element(backend->ctx, block, state->x, state->y);
    }

    bool has_transform = transform_has_functions(block->transform_prop());
    p->opened_transform = has_transform && backend->begin_transform && backend->end_transform;
    if (p->opened_transform) {
        backend->begin_transform(backend->ctx, block, state->x, state->y);
        RdtMatrix local;
        if (render_geometry_transform_matrix(block->transform_prop(), state->x, state->y,
                block->width, block->height, &local)) {
            // the finite end of a visible overflow strip follows the same nested paint transforms.
            backend->ctx->overflow_clip_transform = p->pa_has_clip_transform
                ? rdt_matrix_multiply(&p->pa_clip_transform, &local) : local;
            backend->ctx->has_overflow_clip_transform = true;
        }
    }

    p->opened_clip = backend->begin_clip && backend->end_clip &&
        backend->begin_clip(backend->ctx, block, state->x, state->y, RENDER_CLIP_SHAPE);
    p->opened_legacy_clip = backend->begin_clip && backend->end_clip &&
        backend->begin_clip(backend->ctx, block, state->x, state->y, RENDER_CLIP_LEGACY);

    PaintEffectGroup group = {};
    bool has_effect_group = render_walk_block_effect_group(block, state->x, state->y, &group,
        state->ui_context);
    p->opened_effect_group = has_effect_group &&
                             backend->begin_effect_group && backend->end_effect_group;
    if (p->opened_effect_group) {
        backend->begin_effect_group(backend->ctx, &group);
    }

    *phase = p;
    return true;
}

static bool render_walk_block_paint_self(RenderPaintBlockDriver* ctx, ViewBlock* block, void* phase) {
    RenderWalkBlockDriver* driver = static_cast<RenderWalkBlockDriver*>(ctx);
    RenderWalkBlockPhase* p = (RenderWalkBlockPhase*)phase;
    if (!driver || !driver->backend || !driver->state || !block || !p) return false;

    RenderBackend* backend = driver->backend;
    RenderWalkState* state = driver->state;

    bool backface_hidden = view_backface_is_hidden(block);
    bool hidden = backface_hidden || view_visibility_is_hidden(block);
    if (!hidden && !render_paint_boundary_hidden(block) &&
        render_paint_phase_has_boundary(backend->ctx->paint_phase, block) &&
        (block->bound || render_background_uses_table_layers(block) ||
            render_document_propagated_body_background(block)) && backend->render_bound) {
        backend->render_bound(backend->ctx, block, state->x, state->y);
    }

    if (block->in_line && block->inl()->has_color) {
        state->color = block->inl()->color;
    }
    if (backface_hidden) return true;
    if (view_contents_are_skipped(block)) {
        p->stop_after_self = true;
        return false;
    }
    if (block->tag_id == MARKUP_NAME_SVG) {
        // background visits may paint the SVG box, but only its producer walks descendants.
        if (render_paint_phase_has_content(backend->ctx->paint_phase) && backend->render_inline_svg) {
            backend->render_inline_svg(backend->ctx, block, state->x, state->y,
                                       &state->font, state->color);
        }
        p->stop_after_self = true;
        return false;
    }
    if (!render_paint_phase_has_content(backend->ctx->paint_phase)) return true;

    // visibility suppresses this box's paint, while visible descendants remain traversable.
    if (hidden) return true;
    HtmlGaugePaint gauge;
    if (backend->fill_rect && render_html_gauge_plan(block, state->x, state->y, &gauge)) {
        bool painted = backend->fill_rect(backend->ctx, gauge.track_color, gauge.track);
        if (painted && gauge.value.width > 0.0f && gauge.value.height > 0.0f)
            backend->fill_rect(backend->ctx, gauge.value_color, gauge.value);
        p->stop_after_self = true;
        return false;
    }
    if (block->tag_id == MARKUP_NAME_GEOMAP) {
        if (backend->render_geomap) backend->render_geomap(backend->ctx, block, state->x, state->y);
        p->stop_after_self = true;
        return false;
    }
    if (block->tag_id == MARKUP_NAME_SCENE3D) {
        if (backend->render_scene3d) backend->render_scene3d(backend->ctx, block, state->x, state->y);
        p->stop_after_self = true;
        return false;
    }

    if ((render_media_image_surface(block) || render_media_image_alternative(block)) && backend->render_image) {
        backend->render_image(backend->ctx, block, state->x, state->y, &state->font, state->color);
    }

    if (block->embed && block->embedp()->webview &&
        block->embedp()->webview->mode == WEBVIEW_MODE_LAYER &&
        block->embedp()->webview->surface && block->embedp()->webview->surface->pixels &&
        backend->render_image) {
        backend->render_image(backend->ctx, block, state->x, state->y, &state->font, state->color);
    }

    return true;
}

static double render_walk_block_paint_children(RenderPaintBlockDriver* ctx, ViewBlock* block, void* phase) {
    (void)phase;
    RenderWalkBlockDriver* driver = static_cast<RenderWalkBlockDriver*>(ctx);
    if (!driver || !driver->backend || !driver->state || !block) return 0.0;

    RenderBackend* backend = driver->backend;
    RenderWalkState* state = driver->state;
    RenderTextPaintScope text_paint(backend->ctx, block, &state->font, &state->color);
    View* children = layout_paint_first_child(block);
    if (children || block->custom_layout_paint_prop()) {
        bool content_phase = render_paint_phase_has_content(backend->ctx->paint_phase);
        if (content_phase) render_walk_negative_z_descendants(backend, state, block);
        // overflow and containment clip descendants after the box's own boundary paint.
        bool content_clip = render_walk_begin_contents_clip(backend, state, block);
        // emit the semantic group during content painting. Stacking replays only the clip.
        if (backend->begin_block_children) backend->begin_block_children(backend->ctx, block);

        if (block->custom_layout_paint_prop()) {
            RadiantStackPaintList paint = radiant_stack_collect_custom_layout_paint(block);
            for (int i = 0; i < paint.count; i++) {
                RadiantStackPaintEntry* entry = &paint.entries[i];
                if (!entry->is_generated_layer) {
                    render_walk_view(backend, state, entry->view);
                    continue;
                }
                if (!backend->render_svg_subscene || !entry->layer ||
                    !entry->layer->content) {
                    continue;
                }
                RdtMatrix transform = rdt_matrix_translate(state->x, state->y);
                Bound clip = {state->x, state->y,
                              state->x + block->width, state->y + block->height};
                PaintSvgSubscene subscene = {};
                render_svg_build_subscene(
                    &subscene, entry->layer->content, block->width, block->height,
                    block->doc ? block->doc->document_pool : nullptr, ui_context_raster_scale(state->ui_context),
                    state->ui_context ? state->ui_context->font_ctx : nullptr,
                    &transform, &clip, &state->color, nullptr, nullptr, 1.0f,
                    false, nullptr, true, -1.0f, state->ui_context);
                backend->render_svg_subscene(backend->ctx, &subscene);
            }
            radiant_stack_free_custom_layout_paint(&paint);
        } else {
            render_walk_children(backend, state, children, true);
        }

        if (backend->end_block_children) backend->end_block_children(backend->ctx, block);
        render_walk_end_contents_clip(backend, content_clip);

        if (content_phase) {
            render_walk_positioned_children(backend, state, block);
        }
        if (content_phase && !block->custom_layout_paint_prop()) {
            render_walk_positive_z_descendants(backend, state, block);
        }
    } else if (backend->begin_block_children && backend->end_block_children &&
               render_paint_phase_has_content(backend->ctx->paint_phase)) {
        const char* role = block->get_attribute("data-graph-role");
        if (role && strcmp(role, "node") == 0) {
            // an unlabeled graph node still needs its semantic SVG group.
            backend->begin_block_children(backend->ctx, block);
            backend->end_block_children(backend->ctx, block);
        }
    }
    return 0.0;
}

static void render_walk_block_finish(RenderPaintBlockDriver* ctx, ViewBlock* block, void* phase) {
    RenderWalkBlockDriver* driver = static_cast<RenderWalkBlockDriver*>(ctx);
    RenderWalkBlockPhase* p = (RenderWalkBlockPhase*)phase;
    if (!driver || !driver->backend || !driver->state || !block || !p) return;

    RenderBackend* backend = driver->backend;
    RenderWalkState* state = driver->state;

    if (render_paint_phase_has_content(backend->ctx->paint_phase) &&
        !p->stop_after_self && !view_visibility_is_hidden(block) && !view_backface_is_hidden(block) &&
        block->multicol_prop() && block->multicol_prop()->computed_column_count > 1) {
        if (backend->render_column_rules) {
            backend->render_column_rules(backend->ctx, block, state->x, state->y);
        }
    }

    if (render_paint_phase_has_content(backend->ctx->paint_phase) &&
        state->deferred_outline != block && !render_walk_aborted(backend) &&
        backend->render_outline && !view_visibility_is_hidden(block) && !view_backface_is_hidden(block))
        backend->render_outline(backend->ctx, block, state->x, state->y);

    if (p->opened_effect_group) {
        backend->end_effect_group(backend->ctx);
    }

    if (p->opened_legacy_clip) backend->end_clip(backend->ctx);
    if (p->opened_clip) {
        backend->end_clip(backend->ctx);
    }

    if (p->opened_transform) {
        backend->end_transform(backend->ctx);
    }

    state->x = p->pa_x;
    state->y = p->pa_y;
    state->font = p->pa_font;
    state->color = p->pa_color;
    backend->ctx->overflow_clip_transform = p->pa_clip_transform;
    backend->ctx->has_overflow_clip_transform = p->pa_has_clip_transform;
}

void render_walk_block(RenderBackend* backend, RenderWalkState* state, ViewBlock* block) {
    if (!backend || !state || !block) return;
    if (render_walk_aborted(backend)) return;
    if (view_backface_is_hidden(block, BACKFACE_SUBTREE)) return;

    RenderWalkBlockDriver driver = {};
    driver.backend = backend;
    driver.state = state;

    RenderPaintBlockOps ops = {};
    ops.ctx = lam::up(&driver);
    ops.begin = render_walk_block_begin;
    ops.paint_self = render_walk_block_paint_self;
    ops.paint_children = render_walk_block_paint_children;
    ops.finish = render_walk_block_finish;
    render_paint_block_run(&ops, block);
}

void render_walk_inline(RenderBackend* backend, RenderWalkState* state, ViewSpan* span) {
    if (!span) return;
    if (render_walk_aborted(backend)) return;

    FontBox pa_font = state->font;
    Color pa_color = state->color;

    if (span->font) {
        setup_font(state->ui_context, &state->font, span->font);
        if (backend->on_font_change) {
            backend->on_font_change(backend->ctx, span->font);
        }
    }

    if (span->in_line && span->inl()->has_color) {
        state->color = span->inl()->color;
    }

    if (render_paint_phase_has_content(backend->ctx->paint_phase) && backend->visit_element) {
        backend->visit_element(backend->ctx, span,
            state->x + span->x, state->y + span->y);
    }

    // Inline image wrappers carry graphicx trim/clip on their own element.
    bool opened_clip = backend->begin_clip && backend->end_clip &&
        backend->begin_clip(backend->ctx, span,
            state->x + span->x, state->y + span->y, RENDER_CLIP_SHAPE);

    if (View* children = layout_paint_first_child(span)) {
        bool owns_stack = radiant_stack_is_context(span);
        bool paint_layers = owns_stack && render_paint_phase_has_content(backend->ctx->paint_phase);
        ViewBlock* box = lam::unsafe_view_block_api_span(span);
        PaintEffectGroup group = {};
        bool has_effect_group = render_walk_inline_effect_group(span, &group);
        bool opened_effect_group = has_effect_group &&
                                   backend->begin_effect_group && backend->end_effect_group;

        if (opened_effect_group) {
            backend->begin_effect_group(backend->ctx, &group);
        }

        if (backend->begin_inline_children) {
            backend->begin_inline_children(backend->ctx, span);
        }

        if (paint_layers) render_walk_negative_z_descendants(backend, state, box);
        render_walk_children(backend, state, children, owns_stack);
        if (paint_layers) {
            render_walk_positioned_children(backend, state, box);
            render_walk_positive_z_descendants(backend, state, span);
        }

        if (backend->end_inline_children) {
            backend->end_inline_children(backend->ctx, span);
        }

        if (opened_effect_group) {
            backend->end_effect_group(backend->ctx);
        }
    }

    if (opened_clip) backend->end_clip(backend->ctx);

    state->font = pa_font;
    state->color = pa_color;
}

static void render_walk_view(RenderBackend* backend, RenderWalkState* state, View* view) {
    if (!backend || !state || !view) return;
    if (render_text_paint_atomic_hidden(backend->ctx, view)) return;
    if (render_walk_aborted(backend)) return;
    if (view_backface_is_hidden(view, view->is_block() ? BACKFACE_SUBTREE : BACKFACE_SELF)) return;
    RadiantPaintPhaseScope phase(&backend->ctx->paint_phase,
        radiant_stack_is_paint_atomic(view) || radiant_stack_is_float(view) ||
        radiant_stack_is_out_of_flow_positioned(view) || radiant_stack_is_in_flow_positioned_step8(view)
            ? RADIANT_PAINT_ALL : backend->ctx->paint_phase);

    switch (view->view_type) {
        case RDT_VIEW_BLOCK:
        case RDT_VIEW_INLINE_BLOCK:
        case RDT_VIEW_TABLE:
        case RDT_VIEW_TABLE_ROW_GROUP:
        case RDT_VIEW_TABLE_ROW:
        case RDT_VIEW_TABLE_CELL:
        case RDT_VIEW_LIST_ITEM:
            if (backend->render_block) {
                backend->render_block(backend->ctx, lam::view_require_block(view),
                                      state->x, state->y, &state->font, state->color);
            } else {
                render_walk_block(backend, state, lam::view_require_block(view));
            }
            break;

        case RDT_VIEW_INLINE:
            if (backend->render_inline) {
                backend->render_inline(backend->ctx, lam::view_require_element(view),
                                       state->x, state->y, &state->font, state->color);
            } else {
                render_walk_inline(backend, state, lam::view_require_element(view));
            }
            break;

        case RDT_VIEW_TEXT:
            if (!view_visibility_is_hidden(view) && backend->render_text) {
                backend->render_text(backend->ctx, lam::view_require_text(view),
                                     state->x, state->y,
                                     &state->font, state->color);
            }
            break;

        case RDT_VIEW_MARKER:
            if (!view_visibility_is_hidden(view) && backend->render_marker) {
                backend->render_marker(backend->ctx, lam::view_require_element(view),
                                       state->x, state->y,
                                       &state->font, state->color);
            }
            break;

        default:
            break;
    }
}

void render_walk_view_one(RenderBackend* backend, RenderWalkState* state, View* view) {
    render_walk_view(backend, state, view);
}

struct RenderWalkTopLayer {
    RenderBackend* backend;
    RenderWalkState* state;
};

static bool render_walk_top_layer_box(void* context, DomElement*, ViewBlock* box) {
    auto* walk = (RenderWalkTopLayer*)context;
    if (render_walk_aborted(walk->backend)) return false;
    RenderWalkState saved = *walk->state;
    RdtLogicalPoint offset = radiant_top_layer_offset(box);
    walk->state->x += offset.x;
    walk->state->y += offset.y;
    render_walk_view(walk->backend, walk->state, box);
    *walk->state = saved;
    return true;
}

void render_walk_document(RenderBackend* backend, RenderWalkState* state, ViewTree* tree) {
    if (!tree || !tree->root) return;
    render_walk_view(backend, state, tree->root);
    RenderWalkTopLayer walk = {backend, state};
    radiant_visit_top_layer(tree, false, &walk, render_walk_top_layer_box);
}
// replay only the ancestry scopes, so lifted layers keep their local geometry and clipping.
static void render_walk_stacking_path(RenderBackend* backend, RenderWalkState* state,
                                      View* owner, View* target, bool outline_only = false) {
    View* child = radiant_stack_path_child(owner, target);
    if (!child) return;
    if (child == target) {
        RenderWalkState saved = *state;
        RdtLogicalPoint offset = layout_positioned_parent_offset(child);
        state->x -= offset.x; state->y -= offset.y;
        if (outline_only) {
            // replay the original box scopes without repeating its content or semantic visit.
            RenderBackend outline_backend = *backend;
            outline_backend.visit_element = nullptr;
            RenderWalkBlockDriver driver = {};
            driver.backend = &outline_backend;
            driver.state = state;
            void* phase = nullptr;
            ViewBlock* block = lam::view_require_block(child);
            if (render_walk_block_begin(&driver, block, &phase)) {
                driver.phase.stop_after_self = true;
                render_walk_block_finish(&driver, block, phase);
            }
        } else render_walk_view(backend, state, child);
        *state = saved;
        return;
    }
    ViewBlock* block = lam::view_as_block(child);
    if (!block) {
        RenderWalkState saved = *state;
        ViewElement* span = lam::view_as_element(child);
        if (span && span->font) {
            setup_font(state->ui_context, &state->font, span->font);
            if (backend->on_font_change) backend->on_font_change(backend->ctx, span->font);
        }
        if (span && span->in_line && span->inl()->has_color) state->color = span->inl()->color;
        render_walk_stacking_path(backend, state, child, target, outline_only);
        *state = saved;
        return;
    }
    RenderWalkState saved = *state;
    // replay each positioned ancestor in its containing block, just like the target layer.
    RdtLogicalPoint offset = layout_positioned_parent_offset(child);
    state->x += block->x - offset.x; state->y += block->y - offset.y;
    if (block->font) {
        setup_font(state->ui_context, &state->font, block->font);
        if (backend->on_font_change) backend->on_font_change(backend->ctx, block->font);
    }
    if (block->in_line && block->inl()->has_color) state->color = block->inl()->color;
    bool shape_clip = backend->begin_clip && backend->end_clip &&
        backend->begin_clip(backend->ctx, block, state->x, state->y, RENDER_CLIP_SHAPE);
    bool legacy_clip = backend->begin_clip && backend->end_clip &&
        backend->begin_clip(backend->ctx, block, state->x, state->y, RENDER_CLIP_LEGACY);
    bool overflow_applies = radiant_stack_overflow_applies(target, block);
    bool content_clip = overflow_applies && render_walk_begin_contents_clip(backend, state, block);
    render_walk_stacking_path(backend, state, child, target, outline_only);
    render_walk_end_contents_clip(backend, content_clip);
    if (legacy_clip) backend->end_clip(backend->ctx);
    if (shape_clip) backend->end_clip(backend->ctx);
    *state = saved;
}

static void render_walk_owner_layer(RenderBackend* backend, RenderWalkState* state,
        View* owner, View* layer, bool outline_only = false) {
    ViewBlock* block = lam::view_as_block(owner);
    bool overflow_applies = block && radiant_stack_overflow_applies(layer, owner);
    bool content_clip = overflow_applies && render_walk_begin_contents_clip(backend, state, block);
    render_walk_stacking_path(backend, state, owner, layer, outline_only);
    render_walk_end_contents_clip(backend, content_clip);
}

static bool render_walk_stacking_layer(void* context, View* owner, View* layer) {
    RenderWalkBlockDriver* driver = (RenderWalkBlockDriver*)context;
    render_walk_owner_layer(driver->backend, driver->state, owner, layer);
    return true;
}

void render_walk_negative_z_descendants(RenderBackend* backend, RenderWalkState* state, ViewBlock* block) {
    RenderWalkBlockDriver driver = {};
    driver.backend = backend; driver.state = state;
    radiant_stack_visit_negative_z_descendants(block, false, &driver, render_walk_stacking_layer);
}

void render_walk_children(RenderBackend* backend, RenderWalkState* state, View* view, bool defer_positioned) {
    unsigned phases = backend->ctx->paint_phase == RADIANT_PAINT_ALL ? radiant_stack_flow_phases(view) : 0;
    if (phases) {
        // CSS 2.2 E.2: float subtrees sit between block backgrounds and inline foreground.
        for (unsigned index = 0; index < 3; index++) {
            RadiantPaintPhase next = radiant_stack_paint_phase(index);
            if (!(phases & (1u << next))) continue;
            RadiantPaintPhaseScope phase(&backend->ctx->paint_phase, next);
            render_walk_children(backend, state, view, defer_positioned);
        }
        return;
    }
    bool has_step8 = false;
    for (View* child = view; child; child = layout_paint_next(child)) {
        if (render_walk_aborted(backend)) break;
        if (radiant_stack_is_deferred_from_normal_flow(child)) continue;
        if (radiant_stack_is_in_flow_positioned_step8(child)) {
            has_step8 = render_paint_phase_has_content(backend->ctx->paint_phase);
            continue;
        }
        if (!radiant_stack_in_paint_phase(child, backend->ctx->paint_phase)) continue;
        render_walk_view(backend, state, child);
    }
    // CSS 2.1 Appendix E step 8: in-flow positioned siblings paint above the
    // others, in tree order; target_children hit-tests them in reverse.
    // block owners merge these siblings with their absolute chain in step 8.
    if (!has_step8 || defer_positioned) return;
    for (View* child = view; child; child = layout_paint_next(child)) {
        if (render_walk_aborted(backend)) break;
        if (!radiant_stack_is_deferred_from_normal_flow(child) &&
            radiant_stack_is_in_flow_positioned_step8(child) && !radiant_stack_zero_layer_is_lifted(child)) {
            render_walk_view(backend, state, child);
        }
    }
}

void render_walk_positive_z_descendants(RenderBackend* backend, RenderWalkState* state, View* owner) {
    if (!backend || !state || !owner) return;

    RenderWalkBlockDriver driver = {};
    driver.backend = backend; driver.state = state;
    radiant_stack_visit_positive_z_descendants(owner, false, &driver, render_walk_stacking_layer);
}

static void render_walk_positioned_layer(RenderBackend* backend, RenderWalkState* state,
        ViewBlock* owner, ArrayList* layers, int* index) {
    View* layer = (View*)layers->data[(*index)++];
    ViewBlock* block = lam::view_as_block(layer);
    bool defer = !backend->render_block && backend->render_outline && block &&
        block->bound && block->boundary()->outline && !radiant_stack_is_context(layer) &&
        *index < layers->length && radiant_stack_path_child(layer, (View*)layers->data[*index]);
    ViewBlock* saved_outline = state->deferred_outline;
    if (defer) state->deferred_outline = block;
    render_walk_owner_layer(backend, state, owner, layer);
    state->deferred_outline = saved_outline;
    if (!defer || render_walk_aborted(backend)) return;
    // lifted zero-level descendants paint in tree order before their ancestor's outline.
    while (*index < layers->length && !render_walk_aborted(backend) &&
            radiant_stack_path_child(layer, (View*)layers->data[*index]))
        render_walk_positioned_layer(backend, state, owner, layers, index);
    if (!render_walk_aborted(backend))
        render_walk_owner_layer(backend, state, owner, layer, true);
}

void render_walk_positioned_children(RenderBackend* backend, RenderWalkState* state, ViewBlock* block) {
    if (!backend || !state || !block) return;
    RadiantPaintPhaseScope phase(&backend->ctx->paint_phase, RADIANT_PAINT_ALL);
    ArrayList* layers = radiant_stack_collect_positioned_children(block, "[RAD_STACK_POSITIONED]");
    if (!layers) return;
    radiant_stack_sort_in_paint_order(layers);
    int index = 0;
    while (index < layers->length && !render_walk_aborted(backend))
        render_walk_positioned_layer(backend, state, block, layers, &index);
    arraylist_free(layers);
}
