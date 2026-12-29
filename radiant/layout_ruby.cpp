#include "layout_ruby.hpp"
#include "layout_bidi.hpp"
#include "tagged.hpp"
#include <float.h>

// tier-3: one scratch scope owns the virtual box tree and its column measures.
// source nodes keep their DOM parents/siblings; anonymous boxes borrow node ranges.
struct LayoutRubyTextRun {
    DomNode* source;
    DomNode* root;
    LayoutTextBreakPlan plan;
    size_t source_start, source_length;
    size_t first, last;
};

struct LayoutRubyTextFragment {
    LayoutRubyTextRun* runs;
    size_t run_count;
    size_t first_run, end_run;
    LayoutTextBreakPlan plan;
    size_t first, last; // selected indices into the original-source opportunity plan
    bool emitted;
};

struct RubyDistribution {
    TextRect* first_rect;
    TextRect* last_rect;
    View* first_leaf;
    View* last_leaf;
    float leading, trailing, per_gap;
};

struct LayoutRubyBox {
    DomNode** nodes;
    int node_count;
    DomElement* element;
    LayoutRubyBox* next;
    int column;
    int span;
    bool whitespace;
    bool spanning;
    bool hidden;
    bool has_forced_break;
    IntrinsicSizes sizes;
    float natural_start;
    float natural_width;
    RubyDistribution spacing;
    LayoutRubyTextFragment* fragment;
    bool fragmented;
    int fragment_line;
};

struct LayoutRubyLevel {
    DomElement* element;
    DomNode** nodes;
    int node_count;
    bool* discarded;
    LayoutRubyBox* first;
    LayoutRubyBox* last;
    LayoutRubyLevel* next;
    int box_count;
    bool annotation;
    LayoutContextScope* base_flow; // borrowed only while emitting this reading
    Linebox line;
};

struct LayoutRubyColumn {
    float min_content;
    float max_content;
    bool present;
};

struct LayoutRubySegment {
    LayoutRubyLevel base;
    LayoutRubyLevel* annotations;
    LayoutRubyLevel* last_annotation;
    LayoutRubySegment* next;
    LayoutRubySegment* flow_source; // prepared columns retain their shared normalized level owner
    LayoutRubyColumn* columns;
    int column_count;
    int source_start;
    int source_end;
    int line_number;
    bool placed;
    float width;
    float visual_start;
    float group_width[2];
    float remaining_width[2];
    float prefix_width;
    bool has_text_flow;
    bool can_fragment_text;
    bool group_reaches_end[2];
};

enum class RubySourceFlow : uint8_t { Base, Annotation, Discard };

struct LayoutRubyModel {
    const LayoutRubyRun* run;
    LayoutRubySegment* first;
    LayoutRubySegment* last;
    DomNode** nodes;
    int node_count;
    RubySourceFlow* source_flow;
    bool failed;
};

template <typename Callback>
static void ruby_for_each_level(LayoutRubySegment* segment, Callback visit) {
    visit(&segment->base);
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) visit(level);
}

static LayoutRubySegment* ruby_source_segment(LayoutRubySegment* segment) {
    return segment->flow_source ? segment->flow_source : segment;
}

// line callbacks borrow only segments already committed by the active formatter.
struct LayoutRubyFlowScope {
    LayoutContext* context;
    LayoutRubyFlowScope* previous;
    ViewSpan* ruby;
    LayoutRubyModel* model;
    LayoutRubyFlowScope(LayoutContext* layout, ViewSpan* owner, LayoutRubyModel* selected);
    ~LayoutRubyFlowScope();
    LayoutRubyFlowScope(const LayoutRubyFlowScope&) = delete;
    LayoutRubyFlowScope& operator=(const LayoutRubyFlowScope&) = delete;
};
LAM_NODE_OF(LayoutRubyFlowScope, NodeStack);

LayoutRubyFlowScope::LayoutRubyFlowScope(LayoutContext* layout, ViewSpan* owner, LayoutRubyModel* selected)
    : context(layout), previous(layout->active_ruby_flow.get()), ruby(owner), model(selected) {
    context->active_ruby_flow = lam::up(this);
}
LayoutRubyFlowScope::~LayoutRubyFlowScope() { context->active_ruby_flow = lam::up(previous); }

struct RubyBuildContext {
    LayoutContext* layout;
    ScratchScope* scope;
    LayoutRubyModel* model;
    bool initialize_contents;
};

static int ruby_collect_nodes(RubyBuildContext* context, DomElement* element,
                             DomNode*** result, const LayoutRubyRun* run = nullptr) {
    LayoutFlattenedItems projected = {};
    LayoutFlattenedItemPolicy policy = {};
    policy.text = LayoutFlattenedText::All;
    policy.initialize_contents = context->initialize_contents;
    if (run) {
        policy.first = run->first;
        policy.last = run->last;
    }
    if (!layout_collect_flattened_items(context->layout, element, policy, &projected, context->scope)) {
        context->model->failed = true;
        return 0;
    }
    *result = projected.nodes.get();
    return projected.count;
}

static CssEnum ruby_node_role(DomNode* node) {
    return node && node->is_element() ? layout_resolved_display(node).inner.mode() : CSS_VALUE_FLOW;
}

static bool ruby_node_in_flow(DomNode* node) {
    return node && (!node->is_element() ||
        !layout_element_is_out_of_flow(node->as_element()));
}

static bool ruby_nodes_are_whitespace(DomNode** nodes, int count) {
    if (count <= 0) return false;
    for (int index = 0; index < count; index++) {
        if (!nodes[index]->is_text() || layout_text_node_has_content(nodes[index])) return false;
    }
    return true;
}

static LayoutRubySegment* ruby_append_segment(RubyBuildContext* context) {
    LayoutRubySegment* segment = context->scope->array_zero<LayoutRubySegment>(1);
    if (!segment) { context->model->failed = true; return nullptr; }
    segment->source_start = -1;
    segment->line_number = -1;
    if (context->model->last) context->model->last->next = segment;
    else context->model->first = segment;
    context->model->last = segment;
    return segment;
}

static LayoutRubyLevel* ruby_append_annotation_level(RubyBuildContext* context,
                                                    LayoutRubySegment* segment) {
    if (!segment) return nullptr;
    LayoutRubyLevel* level = context->scope->array_zero<LayoutRubyLevel>(1);
    if (!level) { context->model->failed = true; return nullptr; }
    level->annotation = true;
    if (segment->last_annotation) segment->last_annotation->next = level;
    else segment->annotations = level;
    segment->last_annotation = level;
    return level;
}

static void ruby_append_box(RubyBuildContext* context, LayoutRubyLevel* level,
        DomNode** nodes, int count, DomElement* element, bool whitespace) {
    if (!level || count <= 0) return;
    LayoutRubyBox* box = context->scope->array_zero<LayoutRubyBox>(1);
    if (!box) { context->model->failed = true; return; }
    box->nodes = nodes;
    box->node_count = count;
    box->element = element;
    box->whitespace = whitespace;
    // CSS Ruby §2.3.2: whitespace pairs between units without consuming a unit.
    box->column = whitespace ? max(0, level->box_count * 2 - 1) : level->box_count * 2;
    box->span = 1;
    if (!whitespace) level->box_count++;
    if (level->last) level->last->next = box;
    else level->first = box;
    level->last = box;
}

static int ruby_filter_in_flow(RubyBuildContext* context, DomNode** nodes,
                              int count, DomNode*** result, int** origins) {
    *result = context->scope->array_zero<DomNode*>((size_t)count);
    *origins = context->scope->array_zero<int>((size_t)count);
    if ((!*result || !*origins) && count) { context->model->failed = true; return 0; }
    int retained = 0;
    for (int index = 0; index < count; index++) {
        if (ruby_node_in_flow(nodes[index])) {
            (*origins)[retained] = index;
            (*result)[retained++] = nodes[index];
        }
    }
    return retained;
}

static void ruby_build_explicit_level(RubyBuildContext* context,
        LayoutRubyLevel* level, DomElement* element) {
    if (!level) return;
    level->element = element;
    // table fixup replaces the level's direct children. Capture the projected
    // boxes after that replacement so we cannot replay detached table cells.
    if (context->initialize_contents) wrap_orphaned_table_children(context->layout, element);
    level->node_count = ruby_collect_nodes(context, element, &level->nodes);
    level->discarded = context->scope->array_zero<bool>((size_t)level->node_count);
    if (!level->discarded && level->node_count) { context->model->failed = true; return; }
    DomNode** nodes = nullptr;
    int* origins = nullptr;
    int count = ruby_filter_in_flow(context, level->nodes, level->node_count, &nodes, &origins);
    CssEnum unit_role = level->annotation ? CSS_VALUE_RUBY_TEXT : CSS_VALUE_RUBY_BASE;
    for (int index = 0; index < count;) {
        if (ruby_node_role(nodes[index]) == unit_role) {
            ruby_append_box(context, level, nodes + index, 1, nodes[index]->as_element(), false);
            index++;
            continue;
        }
        int first = index++;
        while (index < count && ruby_node_role(nodes[index]) != unit_role) index++;
        bool whitespace = ruby_nodes_are_whitespace(nodes + first, index - first);
        // CSS Ruby §2.2: anonymous whitespace at either level edge is discarded.
        if (whitespace && (first == 0 || index == count) && index - first != count) {
            for (int cursor = first; cursor < index; cursor++) level->discarded[origins[cursor]] = true;
            continue;
        }
        ruby_append_box(context, level, nodes + first, index - first, nullptr, whitespace);
    }
    if (level->annotation && level->first == level->last && level->first &&
        !level->first->element && !level->first->whitespace) {
        level->first->spanning = true;
    }
}

static void ruby_append_box_text(StrBuf* text, LayoutRubyBox* box) {
    for (int index = 0; index < box->node_count; index++) {
        DomNode* node = box->nodes[index];
        if (dom_is_generated_pseudo_node(node)) {
            // the pseudo is itself a Ruby unit. Its content belongs to this
            // comparison even though the originating element's DOM omits it.
            for (DomNode* child = node->as_element()->first_child; child; child = child->next_sibling)
                dom_collect_text_content(child, text);
        } else dom_collect_text_content(node, text);
    }
}

static void ruby_resolve_annotation_hiding(LayoutRubyModel* model, DomElement* ruby) {
    StrBuf* base_text = strbuf_new();
    StrBuf* annotation_text = strbuf_new();
    if (!base_text || !annotation_text) {
        strbuf_free(base_text); strbuf_free(annotation_text);
        model->failed = true;
        return;
    }
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
            for (LayoutRubyBox* annotation = level->first; annotation; annotation = annotation->next) {
                DomElement* owner = annotation->element ? annotation->element : level->element ? level->element : ruby;
                annotation->hidden = css_prop_compute_cascaded_keyword(owner, CSS_PROPERTY_VISIBILITY,
                    CSS_VALUE_VISIBLE) == CSS_VALUE_COLLAPSE;
                if (annotation->hidden) continue;
                strbuf_reset(base_text); strbuf_reset(annotation_text);
                for (LayoutRubyBox* base = segment->base.first; base; base = base->next) {
                    if (annotation->spanning || base->column == annotation->column) ruby_append_box_text(base_text, base);
                }
                ruby_append_box_text(annotation_text, annotation);
                // CSS Ruby §2.4 compares source text before collapse/transform,
                // after pairing so hidden readings never shift later associations.
                annotation->hidden = base_text->length == annotation_text->length &&
                    (base_text->length == 0 || memcmp(base_text->str, annotation_text->str, base_text->length) == 0);
            }
        }
    }
    strbuf_free(base_text); strbuf_free(annotation_text);
}

static RubySourceFlow ruby_space_flow(DomNode* before, DomNode* after) {
    CssEnum previous = before ? ruby_node_role(before) : CSS_VALUE__UNDEF;
    CssEnum following = after ? ruby_node_role(after) : CSS_VALUE__UNDEF;
    // ordinary inline content and adjacent text form one anonymous base.
    if ((before && !css_display_is_ruby_internal(previous)) ||
            (after && !css_display_is_ruby_internal(following))) return RubySourceFlow::Base;
    if (previous == CSS_VALUE_RUBY_TEXT && following == CSS_VALUE_RUBY_TEXT) {
        // FT-20 pairs the separator with the next empty reading. The base
        // line owns collapse and wrapping, including across empty inline markup.
        auto empty = [](DomNode* reading) {
            return !layout_inline_text_edge_codepoint(reading->as_element()->first_child, false,
                LAYOUT_INLINE_TEXT_FIND_LINE_CONTENT);
        };
        if (empty(before) && empty(after)) return RubySourceFlow::Base;
        return RubySourceFlow::Annotation;
    }
    if (previous == CSS_VALUE__UNDEF && following == CSS_VALUE__UNDEF) return RubySourceFlow::Base;
    return previous == CSS_VALUE__UNDEF || following == CSS_VALUE__UNDEF || layout_ruby_annotation_role(following)
        ? RubySourceFlow::Discard : RubySourceFlow::Base;
}

bool layout_ruby_space_outside_base(DomNode* node) {
    if (!node || !node->is_text() || ruby_node_role(node->parent) != CSS_VALUE_RUBY ||
            layout_text_node_has_content(node)) return false;
    // edge queries run before the model exists. Match its grouping of ordinary
    // inlines with adjacent text into a single anonymous base.
    auto neighbor = [node](bool before) -> DomNode* {
        for (DomNode* item = before ? layout_paint_previous(node) : layout_paint_next(node);
                item; item = before ? layout_paint_previous(item) : layout_paint_next(item)) {
            if (item->is_text() && !layout_text_node_has_content(item)) continue;
            if (item->is_comment() || !ruby_node_in_flow(item)) continue;
            if (item->is_element() && layout_display_is_none(layout_resolved_display(item))) continue;
            return item;
        }
        return nullptr;
    };
    return ruby_space_flow(neighbor(true), neighbor(false)) != RubySourceFlow::Base;
}

static LayoutRubyModel layout_ruby_build_model(LayoutContext* layout, DomElement* ruby,
        ScratchScope* scope, bool initialize_contents = true, const LayoutRubyRun* run = nullptr) {
    LayoutRubyModel model = {};
    model.run = run;
    RubyBuildContext context = {layout, scope, &model, initialize_contents};
    model.node_count = ruby_collect_nodes(&context, ruby, &model.nodes, run);
    model.source_flow = scope->array_zero<RubySourceFlow>((size_t)model.node_count);
    if (!model.source_flow && model.node_count) { model.failed = true; return model; }
    DomNode** nodes = nullptr;
    int* origins = nullptr;
    int count = ruby_filter_in_flow(&context, model.nodes, model.node_count, &nodes, &origins);
    LayoutRubySegment* segment = nullptr;
    LayoutRubyLevel* implicit_annotation = nullptr;
    for (int index = 0; index < count;) {
        CssEnum role = ruby_node_role(nodes[index]);
        bool internal = css_display_is_ruby_internal(role);
        int first = index++;
        if (!internal) {
            while (index < count && !css_display_is_ruby_internal(ruby_node_role(nodes[index]))) index++;
        }
        bool whitespace = !internal && ruby_nodes_are_whitespace(nodes + first, index - first);
        RubySourceFlow flow = whitespace ? ruby_space_flow(first ? nodes[first - 1] : nullptr,
            index < count ? nodes[index] : nullptr) : RubySourceFlow::Base;
        if (flow != RubySourceFlow::Base) {
            for (int cursor = first; cursor < index; cursor++)
                model.source_flow[origins[cursor]] = flow;
            if (flow == RubySourceFlow::Annotation) {
                ruby_append_box(&context, implicit_annotation, nodes + first, index - first, nullptr, true);
                if (segment) segment->source_end = origins[index - 1] + 1;
            }
            continue;
        }
        if (role == CSS_VALUE_RUBY_TEXT_CONTAINER) {
            if (!segment) segment = ruby_append_segment(&context);
            LayoutRubyLevel* level = ruby_append_annotation_level(&context, segment);
            ruby_build_explicit_level(&context, level, nodes[first]->as_element());
            implicit_annotation = nullptr;
        } else if (role == CSS_VALUE_RUBY_TEXT) {
            if (!segment) segment = ruby_append_segment(&context);
            if (!implicit_annotation) implicit_annotation = ruby_append_annotation_level(&context, segment);
            ruby_append_box(&context, implicit_annotation, nodes + first, 1, nodes[first]->as_element(), false);
        } else {
            bool new_segment = !segment || role == CSS_VALUE_RUBY_BASE_CONTAINER ||
                segment->annotations || segment->base.element ||
                (segment->base.first && segment->base.box_count == 0);
            if (new_segment) segment = ruby_append_segment(&context);
            if (!segment) break;
            implicit_annotation = nullptr;
            if (role == CSS_VALUE_RUBY_BASE_CONTAINER) {
                ruby_build_explicit_level(&context, &segment->base, nodes[first]->as_element());
            } else {
                ruby_append_box(&context, &segment->base, nodes + first, index - first,
                    role == CSS_VALUE_RUBY_BASE ? nodes[first]->as_element() : nullptr, whitespace);
            }
        }
        if (segment) {
            if (segment->source_start < 0) segment->source_start = origins[first];
            segment->source_end = origins[index - 1] + 1;
        }
    }
    if (!model.failed) ruby_resolve_annotation_hiding(&model, ruby);
    return model;
}

