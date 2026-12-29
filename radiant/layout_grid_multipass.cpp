#include "layout.hpp"
#include "event.hpp"
#include "grid_enhanced_adapter.hpp"
#include "tagged.hpp"
#include "lib/recursion_guard.hpp"

extern "C" {
#include "lib/log.h"
#include "lib/memtrack.h"
}
// Multi-pass grid layout implementation
// Follows the same pattern as layout_flex_multipass.cpp
// Forward declarations for static functions
static void layout_grid_item_final_content_multipass(LayoutContext* lycon,
    GridContainerLayout* grid_layout, ViewBlock* grid_item);
static bool prepare_grid_items(LayoutContext* lycon, ViewBlock* grid_container, bool* has_in_flow = nullptr);
static void init_grid_item_view(LayoutContext* lycon, DomNode* child);
static void measure_grid_items(LayoutContext* lycon, GridContainerLayout* grid,
    bool intrinsic_width_contribution = false);
static void layout_final_grid_content(LayoutContext* lycon, GridContainerLayout* grid);
static void layout_grid_absolute_children(LayoutContext* lycon, ViewBlock* container);

static float grid_container_content_size_for_item_percentages(LayoutContext* lycon,
                                                             ViewBlock* grid_container,
                                                             bool horizontal) {
    if (!grid_container) return horizontal ? 0.0f : -1.0f;

    float content_size = layout_block_used_content_size(grid_container, horizontal, false);
    float given_size = layout_block_given_content_size(grid_container, horizontal);
    if (given_size >= 0.0f) return given_size;
    if (horizontal) {
        if (content_size < 0.0f) content_size = 0.0f;
        float declared_size = layout_block_declared_content_size(
            lycon, grid_container, CSS_PROPERTY_WIDTH, true);
        return declared_size >= 0.0f ? declared_size : content_size;
    }
    return content_size > 0.0f ? content_size : -1.0f;
}

static int grid_inline_baseline_track(GridContainerLayout* grid_layout,
                                      bool prefer_last) {
    int baseline_track = 0;
    for (int i = 0; i < grid_layout->item_count; i++) {
        GridItemProp* grid_item = grid_item_prop(grid_layout->grid_items[i]);
        if (!grid_item) continue;
        int item_track = prefer_last ? grid_item->computed_grid_row_end - 1
                                     : grid_item->computed_grid_row_start;
        if (item_track <= 0) continue;
        if (baseline_track == 0 ||
            (prefer_last ? item_track > baseline_track : item_track < baseline_track)) {
            baseline_track = item_track;
        }
    }
    return baseline_track;
}

static void grid_store_inline_baseline(LayoutContext* lycon,
                                       GridContainerLayout* grid_layout,
                                       ViewBlock* grid_container,
                                       bool prefer_last) {
    int baseline_track = grid_inline_baseline_track(grid_layout, prefer_last);
    if (baseline_track == 0) return;

    for (int i = 0; i < grid_layout->item_count; i++) {
        ViewBlock* item = grid_layout->grid_items[i];
        GridItemProp* grid_item = grid_item_prop(item);
        if (!item || !grid_item) continue;
        int item_track = prefer_last ? grid_item->computed_grid_row_end - 1
                                     : grid_item->computed_grid_row_start;
        if (item_track != baseline_track) continue;

        float item_baseline = -1.0f;
        if (item->blk) {
            item_baseline = prefer_last ? item->block()->last_line_baseline
                                        : item->block()->first_line_baseline;
        }
        float form_baseline = item->form_storage()
            ? radiant::layout_form_control_baseline_for_source(item) : 0.0f;
        if (form_baseline > 0.0f) {
            // CSS Grid: the item baseline is measured from the grid area's
            // border-box origin, while the control baseline is local to input.
            item_baseline = item->y + form_baseline;
        } else if (item_baseline <= 0.0f) {
            item_baseline = prefer_last ?
                radiant::compute_element_last_baseline(lycon, item, true) :
                radiant::compute_element_first_baseline(lycon, item, true);
        }
        if (item_baseline >= 0.0f) {
            float vertical_baseline = layout_vertical_item_baseline_from_content_edges(
                grid_container, static_cast<View*>(item));
            // Grid baseline caches are consumed from the border-box origin.
            float grid_baseline = vertical_baseline >= 0.0f
                ? layout_block_start_content_offset(grid_container) + vertical_baseline
                : item_baseline;
            if (vertical_baseline < 0.0f && form_baseline <= 0.0f &&
                (prefer_last || grid_item->anonymous_text_runs)) {
                grid_baseline += item->y;
            }
            if (prefer_last) {
                // The last set comes from an item ending in the block-end-most row;
                // using the first-row cache ignores baseline-source:last.
                grid_container->blk->last_line_baseline = grid_baseline;
                // finalize_block_flow runs after grid layout and persists its active
                // context; without this, it overwrites the grid's last baseline.
                lycon->block.last_line_ascender = grid_baseline;
            } else {
                grid_container->blk->first_line_baseline = grid_baseline;
                // The enclosing block finalizer owns the persistent BlockProp state,
                // so publish the baseline through its active flow context as well.
                lycon->block.first_line_ascender = grid_baseline;
            }
            return;
        }
    }
}

static void grid_store_inline_baselines(LayoutContext* lycon,
                                        GridContainerLayout* grid_layout,
                                        ViewBlock* grid_container) {
    if (!lycon || !grid_layout || !grid_container ||
        grid_container->display.outer != CSS_VALUE_INLINE_BLOCK ||
        grid_container->display.inner != CSS_VALUE_GRID) {
        return;
    }

    if (!grid_container->blk) {
        // CSS Grid §9.1: an inline-grid exports its track baseline to inline flow.
        grid_container->ensure_block(lycon);
    }
    if (!grid_container->blk) return;

    grid_container->blk->first_line_baseline = 0.0f;
    grid_container->blk->last_line_baseline = 0.0f;
    grid_store_inline_baseline(lycon, grid_layout, grid_container, false);
    grid_store_inline_baseline(lycon, grid_layout, grid_container, true);
}

