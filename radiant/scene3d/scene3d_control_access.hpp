#pragma once

#include <stddef.h>

struct DomElement;
struct Scene3dEntry;
struct Scene3dRuntime;
struct Scene3dPhysics;
struct Scene3dAnimationState;
struct Scene3dAudio;
struct Scene3dParticles;
struct Scene3dNavigation;

// Borrowed services are valid while their document-owned scene entry is live.
struct Scene3dControlServices {
    Scene3dRuntime* runtime;
    Scene3dPhysics* physics;
    Scene3dAnimationState* animation;
    Scene3dAudio* audio;
    Scene3dParticles* particles;
};

// Packed quaternion (xyzw), position (xyz), and uniform scale. A zero scale
// submits quaternion only. Node handles are borrowed for the duration of the call.
struct Scene3dPoseUpdate {
    DomElement* node;
    float values[8];
};
bool scene3d_control_pose_batch(Scene3dEntry* entry, DomElement* root, const Scene3dPoseUpdate* updates, size_t count);

// Rows contain the authored instance-data attributes in declaration order.
bool scene3d_control_instance_stream(Scene3dEntry* entry, DomElement* root, DomElement* mesh,
                                     unsigned count, const float* values, size_t length);


bool scene3d_control_steps(Scene3dEntry* entry, const char* const* passes, unsigned pass_count,
                           unsigned iterations, unsigned records);
bool scene3d_control_records(Scene3dEntry* entry, const char* id, const char* field, unsigned first,
                             unsigned count, float* values, bool write);

Scene3dEntry* scene3d_control_open(DomElement* root);
bool scene3d_control_prepare_services(Scene3dEntry* entry, DomElement* root);
bool scene3d_control_prepare_audio(Scene3dEntry* entry, DomElement* root);
Scene3dNavigation* scene3d_control_navigation(Scene3dEntry* entry, DomElement* root);
Scene3dControlServices scene3d_control_services(Scene3dEntry* entry);