static void ruby_resolve_segment_columns(LayoutRubySegment* segment, ScratchScope* scope,
                                        bool* failed) {
    int units = segment->base.box_count;
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
        if (!(level->first && level->first->spanning)) units = max(units, level->box_count);
    }
    units = max(units, 1);
    segment->column_count = units * 2 - 1;
    // the same model transitions from intrinsic constraints to measured used columns.
    if (segment->columns) memset(segment->columns, 0, sizeof(LayoutRubyColumn) * segment->column_count);
    else segment->columns = scope->array_zero<LayoutRubyColumn>((size_t)segment->column_count);
    if (!segment->columns) { *failed = true; return; }
    auto include_level = [&](LayoutRubyLevel* level) {
        for (LayoutRubyBox* box = level->first; box; box = box->next) {
            if (box->spanning) { box->column = 0; box->span = segment->column_count; continue; }
            if (box->column >= segment->column_count) continue;
            LayoutRubyColumn* column = &segment->columns[box->column];
            column->min_content = max(column->min_content, box->sizes.min_content);
            column->max_content = max(column->max_content, box->sizes.max_content);
            column->present = true;
        }
    };
    include_level(&segment->base);
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) include_level(level);
    for (int index = 0; index < segment->column_count; index += 2) segment->columns[index].present = true;
    // CSS Ruby §3.1.1: spanning excess is shared by the columns it spans.
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
        LayoutRubyBox* box = level->first;
        if (!box || !box->spanning) continue;
        float min_sum = 0.0f, max_sum = 0.0f, columns = 0.0f;
        for (int index = 0; index < segment->column_count; index++) {
            min_sum += segment->columns[index].min_content;
            max_sum += segment->columns[index].max_content;
            if (segment->columns[index].present) columns += 1.0f;
        }
        float min_extra = max(0.0f, box->sizes.min_content - min_sum) / columns;
        float max_extra = max(0.0f, box->sizes.max_content - max_sum) / columns;
        for (int index = 0; index < segment->column_count; index++) {
            if (!segment->columns[index].present) continue;
            segment->columns[index].min_content += min_extra;
            segment->columns[index].max_content += max_extra;
        }
    }
    segment->width = 0.0f;
    for (int index = 0; index < segment->column_count; index++) {
        segment->width += segment->columns[index].max_content;
    }
}

static void layout_ruby_resolve_columns(LayoutRubyModel* model, ScratchScope* scope) {
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        ruby_resolve_segment_columns(segment, scope, &model->failed);
    }
}

static bool ruby_fragment_element_needs_full_flow(DomElement* element);
static bool ruby_build_box_text_plan(LayoutContext* context, LayoutRubyBox* box, ScratchScope* scope);

static IntrinsicSizes ruby_text_plan_sizes(LayoutRubyTextFragment* fragment) {
    LayoutTextBreakPlan* plan = &fragment->plan;
    float origin = plan->leading_space.next_advance;
    IntrinsicSizes sizes = {};
    sizes.max_content = max(0.0f, plan->points[plan->count - 1].advance - origin);
    LayoutIntrinsicMinRun minimum;
    for (size_t index = 1; index < plan->count; index++) {
        float width = max(0.0f, plan->points[index].advance - origin);
        // empty edge separators do not add an interior opportunity to a ruby box.
        if (width > 0.0f)
            layout_intrinsic_append_min_segments(&minimum, {width, width}, minimum.first >= 0.0f);
        origin = max(origin, plan->points[index].next_advance);
    }
    sizes.min_content = minimum.minimum;
    sizes.first_segment_min = minimum.first;
    sizes.last_segment_min = minimum.tail;
    sizes.interior_min_content = minimum.interior;
    sizes.has_min_content_break = minimum.has_break;
    sizes.has_used_content_break = minimum.has_used_break;
    return sizes;
}

static void ruby_measure_level(LayoutContext* context, LayoutRubyLevel* level, ScratchScope* scope) {
    LayoutFontScope font_scope(context);
    if (level->element) {
        // materialize the level's inherited font before measuring anonymous text ranges.
        (void)calculate_node_intrinsic_widths(context, level->element);
        if (level->element->font) setup_font(context->ui_context, &context->font, level->element->font);
    }
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        if (box->hidden) continue;
        if (box->whitespace) {
            box->sizes.max_content = white_space_preserves_space_advance(get_white_space_value(box->nodes[0]))
                ? calculate_max_content_width(context, box->nodes[0])
                : layout_intrinsic_collapsed_space_width(context, box->nodes[0]);
            continue;
        }
        LayoutIntrinsicMinRun minimum;
        float separator_width = 0.0f;
        DomNode* pending_separator = nullptr;
        for (int index = 0; index < box->node_count; index++) {
            DomNode* node = box->nodes[index];
            if (!box->element && layout_intrinsic_node_is_collapsible_space_only(node)) {
                if (!pending_separator && box->sizes.max_content > 0.0f) {
                    separator_width = layout_intrinsic_collapsed_space_width(context, node);
                    pending_separator = node;
                }
                continue;
            }
            IntrinsicSizes sizes = calculate_node_intrinsic_widths(context, node);
            if (node->is_element()) layout_intrinsic_add_inline_margins(context, node->as_element(), &sizes);
            bool atomic = node->is_element() && layout_intrinsic_element_is_atomic_inline(node->as_element());
            box->has_forced_break |= !atomic && (sizes.has_forced_break ||
                layout_intrinsic_node_has_forced_break_at_edge(node, false) ||
                layout_intrinsic_node_has_forced_break_at_edge(node, true));
            if (pending_separator && sizes.max_content > 0.0f) {
                box->sizes.max_content += separator_width;
                layout_intrinsic_append_min_space(context, &minimum, pending_separator, separator_width);
                pending_separator = nullptr;
            }
            box->sizes.max_content += sizes.max_content;
            layout_intrinsic_append_min_run(context, &minimum, node, sizes, false);
        }
        box->sizes.min_content = minimum.minimum;
        box->sizes.first_segment_min = minimum.first;
        box->sizes.last_segment_min = minimum.tail;
        box->sizes.interior_min_content = minimum.interior;
        box->sizes.has_min_content_break = minimum.has_break;
        box->sizes.has_used_content_break = minimum.has_used_break;
        // CSS Ruby §2.5: adjacent source spans share collapse state within their parallel box.
        if (!ruby_fragment_element_needs_full_flow(level->element) &&
                ruby_build_box_text_plan(context, box, scope))
            box->sizes = ruby_text_plan_sizes(box->fragment);
    }
}

static LayoutRubyBox* ruby_box_in_column(LayoutRubyLevel* level, int column, bool single_span = false) {
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        if ((!box->spanning || (single_span && box->span == 1)) && box->column == column) return box;
    }
    return nullptr;
}

static void ruby_minimum_last_source(LayoutIntrinsicMinRun* run, LayoutRubyBox* box) {
    for (int index = box ? box->node_count - 1 : -1; index >= 0; index--) {
        if (layout_inline_text_edge_codepoint(box->nodes[index], true)) {
            run->previous = box->nodes[index];
            return;
        }
    }
}

static void ruby_append_minimum(LayoutContext* context, LayoutIntrinsicMinRun* run,
        LayoutRubyBox* base, const IntrinsicSizes& widths) {
    if (base && base->node_count > 0) {
        // a leading wbr or atom describes only the first source. The
        // measured group already includes its following segments.
        layout_intrinsic_append_min_group(context, run, base->nodes[0], widths);
        ruby_minimum_last_source(run, base);
    } else layout_intrinsic_append_min_segments(run, widths, false);
}

static bool ruby_box_allows_content_break(LayoutRubyBox* box, bool used_breaks) {
    return box && (box->sizes.has_min_content_break ||
        (used_breaks && box->sizes.has_used_content_break));
}

static void ruby_segment_break_run(LayoutContext* context, LayoutRubySegment* segment,
                                   LayoutIntrinsicMinRun* run, bool used_breaks) {
    bool unbroken_span = false;
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
        LayoutRubyBox* box = level->first;
        unbroken_span |= box && !box->hidden && box->spanning && box->sizes.max_content > 0.0f &&
            !ruby_box_allows_content_break(box, used_breaks);
    }
    if (unbroken_span) {
        // CSS Ruby §3.4.1: an unbroken spanning annotation binds its base columns.
        ruby_append_minimum(context, run, segment->base.first, {segment->width, segment->width});
        ruby_minimum_last_source(run, segment->base.last);
        return;
    }
    for (int column = 0; column < segment->column_count; column++) {
        LayoutRubyBox* base = ruby_box_in_column(&segment->base, column);
        if (base && base->whitespace) {
            layout_intrinsic_append_min_space(context, run, base->nodes[0], segment->columns[column].max_content);
            continue;
        }
        if (!segment->columns[column].present) continue;
        IntrinsicSizes widths = base ? base->sizes : IntrinsicSizes{};
        widths.min_content = segment->columns[column].min_content;
        widths.max_content = segment->columns[column].max_content;
        bool can_break = ruby_box_allows_content_break(base, used_breaks);
        for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
            LayoutRubyBox* annotation = ruby_box_in_column(level, column);
            if (!annotation || annotation->sizes.max_content <= 0.0f) continue;
            // CSS Ruby §3.4.2 requires opportunities in every parallel box.
            can_break &= ruby_box_allows_content_break(annotation, used_breaks);
            widths.first_segment_min = max(widths.first_segment_min,
                annotation->sizes.first_segment_min);
            widths.last_segment_min = max(widths.last_segment_min,
                annotation->sizes.last_segment_min);
            widths.interior_min_content = max(widths.interior_min_content,
                annotation->sizes.interior_min_content);
        }
        if (!can_break) {
            widths.min_content = widths.max_content;
            widths.first_segment_min = widths.last_segment_min = widths.min_content;
            widths.interior_min_content = 0.0f;
        }
        // the used pass carries availability only; its widths never replace CSS intrinsic sizes.
        widths.has_min_content_break = can_break;
        widths.has_used_content_break = can_break;
        ruby_append_minimum(context, run, base, widths);
    }
}

static bool ruby_restore_unwrapped_spaces(LayoutContext* context, LayoutRubyLevel* base, bool minimum) {
    bool changed = false;
    for (LayoutRubyBox* box = base->first; box; box = box->next) {
        LayoutRubyTextFragment* fragment = box->fragment;
        if (!fragment) continue;
        // the plan already excludes a terminal space at the end of the line.
        // within a line it belongs to the first source that contributed it.
        const LayoutTextBreakPlan& plan = fragment->plan;
        float width = plan.width;
        float leading = plan.leading_space.next_advance;
        float end = plan.points[plan.count - 1].advance;
        if (leading == 0.0f && width <= end) continue;
        if (minimum && width > end) {
            // a trailing space can end the line when the next common owner wraps.
            DomNode* owner = nullptr;
            layout_adjacent_inline_codepoint(fragment->runs[fragment->run_count - 1].source,
                false, LAYOUT_INLINE_TEXT_FIND_LINE_CONTENT, &owner);
            if (owner && get_text_wrap_mode_value(owner, context) != CSS_VALUE_NOWRAP) width = end;
        }
        if (leading > 0.0f) {
            DomNode* first = fragment->runs[0].source;
            uint32_t before = layout_adjacent_inline_codepoint(first, true, LAYOUT_INLINE_TEXT_FIND_LINE_CONTENT);
            DomNode* previous = nullptr;
            uint32_t edge = layout_adjacent_inline_codepoint(first, true,
                LAYOUT_INLINE_TEXT_KEEP_ASCII_SPACE, nullptr, &previous);
            if (!before || before == '\n' ||
                (minimum && get_text_wrap_mode_value(first, context) != CSS_VALUE_NOWRAP) ||
                (is_space(edge) && previous && layout_white_space_collapses(get_white_space_value(previous))))
                width -= leading;
        }
        if (width <= box->sizes.max_content) continue;
        box->sizes.max_content = width;
        changed = true;
    }
    return changed;
}

static IntrinsicSizes ruby_measure_model(LayoutContext* context,
        LayoutRubyModel* model, ScratchScope* scope, bool intrinsic) {
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        ruby_measure_level(context, &segment->base, scope);
        for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
            ruby_measure_level(context, level, scope);
        }
    }
    layout_ruby_resolve_columns(model, scope);
    IntrinsicSizes sizes = {};
    if (model->failed) { log_error("ruby model: measurement scratch allocation failed"); return sizes; }
    LayoutIntrinsicMinRun minimum;
    LayoutIntrinsicMinRun used_breaks;
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        if (intrinsic && ruby_restore_unwrapped_spaces(context, &segment->base, true))
            ruby_resolve_segment_columns(segment, scope, &model->failed);
        ruby_segment_break_run(context, segment, &minimum, false);
        ruby_segment_break_run(context, segment, &used_breaks, true);
        // CSS Ruby §2.5: max-content spans column boundaries. Reuse
        // the solver so a wide reading can absorb the base separator.
        if (intrinsic && ruby_restore_unwrapped_spaces(context, &segment->base, false))
            ruby_resolve_segment_columns(segment, scope, &model->failed);
        sizes.max_content += segment->width;
    }
    sizes.min_content = minimum.minimum;
    sizes.first_segment_min = minimum.first;
    sizes.last_segment_min = minimum.tail;
    sizes.interior_min_content = minimum.interior;
    sizes.has_min_content_break = minimum.has_break;
    sizes.has_used_content_break = used_breaks.has_used_break;
    return sizes;
}

IntrinsicSizes layout_ruby_intrinsic_sizes(LayoutContext* context, DomElement* ruby,
        const LayoutRubyRun* run) {
    ScratchScope scope(&context->scratch);
    LayoutRubyModel model = layout_ruby_build_model(context, ruby, &scope, true, run);
    if (model.failed) { log_error("ruby model: intrinsic normalization allocation failed"); return {}; }
    return ruby_measure_model(context, &model, &scope, true);
}

bool ruby_has_text_box_trim_ancestor(const ViewSpan* ruby, uint8_t trim) {
    for (const DomNode* node = ruby ? static_cast<const DomNode*>(ruby) : nullptr;
         node; node = node->parent) {
        if (!node->is_element()) continue;
        const DomElement* element = node->as_element();
        if (element->blk && (element->block()->rare().text_box_trim & trim) != 0) {
            return true;
        }
    }
    return false;
}

void layout_apply_ruby_column_geometry(ViewSpan* span) {
    if (!span || !span->fragment_geometry() || !span->fragment_geometry()->has_ruby_column_geometry) return;
    // the inset is relative to freshly collected child bounds, so line alignment
    // can translate the whole ruby without stale absolute column anchors.
    span->x += span->fragment_geometry()->ruby_column_start_offset;
    span->width += span->fragment_geometry()->ruby_column_end_offset - span->fragment_geometry()->ruby_column_start_offset;
    if (span->fragment_geometry()->has_empty_ruby_base) {
        span->height = max(span->height, span->fragment_geometry()->ruby_empty_base_block_size);
    }
}

static void ruby_refresh_inline_bounds(View* view, int) {
    if (view->view_type != RDT_VIEW_INLINE) return;
    ViewSpan* span = lam::view_require<RDT_VIEW_INLINE>(view);
    recompute_span_bounding_box_after_line_layout(span, false,
        span->font ? span->fontp()->font_handle : nullptr);
}

static RdtLogicalPoint ruby_relative_offset(View* view) {
    View* scope = view ? view->parent.get() : nullptr;
    while (scope && scope->view_type == RDT_VIEW_INLINE && ruby_node_role(scope) != CSS_VALUE_RUBY)
        scope = scope->parent;
    return layout_applied_inline_relative_offset(view, scope);
}

static BoxEdges ruby_unit_margin_edges(View* view) {
    DomElement* element = view ? view->as_element() : nullptr;
    if (!element) return {};
    BoxEdges margin = layout_line_relative_box_edges(
        layout_boundary_margin_edges(view_inline_edge_style(element)),
        layout_nearest_block_ancestor(view->parent_view()));
    CssEnum role = ruby_node_role(view);
    // ordinary inline content contributes inline margins inside its anonymous ruby unit.
    if (role != CSS_VALUE_RUBY_BASE && role != CSS_VALUE_RUBY_TEXT) margin.top = margin.bottom = 0.0f;
    return margin;
}

static float ruby_typographic_ascent(FontHandle* face, float em) {
    TypoMetrics typo = get_os2_typo_metrics(face);
    float total = typo.ascender + typo.descender;
    if (!typo.valid || total <= 0.0f) return -1.0f;
    return em * typo.ascender / total;
}

static bool ruby_text_em_extents(ViewText* text, const TextRect* fragment, float em,
        float* before, float* after) {
    if (!text || !text->font || !text->font->font_handle) return false;
    const unsigned char* source = text->text_data();
    if (!source) return false;
    FontBox font = {lam::up(text->font.get()), em};
    FontHandle* primary = font_box_handle(&font);
    bool fallback = false, included_primary = false;
    for (const TextRect* rect = fragment ? fragment : text->rect.get(); rect;
            rect = fragment ? nullptr : rect->next.get()) {
        if (rect->length <= 0 || rect->start_index < 0 ||
                rect->start_index > text->length || rect->length > text->length - rect->start_index) continue;
        const unsigned char* cursor = source + rect->start_index;
        const unsigned char* end = cursor + rect->length;
        TextGraphemeCluster unit = {};
        while (cursor < end && text_get_glyph_unit(cursor, end, &unit, true)) {
            cursor += unit.bytes;
            if (text_codepoint_has_zero_advance(unit.first)) continue;
            bool color = unit.emoji && unit.color_presentation;
            if (included_primary && !color && font_has_codepoint(primary, unit.first)) continue;
            FontHandle* face = text_unit_face(&font, unit.first, color);
            if (!face) continue;
            included_primary |= face == primary;
            fallback |= face != primary;
            float ascent = ruby_typographic_ascent(face, em);
            font_handle_release(face);
            if (ascent < 0.0f) return false;
            *before = max(*before, ascent);
            *after = max(*after, em - ascent);
        }
    }
    return fallback;
}

