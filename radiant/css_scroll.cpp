#include "layout.hpp"
#include "lib/str.h"

static CssDeclaration* winning_axis_declaration(
    StyleTree* style, CssPropertyCode shorthand,
    CssPropertyCode physical, CssPropertyCode logical) {
    const CssPropertyCode candidates[] = {
        shorthand, physical, logical
    };
    CssPropertyCode sources[4] = {CSS_PROPERTY_ALL};
    size_t count = 1;
    for (CssPropertyCode property : candidates) {
        if (property != CSS_PROPERTY_COUNT) sources[count++] = property;
    }
    // rollback filters every declaration of the axis, including overlapping shorthands.
    return style_tree_get_component_declaration(style, sources, count);
}

static CssEnum scroll_axis_keyword_value(LayoutContext* lycon,
                                   const CssDeclaration* declaration,
                                   bool horizontal, bool overscroll, CssEnum inherited) {
    CssEnum initial = overscroll ? CSS_VALUE_AUTO : CSS_VALUE_VISIBLE;
    if (!declaration || !declaration->value) return initial;
    const CssValue* value = resolve_var_function(lycon, declaration->value);
    CssPropertyCode source = declaration->property_code;
    if (!value || !css_property_validate_value(source, value)) {
        return initial;
    }
    CssPropertyCode shorthand = overscroll ? CSS_PROPERTY_OVERSCROLL_BEHAVIOR : CSS_PROPERTY_OVERFLOW;
    if (source == shorthand && value->type == CSS_VALUE_TYPE_LIST) {
        value = value->data.list.values[horizontal ? 0 : value->data.list.count - 1];
    }
    if (!value || value->type != CSS_VALUE_TYPE_KEYWORD) return initial;
    CssEnum keyword = value->data.keyword;
    if (keyword == CSS_VALUE_INITIAL || keyword == CSS_VALUE_UNSET ||
        keyword == CSS_VALUE_REVERT || keyword == CSS_VALUE_REVERT_LAYER) {
        return initial;
    }
    if (keyword == CSS_VALUE_OVERLAY) return CSS_VALUE_AUTO;
    if (keyword == CSS_VALUE_INHERIT) return inherited;
    return keyword;
}

bool layout_compute_scroll_keyword_axes(LayoutContext* lycon, StyleTree* style,
        bool vertical, bool overscroll, CssEnum inherited_x, CssEnum inherited_y,
        CssEnum* out_x, CssEnum* out_y) {
    CssPropertyCode shorthand = overscroll ? CSS_PROPERTY_OVERSCROLL_BEHAVIOR : CSS_PROPERTY_OVERFLOW;
    CssDeclaration* x = winning_axis_declaration(style, shorthand,
        overscroll ? CSS_PROPERTY_OVERSCROLL_BEHAVIOR_X : CSS_PROPERTY_OVERFLOW_X,
        overscroll ? CSS_PROPERTY_COUNT : vertical ? CSS_PROPERTY_OVERFLOW_BLOCK : CSS_PROPERTY_OVERFLOW_INLINE);
    CssDeclaration* y = winning_axis_declaration(style, shorthand,
        overscroll ? CSS_PROPERTY_OVERSCROLL_BEHAVIOR_Y : CSS_PROPERTY_OVERFLOW_Y,
        overscroll ? CSS_PROPERTY_COUNT : vertical ? CSS_PROPERTY_OVERFLOW_INLINE : CSS_PROPERTY_OVERFLOW_BLOCK);
    if (!x && !y) return false;
    CssEnum x_value = x ? scroll_axis_keyword_value(lycon, x, true, overscroll, inherited_x) : *out_x;
    CssEnum y_value = y ? scroll_axis_keyword_value(lycon, y, false, overscroll, inherited_y) : *out_y;
    // CSS Overflow 3 §3.1 computes visible/clip against a scrollable opposite axis.
    bool x_scrollable = !overscroll && layout_is_scrollable_overflow(x_value);
    bool y_scrollable = !overscroll && layout_is_scrollable_overflow(y_value);
    if (y_scrollable && x_value == CSS_VALUE_VISIBLE) x_value = CSS_VALUE_AUTO;
    if (x_scrollable && y_value == CSS_VALUE_VISIBLE) y_value = CSS_VALUE_AUTO;
    if (y_scrollable && x_value == CSS_VALUE_CLIP) x_value = CSS_VALUE_HIDDEN;
    if (x_scrollable && y_value == CSS_VALUE_CLIP) y_value = CSS_VALUE_HIDDEN;
    *out_x = x_value;
    *out_y = y_value;
    return true;
}