static bool grid_grow_rows_from_final_content(LayoutContext* lycon, GridContainerLayout* grid) {
    if (!grid->computed_rows || grid->computed_row_count <= 0 || grid->item_count == 0) return false;

    ScratchScope scope(&lycon->scratch);
    float* row_maximums = scope.array<float>((size_t)grid->computed_row_count);
    if (!row_maximums) {
        log_error("layout_grid: unable to track row growth for %s", grid->container->source_loc());
        return false;
    }

    using radiant::grid::SizingFunctionType;
    radiant::grid::TrackArray& rows = *grid->computed_rows;
    bool definite_rows = grid->has_explicit_height;
    bool can_grow = false;
    for (int row = 0; row < grid->computed_row_count; row++) {
        const auto& track = rows[row];
        // CSS Grid §11.5–§11.7: in a definite grid an fr row with a fixed
        // minimum takes no final content growth. Finite maxima also cap growth.
        bool flexed = definite_rows && track.max_track_sizing_function.type == SizingFunctionType::Fr;
        SizingFunctionType minimum = track.min_track_sizing_function.type;
        bool allows_growth = radiant::grid::grid_track_allows_content_growth(track) &&
            (!flexed || minimum == SizingFunctionType::Auto || minimum == SizingFunctionType::MinContent ||
             minimum == SizingFunctionType::MaxContent);
        row_maximums[row] = allows_growth ? 0.0f : -1.0f;
        can_grow |= allows_growth;
    }
    if (!can_grow) return false;

    LayoutAxis axis = layout_grid_track_axis(grid, false);
    bool horizontal = axis == LAYOUT_AXIS_X;
    for (int index = 0; index < grid->item_count; index++) {
        ViewBlock* item = grid->grid_items[index];
        GridItemProp* placement = grid_item_prop(item);
        if (!placement || grid_item_shares_rows(grid, item)) continue;
        int row = placement->computed_grid_row_start - 1;
        if (row < 0 || row >= grid->computed_row_count ||
            placement->computed_grid_row_end - 1 != row + 1 || row_maximums[row] < 0.0f) continue;

        float contribution = horizontal ? item->content_width : item->content_height;
        float maximum = layout_axis_given_max_size(item->blk, axis);
        if (maximum >= 0.0f) {
            float border_box = layout_css_size_to_border_box(item->bound, layout_box_sizing(item), maximum, horizontal);
            if (layout_uses_border_box(item)) border_box = layout_floor_border_box_axis(item, border_box, horizontal);
            if (contribution > border_box) contribution = border_box;
        }
        if (definite_rows) {
            // only the automatic minimum can grow a definite row, including the scroll-container zero.
            bool scrolls = item->scroller && layout_overflow_establishes_scroll_container(
                horizontal ? item->scroll()->overflow_x : item->scroll()->overflow_y);
            contribution = radiant::grid_adapter::grid_item_minimum_contribution(
                item, horizontal, contribution, contribution, scrolls);
        }
        if (contribution > row_maximums[row]) row_maximums[row] = contribution;
    }

    bool rows_changed = false;
    for (int row = 0; row < grid->computed_row_count; row++) {
        // apply the tolerance to the row's final maximum against its original base size.
        if (row_maximums[row] >= 0.0f && row_maximums[row] > rows[row].base_size + 0.5f) {
            rows[row].base_size = row_maximums[row];
            rows_changed = true;
        }
    }
    return rows_changed;
}

// Main Entry Point

