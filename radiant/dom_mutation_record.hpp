#pragma once

#include "lambda/input/css/dom_element.hpp"

// Scene3D supplies an optional observer without making DOM mutation depend on its renderer.
struct RadiantSceneMutationOps {
    void (*parameter_changed)(DomNode* target);
    void (*source_epoch)(DomDocument* document, uint32_t previous_epoch, DomJsMutationKind kind,
                         DomNode* target, const char* attribute, bool covered);
};
bool radiant_dom_scene_mutation_register(const RadiantSceneMutationOps* operations);

// Record native invalidation and retain the affected nodes for reconciliation.
void radiant_dom_record_mutation_detail(DomDocument* document, DomJsMutationKind kind,
                                        DomNode* target, DomNode* parent, uint32_t sequence,
                                        const char* attribute_name, CssPropertyCode presentation_property);
void radiant_dom_record_inline_stylesheet_mutation(DomDocument* document, DomJsMutationKind kind,
                                                   DomNode* target, DomNode* parent);
void radiant_dom_record_inline_stylesheet_owner(DomDocument* document, DomElement* style);
// Paint-only writes publish their source stamp without scheduling layout reconciliation.
void radiant_dom_note_inner_paint_write(DomElement* element, const char* attribute, bool changed);
void radiant_dom_note_metadata_write(DomElement* element, const char* attribute);
// The caller handles transaction deferral, then surrounds observer delivery with these calls.
void radiant_dom_mutation_begin(DomDocument* document, DomJsMutationKind kind,
                                DomNode* target, DomNode* parent, const char* attribute_name,
                                CssPropertyCode presentation_property);
void radiant_dom_mutation_begin(DomDocument* document, DomJsMutationKind kind,
                                DomNode* target, DomNode* parent, const char* attribute_name,
                                CssPropertyCode presentation_property, const char* old_value,
                                size_t old_value_length = SIZE_MAX);
void radiant_dom_mutation_finish(DomDocument* document, DomJsMutationKind kind);
void radiant_dom_notify_native(DomDocument* document, DomJsMutationKind kind,
                               DomNode* target, DomNode* parent,
                               const char* attribute_name, const char* old_value,
                               size_t old_value_length = SIZE_MAX);
extern "C" bool dom_edit_transaction_defer_mutation(DomDocument* document, DomJsMutationKind kind,
                                                    DomNode* target, DomNode* parent,
                                                    const char* attribute_name, const char* old_value,
                                                    size_t old_value_length = SIZE_MAX);

