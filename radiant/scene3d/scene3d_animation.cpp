#include "scene3d_animation.hpp"
#include "scene3d_animation_internal.hpp"
#include "lambda/core/mark_reader.hpp"
#include "lambda/input/css/dom_element.hpp"
#include "lambda/input/css/dom_lifecycle.hpp"
#include "lib/hash.h"
#include "lib/log.h"
#include "lib/mem.h"
#include "lib/mem_factory.h"
#include "lib/mem_grow.hpp"
#include "lib/scene3d_animation.h"
#include "lib/scene3d_drawable.h"
#include "lib/scene3d_material.h"
#include "lib/str.h"
#include "../event.hpp"
#include "../event_host.hpp"
#include "scene3d.hpp"
#include "scene3d_source.hpp"
#include "scene3d_physics.hpp"

struct Scene3dAnimationNumbers {
    Scene3dAnimationNumbers* next;
    const double* values;
    uint64_t hash;
    unsigned count;
};
// a <motion-controller> (Lambda_Pkg_Motion.md §9.2): the template owns the
// requested state and cue, the host owns playback time, fades and `next`
// transitions (S12.1.5v2)
struct Scene3dMotionState {
    char name[64];
    Scene3dAnimationClip* clip;
    AnimationLoopMode loop;
    int next;   // state index, or -1
    float fade; // into this state; negative uses the controller's
    float time_scale;
};
struct Scene3dMotionController {
    Scene3dMotionController* next;
    DomNodeRef node;
    char id[128];
    Scene3dMotionState* states;
    unsigned count;
    float fade, cue;
    int requested, playing;
};
static constexpr unsigned SCENE_MOTION_STATE_LIMIT = 64;
static const char* scene3d_animation_commands_apply(void* owner, const void* payload);
Scene3dAnimationClip* scene3d_animation_clip(Scene3dAnimationState* state, const char* name) {
    if (state && name) {
        for (auto* clip = state->clips; clip; clip = clip->next) {
            if (!strcmp(clip->name, name)) {
                return clip;
            }
        }
    }
    return nullptr;
}
static bool scene3d_animation_connected(Scene3dAnimationState* state, DomNodeRef& ref) {
    // retain the validated lifetime stamp so a live track skips later ownership walks.
    DomNode* node = dom_node_ref_refresh(state->document, ref);
    bool in_root = false;
    for (unsigned depth = 0; node && depth < 128; node = node->parent, depth++) {
        if (node == state->root.address)
            in_root = true;
        if (node == state->document->root)
            return in_root;
    }
    return false;
}
static Scene3dAnimationBinding* scene3d_animation_binding(Scene3dAnimationState* state, uint64_t identity) {
    return identity && identity <= state->binding_count ? state->bindings_by_identity[identity - 1] : nullptr;
}

static unsigned scene3d_animation_bucket(DomNodeRef node) {
    return node.expected_id % SCENE_ANIMATION_TARGET_BUCKETS;
}

static void scene3d_animation_index_target(Scene3dAnimationState* state, Scene3dAnimationBinding* binding) {
    unsigned& head = state->target_bindings[scene3d_animation_bucket(binding->node)];
    binding->next_target = head;
    head = (unsigned)binding->identity;
}
static bool scene3d_animation_initial(DomElement* node, const char* property, AnimationValue* value, Pool* pool,
                                      bool allocate_wide = false);
