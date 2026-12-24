#pragma once

#include "radiant/event_host.hpp"

// native tests install a complete controller without starting the scripting host.
static inline RadiantEventHostOps test_event_host(
    decltype(RadiantEventHostOps::dispatch) dispatch,
    decltype(RadiantEventHostOps::focusable) focusable,
    decltype(RadiantEventHostOps::change_focus) change_focus) {
    auto sync_pseudo_state = [](DomNode*, uint32_t, bool) {};
    auto sync_focus_style = [](DomNode*, uint32_t) {};
    auto composition = [](UiContext*, RdtEvent*) { return true; };
    auto focused_caret_rect = [](UiContext*, float*, float*, float*, float*) { return true; };
    auto initialize_behavior = [](DomDocument*, BehaviorInitPhaseTiming*) {};
    auto autofocus = [](UiContext*, DomDocument*) {};
    auto window_event = [](UiContext*, DomDocument*, const char*) {};
    auto body_load = [](UiContext*, DomDocument*) {};
    auto content_visibility = [](UiContext*, DomElement*, bool) { return true; };
    auto css_event = [](UiContext*, DomElement*, const char*, const char*, const char*, double) {};
    auto svg_time_event = [](UiContext*, DomElement*, const char*, double, double) {};
    auto scene_animation = [](UiContext*, DomElement*, const char*, uint64_t, const AnimationTimelineEvent&, uint64_t, uint64_t) {};
    auto scene_state = [](UiContext*, DomElement*, const char*, const char*, const char*, double) { return true; };
    auto allow_frame_reflow = []() { return true; };
    auto frame_tick = [](DomDocument*, double) { return true; };
    auto pending_frames = [](DomDocument*) { return true; };
    auto focus_element = [](DomDocument*, DomNode*) { return true; };
    auto collect_dom = [](UiContext*, DomDocument*) { return true; };
    auto editing_animation_active = [](DocState*) { return true; };
    auto editing_animation_tick = [](UiContext*, double) { return true; };
    auto input_capabilities = [](UiContext*, const CssInputCapabilities*) { return true; };
    return {
        dispatch, focusable, sync_pseudo_state, sync_focus_style, composition,
        focused_caret_rect, initialize_behavior, autofocus, window_event, body_load,
        content_visibility, css_event, svg_time_event, scene_animation, scene_state,
        allow_frame_reflow, frame_tick, pending_frames, focus_element, collect_dom,
        editing_animation_active, editing_animation_tick, input_capabilities, change_focus
    };
}