static void resolve_scroll_keyword_axes(DomElement* element, LayoutContext* lycon,
                                        ViewBlock* block, bool overscroll) {
    if (!block || !element->specified_style) return;
    DomElement* parent = dom_parent_element(element);
    const ScrollProp* inherited = parent ? parent->scroll() : &SCROLL_PROP_DEFAULT;
    // absent authored axes retain control/UA defaults already supplied by style setup.
    CssEnum x = overscroll ? block->scroll()->overscroll_x : block->scroll()->overflow_x;
    CssEnum y = overscroll ? block->scroll()->overscroll_y : block->scroll()->overflow_y;
    if (!layout_compute_scroll_keyword_axes(lycon, element->specified_style,
        layout_element_inline_axis_is_vertical(element), overscroll,
        overscroll ? inherited->overscroll_x : inherited->overflow_x,
        overscroll ? inherited->overscroll_y : inherited->overflow_y, &x, &y)) return;
    CssEnum initial = overscroll ? CSS_VALUE_AUTO : CSS_VALUE_VISIBLE;
    if (!block->scroller && x == initial && y == initial) return;
    block->ensure_scroll(lycon);
    if (overscroll) {
        block->scroller->overscroll_x = x;
        block->scroller->overscroll_y = y;
    } else {
        block->scroller->overflow_x = x;
        block->scroller->overflow_y = y;
    }
}

static void resolve_scroll_behavior(DomElement* element, LayoutContext* lycon) {
    if (!element || !element->specified_style) return;
    CssDeclaration* declaration = style_tree_get_declaration(
        element->specified_style, CSS_PROPERTY_SCROLL_BEHAVIOR);
    if (!declaration || !declaration->value) return;
    const CssValue* value = resolve_var_function(lycon, declaration->value);
    if (!value || (declaration->property_code != CSS_PROPERTY_ALL &&
        !css_property_validate_value(CSS_PROPERTY_SCROLL_BEHAVIOR, value)) ||
        value->type != CSS_VALUE_TYPE_KEYWORD) return;
    CssEnum keyword = value->data.keyword;
    if (keyword == CSS_VALUE_INHERIT) {
        DomElement* parent = dom_parent_element(element);
        keyword = parent ? parent->scroll()->scroll_behavior : CSS_VALUE_AUTO;
    } else if (keyword != CSS_VALUE_SMOOTH) {
        keyword = CSS_VALUE_AUTO;
    }
    element->ensure_scroll(lycon)->scroll_behavior = keyword;
}

static void resolve_resize(DomElement* element, LayoutContext* lycon) {
    if (!element || !element->specified_style) return;
    CssDeclaration* declaration = style_tree_get_declaration(element->specified_style, CSS_PROPERTY_RESIZE);
    if (!declaration) return;
    const CssValue* value = resolve_var_function(lycon, declaration->value);
    if (!value || value->type != CSS_VALUE_TYPE_KEYWORD) return;
    CssEnum keyword = value->data.keyword;
    if (keyword == CSS_VALUE_INHERIT) {
        DomElement* parent = dom_parent_element(element);
        keyword = parent ? parent->scroll()->resize : CSS_VALUE_NONE;
    } else if (keyword == CSS_VALUE_INITIAL || keyword == CSS_VALUE_UNSET ||
               declaration->property_code == CSS_PROPERTY_ALL) keyword = CSS_VALUE_NONE;
    if (keyword == CSS_VALUE_NONE || keyword == CSS_VALUE_HORIZONTAL ||
        keyword == CSS_VALUE_VERTICAL || keyword == CSS_VALUE_BOTH)
        element->ensure_scroll(lycon)->resize = keyword;
}