static Rect ruby_interlinear_font_bounds(Rect bounds, const FontProp* font,
        ViewText* text = nullptr, const TextRect* fragment = nullptr) {
    if (!font || !font->font_handle) return bounds;
    float em = font_prop_used_size(font);
    if (em <= 0.0f) return bounds;
    float ascent = 0.0f, descent = 0.0f;
    font_get_content_area_split(font->font_handle, &ascent, &descent);
    // the source cell still belongs to the primary font. Trim only the space
    // outside the em boxes of all glyph faces on this side of the column.
    float over = 0.0f, under = 0.0f;
    if (text && text->font && text->font->font_handle == font->font_handle &&
            ruby_text_em_extents(text, fragment, em, &over, &under)) {
        float top = floorf(max(0.0f, ascent - over));
        float bottom = floorf(max(0.0f, descent - under));
        if (bounds.height >= top + bottom) {
            bounds.y += top;
            bounds.height -= top + bottom;
        }
        return bounds;
    }
    // trim only internal leading. A short ascent or descent cannot shrink the em itself.
    float leading = min(bounds.height, ascent + descent) - em;
    if (leading <= 0.0f) return bounds;
    float em_ascent = ruby_typographic_ascent(font->font_handle, em);
    if (em_ascent < 0.0f) return bounds;
    float before = min(leading, max(0.0f, ascent - roundf(em_ascent)));
    bounds.y += before;
    bounds.height -= leading;
    return bounds;
}

// interlinear stacking uses the face's typographic em box. Keep extra cell
// leading in the source DOM rect, and retain the full box for decorations.
static Rect ruby_interlinear_bounds(View* view, Rect bounds, const TextRect* fragment) {
    if (bounds.height <= 0.0f) return bounds;
    const FontProp* font = nullptr;
    ViewText* text = lam::view_as<RDT_VIEW_TEXT>(view);
    if (text) {
        font = text->font;
    } else if (ViewSpan* span = lam::view_as<RDT_VIEW_INLINE>(view)) {
        LayoutInlineDecorationEdges edges = layout_inline_decoration_edges(span);
        if (edges.top != 0.0f || edges.bottom != 0.0f) return bounds;
        // an atomic-only reading stacks its own box. The wrapper's font descender
        // still belongs to its DOM rect, even when the child has a bottom-edge baseline.
        View* child = layout_single_in_flow_child(span);
        text = lam::view_as<RDT_VIEW_TEXT>(child);
        if (layout_ruby_annotation_node(span) && child && child->is_element() && child->height > bounds.height &&
                layout_intrinsic_element_is_atomic_inline(child->as_element())) {
            bounds.y = child->y - ruby_relative_offset(child).y;
            bounds.height = child->height;
            return bounds;
        }
        font = span->font;
    }
    return ruby_interlinear_font_bounds(bounds, font, text, fragment);
}

static Rect ruby_flow_bounds(View* view, Rect bounds, bool trim_leading, const TextRect* fragment = nullptr) {
    if (trim_leading) bounds = ruby_interlinear_bounds(view, bounds, fragment);
    RdtLogicalPoint relative = ruby_relative_offset(view);
    BoxEdges margin = ruby_unit_margin_edges(view);
    // column constraints and level stacking use outer normal-flow bounds, not visual border boxes.
    bounds.x -= relative.x + margin.left;
    bounds.y -= relative.y + margin.top;
    bounds.width += margin.left + margin.right;
    bounds.height += margin.top + margin.bottom;
    return bounds;
}

static void ruby_publish_geometry(DomElement* element, float start, float width,
        bool column_allocation = false) {
    ViewSpan* span = lam::view_as<RDT_VIEW_INLINE>(element);
    if (!span) return;
    DomFragmentGeometry* ext = element->ensure_fragment_geometry();
    if (!ext) return;
    if (column_allocation) {
        // an allocated column includes external margins; source CSSOM geometry excludes them.
        BoxEdges margin = ruby_unit_margin_edges(span);
        start += ruby_relative_offset(span).x + margin.left;
        width = max(0.0f, width - margin.left - margin.right);
    }
    ext->has_ruby_column_geometry = false;
    // an empty span keeps its existing origin on each bounds refresh. Seed
    // it with the allocated edge so the margin cannot accumulate as a delta.
    span->x = start;
    ruby_refresh_inline_bounds(span, 0);
    ext->ruby_column_start_offset = start - span->x;
    ext->ruby_column_end_offset = start + width - (span->x + span->width);
    ext->has_ruby_column_geometry = true;
    layout_apply_ruby_column_geometry(span);
}

static void ruby_include_bounds(Rect* result, bool* found, Rect bounds) {
    if (!*found) { *result = bounds; *found = true; return; }
    float right = max(result->x + result->width, bounds.x + bounds.width);
    float bottom = max(result->y + result->height, bounds.y + bounds.height);
    result->x = min(result->x, bounds.x); result->y = min(result->y, bounds.y);
    result->width = right - result->x; result->height = bottom - result->y;
}

template <typename Visit, typename Leave>
static void ruby_walk_box(LayoutRubyBox* box, Visit visit, Leave leave,
                           bool include_nested_ruby = false) {
    for (int index = 0; index < box->node_count; index++) {
        View* root = static_cast<View*>(box->nodes[index]);
        auto enter = [&](View* view, int depth) {
            if (view->view_type == RDT_VIEW_NONE ||
                (!include_nested_ruby && view != static_cast<View*>(box->element) &&
                 layout_ruby_annotation_node(static_cast<DomNode*>(view)))) return false;
            bool nested_ruby = view != static_cast<View*>(box->element) && view->is_element() &&
                view->as_element()->display.inner == CSS_VALUE_RUBY;
            bool descend = view->view_type == RDT_VIEW_INLINE && (include_nested_ruby || !nested_ruby) &&
                lam::view_require_element(view)->first_placed_child();
            visit(view, !descend, depth);
            return descend;
        };
        layout_walk_view_tree(root, enter, leave, true, 0, false, root->next());
    }
}

static Rect ruby_box_bounds(LayoutRubyBox* box, bool trim_leading = false, bool* has_bounds = nullptr) {
    Rect result = {};
    if (has_bounds) *has_bounds = false;
    if (box->hidden) return result;
    bool found = false;
    if (box->fragmented) {
        auto include = [&](View* view, bool leaf, int) {
            if (ViewText* text = lam::view_as<RDT_VIEW_TEXT>(view)) {
                for (TextRect* rect = text->rect; rect; rect = rect->next)
                    if (rect->line_number == box->fragment_line)
                        ruby_include_bounds(&result, &found, ruby_flow_bounds(text,
                            {rect->x, rect->y, rect->width, rect->height}, trim_leading, rect));
            } else if (leaf && view->is_element() &&
                    layout_intrinsic_element_is_atomic_inline(view->as_element()) &&
                    view->inline_line_number == box->fragment_line) {
                // atomic boxes belong to the parent line; their descendants use an independent frame.
                ruby_include_bounds(&result, &found, ruby_flow_bounds(view,
                    {view->x, view->y, view->width, view->height}, trim_leading));
            }
        };
        ruby_walk_box(box, include, [](View*, int) {});
        if (has_bounds) *has_bounds = found;
        return result;
    }
    for (int index = 0; index < box->node_count; index++) {
        View* view = static_cast<View*>(box->nodes[index]);
        if (view->view_type == RDT_VIEW_NONE || layout_view_is_out_of_flow(view) ||
            (view->view_type == RDT_VIEW_TEXT && view_is_collapsed_whitespace_text(view))) continue;
        // a discarded separator's wrapper has no aligned baseline. Do not stack
        // readings against its provisional origin. Explicit empty bases still count.
        if (trim_leading && !box->element && view->view_type == RDT_VIEW_INLINE &&
                view->width == 0.0f && layout_intrinsic_node_is_collapsible_space_only(view)) continue;
        // column constraints use normal flow; relative offsets affect visual publication only.
        ruby_include_bounds(&result, &found, ruby_flow_bounds(view,
            {view->x, view->y, view->width, view->height}, trim_leading));
    }
    if (has_bounds) *has_bounds = found;
    if (!found) return result;
    // CSS Ruby §3.1.2 includes nested containers in the block-axis envelope,
    // without changing the source inline's font box or its column allocation.
    auto include_nested = [&](View* view, bool, int depth) {
        if (depth == 0 || (view->view_type == RDT_VIEW_TEXT && view_is_collapsed_whitespace_text(view))) return;
        CssEnum role = ruby_node_role(view);
        CssEnum parent_role = ruby_node_role(view->parent);
        bool box_root = parent_role == CSS_VALUE_RUBY ||
            parent_role == CSS_VALUE_RUBY_BASE_CONTAINER || parent_role == CSS_VALUE_RUBY_TEXT_CONTAINER;
        if (role != CSS_VALUE_RUBY && !css_display_is_ruby_internal(role) && !box_root) return;
        Rect bounds = ruby_flow_bounds(view, {view->x, view->y, view->width, view->height}, trim_leading);
        float bottom = max(result.y + result.height, bounds.y + bounds.height);
        result.y = min(result.y, bounds.y);
        result.height = bottom - result.y;
    };
    ruby_walk_box(box, include_nested, [](View*, int) {}, true);
    return result;
}

static Rect ruby_level_bounds(LayoutRubyLevel* level, ViewSpan* stacking_root = nullptr,
        bool* has_explicit_box = nullptr) {
    // inline readings can share the line's internal leading. A block ruby owns
    // its line and must enclose both complete boxes, including the first reading.
    bool trim_leading = stacking_root && (stacking_root->view_type == RDT_VIEW_INLINE ||
        stacking_root->display.inner != CSS_VALUE_RUBY);
    Rect result = {};
    bool found = false;
    if (has_explicit_box) *has_explicit_box = false;
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        bool present = false;
        Rect bounds = ruby_box_bounds(box, trim_leading, &present);
        if (!present) continue;
        // an empty reading has a column but no line to stack. An explicit
        // zero-size base still supplies its baseline point.
        if (stacking_root && level->annotation && bounds.height == 0.0f) continue;
        if (bounds.width <= 0.0f && bounds.height <= 0.0f && !box->element) continue;
        if (has_explicit_box && box->element) *has_explicit_box = true;
        ruby_include_bounds(&result, &found, bounds);
    }
    return result;
}

static Rect ruby_inline_base_content_bounds(ViewSpan* ruby) {
    // the anonymous base uses the inherited font box inside the container's
    // border and padding, both during measurement and after line alignment.
    LayoutInlineDecorationEdges edges = layout_inline_decoration_edges(ruby);
    return {ruby->x, ruby->y + edges.top, ruby->width,
        max(0.0f, ruby->height - edges.top - edges.bottom)};
}

static Rect ruby_base_level_bounds(ViewSpan* ruby, LayoutRubyLevel* level, Rect empty_base,
        bool* has_base = nullptr) {
    bool explicit_box = false;
    Rect bounds = ruby_level_bounds(level, ruby, &explicit_box);
    // CSS Ruby §3.1.2 substitutes an inherited-font base only when no real base box supplies the envelope.
    bool present = explicit_box || bounds.height > 0.0f;
    if (has_base) *has_base = present;
    if (present) return bounds;
    // the anonymous base has the inherited font, without the container's decorations.
    // match the typographic edges of a real empty inline during both layout passes.
    if (ruby->view_type == RDT_VIEW_INLINE)
        return ruby_interlinear_font_bounds(empty_base, ruby->font);
    return empty_base;
}

static bool ruby_level_has_visible_boxes(LayoutRubyLevel* level) {
    for (LayoutRubyBox* box = level->first; box; box = box->next)
        if (!box->hidden) return true;
    return false;
}

static CssEnum ruby_box_alignment(LayoutRubyBox* box, DomElement* inheritance_parent) {
    return css_prop_compute_cascaded_keyword(box && box->element ? box->element : inheritance_parent,
        CSS_PROPERTY_RUBY_ALIGN, CSS_VALUE_SPACE_AROUND);
}

static RubyDistribution ruby_distribution(LayoutRubyBox* box, DomElement* inheritance_parent, float width) {
    float extra = max(0.0f, width - box->natural_width);
    View* first_leaf = nullptr;
    View* last_leaf = nullptr;
    TextRect* first_rect = nullptr;
    TextRect* last_rect = nullptr;
    auto collect = [&](View* view, bool leaf, int) {
        // a collapsed separator cannot absorb alignment space and become visible again.
        if (!leaf || view_is_collapsed_whitespace_text(view)) return;
        if (!first_leaf) first_leaf = view;
        last_leaf = view;
        if (view->view_type == RDT_VIEW_TEXT) {
            for (TextRect* rect = lam::view_require_text(view)->rect; rect; rect = rect->next) {
                if (box->fragmented && rect->line_number != box->fragment_line) continue;
                if (!first_rect) first_rect = rect;
                last_rect = rect;
            }
        }
    };
    auto no_leave = [](View*, int) {};
    ruby_walk_box(box, collect, no_leave);
    int opportunities = 0;
    auto count = [&](View* view, bool, int) {
        if (view->view_type != RDT_VIEW_TEXT || view_is_collapsed_whitespace_text(view)) return;
        ViewText* text = lam::view_require_text(view);
        for (TextRect* rect = text->rect; rect; rect = rect->next) {
            if (box->fragmented && rect->line_number != box->fragment_line) continue;
            opportunities += count_rendered_justify_opportunities(text, rect, rect == last_rect);
        }
    };
    ruby_walk_box(box, count, no_leave);
    CssEnum align = ruby_box_alignment(box, inheritance_parent);
    float per_gap = 0.0f, leading = 0.0f, trailing = 0.0f;
    if (align != CSS_VALUE_START) {
        if ((align == CSS_VALUE_SPACE_AROUND || align == CSS_VALUE_SPACE_BETWEEN) && opportunities > 0) {
            per_gap = extra / (float)(opportunities + (align == CSS_VALUE_SPACE_AROUND ? 1 : 0));
            if (align == CSS_VALUE_SPACE_AROUND) leading = trailing = per_gap * 0.5f;
        } else {
            leading = trailing = extra * 0.5f;
        }
    } else trailing = extra;
    return {first_rect, last_rect, first_leaf, last_leaf, leading, trailing, per_gap};
}

static void ruby_align_box(LayoutRubyBox* box, DomElement* inheritance_parent,
                           float start, float width) {
    float shift = start - box->natural_start;
    for (int index = 0; index < box->node_count; index++) {
        if (box->fragmented) layout_shift_inline_fragment(box->nodes[index], box->fragment_line, shift, 0.0f);
        else layout_shift_inline_flow(static_cast<View*>(box->nodes[index]), shift, 0.0f);
    }
    box->spacing = ruby_distribution(box, inheritance_parent, width);
    const RubyDistribution& spacing = box->spacing;
    bool leading_on_text = spacing.first_leaf && spacing.first_leaf->view_type == RDT_VIEW_TEXT;
    bool trailing_on_text = spacing.last_leaf && spacing.last_leaf->view_type == RDT_VIEW_TEXT;
    ViewElement* leading_owner = leading_on_text ? nullptr : layout_parent_box(spacing.first_leaf);
    ViewElement* trailing_owner = trailing_on_text ? nullptr : layout_parent_box(spacing.last_leaf);
    float offset = leading_on_text ? 0.0f : spacing.leading;
    auto align_view = [&](View* view, bool leaf, int) {
        if (!leaf || view_is_collapsed_whitespace_text(view)) return;
        if (view->view_type != RDT_VIEW_TEXT) {
            // an empty unit is the column itself. Moving it as its own
            // centered content would reapply that inset on every bounds pass.
            if (view != box->element) layout_shift_inline_flow(view, offset, 0.0f);
            return;
        }
        ViewText* text = lam::view_require_text(view);
        for (TextRect* rect = text->rect; rect; rect = rect->next) {
            if (box->fragmented && rect->line_number != box->fragment_line) continue;
            rect->x += offset;
            float before = rect == spacing.first_rect && leading_on_text ? spacing.leading : 0.0f;
            float after = rect == spacing.last_rect && trailing_on_text ? spacing.trailing : 0.0f;
            float justified = spacing.per_gap * count_rendered_justify_opportunities(text, rect, rect == spacing.last_rect);
            float added = before + justified + after;
            rect->width += added;
            rect->ruby_alignment_offset += before;
            rect->ruby_alignment_advance += added;
            if (spacing.per_gap > 0.0f) rect->justification_spacing = spacing.per_gap;
            offset += added;
        }
        adjust_text_bounds(text);
    };
    auto refresh = [&](View* view, int depth) {
        ruby_refresh_inline_bounds(view, depth);
        if (box->fragmented || view == box->element || view->view_type != RDT_VIEW_INLINE ||
                view->as_element()->display.outer == CSS_VALUE_CONTENTS) return;
        if (view->width <= 0.0f) {
            // a zero-area atom supplies no bounds to union. Its surrounding
            // inlines still receive the column's distributed space.
            if ((spacing.leading || spacing.trailing) && spacing.first_leaf && spacing.first_leaf == spacing.last_leaf &&
                    spacing.first_leaf->is_element() && layout_intrinsic_element_is_atomic_inline(spacing.first_leaf->as_element()) &&
                    view_geometry_dom_is_descendant(spacing.first_leaf, view, false))
                ruby_publish_geometry(view->as_element(), start, width, true);
            return;
        }
        // TextRect carries distributed spacing for text. At an atomic edge the
        // surrounding inline owns that space and the child's border box stays intact.
        float before = leading_owner == view ? spacing.leading : 0.0f;
        float after = trailing_owner == view ? spacing.trailing : 0.0f;
        if (before || after) ruby_publish_geometry(view->as_element(), view->x - before, view->width + before + after);
    };
    ruby_walk_box(box, align_view, refresh);
    if (box->element && !box->fragmented) ruby_publish_geometry(box->element, start, width, true);
}