static bool scene3d_animation_read(void* owner, uint64_t identity, AnimationValue* value) {
    auto* state = (Scene3dAnimationState*)owner;
    auto* binding = scene3d_animation_binding(state, identity);
    if (!binding || !scene3d_animation_connected(state, binding->node))
        return false;
    // reactivation captures the current authored base; inactive overlays never hide later DOM edits.
    return scene3d_animation_initial(binding->node.address->as_element(), binding->property, value, state->pool);
}
static bool scene3d_animation_write(void* owner, uint64_t identity, const AnimationValue* value) {
    auto* state = (Scene3dAnimationState*)owner;
    auto* binding = scene3d_animation_binding(state, identity);
    if (!binding || !scene3d_animation_connected(state, binding->node))
        return false;
    double* storage = binding->value.extended;
    if (value->count > ANIMATION_VALUE_COMPONENTS && (!storage || !value->extended ||
        binding->value.count != value->count)) return false;
    binding->value = *value;
    binding->value.extended = storage;
    if (value->count > ANIMATION_VALUE_COMPONENTS)
        memcpy(storage, value->extended, value->count * sizeof(double));
    state->generation++;
    if (!state->quiet && state->document->state)
        doc_state_request_repaint(state->document->state);
    return true;
}
static Scene3dAnimationBinding* scene3d_animation_property(Scene3dAnimationState* state, DomNodeRef node,
                                                           const char* property) {
    if (!state || !node.address)
        return nullptr;
    // pose sampling often queries static nodes. An empty target bucket needs
    // no binding walk, and a collision still checks the complete node identity.
    unsigned identity = state->target_bindings[scene3d_animation_bucket(node)];
    while (identity) {
        auto* binding = scene3d_animation_binding(state, identity);
        if (binding->node.address == node.address && binding->node.expected_id == node.expected_id &&
            (!property || !strcmp(binding->property, property)))
            return binding;
        identity = binding->next_target;
    }
    return nullptr;
}
bool scene3d_animation_targets(Scene3dAnimationState* state, DomNodeRef node) {
    return scene3d_animation_property(state, node, nullptr) != nullptr;
}
bool scene3d_animation_bound(Scene3dAnimationState* state, DomElement* node, const char* property) {
    return scene3d_animation_property(state, dom_node_ref(node), property) != nullptr;
}
bool scene3d_animation_value(Scene3dAnimationState* state, DomElement* node, const char* property,
                             AnimationValue* value) {
    auto* binding = scene3d_animation_property(state, dom_node_ref(node), property);
    if (!binding || !value || !animation_mixer_property_active(state->mixer, binding->identity))
        return false;
    *value = binding->value;
    return true;
}
static DomElement* scene3d_animation_find(DomElement* node, const char* name, unsigned depth = 0) {
    if (depth > 64)
        return nullptr;
    const char* id = scene3d_text(node, "id");
    if (id && !strcmp(id, name))
        return node;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            DomElement* found = scene3d_animation_find(child->as_element(), name, depth + 1);
            if (found)
                return found;
        }
    return nullptr;
}
static bool scene3d_animation_initial(DomElement* node, const char* property, AnimationValue* value, Pool* pool,
                                      bool allocate_wide) {
    const char* tag = node->local_name();
    unsigned capacity = value->count;
    value->count = 1;
    value->type = ANIMATION_NUMBER;
    if (!strcmp(property, "morph-weights") && !strcmp(tag, "mesh")) {
        float* values;
        unsigned count;
        if (!scene3d_numbers(node, property, pool, &values, &count, ANIMATION_VALUE_COMPONENT_LIMIT) || !count)
            return false;
        if (count > ANIMATION_VALUE_COMPONENTS && allocate_wide && !value->extended) {
            value->extended = (double*)pool_alloc(pool, count * sizeof(double));
            capacity = count;
        }
        if (count > ANIMATION_VALUE_COMPONENTS && (!value->extended || count > capacity)) {
            pool_free(pool, values);
            return false;
        }
        value->type = ANIMATION_VECTOR;
        value->count = count;
        for (unsigned i = 0; i < count; i++)
            animation_value_data(value)[i] = values[i];
        pool_free(pool, values);
        return true;
    }
    if (scene3d_drawable_kind(tag) == SCENE_SPRITE && (!strcmp(property, "size") || !strcmp(property, "center"))) {
        bool center = !strcmp(property, "center"), present;
        float numbers[2] = {center ? .5f : 1.f, center ? .5f : 1.f};
        if (!scene3d_components(node, property, numbers, 2, &present))
            return false;
        value->type = ANIMATION_VECTOR;
        value->count = 2;
        for (unsigned c = 0; c < 2; c++)
            value->numbers[c] = numbers[c];
        return true;
    }
    if (!strcmp(property, "position") || !strcmp(property, "scale")) {
        Scene3dVec vector;
        if (!scene3d_vector(node, property, !strcmp(property, "scale") ? Scene3dVec{1, 1, 1} : Scene3dVec{}, &vector))
            return false;
        value->type = ANIMATION_VECTOR;
        value->count = 3;
        value->numbers[0] = vector.x;
        value->numbers[1] = vector.y;
        value->numbers[2] = vector.z;
        return true;
    }
    if (!strcmp(property, "quaternion")) {
        float quaternion[4];
        bool authored;
        if (!scene3d_components(node, "quaternion", quaternion, 4, &authored))
            return false;
        if (authored) {
            value->type = ANIMATION_QUATERNION;
            value->count = 4;
            for (unsigned i = 0; i < 4; i++)
                value->numbers[i] = quaternion[i];
            return animation_quaternion_normalize(value->numbers);
        }
        Scene3dVec rotation;
        if (!scene3d_vector(node, "rotation", {}, &rotation))
            return false;
        double cx = cos(rotation.x * .5), sx = sin(rotation.x * .5), cy = cos(rotation.y * .5),
               sy = sin(rotation.y * .5), cz = cos(rotation.z * .5), sz = sin(rotation.z * .5);
        value->type = ANIMATION_QUATERNION;
        value->count = 4;
        value->numbers[0] = sx * cy * cz + cx * sy * sz;
        value->numbers[1] = cx * sy * cz - sx * cy * sz;
        value->numbers[2] = cx * cy * sz + sx * sy * cz;
        value->numbers[3] = cx * cy * cz - sx * sy * sz;
        return animation_quaternion_normalize(value->numbers);
    }
    if (!strcmp(property, "visible")) {
        bool visible;
        if (!scene3d_flag(node, "visible", true, &visible))
            return false;
        value->type = ANIMATION_BOOLEAN;
        value->numbers[0] = visible;
        return true;
    }
    if (!strcmp(property, "name")) {
        const char* name = scene3d_text(node, "name");
        if (!name)
            name = "";
        if (strlen(name) >= sizeof(value->text))
            return false;
        str_copy(value->text, sizeof(value->text), name, strlen(name));
        value->type = ANIMATION_STRING;
        return true;
    }
    // SH2/SH5: a shader material's or simulation's numeric uniform, animated like any other value
    if ((!strcmp(tag, "material") || !strcmp(tag, "simulation") || !strcmp(tag, "effect")) &&
        !strncmp(property, "uniforms.", 9)) {
        float numbers[ANIMATION_VALUE_COMPONENTS];
        unsigned count;
        bool color;
        if (!scene3d_uniform_numbers(node, property + 9, numbers, ANIMATION_VALUE_COMPONENTS, &count, &color))
            return false;
        value->type = color ? ANIMATION_COLOR : count == 1 ? ANIMATION_NUMBER : ANIMATION_VECTOR;
        value->count = count;
        for (unsigned i = 0; i < count; i++)
            value->numbers[i] = numbers[i];
        return true;
    }
    const char* material_type = scene3d_text(node, "type");
    if (!strcmp(tag, "material"))
        for (const auto& field : scene3d_physical_colors)
            if (!strcmp(property, field.attribute)) {
                if (!material_type || strcmp(material_type, "physical"))
                    return false;
                float color[4];
                if (!scene3d_color(node, property, field.fallback, color))
                    return false;
                value->type = ANIMATION_COLOR;
                value->count = 3;
                for (unsigned i = 0; i < 3; i++)
                    value->numbers[i] = color[i];
                return true;
            }
    if (!strcmp(tag, "material") && !strcmp(property, "fresnel-rim")) {
        float components[3] = {};
        bool present;
        if (!material_type || strcmp(material_type, "physical") ||
            !scene3d_components(node, property, components, 3, &present)) return false;
        value->type = ANIMATION_VECTOR;
        value->count = 3;
        for (unsigned i = 0; i < 3; i++) value->numbers[i] = components[i];
        return true;
    }
    bool emissive = !strcmp(tag, "material") && !strcmp(property, "emissive");
    bool background = !strcmp(tag, "scene") && !strcmp(property, "background");
    bool fog_color = !strcmp(tag, "fog") && !strcmp(property, "color");
    if (emissive || background || fog_color ||
        (!strcmp(property, "color") && (!strcmp(tag, "material") || !strcmp(tag, "light")))) {
        float color[4];
        const char* fallback = background ? "transparent" : fog_color ? "#d5dedb" : emissive ? "#000000" : "#ffffff";
        if (!scene3d_color(node, property, fallback, color))
            return false;
        value->type = ANIMATION_COLOR;
        value->count = 3;
        for (unsigned i = 0; i < 3; i++)
            value->numbers[i] = color[i];
        return true;
    }
    if (!strcmp(tag, "material"))
        for (const auto& field : scene3d_outdoor_specs)
            if (!strcmp(property, field.attribute)) {
                if (!material_type || !strcmp(material_type, "shader") ||
                    (field.standard && strcmp(material_type, "standard") && strcmp(material_type, "physical")))
                    return false;
                float number;
                if (!scene3d_number(node, property, field.fallback, &number))
                    return false;
                value->numbers[0] = number;
                return true;
            }
    if (!strcmp(tag, "material") && !strcmp(property, "foliage-color")) {
        if (!material_type || (strcmp(material_type, "standard") && strcmp(material_type, "physical")))
            return false;
        float color[4];
        if (!scene3d_color(node, property, "#ffffff", color))
            return false;
        value->type = ANIMATION_COLOR;
        value->count = 3;
        for (unsigned i = 0; i < 3; i++)
            value->numbers[i] = color[i];
        return true;
    }
    if (!strcmp(tag, "material"))
        for (const auto& field : scene3d_physical_specs)
            if (!strcmp(property, field.attribute)) {
                float number;
                if (!material_type || strcmp(material_type, "physical") ||
                    !scene3d_number(node, property, field.fallback, &number))
                    return false;
                value->numbers[0] = number;
                return true;
            }
    struct NumericProperty {
        const char* tag;
        const char* name;
        float fallback;
        bool standard = false;
    };
    static const NumericProperty numeric[] = {{"points", "size", 1},
                                              {"line", "width", 1},
                                              {"line-segments", "width", 1},
                                              {"material", "opacity", 1},
                                              {"material", "metalness", 0, true},
                                              {"material", "roughness", 1, true},
                                              {"light", "intensity", 1},
                                              {"light", "shadow-softness", 1.5f},
                                              {"scene", "environment-intensity", 1},
                                              {"effect", "strength", 1},
                                              {"effect", "threshold", 1},
                                              {"effect", "radius", 2},
                                              {"camera", "fov", 50},
                                              {"camera", "view_height", 4},
                                              {"camera", "near", .1f},
                                              {"camera", "far", 1000},
                                              {"camera", "aspect", 0}};
    for (const auto& field : numeric)
        if (!strcmp(tag, field.tag) && !strcmp(property, field.name)) {
            // PBR-only tracks obey the same material contract as authored factors.
            const char* type = scene3d_text(node, "type");
            if (field.standard && (!type || (strcmp(type, "standard") && strcmp(type, "physical"))))
                return false;
            if (!strcmp(tag, "effect") && (!type || strcmp(type, "bloom")))
                return false;
            float fallback = field.fallback;
            const char* profile = !strcmp(tag, "effect") ? scene3d_text(node, "profile") : nullptr;
            if (profile && !strcmp(profile, "unreal"))
                fallback = !strcmp(property, "strength") ? .32f : !strcmp(property, "threshold") ? .82f : .55f;
            float number;
            if (!scene3d_number(node, property, fallback, &number))
                return false;
            value->numbers[0] = number;
            return true;
        }
    return false;
}
static Scene3dAnimationBinding* scene3d_animation_resolve(Scene3dAnimationState* state, DomElement* root,
                                                          const char* path) {
    if (!path || strlen(path) >= 192)
        return nullptr;
    const char* dot = strchr(path, '.');
    if (!dot || dot == path || !dot[1])
        return nullptr;
    char name[128];
    size_t length = dot - path;
    if (length >= sizeof(name))
        return nullptr;
    str_copy(name, sizeof(name), path, length);
    DomElement* node = scene3d_animation_find(root, name);
    const char* property = dot + 1;
    if (node && !strncmp(property, "material.", 9)) {
        DomElement* material = nullptr;
        const char* reference = scene3d_text(node, "material");
        if (reference)
            material = scene3d_animation_find(root, reference);
        else
            for (DomNode* child = node->first_child; child; child = child->next_sibling)
                if (child->is_element() && !strcmp(child->as_element()->local_name(), "material")) {
                    material = child->as_element();
                    break;
                }
        node = material;
        property += 9;
    }
    if (!node || strlen(property) >= 32)
        return nullptr;
    DomNodeRef target = dom_node_ref(node);
    if (auto* binding = scene3d_animation_property(state, target, property))
        return binding;
    if (state->binding_count == UINT_MAX) {
        log_error("scene3d animation: binding identity capacity exhausted");
        return nullptr;
    }
    if (!lam::pool_grow_array(state->pool, &state->bindings_by_identity, &state->binding_capacity,
                              (size_t)state->binding_count + 1, (size_t)8))
        return nullptr;
    auto* binding = (Scene3dAnimationBinding*)pool_calloc(state->pool, sizeof(Scene3dAnimationBinding));
    if (!binding)
        return nullptr;
    if (!scene3d_animation_initial(node, property, &binding->value, state->pool, true))
        return nullptr;
    binding->node = target;
    binding->identity = state->binding_count + 1;
    str_copy(binding->property, sizeof(binding->property), property, strlen(property));
    binding->next = state->bindings;
    state->bindings = binding;
    state->bindings_by_identity[state->binding_count++] = binding;
    scene3d_animation_index_target(state, binding);
    return binding;
}
static bool scene3d_animation_numbers(Scene3dAnimationState* state, DomElement* node, const char* name,
                                      const double** values, unsigned* count) {
    float* source = nullptr;
    if (!scene3d_numbers(node, name, state->pool, &source, count, SCENE3D_ANIMATION_STREAM_LIMIT))
        return false;
    if (!*count) {
        *values = nullptr;
        return true;
    }
    // node/bone fanout and common timelines share immutable decoded storage within this source generation.
    uint64_t hash = hash_fnv1a_64_extend(HASH_FNV1A_64_OFFSET_BASIS, source, *count * sizeof(float));
    for (auto* cached = state->numbers; cached; cached = cached->next)
        if (cached->hash == hash && cached->count == *count) {
            bool same = true;
            for (unsigned i = 0; i < *count; i++) {
                float value = (float)cached->values[i];
                if (memcmp(&value, source + i, sizeof(float))) {
                    same = false;
                    break;
                }
            }
            if (same) {
                *values = cached->values;
                pool_free(state->pool, source);
                return true;
            }
        }
    if (*count > SCENE3D_ANIMATION_STREAM_LIMIT - state->number_count) {
        pool_free(state->pool, source);
        state->diagnostic = "animation key data quota exceeded";
        return false;
    }
    auto* result = (double*)pool_alloc(state->pool, *count * sizeof(double));
    if (*count && !result)
        return false;
    auto* cached = (Scene3dAnimationNumbers*)pool_alloc(state->pool, sizeof(Scene3dAnimationNumbers));
    if (!cached)
        return false;
    for (unsigned i = 0; i < *count; i++)
        result[i] = source[i];
    pool_free(state->pool, source);
    *cached = {state->numbers, result, hash, *count};
    state->numbers = cached;
    state->number_count += *count;
    *values = result;
    return true;
}
static bool scene3d_animation_discrete_values(Scene3dAnimationState* state, DomElement* node,
                                              AnimationTrackView* track) {
    if (track->keys > 32768)
        return false;
    Element* backing = dom_element_backing(node);
    ItemReader source = backing ? ElementReader(backing).get_attr("values") : ItemReader();
    const char* text = node->get_attribute("values");
    auto* numbers = (double*)pool_calloc(state->pool, track->keys * sizeof(double));
    auto* strings = (const char**)pool_calloc(state->pool, track->keys * sizeof(char*));
    if (!numbers || !strings)
        return false;
    if (!text && (!source.isArray() || (uint64_t)source.asArray().length() != track->keys))
        return false;
    const char* cursor = text;
    for (unsigned i = 0; i < track->keys; i++) {
        if (text) {
            cursor = str_skip_ascii_space(cursor);
            const char* end = cursor;
            if (track->type == ANIMATION_STRING) {
                while (*end && *end != '|')
                    end++;
            } else {
                while (*end && !strchr(" ,\t\r\n", *end))
                    end++;
            }
            size_t length = end - cursor;
            if (!length || length >= 256 || state->text_bytes + length + 1 > 8 * 1024 * 1024)
                return false;
            state->text_bytes += length + 1;
            if (track->type == ANIMATION_STRING) {
                char* value = (char*)pool_alloc(state->pool, length + 1);
                if (!value)
                    return false;
                memcpy(value, cursor, length);
                value[length] = 0;
                strings[i] = value;
            } else if ((length == 4 && !strncmp(cursor, "true", 4)) || (length == 1 && *cursor == '1'))
                numbers[i] = 1;
            else if (!((length == 5 && !strncmp(cursor, "false", 5)) || (length == 1 && *cursor == '0')))
                return false;
            cursor = end;
            if (*cursor)
                cursor++;
        } else {
            ItemReader value = source.asArray().get(i);
            if (track->type == ANIMATION_BOOLEAN) {
                if (!value.isBool())
                    return false;
                numbers[i] = value.asBool();
            } else {
                if (!value.isString() || value.asString()->len >= 256 ||
                    memchr(value.asString()->chars, 0, value.asString()->len))
                    return false;
                size_t length = value.asString()->len;
                if (state->text_bytes + length + 1 > 8 * 1024 * 1024)
                    return false;
                state->text_bytes += length + 1;
                char* copy = (char*)pool_alloc(state->pool, length + 1);
                if (!copy)
                    return false;
                memcpy(copy, value.asString()->chars, length);
                copy[length] = 0;
                strings[i] = copy;
            }
        }
    }
    if (text && *str_skip_ascii_space(cursor))
        return false;
    if (track->type == ANIMATION_STRING)
        track->strings = strings;
    else
        track->values = numbers;
    return true;
}
static bool scene3d_animation_track(Scene3dAnimationState* state, DomElement* root, DomElement* node,
                                    AnimationChannelView* channel) {
    if (strcmp(node->local_name(), "keyframe-track") || node->first_child)
        return false;
    auto* binding = scene3d_animation_resolve(state, root, scene3d_text(node, "path"));
    if (!binding)
        return false;
    AnimationTrackView& track = channel->track;
    channel->property = binding->identity;
    track.type = binding->value.type;
    track.components = binding->value.count;
    if (!scene3d_flag(node, "root-motion", false, &channel->root_motion) ||
        (channel->root_motion && strcmp(binding->property, "position") && strcmp(binding->property, "quaternion"))) {
        return false;
    }
    binding->root_motion = channel->root_motion;
    float weight;
    const double* reference = nullptr;
    unsigned reference_count = 0;
    if (!scene3d_number(node, "weight", 1, &weight) || weight < 0 || weight > 1 ||
        !scene3d_animation_numbers(state, node, "reference", &reference, &reference_count) ||
        (reference_count && reference_count != track.components)) {
        return false;
    }
    if (weight != 1 || reference_count) {
        auto* blend = (AnimationChannelBlend*)pool_alloc(state->pool, sizeof(AnimationChannelBlend));
        if (!blend) {
            return false;
        }
        *blend = {weight, reference_count ? reference : nullptr};
        channel->blend = blend;
    }
    const char* declared_type = scene3d_text(node, "type");
    const char* types[] = {"number", "vector", "color", "quaternion", "bool", "string"};
    if (declared_type && strcmp(declared_type, types[track.type]))
        return false;
    const char* interpolation = scene3d_text(node, "interpolation");
    track.interpolation = !interpolation || !strcmp(interpolation, "linear") ? ANIMATION_LINEAR
                          : !strcmp(interpolation, "discrete")               ? ANIMATION_DISCRETE
                          : !strcmp(interpolation, "smooth")                 ? ANIMATION_SMOOTH
                          : !strcmp(interpolation, "bezier")                 ? ANIMATION_BEZIER
                          : !strcmp(interpolation, "hermite")                ? ANIMATION_HERMITE
                                                                             : (AnimationInterpolation)99;
    if ((track.type == ANIMATION_BOOLEAN || track.type == ANIMATION_STRING) && !interpolation)
        track.interpolation = ANIMATION_DISCRETE;
    unsigned values = 0, incoming = 0, outgoing = 0;
    if (!scene3d_animation_numbers(state, node, "times", &track.times, &track.keys) || !track.keys)
        return false;
    if (track.type == ANIMATION_BOOLEAN || track.type == ANIMATION_STRING)
        return scene3d_animation_discrete_values(state, node, &track) && animation_track_validate(track);
    if (!scene3d_animation_numbers(state, node, "values", &track.values, &values) ||
        values != track.keys * track.components ||
        !scene3d_animation_numbers(state, node, "in-tangents", &track.in_tangents, &incoming) ||
        !scene3d_animation_numbers(state, node, "out-tangents", &track.out_tangents, &outgoing))
        return false;
    unsigned tangent_values = values * (track.interpolation == ANIMATION_HERMITE ? 1 : 2);
    if ((incoming && incoming != tangent_values) || (outgoing && outgoing != tangent_values))
        return false;
    return animation_track_validate(track);
}
static bool scene3d_motion_enter(Scene3dAnimationState* state, Scene3dMotionController* c, int index, bool fade,
                                 bool announce);
