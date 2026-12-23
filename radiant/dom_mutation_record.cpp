#include "dom_mutation_record.hpp"
#include "css_mutation_queries.hpp"
#include "event.hpp"
#include "event_host.hpp"
#include "view.hpp"
#include "lambda/input/css/dom_lifecycle.hpp"
#include "lib/str.h"
#include "lib/mem_grow.hpp"
#include "lib/provider.hpp"
#include "lib/log.h"
#include <string.h>

static const RadiantSceneMutationOps* scene_mutation_ops = nullptr;
bool radiant_dom_scene_mutation_register(const RadiantSceneMutationOps* operations) {
    return lambda_provider_register(&scene_mutation_ops, operations, &RadiantSceneMutationOps::parameter_changed);
}

static inline uint32_t dom_mutation_bit(DomJsMutationKind kind) {
    uint32_t slot = (uint32_t)kind;
    if (slot >= 31) slot = 0;
    return 1u << slot;
}

static bool dom_mutation_is_script_loading_attribute(DomNode* target, const char* name) {
    if (!target || !dom_element_is_html_tag(target->as_element(), MARKUP_NAME_SCRIPT)) return false;
    const char* attributes[] = {"src", "type", "async", "defer", "nomodule", "charset",
                                "crossorigin", "integrity", "referrerpolicy", "fetchpriority", "nonce"};
    for (const char* attribute : attributes) if (str_ieq_cstr(name, attribute)) return true;
    return false;
}

static DomJsMutationAttribute dom_mutation_attribute_from_name(DomDocument* doc,
    DomNode* target, const char* name, StrView old_value) {
    if (name && str_icmp_cstr(name, "class") == 0) {
        DomElement* element = target ? target->as_element() : nullptr;
        // only the element's own shadow tree or source scope can introduce
        // shadow selector dependencies for this class write.
        bool document_scope = element && (!doc->js.has_shadow_roots ||
            (!element->shadow_root_element() && !dom_shadow_root(element)));
        if (document_scope && old_value.length != SIZE_MAX &&
            !radiant_css_document_relational_attribute_match_changes(doc, name, old_value,
                element->get_attribute_view(name))) return DOM_JS_MUTATION_ATTRIBUTE_LOCAL;
        return DOM_JS_MUTATION_ATTRIBUTE_CLASS;
    }
    if (doc->js.has_shadow_roots && name &&
        (str_ieq_cstr(name, "slot") || (str_ieq_cstr(name, "name") && target &&
            dom_element_is_html_tag(target->as_element(), MARKUP_NAME_SLOT)))) {
        return DOM_JS_MUTATION_ATTRIBUTE_SLOT_DISTRIBUTION;
    }
    const bool image_attribute = name && target &&
        dom_element_is_html_tag(target->as_element(), MARKUP_NAME_IMG) &&
        (str_ieq_cstr(name, "width") || str_ieq_cstr(name, "height") ||
         str_ieq_cstr(name, "src") || str_ieq_cstr(name, "srcset") || str_ieq_cstr(name, "sizes"));
    // image source and dimension edits still invalidate local layout.
    // only selectors that read the attribute can change a relational match.
    if (name && (strncmp(name, "data-", 5) == 0 || strncmp(name, "aria-", 5) == 0 ||
        str_ieq_cstr(name, "style") || image_attribute ||
        (dom_mutation_is_script_loading_attribute(target, name) && !dom_shadow_root(target)))) {
        DomElement* element = target ? target->as_element() : nullptr;
        StrView new_value = element ? element->get_attribute_view(name) : StrView{};
        // an unrelated shadow sheet does not invalidate the document's value comparison.
        if (doc->js.has_shadow_roots && element &&
            radiant_css_shadow_attribute_selector_changes(doc, name, old_value, new_value))
            return DOM_JS_MUTATION_ATTRIBUTE_SHADOW_SELECTOR;
        // a value change needs a broad cascade only if a relational predicate can change truth value.
        bool can_compare = element && old_value.length != SIZE_MAX && doc->stylesheet_count > 0;
        bool changes_match = can_compare
            ? radiant_css_document_relational_attribute_match_changes(doc, name, old_value, new_value)
            : dom_engine_attribute_has_relational_css_dependency(doc, name);
        if (!changes_match) return DOM_JS_MUTATION_ATTRIBUTE_LOCAL;
    }
    return DOM_JS_MUTATION_ATTRIBUTE_UNKNOWN;
}