static void resolve_overflow_clip_margin(DomElement* element,
                                         LayoutContext* lycon, ViewBlock* block) {
    if (!block || !element->specified_style) return;
    CssDeclaration* declaration = style_tree_get_declaration(
        element->specified_style, CSS_PROPERTY_OVERFLOW_CLIP_MARGIN);
    if (!declaration || !declaration->value) return;
    ScrollProp* scroll = block->ensure_scroll(lycon);
    const CssValue* value = resolve_var_function(lycon, declaration->value);
    if (!value || (declaration->property_code != CSS_PROPERTY_ALL &&
        !css_property_validate_value(CSS_PROPERTY_OVERFLOW_CLIP_MARGIN, value))) return;
    if (value->type == CSS_VALUE_TYPE_KEYWORD) {
        if (value->data.keyword == CSS_VALUE_INHERIT) {
            DomElement* parent = dom_parent_element(element);
            const ScrollProp* inherited = parent ? parent->scroll() : &SCROLL_PROP_DEFAULT;
            scroll->overflow_clip_box = inherited->overflow_clip_box;
            scroll->overflow_clip_margin = inherited->overflow_clip_margin;
            return;
        }
        if (value->data.keyword == CSS_VALUE_INITIAL ||
            value->data.keyword == CSS_VALUE_UNSET ||
            value->data.keyword == CSS_VALUE_REVERT ||
            value->data.keyword == CSS_VALUE_REVERT_LAYER) return;
    }
    CssEnum box;
    const CssValue* component;
    if (!css_overflow_clip_margin_components(value, &box, &component)) return;
    float length = component ? resolve_length_value(lycon, CSS_PROPERTY_OVERFLOW_CLIP_MARGIN, component) : 0.0f;
    // validation, layout and CSSOM share the same optional box/length decomposition.
    scroll->overflow_clip_box = isfinite(length) ? box : CSS_VALUE_PADDING_BOX;
    scroll->overflow_clip_margin = isfinite(length) ? length : 0.0f;
}