void layout_grid_content(LayoutContext* lycon, ViewBlock* grid_container) {
    if (!grid_container) return;
    // grid scratch is pass-owned now; count direct grid recursion in the shared DOM stack guard.
    lam::RecursionGuard nesting(&lycon->depth, MAX_LAYOUT_DEPTH);
    if (!nesting) {
        log_error("layout_grid_content: max depth %d exceeded, skipping nested grid %s",
                  MAX_LAYOUT_DEPTH, grid_container->node_name());
        return;
    }

    log_enter();

    LayoutViewScope view_scope(lycon);
    lycon->elmt = lam::up(static_cast<DomNode*>(grid_container));
    lycon->view = lam::up(static_cast<View*>(grid_container));
    // nested grids bypass block layout; generated boxes must precede item collection.
    layout_materialize_pseudo_content(lycon, grid_container);
    // CACHE LOOKUP: Check if we have a cached result for these constraints
    // This avoids redundant layout for repeated measurements with same inputs
    DomElement* dom_elem = lam::dom_require<DOM_NODE_ELEMENT>(grid_container);
    radiant::KnownDimensions known_dims = radiant::layout_known_dimensions_from_context(lycon);
    // Try cache lookup
    radiant::SizeF cached_size;
    // the same total height can contain different inherited row boundaries.
    bool shared_rows = grid_item_shares_rows(lycon->grid_container, grid_container);
    if (!shared_rows && radiant::layout_pass_cache_get(lycon, dom_elem, known_dims, &cached_size, "GRID")) {
        grid_container->width = cached_size.width;
        grid_container->height = cached_size.height;
        log_leave();
        return;
    }
    // EARLY BAILOUT: For ComputeSize mode, check if dimensions are already known
    // This optimization avoids redundant layout when only measurements are needed
    if (lycon->run_mode == radiant::RunMode::ComputeSize) {
        // Check if both dimensions are explicitly set via CSS
        bool has_definite_width = (lycon->block.given_width >= 0);
        bool has_definite_height = (lycon->block.given_height >= 0);

        if (has_definite_width && has_definite_height) {
            // Both dimensions known - can skip full layout
            grid_container->width = lycon->block.given_width;
            grid_container->height = lycon->block.given_height;
            log_leave();
            return;
        }
    }
    // Initialize grid container
    GridLayoutScope grid_scope(lycon, grid_container);
    bool has_in_flow = false;
    if (!lycon->grid_container || !prepare_grid_items(lycon, grid_container, &has_in_flow)) {
        log_leave();
        return;
    }
    // Note: Grid properties (grid-template-columns/rows) may not be populated in embed->grid
    // at this point if they haven't been resolved in resolve_css_style.cpp.
    // The grid algorithm will use defaults in this case.
    if (!has_in_flow) {
        // CSS Grid §11: explicit tracks size an empty grid, even without
        // positioned children that consume its grid lines.
        layout_grid_container(lycon, grid_container);
        layout_grid_absolute_children(lycon, grid_container);
        log_leave();
        return;
    }
    // PASS 1: Content Measurement (for intrinsic track sizing)
    measure_grid_items(lycon, lycon->grid_container);
    // PASS 2: Grid Algorithm Execution
    layout_grid_container(lycon, grid_container);
    // PASS 3: Final Content Layout
    GridContainerLayout* grid_layout = lycon->grid_container;
    if (grid_layout->storage_failed) { log_leave(); return; }
    grid_layout->rows_final = true;
    layout_final_grid_content(lycon, grid_layout);
    if (grid_grow_rows_from_final_content(lycon, grid_layout)) {
        position_grid_items(grid_layout, grid_container, &lycon->scratch);
        // a sibling can grow the final track after intrinsic projection.
        for (int i = 0; i < grid_layout->item_count; i++) {
            ViewBlock* item = grid_layout->grid_items[grid_layout->order.position(i)];
            if (grid_item_shares_rows(grid_layout, item))
                layout_grid_item_final_content_multipass(lycon, grid_layout, item);
        }
    }
    // Re-align items after content is laid out (now items have final heights)
    // This is needed for align-items: center/end to work correctly
    align_grid_items(lycon->grid_container);
    // Apply relative positioning offsets (position:relative + top/left/bottom/right)
    // Must be done AFTER final alignment so offsets are relative to the aligned position
    {
        GridContainerLayout* gl = lycon->grid_container;
        float parent_w = (float)grid_container->width;
        float parent_h = (float)grid_container->height;
        for (int i = 0; i < gl->item_count; i++) {
            ViewBlock* item = gl->grid_items[i];
            if (!item) continue;
            // row growth and stretch can change the scrollport after content layout.
            if (item->scroller) {
                BoxEdges border = layout_boundary_border_edges(item->boundary());
                update_scroller(item, item->content_width + border.right,
                    item->content_height + border.bottom);
            }
            if (!item->position) continue;
            if (item->positionp()->position == CSS_VALUE_STICKY) {
                layout_sticky_positioned(lycon, item);
                continue;
            }
            if (item->positionp()->position != CSS_VALUE_RELATIVE) continue;
            float ox = layout_relative_axis_offset(item, true, parent_w);
            float oy = layout_relative_axis_offset(item, false, parent_h);
            if (ox != 0 || oy != 0) {
                item->x += ox;
                item->y += oy;
            }
        }
    }

    log_info("=== GRID PASS 3 COMPLETE ===");
    layout_grid_resolve_container_size(grid_layout);

    for (int index = 0; grid_layout && index < grid_layout->item_count; index++) {
        ViewBlock* item = grid_layout->grid_items[index];
        GridItemProp* gi = grid_item_prop(item);
        if (!gi || !gi->anonymous_text_runs) continue;
        // the scratch box is absent from the render tree; publish its final movement.
        layout_shift_anonymous_text_runs(gi->anonymous_text_runs,
            item->x - gi->anonymous_text_origin_x,
            item->y - gi->anonymous_text_origin_y);
    }

    // grid areas and item formatters publish physical boxes at their own boundary.
    LayoutContentBox grid_content = layout_content_box(grid_container);
    grid_container->content_width = grid_content.width;
    grid_container->content_height = grid_content.height;

    grid_store_inline_baselines(lycon, lycon->grid_container, grid_container);
    // PASS 4: Absolute Positioned Children
    layout_grid_absolute_children(lycon, grid_container);
    // CACHE STORE: Save computed result for future lookups
    radiant::SizeF result = radiant::size_f(grid_container->width, grid_container->height);
    if (!shared_rows) radiant::layout_pass_cache_store(lycon, dom_elem, known_dims, result, "GRID");
    if (lycon->paged) paged_grid_rows(lycon, grid_container, lycon->grid_container);
    // Cleanup and restore parent context
    grid_scope.close();

    log_leave();
}
struct GridRowProjection {
    GridContainerLayout* parent;
    size_t first;
    const radiant::grid::TrackArray& tracks;
    radiant::grid::ContribArray& contributions;
    bool complete;
};

static float measure_grid_at_width(LayoutContext* lycon, ViewBlock* container, float width, GridRowProjection* project) {
    if (!lycon || !container || width < 0.0f) return 0.0f;
    // row contributions must share placement and solved columns; equal column
    // guesses preserve provisional percentage widths and inflate enclosing flexes.
    radiant::LayoutMeasureScope measure_scope(lycon, container);
    LayoutViewScope view_scope(lycon);
    lycon->view = lam::up(static_cast<View*>(container));
    lycon->available_space = AvailableSpace::make_indefinite();
    lycon->available_space.width = AvailableSize::make_definite(width);
    lycon->block.given_width = lycon->block.content_width = width;
    lycon->block.given_height = -1.0f;
    lycon->block.content_height = 0.0f;
    lycon->block.used_size_owner = nullptr;
    container->view_type = RDT_VIEW_BLOCK;
    container->width = layout_border_size_from_content_box(container, width, true);
    container->height = container->content_height = 0.0f;
    container->content_width = width;
    GridLayoutScope grid_scope(lycon, container);
    if (!lycon->grid_container || !prepare_grid_items(lycon, container)) return 0.0f;
    measure_grid_items(lycon, lycon->grid_container);
    layout_grid_container(lycon, container, project != nullptr);
    GridContainerLayout* nested = lycon->grid_container;
    if (project && nested->shared_rows && !nested->storage_failed) {
        auto children = radiant::grid_adapter::collect_item_contributions(nested, nested->grid_items,
            nested->item_count, false, project->tracks, project->first);
        if (nested->storage_failed) return 0.0f;
        GridRowInsets insets = grid_shared_row_insets(nested, project->parent);
        size_t limit = project->first + nested->explicit_row_count;
        for (auto& child : children) {
            float edges = insets.sum(child.track_start == project->first, child.track_start + child.track_span == limit);
            child.minimum_contribution += edges;
            child.min_content_contribution += edges;
            child.max_content_contribution += edges;
            if (!project->contributions.push_back(child)) return 0.0f;
        }
        project->complete = true;
    }
    return nested->content_height;
}

