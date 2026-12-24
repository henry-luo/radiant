#pragma once

#include "layout.hpp"

IntrinsicSizes layout_ruby_intrinsic_sizes(LayoutContext* context, DomElement* ruby);
float layout_ruby_intrinsic_height(LayoutContext* context, DomElement* ruby, float available_width);
void layout_ruby_children(LayoutContext* context, ViewSpan* ruby);
bool layout_ruby_active_level_children(LayoutContext* context, ViewSpan* level);
inline bool layout_ruby_annotation_role(CssEnum role) {
    return role == CSS_VALUE_RUBY_TEXT || role == CSS_VALUE_RUBY_TEXT_CONTAINER;
}
bool layout_ruby_has_annotation_parent(DomNode* node);
bool layout_ruby_in_annotation_level(LayoutContext* context);
bool layout_ruby_annotation_outside_line(LayoutContext* context, ViewSpan* annotation);
void layout_ruby_align_annotations_after_line(LayoutContext* context, ViewSpan* ruby);
View* layout_ruby_trim_trailing_space(LayoutContext* context, ViewText* text, TextRect* rect,
    float* advance, bool suppress_text);