static void ruby_measure_used_level(LayoutRubyLevel* level) {
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        Rect bounds = ruby_box_bounds(box);
        box->natural_start = bounds.x;
        box->natural_width = bounds.width;
        box->sizes.min_content = box->sizes.max_content = bounds.width;
    }
}

// CSS Position 3 §3.5.3: the static inline cursor participates in alignment
// without becoming a base, consuming width or changing annotation pairing.
static void ruby_align_static_cursors(LayoutContext* context, ViewSpan* ruby, LayoutRubyModel* model, float offset) {
    int source = 0;
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        LayoutRubyLevel* base = &segment->base;
        float natural = 0.0f;
        for (LayoutRubyBox* box = base->first; box; box = box->next) natural += box->natural_width;
        bool align_start = ruby_box_alignment(base->first, base->element ? base->element : ruby) == CSS_VALUE_START;
        if (context->block.direction == CSS_VALUE_RTL) {
            float inset = natural > 0.0f ? base->first->spacing.trailing :
                align_start ? segment->width : segment->width * 0.5f;
            bidi_place_ruby_static_positions(context, ruby, model->nodes + source, segment->source_end - source,
                segment->visual_start, segment->width, natural, inset);
            source = segment->source_end;
            continue;
        }
        float cursor = offset;
        if (natural == 0.0f && !align_start)
            cursor += segment->width * 0.5f;
        offset += segment->width - natural;
        LayoutRubyBox* unit = base->first;
        auto visit = [&](View* view, int) {
            if (layout_view_is_out_of_flow(view)) {
                ViewBlock* child = lam::view_as_block(view);
                if (layout_block_is_out_of_flow_positioned(child) &&
                    !child->positionp()->has_left && !child->positionp()->has_right &&
                    layout_element_was_inline(child, false)) child->x += cursor;
                return false;
            }
            while (unit && !unit->spacing.last_leaf) unit = unit->next;
            if (ViewText* text = lam::view_as<RDT_VIEW_TEXT>(view)) {
                // the preceding run owns distributed spacing at a shared boundary.
                for (TextRect* rect = text->rect; rect; rect = rect->next)
                    cursor += rect->ruby_alignment_advance;
            } else if (unit && natural > 0.0f) {
                // atomic edges keep their original border box and have no TextRect.
                if (view == unit->spacing.first_leaf) cursor += unit->spacing.leading;
                if (view == unit->spacing.last_leaf) cursor += unit->spacing.trailing;
            }
            if (unit && view == unit->spacing.last_leaf) unit = unit->next;
            return view->view_type == RDT_VIEW_INLINE && view->as_element()->display.inner != CSS_VALUE_RUBY;
        };
        int limit = segment->next ? segment->source_end : model->node_count;
        for (; source < limit; source++) {
            View* node = model->nodes[source];
            if (model->source_flow[source] != RubySourceFlow::Base) continue;
            if (layout_ruby_annotation_node(node)) {
                if (natural > 0.0f) cursor = offset;
                continue;
            }
            layout_walk_view_tree(node, visit, [](View*, int) {}, false, 0, false, node->next());
        }
    }
    if (model->last && source < model->node_count) {
        // a cursor following the final reading starts an empty trailing segment.
        float edge = model->last->visual_start;
        if (layout_text_used_direction(ruby) != CSS_VALUE_RTL) edge += model->last->width;
        bidi_place_ruby_static_positions(context, ruby, model->nodes + source, model->node_count - source,
            edge, 0.0f, 0.0f, 0.0f);
    }
}

struct RubySourceFlowOrigin {
    float advance;
    float exclusion_start;
    float exclusion_end;
    int line_number;
    explicit RubySourceFlowOrigin(LayoutContext* context)
        : advance(context->line.advance_x),
          exclusion_start(context->line.has_float_intrusion ? context->line.effective_left : context->line.left),
          exclusion_end(context->line.has_float_intrusion ? context->line.effective_right : context->line.right),
          line_number(context->block.line_number) {}

    bool changed_exclusion(const LayoutContext* context) const {
        return context->line.has_float_intrusion && line_number == context->block.line_number &&
            (context->line.effective_left != exclusion_start || context->line.effective_right != exclusion_end);
    }
};

static float ruby_base_flow_start(LayoutContext* context, LayoutRubyLevel* base,
        const RubySourceFlowOrigin& origin) {
    // only a changed exclusion on this source line invalidates the captured, decoration-aware cursor.
    if (context->block.line_number != origin.line_number || !context->line.has_float_intrusion ||
            context->line.effective_left == origin.exclusion_start) return origin.advance;
    for (LayoutRubyBox* box = base->first; box; box = box->next) {
        Rect bounds = ruby_box_bounds(box);
        if (bounds.width > 0.0f || bounds.height > 0.0f) return bounds.x;
    }
    return context->line.advance_x;
}

static float ruby_column_range_width(LayoutRubySegment* segment, int first, int count) {
    float width = 0.0f;
    for (int index = first; index < min(first + count, segment->column_count); index++) {
        width += segment->columns[index].max_content;
    }
    return width;
}

static void ruby_place_collapsed_inline(DomElement* element, float start) {
    if (!element) return;
    // a skipped reading line still has observable source boxes. Discard
    // the preceding layout's extent when the last visible reading collapses.
    element->view_type = RDT_VIEW_INLINE;
    element->content_width = element->content_height = 0.0f;
    layout_set_view_geometry(element, start, 0.0f, 0.0f, 0.0f);
}

static void ruby_place_level(LayoutRubySegment* segment, LayoutRubyLevel* level,
                              DomElement* ruby, float start) {
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        float box_start = start + ruby_column_range_width(segment, 0, box->column);
        if (box->hidden) {
            ruby_place_collapsed_inline(box->element, box_start);
            continue;
        }
        float width = ruby_column_range_width(segment, box->column, box->span);
        ruby_align_box(box, level->element ? level->element : ruby, box_start, width);
    }
    if (!level->element || (level->first && level->first->fragmented)) return;
    if (ruby_level_has_visible_boxes(level)) ruby_publish_geometry(level->element, start, segment->width, true);
    else if (level->annotation) ruby_place_collapsed_inline(level->element, start);
}

static void ruby_shift_level(LayoutRubyLevel* level, float offset_y, bool contents_only = false) {
    // a collapsed unit cannot translate the shared container holding another column's visible readings.
    if (!ruby_level_has_visible_boxes(level)) return;
    if (level->first && level->first->fragmented) {
        for (LayoutRubyBox* box = level->first; box; box = box->next)
            for (int index = 0; index < box->node_count; index++)
                layout_shift_inline_fragment(box->nodes[index], box->fragment_line, 0.0f, offset_y);
        return;
    }
    auto shift = [&](View* view) {
        if (contents_only && view->is_group()) {
            for (View* child = lam::view_require_element(view)->first_placed_child(); child; child = child->next())
                layout_shift_inline_flow(child, 0.0f, offset_y);
        } else layout_shift_inline_flow(view, 0.0f, offset_y);
    };
    if (level->element) {
        shift(level->element);
        return;
    }
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        for (int index = 0; index < box->node_count; index++) {
            shift(static_cast<View*>(box->nodes[index]));
        }
    }
}

template <typename Contribute>
static void ruby_position_annotation_levels(ViewSpan* ruby, LayoutRubySegment* segment,
        Rect base_bounds, int line_number, bool after_line, Contribute contribute) {
    float before_edge = base_bounds.y, after_edge = base_bounds.y + base_bounds.height;
    bool over_at_end = layout_line_over_is_block_end(layout_nearest_block_ancestor(ruby));
    bool previous_under = true;
    ViewBlock* flow = layout_nearest_block_ancestor(ruby);
    // the completed source line, not an annotation IFC's temporary line, owns first-line inheritance.
    DomElement* first_line_origin = line_number == 0 && flow ? flow->as_element() : nullptr;
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
        CssEnum position = css_prop_compute_cascaded_keyword(level->element ? level->element : ruby,
            CSS_PROPERTY_RUBY_POSITION, CSS_VALUE_ALTERNATE, first_line_origin, PSEUDO_ELEMENT_FIRST_LINE);
        bool under = position == CSS_VALUE_UNDER || (position == CSS_VALUE_ALTERNATE && !previous_under);
        // CSS Writing Modes §6.3: semantic line-over can be the source block-end side.
        bool block_after = under != over_at_end;
        Rect annotation = ruby_level_bounds(level, ruby);
        float target = block_after ? after_edge : before_edge - annotation.height;
        bool preserve_box = after_line && !block_after && ruby_has_text_box_trim_ancestor(ruby, TEXT_BOX_TRIM_START);
        ruby_shift_level(level, target - annotation.y, preserve_box);
        // anchor empty columns at the adjoining base edge, independently of
        // the baseline of a visible reading in the same level.
        float edge = block_after ? after_edge : before_edge;
        if (level->element && !ruby_level_has_visible_boxes(level))
            level->element->y = edge;
        for (LayoutRubyBox* box = level->first; box; box = box->next) {
            DomElement* element = box->element;
            if (!element || element->height != 0.0f ||
                (box->fragmented && element->inline_line_number != line_number)) continue;
            layout_shift_inline_flow(element, 0.0f, edge - element->y);
        }
        annotation.y = target;
        if (block_after) after_edge = target + annotation.height;
        else before_edge = target;
        previous_under = under;
        contribute(level, annotation, under);
    }
}

static float ruby_base_content_baseline(LayoutContext* context, LayoutRubyLevel* level, Rect bounds) {
    bool found = false;
    float baseline = 0.0f;
    auto collect = [&](View* view, bool leaf, int) {
        if (!leaf || layout_view_is_out_of_flow(view)) return;
        float candidate = view->y + view->height;
        if (ViewText* text = lam::view_as<RDT_VIEW_TEXT>(view)) {
            float ascent = radiant::compute_font_baseline_ascender(context, text->font, false, 0.0f);
            TextRect* rect = text->rect;
            if (level->first && level->first->fragmented)
                while (rect && rect->line_number != level->first->fragment_line) rect = rect->next;
            if (!rect) return;
            candidate = rect->y + ascent;
        } else if (ViewBlock* block = lam::view_as_block(view)) {
            candidate = view->y + radiant::compute_element_last_baseline(context, block, true);
        } else if (view->is_element()) {
            candidate = view->y + radiant::compute_font_baseline_ascender(
                context, view->as_element()->font, false, view->height);
        }
        baseline = found ? max(baseline, candidate) : candidate;
        found = true;
    };
    auto no_leave = [](View*, int) {};
    for (LayoutRubyBox* box = level->first; box; box = box->next) ruby_walk_box(box, collect, no_leave);
    return found ? baseline - bounds.y : bounds.height;
}

static float ruby_empty_base_strut(LayoutContext* context, LayoutRubyLevel* level, bool* has_content) {
    // CSS Inline §5.3: a glyphless inline with normal line-height contributes
    // its first font's strut, even though stacking uses the typographic edges.
    float inherited = context->block.line_height_is_normal ? context->block.line_height : 0.0f;
    if (!level->first) return inherited;
    float height = 0.0f;
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        *has_content = box->natural_width > 0.0f;
        for (int i = 0; i < box->node_count && !*has_content; i++)
            *has_content = layout_view_has_line_content(box->nodes[i]);
        if (*has_content) return 0.0f;
        ViewSpan* span = lam::view_as<RDT_VIEW_INLINE>(box->element);
        if (!span) {
            height = max(height, inherited);
            continue;
        }
        // explicit leading on the base itself can already accommodate the reading.
        CssValue line_height = layout_cascaded_line_height(context, lam::unsafe_view_block_api_span(span));
        if (css_value_keyword_equals(&line_height, CSS_VALUE_NORMAL))
            height = max(height, span->content_height);
    }
    return height;
}

static void ruby_contribute_line_metrics(LayoutContext* context, ViewSpan* ruby, const Linebox* base_line,
        LayoutRubyLevel* base, float base_baseline, float base_line_height, Rect bounds,
        float over, float under) {
    if (base_line->has_initial_letter && over <= 0.0f && under <= 0.0f) return;
    if (over > 0.0f && base_line->has_initial_letter) {
        float over_shift = max(0.0f, over - context->block.lead_y);
        float required_ascender = base_line->max_ascender + over_shift - base_line->initial_letter_origin_advance;
        context->line.max_ascender = max(context->line.max_ascender, required_ascender);
        context->line.ruby_annotation_over_shift = max(context->line.ruby_annotation_over_shift, over_shift);
        float advance_shift = max(0.0f, over_shift - base_line->initial_letter_origin_advance);
        context->line.ruby_annotation_min_line_height = max(
            context->line.ruby_annotation_min_line_height, base_line_height + advance_shift);
        if (under <= 0.0f) return;
        over = 0.0f;
    }
    // CSS Ruby §3.6 reserves repeated-line spacing; annotations may overflow their own line box.
    // a sibling's reading on the opposite side cannot accommodate this one.
    bool horizontal_base = !base_line->has_initial_letter &&
        !layout_block_inline_axis_is_vertical(context->block.flow_box);
    if (horizontal_base) {
        base_baseline -= base_line->ruby_annotation_over_shift;
        base_line_height -= base_line->ruby_annotation_over_shift + base_line->ruby_annotation_end_shift;
    }
    bool has_content = false;
    if (bounds.height > 0.0f)
        bounds.height = max(bounds.height, ruby_empty_base_strut(context, base, &has_content));
    float extra = max(0.0f, bounds.height + over + under - base_line_height);
    float half_leading = max(0.0f, (base_line_height - bounds.height) * 0.5f);
    float over_excess = max(0.0f, over - half_leading);
    float under_excess = max(0.0f, under - half_leading);
    bool over_at_end = layout_line_over_is_block_end(context->block.flow_box);
    if (base_line->has_baseline_shift || (context->block.line_height_is_normal &&
            base_line->max_normal_line_height > context->block.line_height)) {
        // normal leading follows the actual faces. Neither a shifted baseline nor
        // a deeper fallback descent can make room for a reading on the other side.
        float shift = base_line->has_baseline_shift ? vertical_align_baseline_shift(context,
            context->line.vertical_align, context->line.vertical_align_offset) : 0.0f;
        float ascent = ruby_base_content_baseline(context, base, bounds) + shift;
        over_excess = max(0.0f, ascent + over - base_baseline);
        under_excess = max(0.0f, bounds.height - ascent + under - (base_line_height - base_baseline));
        extra = over_excess + under_excess;
    }
    if (extra <= 0.0f) return;
    float excess = over_excess + under_excess;
    if (excess <= 0.0f) {
        // a visible zero-height annotation still pairs with the base's physical font box.
        float baseline = ruby_base_content_baseline(context, base, bounds);
        over_excess = max(0.0f, baseline - base_baseline);
        under_excess = max(0.0f, bounds.height - baseline - max(0.0f, base_line_height - base_baseline));
        excess = over_excess + under_excess;
    }
    float over_leading = excess > 0.0f ? extra * over_excess / excess : 0.0f;
    float under_leading = excess > 0.0f ? extra * under_excess / excess : 0.0f;
    if (context->block.is_first_line) {
        float* leading = over_at_end ? &under_leading : &over_leading;
        // the first line has no preceding half-leading. Measure the ruby
        // strut's start side before the DOM font cell clips the em box.
        const FontProp* font = ruby->font;
        if (half_leading > 0.0f && has_content && *leading > 0.0f && font && font->font_handle) {
            float em = font_prop_used_size(font);
            float ascent = ruby_typographic_ascent(font->font_handle, em);
            if (ascent >= 0.0f) {
                float room = over_at_end ? base_line_height - base_baseline - (em - roundf(ascent))
                                         : base_baseline - roundf(ascent);
                *leading = max(*leading, (over_at_end ? under : over) - max(0.0f, room));
            }
        }
        // a continuation separated from its start edge must supply its own leading.
        context->line.ruby_annotation_start_leading = max(context->line.ruby_annotation_start_leading, *leading);
        *leading = max(0.0f, *leading - context->block.annotation_start_space);
    }
    float before = base_baseline + over_leading;
    float after = max(0.0f, base_line_height - base_baseline) + under_leading;
    // only leading that actually moves the line contributes to its static positions.
    if (horizontal_base) {
        float start_growth = before - context->line.max_ascender;
        context->line.ruby_annotation_over_shift += max(0.0f, min(start_growth, over_leading));
    }
    float end_growth = over_at_end ? before - context->line.max_ascender : after - context->line.max_descender;
    context->line.ruby_annotation_end_shift += max(0.0f, min(end_growth,
        over_at_end ? over_leading : under_leading));
    context->line.max_ascender = max(context->line.max_ascender, before);
    context->line.max_descender = max(context->line.max_descender, after);
    context->line.ruby_annotation_min_line_height = max(context->line.ruby_annotation_min_line_height,
        context->line.max_ascender + context->line.max_descender);
}

static bool ruby_level_has_content(const LayoutRubyLevel* level, Rect bounds) {
    // a zero-font reading can have atomic content even without a line to stack.
    return bounds.width > 0.0f || bounds.height > 0.0f || level->line.max_atomic_inline_height > 0.0f;
}