float measure_grid_height_at_width(LayoutContext* lycon, ViewBlock* container, float width) {
    return measure_grid_at_width(lycon, container, width, nullptr);
}

bool radiant::grid_adapter::project_subgrid_rows(GridContainerLayout* parent, ViewBlock* item,
        size_t first, const TrackArray& tracks, ContribArray& contributions) {
    LayoutContext* lycon = parent->lycon;
    lam::RecursionGuard nesting(&lycon->depth, MAX_LAYOUT_DEPTH);
    if (!nesting) return false;
    float span = grid_item_column_span_size(parent, grid_item_prop(item));
    if (span < 0.0f) return false;
    LayoutContainingBlockScope column_scope(lycon, LAYOUT_AXIS_X, span);
    GridRowProjection project = {parent, first, tracks, contributions, false};
    measure_grid_at_width(lycon, item, grid_item_content_width(lycon, item, span), &project);
    return project.complete;
}

IntrinsicSizes measure_grid_intrinsic_widths(LayoutContext* lycon, ViewBlock* container) {
    IntrinsicSizes result = {};
    if (!lycon || !container) return result;
    for (int query = 0; query < 2; query++) {
        bool minimum = query == 0;
        // intrinsic queries share placement and track sizing, while measurement owns geometry rollback.
        radiant::LayoutMeasureScope measure_scope(lycon, container);
        LayoutViewScope view_scope(lycon);
        lycon->view = lam::up(static_cast<View*>(container));
        lycon->available_space.width = minimum
            ? AvailableSize::make_min_content() : AvailableSize::make_max_content();
        lycon->available_space.height = AvailableSize::make_indefinite();
        lycon->block.given_width = -1.0f;
        lycon->block.content_width = 0.0f;
        // uninitialized views cannot receive computed grid tracks or var() substitutions.
        bool resolve_style = !container->is_block() || !container->styles_resolved() ||
            container->needs_style_recompute();
        container->view_type = RDT_VIEW_BLOCK;
        container->width = 0.0f;
        container->content_width = 0.0f;
        if (resolve_style) dom_node_resolve_style(container, lycon);
        GridLayoutScope grid_scope(lycon, container);
        if (!lycon->grid_container || !prepare_grid_items(lycon, container)) return result;
        // both track queries use the same indefinite containing block. The first
        // stores each child's min/max pair on its GridItemProp; measuring again
        // for max-content doubles every descendant query at each nesting level.
        if (minimum) measure_grid_items(lycon, lycon->grid_container, true);
        bool horizontal_columns = !layout_block_inline_axis_is_vertical(container);
        // physical width queries need row sizing when columns run vertically.
        layout_grid_container(lycon, container, horizontal_columns);
        float extent = horizontal_columns ? lycon->grid_container->content_width
                                          : lycon->grid_container->content_height;
        if (minimum) result.min_content = extent;
        else result.max_content = extent;
    }
    return result;
}

// Pass 0: Style Resolution and View Initialization

static bool prepare_grid_items(LayoutContext* lycon, ViewBlock* grid_container, bool* has_in_flow) {
    log_enter();
    // CSS Grid §11.4: percentage margins/paddings of grid items resolve against the
    // inline size of their grid area (their containing block for percentage purposes).
    // Since grid areas are not yet known, we use the grid container's content-box width
    // as the initial resolution base. This matches CSS Grid spec behaviour where percentage
    // widths/margins/paddings on grid items use the container's definite inline size.
    // (Same pattern as flex layout — see layout_flex.cpp and CSS §8.3.)
    // For an indefinite container (content_width == 0), percentages resolve to 0 (= auto),
    // which is correct per CSS Grid spec §7.2.1.
    float container_content_width = grid_container_content_size_for_item_percentages(
        lycon, grid_container, true);

    float container_content_height = grid_container_content_size_for_item_percentages(
        lycon, grid_container, false);
    float container_inline_size = layout_block_inline_axis_is_vertical(grid_container)
        ? max(container_content_height, 0.0f) : container_content_width;
    // style resolution must see the grid area as the containing block; the
    // scope restores the outer context after every grid-item setup pass.
    LayoutContainingBlockScope grid_parent_scope(
        lycon, container_content_width, container_content_height,
        container_content_height > 0.0f);

    GridContainerLayout* grid = lycon->grid_container;
    LayoutFlattenedItems& projected = grid->projected_items;
    LayoutFlattenedItemPolicy policy = {};
    policy.text = LayoutFlattenedText::Participating;
    policy.initialize_contents = true;
    if (!layout_collect_flattened_items(lycon, grid_container, policy, &projected)) {
        log_error("layout_grid: unable to collect child boxes for %s", grid_container->source_loc());
        log_leave();
        return false;
    }
    if (projected.count > 0) {
        // each projected node contributes at most one solver item.
        grid->grid_items = lam::own_arr(static_cast<ViewBlock**>(scratch_calloc(&lycon->scratch,
            (size_t)projected.count * sizeof(ViewBlock*))));
        if (!grid->grid_items) {
            log_error("layout_grid: unable to allocate item slots for %s", grid_container->source_loc());
            log_leave();
            return false;
        }
    }
    bool has_in_flow_items = false;
    for (int node_index = 0; node_index < projected.count; node_index++) {
        DomNode* child = projected.nodes[node_index];
        if (child->is_text()) {
            set_view(lycon, RDT_VIEW_TEXT, child);
            has_in_flow_items = true;
            continue;
        }
        if (child->is_element()) {
            DomElement* elem = child->as_element();
            // Always resolve styles first (position:absolute may not be known until after cascade)
            init_grid_item_view(lycon, child);
            ViewBlock* elem_block = lam::view_as_block(elem);
            layout_reresolve_percentage_box(elem_block, container_inline_size);
            if (!layout_view_is_abs_or_fixed(elem_block) && !layout_element_is_display_none(elem)) {
                has_in_flow_items = true;
            }
        }
    }

    if (has_in_flow) *has_in_flow = has_in_flow_items;
    log_leave();
    return true;
}

