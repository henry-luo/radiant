#pragma once

#include "layout.hpp"

// CSS Ruby §2.2 generates a box around a source interval, without introducing
// a DOM parent. The completed line reconstructs its model from this range.
struct LayoutRubyRun {
    lam::Up<ViewSpan> owner;
    lam::Up<DomNode> first;
    lam::Up<DomNode> last;
    float start, width;
    float baseline_offset;
    float base_height;
    bool fragmented;
    bool aligned;
    lam::Up<LayoutRubyRun> next;
};

bool layout_ruby_find_run(DomNode* first, LayoutRubyRun* run);
bool layout_ruby_space_outside_base(DomNode* node);
IntrinsicSizes layout_ruby_intrinsic_sizes(LayoutContext* context, DomElement* ruby,
    const LayoutRubyRun* run = nullptr);
float layout_ruby_intrinsic_height(LayoutContext* context, DomElement* ruby, float available_width);
void layout_ruby_children(LayoutContext* context, ViewSpan* ruby);
// ordinary sibling walkers advance past all source boxes consumed by an anonymous ruby.
DomNode* layout_flow_run(LayoutContext* context, DomNode* first);
void layout_ruby_align_anonymous_runs(LayoutContext* context, ViewSpan* owner = nullptr);
bool layout_ruby_active_level_children(LayoutContext* context, ViewSpan* level);
inline bool layout_ruby_annotation_role(CssEnum role) {
    return role == CSS_VALUE_RUBY_TEXT || role == CSS_VALUE_RUBY_TEXT_CONTAINER;
}
bool layout_ruby_has_annotation_parent(DomNode* node);
bool layout_ruby_in_annotation_level(LayoutContext* context);
LayoutContextScope* layout_ruby_float_owner(LayoutContext* context, BlockContext* parent);
bool layout_ruby_annotation_outside_line(LayoutContext* context, ViewSpan* annotation);
void layout_ruby_align_annotations_after_line(LayoutContext* context, ViewSpan* ruby);
View* layout_ruby_trim_trailing_space(LayoutContext* context, ViewText* text, TextRect* rect,
    float* advance, bool suppress_text);