static void scene3d_animation_event(void* owner, uint64_t identity, const char* type, double detail) {
    auto* state = (Scene3dAnimationState*)owner;
    // a finished `once` state hands over to its `next` state
    if (!strcmp(type, "finished"))
        for (auto* c = state->controllers; c; c = c->next) {
            if (c->playing < 0)
                continue;
            const auto& playing = c->states[c->playing];
            if (playing.next >= 0 && playing.clip->action->identity == identity)
                scene3d_motion_enter(state, c, playing.next, true, true);
        }
}
static void scene3d_animation_timeline(void* owner, const AnimationTimelineEvent& event) {
    auto* state = (Scene3dAnimationState*)owner;
    if (state->quiet && !state->replay_events)
        return;
    DomNode* root = dom_node_ref_validate(state->document, state->root);
    if (!root || !root->is_element() || !scene3d_animation_connected(state, state->root))
        return;
    for (auto* clip = state->clips; clip; clip = clip->next)
        if (clip->action->identity == event.action) {
            if (state->replay_events) {
                auto& buffer = *state->replay_events;
                Scene3dAnimationReplayEvent copied = {};
                copied.timing = event;
                str_copy(copied.clip, sizeof(copied.clip), clip->name, strlen(clip->name));
                if (buffer.values.size() >= ANIMATION_EVENT_LIMIT || !buffer.values.append(copied)) {
                    const char* error = "animation cue replay: copied event budget or allocation exceeded";
                    str_copy(buffer.diagnostic, sizeof(buffer.diagnostic), error, strlen(error));
                }
                return;
            }
            Scene3dRuntimeStats clock = {};
            scene3d_runtime_stats(state->runtime, &clock);
            radiant_event_host_scene_animation((UiContext*)state->document->js.host_ui_context, root->as_element(),
                                                   clip->name, state->revision, event, clock.session, clock.generation);
            return;
        }
}
static bool scene3d_animation_parse(Scene3dAnimationState* state, DomElement* root, DomElement* node,
                                    unsigned depth = 0) {
    if (depth > 64)
        return false;
    if (!strcmp(node->local_name(), "motion-controller")) {
        // resolved once every clip is parsed: a hand-written controller may precede its clips
        if (state->pending_count >= SCENE_MOTION_CONTROLLER_LIMIT)
            return false;
        state->pending[state->pending_count++] = dom_node_ref(node);
        return true;
    }
    if (!strcmp(node->local_name(), "animation-clip")) {
        if (!state->pool)
            state->pool =
                mem_pool_create((MemContext*)root->doc->services.mem_ctx, MEM_ROLE_RENDER, "scene3d.animation");
        if (!state->mixer)
            state->mixer = animation_mixer_create(state, {scene3d_animation_read, scene3d_animation_write,
                                                          scene3d_animation_event, scene3d_animation_timeline});
        if (!state->pool || !state->mixer)
            return false;
        const char* name = scene3d_text(node, "id");
        if (!name || !*name || strlen(name) >= 128 || state->clip_count >= 256)
            return false;
        if (scene3d_animation_clip(state, name))
            return false;
        unsigned count = 0, marker_count = 0;
        for (DomNode* child = node->first_child; child; child = child->next_sibling)
            if (child->is_element()) {
                if (!strcmp(child->as_element()->local_name(), "animation-marker")) {
                    marker_count++;
                } else {
                    count++;
                }
            }
        // a clip may animate position, rotation and scale of every bone (1024 tracks)
        if (!count || count > SCENE3D_ANIMATION_TRACK_LIMIT || marker_count > ANIMATION_MARKER_LIMIT)
            return false;
        auto* channels = (AnimationChannelView*)pool_calloc(state->pool, count * sizeof(AnimationChannelView));
        if (!channels)
            return false;
        double inferred = 0;
        unsigned index = 0;
        AnimationMarkerView markers[ANIMATION_MARKER_LIMIT];
        unsigned marker_index = 0;
        for (DomNode* child = node->first_child; child; child = child->next_sibling)
            if (child->is_element()) {
                auto* element = child->as_element();
                if (!strcmp(element->local_name(), "animation-marker")) {
                    float time, weight;
                    if (element->first_child || !scene3d_number(element, "time", -1, &time) ||
                        !scene3d_number(element, "min-weight", .5f, &weight)) {
                        return false;
                    }
                    markers[marker_index++] = {scene3d_text(element, "name"), time, weight};
                    continue;
                }
                auto& channel = channels[index++];
                if (!scene3d_animation_track(state, root, element, &channel))
                    return false;
                inferred = fmax(inferred, channel.track.times[channel.track.keys - 1]);
            }
        float duration;
        bool additive, autoplay;
        if (!scene3d_number(node, "duration", -1, &duration) || !scene3d_flag(node, "additive", false, &additive) ||
            !scene3d_flag(node, "autoplay", false, &autoplay))
            return false;
        auto* action = animation_mixer_action(state->mixer, {++state->clip_count, duration < 0 ? inferred : duration,
                                                             channels, count, additive, markers, marker_count});
        if (!action)
            return false;
        auto* clip = (Scene3dAnimationClip*)pool_calloc(state->pool, sizeof(Scene3dAnimationClip));
        if (!clip)
            return false;
        str_copy(clip->name, sizeof(clip->name), name, strlen(name));
        clip->action = action;
        clip->autoplay = autoplay;
        clip->next = state->clips;
        state->clips = clip;
        if (autoplay) {
            if (!animation_action_play(action))
                return false;
            state->automatic = true;
        }
        return true;
    }
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element() && !scene3d_animation_parse(state, root, child->as_element(), depth + 1))
            return false;
    return true;
}
static uint64_t scene3d_animation_hash_item(ItemReader item, uint64_t hash, unsigned depth = 0) {
    unsigned type = get_type_id(item.item());
    hash = hash_djb2_add_extend(hash, &type, sizeof(type));
    if (item.isString() || item.isSymbol()) {
        const char* chars = item.isString() ? item.asString()->chars : item.asSymbol()->chars;
        size_t length = item.isString() ? item.asString()->len : item.asSymbol()->len;
        return hash_djb2_add_extend(hash, chars, length + 1);
    }
    if (item.isArray() && depth < 4) {
        ArrayReader values = item.asArray();
        int64_t length = values.length();
        hash = hash_djb2_add_extend(hash, &length, sizeof(length));
        for (int64_t i = 0; i < length; i++)
            hash = scene3d_animation_hash_item(values.get(i), hash, depth + 1);
        return hash;
    }
    double number = 0;
    item_try_to_double(item.item(), &number);
    if (item.isBool())
        number = item.asBool();
    return hash_djb2_add_extend(hash, &number, sizeof(number));
}
static uint64_t scene3d_animation_source_hash(DomElement* node, uint64_t hash = 5381, unsigned depth = 0) {
    if (depth > 64)
        return 0;
    static const char* const clip_names[] = {"id",           "duration", "additive",  "autoplay",      "path",
                                             "type",         "times",    "values",    "interpolation", "in-tangents",
                                             "out-tangents", "weight",   "reference", "root-motion"};
    // a controller's requested `state` and `cue` stay out: changing them transitions playback instead of rebuilding it
    static const char* const controller_names[] = {"id", "fade"};
    static const char* const state_names[] = {"name", "clip", "loop", "next", "fade", "time-scale"};
    static const char* const marker_names[] = {"name", "time", "min-weight"};
    const char* local = node->local_name();
    const char* const* names = nullptr;
    size_t count = 0;
    if (!strcmp(local, "animation-clip") || !strcmp(local, "keyframe-track")) {
        names = clip_names;
        count = sizeof(clip_names) / sizeof(*clip_names);
    } else if (!strcmp(local, "motion-controller")) {
        names = controller_names;
        count = sizeof(controller_names) / sizeof(*controller_names);
    } else if (!strcmp(local, "motion-state")) {
        names = state_names;
        count = sizeof(state_names) / sizeof(*state_names);
    } else if (!strcmp(local, "animation-marker")) {
        names = marker_names;
        count = sizeof(marker_names) / sizeof(*marker_names);
    }
    // content, not node identity: a template re-render rebuilds equal nodes, and
    // bindings separately require their bone and mesh nodes to stay connected
    if (names) {
        Element* backing = dom_element_backing(node);
        for (size_t i = 0; i < count; i++) {
            const char* text = node->get_attribute(names[i]);
            if (text)
                hash = hash_djb2_add_extend(hash, text, strlen(text) + 1);
            else
                hash = scene3d_animation_hash_item(backing ? ElementReader(backing).get_attr(names[i]) : ItemReader(),
                                                   hash);
        }
    }
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element())
            hash = scene3d_animation_source_hash(child->as_element(), hash, depth + 1);
    return hash;
}
// ---- motion controllers -----------------------------------------------------------

