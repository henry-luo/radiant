#pragma once

#include <stddef.h>

struct DomDocument;
struct DomElement;
struct UiContext;

// A script host owns execution and observer state around native layout.
struct RadiantLayoutHostOps {
    bool (*suspend_watchdog)();
    void (*resume_watchdog)();
    void (*post_layout)();
    void* (*capture_iframe_context)(DomDocument* parent);
    void (*restore_iframe_context)(UiContext* ui, DomDocument* parent, void* context);
    bool (*defer_iframe_load)();
    void (*iframe_load_complete)(DomDocument* parent, DomElement* frame);
    float (*geometry_fallback_dimension)(DomElement* element, bool width_axis);
    bool (*stack_has_space)(size_t bytes) = nullptr;
};

bool radiant_layout_host_register(const RadiantLayoutHostOps* operations);
bool radiant_layout_suspend_watchdog();
void radiant_layout_resume_watchdog();
void radiant_layout_post_observers();
void* radiant_layout_capture_iframe_context(DomDocument* parent);
void radiant_layout_restore_iframe_context(UiContext* ui, DomDocument* parent, void* context);
bool radiant_layout_defer_iframe_load();
void radiant_layout_iframe_load_complete(DomDocument* parent, DomElement* frame);
bool radiant_layout_can_load_embedded_document(size_t layout_size, int load_depth);

// rebuild retained views after a broad host recascade.
void layout_rebuild_document(UiContext* ui, DomDocument* doc);
float radiant_layout_geometry_fallback_dimension(DomElement* element, bool width_axis);