static void ruby_place_annotation_levels(LayoutContext* context, ViewSpan* ruby, LayoutRubySegment* segment,
        Rect base, const Linebox* base_line, float baseline, float line_height) {
    float over = 0.0f, under = 0.0f;
    bool visible = false;
    bool over_at_end = layout_line_over_is_block_end(context->block.flow_box);
    auto contribute = [&](LayoutRubyLevel* level, Rect annotation, bool is_under) {
        visible |= ruby_level_has_content(level, annotation);
        bool block_after = is_under != over_at_end;
        if (ruby_has_text_box_trim_ancestor(ruby, block_after ? TEXT_BOX_TRIM_END : TEXT_BOX_TRIM_START) ||
                annotation.height <= 0.0f) return;
        float extent = max(annotation.height, level->line.max_atomic_inline_height);
        float distance = block_after ? annotation.y + extent - base.y - base.height
            : base.y - annotation.y + extent - annotation.height;
        if (is_under) under = max(under, distance);
        else over = max(over, distance);
    };
    ruby_position_annotation_levels(ruby, segment, base, context->block.line_number, false, contribute);
    if (visible) ruby_contribute_line_metrics(context, ruby, base_line, &segment->base,
        baseline, line_height, base, over, under);
}

static void ruby_record_base_gap(LayoutContext* context, DomNode* before, float start, float width) {
    auto* gap = (LayoutRubyBaseGap*)arena_calloc(context->pass_arena, sizeof(LayoutRubyBaseGap));
    if (!gap) { log_error("ruby bidi: cannot retain a base boundary"); return; }
    gap->before = lam::up(before);
    gap->start = start;
    gap->width = width;
    gap->next = context->line.ruby_base_gaps;
    context->line.ruby_base_gaps = lam::up(gap);
}

static void ruby_record_anonymous_base_gaps(LayoutContext* context, LayoutRubySegment* segment, float start) {
    if (!segment->annotations || segment->base.element) return;
    // CSS Ruby §2.3.2: the DOM walk has no node for an implicit empty base.
    // retain each omitted range before the next base or the first annotation.
    LayoutRubyBox* base = segment->base.first;
    float cursor = start;
    for (int column = 0; column < segment->column_count;) {
        int end = base ? base->column : segment->column_count;
        if (end > column) {
            float width = ruby_column_range_width(segment, column, end - column);
            if (width > 0.0f) {
                LayoutRubyLevel* level = segment->annotations;
                DomNode* before = base ? base->nodes[0] : level->element;
                if (!before && level->first) before = level->first->nodes[0];
                if (!before) return;
                ruby_record_base_gap(context, before, cursor, width);
            }
            cursor += width;
        }
        if (!base) break;
        cursor += ruby_column_range_width(segment, base->column, base->span);
        column = base->column + base->span;
        base = base->next;
    }
}

static bool ruby_place_segment(LayoutContext* context, ViewSpan* ruby, LayoutRubySegment* segment,
        float start, float visual_start, Rect empty_base, const Linebox* base_line, float baseline, float line_height,
        bool finish_annotations = true) {
    segment->visual_start = visual_start;
    ruby_place_level(segment, &segment->base, ruby, start);
    if (ruby->display.inner == CSS_VALUE_RUBY)
        ruby_record_anonymous_base_gaps(context, segment, start);
    bool has_base = false;
    Rect base = ruby_base_level_bounds(ruby, &segment->base, empty_base, &has_base);
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next)
        ruby_place_level(segment, level, ruby, visual_start);
    if (finish_annotations)
        ruby_place_annotation_levels(context, ruby, segment, base, base_line, baseline, line_height);
    return has_base;
}

struct RubyLevelScope {
    LayoutContext* context;
    LayoutRubyLevel* previous;
    RubyLevelScope(LayoutContext* layout, LayoutRubyLevel* level)
        : context(layout), previous(layout->active_ruby_level.get()) { layout->active_ruby_level = lam::up(level); }
    ~RubyLevelScope() { context->active_ruby_level = lam::up(previous); }
};

static void ruby_flow_fragment_node(LayoutContext* context, LayoutRubyTextFragment* fragment, DomNode* node) {
    if (node->is_text()) {
        for (size_t index = fragment->first_run; index < fragment->end_run; index++) {
            LayoutRubyTextRun* run = &fragment->runs[index];
            if (run->source != node || run->first == run->last) continue;
            LayoutTextSliceScope slice(context, node, run->first, run->last, fragment->emitted);
            layout_flow_node(context, node);
            return;
        }
    } else layout_flow_node(context, node);
}

bool layout_ruby_active_level_children(LayoutContext* context, ViewSpan* span) {
    LayoutRubyLevel* level = context->active_ruby_level.get();
    if (!level) return false;
    LayoutRubyBox* box = level->first;
    if (box && box->fragmented && box->fragment) {
        bool owns = level->element == span;
        for (int index = 0; !owns && index < box->node_count; index++)
            owns = view_geometry_dom_is_descendant(span, box->nodes[index], true);
        if (!owns) return false;
        LayoutRubyTextFragment* fragment = box->fragment;
        DomNode* previous_child = nullptr;
        // materialize each selected source path once; unselected siblings generate no fragment or effects.
        for (size_t index = fragment->first_run; index < fragment->end_run; index++) {
            LayoutRubyTextRun* run = &fragment->runs[index];
            if (run->first == run->last) continue;
            DomNode* child = run->source;
            while (child->parent && child->parent != span) child = child->parent;
            if (child->parent != span || child == previous_child) continue;
            ruby_flow_fragment_node(context, fragment, child);
            previous_child = child;
        }
        return true;
    }
    if (level->element != span) return false;
    for (int index = 0; index < level->node_count; index++) {
        if (level->discarded && level->discarded[index]) layout_suppress_ignorable_container_text(level->nodes[index]);
        else if (!level->nodes[index]->ruby_annotation_hidden) layout_flow_node(context, level->nodes[index]);
    }
    return true;
}

static void ruby_flow_level(LayoutContext* context, LayoutRubyLevel* level) {
    RubyLevelScope selected(context, level);
    if (level->element) { layout_flow_node(context, level->element); return; }
    LayoutRubyBox* box = level->first;
    LayoutRubyTextFragment* fragment = box && box->fragmented ? box->fragment : nullptr;
    if (!fragment) {
        for (; box; box = box->next) {
            if (box->hidden) continue;
            for (int index = 0; index < box->node_count; index++) layout_flow_node(context, box->nodes[index]);
        }
        return;
    }
    DomNode* previous_root = nullptr;
    for (size_t index = fragment->first_run; index < fragment->end_run; index++) {
        LayoutRubyTextRun* run = &fragment->runs[index];
        if (run->first == run->last || run->root == previous_root) continue;
        ruby_flow_fragment_node(context, fragment, run->root);
        previous_root = run->root;
    }
}

bool layout_ruby_in_annotation_level(LayoutContext* context) {
    return context->active_ruby_level && context->active_ruby_level->annotation;
}

LayoutContextScope* layout_ruby_float_owner(LayoutContext* context, BlockContext* parent) {
    LayoutRubyLevel* level = context->active_ruby_level.get();
    LayoutContextScope* owner = level ? level->base_flow : nullptr;
    // a nested block (e.g. an inline-block in the reading) owns its own floats.
    return owner && parent->parent == &owner->saved_block ? owner : nullptr;
}

bool layout_ruby_annotation_outside_line(LayoutContext* context, ViewSpan* span) {
    // paired readings format in their own line. Neither baseline alignment
    // nor empty-inline repair may use the base line's strut for a reading.
    if (!layout_ruby_annotation_role(span->display.inner)) return false;
    LayoutRubyLevel* level = context->active_ruby_level.get();
    if (!layout_ruby_has_annotation_parent(span) &&
        !(span->fragment_geometry() && span->fragment_geometry()->has_ruby_column_geometry))
        return false;
    if (!level || !level->annotation) return true;
    if (level->element == span) return false;
    for (LayoutRubyBox* box = level->first; box; box = box->next)
        if (box->element == span) return false;
    return true;
}

static void ruby_flow_sources(LayoutContext* context, LayoutRubyModel* model, int first, int end) {
    for (int index = first; index < end; index++) {
        DomNode* node = model->nodes[index];
        RubySourceFlow flow = model->source_flow[index];
        if (flow == RubySourceFlow::Discard) { layout_suppress_ignorable_container_text(node); continue; }
        if (flow == RubySourceFlow::Annotation || layout_ruby_annotation_node(node)) continue;
        LayoutRubyLevel* base = nullptr;
        if (ruby_node_role(node) == CSS_VALUE_RUBY_BASE_CONTAINER) {
            for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
                if (segment->base.element == node) { base = &segment->base; break; }
            }
        }
        RubyLevelScope base_scope(context, base);
        layout_flow_node(context, node);
    }
}

static void ruby_clear_element_geometry(DomElement* element) {
    if (!element || !element->fragment_geometry()) return;
    element->fragment_geometry()->has_ruby_column_geometry = false;
    element->fragment_geometry()->has_empty_ruby_base = false;
    element->fragment_geometry()->has_ruby_parallel_fragments = false;
}

static void ruby_clear_level_geometry(LayoutRubyLevel* level) {
    ruby_clear_element_geometry(level->element);
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        ruby_clear_element_geometry(box->element);
        for (int index = 0; index < box->node_count; index++) box->nodes[index]->ruby_annotation_hidden = false;
    }
}

static void ruby_reset_box_views(LayoutContext* context, LayoutRubyBox* box) {
    auto descend = [](View* view, int) { return view->is_element(); };
    auto suppress = [&](View* view, int) {
        if (DomText* text = view->as_text()) {
            context->doc->view_tree->recycle_text_rects(text->rect);
            text->rect = nullptr;
        } else if (DomElement* element = view->as_element()) {
            element->content_width = element->content_height = 0.0f;
            ruby_clear_element_geometry(element);
        }
        view->view_type = RDT_VIEW_NONE;
        layout_set_view_geometry(view, 0.0f, 0.0f, 0.0f, 0.0f);
    };
    for (int index = 0; index < box->node_count; index++) {
        View* root = box->nodes[index];
        layout_walk_view_tree(root, descend, suppress, false, 0, true, root->next());
    }
}

static void ruby_suppress_annotation_box(LayoutContext* context, LayoutRubyBox* box) {
    ruby_reset_box_views(context, box);
    for (int index = 0; index < box->node_count; index++) box->nodes[index]->ruby_annotation_hidden = true;
}

static void ruby_finalize_annotation_line(LayoutContext* context, LayoutRubyLevel* level) {
    // the independent level owns its baseline phase; an empty level creates no annotation line.
    if (context->line.is_line_start || !context->line.start_view) return;
    if (level->element) view_vertical_align(context, level->element);
    else for (LayoutRubyBox* box = level->first; box; box = box->next) {
        if (box->hidden) continue;
        for (int index = 0; index < box->node_count; index++) {
            DomNode* node = box->nodes[index];
            view_vertical_align(context, node);
            // CSS Ruby §2.5: an anonymous separator is a direct DOM child
            // of the ruby. The later base-line walk must preserve its baseline.
            if (!box->whitespace || node->view_type != RDT_VIEW_TEXT) continue;
            for (TextRect* rect = lam::view_require_text(node)->rect; rect; rect = rect->next)
                rect->ruby_annotation_aligned = true;
        }
    }
}

static void ruby_layout_annotation_level(LayoutContext* context, LayoutRubyLevel* level,
                                          const Linebox* base_line, float column_width) {
    LayoutContextScope state(context);
    LayoutViewScope view(context);
    RubyLevelScope level_scope(context, level);
    // CSS Ruby §2.1.1: the annotation IFC borrows its containing BFC; committed floats survive line-state restoration.
    context->block.parent = lam::up(&state.saved_block);
    context->block.is_bfc_root = false;
    // this stage emits one selected parallel interval, not an independent soft-wrap decision.
    LayoutInlineKeepScope keep(context, true);
    context->block.inline_box_metrics = nullptr;
    // the measured columns contain every reading; RTL placement needs a finite alignment edge.
    line_init(context, base_line->left, base_line->left + column_width);
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        if (box->hidden) ruby_suppress_annotation_box(context, box);
    }
    if (!ruby_level_has_visible_boxes(level)) {
        // CSS Ruby §2.4: a collapsed level emits no line, including through a shared level container.
        level->line = context->line;
        ruby_measure_used_level(level);
        return;
    }
    level->base_flow = &state;
    ruby_flow_level(context, level);
    level->base_flow = nullptr;
    LayoutRubyTextFragment* fragment = level->first ? level->first->fragment : nullptr;
    // CSS Text §4.1.3 trims each parallel fragment's separator before ruby-align distributes its space.
    if (fragment && level->first->fragmented && fragment->last + 1 < fragment->plan.count)
        line_consume_trailing_collapsible_space(context, true, true, true);
    ruby_finalize_annotation_line(context, level);
    level->line = context->line;
    ruby_measure_used_level(level);
}

static void ruby_select_level_line(LayoutRubyLevel* level, int line_number) {
    for (LayoutRubyBox* box = level->first; box; box = box->next) {
        box->fragmented = true;
        box->fragment_line = line_number;
    }
}

static void ruby_select_segment_line(LayoutRubySegment* segment, int line_number) {
    ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
        ruby_select_level_line(level, line_number);
    });
}

static void ruby_align_annotation_model(ViewSpan* ruby, LayoutRubyModel* model,
        Rect empty_base, int line_number, bool selected = false) {
    LayoutRubySegment* previous = nullptr;
    for (LayoutRubySegment* unit = model->first; unit; unit = unit->next) {
        LayoutRubySegment* segment = ruby_source_segment(unit);
        if (segment == previous) continue;
        previous = segment;
        if (selected && (!segment->placed || segment->line_number != line_number)) continue;
        if (model->run ? model->run->fragmented :
                ruby->fragment_geometry() && ruby->fragment_geometry()->has_ruby_parallel_fragments)
            ruby_select_segment_line(segment, line_number);
        bool on_line = false;
        for (LayoutRubyBox* box = segment->base.first; box; box = box->next) {
            for (int index = 0; index < box->node_count; index++)
                on_line |= layout_inline_span_has_content_on_line(box->nodes[index], line_number);
        }
        if (segment->base.first && !on_line) continue;
        Rect base = ruby_base_level_bounds(ruby, &segment->base, empty_base);
        auto no_contribution = [](LayoutRubyLevel*, Rect, bool) {};
        ruby_position_annotation_levels(ruby, segment, base, line_number, true, no_contribution);
    }
}

static void ruby_finish_block_line(LayoutContext* context) {
    if (context->line.is_line_start) return;
    context->line.is_last_line = true;
    line_break(context);
}

static bool ruby_segment_is_unbroken(LayoutContext* context, LayoutRubySegment* segment) {
    if (!segment->base.first || segment->source_start < 0) return false;
    for (LayoutRubyBox* box = segment->base.first; box; box = box->next)
        if (box->has_forced_break) return false;
    LayoutIntrinsicMinRun breaks;
    ruby_segment_break_run(context, segment, &breaks, true);
    return !breaks.has_used_break;
}

static bool ruby_has_unbroken_segments(LayoutContext* context, LayoutRubyModel* model) {
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next)
        if (!ruby_segment_is_unbroken(context, segment)) return false;
    return model->first != nullptr;
}

static bool ruby_segment_boundary(LayoutContext* context, LayoutRubySegment* previous,
        LayoutRubySegment* segment, bool used_breaks) {
    LayoutIntrinsicMinRun edge;
    ruby_minimum_last_source(&edge, previous->base.last);
    LayoutRubyBox* first = segment->base.first;
    return first && first->node_count && layout_intrinsic_boundary_break(
        context, edge.previous, first->nodes[0], false, used_breaks);
}

static void ruby_resolve_break_groups(LayoutContext* context, LayoutRubyModel* model, bool used_breaks,
        bool include_text_breaks = false) {
    // cache each group's suffix in two linear walks; long words must not rescan all following units per unit.
    for (LayoutRubySegment* first = model->first; first;) {
        float width = 0.0f;
        LayoutRubySegment* end = first;
        bool interior_break = false;
        while (end) {
            bool text_break = include_text_breaks && end->can_fragment_text;
            width += text_break ? end->prefix_width : end->width;
            LayoutRubySegment* next = end->next;
            if (text_break || !next || ruby_segment_boundary(context, end, next, used_breaks)) {
                interior_break = text_break;
                end = next;
                break;
            }
            end = next;
        }
        float remaining = width;
        for (LayoutRubySegment* segment = first; segment != end; segment = segment->next) {
            segment->group_width[used_breaks] = width;
            segment->remaining_width[used_breaks] = remaining;
            segment->group_reaches_end[used_breaks] = !end && !interior_break;
            remaining -= segment->width;
        }
        first = end;
    }
}

static bool ruby_crosses_isolate(DomNode* node, DomNode* common) {
    for (DomNode* parent = node->parent; parent && parent != common; parent = parent->parent) {
        if (!parent->is_element() || layout_resolved_display(parent).outer == CSS_VALUE_CONTENTS) continue;
        if (layout_unicode_bidi_isolate(layout_inline_boundary_keyword(parent->as_element(),
                CSS_PROPERTY_UNICODE_BIDI, CSS_VALUE_NORMAL, CSS_VALUE_NORMAL))) return true;
    }
    return false;
}