static void init_grid_item_view(LayoutContext* lycon, DomNode* child) {
    if (!child || !child->is_element()) return;

    // CSS Grid style resolution must not leak an item's inherited font into the
    // container pass; later intrinsic queries resolve relative units from the container.
    LayoutFontScope font_scope(lycon);

    DomElement* elem = child->as_element();
    // Resolve and store display value for this element
    // This is crucial for detecting nested grid/flex containers
    elem->display = layout_resolved_display((void*)child);
    // Allocate table-role state before grid blockification; table layout later
    // reads border-spacing from that state even though the grid item is a block.
    bool is_table = elem->display.inner == CSS_VALUE_TABLE;
    bool had_table_prop = is_table && elem->table_prop();
    if (is_table && !had_table_prop) set_view(lycon, RDT_VIEW_TABLE, child);
    // table blockification changes grid participation, not the table role;
    // clearing the view tag after allocating the role makes table layout cast
    // the same storage as a generic block and trips its structural invariant.
    elem->view_type = is_table ? RDT_VIEW_TABLE : RDT_VIEW_BLOCK;
    // Initialize dimensions (will be set by grid algorithm)
    layout_set_view_geometry(elem, 0.0f, 0.0f, 0.0f, 0.0f);
    // Force boundary properties allocation for proper measurement
    elem->ensure_boundary(lycon);
    // The parent-item union is independent of the element-role union, so form
    // controls retain their role data while receiving ordinary grid item state.
    ViewBlock* elem_block = lam::view_as_block(elem);
    if (!grid_item_prop(elem_block)) {
        layout_set_parent_item_kind(lycon, elem, DomElement::PARENT_ITEM_GRID);
    }
    // CRITICAL: Set lycon->view to this element so style resolution
    // applies properties to this element, not some other view
    LayoutViewScope view_scope(lycon);
    lycon->view = lam::up(static_cast<View*>(elem));
    // Resolve styles for this element (CSS cascade, inheritance, etc.)
    // This will now correctly apply padding/margin/border to elem->bound
    dom_node_resolve_style(child, lycon);
    if (elem->blk && grid_item_prop(elem_block)) {
        // cached computed CSS survives role initialization; project it into
        // the grid item's per-pass alignment adapter (D5.5.1).
        GridItemProp* gi = grid_item_prop(elem_block);
        gi->justify_self = elem->block()->rare().justify_self.value;
        gi->align_self_grid = elem->block()->rare().align_self.value;
    }

}
// Pass 1: Content Measurement

static void measure_grid_items(LayoutContext* lycon, GridContainerLayout* grid_layout,
                        bool intrinsic_width_contribution) {
    if (!grid_layout) return;

    log_enter();
    // Iterate through all grid items and measure their content
    ViewBlock* container = lam::view_as_block(lycon->elmt);
    float container_content_width = grid_container_content_size_for_item_percentages(
        lycon, container, true);
    float container_content_height = grid_container_content_size_for_item_percentages(
        lycon, container, false);
    float container_inline_size = layout_block_inline_axis_is_vertical(container)
        ? max(container_content_height, 0.0f) : container_content_width;
    // measurement uses the same percentage containing block as style setup;
    // keeping one scope prevents the two grid passes from diverging.
    LayoutContainingBlockScope grid_parent_scope(
        lycon, container_content_width, container_content_height,
        container_content_height > 0.0f);

    const LayoutFlattenedItems& projected = grid_layout->projected_items;
    for (int node_index = 0; node_index < projected.count; node_index++) {
        DomNode* child = projected.nodes[node_index];
        if (child->is_element()) {
            ViewBlock* item = lam::view_require_block(child);
            // Skip absolute positioned and display:none items
            bool is_absolute = layout_view_is_abs_or_fixed(item);
            if (!is_absolute && !layout_block_is_display_none(item)) {
                // the next intrinsic pass must not reuse the previous final grid area's percentage basis.
                if (item->blk) item->blk->set_ext(layout_prop_pool(lycon), &BlockPropExt::percentage_height_resolved_late, false);
                // row contributions need final column widths; measure only widths in this pass.
                GridItemProp* gi = grid_item_prop(item);
                if (gi) {
                    gi->has_measured_size = false;
                    gi->measured_min_height = gi->measured_max_height = 0.0f;
                }
                IntrinsicSizes widths = calculate_grid_item_intrinsic_sizes(lycon, item, false);
                if (intrinsic_width_contribution) {
                    // intrinsic grid contributions retain the item's authored minimum, including zero.
                    layout_apply_grid_item_min_content_floor(lycon, item, &widths);
                }
                layout_reresolve_percentage_box(item, container_inline_size);
                // Store only WIDTH measurements in the item for later use
                // HEIGHT measurements are intentionally NOT stored here because:
                // - Heights depend on the actual column width (after column sizing)
                // - Row sizing will calculate heights on-demand using item->width
                // This follows CSS Grid spec §11.5 where row sizing happens after column sizing
                if (gi) {
                    gi->measured_min_width = widths.min_content;
                    gi->measured_max_width = widths.max_content;
                    // Note: We don't set measured_min/max_height here.
                    // The calculate_grid_item_intrinsic_sizes function will compute
                    // heights on-demand using the actual column width.
                    gi->has_measured_size = true;  // Indicates width measurements are valid
                }
            }
        }
    }

    log_leave();
}

// Pass 3: Final Content Layout