static bool dom_mutation_attribute_affects_direction(const char* name) {
    // unknown names stay conservative; CSS visibility does not filter first-strong text.
    return !name || str_ieq_cstr(name, "dir") || str_ieq_cstr(name, "value") ||
        str_ieq_cstr(name, "type") || str_ieq_cstr(name, "slot") ||
        str_ieq_cstr(name, "name") || str_istarts_with_cstr(name, "xmlns");
}

static bool dom_mutation_content_affects_direction(DomNode* parent) {
    // slot distribution can affect a different tree; retain its conservative closure.
    if (dom_shadow_root(parent)) return true;
    for (DomElement* ancestor = parent ? parent->as_element() : nullptr;
         ancestor; ancestor = dom_parent_element(ancestor)) {
        if (ancestor->shadow_root_element()) return true;
        CssEnum direction = dom_html_direction_state(ancestor);
        if (direction == CSS_VALUE_LTR || direction == CSS_VALUE_RTL) return false;
        if (direction == CSS_VALUE_AUTO || dom_element_is_html_tag(ancestor, MARKUP_NAME_BDI))
            return true;
    }
    return false;
}

static void dom_record_mutation_detail(DomDocument* doc, DomJsMutationKind kind,
                                        DomNode* target, DomNode* parent, uint32_t sequence,
                                        const char* attribute_name, CssPropertyCode presentation_property,
                                        StrView old_value) {
    parent = dom_source_inclusive_ancestor(parent);
    if (!doc) return;
    // Atomic replacements may publish only their child records before the
    // final notification. The sheets belong to each recorded child mutation.
    radiant_dom_record_inline_stylesheet_mutation(doc, kind, target, parent);

    if (sequence == 0) {
        sequence = doc->js.mutation_sequence + 1;
    }
    // the reconciler may skip layout only for reflow requests this batch made
    if (doc->js.mutation_record_count == 0 && doc->js.mutation_record_overflow == 0) {
        doc->js.reflow_pending_before_batch = doc->state && doc->state->needs_reflow;
        doc->js.dirty_before_batch = doc->state && doc->state->is_dirty;
        doc->js.full_repaint_requests_before_batch = doc->state ? doc->state->full_repaint_requests : 0;
    }
    doc->js.mutation_kind_mask |= dom_mutation_bit(kind);

    if (dom_js_mutation_records_reserve(doc, doc->js.mutation_record_count + 1)) {
        DomNodeRef target_ref = dom_node_ref(target);
        DomNodeRef parent_ref = dom_node_ref(parent);
        if (target && !dom_node_pin(doc, target_ref, DOM_NODE_PIN_RECONCILE)) return;
        if (parent && !dom_node_pin(doc, parent_ref, DOM_NODE_PIN_RECONCILE)) {
            if (target) dom_node_unpin(doc, target_ref, DOM_NODE_PIN_RECONCILE);
            return;
        }
        DomJsMutationRecord* record =
            &doc->js.mutation_records[doc->js.mutation_record_count++];
        record->sequence = sequence;
        record->kind = kind;
        record->target = target;
        record->parent = parent;
        record->target_id = target_ref.expected_id;
        record->parent_id = parent_ref.expected_id;
        record->attribute = kind == DOM_JS_MUTATION_ATTRIBUTE
            ? dom_mutation_attribute_from_name(doc, target, attribute_name, old_value)
            : DOM_JS_MUTATION_ATTRIBUTE_UNKNOWN;
        // first-strong text changes direction only inside an automatic-direction context.
        record->direction_sensitive = kind == DOM_JS_MUTATION_ATTRIBUTE
            ? dom_mutation_attribute_affects_direction(attribute_name)
            : (kind == DOM_JS_MUTATION_CHILD_INSERT || kind == DOM_JS_MUTATION_CHILD_REMOVE ||
               kind == DOM_JS_MUTATION_TEXT || kind == DOM_JS_MUTATION_CONTROL_VALUE) &&
                dom_mutation_content_affects_direction(
                    kind == DOM_JS_MUTATION_CONTROL_VALUE ? target : parent);
        record->presentation_property = presentation_property;
        // preserve paint-property identity without narrowing the attribute's observer/epoch effects.
        if (kind == DOM_JS_MUTATION_ATTRIBUTE && attribute_name &&
            !strcmp(attribute_name, "stroke-dashoffset") && target &&
            target->is_element() && dom_element_is_svg(target->as_element()))
            record->presentation_property = CSS_PROPERTY_STROKE_DASHOFFSET;
        record->was_connected =
            dom_shadow_including_contains(doc->root, target) ||
            dom_shadow_including_contains(doc->root, parent);
    } else {
        doc->js.mutation_record_overflow++;
    }

    if (target) {
        dom_invalidate_layout_subtree(target);
    }
    if (parent) {
        dom_mark_dirty_ancestors(parent);
    }
}