static float ruby_edge_overhang(LayoutContext* context, ViewSpan* ruby, LayoutRubySegment* segment,
        const RubySourceFlowOrigin& origin, bool before, float preceding_space = 0.0f,
        bool internal_edge = false, DomNode* edge = nullptr) {
    if (!segment || !segment->annotations || (!edge && ruby->view_type != RDT_VIEW_INLINE))
        return 0.0f;
    // the neighbors of an anonymous container are adjacent to its source range.
    if (!edge) edge = ruby;
    // an internal float has changed the available band. Keep the full column
    // until the neighboring glyph's placement in that band is known.
    if (origin.changed_exclusion(context)) return 0.0f;
    LayoutRubyBox* base = before ? segment->base.first : segment->base.last;
    if (!base || base->column >= segment->column_count) return 0.0f;
    float width = segment->columns[base->column].max_content;
    if (width <= base->natural_width) return 0.0f;
    // CSS Ruby permits only the unused edge of the aligned base to overlap.
    RubyDistribution distribution = ruby_distribution(base,
        segment->base.element ? segment->base.element : ruby, width);
    float room = before ? distribution.leading : distribution.trailing;
    if (room <= 0.0f) return 0.0f;
    float available = internal_edge ? preceding_space : 0.0f;
    if (available <= 0.0f) {
        // ordinary inline wrappers share their surrounding text, while
        // atomic inlines and bidi isolates (including other ruby) do not.
        DomNode* common = nullptr;
        DomNode* neighbor = nullptr;
        uint32_t cp = layout_adjacent_inline_codepoint(edge, before,
            LAYOUT_INLINE_TEXT_KEEP_ASCII_SPACE, &common, &neighbor);
        if (!cp || !neighbor || !neighbor->is_text() || ruby_crosses_isolate(edge, common) ||
            ruby_crosses_isolate(neighbor, common)) return 0.0f;
        DomElement* owner = neighbor->parent ? neighbor->parent->as_element() : nullptr;
        LayoutFontScope font_scope(context, owner ? owner->font.get() : nullptr);
        FontProp* font = context->font.style;
        if (!font || !font_box_handle(&context->font) ||
            font_prop_used_size(font) > font_prop_used_size(ruby->fontp())) return 0.0f;
        if (is_space(cp)) {
            // a trailing separator occupies space only if inline content follows it.
            // leading space must already have survived the line's collapse pass.
            if (before) {
                if (preceding_space <= 0.0f) return 0.0f;
            } else {
                uint32_t next = layout_adjacent_inline_codepoint(edge, false, LAYOUT_INLINE_TEXT_FIND_LINE_CONTENT);
                if (!next || next == '\n') return 0.0f;
            }
            available = layout_intrinsic_collapsed_space_width(context, neighbor);
        } else {
            available = layout_measure_glyph_advance(context, font_box_handle(&context->font), font, cp);
        }
    }
    // adjacent readings can share a single glyph. Reserve half for each side
    // and cap the overlap at half an em of the outermost reading on this edge.
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
        LayoutRubyBox* box = before ? level->first : level->last;
        if (!box || box->hidden) continue;
        // ruby-overhang applies to the annotation container. Only an
        // anonymous level always takes its setting from the ruby itself.
        if (css_prop_compute_cascaded_keyword(level->element ? level->element : ruby,
                CSS_PROPERTY_RUBY_OVERHANG, CSS_VALUE_AUTO) == CSS_VALUE_NONE) return 0.0f;
        DomElement* owner = box->element ? box->element : level->element;
        if (owner) available = min(available, font_prop_used_size(owner->fontp()));
    }
    return min(room, max(0.0f, available * 0.5f));
}

static void ruby_annotation_line_membership(LayoutRubySegment* segment, int line_number) {
    auto stamp = [&](View* view, bool, int) {
        view->inline_line_number = line_number;
        if (ViewText* text = lam::view_as<RDT_VIEW_TEXT>(view))
            for (TextRect* rect = text->rect; rect; rect = rect->next) rect->line_number = line_number;
    };
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
        if (level->element) level->element->inline_line_number = line_number;
        for (LayoutRubyBox* box = level->first; box; box = box->next)
            ruby_walk_box(box, stamp, [](View*, int) {}, true);
    }
}

static void ruby_record_line_run(LayoutContext* context, const LayoutRubyRun* range,
        float start, float baseline_offset, float base_height, bool fragmented) {
    // each line owns its copy of the source interval. Multiple selected
    // columns on this line contribute a single advance to the parent bidi pass.
    LayoutRubyRun* selected = context->line.anonymous_ruby_runs;
    if (!selected || selected->first != range->first) {
        selected = (LayoutRubyRun*)arena_calloc(context->pass_arena, sizeof(LayoutRubyRun));
        if (!selected) { log_error("ruby run: cannot retain the line's anonymous source range"); return; }
        *selected = *range;
        selected->start = start;
        selected->baseline_offset = baseline_offset;
        selected->base_height = base_height;
        selected->fragmented = fragmented;
        selected->next = context->line.anonymous_ruby_runs;
        context->line.anonymous_ruby_runs = lam::up(selected);
    }
    selected->width = context->line.advance_x - selected->start;
}

static bool ruby_finish_segment_flow(LayoutContext* context, ViewSpan* ruby,
        LayoutRubyModel* model, LayoutRubySegment* segment, ScratchScope* scope,
        const RubySourceFlowOrigin& origin, bool source_fragments, float preceding_space = 0.0f) {
    // whole units and selected text fragments commit through one column/baseline stage.
    ruby_measure_used_level(&segment->base);
    Linebox base_line = context->line;
    for (LayoutRubyLevel* level = segment->annotations; level; level = level->next)
        ruby_layout_annotation_level(context, level, &base_line, segment->width);
    // a float in a reading can change the available band after base emission.
    float start = ruby_base_flow_start(context, &segment->base, origin);
    ruby_resolve_segment_columns(segment, scope, &model->failed);
    if (model->failed) return false;
    float height = 0.0f;
    float baseline = line_baseline_position(context, &height);
    float overhang = source_fragments || origin.line_number != context->block.line_number ||
        (segment != model->first && !preceding_space)
        ? 0.0f : ruby_edge_overhang(context, ruby, segment, origin, true, preceding_space, segment != model->first,
            model->run ? model->run->first.get() : nullptr);
    float end_overhang = !source_fragments && segment == model->last
        ? ruby_edge_overhang(context, ruby, segment, origin, false, 0.0f, false,
            model->run ? model->run->last.get() : nullptr) : 0.0f;
    ruby_place_segment(context, ruby, segment, start - overhang, start - overhang, {}, &base_line, baseline, height,
        !segment->flow_source);
    context->line.advance_x = start - overhang + segment->width - end_overhang;
    if (model->run)
        ruby_record_line_run(context, model->run, start, -baseline, height, true);
    else if (ruby->view_type == RDT_VIEW_INLINE)
        layout_inline_record_advance(context, ruby, start, context->line.advance_x);
    // selected source rectangles already carry their own line membership, including older fragments.
    if (!source_fragments) ruby_annotation_line_membership(segment, context->block.line_number);
    segment->placed = true;
    segment->line_number = context->block.line_number;
    LayoutRubySegment* source = ruby_source_segment(segment);
    source->placed = true;
    source->line_number = context->block.line_number;
    return true;
}

static void ruby_merge_annotation_line(Linebox* target, const Linebox* source) {
    // merge baseline/extent facts, not cursors or break opportunities belonging to individual columns.
    float Linebox::* const extents[] = {&Linebox::max_ascender, &Linebox::max_descender,
        &Linebox::max_css_baseline_ascender, &Linebox::max_inline_line_height,
        &Linebox::max_atomic_inline_height, &Linebox::max_text_ascender, &Linebox::max_text_descender,
        &Linebox::max_normal_line_height, &Linebox::c1_control_line_height,
        &Linebox::max_top_bottom_height, &Linebox::max_top_height, &Linebox::max_bottom_height};
    for (auto field : extents) target->*field = max(target->*field, source->*field);
    bool Linebox::* const facts[] = {&Linebox::has_native_metrics, &Linebox::has_expanded_inline_lh,
        &Linebox::has_baseline_shift, &Linebox::has_different_inline_font,
        &Linebox::has_inline_font_size_difference, &Linebox::has_c1_control_text,
        &Linebox::has_non_c1_text, &Linebox::has_direct_block_text};
    for (auto field : facts) target->*field = target->*field || source->*field;
    if (!target->start_view) target->start_view = source->start_view;
    target->is_line_start = target->is_line_start && source->is_line_start;
}

static void ruby_finalize_flow_line(LayoutContext* context, ViewSpan* ruby, LayoutRubyModel* model) {
    int line_number = context->block.line_number;
    for (LayoutRubySegment* first = model->first; first;) {
        LayoutRubySegment* segment = ruby_source_segment(first);
        LayoutRubySegment* end = first->next;
        while (end && ruby_source_segment(end) == segment) end = end->next;
        if (first->flow_source && segment->placed && segment->line_number == line_number) {
            ruby_select_segment_line(segment, line_number);
            for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
                level->line = {};
                level->line.is_line_start = true;
            }
            for (LayoutRubySegment* unit = first; unit != end; unit = unit->next) {
                if (!unit->placed || unit->line_number != line_number) continue;
                LayoutRubyLevel* level = segment->annotations;
                for (LayoutRubyLevel* selected = unit->annotations; selected; selected = selected->next) {
                    if (selected->line.start_view && !selected->line.is_line_start) {
                        if (!level->line.start_view) level->line = selected->line;
                        else ruby_merge_annotation_line(&level->line, &selected->line);
                    }
                    level = level->next;
                }
            }
            for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
                if (!level->line.start_view) continue;
                LayoutContextScope state(context);
                RubyLevelScope selected(context, level);
                context->line = level->line;
                context->block.inline_box_metrics = nullptr;
                ruby_finalize_annotation_line(context, level);
                level->line = context->line;
            }
            // all columns now share one annotation IFC and one envelope for this selected line.
            Linebox base_line = context->line;
            float height = 0.0f;
            float baseline = line_baseline_position(context, &height);
            ruby_place_annotation_levels(context, ruby, segment, ruby_level_bounds(&segment->base, ruby),
                &base_line, baseline, height);
        }
        first = end;
    }
}

static void ruby_flow_unbroken_segments(LayoutContext* context, ViewSpan* ruby,
        LayoutRubyModel* model, ScratchScope* scope) {
    LayoutRubyFlowScope selected(context, ruby, model);
    LayoutRubySegment* previous = nullptr;
    ruby_resolve_break_groups(context, model, false);
    ruby_resolve_break_groups(context, model, true);
    int source = 0;
    bool may_wrap = layout_inline_allows_soft_wrap(context, ruby);
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        ruby_flow_sources(context, model, source, segment->source_start);
        float left = context->line.has_float_intrusion ? context->line.effective_left : context->line.left;
        float right = context->line.has_float_intrusion ? context->line.effective_right : context->line.right;
        // normal opportunities take precedence when the whole word fits on a fresh line.
        bool emergency = segment->group_width[false] > right - left;
        float required = segment->remaining_width[emergency];
        bool boundary = previous ? ruby_segment_boundary(context, previous, segment, emergency)
            : context->line.wrap_opportunity_before_nowrap;
        if (may_wrap && boundary && !context->line.is_line_start &&
                context->line.advance_x + required > right + kTextLayoutSubpixelEpsilon)
            line_break(context);
        RubySourceFlowOrigin origin(context);
        float preceding_space = context->line.has_space
            ? layout_measure_space_advance(context, font_box_handle(&context->font), context->font.style) : 0.0f;
        {
            LayoutInlineKeepScope keep(context, true);
            ruby_flow_sources(context, model, segment->source_start, segment->source_end);
        }
        if (!ruby_finish_segment_flow(context, ruby, model, segment, scope,
                origin, false, preceding_space)) return;
        previous = segment;
        source = segment->source_end;
    }
    ruby_flow_sources(context, model, source, model->node_count);
    if (!model->run && ruby->view_type != RDT_VIEW_INLINE) {
        ruby_finish_block_line(context);
        // block Ruby is outside the ordinary inline ancestor callback chain.
        for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
            Rect base = ruby_level_bounds(&segment->base, ruby);
            ruby_position_annotation_levels(ruby, segment, base, segment->line_number, true,
                [](LayoutRubyLevel*, Rect, bool) {});
        }
    }
}

static bool ruby_fragment_element_needs_full_flow(DomElement* element) {
    if (!element) return false;
    // break elements contribute non-text boundaries (or annotation separators) absent from a text-leaf plan.
    if (element->tag() == MARKUP_NAME_BR || element->tag() == MARKUP_NAME_WBR) return true;
    // fragment bounds descend ordinary inlines; independent formatting contexts remain whole units.
    DisplayValue display = layout_resolved_display(element);
    if (!layout_display_is_inline_level(display.outer) || display.inner == CSS_VALUE_RUBY ||
            layout_intrinsic_element_is_atomic_inline(element)) return true;
    // generated children are additional sources, beyond this direct-text fragment's plan.
    if (dom_element_has_before_content(element) || dom_element_has_after_content(element)) return true;
    BoxMetrics edges = layout_boundary_metrics(element->bound);
    for (int side = CSS_BOX_SIDE_TOP; side <= CSS_BOX_SIDE_LEFT; side++)
        if (edges.margin.values[side] != 0.0f || edges.padding.values[side] != 0.0f ||
                edges.border.values[side] != 0.0f) return true;
    return false;
}

// prefix plans retain original text leaves; mixed boxes keep the general formatter.
static int ruby_count_text_runs(DomNode* node) {
    if (node->is_comment()) return 0;
    if (node->is_text()) return layout_text_combine_upright_applies(node) ? -1 : 1;
    DomElement* element = node->as_element();
    if (!element || ruby_fragment_element_needs_full_flow(element)) return -1;
    int count = 0;
    for (DomNode* child = element->first_child; child; child = child->next_sibling) {
        int nested = ruby_count_text_runs(child);
        if (nested < 0) return -1;
        count += nested;
    }
    return count;
}

static bool ruby_collect_text_runs(LayoutContext* context, DomNode* node, DomNode* root,
        ScratchScope* scope, LayoutRubyTextFragment* fragment) {
    if (node->is_comment()) return true;
    if (node->is_text()) {
        LayoutRubyTextRun* run = &fragment->runs[fragment->run_count++];
        run->source = node;
        run->root = root;
        if (!node->text_data(&run->source_length)) return false;
        if (!layout_measure_text_break_plan(context, node, scope, &run->plan)) return false;
        if (fragment->run_count > 1) {
            LayoutRubyTextRun* previous = run - 1;
            run->source_start = previous->source_start + previous->source_length;
            if (previous->source_length && layout_text_is_collapsible_whitespace(previous->source,
                    previous->source_length - 1, 1) && run->plan.leading_space.next_advance > 0.0f &&
                    run->source_length &&
                    layout_text_is_collapsible_whitespace(node, 0, 1)) {
                // the earlier source owns a collapsed separator, including its font/spacing.
                LayoutTextBreakPoint leading = run->plan.leading_space;
                if (run->plan.count > 1 && run->plan.points[1].source_end == leading.source_end) {
                    memmove(run->plan.points + 1, run->plan.points + 2,
                        (--run->plan.count - 1) * sizeof(LayoutTextBreakPoint));
                }
                float repeated_space = leading.next_advance;
                for (size_t index = 1; index < run->plan.count; index++) {
                    run->plan.points[index].advance -= repeated_space;
                    run->plan.points[index].next_advance -= repeated_space;
                }
                run->plan.points[0].source_end = leading.source_end;
                run->plan.points[0].advance = run->plan.points[0].next_advance = 0.0f;
                run->plan.width -= repeated_space;
                run->plan.leading_space = {};
            }
        }
        return true;
    }
    for (DomNode* child = node->as_element()->first_child; child; child = child->next_sibling)
        if (!ruby_collect_text_runs(context, child, root, scope, fragment)) return false;
    return true;
}

static bool ruby_build_box_text_plan(LayoutContext* context, LayoutRubyBox* box, ScratchScope* scope) {
    if (box->fragment) return true;
    if (box->hidden || box->whitespace || box->has_forced_break) return false;
    int count = 0;
    for (int index = 0; index < box->node_count; index++) {
        int nested = ruby_count_text_runs(box->nodes[index]);
        if (nested < 0) return false;
        count += nested;
    }
    if (!count) return false;
    LayoutRubyTextFragment* fragment = scope->array_zero<LayoutRubyTextFragment>(1);
    if (!fragment) return false;
    fragment->runs = scope->array_zero<LayoutRubyTextRun>((size_t)count);
    if (!fragment->runs) return false;
    for (int index = 0; index < box->node_count; index++)
        if (!ruby_collect_text_runs(context, box->nodes[index], box->nodes[index], scope, fragment)) return false;
    size_t capacity = 2;
    for (size_t index = 0; index < fragment->run_count; index++) capacity += fragment->runs[index].plan.count;
    fragment->plan.points = scope->array_zero<LayoutTextBreakPoint>(capacity);
    if (!fragment->plan.points) return false;
    float advance = 0.0f;
    float trailing = 0.0f;
    for (size_t index = 0; index < fragment->run_count; index++) {
        LayoutRubyTextRun* run = &fragment->runs[index];
        if (!index) {
            fragment->plan.points[fragment->plan.count++] = run->plan.points[0];
            fragment->plan.leading_space = run->plan.leading_space;
        }
        else if (layout_intrinsic_boundary_break(context, (run - 1)->source, run->source, false, false)) {
            LayoutTextBreakPoint edge = (run - 1)->plan.points[(run - 1)->plan.count - 1];
            float trim = (run - 1)->plan.width - edge.advance;
            fragment->plan.points[fragment->plan.count++] = {run->source_start,
                advance - trim, advance + run->plan.points[0].next_advance};
        }
        for (size_t point = 1; point + 1 < run->plan.count; point++) {
            LayoutTextBreakPoint measured = run->plan.points[point];
            measured.source_end += run->source_start;
            measured.advance += advance;
            measured.next_advance += advance;
            fragment->plan.points[fragment->plan.count++] = measured;
        }
        advance += run->plan.width;
        if (run->plan.width > 0.0f)
            trailing = run->plan.width - run->plan.points[run->plan.count - 1].advance;
    }
    LayoutRubyTextRun* last = &fragment->runs[fragment->run_count - 1];
    fragment->plan.points[fragment->plan.count++] = {last->source_start + last->source_length, advance - trailing, advance};
    fragment->plan.width = advance;
    box->fragment = fragment;
    return true;
}