static void layout_final_grid_content(LayoutContext* lycon, GridContainerLayout* grid_layout) {
    if (!grid_layout) return;

    log_enter();
    log_info("FINAL GRID CONTENT LAYOUT START");
    // Layout content within each grid item with their final sizes
    for (int i = 0; i < grid_layout->item_count; i++) {
        ViewBlock* item = grid_layout->grid_items[grid_layout->order.position(i)];
        if (!item) continue;

        layout_grid_item_final_content_multipass(lycon, grid_layout, item);
    }

    log_info("FINAL GRID CONTENT LAYOUT END");
    log_leave();
}
// Layout final content of a single grid item (multipass version with nested support)
static void layout_grid_item_final_content_multipass(LayoutContext* lycon,
    GridContainerLayout* grid_layout, ViewBlock* grid_item) {
    if (!grid_item) return;

    log_enter();
    log_info("Layout grid item content: item=%p (%s), size=%.0fx%.0f at (%.0f,%.0f)",
             grid_item, grid_item->node_name(),
             grid_item->width, grid_item->height,
             grid_item->x, grid_item->y);

    GridItemProp* placement = grid_item_prop(grid_item);
    if (placement && placement->anonymous_text_runs) {
        layout_anonymous_text_runs(grid_item, placement->anonymous_text_runs,
            lycon, nullptr, true);
        placement->anonymous_text_origin_x = grid_item->x;
        placement->anonymous_text_origin_y = grid_item->y;
        log_leave();
        return;
    }
    LayoutContextScope context_scope(lycon);
    LayoutCounterScope counter_scope;
    if (!counter_scope.enter(lycon, grid_item, grid_item->as_element(), grid_item->display)) {
        log_error("counter scope: cannot allocate grid item frame");
        log_leave();
        return;
    }
    layout_materialize_pseudo_content(lycon, grid_item);

    // The grid area supplies the basis even when a slot projects the item here.
    ViewBlock* grid_container = grid_layout->container;
    bool horizontal = !layout_block_inline_axis_is_vertical(grid_container);
    float grid_item_percentage_base = placement && placement->computed_grid_column_start > 0
        ? (horizontal ? placement->track_area_width : placement->track_area_height)
        : grid_container_content_size_for_item_percentages(lycon, grid_container, horizontal);
    layout_reresolve_percentage_box(grid_item, grid_item_percentage_base);
    // Update font context to use the grid item's own computed font
    // This ensures text nodes inside the item inherit the correct font-size
    if (grid_item->font && lycon->ui_context) {
        setup_font(lycon->ui_context, &lycon->font, grid_item->font);
    }
    // CSS Grid: final item content establishes its own block formatting context;
    // stale parent strut metrics otherwise shift text while breaks stay anchored.
    setup_line_height(lycon, grid_item);
    layout_setup_block_font_metrics(lycon);
    lycon->block.block_container_font = lam::up(lycon->font.style);
    // Calculate content area dimensions accounting for box model
    LayoutContentBox content = layout_content_box(grid_item);
    float content_width = content.width;
    float content_height = content.height;
    float content_x_offset = content.offset_x;
    float content_y_offset = content.offset_y;
    // Set up block formatting context for nested content
    lycon->block.content_width = content_width;
    lycon->block.content_height = content_height;
    lycon->block.given_width = content_width;
    lycon->block.given_height = -1;  // Auto height
    lycon->block.advance_y = content_y_offset;  // Start after padding/border top
    lycon->block.max_width = 0;
    lycon->elmt = lam::up(static_cast<DomNode*>(grid_item));
    // CSS 2.1 §9.2.1: grid-item content establishes its own block direction;
    // final grid layout bypasses setup_inline, so copy it into this context.
    if (grid_item->blk) {
        lycon->block.text_align = grid_item->block()->text_align;
        lycon->block.direction = grid_item->block()->direction;
    }
    // nested formatting owners receive the actual floating-point content box.
    line_init(lycon, content_x_offset, content_x_offset + content_width);
    // Check if this grid item is itself a grid or flex container (nested)
    if (layout_is_svg_viewport(grid_item->tag())) {
        // SVG children are not flow items; only foreignObject establishes HTML layout.
        layout_svg_foreign_objects(lycon, grid_item->as_element());
        grid_item->content_width = content_width;
        grid_item->content_height = content_height;
        log_leave();
        return;
    } else if (layout_element_is_css_replaced(grid_item->as_element())) {
        // definite grid sizing can skip intrinsic queries, but painting still needs the resource.
        layout_ensure_replaced_image_surface(lycon, grid_item, grid_item->as_element());
        // replaced content has no CSS flow to finalize; grid already resolved its used box.
        grid_item->content_width = content_width;
        grid_item->content_height = content_height;
        log_leave();
        return;
    } else if (grid_item->display.inner == CSS_VALUE_GRID) {
        log_info(">>> NESTED GRID DETECTED: item=%p (%s)", grid_item, grid_item->node_name());
        // Recursively handle nested grid
        {
            LayoutContainingBlockScope item_parent_scope(
                lycon, LAYOUT_AXIS_X, grid_item_percentage_base);
            GridContainerLayout* parent_grid = lycon->grid_container;
            bool horizontal_rows = layout_block_inline_axis_is_vertical(grid_item);
            LayoutAxis row_axis = horizontal_rows ? LAYOUT_AXIS_X : LAYOUT_AXIS_Y;
            bool parent_inline = layout_axis_is_inline_for_block(parent_grid->container, row_axis);
            CssSelfAlignment alignment = resolve_grid_item_self_alignment_detail(grid_item,
                grid_item_prop(grid_item), parent_grid->container,
                parent_inline ? parent_grid->justify_items : parent_grid->align_items, horizontal_rows);
            // only stretch or an authored size assigns the nested grid's block extent.
            bool assigned = layout_axis_has_given_size(grid_item, horizontal_rows) ||
                alignment.value == CSS_VALUE_STRETCH;
            lycon->block.used_size_owner = assigned ? lam::up(grid_item) : nullptr;
            layout_grid_content(lycon, grid_item);
            grid_item->content_height = grid_item->height;
        }

    } else if (grid_item->display.inner == CSS_VALUE_FLEX) {
        log_info(">>> NESTED FLEX DETECTED: item=%p (%s)", grid_item, grid_item->node_name());
        // Use flex layout for nested flex container
        // The flex layout will initialize its own flex items with init_flex_item_view
        // Do NOT call init_grid_item_view for flex children - they are flex items, not grid items!
        extern void layout_flex_container_with_nested_content(LayoutContext* lycon, ViewBlock* flex_container);
        {
            LayoutContainingBlockScope item_parent_scope(
                lycon, LAYOUT_AXIS_X, grid_item_percentage_base);
            layout_flex_container_with_nested_content(lycon, grid_item);
            // alignment consumes the completed formatter size, not a new intrinsic estimate.
            grid_item->content_height = grid_item->height;
        }

    } else if (grid_item->display.inner == CSS_VALUE_TABLE) {
        // A table keeps its own role while gi describes participation in this grid.
        LayoutViewScope view_scope(lycon);
        lycon->view = lam::up(grid_item);
        bool has_table_max_constraint = false;
        if (grid_item->is_element() && grid_item->as_element()->specified_style) {
            CssDeclaration* max_width = style_tree_get_declaration(
                grid_item->as_element()->specified_style, CSS_PROPERTY_MAX_WIDTH);
            CssDeclaration* max_height = style_tree_get_declaration(
                grid_item->as_element()->specified_style, CSS_PROPERTY_MAX_HEIGHT);
            has_table_max_constraint = (max_width && max_width->value) ||
                (max_height && max_height->value);
        }
        if (has_table_max_constraint && grid_item->blk) {
            // max-constrained grid tables receive a definite used box from grid
            // stretch before their empty table tracks are distributed.
            grid_item->block_mut()->given_width = content_width;
            grid_item->block_mut()->given_width_type = CSS_VALUE__UNDEF;
            grid_item->block_mut()->given_height = content_height;
            grid_item->block_mut()->given_height_type = CSS_VALUE__UNDEF;
        }
        layout_table_content(lycon, grid_item, grid_item->display);
    } else {
        // the grid owns the used box; the shared formatter owns its internal
        // lines, physical publication, overflow and exported baseline sets.
        BlockContext flow_parent = lycon->block;
        layout_setup_assigned_block_context(lycon, grid_item, &flow_parent, content_width, content_height);
        lycon->view = lam::up(grid_item);
        lycon->elmt = lam::up(static_cast<DomNode*>(grid_item));
        setup_line_height(lycon, grid_item);
        layout_setup_block_font_metrics(lycon);
        lycon->block.block_container_font = lam::up(lycon->font.style);
        setup_inline(lycon, grid_item);
        layout_block_inner_content(lycon, grid_item);
        log_leave();
        return;
    }
    // nested grid dimensions/baselines belong to its formatter, not the parent's flow cursor.
    if (grid_item->display.inner != CSS_VALUE_GRID) {
        // Update grid item content dimensions
        // Note: max_width and advance_y are relative to the content box
        // We need to add padding for the full content dimensions
        layout_reresolve_percentage_box(grid_item, grid_item_percentage_base);
        grid_item->content_width = lycon->block.max_width;
        if (grid_item->display.inner != CSS_VALUE_FLEX) {
            grid_item->content_width += layout_axis_padding_end(grid_item->boundary(), LAYOUT_AXIS_X);
            grid_item->content_height = lycon->block.advance_y +
                layout_axis_padding_end(grid_item->boundary(), LAYOUT_AXIS_Y);
        }

        if (grid_item->blk) {
            // Grid item layout bypasses finalize_block_flow, so retain both
            // in-flow baseline sets for the inline-grid container.
            grid_item->blk->first_line_baseline = lycon->block.first_line_ascender;
            grid_item->blk->last_line_baseline = lycon->block.last_line_ascender;
        }
    }
    log_info("Grid item content layout complete: %s, content=%.0fx%.0f",
             grid_item->node_name(), grid_item->content_width, grid_item->content_height);
    log_leave();
}
// Grid Absolute Positioning Helpers
// Calculate track positions for a given axis
// Returns an array of (track_count + 1) positions representing grid line positions,
// allocated in the caller's scope
static float* calculate_grid_line_positions(GridContainerLayout* grid_layout, ScratchScope* scope,
                                            LayoutAxis axis, float container_offset,
                                            int* out_line_count) {
    if (!grid_layout || !grid_layout->lycon) return nullptr;
    bool row_axis = axis == LAYOUT_AXIS_Y;
    int track_count = row_axis ? grid_layout->computed_row_count : grid_layout->computed_column_count;
    // We need (track_count + 1) positions for grid lines
    int line_count = track_count + 1;
    float* positions = scope->array_zero<float>((size_t)line_count);
    if (!positions) return nullptr;

    layout_grid_track_positions(grid_layout, !row_axis, positions);
    for (int index = 0; index < line_count; index++) positions[index] += container_offset;

    *out_line_count = line_count;
    return positions;
}
// Compute the containing block for an absolutely positioned grid item
// Based on its grid-column and grid-row properties
// Returns true if grid area was computed, false if should use normal containing block
static bool compute_grid_area_for_absolute(
    GridContainerLayout* grid_layout,
    ViewBlock* container,
    ViewBlock* item,
    float* out_x, float* out_y, float* out_width, float* out_height
) {
    if (!grid_layout || !container || !item) return false;
    // placement applies only when this grid establishes the child's containing block.
    if (!item->position || find_containing_block(item, item->positionp()->position) != container)
        return false;
    GridItemProp* gi = grid_item_prop(item);
    if (!gi || (!gi->has_explicit_grid_column_start && !gi->has_explicit_grid_column_end &&
                !gi->has_explicit_grid_row_start && !gi->has_explicit_grid_row_end)) return false;

    LayoutAxisPair<float> offsets = {};
    LayoutAxisPair<int> line_counts = {};
    LayoutAxisPair<float*> positions = {};
    ScratchScope scope(&grid_layout->lycon->scratch);
    for (int i = LAYOUT_AXIS_X; i <= LAYOUT_AXIS_Y; i++) {
        LayoutAxis axis = (LayoutAxis)i;
        positions[axis] = calculate_grid_line_positions(
            grid_layout, &scope, axis, offsets[axis], &line_counts[axis]);
    }

    if (!positions[LAYOUT_AXIS_X] || !positions[LAYOUT_AXIS_Y]) {
        return false;
    }
    // CSS Grid §9.1: For absolutely positioned items, when a start or end is auto,
    // the containing block extends to the outer edge of the padding box at that end.
    // This is the BORDER edge (not the content/padding), so it includes padding but not border.
    LayoutAxisPair<float> auto_start = {}, auto_end = {};
    for (LayoutAxis track_axis : layout_axes()) {
        bool columns = track_axis == LAYOUT_AXIS_X;
        LayoutAxis physical = layout_grid_track_axis(grid_layout, columns);
        bool forward = layout_logical_start_is_physical_start(container, physical);
        float start_padding = layout_axis_padding_start(container->bound, physical);
        float end_padding = layout_axis_padding_end(container->bound, physical);
        auto_start[track_axis] = -(forward ? start_padding : end_padding);
        auto_end[track_axis] = (columns ? grid_layout->content_width : grid_layout->content_height) +
            (forward ? end_padding : start_padding);
    }
    LayoutAxisPair<float> start = {}, end = {};
    for (LayoutAxis axis : layout_axes()) {
        bool rows = axis == LAYOUT_AXIS_Y;
        int tracks = rows ? grid_layout->explicit_row_count : grid_layout->explicit_column_count;
        int negative = rows ? grid_layout->negative_implicit_row_count : grid_layout->negative_implicit_column_count;
        GridResolvedEdges edges = grid_resolve_item_edges(grid_layout, gi, rows, tracks);
        edges.start += negative;
        edges.end += negative;
        // out-of-flow references never create tracks; missing edges use the padding box.
        bool has_start = edges.has_start && edges.start >= 1 && edges.start <= line_counts[axis];
        bool has_end = edges.has_end && edges.end >= 1 && edges.end <= line_counts[axis];
        start[axis] = has_start ? positions[axis][edges.start - 1] : auto_start[axis];
        end[axis] = has_end ? positions[axis][edges.end - 1] : auto_end[axis];
        if (start[axis] > end[axis]) {
            float swap = start[axis];
            start[axis] = end[axis];
            end[axis] = swap;
        }
    }

    Rect area = layout_grid_area_rect(grid_layout, start.x, start.y, end.x - start.x, end.y - start.y);
    *out_x = area.x;
    *out_y = area.y;
    *out_width = area.width;
    *out_height = area.height;

    return true;
}