static int scene3d_motion_index(const Scene3dMotionController* c, const char* name) {
    if (name)
        for (unsigned i = 0; i < c->count; i++)
            if (!strcmp(c->states[i].name, name))
                return (int)i; // INT_CAST_OK: state count is capped at 64
    return -1;
}
static void scene3d_motion_announce(Scene3dAnimationState* state, const Scene3dMotionController* c, const char* from,
                                    const char* to) {
    if (state->quiet)
        return;
    DomNode* root = dom_node_ref_validate(state->document, state->root);
    if (!root || !root->is_element() || !scene3d_animation_connected(state, state->root))
        return;
    if (!radiant_event_host_scene_state((UiContext*)state->document->js.host_ui_context, root->as_element(), c->id,
                                            from, to, animation_mixer_time(state->mixer)))
        log_debug("scene3d motion: %s state change %s -> %s was not delivered", c->id, from, to);
}
// play state `index` from its start; with `fade`, crossfade from the playing state
static bool scene3d_motion_enter(Scene3dAnimationState* state, Scene3dMotionController* c, int index, bool fade,
                                 bool announce) {
    const auto& target = c->states[index];
    auto* action = target.clip->action;
    int previous = c->playing;
    auto* from = previous >= 0 ? c->states[previous].clip->action : nullptr;
    animation_action_reset(action);
    action->loop = target.loop;
    action->clamp = target.loop == ANIMATION_LOOP_ONCE;
    action->time_scale = target.time_scale;
    action->weight = 1;
    if (!animation_action_play(action))
        return false;
    double duration = target.fade >= 0 ? target.fade : c->fade;
    if (from && from != action) {
        if (fade && duration > 0) {
            if (!animation_action_crossfade(from, action, duration, false))
                return false;
        } else if (!animation_action_stop(from))
            return false;
    }
    c->playing = index;
    // a faded-out state releases its properties, so it cannot pin stale values
    for (unsigned i = 0; i < c->count; i++) {
        auto* other = c->states[i].clip->action;
        if (other != action && other->active && !other->enabled && !animation_action_stop(other))
            return false;
    }
    if (announce)
        scene3d_motion_announce(state, c, previous >= 0 ? c->states[previous].name : "", target.name);
    return true;
}
// a controller's states must name unique clips of its own group that do not autoplay
static bool scene3d_motion_resolve(Scene3dAnimationState* state, DomElement* node) {
    DomNode* parent = node->parent;
    const char* id = scene3d_text(node, "id");
    float fade, cue;
    if (!parent || !parent->is_element() || !id || !*id || strlen(id) >= 128 ||
        !scene3d_number(node, "fade", 0.25f, &fade) || !(fade >= 0) || !scene3d_number(node, "cue", 0, &cue) ||
        !isfinite(cue))
        return false;
    DomElement* group = parent->as_element();
    unsigned count = 0;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            if (strcmp(child->as_element()->local_name(), "motion-state"))
                return false;
            count++;
        }
    if (!count || count > SCENE_MOTION_STATE_LIMIT)
        return false;
    if (!state->pool)
        state->pool = mem_pool_create((MemContext*)node->doc->services.mem_ctx, MEM_ROLE_RENDER, "scene3d.animation");
    auto* c =
        state->pool ? (Scene3dMotionController*)pool_calloc(state->pool, sizeof(Scene3dMotionController)) : nullptr;
    if (!c || !(c->states = (Scene3dMotionState*)pool_calloc(state->pool, count * sizeof(Scene3dMotionState))))
        return false;
    c->node = dom_node_ref(node);
    str_copy(c->id, sizeof(c->id), id, strlen(id));
    c->count = count;
    c->fade = fade;
    c->cue = cue;
    c->playing = -1;
    unsigned index = 0;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            DomElement* source = child->as_element();
            auto& s = c->states[index++];
            const char *name = scene3d_text(source, "name"), *clip = scene3d_text(source, "clip"),
                       *loop = scene3d_text(source, "loop");
            if (!name || !*name || strlen(name) >= sizeof(s.name) || !clip ||
                !scene3d_number(source, "fade", -1, &s.fade) ||
                !scene3d_number(source, "time-scale", 1, &s.time_scale) || !isfinite(s.time_scale))
                return false;
            str_copy(s.name, sizeof(s.name), name, strlen(name));
            if (!loop || !strcmp(loop, "repeat"))
                s.loop = ANIMATION_LOOP_REPEAT;
            else if (!strcmp(loop, "once"))
                s.loop = ANIMATION_LOOP_ONCE;
            else if (!strcmp(loop, "pingpong"))
                s.loop = ANIMATION_LOOP_PINGPONG;
            else
                return false;
            DomElement* clip_node = scene3d_animation_find(group, clip);
            if (!clip_node || strcmp(clip_node->local_name(), "animation-clip"))
                return false;
            s.clip = scene3d_animation_clip(state, clip);
            if (!s.clip || s.clip->autoplay || s.clip->controlled)
                return false;
            s.clip->controlled = true;
            for (unsigned j = 0; j + 1 < index; j++)
                if (!strcmp(c->states[j].name, s.name))
                    return false;
        }
    index = 0;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            const char* next = scene3d_text(child->as_element(), "next");
            auto& s = c->states[index++];
            s.next = next ? scene3d_motion_index(c, next) : -1;
            if (next && s.next < 0)
                return false;
        }
    const char* requested = scene3d_text(node, "state");
    c->requested = requested ? scene3d_motion_index(c, requested) : 0;
    if (c->requested < 0)
        return false;
    c->next = state->controllers;
    state->controllers = c;
    return true;
}
static bool scene3d_motion_start(Scene3dAnimationState* state) {
    for (unsigned i = 0; i < state->pending_count; i++) {
        DomNode* node = dom_node_ref_validate(state->document, state->pending[i]);
        if (!node || !node->is_element() || !state->mixer || !scene3d_motion_resolve(state, node->as_element()))
            return false;
    }
    for (auto* c = state->controllers; c; c = c->next) {
        if (!scene3d_motion_enter(state, c, c->requested, false, false))
            return false;
        state->automatic = true;
    }
    return true;
}
static bool scene3d_animation_schedule(Scene3dAnimationState* state);
// a changed (state, cue) request from the template always wins over the playing state
static bool scene3d_motion_reconcile(Scene3dAnimationState* state) {
    bool changed = false;
    for (auto* c = state->controllers; c; c = c->next) {
        DomNode* node = dom_node_ref_validate(state->document, c->node);
        if (!node || !node->is_element())
            return false;
        const char* name = scene3d_text(node->as_element(), "state");
        int requested = name ? scene3d_motion_index(c, name) : 0;
        float cue;
        if (requested < 0 || !scene3d_number(node->as_element(), "cue", 0, &cue) || !isfinite(cue))
            return false;
        if (requested == c->requested && cue == c->cue)
            continue;
        c->requested = requested;
        c->cue = cue;
        changed = true;
        if (!scene3d_motion_enter(state, c, requested, true, true))
            return false;
    }
    return !changed || scene3d_animation_schedule(state);
}