static bool ruby_prepare_text_level(LayoutContext* context, LayoutRubyLevel* level, ScratchScope* scope,
        float* prefix_width) {
    *prefix_width = 0.0f;
    LayoutRubyBox* box = level->first;
    if (ruby_fragment_element_needs_full_flow(level->element) || !box || box != level->last ||
            !ruby_build_box_text_plan(context, box, scope)) return false;
    LayoutRubyTextFragment* fragment = box->fragment;
    float origin = max(fragment->plan.points[0].next_advance, fragment->plan.leading_space.next_advance);
    for (size_t index = 1; index + 1 < fragment->plan.count; index++) {
        const LayoutTextBreakPoint& point = fragment->plan.points[index];
        if (point.advance > origin && point.next_advance < fragment->plan.width) {
            *prefix_width = point.advance - origin;
            break;
        }
    }
    return true;
}

static bool ruby_copy_column_flow_level(LayoutRubyLevel* source, LayoutRubyLevel* target,
        int column, ScratchScope* scope) {
    LayoutRubyBox* box = ruby_box_in_column(source, column, true);
    if (!box || box->whitespace || box->span != 1) return false;
    LayoutRubyBox* selected = scope->array_zero<LayoutRubyBox>(1);
    if (!selected) return false;
    *selected = *box;
    selected->next = nullptr;
    selected->column = 0;
    selected->spanning = false;
    *target = *source;
    target->next = nullptr;
    // hidden units still use the ordinary child walker; it must not replay other columns.
    target->nodes = selected->nodes;
    target->node_count = selected->node_count;
    target->discarded = nullptr;
    target->first = target->last = selected;
    target->box_count = 1;
    return true;
}

static bool ruby_prepare_column_flow_units(LayoutContext* context, LayoutRubyModel* source,
        LayoutRubyModel* target, ScratchScope* scope) {
    // units borrow normalized source ranges; splitting flow must not split DOM owners or spanning readings.
    target->nodes = source->nodes;
    target->run = source->run;
    target->node_count = source->node_count;
    target->source_flow = source->source_flow;
    RubyBuildContext build = {context, scope, target, false};
    for (LayoutRubySegment* segment = source->first; segment; segment = segment->next) {
        bool supported = true;
        ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
            for (LayoutRubyBox* box = level->first; box; box = box->next)
                supported &= !box->whitespace && box->span == 1;
        });
        if (!supported) return false;
        for (int column = 0; column < segment->column_count; column += 2) {
            LayoutRubySegment* unit = ruby_append_segment(&build);
            if (!unit) return false;
            unit->source_start = segment->source_start;
            unit->source_end = segment->source_end;
            unit->flow_source = segment;
            if (!ruby_copy_column_flow_level(&segment->base, &unit->base, column, scope)) return false;
            for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
                LayoutRubyLevel* selected = ruby_append_annotation_level(&build, unit);
                if (!selected || !ruby_copy_column_flow_level(level, selected, column, scope)) return false;
            }
            ruby_resolve_segment_columns(unit, scope, &target->failed);
            if (target->failed) return false;
        }
    }
    return true;
}

static float ruby_fragment_width(LayoutRubyTextFragment* fragment, size_t last) {
    float end = last + 1 == fragment->plan.count ? fragment->plan.width : fragment->plan.points[last].advance;
    return max(0.0f, end - fragment->plan.points[fragment->first].next_advance);
}

static bool ruby_select_fragment(LayoutRubySegment* segment, float available, bool overflow) {
    LayoutRubyTextFragment* base = segment->base.first->fragment;
    size_t final = base->plan.count - 1;
    float remaining = ruby_fragment_width(base, final);
    // CSS Ruby §3.4.2 recommends approximately equal proportions in parallel levels.
    for (size_t step = 1; step < final - base->first; step++) {
        size_t candidate = overflow ? base->first + step : final - step;
        float width = ruby_fragment_width(base, candidate);
        if (width <= 0.0f || base->plan.points[candidate].next_advance >= base->plan.width ||
                (!overflow && width > available + kTextLayoutSubpixelEpsilon)) continue;
        float proportion = width / remaining;
        bool fits = true;
        for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
            if (level->first->hidden) continue;
            LayoutRubyTextFragment* reading = level->first->fragment;
            float reading_remaining = ruby_fragment_width(reading, reading->plan.count - 1);
            float best_distance = FLT_MAX;
            reading->last = reading->first;
            for (size_t index = reading->first + 1; index + 1 < reading->plan.count; index++) {
                float prefix = ruby_fragment_width(reading, index);
                if (prefix <= 0.0f || reading->plan.points[index].next_advance >= reading->plan.width ||
                        (!overflow && prefix > available + kTextLayoutSubpixelEpsilon)) continue;
                float distance = fabsf(prefix / reading_remaining - proportion);
                if (distance < best_distance) { best_distance = distance; reading->last = index; }
            }
            fits &= reading->last > reading->first;
        }
        if (fits) { base->last = candidate; return true; }
    }
    return false;
}

static void ruby_select_source_intervals(LayoutRubyTextFragment* fragment) {
    size_t first = fragment->plan.points[fragment->first].source_end;
    size_t last = fragment->plan.points[fragment->last].source_end;
    fragment->first_run = fragment->run_count;
    fragment->end_run = 0;
    for (size_t index = 0; index < fragment->run_count; index++) {
        LayoutRubyTextRun* run = &fragment->runs[index];
        run->first = first > run->source_start ? min(first - run->source_start, run->source_length) : 0;
        run->first = max(run->first, run->plan.points[0].source_end);
        run->last = last > run->source_start ? min(last - run->source_start, run->source_length) : 0;
        if (run->first >= run->last) run->first = run->last = 0;
        else { fragment->first_run = min(fragment->first_run, index); fragment->end_run = index + 1; }
    }
}

static bool ruby_flow_parallel_text(LayoutContext* context, ViewSpan* ruby,
        LayoutRubyModel* model, ScratchScope* scope) {
    // inline callbacks finalize selected readings; block ruby has a separate completion protocol.
    if ((!model->run && ruby->view_type != RDT_VIEW_INLINE) || !model->first ||
            context->block.direction != CSS_VALUE_LTR || context->block.first_line_style_active ||
            layout_element_writing_mode(ruby) != WM_HORIZONTAL_TB ||
            !layout_inline_allows_soft_wrap(context, ruby) ||
            (!model->run && (dom_element_has_before_content(ruby) || dom_element_has_after_content(ruby)))) return false;
    // replaying a source float/positioned child per fragment would corrupt its single placement.
    for (int index = 0; index < model->node_count; index++)
        if (!ruby_node_in_flow(model->nodes[index])) return false;
    bool column_units = false;
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next)
        column_units |= segment->column_count > 1;
    LayoutRubyModel columns = {};
    if (column_units) {
        if (!ruby_prepare_column_flow_units(context, model, &columns, scope)) return false;
        model = &columns;
    }
    bool has_text_break = false;
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        if (segment->column_count != 1 || segment->source_start < 0) return false;
        bool supported = true, parallel_break = true;
        float prefix = 0.0f;
        ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
            if (level->first && level->first->hidden) return;
            float level_prefix = 0.0f;
            supported &= ruby_prepare_text_level(context, level, scope, &level_prefix);
            parallel_break &= level_prefix > 0.0f;
            prefix = max(prefix, level_prefix);
        });
        // independent descendants remain whole when no parallel interior opportunity exists.
        if (!supported && !ruby_segment_is_unbroken(context, segment)) return false;
        segment->has_text_flow = supported;
        parallel_break &= supported;
        segment->can_fragment_text = parallel_break;
        segment->prefix_width = parallel_break ? prefix : segment->width;
        has_text_break |= parallel_break;
    }
    // indivisible columns can still wrap at their shared base-text seams.
    if (!has_text_break && !column_units) return false;
    // all applicability checks precede source reset or emission, including indivisible neighbors.
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next)
        ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
            ruby_reset_box_views(context, level->first);
            if (level->element) {
                level->element->view_type = RDT_VIEW_NONE;
                layout_set_view_geometry(level->element, 0.0f, 0.0f, 0.0f, 0.0f);
            }
        });
    ruby_resolve_break_groups(context, model, true, true);
    LayoutRubyFlowScope selected(context, ruby, model);
    if (!model->run) {
        if (DomFragmentGeometry* geometry = ruby->ensure_fragment_geometry())
            geometry->has_ruby_parallel_fragments = true;
    }
    LayoutRubySegment* previous = nullptr;
    int source = 0;
    for (LayoutRubySegment* segment = model->first; segment; segment = segment->next) {
        ruby_flow_sources(context, model, source, segment->source_start);
        LayoutRubyTextFragment* base = segment->has_text_flow ? segment->base.first->fragment : nullptr;
        auto each_box = [&](auto visit) {
            ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
                if (!level->first->hidden) visit(level->first);
            });
        };
        bool boundary = previous ? ruby_segment_boundary(context, previous, segment, true)
            : context->line.wrap_opportunity_before_nowrap;
        LayoutRubySegment* next = segment->next;
        bool bound_tail = next && !ruby_segment_boundary(context, segment, next, true);
        float tail = bound_tail ? next->remaining_width[true] : 0.0f;
        bool reaches_end = !next || (bound_tail && next->group_reaches_end[true]);
        while (!base || base->first + 1 < base->plan.count) {
            if (context->line.is_line_start) update_line_for_bfc_floats(context);
            if (base) each_box([&](LayoutRubyBox* box) {
                if (box == segment->base.first && !context->line.is_line_start && !context->line.has_space) return;
                LayoutRubyTextFragment* fragment = box->fragment;
                if (fragment->first == 0 && fragment->plan.leading_space.next_advance > 0.0f)
                    fragment->plan.points[0] = fragment->plan.leading_space;
                // a collapsed leading separator has no prefix; it belongs to the previous line's edge.
                while (fragment->first + 2 < fragment->plan.count &&
                        ruby_fragment_width(fragment, fragment->first + 1) <= 0.0f)
                    fragment->first++;
            });
            float left = context->line.has_float_intrusion ? context->line.effective_left : context->line.left;
            float right = context->line.has_float_intrusion ? context->line.effective_right : context->line.right;
            float available = max(0.0f, right - context->line.advance_x);
            float remaining = base ? 0.0f : segment->width;
            if (base) each_box([&](LayoutRubyBox* box) {
                box->fragmented = true;
                box->fragment_line = context->block.line_number;
                box->fragment->last = box->fragment->plan.count - 1;
                remaining = max(remaining, ruby_fragment_width(box->fragment, box->fragment->last));
            });
            // a final piece reserves the first legal paired prefix of any forbidden following group.
            bool full = remaining + tail <= available + kTextLayoutSubpixelEpsilon;
            DomNode* edge = model->run ? model->run->last.get() : ruby;
            if (full && reaches_end && !layout_inline_boundary_allows_soft_wrap(context, edge))
                full = layout_following_inline_content_fits(context, edge,
                    remaining + tail + (model->run ? 0.0f : layout_inline_end_edge(ruby)));
            if (!full && (!segment->can_fragment_text || !ruby_select_fragment(segment, available, false))) {
                if (!context->line.is_line_start && ((base && base->emitted) || boundary)) {
                    ruby_finalize_flow_line(context, ruby, model);
                    line_break(context);
                    continue;
                }
                // an indivisible parallel unit overflows together when no legal smaller piece fits.
                if (base && (!segment->can_fragment_text || !ruby_select_fragment(segment, right - left, true)))
                    each_box([](LayoutRubyBox* box) { box->fragment->last = box->fragment->plan.count - 1; });
            }
            bool final = !base || base->last + 1 == base->plan.count;
            if (base) each_box([](LayoutRubyBox* box) { ruby_select_source_intervals(box->fragment); });
            RubySourceFlowOrigin origin(context);
            {
                LayoutInlineKeepScope keep(context, true);
                ruby_flow_level(context, &segment->base);
                if (!final) line_consume_trailing_collapsible_space(context, true, true, true);
            }
            if (!ruby_finish_segment_flow(context, ruby, model, segment, scope, origin, base != nullptr)) return true;
            if (!final) {
                ruby_finalize_flow_line(context, ruby, model);
                line_break(context);
            }
            if (!base) break;
            each_box([](LayoutRubyBox* box) {
                box->fragment->emitted = true;
                box->fragment->first = box->fragment->last;
            });
        }
        previous = segment;
        source = segment->source_end;
    }
    ruby_flow_sources(context, model, source, model->node_count);
    ruby_finalize_flow_line(context, ruby, model);
    return true;
}

static void ruby_prepare_unbroken_float_band(LayoutContext* context, ViewSpan* ruby,
        LayoutRubyModel* model, const IntrinsicSizes& sizes) {
    if (ruby->view_type != RDT_VIEW_INLINE || sizes.has_used_content_break ||
            layout_inline_flow_is_kept(context) ||
            context->block.direction != CSS_VALUE_LTR ||
            layout_element_writing_mode(ruby) != WM_HORIZONTAL_TB ||
            !ruby_has_unbroken_segments(context, model)) return;
    BlockContext* bfc = block_context_find_bfc(&context->block);
    if (!bfc || (!bfc->left_float_count && !bfc->right_float_count)) return;

    // D5.5.1: the existing measurement scope restores selected fragments and generated effects.
    float height = layout_ruby_intrinsic_height(context, ruby, sizes.max_content);
    height = max(height, context->line.max_ascender + context->line.max_descender);
    layout_prepare_inline_float_band(context, ruby, height);
    float width = sizes.max_content + layout_inline_end_edge(ruby);
    if (context->line.wrap_opportunity_before_nowrap &&
            line_has_prior_flow_content(&context->line) &&
            (context->line.advance_x + width > context->line.effective_right + kTextLayoutSubpixelEpsilon ||
             (!layout_inline_boundary_allows_soft_wrap(context, ruby) &&
              !layout_following_inline_content_fits(context, ruby, width)))) {
        // choose the boundary before emitting source; following unbreakable boxes keep their shared unit.
        line_break(context);
        layout_prepare_inline_float_band(context, ruby, height);
    }
    if (!line_has_prior_flow_content(&context->line) &&
            context->line.advance_x + width > context->line.effective_right &&
            width <= context->line.right - context->line.left) {
        float next_y = find_line_y_for_width_with_floats(bfc, &context->block, &context->line,
            width, context->block.advance_y, height);
        if (next_y > context->block.advance_y) {
            context->block.advance_y = next_y;
            line_reset(context);
            layout_prepare_inline_float_band(context, ruby, height);
        }
    }
}