static void layout_grid_abs_prepare_child(LayoutContext* lycon, ViewBlock* container,
    AbsStaticContext* ctx, AbsChildLayoutState* state) {
    (void)lycon;
    state->has_grid_area = compute_grid_area_for_absolute(ctx->grid, container,
        state->child_block, &state->grid_area_x, &state->grid_area_y,
        &state->grid_area_width, &state->grid_area_height);
    state->parent_line.left = state->containing_block.padding_x;
    state->parent_block.advance_y = state->containing_block.padding_y;
}

static void layout_grid_abs_after_child(LayoutContext* lycon, ViewBlock* container,
    AbsStaticContext* ctx, AbsChildLayoutState* state) {
    (void)lycon;  (void)container;
    ViewBlock* child_block = state->child_block;
    if (!child_block || !child_block->position) return;

    LayoutContainingBlock cb = state->containing_block;
    GridContainerLayout* grid_layout = ctx->grid;

    if (state->has_grid_area) {
        GridItemProp* gi = grid_item_prop(child_block);
        if (gi) {
            // Retain the resolved containing block for late percentage passes.
            gi->track_base_x = state->grid_area_x;
            gi->track_base_y = state->grid_area_y;
            gi->track_area_width = state->grid_area_width;
            gi->track_area_height = state->grid_area_height;
        }
        // the shared positioned solver already used this area's constraints and offsets.
        return;
    }

    GridItemProp* gi = grid_item_prop(child_block);
    if (!gi) return;

    LayoutAxisPair<float> available = layout_axis_pair(cb.padding_width, cb.padding_height);
    LayoutAxisPair<int> self_alignment = {gi->justify_self, gi->align_self_grid};
    LayoutAxisPair<int> container_alignment = {
        grid_layout ? grid_layout->justify_items : CSS_VALUE_STRETCH,
        grid_layout ? grid_layout->align_items : CSS_VALUE_STRETCH
    };
    for (int i = LAYOUT_AXIS_X; i <= LAYOUT_AXIS_Y; i++) {
        LayoutAxis axis = (LayoutAxis)i;
        LayoutAxisRefs refs(child_block, axis);
        if (refs.has_any_inset()) continue;
        int alignment = axis == LAYOUT_AXIS_X
            ? radiant::resolve_justify_self(self_alignment[axis], container_alignment[axis])
            : radiant::resolve_align_self(self_alignment[axis], container_alignment[axis]);
        float free_space = available[axis] - refs.get_size() -
            refs.margin_start() - refs.margin_end();
        // CSS Align maps logical start/end through the grid container direction.
        float offset = layout_self_alignment_offset(
            static_cast<CssEnum>(alignment), false, container, axis, free_space);
        float previous_position = refs.get_position();
        // CSS Grid §9.1: the static-position rectangle starts at the grid
        // padding edge; convert the initial static edge to that rectangle's
        // physical start before applying the logical alignment offset.
        float static_start = layout_logical_start_is_physical_start(container, axis)
            ? previous_position : previous_position - free_space;
        refs.set_position(static_start + offset);
    }
}

static void layout_grid_absolute_children(LayoutContext* lycon, ViewBlock* container) {
    GridContainerLayout* grid = lycon->grid_container;
    AbsStaticContext ctx = {};
    ctx.kind = ABS_STATIC_GRID;
    ctx.containing_block = layout_containing_block_for_view(container);
    ctx.grid = lam::up(grid);
    ctx.prepare_child = layout_grid_abs_prepare_child;
    ctx.after_child = layout_grid_abs_after_child;
    layout_absolute_children_in_context(lycon, container, &ctx, grid->projected_items);
}