void radiant_dom_record_mutation_detail(DomDocument* doc, DomJsMutationKind kind,
                                        DomNode* target, DomNode* parent, uint32_t sequence,
                                        const char* attribute_name, CssPropertyCode presentation_property) {
    // moves can publish a detail for the old parent and a final notification
    // for the new parent. Both source paths must invalidate their layer stamps.
    if (doc && doc->services.scene3d_registry && parent &&
        (kind == DOM_JS_MUTATION_CHILD_INSERT || kind == DOM_JS_MUTATION_CHILD_REMOVE))
        dom_layer_note_mutation(dom_source_inclusive_ancestor(parent));
    dom_record_mutation_detail(doc, kind, target, parent, sequence,
        attribute_name, presentation_property, {nullptr, SIZE_MAX});
}

void radiant_dom_note_inner_paint_write(DomElement* element, const char* attribute, bool changed) {
    auto* doc = element->doc.get();
    const uint32_t previous_epoch = doc->mutation_epoch;
    doc->advance_mutation_epoch();
    // equal text can replace typed markup, so stamp tracked scene sources even on an equal write.
    const auto* operations = doc->services.scene3d_registry ? lambda_provider_load(&scene_mutation_ops) : nullptr;
    if (changed || operations)
        dom_layer_note_mutation(element);
    if (operations && operations->source_epoch)
        operations->source_epoch(doc, previous_epoch, DOM_JS_MUTATION_ATTRIBUTE, element, attribute, true);
}

void radiant_dom_note_metadata_write(DomElement* element, const char* attribute) {
    auto* doc = element->doc.get();
    const uint32_t previous_epoch = doc->mutation_epoch;
    doc->advance_mutation_epoch();
    if (!doc->services.scene3d_registry)
        return;
    // Metadata outside a scene cannot change its source fingerprints.
    for (DomNode* node = element; node; node = dom_shadow_including_parent(node))
        if (node->is_element() && !strcmp(node->as_element()->local_name(), "scene"))
            return;
    const auto* operations = lambda_provider_load(&scene_mutation_ops);
    if (operations && operations->source_epoch)
        operations->source_epoch(doc, previous_epoch, DOM_JS_MUTATION_ATTRIBUTE, element, attribute, true);
}