static Scene3dTickResult scene3d_animation_tick(void* owner, double timestep) {
    auto* state = (Scene3dAnimationState*)owner;
    // share one ownership snapshot across changed and retired mixer bindings.
    DomNodeValidationScope ownership(state->document);
    if (!scene3d_animation_connected(state, state->root) || !state->mixer)
        return SCENE3D_TICK_IDLE;
    // quiet reconstruction samples poses/controllers without spending the host cue budget.
    if (!animation_mixer_update(state->mixer, timestep, !state->quiet || state->replay_events) ||
        (state->replay_events && *state->replay_events->diagnostic))
        return SCENE3D_TICK_FAILED;
    return animation_mixer_active(state->mixer) ? SCENE3D_TICK_ACTIVE : SCENE3D_TICK_IDLE;
}
static bool scene3d_animation_clock_allowed(Scene3dAnimationState* state) {
    if (state->coupled && !state->quiet) {
        DomNode* root = dom_node_ref_validate(state->document, state->root);
        if (!root || !root->is_element() || !scene3d_physics_playing(scene3d_physics(root->as_element()))) {
            return false;
        }
    }
    return true;
}
static bool scene3d_animation_active(Scene3dAnimationState* state, AnimationMixerState* mixer) {
    return scene3d_animation_clock_allowed(state) && animation_mixer_active(mixer);
}
static bool scene3d_animation_schedule(Scene3dAnimationState* state) {
    return scene3d_runtime_command_wake(state->runtime, SCENE3D_TICK_ANIMATION, state,
                                        state->automatic && !state->quiet && scene3d_animation_clock_allowed(state)) &&
           scene3d_runtime_enable(state->runtime, SCENE3D_TICK_ANIMATION, state,
                                  state->automatic && scene3d_animation_active(state, state->mixer));
}
// an explicit host choice; unlike rescheduling, it also decides whether later template clips may claim the clock
bool scene3d_animation_automatic(Scene3dAnimationState* state, bool automatic) {
    if (!state)
        return false;
    state->automatic = automatic;
    state->manual = !automatic;
    return scene3d_animation_schedule(state);
}
bool scene3d_animation_sync_schedule(Scene3dAnimationState* state) {
    return !state || scene3d_animation_schedule(state);
}
Scene3dAnimationState* scene3d_animation_create(DomElement* root, char* diagnostic, size_t capacity,
                                                Scene3dRuntime* runtime, bool replay, Scene3dPhysics* physics) {
    auto* state = (Scene3dAnimationState*)mem_calloc(1, sizeof(Scene3dAnimationState), MEM_CAT_RENDER);
    if (!state)
        return nullptr;
    state->document = root->doc;
    state->root = dom_node_ref(root);
    state->epoch = root->doc->mutation_epoch;
    state->source_generation = root->layer_generation;
    state->runtime = runtime;
    state->quiet = replay;
    state->coupled = scene3d_physics_has_root_motion(physics);
    state->revision = 1;
    if (!scene3d_runtime_bind(runtime, SCENE3D_TICK_ANIMATION, state, scene3d_animation_tick) ||
        !scene3d_runtime_bind_commands(runtime, SCENE3D_TICK_ANIMATION, state, scene3d_animation_commands_apply)) {
        scene3d_runtime_unbind(runtime, SCENE3D_TICK_ANIMATION, state);
        mem_free(state);
        return nullptr;
    }
    state->source_hash = scene3d_animation_source_hash(root);
    bool parsed = scene3d_animation_parse(state, root, root), controlled = parsed && scene3d_motion_start(state);
    // a staged replay records what its template asks for; the live owner decides whether the host clock runs it
    state->playable = state->automatic;
    state->automatic = state->automatic && !replay;
    if (!controlled || (state->mixer && !animation_mixer_update(state->mixer, 0)) ||
        !scene3d_physics_roots_admit(physics, state, false, diagnostic, capacity) ||
        !scene3d_animation_schedule(state)) {
        const char* error = state->diagnostic       ? state->diagnostic
                            : parsed && !controlled ? "invalid motion controller"
                                                    : "invalid scene animation clip, track or binding";
        if (!*diagnostic) {
            str_copy(diagnostic, capacity, error, strlen(error));
        }
        scene3d_animation_destroy(state);
        return nullptr;
    }
    return state;
}
bool scene3d_animation_adopt(Scene3dAnimationState* candidate, Scene3dAnimationState* previous,
                             Scene3dRuntime* runtime) {
    if (!candidate || !previous || candidate->document != previous->document ||
        !scene3d_runtime_replace(runtime, SCENE3D_TICK_ANIMATION, previous, candidate, scene3d_animation_tick,
                                 scene3d_animation_commands_apply))
        return false;
    scene3d_runtime_unbind(candidate->runtime, SCENE3D_TICK_ANIMATION, candidate);
    candidate->runtime = runtime;
    candidate->quiet = false;
    // an adopted replay is a seek: the host keeps manual control across later template edits
    candidate->automatic = false;
    candidate->manual = true;
    scene3d_animation_destroy(previous);
    return true;
}
void scene3d_animation_destroy(Scene3dAnimationState* state) {
    if (!state)
        return;
    scene3d_runtime_unbind(state->runtime, SCENE3D_TICK_ANIMATION, state);
    animation_mixer_destroy(state->mixer);
    mem_pool_destroy(state->pool);
    mem_free(state);
}
struct Scene3dAnimationMatch {
    Scene3dAnimationClip* target;
    Scene3dAnimationClip* source;
    const unsigned* channels;
};
static bool scene3d_animation_compatible(const Scene3dAnimationClip* clip, const Scene3dAnimationClip* before,
                                         const unsigned* bindings, size_t binding_count,
                                         unsigned* heads, size_t head_count, unsigned* mapping) {
    if (!before || clip->autoplay != before->autoplay || clip->controlled != before->controlled) {
        return false;
    }
    const auto& a = clip->action->clip;
    const auto& b = before->action->clip;
    if (a.count != b.count || a.duration != b.duration || a.additive != b.additive) {
        return false;
    }
    memset(heads, 0, (size_t)head_count * sizeof(*heads));
    unsigned next[SCENE3D_ANIMATION_TRACK_LIMIT];
    for (unsigned i = b.count; i > 0; i--) {
        uint64_t property = b.channels[i - 1].property;
        if (!property || property >= head_count) {
            return false;
        }
        next[i - 1] = heads[property];
        heads[property] = i;
    }
    for (unsigned i = 0; i < a.count; i++) {
        const auto& left = a.channels[i];
        if (!left.property || left.property >= binding_count || !bindings[left.property]) {
            return false;
        }
        unsigned property = bindings[left.property];
        if (property >= head_count) return false;
        unsigned index = heads[property];
        if (!index) {
            return false;
        }
        const auto& right = b.channels[index - 1];
        if (left.track.type != right.track.type || left.track.components != right.track.components ||
            left.root_motion != right.root_motion) {
            return false;
        }
        // repeated targets keep their relative occurrence order; declaration order between targets is independent.
        mapping[i] = index - 1;
        heads[property] = next[index - 1];
    }
    return true;
}
static bool scene3d_animation_matches_build(Scene3dAnimationState* current, Scene3dAnimationState* previous,
                                            Scene3dAnimationMatch* matches, lam::ArrayList<unsigned>& channels,
                                            unsigned* count) {
    lam::ArrayList<unsigned> bindings(MEM_CAT_RENDER, 0), heads(MEM_CAT_RENDER, 0);
    size_t binding_count = (size_t)current->binding_count + 1, head_count = (size_t)previous->binding_count + 1;
    if (!bindings.reserve(binding_count) || !heads.reserve(head_count)) return false;
    for (size_t i = 0; i < binding_count; i++) if (!bindings.append(0)) return false;
    for (size_t i = 0; i < head_count; i++) if (!heads.append(0)) return false;
    for (auto* target = current->bindings; target; target = target->next) {
        auto* source = scene3d_animation_property(previous, target->node, target->property);
        if (source) bindings[target->identity] = (unsigned)source->identity;
    }
    size_t total = 0;
    for (auto* clip = current->clips; clip; clip = clip->next) {
        total += clip->action->clip.count;
    }
    // reserve once: action pairs borrow these map slices only until inheritance returns.
    if (!channels.reserve(total)) {
        return false;
    }
    *count = 0;
    for (auto* clip = current->clips; clip; clip = clip->next) {
        auto* before = scene3d_animation_clip(previous, clip->name);
        Scene3dAnimationMatch match = {clip, before, nullptr};
        unsigned indices[SCENE3D_ANIMATION_TRACK_LIMIT];
        if (scene3d_animation_compatible(clip, before, bindings.data(), binding_count,
                                         heads.data(), head_count, indices)) {
            size_t offset = channels.size();
            for (unsigned c = 0; c < clip->action->clip.count; c++) {
                if (!channels.append(indices[c])) {
                    return false;
                }
            }
            match.channels = channels.data() + offset;
        }
        matches[(*count)++] = match;
    }
    return true;
}
static const Scene3dAnimationMatch* scene3d_animation_match(const Scene3dAnimationMatch* matches, unsigned count,
                                                            const Scene3dAnimationClip* clip) {
    for (unsigned i = 0; i < count; i++) {
        if (matches[i].target == clip) {
            return matches + i;
        }
    }
    return nullptr;
}
static Scene3dMotionController* scene3d_motion_previous(Scene3dMotionController* controller,
                                                        Scene3dAnimationState* previous,
                                                        const Scene3dAnimationMatch* matches, unsigned match_count) {
    for (auto* before = previous->controllers; before; before = before->next) {
        if (before->node.address != controller->node.address ||
            before->node.expected_id != controller->node.expected_id || strcmp(before->id, controller->id) ||
            before->count != controller->count || before->fade != controller->fade) {
            continue;
        }
        for (unsigned i = 0; i < controller->count; i++) {
            const auto& a = controller->states[i];
            const auto& b = before->states[i];
            auto* match = scene3d_animation_match(matches, match_count, a.clip);
            if (strcmp(a.name, b.name) || strcmp(a.clip->name, b.clip->name) || a.loop != b.loop || a.next != b.next ||
                a.fade != b.fade || a.time_scale != b.time_scale || !match || !match->channels ||
                match->source != b.clip) {
                return nullptr;
            }
        }
        return before;
    }
    return nullptr;
}
static bool scene3d_motion_requests_match(Scene3dAnimationState* state) {
    for (auto* controller = state->controllers; controller; controller = controller->next) {
        auto* node = dom_node_ref_validate(state->document, controller->node);
        if (!node || !node->is_element()) {
            return false;
        }
        const char* name = scene3d_text(node->as_element(), "state");
        int requested = name ? scene3d_motion_index(controller, name) : 0;
        float cue;
        if (requested != controller->requested || !scene3d_number(node->as_element(), "cue", 0, &cue) ||
            cue != controller->cue) {
            return false;
        }
    }
    return true;
}
bool scene3d_animation_refresh(Scene3dAnimationState* state, DomElement* root, char* diagnostic, size_t capacity,
                               Scene3dPhysics* physics) {
    if (scene3d_animation_matches(state, root)) {
        state->coupled = scene3d_physics_has_root_motion(physics);
        if (!scene3d_physics_roots_admit(physics, state, false, diagnostic, capacity)) {
            return false;
        }
        // an invalid edit can retire the host driver; repair must reschedule the retained automatic owner.
        return scene3d_animation_schedule(state);
    }
    if (!state || state->document != root->doc || state->revision == UINT64_MAX ||
        (state->mixer && !animation_mixer_rebind(state->mixer, state))) {
        return false;
    }
    struct Staged {
        Scene3dRuntime* runtime = nullptr;
        Scene3dAnimationState* animation = nullptr;
        ~Staged() {
            scene3d_animation_destroy(animation);
            scene3d_runtime_destroy(runtime);
        }
    } staged;
    staged.runtime = scene3d_runtime_create(root);
    if (!staged.runtime) {
        return false;
    }
    staged.animation = scene3d_animation_create(root, diagnostic, capacity, staged.runtime, true, physics);
    if (!staged.animation) {
        return false;
    }
    auto* candidate = staged.animation;
    Scene3dAnimationMatch matches[256];
    lam::ArrayList<unsigned> channels(MEM_CAT_RENDER, 0);
    unsigned match_count = 0;
    if (!scene3d_animation_matches_build(candidate, state, matches, channels, &match_count)) {
        const char* message = "animation reconciliation: channel map allocation failed";
        str_copy(diagnostic, capacity, message, strlen(message));
        return false;
    }
    AnimationActionPair pairs[256];
    unsigned count = 0;
    auto add_pair = [&](const Scene3dAnimationMatch& match) {
        pairs[count++] = {match.target->action, match.source->action, match.channels, match.target->action->clip.count};
    };
    for (unsigned i = 0; i < match_count; i++) {
        const auto& match = matches[i];
        if (!match.target->controlled && match.channels) {
            add_pair(match);
        }
    }
    struct Transition {
        Scene3dMotionController* controller;
        int from, requested;
        float cue;
    } transitions[SCENE_MOTION_CONTROLLER_LIMIT];
    unsigned transition_count = 0;
    for (auto* controller = candidate->controllers; controller; controller = controller->next) {
        auto* before = scene3d_motion_previous(controller, state, matches, match_count);
        if (!before) {
            continue;
        }
        for (unsigned i = 0; i < controller->count; i++) {
            add_pair(*scene3d_animation_match(matches, match_count, controller->states[i].clip));
        }
        controller->playing = before->playing;
        controller->requested = before->requested;
        controller->cue = before->cue;
        transitions[transition_count++] = {controller, before->playing, before->requested, before->cue};
    }
    if ((candidate->mixer && state->mixer && !animation_mixer_inherit(candidate->mixer, state->mixer, pairs, count)) ||
        !scene3d_motion_reconcile(candidate) || (candidate->mixer && !animation_mixer_update(candidate->mixer, 0))) {
        const char* message = "animation reconciliation: incompatible or invalid staged playback sample";
        str_copy(diagnostic, capacity, message, strlen(message));
        return false;
    }
    if (!scene3d_physics_roots_admit(physics, candidate, false, diagnostic, capacity)) {
        return false;
    }
    auto* runtime = state->runtime;
    // the staged candidate never owns the clock, so keep the live choice; but unless the host took manual control,
    // clips or controllers this edit adds claim it (a still that starts playing must not wait for a seek).
    bool automatic = state->automatic || (!state->manual && candidate->playable), quiet = state->quiet,
         manual = state->manual;
    // reconstruction is quiet, but publication must use the live owner's paused-physics scheduling rule.
    candidate->quiet = quiet;
    if (!scene3d_runtime_enable(runtime, SCENE3D_TICK_ANIMATION, state,
                                automatic && scene3d_animation_active(candidate, candidate->mixer))) {
        scene3d_runtime_enable(runtime, SCENE3D_TICK_ANIMATION, state,
                               automatic && scene3d_animation_active(state, state->mixer));
        return false;
    }
    if (!scene3d_runtime_revise(runtime, SCENE3D_TICK_ANIMATION, state)) {
        return false;
    }
    // keep the registered service owner stable; retire the old pool only after the candidate sampled successfully.
    scene3d_runtime_unbind(staged.runtime, SCENE3D_TICK_ANIMATION, candidate);
    Scene3dAnimationState retired = *state;
    *state = *candidate;
    *candidate = retired;
    state->runtime = runtime;
    state->automatic = automatic;
    state->quiet = quiet;
    state->manual = manual;
    state->generation = retired.generation + 1;
    state->revision = retired.revision + 1;
    state->command_revision = retired.command_revision;
    state->event_replays = retired.event_replays;
    scene3d_runtime_command_wake(runtime, SCENE3D_TICK_ANIMATION, state,
                                 automatic && !quiet && scene3d_animation_clock_allowed(state));
    candidate->runtime = nullptr;
    candidate->quiet = true;
    if (state->mixer) {
        animation_mixer_rebind(state->mixer, state);
    }
    if (candidate->mixer) {
        animation_mixer_rebind(candidate->mixer, candidate);
    }
    for (unsigned i = 0; i < transition_count; i++) {
        const auto& transition = transitions[i];
        auto* controller = transition.controller;
        if (controller->requested != transition.requested || controller->cue != transition.cue) {
            scene3d_motion_announce(state, controller,
                                    transition.from >= 0 ? controller->states[transition.from].name : "",
                                    controller->states[controller->playing].name);
        }
    }
    return true;
}
bool scene3d_animation_matches(Scene3dAnimationState* state, DomElement* root) {
    if (!state || state->document != root->doc)
        return false;
    if (scene3d_source_unchanged(root, &state->epoch, state->source_generation))
        return true;
    DomNodeValidationScope owners(root->doc);
    // sibling UI mutations may reproject the scene, but cannot restart an unchanged clip timeline.
    for (auto* binding = state->bindings; binding; binding = binding->next)
        if (!scene3d_animation_connected(state, binding->node))
            return false;
    if (state->source_hash != scene3d_animation_source_hash(root)) {
        log_debug("scene3d animation: clip or controller source changed; staging playback");
        return false;
    }
    if (!scene3d_motion_requests_match(state)) {
        log_debug("scene3d animation: staging changed controller requests");
        return false;
    }
    state->epoch = root->doc->mutation_epoch;
    state->source_generation = root->layer_generation;
    return true;
}
uint64_t scene3d_animation_generation(Scene3dAnimationState* state) {
    return state ? state->generation : 0;
}
double scene3d_animation_time(Scene3dAnimationState* state) {
    return state && state->mixer ? animation_mixer_time(state->mixer) : -1;
}
void scene3d_animation_follow_rebuild(Scene3dAnimationState* state, DomNode* old_root, DomNode* new_root) {
    if (!state)
        return;
    // a rebuild leaves the document's mutation epoch alone; force the next match to re-hash and reconcile
    state->epoch = DOM_MUTATION_EPOCH_UNSTAMPED;
    view_state_ref_follow_rebuild(state->document, &state->root, old_root, new_root);
    memset(state->target_bindings, 0, sizeof(state->target_bindings));
    for (unsigned i = 0; i < state->binding_count; i++) {
        auto* binding = state->bindings_by_identity[i];
        view_state_ref_follow_rebuild(state->document, &binding->node, old_root, new_root);
        scene3d_animation_index_target(state, binding);
    }
    for (auto* c = state->controllers; c; c = c->next)
        view_state_ref_follow_rebuild(state->document, &c->node, old_root, new_root);
}
static bool scene3d_animation_root_property(Scene3dAnimationState* state, DomElement* node, const char* property,
                                            AnimationRootMotion* motion) {
    auto* binding = scene3d_animation_property(state, dom_node_ref(node), property);
    return binding && binding->root_motion && scene3d_animation_connected(state, binding->node) &&
           animation_mixer_root_motion(state->mixer, binding->identity, motion);
}
bool scene3d_animation_root_value(Scene3dAnimationState* state, DomElement* node, Scene3dRootMotion* motion) {
    if (!motion) {
        return false;
    }
    Scene3dRootMotion sampled = {};
    sampled.has_translation = scene3d_animation_root_property(state, node, "position", &sampled.translation);
    sampled.has_rotation = scene3d_animation_root_property(state, node, "quaternion", &sampled.rotation);
    if (!sampled.has_translation && !sampled.has_rotation) {
        return false;
    }
    *motion = sampled;
    return true;
}
bool scene3d_animation_root_motion(Scene3dAnimationState* state, const char* name, DomElement** node,
                                   Scene3dRootMotion* motion) {
    if (!state || !name || !node || !motion) {
        return false;
    }
    auto* root = dom_node_ref_validate(state->document, state->root);
    auto* source = root && root->is_element() ? scene3d_animation_find(root->as_element(), name) : nullptr;
    if (!scene3d_animation_root_value(state, source, motion)) {
        return false;
    }
    *node = source;
    return true;
}
AnimationActionState* scene3d_animation_action(Scene3dAnimationState* state, const char* name) {
    auto* clip = scene3d_animation_clip(state, name);
    return clip ? clip->action : nullptr;
}
uint64_t scene3d_animation_world(Scene3dAnimationState* state) {
    DomNode* root = dom_node_ref_validate(state->document, state->root);
    return root && root->is_element() ? scene3d_physics_world_identity(scene3d_physics(root->as_element())) : 0;
}
static const char* scene3d_animation_commands_apply(void* owner, const void* payload) {
    auto* state = (Scene3dAnimationState*)owner;
    const auto& commands = *(const Scene3dAnimationCommands*)payload;
    if (!scene3d_animation_connected(state, state->root) || commands.revision != state->revision ||
        commands.world_identity != scene3d_animation_world(state)) {
        return "animation commands: stale source revision or physics world";
    }
    if (!state->mixer || state->command_revision == UINT64_MAX || state->generation == UINT64_MAX) {
        return "animation commands: unavailable mixer or exhausted playback revision";
    }
    DomNodeValidationScope owners(state->document);
    lam::ArrayList<Scene3dAnimationBinding> bindings(MEM_CAT_RENDER, 0);
    lam::ArrayList<double> wide_values(MEM_CAT_RENDER, 0);
    size_t wide_count = 0;
    for (unsigned i = 0; i < state->binding_count; i++) {
        unsigned count = state->bindings_by_identity[i]->value.count;
        if (count > ANIMATION_VALUE_COMPONENTS) wide_count += count;
    }
    if (!bindings.reserve(state->binding_count)) {
        return "animation commands: binding scratch allocation failed";
    }
    if (!wide_values.reserve(wide_count)) return "animation commands: wide binding allocation failed";
    for (unsigned i = 0; i < state->binding_count; i++) {
        if (!bindings.append(*state->bindings_by_identity[i])) {
            return "animation commands: binding scratch allocation failed";
        }
        auto& value = bindings[bindings.size() - 1].value;
        if (value.count > ANIMATION_VALUE_COMPONENTS) {
            size_t offset = wide_values.size();
            for (unsigned n = 0; n < value.count; n++)
                if (!wide_values.append(value.extended[n])) return "animation commands: wide binding allocation failed";
            value.extended = wide_values.data() + offset;
        }
    }
    lam::ArrayList<Scene3dAnimationBinding*> by_identity(MEM_CAT_RENDER, 0);
    if (!by_identity.reserve(bindings.size())) return "animation commands: binding scratch allocation failed";
    for (size_t i = 0; i < bindings.size(); i++) {
        bindings[i].next = i ? &bindings[i - 1] : nullptr;
        if (!by_identity.append(&bindings[i])) return "animation commands: binding scratch allocation failed";
    }
    Scene3dAnimationState staged = *state;
    staged.bindings = bindings.empty() ? nullptr : &bindings[bindings.size() - 1];
    staged.bindings_by_identity = by_identity.data();
    staged.quiet = true;
    staged.controllers = nullptr;
    const AnimationBindingOps silent = {scene3d_animation_read, scene3d_animation_write, nullptr,
                                        scene3d_animation_timeline};
    struct Stage {
        AnimationMixerState* mixer = nullptr;
        ~Stage() {
            animation_mixer_destroy(mixer);
        }
    } stage;
    stage.mixer = animation_mixer_clone(state->mixer, &staged, silent);
    staged.mixer = stage.mixer;
    if (!stage.mixer || !animation_mixer_commands(stage.mixer, commands.values, commands.count)) {
        return "animation commands: invalid action, parameter, work or staged pose";
    }
    Scene3dRuntimeStats clock = {};
    scene3d_runtime_stats(state->runtime, &clock);
    if (!animation_mixer_admit(stage.mixer, clock.timestep)) {
        return "animation commands: next fixed tick exceeds native timing/root/cue work";
    }
    DomNode* root = dom_node_ref_validate(state->document, state->root);
    auto* physics = root && root->is_element() ? scene3d_physics(root->as_element()) : nullptr;
    char diagnostic[256] = {};
    if (!scene3d_physics_roots_admit(physics, &staged, false, diagnostic, sizeof(diagnostic))) {
        return "animation commands: staged root/controller profile rejected";
    }
    AnimationActionState* replacements[256];
    unsigned count = 0;
    for (auto* clip = state->clips; clip; clip = clip->next) {
        auto* replacement = animation_mixer_find_action(stage.mixer, clip->action->identity);
        if (!replacement) {
            return "animation commands: staged clip identity mismatch";
        }
        replacements[count++] = replacement;
    }
    staged.quiet = state->quiet;
    if (!scene3d_runtime_enable(state->runtime, SCENE3D_TICK_ANIMATION, state,
                                state->automatic && scene3d_animation_active(&staged, stage.mixer))) {
        return "animation commands: native scheduling failed";
    }
    const AnimationBindingOps live = {scene3d_animation_read, scene3d_animation_write, scene3d_animation_event,
                                      scene3d_animation_timeline};
    staged.quiet = true;
    // bindings and clip storage keep their owner; only copied playback is published after admission succeeds.
    auto* retired = state->mixer;
    animation_mixer_rebind(retired, &staged, &silent);
    animation_mixer_rebind(stage.mixer, state, &live);
    state->mixer = stage.mixer;
    stage.mixer = retired;
    count = 0;
    for (auto* clip = state->clips; clip; clip = clip->next) {
        clip->action = replacements[count++];
    }
    for (unsigned i = 0; i < state->binding_count; i++) {
        auto* target = &state->bindings_by_identity[i]->value;
        double* storage = target->extended;
        *target = bindings[i].value;
        target->extended = storage;
        if (target->count > ANIMATION_VALUE_COMPONENTS)
            memcpy(storage, bindings[i].value.extended, target->count * sizeof(double));
    }
    state->command_revision++;
    state->generation++;
    if (!state->quiet && state->document->state) {
        doc_state_request_repaint(state->document->state);
    }
    return nullptr;
}