static void ruby_layout_children(LayoutContext* context, ViewSpan* ruby, LayoutRubyRun* run) {
    ScratchScope scope(&context->scratch);
    LayoutRubyModel model = layout_ruby_build_model(context, ruby, &scope, true, run);
    if (model.failed) { log_error("ruby model: used normalization allocation failed"); return; }
    // an anonymous run borrows inherited style only. Its parent keeps its own box and line.
    DomFragmentGeometry* ext = run ? nullptr : ruby->ensure_fragment_geometry();
    if (!run) ruby_clear_element_geometry(ruby);
    bool inline_root = !run && ruby->view_type == RDT_VIEW_INLINE;
    float start = context->line.advance_x;
    RubySourceFlowOrigin origin(context);
    float preceding_space = context->line.has_space
        ? layout_measure_space_advance(context, font_box_handle(&context->font), context->font.style) : 0.0f;
    bool has_annotations = false;
    for (LayoutRubySegment* segment = model.first; segment; segment = segment->next) {
        ruby_clear_level_geometry(&segment->base);
        for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
            has_annotations = true;
            ruby_clear_level_geometry(level);
        }
    }
    bool parallel_wraps = true;
    if (has_annotations) {
        IntrinsicSizes sizes = ruby_measure_model(context, &model, &scope, false);
        parallel_wraps = sizes.has_used_content_break;
        if (model.failed) return;
        if (!run) ruby_prepare_unbroken_float_band(context, ruby, &model, sizes);
        start = context->line.advance_x;
        origin = RubySourceFlowOrigin(context);
        if (parallel_wraps) {
            bool flowed = ruby_flow_parallel_text(context, ruby, &model, &scope);
            if (!flowed && ruby_has_unbroken_segments(context, &model)) {
                ruby_flow_unbroken_segments(context, ruby, &model, &scope);
                flowed = true;
            }
            if (flowed) {
                // an unpaired reading can extend beyond the last base. When all
                // columns fit one line, publish the line's complete allocated advance.
                Rect bounds;
                if (inline_root && !inline_span_has_multiple_line_fragments(ruby) &&
                        layout_inline_line_bounds(context, ruby, context->block.line_number, &bounds))
                    ruby_publish_geometry(ruby, bounds.x, bounds.width);
                return;
            }
        }
    }
    {
        // CSS Ruby §3.4: soft breaks require an opportunity in every parallel box.
        LayoutInlineKeepScope parallel_flow(context, !parallel_wraps);
        ruby_flow_sources(context, &model, 0, model.node_count);
    }
    // without annotation levels, base flow already owns each line's widths and cursors.
    if (!has_annotations) {
        if (!inline_root && !run) ruby_finish_block_line(context);
        return;
    }
    if (inline_root) compute_span_bounding_box(ruby, false, font_box_handle(&context->font));
    float font_height = font_get_cell_height(font_box_handle(&context->font));
    Rect base_content = inline_root ? ruby_inline_base_content_bounds(ruby)
        : Rect{start, context->block.advance_y + context->block.lead_y, 0.0f, font_height};
    float base_top = base_content.y;
    float base_height = base_content.height;
    Linebox base_line = context->line;
    bool base_has_content = false, annotations_have_content = false, has_reading = false;
    for (LayoutRubySegment* segment = model.first; segment; segment = segment->next) {
        for (LayoutRubyLevel* level = segment->annotations; level; level = level->next) {
            ruby_layout_annotation_level(context, level, &base_line, segment->width);
            has_reading |= level->first != nullptr;
            // an empty rt can start an inline line without contributing any size.
            annotations_have_content |= ruby_level_has_content(level, ruby_level_bounds(level));
        }
    }
    // an empty reading places no restriction on base wrapping. Earlier lines
    // have already been aligned, and their union is not the final column's width.
    bool fragmented_base = inline_root && !annotations_have_content &&
        origin.line_number != context->block.line_number && inline_span_has_multiple_line_fragments(ruby);
    start = model.first ? ruby_base_flow_start(context, &model.first->base, origin) : start;
    for (LayoutRubySegment* segment = model.first; segment; segment = segment->next) {
        if (fragmented_base) ruby_select_level_line(&segment->base, context->block.line_number);
        ruby_measure_used_level(&segment->base);
        Rect bounds = ruby_level_bounds(&segment->base);
        if (bounds.width > 0.0f || bounds.height > 0.0f) {
            if (fragmented_base && !base_has_content) start = bounds.x;
            base_has_content = true;
        }
    }
    float natural_advance = context->line.advance_x - start;
    // pairing creates a base even when its reading is empty. Only the base
    // contributes the strut and a completed fragment must not start another line.
    bool needs_empty_base = !base_has_content && (annotations_have_content ||
        (has_reading && origin.line_number == context->block.line_number));
    if (needs_empty_base) {
        contribute_inline_strut(context, ruby, inline_root ? ruby : nullptr);
        if (!context->line.start_view) context->line.start_view = lam::up(run
            ? static_cast<View*>(run->first.get()) : inline_root
                ? static_cast<View*>(ruby) : ruby->first_placed_child());
        context->line.is_line_start = false;
    }
    base_line = context->line;
    float base_line_height = 0.0f;
    float base_baseline = line_baseline_position(context, &base_line_height);
    if (needs_empty_base) {
        float ascender = 0.0f, descender = 0.0f;
        font_get_content_area_split(font_box_handle(&context->font), &ascender, &descender);
        base_top = layout_inline_font_box_y(context, ruby, context->block.line_height,
            ascender, descender, base_baseline, 0.0f);
        if (inline_root) {
            LayoutInlineDecorationEdges edges = layout_inline_decoration_edges(ruby);
            ruby->y = base_top - edges.top;
        }
        base_height = font_height;
    }
    layout_ruby_resolve_columns(&model, &scope);
    if (model.failed) { log_error("ruby model: used-layout scratch allocation failed"); return; }
    float overhang = origin.line_number != context->block.line_number ? 0.0f
        : ruby_edge_overhang(context, ruby, model.first, origin, true, preceding_space, false,
            run ? run->first.get() : nullptr);
    float end_overhang = ruby_edge_overhang(context, ruby, model.last, origin, false,
        0.0f, false, run ? run->last.get() : nullptr);
    float cursor = start - overhang;
    // CSS Ruby §3.5 orders segments by the container direction. The bidi
    // pass moves bases, while readings keep their own formatting context.
    bool reverse_segments = inline_root && !fragmented_base && model.first != model.last &&
        layout_text_used_direction(ruby) == CSS_VALUE_RTL;
    float visual_end = cursor;
    if (reverse_segments)
        for (auto* segment = model.first; segment; segment = segment->next)
            visual_end += segment->width;
    bool has_base = false;
    for (LayoutRubySegment* segment = model.first; segment; segment = segment->next) {
        if (reverse_segments) {
            visual_end -= segment->width;
            if (segment != model.first)
                ruby_record_base_gap(context, model.nodes[segment->source_start], cursor, 0.0f);
        }
        Rect empty_base = {cursor, base_top, segment->width, max(base_height, font_height)};
        has_base |= ruby_place_segment(context, ruby, segment, cursor, reverse_segments ? visual_end : cursor, empty_base,
            &base_line, base_baseline, base_line_height);
        cursor += segment->width;
    }
    float advance = cursor - start - end_overhang;
    // an anonymous run shares its parent with other inlines. Scan only the model's sources.
    if (!fragmented_base &&
            layout_element_writing_mode(ruby) == WM_HORIZONTAL_TB &&
            (run || (inline_root && inline_span_has_out_of_flow_descendant(ruby))))
        ruby_align_static_cursors(context, ruby, &model, -overhang);
    context->line.advance_x += advance - natural_advance;
    if (ext) {
        ext->has_empty_ruby_base = !has_base;
        ext->ruby_empty_base_block_size = font_height;
    }
    if (run) {
        // the base line can still move when a taller neighbor arrives.
        ruby_record_line_run(context, run, start, base_top - context->block.advance_y - base_baseline,
            max(base_height, font_height), false);
    } else if (inline_root) {
        if (fragmented_base) return;
        // column geometry owns both decorations; margins remain external to the inline's border box.
        bool rtl = context->block.direction == CSS_VALUE_RTL;
        float before = layout_inline_span_edge_extent(ruby, rtl, true, false);
        float after = layout_inline_span_edge_extent(ruby, rtl, false, false);
        ruby_publish_geometry(ruby, start - before, advance + before + after);
    }
    else if (!context->line.is_line_start) {
        // finish the anonymous inline while its normalized model remains in scratch.
        float ascender = 0.0f, descender = 0.0f;
        font_get_content_area_split(font_box_handle(&context->font), &ascender, &descender);
        float baseline = line_baseline_position(context, nullptr);
        Rect empty_base = {start, context->block.advance_y + baseline - ascender, advance, font_height};
        // line_break advances the cursor; alignment still belongs to the completed line.
        int completed_line = context->block.line_number;
        ruby_finish_block_line(context);
        ruby_align_annotation_model(ruby, &model, empty_base, completed_line);
    }
}

void layout_ruby_children(LayoutContext* context, ViewSpan* ruby) {
    ruby_layout_children(context, ruby, nullptr);
}

static bool ruby_improper_child(CssEnum role, CssEnum parent) {
    if (parent == CSS_VALUE_RUBY || !css_display_is_ruby_internal(role)) return false;
    if (role == CSS_VALUE_RUBY_BASE) return parent != CSS_VALUE_RUBY_BASE_CONTAINER;
    if (role == CSS_VALUE_RUBY_TEXT) return parent != CSS_VALUE_RUBY_TEXT_CONTAINER;
    return true;
}

// CSS Ruby §2.2 applies to the box tree. Whitespace and non-participating
// sources can separate internals but cannot begin or end a generated box.
enum class RubyRunItem : uint8_t { Internal, Separator, Boundary };

static RubyRunItem ruby_run_item(DomNode* node, CssEnum parent_role) {
    if (node->is_text())
        return layout_text_node_has_content(node) ? RubyRunItem::Boundary : RubyRunItem::Separator;
    if (!node->is_element()) return RubyRunItem::Separator;
    DisplayValue display = layout_resolved_display(node);
    if (layout_display_is_none(display) || !ruby_node_in_flow(node)) return RubyRunItem::Separator;
    if (display.outer != CSS_VALUE_CONTENTS)
        return ruby_improper_child(display.inner, parent_role) ? RubyRunItem::Internal : RubyRunItem::Boundary;
    // only consume a wrapper here when its entire projection belongs to this run.
    RubyRunItem result = RubyRunItem::Separator;
    for (DomNode* child = layout_paint_first_child(node->as_element()); child; child = layout_paint_next(child)) {
        RubyRunItem item = ruby_run_item(child, parent_role);
        if (item == RubyRunItem::Boundary) return item;
        if (item == RubyRunItem::Internal) result = item;
    }
    return result;
}

bool layout_ruby_find_run(DomNode* first, LayoutRubyRun* run) {
    if (!first || !first->is_element()) return false;
    DisplayValue display = layout_resolved_display(first);
    if (display.outer != CSS_VALUE_CONTENTS && !css_display_is_ruby_internal(display.inner)) return false;
    ViewSpan* parent = lam::view_as_element(first->parent);
    if (!parent) return false;
    CssEnum parent_role = ruby_node_role(parent);
    if (ruby_run_item(first, parent_role) != RubyRunItem::Internal) return false;
    run->first = lam::up(first);
    run->last = run->first;
    run->owner = lam::up(parent);
    for (DomNode* node = layout_formatting_next_child(parent, first); node;
            node = layout_formatting_next_child(parent, node)) {
        RubyRunItem item = ruby_run_item(node, parent_role);
        if (item == RubyRunItem::Boundary) break;
        if (item == RubyRunItem::Internal) run->last = lam::up(node);
    }
    return true;
}

DomNode* layout_flow_run(LayoutContext* context, DomNode* first) {
    LayoutRubyRun range = {};
    if (layout_ruby_find_run(first, &range)) {
        ruby_layout_children(context, range.owner, &range);
        return range.last;
    }
    layout_flow_node(context, first);
    return first;
}

void layout_ruby_align_anonymous_runs(LayoutContext* context, ViewSpan* owner) {
    float baseline = context->block.advance_y + line_baseline_position(context, nullptr);
    for (LayoutRubyRun* run = context->line.anonymous_ruby_runs; run; run = run->next) {
        if (run->aligned || (owner && run->owner != owner)) continue;
        ScratchScope scope(&context->scratch);
        LayoutRubyModel model = layout_ruby_build_model(context, run->owner, &scope, false, run);
        if (model.failed) { log_error("ruby run: final alignment allocation failed"); continue; }
        Rect empty = {0.0f, baseline + run->baseline_offset, 0.0f, run->base_height};
        ruby_align_annotation_model(run->owner, &model, empty, context->block.line_number);
        run->aligned = true;
    }
}

void layout_ruby_align_annotations_after_line(LayoutContext* context, ViewSpan* ruby) {
    for (LayoutRubyFlowScope* flow = context->active_ruby_flow.get(); flow; flow = flow->previous) {
        if (flow->ruby != ruby) continue;
        ruby_align_annotation_model(ruby, flow->model, {}, context->block.line_number, true);
        return;
    }
    ScratchScope scope(&context->scratch);
    LayoutRubyModel model = layout_ruby_build_model(context, ruby, &scope, false);
    if (model.failed) { log_error("ruby model: final alignment scratch allocation failed"); return; }
    ruby_align_annotation_model(ruby, &model, ruby_inline_base_content_bounds(ruby), context->block.line_number);
}

static void ruby_remove_box_alignment(LayoutRubyBox* box) {
    float offset = 0.0f;
    auto remove = [&](View* view, bool leaf, int) {
        if (!leaf) return;
        if (view->view_type != RDT_VIEW_TEXT) {
            layout_shift_inline_fragment(view, box->fragment_line, -offset, 0.0f);
            return;
        }
        ViewText* text = lam::view_require_text(view);
        for (TextRect* rect = text->rect; rect; rect = rect->next) {
            if (rect->line_number != box->fragment_line) continue;
            rect->x -= offset;
            rect->width -= rect->ruby_alignment_advance;
            offset += rect->ruby_alignment_advance;
            if (rect->ruby_alignment_advance != 0.0f) rect->justification_spacing = 0.0f;
            rect->ruby_alignment_offset = rect->ruby_alignment_advance = 0.0f;
        }
        adjust_text_bounds(text);
    };
    ruby_walk_box(box, remove, ruby_refresh_inline_bounds);
}

View* layout_ruby_trim_trailing_space(LayoutContext* context, ViewText* text, TextRect* rect,
        float* advance, bool suppress_text) {
    ViewSpan* ruby = nullptr;
    for (DomNode* parent = text ? text->parent.get() : nullptr; parent; parent = parent->parent) {
        // annotation and atomic descendants own independent whitespace contexts.
        if (layout_ruby_annotation_node(parent) || parent->view_type != RDT_VIEW_INLINE) return nullptr;
        if (layout_resolved_display(parent).inner == CSS_VALUE_RUBY) {
            ruby = lam::view_require<RDT_VIEW_INLINE>(parent);
            break;
        }
    }
    if (!ruby || !ruby->fragment_geometry() || context->block.direction != CSS_VALUE_LTR ||
            layout_element_writing_mode(ruby) != WM_HORIZONTAL_TB ||
            dom_element_has_before_content(ruby) || dom_element_has_after_content(ruby) ||
            (!ruby->fragment_geometry()->has_ruby_column_geometry && !ruby->fragment_geometry()->has_ruby_parallel_fragments)) return nullptr;
    for (LayoutRubyFlowScope* flow = context->active_ruby_flow.get(); flow; flow = flow->previous) {
        if (flow->ruby != ruby) continue;
        bool placed = false;
        for (LayoutRubySegment* unit = flow->model->first; unit; unit = unit->next) {
            if (!unit->placed || unit->line_number != context->block.line_number) continue;
            for (LayoutRubyBox* box = unit->base.first; box; box = box->next)
                for (int index = 0; index < box->node_count; index++)
                    placed |= view_geometry_dom_is_descendant(text, box->nodes[index], true);
        }
        // a selected interval trimmed before emission has not allocated its columns yet.
        if (!placed) return nullptr;
        break;
    }

    ScratchScope scope(&context->scratch);
    LayoutRubyModel model = layout_ruby_build_model(context, ruby, &scope, false);
    if (model.failed) return nullptr;
    bool supported = true;
    float start = FLT_MAX, old_width = 0.0f;
    for (LayoutRubySegment* segment = model.first; segment; segment = segment->next) {
        ruby_select_segment_line(segment, context->block.line_number);
        ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
            supported &= !ruby_fragment_element_needs_full_flow(level->element);
            for (LayoutRubyBox* box = level->first; box; box = box->next) {
                supported &= !ruby_fragment_element_needs_full_flow(box->element);
                ruby_walk_box(box, [&](View* view, bool, int) {
                    if (view->view_type == RDT_VIEW_INLINE)
                        supported &= !ruby_fragment_element_needs_full_flow(view->as_element());
                }, [](View*, int) {});
            }
            ruby_measure_used_level(level);
            Rect bounds = ruby_level_bounds(level);
            if (bounds.width > 0.0f || bounds.height > 0.0f) start = min(start, bounds.x);
        });
        ruby_resolve_segment_columns(segment, &scope, &model.failed);
        old_width += segment->width;
    }
    if (!supported || model.failed || start == FLT_MAX) return nullptr;

    // CSS Text Phase II changes natural content; CSS Ruby §3.1.1 then reallocates each paired column.
    text_rect_trim_trailing_space(text, rect, *advance, suppress_text);
    float cursor = start;
    for (LayoutRubySegment* segment = model.first; segment; segment = segment->next) {
        ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
            for (LayoutRubyBox* box = level->first; box; box = box->next) ruby_remove_box_alignment(box);
            ruby_measure_used_level(level);
        });
        // reuse the already allocated scratch columns; no new failure can follow source mutation.
        ruby_resolve_segment_columns(segment, &scope, &model.failed);
        ruby_for_each_level(segment, [&](LayoutRubyLevel* level) {
            ruby_place_level(segment, level, ruby, cursor);
        });
        cursor += segment->width;
    }
    if (!inline_span_has_multiple_line_fragments(ruby)) {
        float before = layout_inline_span_edge_extent(ruby, false, true, false);
        float after = layout_inline_span_edge_extent(ruby, false, false, false);
        ruby_publish_geometry(ruby, start - before, cursor - start + before + after);
    } else {
        ruby->fragment_geometry()->has_ruby_column_geometry = false;
        ruby_refresh_inline_bounds(ruby, 0);
    }
    layout_inline_record_advance(context, ruby, start, cursor);
    // a wider reading can absorb the removed base space without changing the line's consumption.
    *advance = old_width - (cursor - start);
    return ruby;
}

float layout_ruby_intrinsic_height(LayoutContext* context, DomElement* ruby, float available_width) {
    // D5.5.1: speculative flow must restore selected fragments as well as scalar boxes.
    ScratchScope counter_scratch(&context->scratch);
    CounterCheckpoint counters;
    if (!counters.enter(context->counter_context, &context->scratch, &counter_scratch.mark)) {
        log_error("ruby height: cannot isolate generated effects");
        return 0.0f;
    }
    radiant::LayoutFlowResult* selected = radiant::layout_flow_result_capture(context, ruby);
    if (!selected) { log_error("ruby height: cannot preserve selected flow"); return 0.0f; }
    radiant::LayoutMeasureScope measure(context, ruby);
    LayoutViewScope view(context);
    ViewBlock* block = lam::unsafe_view_block_element_storage(ruby);
    float content_width = available_width;
    if (layout_axis_has_given_size(block, true) &&
        !layout_axis_uses_intrinsic_size(block->blk, LAYOUT_AXIS_X)) {
        content_width = layout_content_size_if_border_box(block,
            layout_axis_given_size(block->block(), LAYOUT_AXIS_X), true);
    }
    content_width = max(content_width, 0.0f);
    block->view_type = RDT_VIEW_BLOCK;
    block->width = layout_border_size_from_content_box(block, content_width, true);
    block->height = layout_border_size_from_content_box(block, 0.0f, false);
    BlockContext parent = context->block;
    layout_setup_assigned_block_context(context, block, &parent, content_width, -1.0f);
    context->view = lam::up(static_cast<View*>(block));
    context->elmt = lam::up(static_cast<DomNode*>(ruby));
    setup_line_height(context, block);
    layout_setup_block_font_metrics(context);
    context->block.block_container_font = lam::up(context->font.style);
    setup_inline(context, block);
    float content_start = context->block.advance_y;
    layout_ruby_children(context, block);
    float height = max(0.0f, context->block.advance_y - content_start);
    if (!radiant::layout_flow_result_apply(context, selected))
        log_error("ruby height: selected flow restoration failed");
    radiant::layout_flow_result_release(context->pool, selected);
    return height;
}