static void resolve_scroll_snap(DomElement* element, LayoutContext* lycon) {
    if (!element || !element->specified_style) return;
    CssDeclaration* type_decl = style_tree_get_declaration(
        element->specified_style, CSS_PROPERTY_SCROLL_SNAP_TYPE);
    CssDeclaration* align_decl = style_tree_get_declaration(
        element->specified_style, CSS_PROPERTY_SCROLL_SNAP_ALIGN);
    if (!type_decl && !align_decl) return;
    ScrollProp* scroll = element->ensure_scroll(lycon);
    if (!scroll) return;
    ScrollSnapProp resolved = scroll->snap_style();
    DomElement* parent = dom_parent_element(element);
    const ScrollSnapProp& inherited = parent ? parent->scroll()->snap_style() : SCROLL_SNAP_DEFAULT;
    if (type_decl && type_decl->value) {
        const CssValue* value = resolve_var_function(lycon, type_decl->value);
        if (value && (type_decl->property_code == CSS_PROPERTY_ALL ||
            css_property_validate_value(CSS_PROPERTY_SCROLL_SNAP_TYPE, value))) {
            if (value->type == CSS_VALUE_TYPE_KEYWORD &&
                value->data.keyword == CSS_VALUE_INHERIT) {
                resolved.snap_axis = inherited.snap_axis;
                resolved.snap_mandatory = inherited.snap_mandatory;
                resolved.snap_strictness_explicit = inherited.snap_strictness_explicit;
            } else if (value->type != CSS_VALUE_TYPE_KEYWORD ||
                (value->data.keyword != CSS_VALUE_INITIAL &&
                 value->data.keyword != CSS_VALUE_UNSET &&
                 value->data.keyword != CSS_VALUE_REVERT &&
                 value->data.keyword != CSS_VALUE_REVERT_LAYER)) {
                const CssValue* axis = value->type == CSS_VALUE_TYPE_LIST
                    ? value->data.list.values[0] : value;
                const char* name = css_value_identifier_name(axis);
                if (name) {
                    if (str_ieq_cstr(name, "x")) resolved.snap_axis = SCROLL_SNAP_AXIS_X;
                    else if (str_ieq_cstr(name, "y")) resolved.snap_axis = SCROLL_SNAP_AXIS_Y;
                    else if (str_ieq_cstr(name, "both")) resolved.snap_axis = SCROLL_SNAP_AXIS_BOTH;
                    else if (str_ieq_cstr(name, "block")) resolved.snap_axis = SCROLL_SNAP_AXIS_BLOCK;
                    else if (str_ieq_cstr(name, "inline")) resolved.snap_axis = SCROLL_SNAP_AXIS_INLINE;
                    else if (str_ieq_cstr(name, "pair")) resolved.snap_axis = SCROLL_SNAP_AXIS_PAIR;
                    else resolved.snap_axis = SCROLL_SNAP_AXIS_NONE;
                }
                resolved.snap_mandatory = value->type == CSS_VALUE_TYPE_LIST &&
                    value->data.list.count == 2 &&
                    str_ieq_cstr(css_value_identifier_name(
                        value->data.list.values[1]), "mandatory");
                // Preserve authored proximity for computed-style serialization.
                resolved.snap_strictness_explicit = value->type == CSS_VALUE_TYPE_LIST &&
                    value->data.list.count == 2;
            }
        }
    }
    if (align_decl && align_decl->value) {
        const CssValue* value = resolve_var_function(lycon, align_decl->value);
        if (value && (align_decl->property_code == CSS_PROPERTY_ALL ||
            css_property_validate_value(CSS_PROPERTY_SCROLL_SNAP_ALIGN, value))) {
            if (value->type == CSS_VALUE_TYPE_KEYWORD &&
                value->data.keyword == CSS_VALUE_INHERIT) {
                resolved.snap_align_block = inherited.snap_align_block;
                resolved.snap_align_inline = inherited.snap_align_inline;
            } else if (value->type == CSS_VALUE_TYPE_LIST) {
                resolved.snap_align_block = value->data.list.values[0]->data.keyword;
                resolved.snap_align_inline = value->data.list.count == 2
                    ? value->data.list.values[1]->data.keyword
                    : resolved.snap_align_block;
            } else if (value->type == CSS_VALUE_TYPE_KEYWORD &&
                       value->data.keyword != CSS_VALUE_INITIAL &&
                       value->data.keyword != CSS_VALUE_UNSET &&
                       value->data.keyword != CSS_VALUE_REVERT &&
                       value->data.keyword != CSS_VALUE_REVERT_LAYER) {
                resolved.snap_align_block = value->data.keyword;
                resolved.snap_align_inline = value->data.keyword;
            }
        }
    }
    if (scroll->snap || resolved.snap_axis != SCROLL_SNAP_AXIS_NONE ||
        resolved.snap_align_block != CSS_VALUE_NONE || resolved.snap_align_inline != CSS_VALUE_NONE ||
        resolved.snap_mandatory || resolved.snap_strictness_explicit) {
        if (ScrollSnapProp* snap = ensure_scroll_snap(element, scroll, layout_prop_pool(lycon))) {
            *snap = resolved;
        }
    }
}