bool scene3d_animation_collect(Scene3dAnimationState* state, Scene3dAnimationEvents* events) {
    if (!state || !state->quiet || state->replay_events || !events || !events->values.empty() || *events->diagnostic ||
        !events->values.reserve(ANIMATION_EVENT_LIMIT)) {
        return false;
    }
    state->replay_events = events;
    return true;
}
bool scene3d_animation_update(Scene3dAnimationState* state, double delta) {
    return state && !state->automatic && !state->coupled && animation_mixer_update(state->mixer, delta);
}
bool scene3d_animation_seek(Scene3dAnimationState* state, double seconds) {
    if (!state || state->coupled || !isfinite(seconds) || seconds < 0 || !scene3d_animation_automatic(state, false))
        return false;
    if (!state->mixer)
        return true;
    struct SilentSeek {
        Scene3dAnimationState* state;
        bool quiet;
        ~SilentSeek() {
            state->quiet = quiet;
        }
    } silence = {state, state->quiet};
    state->quiet = true;
    if (!state->controllers)
        return animation_mixer_set_time(state->mixer, seconds);
    // controllers replay their requested state from 0 and step exactly to each
    // `once` finish, so the `next` chain starts on time and a seek is reproducible
    if (!isfinite(seconds) || seconds < 0)
        return false;
    for (auto* c = state->controllers; c; c = c->next) {
        for (unsigned i = 0; i < c->count; i++) {
            auto* action = c->states[i].clip->action;
            if (action->active && !animation_action_stop(action))
                return false;
        }
        c->playing = -1;
        if (!scene3d_motion_enter(state, c, c->requested, false, false))
            return false;
    }
    if (!animation_mixer_set_time(state->mixer, 0))
        return false;
    double remaining = seconds;
    for (unsigned guard = 0; remaining > 0 && guard < 4096; guard++) {
        double step = remaining;
        for (auto* c = state->controllers; c; c = c->next)
            if (c->playing >= 0) {
                const auto& s = c->states[c->playing];
                auto* action = s.clip->action;
                if (s.loop != ANIMATION_LOOP_ONCE || s.next < 0 || !action->enabled || action->paused ||
                    !(action->time_scale > 0))
                    continue;
                double left = (action->clip.duration - action->time) / action->time_scale;
                if (left > 0 && left < step)
                    step = left;
            }
        if (!animation_mixer_update(state->mixer, step, false, false))
            return false;
        remaining -= step;
    }
    return true;
}