void radiant_dom_mutation_begin(DomDocument* doc, DomJsMutationKind kind,
                                DomNode* target, DomNode* parent, const char* attribute_name,
                                CssPropertyCode presentation_property, const char* old_value,
                                size_t old_value_length) {
    if (!doc) return;
    parent = dom_source_inclusive_ancestor(parent);
    doc->js.mutation_count++;
    doc->js.mutation_sequence++;
    const uint32_t previous_epoch = doc->mutation_epoch;
    doc->advance_mutation_epoch();
    bool inherited_change = presentation_property == CSS_PROPERTY_UNKNOWN ||
        css_property_runtime_inherited(presentation_property);
    if (inherited_change) doc->style_content_epoch++;
    dom_layer_note_mutation(target, !inherited_change);
    if (parent && (!target || parent != target->parent)) dom_layer_note_mutation(parent);
    if (doc->services.scene3d_registry) {
        const auto* operations = lambda_provider_load(&scene_mutation_ops);
        if (operations && operations->source_epoch) {
            const bool stamped = target && inherited_change &&
                ((parent && (kind == DOM_JS_MUTATION_CHILD_INSERT || kind == DOM_JS_MUTATION_CHILD_REMOVE ||
                             kind == DOM_JS_MUTATION_TEXT)) || kind == DOM_JS_MUTATION_ATTRIBUTE);
            operations->source_epoch(doc, previous_epoch, kind, target, attribute_name, stamped);
        }
        if (operations && kind == DOM_JS_MUTATION_ATTRIBUTE && attribute_name &&
            (!strcmp(attribute_name, "pitch") || !strcmp(attribute_name, "gain")))
            operations->parameter_changed(target);
    }
    bool has_pending_structural_record = false;
    if (doc->js.mutation_record_count > 0) {
        DomJsMutationRecord* last = &doc->js.mutation_records[doc->js.mutation_record_count - 1];
        bool legacy_flush = kind == DOM_JS_MUTATION_UNKNOWN && !target && !parent;
        bool same_detail = last->kind == kind && last->target == target && last->parent == parent;
        // Pre-remove and post-insert may have published this structural record already.
        has_pending_structural_record = last->sequence == doc->js.mutation_sequence &&
            (legacy_flush || same_detail);
    }
    if (!has_pending_structural_record) {
        StrView old = {old_value, old_value && old_value_length == SIZE_MAX
            ? strlen(old_value) : old_value_length};
        dom_record_mutation_detail(doc, kind, target, parent, doc->js.mutation_sequence,
                                           attribute_name, presentation_property, old);
    }
}

void radiant_dom_mutation_begin(DomDocument* doc, DomJsMutationKind kind,
                                DomNode* target, DomNode* parent, const char* attribute_name,
                                CssPropertyCode presentation_property) {
    radiant_dom_mutation_begin(doc, kind, target, parent, attribute_name, presentation_property, nullptr);
}

void radiant_dom_mutation_finish(DomDocument* doc, DomJsMutationKind kind) {
    DocState* state = doc ? doc->state : nullptr;
    if (!state) return;
    view_state_prune_orphans(state);
    // publish blur before reflow validates the formerly focused area.
    View* focused = focus_get(state);
    if (focused && !radiant_event_host_focusable(focused, true) &&
        !radiant_event_host_change_focus(doc, nullptr)) {
        focus_clear(state);
    }
    // Paint-only mutations still need a style turn in a transient CLI document.
    if (kind != DOM_JS_MUTATION_STYLE_REPAINT ||
        (doc->js.host_ui_context && !doc->js.host_driven_loop)) {
        doc_state_request_reflow(state);
    }
}

void radiant_dom_notify_native(DomDocument* doc, DomJsMutationKind kind,
                               DomNode* target, DomNode* parent,
                               const char* attribute_name, const char* old_value,
                               size_t old_value_length) {
    if (!doc) doc = dom_node_ancestor_document(target);
    if (!doc) doc = dom_node_ancestor_document(parent);
    if (!doc || dom_edit_transaction_defer_mutation(doc, kind, target, parent,
                                                     attribute_name, old_value, old_value_length)) return;
    radiant_dom_mutation_begin(doc, kind, target, parent, attribute_name,
                               CSS_PROPERTY_UNKNOWN, old_value, old_value_length);
    radiant_dom_mutation_finish(doc, kind);
}