static void resolve_scroll_spacing(DomElement* element, LayoutContext* lycon,
                                   bool padding) {
    if (!element || !element->specified_style) return;
    const CssPropertyCode* family = layout_box_component_family(
        padding ? CSS_PROPERTY_SCROLL_PADDING : CSS_PROPERTY_SCROLL_MARGIN);
    const CssDeclaration* winners[4] = {};
    LayoutLogicalSides logical_sides = layout_element_logical_sides(element);
    for (int index = 0; index < 11; index++) {
        CssDeclaration* declaration = style_tree_get_declaration(
            element->specified_style, family[index]);
        if (!declaration) continue;
        CssBoxSide first = CSS_BOX_SIDE_TOP;
        CssBoxSide second = CSS_BOX_SIDE_TOP;
        if (index >= 1 && index <= 4) {
            first = second = (CssBoxSide)(index - 1);
        } else if (index >= 5) {
            LayoutPhysicalSides physical = layout_logical_physical_sides(
                layout_logical_property(family[index]), logical_sides);
            first = physical.first;
            second = physical.second;
        }
        for (int side = 0; side < 4; side++) {
            if (index != 0 && side != first && side != second) continue;
            if (!winners[side] ||
                css_declaration_cascade_compare(declaration, winners[side]) > 0) {
                winners[side] = declaration;
            }
        }
    }
    bool any = false;
    for (const CssDeclaration* winner : winners) any |= winner != nullptr;
    if (!any) return;
    ScrollProp* scroll = element->ensure_scroll(lycon);
    if (!scroll) return;
    DomElement* parent = dom_parent_element(element);
    const ScrollSnapProp& parent_snap = parent ? parent->scroll()->snap_style() : SCROLL_SNAP_DEFAULT;
    const ScrollSpacingValue* parent_values = padding
        ? parent_snap.scroll_padding : parent_snap.scroll_margin;
    ScrollSpacingValue target[4] = {};
    if (scroll->snap) {
        memcpy(target, padding ? scroll->snap->scroll_padding : scroll->snap->scroll_margin,
            sizeof(target));
    }
    for (int side = 0; side < 4; side++) {
        const CssDeclaration* winner = winners[side];
        if (!winner || !winner->value) continue;
        const CssValue* value = resolve_var_function(lycon, winner->value);
        if (!value || (winner->property_code != CSS_PROPERTY_ALL &&
            !css_property_validate_value(winner->property_code, value))) {
            target[side] = {};
            continue;
        }
        if (value->type == CSS_VALUE_TYPE_KEYWORD) {
            CssEnum keyword = value->data.keyword;
            if (keyword == CSS_VALUE_INHERIT) {
                target[side] = parent_values[side];
                continue;
            }
            if (keyword == CSS_VALUE_INITIAL || keyword == CSS_VALUE_UNSET ||
                keyword == CSS_VALUE_REVERT || keyword == CSS_VALUE_REVERT_LAYER) {
                target[side] = {};
                continue;
            }
        }
        value = layout_box_component_value(value, winner->property_code, (CssBoxSide)side, logical_sides);
        if (!value || (value->type == CSS_VALUE_TYPE_KEYWORD &&
            value->data.keyword == CSS_VALUE_AUTO)) {
            target[side] = {};
        } else if (padding && value->type == CSS_VALUE_TYPE_PERCENTAGE) {
            target[side] = {0.0f, (float)value->data.percentage.value / 100.0f, nullptr};
        } else if (padding && layout_css_value_has_percentage(value)) {
            // The parsed or substituted tree is retained by the view generation;
            // percent-bearing math must wait for this pane's final scrollport.
            target[side] = {0.0f, 0.0f, lam::up(value)};
        } else {
            float pixels = resolve_length_value(lycon, family[0], value);
            target[side] = isfinite(pixels) && (!padding || pixels >= 0.0f)
                ? ScrollSpacingValue{pixels, 0.0f, nullptr} : ScrollSpacingValue{};
        }
    }
    // Scroll-into-view uses spacing even when the snap axis is none.
    bool uses_spacing = false;
    for (const ScrollSpacingValue& item : target) {
        uses_spacing |= item.pixels != 0.0f || item.percent != 0.0f || item.expression;
    }
    if (scroll->snap || uses_spacing) {
        if (ScrollSnapProp* snap = ensure_scroll_snap(element, scroll, layout_prop_pool(lycon))) {
            memcpy(padding ? snap->scroll_padding : snap->scroll_margin, target, sizeof(target));
        }
    }
}

void layout_resolve_scroll_styles(DomElement* element, LayoutContext* lycon, ViewBlock* block) {
    // resolve overflow before writing the remaining scroll properties to the selected view.
    resolve_scroll_keyword_axes(element, lycon, block, false);
    resolve_scroll_keyword_axes(element, lycon, block, true);
    resolve_scroll_behavior(element, lycon);
    resolve_resize(element, lycon);
    resolve_overflow_clip_margin(element, lycon, block);
    resolve_scroll_snap(element, lycon);
    resolve_scroll_spacing(element, lycon, false);
    resolve_scroll_spacing(element, lycon, true);
}
