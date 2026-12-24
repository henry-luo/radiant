#include "layout.hpp"
#include "tagged.hpp"
#include "lib/hashmap_helpers.h"

struct ContentBoundsEntry {
    ViewElement* element;
    LayoutContentBounds bounds;
};
HASHMAP_DEFINE_PTRKEY(content_bounds, ContentBoundsEntry, element)

// only full scrollable bounds enter the cache. Scalar sizing can run during a mutable layout pass.
template<bool both>
static LayoutContentBounds layout_measure_content(ViewElement* elem, LayoutAxis requested,
                                                  bool include_out_of_flow, HashMap* cache) {
    LayoutContentBounds result = {};
    if (!elem) return result;
    ContentBoundsEntry key = {elem, {}};
    if (cache) {
        const auto* found = (const ContentBoundsEntry*)hashmap_get(cache, &key);
        if (found) return found->bounds;
    }
    auto include = [&](LayoutAxis axis, float start, float end) {
        result.low[axis] = min(result.low[axis], start);
        result.high[axis] = max(result.high[axis], end);
    };
    for (View* child = elem->first_child; child; child = child->next()) {
        // paint/scroll extents include structural table boxes; flow sizing keeps its narrower classification.
        if (include_out_of_flow ? child->is_block() : layout_view_is_block_flow_box(child)) {
            ViewElement* child_elem = lam::view_require_element(child);
            if (layout_element_is_display_none(child_elem)) {
                continue;
            }
            ViewBlock* child_block = lam::view_as_block(child_elem);
            bool child_is_fixed = child_block && child_block->position &&
                child_block->positionp()->position == CSS_VALUE_FIXED;
            bool child_is_out_of_flow = child_block &&
                layout_view_is_abs_or_fixed(child_block);
            // paint bounds include floating overflow; normal-flow measurements exclude it.
            if (child_is_fixed ||
                (child_is_out_of_flow && !include_out_of_flow) ||
                (child_block && element_has_float(child_block) && !include_out_of_flow)) {
                continue;
            }

            bool visible = !child_block || !child_block->scroller ||
                (child_block->scroll()->overflow_x == CSS_VALUE_VISIBLE &&
                 child_block->scroll()->overflow_y == CSS_VALUE_VISIBLE);
            LayoutContentBounds nested = {};
            if (visible)
                nested = layout_measure_content<both>(child_elem, requested, include_out_of_flow, cache);
            for (LayoutAxis axis : layout_axes()) {
                if (!both && axis != requested) continue;
                float pos = layout_axis_pos(child_elem, axis);
                float size = layout_axis_size(child_elem, axis);
                include(axis, pos + nested.low[axis], pos + max(size, nested.high[axis]));
            }
        } else if (child->view_type == RDT_VIEW_TEXT) {
            ViewText* text = lam::view_require<RDT_VIEW_TEXT>(child);
            for (TextRect* rect = text ? text->rect : nullptr; rect; rect = rect->next) {
                if (both || requested == LAYOUT_AXIS_X) include(LAYOUT_AXIS_X, rect->x, rect->x + rect->width);
                if (both || requested == LAYOUT_AXIS_Y) include(LAYOUT_AXIS_Y, rect->y, rect->y + rect->height);
            }
        }
    }
    if (cache) {
        key.bounds = result;
        hashmap_set(cache, &key);
    }
    return result;
}

LayoutContentBounds layout_scrollable_content_bounds(ViewElement* elem, HashMap** frame_cache) {
    if (frame_cache && !*frame_cache) *frame_cache = content_bounds_new(32);
    return layout_measure_content<true>(elem, LAYOUT_AXIS_X, true, frame_cache ? *frame_cache : nullptr);
}

void layout_in_flow_content_bounds(ViewElement* elem, LayoutAxis axis, bool include_out_of_flow,
                                   float* out_min, float* out_max) {
    LayoutContentBounds bounds = layout_measure_content<false>(elem, axis, include_out_of_flow, nullptr);
    if (out_min) *out_min = bounds.low[axis];
    if (out_max) *out_max = bounds.high[axis];
}

float layout_in_flow_content_extent(ViewElement* elem, LayoutAxis axis,
                                    bool include_out_of_flow) {
    float min_edge = 0.0f;
    float max_edge = 0.0f;
    layout_in_flow_content_bounds(
        elem, axis, include_out_of_flow, &min_edge, &max_edge);
    return max_edge;
}
