#include "scene3d.hpp"
#include "scene3d_control_access.hpp"
#include "lambda/core/mark_reader.hpp"
#include "lambda/core/lambda-decimal.hpp"
#include "lambda/core/physics_scene.hpp"
#include "lambda/core/print.h"
#include "lambda/format/format.h"
#include "lambda/input/input.hpp"
#include "lambda/input/input-parsers.h"
#include "lambda/input/css/dom_element.hpp"
#include "lambda/input/css/dom_lifecycle.hpp"
#include "lib/color.h"
#include "lib/arraylist.hpp"
#include "lib/file.h"
#include "lib/hash.h"
#include "lib/hashmap_typed.hpp"
#include "lib/image_hdr.h"
#include "lib/log.h"
#include "lib/mem.h"
#include "lib/mem_factory.h"
#include "lib/mem_grow.hpp"
#include "lib/memtrack.h"
#include "lib/mesh_primitive.h"
#include "lib/scene3d_drawable.h"
#include "lib/scene3d_material.h"
#include "lib/str.h"
#include "lib/strbuf.h"
#include "lib/url.h"
#include "../layout.hpp"
#include "../dom_mutation_record.hpp"
#include "../platform.hpp"
#include "../radiant.hpp"
#include "../render.hpp"
#include "../audio.hpp"
#include "scene3d_animation.hpp"
#include "scene3d_audio.hpp"
#include "scene3d_drawable_shaders.hpp"
#include "scene3d_math.hpp"
#include "scene3d_outdoor_shaders.hpp"
#include "scene3d_physical_shaders.hpp"
#include "scene3d_physics.hpp"
#include "scene3d_post_shaders.hpp"
#include "scene3d_source.hpp"
#include <ctype.h>
#include <float.h>

static constexpr unsigned SCENE_EFFECT_LIMIT = 16;
// SH16: the <target> textures one postprocessing chain may write and sample
static constexpr unsigned SCENE_POST_TARGET_LIMIT = 16;
static constexpr float SCENE_DEFAULT_CAMERA_FOV = 50.0f;
static constexpr unsigned SCENE_TRANSMISSION_FEATURE = 1u << (SCENE_MAP_COUNT - SCENE_MAP_CLEARCOAT);
static constexpr unsigned SCENE_DRAWABLE_SHIFT = SCENE_MAP_COUNT - SCENE_MAP_CLEARCOAT + 1;
static constexpr unsigned SCENE_GPU_PARTICLE_FEATURE = 1u << (SCENE_DRAWABLE_SHIFT + 3);
static constexpr unsigned SCENE_CPU_PARTICLE_FEATURE = 1u << (SCENE_DRAWABLE_SHIFT + 4);
static constexpr unsigned SCENE_PARTICLE_TRAIL_FEATURE = 1u << (SCENE_DRAWABLE_SHIFT + 5);
static constexpr unsigned SCENE_RELIEF_FEATURE = 1u << (SCENE_DRAWABLE_SHIFT + 6);
static constexpr unsigned SCENE_FIBER_FEATURE = 1u << (SCENE_DRAWABLE_SHIFT + 7);
// bones per skeleton: the palette is a data texture, so the cap is a resource
// bound rather than the vertex-uniform space GL 4.1 guarantees (64 mat4)
static constexpr unsigned SCENE_BONE_LIMIT = SCENE3D_GEOMETRY_BONE_LIMIT;
static constexpr unsigned SCENE_VERTEX_LIMIT = SCENE3D_GEOMETRY_VERTEX_LIMIT;
static constexpr unsigned SCENE_TONE_CURVES = 3;
// material model (basic/Lambert, standard) x tone curve x alpha mask x environment light; a
// shader that can discard changes multisampled depth even where it never does, so masks get their own
// material model x tone curve x alpha mask x environment light x shadow layout (none, or which of
// the four shadow slots are point-light cubes: 16 layouts)
static constexpr unsigned SCENE_SHADOW_LAYOUTS = 17;
static constexpr unsigned SCENE_PROGRAM_VARIANTS = 2 * SCENE_TONE_CURVES * 2 * 2 * 2 * SCENE_SHADOW_LAYOUTS;
// lights that cast shadows (SP5): each owns a depth map, sampled through its own texture unit
static constexpr unsigned SCENE_SHADOW_LIMIT = 4;
// A prefiltered environment is Three.js r186's PMREM cube-UV atlas: 256-texel faces, then
// halving levels down to 16 texels and six more 16-texel levels of rising roughness.
static constexpr unsigned SCENE_ENV_SIZE = 256, SCENE_ENV_LODS = 11, SCENE_ENV_LOD_MAX = 8, SCENE_ENV_LOD_MIN = 4;
// Shader materials (SH1–SH3): Lambda-authored GLSL bodies behind a host prefix. A uniform name stays
// short enough for its animation path `uniforms.<name>` to fit a playback binding.
static constexpr unsigned SCENE_SHADER_UNIFORM_LIMIT = 32, SCENE_SHADER_SAMPLER_LIMIT = 8,
                          SCENE_SHADER_VALUE_LIMIT = 256, SCENE_SHADER_NAME_LIMIT = SCENE3D_SHADER_NAME_LIMIT,
                          SCENE_INSTANCE_DATA_LIMIT = SCENE3D_SHADER_INPUT_LIMIT;
// GPU simulations (SH5): per scene, variables per simulation, records per variable, and the fixed
// steps one frame may take before a far-behind simulation resynchronizes with its time
static constexpr unsigned SCENE_SIMULATION_LIMIT = 8, SCENE_VARIABLE_LIMIT = 4, SCENE_SIMULATION_RECORDS = 262144,
                          SCENE_SIMULATION_STEPS = 240;
// SH12: a joint simulation pass writes every variable at once
static_assert(SCENE_VARIABLE_LIMIT <= NATIVE_GL_DRAW_TARGETS, "a joint pass binds each variable as a draw target");

// scratch vertices are packed by one shared lane table before upload and VAO construction.
struct Scene3dVertex {
    float position[3], normal[3], uv[2], color[4];
    float tangent[4]; // xyz along +u, w the handedness of +v
    float uv1[2];
    float skin_indices[4], skin_weights[4], morph_positions[2][3], morph_normals[2][3];
};
struct Scene3dLane {
    unsigned location, components, offset;
};
static const Scene3dLane scene3d_lanes[] = {{0, 3, offsetof(Scene3dVertex, position)},
                                            {1, 3, offsetof(Scene3dVertex, normal)},
                                            {2, 2, offsetof(Scene3dVertex, uv)},
                                            {3, 4, offsetof(Scene3dVertex, color)},
                                            {14, 4, offsetof(Scene3dVertex, tangent)},
                                            {15, 2, offsetof(Scene3dVertex, uv1)},
                                            {8, 4, offsetof(Scene3dVertex, skin_indices)},
                                            {9, 4, offsetof(Scene3dVertex, skin_weights)},
                                            {10, 3, offsetof(Scene3dVertex, morph_positions)},
                                            {11, 3, offsetof(Scene3dVertex, morph_positions) + 3 * sizeof(float)},
                                            {12, 3, offsetof(Scene3dVertex, morph_normals)},
                                            {13, 3, offsetof(Scene3dVertex, morph_normals) + 3 * sizeof(float)}};
static constexpr unsigned SCENE_LANE_COUNT = sizeof(scene3d_lanes) / sizeof(*scene3d_lanes);
struct Scene3dMesh;
struct Scene3dAssetBatch;
struct Scene3dIndexBinding;
// a stable owner slot permits a published binding to be exchanged without changing its owning pool.
struct Scene3dResourceSlot {
    NativeGlResource value;
    Scene3dResourceSlot *next, **previous;
    Scene3dAssetBatch* batch;
};
struct Scene3dTextureUse;
struct Scene3dTextureState {
    NativeGlResource variants[2]; // linear and sRGB
    unsigned variant_leases[2];
    Scene3dTextureUse* users;
    Scene3dTextureState *next, **previous;
    Scene3dTextureState *retire_next, **retire_previous;
    uint64_t upload_key;
};
struct Scene3dTextureUse {
    Scene3dTextureState* texture;
    struct Scene3dMaterial* material;
    struct Scene3dShaderUniform* uniform;
    Scene3dTextureUse *next_input, *next_user, **previous_user;
    uint64_t hash;
    unsigned slot, uv_requirement;
    bool srgb, variant_srgb;
};
struct Scene3dGeometry {
    Scene3dMesh* consumers;
    Scene3dGeometry *retiring_unit_next, *index_pending_next, *index_owned_next;
    Scene3dIndexBinding* index_binding;
    Scene3dResourceSlot *vertex_owner, *unit_owner;
    NativeGlResource vertices, indices;
    unsigned vertex_count, index_count, vertex_stride;
    Scene3dTopology topology;
    Scene3dVec center;
    NativeGlResource unit_vertices;
    unsigned unit_users;
    unsigned bone_index_count, morph_count;
    // Wide targets share one dynamically blended vertex buffer across their consumers.
    const Scene3dGeometrySource* wide_morph_source;
    void* wide_morph_vertices;
    float* wide_morph_last_weights;
    bool wide_morph_uploaded;
    bool has_colors, has_tangents, rgba, vertex_alpha, has_uv0, has_uv1, source_uvs;
    unsigned lanes, offsets[SCENE_LANE_COUNT];
    // SH9: attribute lanes follow the built-in lanes in each interleaved vertex
    struct AttributeLane {
        char name[SCENE3D_SHADER_NAME_LIMIT];
        unsigned components, offset;
    } attributes[SCENE3D_SHADER_INPUT_LIMIT];
    unsigned attribute_count;
    uint64_t vertex_hash;
    uint64_t hash;     // of the uploaded vertices and indices, so environment captures survive re-projection
    Scene3dVec lo, hi; // bounds of the undeformed vertices, which fit shadow frustums
    float maximum_point_size;
    bool branch_local;
};
struct Scene3dInlineTexture {
    Scene3dResourceSlot* slot;
    uint64_t upload_key, hash;
    bool srgb, alpha;
};
struct Scene3dMaterial {
    Scene3dMesh* consumers;
    Scene3dMaterial* next_owned;
    Scene3dTextureUse* textures;
    DomNodeRef source;
    uint64_t pose_version;
    uint32_t sampled_generation;
    bool branch_local, sampled, animated;
    float color[4], emissive[3], fresnel_rim[3]; // colors are linear
    float mtoon_colors[SCENE_TOON_COLOR_COUNT][3], mtoon_values[SCENE_TOON_VALUE_COUNT];
    float mtoon_uv_motion[3];
    float pbr[2];                // standard materials: metalness, roughness
    float relief_depth, relief_targets[6], relief_axis[3], relief_tint[3];
    float fiber[2];              // anisotropy and packed flow flag
    float skin_diffusion[4];     // RGB scatter widths in world units, strength
    float iris_centers[4], cornea[4]; // two UV centres and radius, depth, refractive index, mix
    // standard materials' maps (metalness in B and roughness in G; occlusion in R) and their strengths
    NativeGlResource maps[SCENE_MAP_COUNT];
    Scene3dInlineTexture inline_texture;
    float normal_scale, occlusion_strength;
    float outdoor[SCENE_OUTDOOR_COUNT], foliage_color[3], wind_gust[3];
    float alpha_cutoff; // alpha-mode 'mask': fragments below it are discarded; 0 otherwise
    bool source_transparent, authored_transparent;
    bool lambert, standard, physical, mtoon, transparent, force_opaque, alpha_mask, depth_only, display_blend;
    bool mtoon_zwrite;
    int side, mtoon_queue, mtoon_outline_mode;
    bool transparent_depth_write, opaque_no_depth_write;
    float physical_values[SCENE_PHYSICAL_COUNT], physical_colors[SCENE_PHYSICAL_COLORS][3], dielectric;
    bool transmission; // declared factor/map/track; numeric playback does not change the program key
    float uv_rows[SCENE_MAP_COUNT][6], uv_sets[SCENE_MAP_COUNT]; // base, metal-rough, normal, occlusion, emission
    unsigned required_uvs;
    uint64_t texture_hash;        // of its textures' sources and samplers
    struct Scene3dShader* shader; // a shader material's program inputs; null for the built-in models
};
struct Scene3dMaterialEditRef {
    DomNode* source;
    Scene3dMaterial *live, *candidate;
};
using Scene3dMaterialEdits =
    TypedHashMap<Scene3dMaterialEditRef, HashMapPointerMemberKeyOps<Scene3dMaterialEditRef, &Scene3dMaterialEditRef::source>>;
// A shader-material or simulation uniform as authored: numbers (a float, vector, mat4 or an array of
// them; a color string is three linear numbers) or what a sampler reads: a texture, or a simulation
// variable's latest records. `components` per element comes from the linked programs; uniforms no
// program uses keep 0 and are never set.
struct Scene3dShaderUniform {
    char name[SCENE_SHADER_NAME_LIMIT];
    float *authored, *values; // `values` restarts from `authored` each frame, then playback overrides it
    unsigned length, components;
    NativeGlResource texture;
    struct Scene3dSimulation* simulation;
    unsigned variable;
    unsigned picture; // 1 + the index of the <picture> a sampler reads; 0 for none
    unsigned post_target; // SH16: 1 + the index of the postprocessing <target> a sampler reads; 0 for none
};
// SH5: one simulated quantity: a pair of exact float targets (one record per texel) and the pass
// program that computes the next records from every variable's current ones (none under a joint program)
struct Scene3dVariable {
    char name[SCENE_SHADER_NAME_LIMIT];
    NativeGlResource state[2], program;
    float* initial; // width × height RGBA records, restored when the simulation resets
};
// A <simulation> belongs to the viewport, not a projection: it survives re-projections while its
// structure (`key`) is unchanged, so uniform-only re-renders keep its state. `uniforms` and `source`
// are refreshed by every projection that still declares it.
struct Scene3dSimulation {
    bool manual, scatter, scatter_points, active_rows, scratch;
    char id[128];
    uint64_t key, generation;
    unsigned width, height, variable_count, current; // state[current] holds the latest records
    Scene3dVariable variables[SCENE_VARIABLE_LIMIT];
    NativeGlResource program; // SH12: the joint program writing every variable's next records in one pass
    double clock, timestep; // simulated time, advanced in fixed steps toward the `time` uniform
    bool started;
    DomNodeRef source;
    Scene3dShaderUniform* uniforms;
    unsigned uniform_count;
};
struct Scene3dShader {
    const char *vertex, *fragment, *shadow_fragment; // material sources retained by the projection
    Scene3dShaderUniform* uniforms;
    unsigned uniform_count;
    NativeGlResource* validated_programs;
    size_t validated_program_count, validated_program_capacity;
    bool alpha_to_coverage, shadow_input, shadow_caster, skin_input, additive, double_sided_pass;
    bool clock_input;
    bool shadow_cascades;   // SH10: the shadow input is the first cascaded directional light's cascades
    bool environment_input; // SH11: the fragment stage reads the prefiltered environment
    bool depth_layers;      // can participate in per-pixel transparent sorting
    bool depth_input;       // SH18: an after-view picture's content reads the view's depth
};
enum Scene3dEffectKind { SCENE_EFFECT_BLOOM, SCENE_EFFECT_FXAA, SCENE_EFFECT_SHADER };
struct Scene3dEffect {
    DomNodeRef source;
    Scene3dEffectKind kind;
    bool display, unreal_bloom;
    bool depth_input, shadow_input, shadow_cascades, half_input[2];
    bool sample_sequence; // average independent samples using the main history targets in one redraw
    bool history_input; // reads its own previous output, the previous depth and camera (temporal filters)
    int half_target; // -1 is the main chain; 0/1 are independent half-size outputs
    int output;      // SH16: the chain <target> this effect writes instead of the chain color; -1 for none
    NativeGlResource program;
    Scene3dShaderUniform* uniforms;
    unsigned uniform_count;
};

// a per-instance attribute: `components` floats per instance, at location 8 + its index
struct Scene3dInstanceData {
    char name[SCENE_SHADER_NAME_LIMIT];
    const float* values;
    unsigned components;
};
// a linked shader-material program; it outlives re-projections while the projection built in
// `generation` still uses it, so a re-render that changes only uniforms never recompiles
struct Scene3dShaderProgram {
    uint64_t key, generation;
    NativeGlResource program;
    unsigned users;
    bool effect, retire_when_unused;
};
static constexpr unsigned SCENE_LOD_LEVEL_LIMIT = 16;
struct Scene3dLodChoice {
    Scene3dLodChoice* next;
    DomNodeRef source;
    uint64_t key;
    unsigned selected;
    bool initialized, used;
};
struct Scene3dObjectPose;
struct Scene3dLod {
    Scene3dObjectPose* pose;
    Scene3dMatrix world;
    float distances[SCENE_LOD_LEVEL_LIMIT], hysteresis;
    unsigned count;
    Scene3dLodChoice* choice;
};
struct Scene3dLodBranch {
    Scene3dLod* lod;
    unsigned level;
    Scene3dLodBranch* parent;
};
struct Scene3dMesh {
    Scene3dMesh *geometry_previous, *geometry_next, *material_previous, *material_next;
    Scene3dResourceSlot* vertex_owner;
    uint64_t ring_excluded; // CPU light fitting must use the same receiver bounds as the compacted draw.
    Scene3dObjectPose* pose;
    Scene3dGeometry* geometry;
    Scene3dMaterial* material;
    Scene3dMatrix world;
    Scene3dMatrix local_instance;
    NativeGlResource instances, vertices, instance_data[SCENE_INSTANCE_DATA_LIMIT], particle_positions, particle_births;
    Scene3dInstanceData* retained_data;
    uint64_t instance_stream_revision;
    unsigned retained_data_count, retained_data_capacity;
    uint32_t sampled_generation;
    bool sampled;
    bool gpu_particles, cpu_particles, particle_fading, particle_sorted, particle_billboard;
    bool particle_trail;
    NativeGlResource particle_trails;
    float particle_trail_info[4], particle_trail_fade;
    NativeGlResource particle_order[2], particle_order_program, particle_sorted_order;
    float *particle_palette, *particle_indices;
    float particle_sheet[3];
    const float *particle_billboards;
    float particle_radius;
    unsigned particle_columns, particle_capacity, particle_order_columns, particle_order_records;
    unsigned instance_count;
    bool clockwise;
    bool instance_mirrored, instance_color;
    bool visible;
    unsigned char layer; // SCENE_LAYER_*: the scene, the environment lighting it, an unused environment or a picture
    unsigned char picture; // the <picture> a SCENE_LAYER_PICTURE mesh is drawn into
    uint64_t instance_hash;
    const float* instance_matrices; // a batch's matrices (pool-owned), for its shadow bounds; null for one instance
    bool cast_shadow, receive_shadow;
    float shadow_cull_distance, depth, render_order;
    float drawable_size[2], drawable_center[2];
    bool screen_size;
    bool frustum_culling, authored_bounds, view_visible;
    Scene3dVec bounds_lo, bounds_hi;
    Scene3dLodBranch* lod;
    unsigned order;
    // one record per skeleton bone in preorder, sized to the skeleton
    DomNodeRef* bones;
    Scene3dMatrix *inverse_bind, *bone_matrices, bind_matrix;
    bool* authored_bind;
    unsigned bone_count, bone_capacity;
    // the bone matrices, one RGBA32F row of four texels per bone
    NativeGlResource palette;
    float morph_weights[2], morph_base_weights[2];
    NativeGlResource program, shader_shadow_program; // shader programs linked for this mesh's instance attributes
    float *wide_morph_weights, *wide_morph_base_weights;
};
enum { SCENE_LAYER_SCENE, SCENE_LAYER_ENVIRONMENT, SCENE_LAYER_UNUSED, SCENE_LAYER_PICTURE };
// A <picture>: content drawn every rendered frame into a texture of its own, which materials sample by
// naming its id; its target is retained by the entry (picture_targets) across projections.
#define SCENE_PICTURE_LIMIT 8 // SH8: eight since 2026-12-11 (Kelp's caustics, snow and reef shade)
struct Scene3dPicture {
    DomNodeRef source;
    char id[128];
    float scale; // SH18: of the view's raster; 0 with a fixed width and height
    unsigned width, height;
    bool mipmaps;
    bool depth_buffer; // SH17: false leaves the target without depth (draws then never depth-test)
    bool after_view;   // SH18: drawn after the view, before the postprocessing chain, reading the view's depth
    float background[4];
};
struct Scene3dPictureTarget {
    NativeGlResource target;
    unsigned width, height;
    bool mipmaps;
    bool depth_buffer;
};
// SH16: a postprocessing <target>: an RGBA16F texture (with mips when asked) that one effect of the chain
// writes and later effects sample by its id, `resolution-scale` times the postprocessing raster or a fixed size
struct Scene3dPostTarget {
    char id[128];
    float scale; // 0 with a fixed size
    unsigned width, height;
    bool mipmaps;
    int writer; // the effect that writes it, -1 until one does
};
// Four RGBA texels per light; four records share a texture row.
struct Scene3dLight {
    float direction[4], color[4], position[4], params[4];
};
struct Scene3dLights {
    float ambient[3];
    Scene3dLight* items;
    int capacity;
    float* upload;
    int upload_capacity;
    NativeGlResource texture;
    unsigned texture_rows;
    // the hemisphere light: sky and ground colors times its intensity, and the unit direction toward the sky
    float sky[3], ground[3], hemisphere[3];
    unsigned count;
    bool has_hemisphere;
};
// A light that casts shadows as authored; its frame is fitted each frame.
struct Scene3dShadow {
    unsigned light; // its index in the scene light set
    unsigned kind;  // the light's: 0 directional, 1 point (a cube map), 2 spot
    Scene3dVec origin, target;
    float angle,
        distance;    // a spot light's half-angle; a spot or point light's reach (0 fits the casters and receivers)
    float extent;    // a directional light's half-size (0 fits the casters and receivers)
    unsigned size;   // map texels per side (per face for a point light)
    float params[4]; // intensity, bias, normal bias, softness (PCF radius in texels)
    // world to each face's clip space (one face unless a point light), and to the coordinates
    // receivers compare: map coordinates, or a point light's offset from the light
    float clip[6][16], matrix[16];
    float range[2]; // a point light's near and far planes
    unsigned cascade, cascades;
    float cascade_distance, cascade_lambda, cascade_transition, cascade_near, cascade_far;
    float update_interval;
};
struct Scene3dShadows {
    Scene3dShadow slots[SCENE_SHADOW_LIMIT];
    unsigned count;
};
struct Scene3dFog {
    float params[4], height[2], color[3], view_depth;
    DomNodeRef source;
};
struct Scene3dObjectPose {
    DomNodeRef source;
    Scene3dMatrix world, local;
    Scene3dObjectPose* parent;
    uint32_t local_generation;
    uint64_t driven_revision;
    bool visible, local_visible, local_valid;
    bool world_changed, animated, animation_dirty;
};
// a direct scene child has a range of pose/draw memberships. For render-only
// branches, its private draw allocations can retire independently of the scene.
struct Scene3dDrawStorage {
    Pool* pool;
    Scene3dMaterial* materials;
    Scene3dGeometry* index_users;
    NativeGlResource* resources;
    int resource_count, resource_capacity;
    Scene3dResourceSlot* resource_slots;
    unsigned resource_slot_count;
    unsigned geometry_count, texture_count;
};
struct Scene3dSourceKeys {
    uint64_t appearance = 5381, transforms = 5381;
};
struct Scene3dSourceFingerprint {
    DomNodeRef source;
    uint64_t key;
    Scene3dSourceKeys keys;
    unsigned nodes;
    uint32_t generation;
    struct Scene3dSharedDefinition* asset = nullptr;
    struct Scene3dSharedDefinition* child_texture = nullptr;
    uint64_t local_key = 0, child_key = 0;
};
struct Scene3dBranchId {
    const char* name;
    Scene3dBranchId* next;
};
enum Scene3dAssetKind { SCENE_ASSET_NONE, SCENE_ASSET_GEOMETRY, SCENE_ASSET_MATERIAL, SCENE_ASSET_TEXTURE };
struct Scene3dSharedDefinition {
    DomNodeRef source;
    Scene3dGeometrySource* geometry_source;
    Pool* revision;
    Scene3dSharedDefinition *next_revision, **previous_revision;
    const char* name;
    Scene3dGeometry* geometries[SCENE_TOPOLOGY_COUNT];
    Scene3dMaterial* material;
    Scene3dTextureState* texture_state;
    uint64_t texture_hash;
    Scene3dAssetKind kind;
    bool texture_alpha, branch_local;
};
struct Scene3dIdRef {
    const char* name;
    Scene3dSharedDefinition* asset;
};
using Scene3dIdMap = TypedHashMap<Scene3dIdRef, HashMapCStrMemberKeyOps<Scene3dIdRef, &Scene3dIdRef::name>>;
struct Scene3dSourceIndex {
    DomNodeRef source;
    int index;
    static uint64_t hash(const Scene3dSourceIndex& value, uint64_t seed0, uint64_t seed1) {
        return dom_node_ref_identity_hash(value.source, seed0, seed1);
    }
    static bool equals(const Scene3dSourceIndex& left, const Scene3dSourceIndex& right) {
        return dom_node_ref_identity_compare(left.source, right.source) == 0;
    }
};

using Scene3dSourceMap = TypedHashMap<Scene3dSourceIndex, Scene3dSourceIndex>;

struct Scene3dDrivenPose {
    DomNodeRef source;
    uint64_t revision;
    float values[8];
    static uint64_t hash(const Scene3dDrivenPose& value, uint64_t seed0, uint64_t seed1) {
        return dom_node_ref_identity_hash(value.source, seed0, seed1);
    }
    static bool equals(const Scene3dDrivenPose& left, const Scene3dDrivenPose& right) {
        return dom_node_ref_identity_compare(left.source, right.source) == 0;
    }
};
using Scene3dDrivenPoses = TypedHashMap<Scene3dDrivenPose, Scene3dDrivenPose>;
static constexpr size_t SCENE3D_DRIVEN_LIMIT = 8192;

struct Scene3dInstanceStream {
    Scene3dInstanceStream* next;
    DomNodeRef source;
    uint64_t revision;
    unsigned count, capacity, stride;
    float* values;
};
static constexpr unsigned SCENE_INSTANCE_STREAM_LIMIT = 16;

struct Scene3dBranch {
    Scene3dSourceFingerprint fingerprint;
    uint64_t source_weight;
    Scene3dSourceFingerprint* resources;
    int resource_count;
    int pose_first, pose_count, mesh_first, mesh_count;
    int previous;
    bool patchable, exported_assets, hidden_definitions, hidden_assets;
    uint64_t definition_key;
    unsigned definition_count;
    uint32_t definition_generation;
    Scene3dBranchId* ids;
    Scene3dDrawStorage draws;
};
struct Scene3dIndexBinding {
    NativeGlResource buffer;
    size_t length;
    unsigned users;
    char* bytes() { return reinterpret_cast<char*>(this + 1); }
};
struct Scene3dIndexBuffer {
    const char* bytes;
    size_t length;
    Scene3dIndexBinding* binding;
};
using Scene3dIndexBufferMap = TypedHashMap<Scene3dIndexBuffer,
    HashMapLenStrMemberKeyOps<Scene3dIndexBuffer, &Scene3dIndexBuffer::bytes, &Scene3dIndexBuffer::length>>;
struct Scene3dUnitBinding {
    Scene3dGeometry* geometry;
    Scene3dResourceSlot* staged;
};
using Scene3dUnitBindingMap = TypedHashMap<Scene3dUnitBinding,
    HashMapPointerMemberKeyOps<Scene3dUnitBinding, &Scene3dUnitBinding::geometry>>;
// uploads for unchanged declarations are staged together and owned by the scene once published.
struct Scene3dAssetBatch {
    Scene3dDrawStorage storage;
    Scene3dAssetBatch *next, **previous;
};
enum Scene3dPoseBinding { SCENE_POSE_NONE, SCENE_POSE_SKIN, SCENE_POSE_ENVIRONMENT, SCENE_POSE_SERVICES };
static bool scene3d_can_reuse_world(Scene3dPoseBinding binding) {
    // the environment capture keys its own lights and draw matrices after pose sampling.
    return binding == SCENE_POSE_NONE || binding == SCENE_POSE_ENVIRONMENT;
}
struct Scene3dProjection {
    Pool* pool;
    uint64_t pose_version;
    Scene3dMesh** meshes;
    int mesh_count, mesh_capacity;
    Scene3dLod** lods;
    int lod_count, lod_capacity;
    bool frustum_culling;
    Scene3dPoseBinding pose_binding;
    NativeGlResource* resources;
    int resource_count, resource_capacity;
    Scene3dResourceSlot* resource_slots;
    Scene3dTextureState* named_textures;
    Scene3dTextureState* retiring_textures;
    Scene3dGeometry* retiring_units;
    Scene3dMatrix camera_world;
    Scene3dEffect effects[SCENE_EFFECT_LIMIT];
    unsigned effect_count, linear_effects, display_effects;
    bool background_input; // composite the authored backdrop into the HDR input before linear effects
    Scene3dVec camera_target, camera_up;
    bool camera_found;
    float fov, near_plane, far_plane, aspect, view_height;
    bool orthographic;
    bool fit_model;
    float model_radius;
    Scene3dVec model_center;
    float background[4];
    Scene3dFog fog;
    // the scene's tone-mapping curve (0 none, 1 neutral, 2 ACES) and the exposure it applies
    int tone_mapping;
    // SH17: false renders one-sample targets, whose color and depth effects read as sampler2D
    bool antialias;
    float exposure;
    // one light set per layer; an unused environment's lights are validated into `unused`
    Scene3dLights lights, environment_lights, unused_lights;
    Scene3dShadows shadows; // the scene layer's casting lights; environments cast none
    // the <environment> the scene's `environment` names, captured from its origin with its own
    // background and clip planes, and scaled by the scene's `environment-intensity`
    DomNodeRef environment;
    float environment_background[4], environment_near, environment_far, environment_intensity;
    Scene3dPicture pictures[SCENE_PICTURE_LIMIT];
    unsigned picture_count;
    Scene3dPostTarget post_targets[SCENE_POST_TARGET_LIMIT];
    unsigned post_target_count;
    // an image environment (`src`) in place of scene content, and its decoded pixels' hash
    bool environment_imaged;
    uint64_t environment_image_hash;
    unsigned geometry_count, texture_count;
    Scene3dObjectPose** poses;
    int pose_count, pose_capacity;
    Scene3dObjectPose** dynamic_objects;
    int dynamic_count, dynamic_capacity;
    Scene3dBranch* branches;
    int branch_count;
    Scene3dSourceMap source_branches;
    uint64_t root_key;
    Scene3dSourceKeys root_keys;
    uint32_t source_epoch;
    Scene3dIdMap ids;
    Scene3dIndexBufferMap indices;
    Scene3dAssetBatch* shared_uploads;
    Scene3dSharedDefinition* revisions;
    unsigned definition_count;
    size_t id_limit;
};
struct Scene3dProgramState {
    uint64_t frame;
    const Scene3dMaterial* material;
    bool normal_tangent, coat_tangent;
};
struct Scene3dMappedProgram {
    unsigned key;
    NativeGlResource program;
    Scene3dProgramState state;
};
struct Scene3dEntry {
    DomDocument* document;
    Scene3dEntry* next;
    Scene3dLodChoice* lod_choices; // hysteresis survives disposable GL projections and context recovery
    DomNodeRef root;
    NativeGlContext* graphics;
    NativeGlResource particle_program, particle_order_program;
    Scene3dParticleGpu *particle_owners;
    // one shader variant per material model (basic/Lambert, standard) and tone-mapping curve,
    // compiled on first use; each variant tracks which inputs are already bound
    NativeGlResource programs[SCENE_PROGRAM_VARIANTS], target, hdr_target, layer_target, output_programs[SCENE_TONE_CURVES][3][2], white,
        upscale;
    Scene3dProgramState program_state[SCENE_PROGRAM_VARIANTS];
    uint64_t frame;
    Scene3dMappedProgram* mapped_programs;
    size_t mapped_count, mapped_capacity;
    NativeGlResource post_linear[2], post_blur[2], post_display[2], post_aux[2], post_programs[4];
    NativeGlResource post_bloom_mips[5][2], post_bloom_programs[3];
    // the main-chain history effect's last two outputs and the depth each frame drew with;
    // `post_history_index` names the previous frame's, whose camera the matrices keep (valid once a frame
    // with a history effect committed them at this size; the main output also needs `post_history_program`)
    NativeGlResource post_history[2], post_history_depth[2], post_depth_copy[2]; // the copy per sample layout
    unsigned post_history_index;
    bool post_history_valid;
    uint64_t post_history_program;
    Scene3dMatrix post_history_clip, post_history_inv_clip, post_history_view, post_history_camera;
    // a half target's spare, which its history effect draws into while `post_aux` holds its last output
    NativeGlResource post_aux_history[2];
    bool post_aux_history_valid[2];
    uint64_t post_aux_history_program[2];
    bool hdr_sampled_depth;
    unsigned target_samples; // SH17: the samples asked of the HDR and output targets (4, or 1 without antialias)
    Scene3dPictureTarget picture_targets[SCENE_PICTURE_LIMIT];
    Scene3dPictureTarget post_target_textures[SCENE_POST_TARGET_LIMIT]; // SH16, sized to the post raster
    unsigned post_width, post_height, post_needs;
    bool direct_color_target;
    NativeGlResource transmission_target, transmission_copy;
    unsigned transmission_width, transmission_height;

    // the prefiltered environment atlas, the ping-pong target its filter passes go through, the
    // filter program and one quad set per atlas level; rebuilt only when `environment_key` changes
    NativeGlResource environment_atlas, environment_pingpong, environment_filter, environment_planes[SCENE_ENV_LODS];
    uint64_t environment_key;
    // the last image environment's equirectangular texture, kept across re-projections by its
    // resolved path, and the program that unwraps it into the atlas
    NativeGlResource environment_image, environment_unwrap;
    char* environment_path;
    uint64_t environment_image_hash;
    // one depth map per casting light, re-rendered only when `shadow_keys` changes; the depth programs
    // (plain and alpha-masked); and a cleared map bound to the samplers of unused shadow slots
    NativeGlResource shadow_maps[SCENE_SHADOW_LIMIT], shadow_programs[12], shadow_blank;
    unsigned shadow_sizes[SCENE_SHADOW_LIMIT];
    bool shadow_cubes[SCENE_SHADOW_LIMIT];
    uint64_t shadow_keys[SCENE_SHADOW_LIMIT], shadow_frame_keys[SCENE_SHADOW_LIMIT];
    double shadow_times[SCENE_SHADOW_LIMIT];
    Scene3dShaderProgram* shader_programs;
    size_t shader_program_count, shader_program_capacity;
    // Old and replacement fields coexist until the new projection commits.
    Scene3dSimulation* simulations[2 * SCENE_SIMULATION_LIMIT];
    unsigned simulation_count;
    NativeGlResource fullscreen_buffer, fullscreen_triangle; // one full-screen triangle for every pass
    NativeGlResource skeleton_program, skeleton_buffer, skeleton_vertices;
    Scene3dProjection projection;
    Scene3dDrivenPoses driven_poses;
    Scene3dInstanceStream* instance_streams;
    unsigned instance_stream_count;
    uint64_t driven_revision, drawn_driven_revision;
    double drawn_uv_time;
    bool uv_animated;
    Scene3dRuntime* runtime;
    Scene3dAnimationState* animation;
    uint64_t animated_generation;
    Scene3dPhysics* physics;
    Scene3dNavigation* navigation;
    Scene3dParticles *particles;
    Scene3dAudio* audio;
    uint64_t physical_generation, particle_generation;
    ImageSurface* snapshot;
    // a composited frame publishes `published` and leaves the snapshot's pixels unread until a CPU
    // consumer asks (Radiant_Design_GPU_Compositor C4)
    NativeGlResource published;
    bool snapshot_pending;
    uint32_t mutation_epoch;
    uint64_t source_key, appearance_key, transform_key, projection_generation, snapshot_generation;
    uint32_t source_generation;
    float width, height, scale;
    Scene3dStats stats;
    char diagnostic[2048];
};
static const char* scene3d_admit_services(void* owner);
static const char* scene3d_sample_services(void* owner, double time);
static void scene3d_audio_poll(void* owner, double now_ms);
// The journal lends weak node identities for one observation interval.
static constexpr unsigned SCENE3D_SOURCE_WRITES = 1024;
struct Scene3dRegistry : DomDocumentResourceData {
    DomDocument* document;
    Scene3dEntry* entries;
    unsigned count;
    uint64_t navigation_sequence, physics_sequence;
    uint32_t source_epoch_start, source_epoch_end, camera_epoch_start, attribute_epoch_start;
    DomNodeRef attribute_writes[SCENE3D_SOURCE_WRITES];
    double clock_anchor_ms, clock_anchor_scheduler;
    bool clock_anchor_valid, clock_anchor_virtual;
};
// build-only references never survive projection; IDs and GPU payloads are copied.
struct Scene3dDefinition {
    DomElement* source;
    Scene3dBranch* owner;
    char id[128];
    unsigned subtree_end;
    Scene3dGeometrySource* geometry_source;
    Scene3dGeometry* geometries[SCENE_TOPOLOGY_COUNT];
    Scene3dMaterial* material;
    Scene3dTextureState* texture_state;
    Scene3dResourceSlot* staged_variants[2];
    Scene3dDrawStorage* texture_staging;
    Scene3dInlineTexture* inline_texture;
    const Scene3dInlineTexture* reuse_inline_texture;
    bool reuse_texture_variants;
    // a texture uploads once per color space it is read in: sRGB for colors, linear for data maps
    NativeGlResource texture, linear_texture;
    uint64_t texture_hash;
    bool texture_alpha;
    bool thumbnail_skip, hidden;
    Scene3dSharedDefinition* resident;
    Scene3dDefinition* next_borrow;
};
struct Scene3dDefinitionRef {
    const char* id;
    DomElement* source;
    Scene3dDefinition* definition;
};
struct Scene3dStagedShader {
    Scene3dShader* resident;
    Scene3dShader copy;
    Scene3dStagedShader* next;
};
static void scene3d_destroy_index_map(Scene3dEntry* entry, Scene3dIndexBufferMap& indices);

struct Scene3dBuild {
    Scene3dEntry* entry;
    UiContext* ui;
    DomElement* root;
    Scene3dDefinition* definitions;
    unsigned definition_count;
    lam::Own<hashmap> upload_images;
    TypedHashMap<Scene3dDefinitionRef, HashMapCStrMemberKeyOps<Scene3dDefinitionRef, &Scene3dDefinitionRef::id>> by_id;
    TypedHashMap<Scene3dDefinitionRef, HashMapPointerMemberKeyOps<Scene3dDefinitionRef, &Scene3dDefinitionRef::source>> by_node;
    const char* camera;
    const char* environment; // the id of the environment that lights the scene
    unsigned char layer, picture; // the content's layer, and its picture when that is SCENE_LAYER_PICTURE
    DomElement* mesh_source;
    Scene3dLodBranch* lod;
    Scene3dObjectPose* pose;
    bool model_thumbnail;
    bool patching, needs_compile;
    Scene3dDrawStorage* draws;
    Scene3dBranch* branch;
    Scene3dDrawStorage* asset_storage;
    Scene3dAssetBatch* staged_assets;
    Scene3dIndexBufferMap staged_indices;
    Scene3dGeometry* index_pending;
    unsigned index_uploads;
    Scene3dUnitBindingMap staged_units;
    Scene3dDefinition* borrowed;
    Scene3dStagedShader* staged_shaders;
    Pool* lookup_pool;
    const Scene3dIdMap *entering, *leaving;
    const Scene3dMaterialEdits* material_edits;

    Pool* asset_pool() const {
        return asset_storage ? asset_storage->pool : entry->projection.pool;
    }

    Pool* draw_pool() const {
        return draws ? draws->pool : entry->projection.pool;
    }

    ImageSurface* texture_image(const char* source, unsigned raster_limit) {
        // local base levels and authored mips share decoded pixels during upload.
        // the projection retains only GPU textures. Keep live network requests on the UI cache.
        DomDocument* doc = root->doc;
        if (!doc) return nullptr;
        if (strncmp(source, "data:", 5) && (radiant_url_is_http(source) || radiant_url_is_http(doc->url)))
            return load_document_image(doc, ui, source, raster_limit);
        return load_document_image_resource(doc, &upload_images, source, raster_limit);
    }

    ~Scene3dBuild() {
        if (upload_images) image_resource_cache_cleanup(&upload_images);
        by_node.destroy();
        by_id.destroy();
        scene3d_destroy_index_map(entry, staged_indices);
        staged_units.destroy();
        mem_free(definitions);
    }
};
static bool scene3d_world(Scene3dEntry* entry, DomElement* node, Scene3dMatrix* world, bool* visible,
                          bool authored = false);
// simulation passes set uniforms ahead of the drawing code that defines this
static bool scene3d_uniform(Scene3dEntry* entry, NativeGlResource program, const char* name, const float* values,
                            unsigned components, unsigned count);

static void scene3d_retire_snapshot(Scene3dEntry* entry) {
    image_surface_bump_generation(entry->snapshot);
    image_surface_snapshot_release(entry->snapshot);
    entry->snapshot = nullptr;
    entry->snapshot_pending = false;
}

static bool scene3d_fail(Scene3dEntry* entry, const char* message) {
    str_copy(entry->diagnostic, sizeof(entry->diagnostic), message, strlen(message));
    log_error("scene3d projection: %s", message);
    return false;
}

static Scene3dDrawStorage* scene3d_shared_asset_storage(Scene3dBuild* build) {
    if (!build->staged_assets) {
        Pool* pool = mem_pool_create((MemContext*)build->root->doc->services.mem_ctx,
                                     MEM_ROLE_RENDER, "scene3d.shared_uploads");
        auto* batch = pool ? (Scene3dAssetBatch*)pool_calloc(pool, sizeof(Scene3dAssetBatch)) : nullptr;
        if (!batch) {
            mem_pool_destroy(pool);
            scene3d_fail(build->entry, "shared asset staging allocation failed");
            return nullptr;
        }
        batch->storage.pool = pool;
        build->staged_assets = batch;
    }
    return &build->staged_assets->storage;
}

struct Scene3dAssetScope {
    Scene3dBuild* build;
    Scene3dDrawStorage* previous;
    bool valid;

    Scene3dAssetScope(Scene3dBuild* build, Scene3dDefinition* definition, Scene3dDrawStorage* staging = nullptr)
        : build(build), previous(build->asset_storage) {
        build->asset_storage = definition->resident ? scene3d_shared_asset_storage(build)
            : staging ? staging : definition->owner ? &definition->owner->draws : nullptr;
        valid = !definition->resident || build->asset_storage;
    }
    ~Scene3dAssetScope() { build->asset_storage = previous; }
    explicit operator bool() const { return valid; }
};
bool scene3d_tag(DomElement* node, const char* tag) {
    return strcmp(node->local_name(), tag) == 0;
}
static bool scene3d_pose_attribute(const char* name) {
    return !strcmp(name, "position") || !strcmp(name, "rotation") ||
        !strcmp(name, "quaternion") || !strcmp(name, "scale") || !strcmp(name, "visible");
}

static bool scene3d_camera_lens_attribute(const char* name) {
    return !strcmp(name, "target") || !strcmp(name, "up") ||
        !strcmp(name, "type") || !strcmp(name, "fov") || !strcmp(name, "near") ||
        !strcmp(name, "far") || !strcmp(name, "aspect") || !strcmp(name, "view_height");
}

static bool scene3d_inspection_attribute(const char* name) {
    return !strcmp(name, "wireframe") || !strcmp(name, "show-skeleton") || !strcmp(name, "sort-layers");
}

bool scene3d_is_inner_paint_attribute(DomElement* element, const char* name) {
    // A replaced scene's inner native nodes have no layout boxes. CSS selector
    // and attr() dependencies still take the ordinary mutation path.
    bool pose = scene3d_pose_attribute(name);
    bool camera = pose || scene3d_camera_lens_attribute(name);
    bool color = !strcmp(name, "color");
    if (scene3d_inspection_attribute(name) && element->tag() == MARKUP_NAME_SCENE3D) return true;
    if (!camera && !color) return false;
    const char* tag = element->local_name();
    if (!tag || !((pose && (!strcmp(tag, "group") || !strcmp(tag, "mesh"))) ||
            (camera && !strcmp(tag, "camera")) || (color && !strcmp(tag, "material")))) return false;
    for (DomElement* parent = dom_parent_element(element); parent; parent = dom_parent_element(parent)) {
        if (parent->tag() == MARKUP_NAME_SCENE3D) return true;
    }
    return false;
}
ItemReader scene3d_value(DomElement* node, const char* key) {
    Element* backing = dom_element_backing(node);
    return backing ? ElementReader(backing).get_attr(key) : ItemReader();
}
// DOM attributes are strings; parse structured values for the duration of their consumer.
struct Scene3dObjectValue {
    Pool* pool = nullptr;
    ItemReader value;
    Scene3dObjectValue(DomElement* node, const char* key) : value(scene3d_value(node, key)) {
        if (!value.isString()) return;
        const String* text = value.asString();
        if (text->len > 16 * 1024 * 1024 || strlen(text->chars) != text->len) return;
        pool = pool_create();
        Input* input = pool ? Input::create(pool) : nullptr;
        if (!input) return;
        bool valid = false;
        Item parsed = parse_json_to_item_strict(input, text->chars, &valid);
        if (valid && get_type_id(parsed) == LMD_TYPE_MAP) value = ItemReader(parsed.to_const());
    }
    ~Scene3dObjectValue() { if (pool) pool_destroy(pool); }
};
bool scene3d_present(DomElement* node, const char* key) {
    return node->has_attribute(key) || !scene3d_value(node, key).isNull();
}
// dom_layer_note_mutation advances layer_generation on a mutated node and every ancestor, so the
// root's generation moves exactly when its subtree does; a page's own HUD writes leave it alone.
bool scene3d_source_unchanged(DomElement* root, uint32_t* epoch, uint32_t generation) {
    if (*epoch == root->doc->mutation_epoch)
        return true;
    if (*epoch == DOM_MUTATION_EPOCH_UNSTAMPED || generation != root->layer_generation)
        return false;
    *epoch = root->doc->mutation_epoch;
    return true;
}
// source collectors share one bounded walk and choose their own subtree boundaries.
bool scene3d_visit(DomElement* root, Scene3dVisitor visitor, void* context) {
    if (!root || !visitor) return false;
    DomNode* node = root; unsigned depth = 0, count = 0;
    while (node) {
        if (node->is_element()) {
            if (depth > 64 || ++count > SCENE3D_NODE_LIMIT) return false;
            auto action = visitor(node->as_element(), context);
            if (action == SCENE3D_VISIT_ERROR) return false;
            if (action == SCENE3D_VISIT_CHILDREN && node->as_element()->first_child) {
                node = node->as_element()->first_child; depth++; continue;
            }
        }
        while (node != root && !node->next_sibling) { node = node->parent; depth--; }
        if (node == root) break;
        node = node->next_sibling;
    }
    return true;
}
bool scene3d_camera_targets(DomElement* node, const Scene3dMatrix& parent, const Scene3dMatrix& world,
                            Scene3dVec* target, Scene3dVec* up) {
    Scene3dVec authored_target, authored_up;
    if (!scene3d_vector(node, "target", {}, &authored_target) || !scene3d_vector(node, "up", {0, 1, 0}, &authored_up)) return false;
    bool aimed = node->has_attribute("target");
    *target = aimed ? scene3d_point(parent, authored_target) : scene3d_point(world, {0, 0, -1});
    *up = aimed ? scene3d_point(parent, authored_up, 0) : scene3d_point(world, {0, 1, 0}, 0);
    return true;
}
// these inputs are read by the pose or frame passes and never change mesh or texture bindings.
static bool scene3d_appearance_attribute(DomElement* node, const char* tag, const char* key, bool root) {
    if (!strcmp(key, "color") || !strcmp(key, "ground-color") || (root && !strcmp(key, "background"))) {
        // the definition pass diagnoses typed non-text values even on unused declarations.
        return (root || !strcmp(tag, "light") || !strcmp(tag, "fog")) &&
               (scene3d_value(node, key).isNull() || scene3d_text(node, key));
    }
    if (root && (!strcmp(key, "exposure") || !strcmp(key, "environment-intensity"))) {
        // DOM text edits can refresh the live exposure inputs. Keep direct
        // edits to packed Mark fields on the projection validation path.
        ItemReader authored = scene3d_value(node, key);
        return authored.isNull() || authored.isString();
    }
    if (!strcmp(key, "intensity") || !strcmp(key, "position") || !strcmp(key, "target") ||
        !strcmp(key, "distance"))
        return !strcmp(tag, "light");
    if (!strcmp(key, "density"))
        return !strcmp(tag, "fog");
    if (!strcmp(key, "visible") && (!strcmp(tag, "group") || !strcmp(tag, "mesh"))) {
        bool visible;
        return scene3d_flag(node, key, true, &visible);
    }
    if (!strcmp(key, "emissive-intensity") && !strcmp(tag, "material")) {
        // materials without draws still pass through full definition validation on invalid input.
        float intensity;
        return scene3d_number(node, key, 1, &intensity) && intensity >= 0;
    }
    if (!strcmp(key, "strength") && !strcmp(tag, "effect")) {
        const char* type = scene3d_text(node, "type");
        return type && !strcmp(type, "bloom");
    }
    return false;
}


// Numeric uniform values can refresh retained materials; binding names, shapes and samplers remain structural.
static int scene3d_uniform_value(ItemReader value, float* values, unsigned capacity, unsigned* count, bool* color);
static bool scene3d_hash_uniforms(DomElement* node, uint64_t* structure, uint64_t* appearance) {
    Scene3dObjectValue object(node, "uniforms");
    ItemReader value = object.value;
    if (value.isNull()) return true;
    if (!value.isMap() || value.asMap().size() > SCENE_SHADER_UNIFORM_LIMIT) return false;
    MapReader map = value.asMap();
    auto entries = map.entries();
    const char* name;
    ItemReader item;
    float numbers[SCENE_SHADER_VALUE_LIMIT];
    while (entries.next(&name, &item)) {
        unsigned count; bool color;
        int kind = scene3d_uniform_value(item, numbers, SCENE_SHADER_VALUE_LIMIT, &count, &color);
        if (kind < 0) return false;
        *structure = hash_djb2_add_extend(*structure, name, strlen(name) + 1);
        *structure = hash_djb2_add_extend(*structure, &kind, sizeof(kind));
        if (kind == 1) {
            *structure = hash_djb2_add_extend(*structure, &count, sizeof(count));
            *appearance = hash_djb2_add_extend(*appearance, numbers, count * sizeof(float));
        } else {
            const char* reference = item.isString() ? item.cstring() : item.asSymbol()->chars;
            if (!reference) return false;
            *structure = hash_djb2_add_extend(*structure, reference, strlen(reference) + 1);
        }
    }
    return true;
}
// Reserve geometrically bounded instance buffers so ordinary count changes retain their GPU bindings.
static unsigned scene3d_instance_capacity(unsigned count) {
    unsigned capacity = 16;
    while (capacity < count) capacity *= 2;
    return capacity;
}
static bool scene3d_instance_stream_capacity(DomElement* node, unsigned minimum, unsigned* capacity) {
    if (!scene3d_present(node, "instance-capacity")) {
        *capacity = scene3d_instance_capacity(minimum);
        return true;
    }
    float value;
    if (!scene3d_number(node, "instance-capacity", 0, &value) ||
        value < minimum || value > SCENE3D_INSTANCE_LIMIT || floorf(value) != value) return false;
    *capacity = (unsigned)value;
    return true;
}
static Scene3dInstanceStream** scene3d_instance_stream_slot(Scene3dEntry* entry, DomNodeRef source) {
    auto** slot = &entry->instance_streams;
    while (*slot && dom_node_ref_identity_compare((*slot)->source, source)) slot = &(*slot)->next;
    return slot;
}
static void scene3d_instance_stream_release(Scene3dEntry* entry, Scene3dInstanceStream** slot) {
    auto* stream = *slot;
    *slot = stream->next;
    mem_free(stream->values);
    mem_free(stream);
    --entry->instance_stream_count;
}
static bool scene3d_has_instance_data(DomElement* node) {
    Scene3dObjectValue object(node, "instance-data");
    return object.value.isMap() && object.value.asMap().size() != 0;
}
// Instance layout stays structural, while value edits update retained buffers.
static bool scene3d_hash_instance_data(DomElement* node, uint64_t* structure, uint64_t* appearance) {
    Scene3dObjectValue object(node, "instance-data");
    ItemReader value = object.value;
    if (value.isNull()) return true;
    if (!value.isMap() || value.asMap().size() > SCENE_INSTANCE_DATA_LIMIT) return false;
    MapReader map = value.asMap();
    auto entries = map.entries();
    const char* name;
    ItemReader item;
    while (entries.next(&name, &item)) {
        if (!item.isArray()) return false;
        int64_t length = item.asArray().length();
        if (scene3d_present(node, "instance-count")) {
            float count;
            if (!scene3d_number(node, "instance-count", 1, &count) || count < 1 ||
                count > SCENE3D_INSTANCE_LIMIT || floorf(count) != count || length < (int64_t)count ||
                length > 4 * (int64_t)count || length % (int64_t)count) return false;
            length /= (int64_t)count;
        }
        *structure = hash_djb2_add_extend(*structure, name, strlen(name) + 1);
        *structure = hash_djb2_add_extend(*structure, &length, sizeof(length));
    }
    const char* text = node->get_attribute("instance-data");
    if (text) *appearance = hash_djb2_add_extend(*appearance, text, strlen(text) + 1);
    else {
        Item item = scene3d_value(node, "instance-data").item();
        *appearance = hash_djb2_add_extend(*appearance, &item.item, sizeof(item.item));
    }
    return true;
}
struct Scene3dSourceAttributeHash {
    StringBuf* number_text = nullptr;

    ~Scene3dSourceAttributeHash() { if (number_text) stringbuf_free(number_text); }

    static uint64_t add_text(uint64_t hash, const char* text) {
        size_t bytes = strlen(text) + 1;
        // embedded images and serialized geometry are bulk payloads, even in a single attribute.
        if (bytes >= 256) {
            uint64_t digest = hashmap_xxhash3(text, bytes, bytes, 0);
            return hash_djb2_add_extend(hash, &digest, sizeof(digest));
        }
        return hash_djb2_add_extend(hash, text, bytes);
    }

    uint64_t add(uint64_t hash, DomElement* element, const char* key) {
        Element* backing = dom_element_backing(element);
        if (backing && !element->has_recorded_attributes() && !dom_attribute_is_internal(key)) {
            const ShapeEntry* field = markup_attribute_field((const TypeMap*)backing->type, key);
            if (field && !field->ns) {
                Item value = map_shape_field_to_item(backing->data, field);
                if (const String* text = value.get_safe_string())
                    return add_text(hash, text->chars);
                ItemReader scalar(value.to_const());
                if (!scalar.isNumber() || scalar.getType() == LMD_TYPE_COMPLEX) {
                    // keep Mark lookup semantics for compound values, including spread attributes.
                    Item authored = scene3d_value(element, key).item();
                    return hash_djb2_add_extend(hash, &authored.item, sizeof(authored.item));
                }
                if (element->storage_owner()) {
                    // hash the same lexical bytes as the DOM getter without interning them.
                    if (scalar.getType() == LMD_TYPE_INT) {
                        char text[PRINT_INT_VALUE_CHARS_CAP];
                        size_t length = print_int_value_chars(text, lambda_int_item_value(value));
                        if (length) return hash_djb2_add_extend(hash, text, length + 1);
                    }
                    if (!number_text) number_text = stringbuf_new(element->storage_pool());
                    if (number_text) {
                        stringbuf_reset(number_text);
                        format_number(number_text, value);
                        return add_text(hash, number_text->str->chars);
                    }
                }
            }
        }
        const char* text = element->get_attribute(key);
        if (text) return add_text(hash, text);
        Item value = scene3d_value(element, key).item();
        return hash_djb2_add_extend(hash, &value.item, sizeof(value.item));
    }
};

// camera view attributes affect only the main pass. Appearance edits refresh draw records in place.
static bool scene3d_hash_source(DomNode* node, uint64_t* hash, unsigned* count, unsigned depth,
                               bool projection, Scene3dSourceKeys* keys, Scene3dSourceAttributeHash& values, bool shallow = false) {
    // navigation owns its own validation/cache; its edits do not replace GPU resources.
    if (projection && node->is_element() &&
        (scene3d_navigation_tag(node->as_element()) || scene3d_audio_tag(node->as_element())))
        return true;
    if (depth > 64 || ++*count > SCENE3D_NODE_LIMIT)
        return false;
    if (projection)
        *hash = dom_node_ref_identity_hash(dom_node_ref(node), *hash, 0);
    if (node->is_element()) {
        DomElement* element = node->as_element();
        const char* tag = element->local_name();
        *hash = hash_djb2_add_extend(*hash, tag, strlen(tag) + 1);
        bool camera = scene3d_tag(element, "camera");
        bool appearance_started = false, transforms_started = false;
        bool object_pose = keys && (!strcmp(tag, "group") || !strcmp(tag, "mesh"));
        int attributes = 0;
        const char** names = element->attribute_names(&attributes);
        for (int i = 0; i < attributes; i++) {
            const char* key = names[i];
            if (projection && !strncmp(key, "audio_", 6)) continue;
            if (projection && depth == 0 && scene3d_inspection_attribute(key)) continue;
            if (camera && (scene3d_pose_attribute(key) || scene3d_camera_lens_attribute(key))) continue;
            uint64_t* destination = hash;
            if (keys && !strcmp(key, "instance-count") && !strcmp(tag, "mesh") &&
                scene3d_has_instance_data(element)) {
                float number;
                if (!scene3d_number(element, key, 1, &number) || number < 1 ||
                    number > SCENE3D_INSTANCE_LIMIT || floorf(number) != number) return false;
                unsigned count = (unsigned)number, capacity;
                if (!scene3d_instance_stream_capacity(element, count, &capacity)) return false;
                *hash = hash_djb2_add_extend(*hash, key, strlen(key) + 1);
                *hash = hash_djb2_add_extend(*hash, &capacity, sizeof(capacity));
                if (!appearance_started) {
                    keys->appearance = dom_node_ref_identity_hash(dom_node_ref(node), keys->appearance, 0);
                    appearance_started = true;
                }
                keys->appearance = hash_djb2_add_extend(keys->appearance, &count, sizeof(count));
                continue;
            }
            if (keys && !strcmp(key, "instance-data") && !strcmp(tag, "mesh")) {
                if (!appearance_started) {
                    keys->appearance = dom_node_ref_identity_hash(dom_node_ref(node), keys->appearance, 0);
                    appearance_started = true;
                }
                *hash = hash_djb2_add_extend(*hash, key, strlen(key) + 1);
                if (!scene3d_hash_instance_data(element, hash, &keys->appearance)) return false;
                continue;
            }
            if (keys && !strcmp(key, "uniforms") &&
                (!strcmp(tag, "material") || !strcmp(tag, "effect") || !strcmp(tag, "simulation"))) {
                if (!appearance_started) {
                    keys->appearance = dom_node_ref_identity_hash(dom_node_ref(node), keys->appearance, 0);
                    appearance_started = true;
                }
                *hash = hash_djb2_add_extend(*hash, key, strlen(key) + 1);
                if (!scene3d_hash_uniforms(element, hash, &keys->appearance)) return false;
                continue;
            }
            if (keys && scene3d_appearance_attribute(element, tag, key, !depth)) {
                if (!appearance_started) {
                    keys->appearance = dom_node_ref_identity_hash(dom_node_ref(node), keys->appearance, 0);
                    appearance_started = true;
                }
                destination = &keys->appearance;
            } else if (object_pose && strcmp(key, "visible") && scene3d_pose_attribute(key)) {
                if (!transforms_started) {
                    keys->transforms = dom_node_ref_identity_hash(dom_node_ref(node), keys->transforms, 0);
                    transforms_started = true;
                }
                destination = &keys->transforms;
            }
            *destination = hash_djb2_add_extend(*destination, key, strlen(key) + 1);
            *destination = values.add(*destination, element, key);
        }
    } else if (node->is_text() && node->as_text()->native_string) {
        String* text = node->as_text()->native_string;
        *hash = hash_djb2_add_extend(*hash, text->chars, text->len + 1);
    }
    if (!shallow && node->is_element())
        for (DomNode* child = node->as_element()->first_child; child; child = child->next_sibling)
            if (!scene3d_hash_source(child, hash, count, depth + 1, projection, keys, values))
                return false;
    const uint8_t end = 0xff;
    *hash = hash_djb2_add_extend(*hash, &end, sizeof(end));
    return true;
}
bool scene3d_source_key(DomNode* node, uint64_t* hash, unsigned* count, unsigned depth, bool projection) {
    Scene3dSourceAttributeHash values;
    return scene3d_hash_source(node, hash, count, depth, projection, nullptr, values);
}
const char* scene3d_text(DomElement* node, const char* key) {
    ItemReader value = scene3d_value(node, key);
    // dom text conversion does not widen the scene schema's string/symbol lane.
    if (!value.isNull() && !value.isString() && !value.isSymbol())
        return nullptr;
    const char* text = node->get_attribute(key);
    if (text)
        return text;
    // element attributes may be symbols as in type:'perspective'; DOM strings alone omit them.
    return value.isSymbol() ? value.asSymbol()->chars : nullptr;
}
bool scene3d_counter_text(const char *text, size_t length, uint64_t *result) {
    const char *end = nullptr;
    uint64_t parsed;
    if (!text || !result || !length || text[0] < '0' || text[0] > '9' || !str_to_uint64(text, length, &parsed, &end) ||
        end != text + length)
        return false;
    *result = parsed;
    return true;
}
const char* scene3d_command_name(ItemReader value) {
    const char* text = value.isString()   ? value.asString()->chars
                       : value.isSymbol() ? value.asSymbol()->chars
                                          : nullptr;
    size_t length = value.isString() ? value.asString()->len : value.isSymbol() ? value.asSymbol()->len : 0;
    return text && length && length < 128 && !memchr(text, 0, length) ? text : nullptr;
}
bool scene3d_counter(ItemReader value, uint64_t* result) {
    if (!result) {
        return false;
    }
    if (value.isUInt64()) {
        *result = value.asUInt64();
        return true;
    }
    if (value.isInt() && value.asInt() >= 0) {
        *result = (uint64_t)value.asInt();
        return true;
    }
    // S4.9.1: u64 identities return from JavaScript as exact BigInts (Lambda integer).
    if (value.getType() == LMD_TYPE_DECIMAL && value.item().get_decimal()->storage_kind == DECIMAL_BIGINT) {
        return decimal_to_uint64_exact(value.item(), result);
    }
    if (value.isString()) {
        auto* text = value.asString();
        return scene3d_counter_text(text->chars, text->len, result);
    }
    return false;
}
static bool scene3d_scalar(ItemReader value, float* result) {
    double number;
    // asFloat is a typed accessor: integers and decimals need the shared numeric promotion.
    if (!item_try_to_double(value.item(), &number))
        return false;
    *result = (float)number;
    return isfinite(*result);
}
bool scene3d_real(DomElement* node, const char* key, double fallback, double* result) {
    const char* text = node->get_attribute(key);
    if (text) {
        char* end;
        double value = strtod(text, &end);
        if (end == text || *str_skip_ascii_space(end) || !isfinite(value))
            return false;
        *result = value;
        return true;
    }
    ItemReader value = scene3d_value(node, key);
    if (value.isNull()) {
        *result = fallback;
        return true;
    }
    return item_try_to_double(value.item(), result) && isfinite(*result);
}
bool scene3d_number(DomElement* node, const char* key, float fallback, float* result) {
    double number;
    if (!scene3d_real(node, key, fallback, &number))
        return false;
    *result = (float)number;
    return isfinite(*result);
}
bool scene3d_flag(DomElement* node, const char* key, bool fallback, bool* result) {
    const char* text = node->get_attribute(key);
    if (text) {
        if (!strcmp(text, "true") || !strcmp(text, "1")) {
            *result = true;
            return true;
        }
        if (!strcmp(text, "false") || !strcmp(text, "0")) {
            *result = false;
            return true;
        }
        return false;
    }
    ItemReader value = scene3d_value(node, key);
    if (value.isNull()) {
        *result = fallback;
        return true;
    }
    if (!value.isBool())
        return false;
    *result = value.asBool();
    return true;
}
template<typename Number>
static bool scene3d_copy_packed_numbers(const Number* source, float* output, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        output[i] = (float)source[i];
        if (!isfinite(output[i]))
            return false;
    }
    return true;
}

static bool scene3d_copy_components(const char* text, ItemReader value, float* data, unsigned count) {
    if (text) {
        const char* cursor = text;
        for (unsigned i = 0; i < count; i++) {
            double number;
            if (str_next_double(&cursor, &number) != 1)
                return false;
            data[i] = (float)number;
            if (!isfinite(data[i]))
                return false;
        }
        double extra;
        return str_next_double(&cursor, &extra) == 0;
    }
    ArrayReader array = value.asArray();
    if (!value.isArray() || array.length() != count)
        return false;
    // read flat floating-point uploads directly. ArrayReader still handles other lanes and strided views.
    if (value.asItem<LMD_TYPE_ARRAY_NUM>()) {
        const ArrayNum* packed = value.item().array_num;
        if (!packed->is_ndim && !packed->is_view) {
            if (packed->get_elem_type() == ELEM_FLOAT64)
                return scene3d_copy_packed_numbers(packed->float_items, data, count);
            if (packed->get_elem_type() == ELEM_FLOAT32)
                return scene3d_copy_packed_numbers((const float*)packed->data, data, count);
        }
    }
    for (unsigned i = 0; i < count; i++)
        if (!scene3d_scalar(array.get(i), &data[i]))
            return false;
    return true;
}

bool scene3d_numbers(DomElement* node, const char* key, Pool* pool, float** values, unsigned* count, unsigned limit) {
    *values = nullptr;
    *count = 0;
    const char* text = node->get_attribute(key);
    ItemReader value = scene3d_value(node, key);
    if (!text && value.isNull())
        return true;
    if (!text && !value.isArray())
        return false;
    unsigned length = 0;
    if (text) {
        const char* cursor = text;
        double number;
        int status;
        while ((status = str_next_double(&cursor, &number)) == 1)
            if (!isfinite((float)number) || ++length > limit)
                return false;
        if (status < 0)
            return false;
    } else {
        int64_t n = value.asArray().length();
        if (n < 0 || (uint64_t)n > limit)
            return false;
        length = (unsigned)n;
    }
    if (!length)
        return true;
    float* data = (float*)pool_alloc(pool, length * sizeof(float));
    if (!data)
        return false;
    if (!scene3d_copy_components(text, value, data, length)) {
        pool_free(pool, data);
        return false;
    }
    *values = data;
    *count = length;
    return true;
}
bool scene3d_components(DomElement* node, const char* key, float* data, unsigned count, bool* present) {
    const char* text = node->get_attribute(key);
    ItemReader value = scene3d_value(node, key);
    *present = text || !value.isNull();
    return !*present || scene3d_copy_components(text, value, data, count);
}
bool scene3d_vector(DomElement* node, const char* key, Scene3dVec fallback, Scene3dVec* result) {
    float data[3];
    bool present;
    if (!scene3d_components(node, key, data, 3, &present))
        return false;
    *result = present ? Scene3dVec{data[0], data[1], data[2]} : fallback;
    return true;
}
static Scene3dEntry* scene3d_entry(DomElement* root, bool create);

static const Scene3dDrivenPose* scene3d_driven_pose(const Scene3dEntry* entry, DomElement* node) {
    if (!entry || !entry->driven_poses.initialized()) return nullptr;
    Scene3dDrivenPose key = {};
    key.source = dom_node_ref(node);
    return entry->driven_poses.get(key);
}

static bool scene3d_local(DomElement* node, Scene3dMatrix* matrix, Scene3dAnimationState* animation = nullptr,
                          const Scene3dDrivenPose* driven = nullptr) {
    bool authored_matrix;
    if (!scene3d_components(node, "matrix", matrix->v, 16, &authored_matrix))
        return false;
    if (authored_matrix) {
        if (node->has_attribute("position") || node->has_attribute("rotation") || node->has_attribute("quaternion") ||
            node->has_attribute("scale"))
            return false;
        Scene3dMatrix inverse;
        return scene3d_inverse_affine(*matrix, &inverse);
    }
    Scene3dVec position, rotation, scale;
    if (driven && driven->values[7] != 0) {
        const float* numbers = driven->values;
        position = {numbers[4], numbers[5], numbers[6]};
        scale = {numbers[7], numbers[7], numbers[7]};
    } else if (!scene3d_vector(node, "position", {}, &position) ||
               !scene3d_vector(node, "scale", {1, 1, 1}, &scale)) {
        return false;
    }
    if ((!driven && !scene3d_vector(node, "rotation", {}, &rotation)) ||
        scale.x == 0 || scale.y == 0 || scale.z == 0)
        return false;
    AnimationValue value = {};
    if (scene3d_animation_value(animation, node, "position", &value))
        position = {(float)value.numbers[0], (float)value.numbers[1], (float)value.numbers[2]};
    if (scene3d_animation_value(animation, node, "scale", &value))
        scale = {(float)value.numbers[0], (float)value.numbers[1], (float)value.numbers[2]};
    if (scale.x == 0 || scale.y == 0 || scale.z == 0)
        return false;
    bool quaternion;
    float q[4];
    if (driven) {
        memcpy(q, driven->values, sizeof(q));
        quaternion = true;
    } else if (!scene3d_components(node, "quaternion", q, 4, &quaternion)) {
        return false;
    }
    bool animated_quaternion = scene3d_animation_value(animation, node, "quaternion", &value);
    if (quaternion || animated_quaternion) {
        if (!animated_quaternion)
            for (unsigned i = 0; i < 4; i++)
                value.numbers[i] = q[i];
        double rotation_matrix[16];
        if (!animation_quaternion_matrix(value.numbers, rotation_matrix))
            return false;
        *matrix = scene3d_rotation_matrix(rotation_matrix, position, scale);
    } else
        *matrix = scene3d_transform(position, rotation, scale);
    return true;
}
static bool scene3d_animated_flag(Scene3dAnimationState* animation, DomElement* node, bool* visible) {
    if (!scene3d_flag(node, "visible", true, visible))
        return false;
    AnimationValue value = {};
    if (scene3d_animation_value(animation, node, "visible", &value))
        *visible = value.numbers[0] != 0;
    return true;
}
static bool scene3d_animated_number(Scene3dEntry* entry, DomElement* node, const char* key, float fallback,
                                    float* number) {
    if (!scene3d_number(node, key, fallback, number))
        return false;
    AnimationValue value = {};
    if (scene3d_animation_value(entry->animation, node, key, &value))
        *number = (float)value.numbers[0];
    return isfinite(*number);
}
static bool scene3d_animated_color(Scene3dEntry* entry, DomElement* node, float color[4], const char* key = "color",
                                   const char* fallback = "#ffffff") {
    if (!scene3d_color(node, key, fallback, color))
        return false;
    AnimationValue value = {};
    if (scene3d_animation_value(entry->animation, node, key, &value))
        for (unsigned c = 0; c < 3; c++)
            color[c] = (float)value.numbers[c];
    return isfinite(color[0]) && isfinite(color[1]) && isfinite(color[2]);
}
float scene3d_linear(float value) {
    return value <= .04045f ? value / 12.92f : powf((value + .055f) / 1.055f, 2.4f);
}
bool scene3d_color(DomElement* node, const char* key, const char* fallback, float color[4]) {
    const char* text = scene3d_text(node, key);
    if (!text)
        text = fallback;
    if (!strcmp(text, "transparent")) {
        memset(color, 0, sizeof(float) * 4);
        return true;
    }
    uint8_t r, g, b, a;
    if (!color_parse_hex(text, &r, &g, &b, &a))
        return false;
    color[0] = scene3d_linear(r / 255.0f);
    color[1] = scene3d_linear(g / 255.0f);
    color[2] = scene3d_linear(b / 255.0f);
    color[3] = a / 255.0f;
    return true;
}
// 1 for numbers (or a color) written to `values`, 0 for any other text (a texture reference), -1 when malformed
static int scene3d_uniform_value(ItemReader value, float* values, unsigned capacity, unsigned* count, bool* color) {
    *count = 0;
    *color = false;
    if (value.isString() || value.isSymbol()) {
        const char* text = value.isString() ? value.cstring() : value.asSymbol()->chars;
        if (!text || text[0] != '#')
            return 0;
        uint8_t r, g, b, a;
        if (capacity < 3 || !color_parse_hex(text, &r, &g, &b, &a))
            return -1;
        values[0] = scene3d_linear(r / 255.0f);
        values[1] = scene3d_linear(g / 255.0f);
        values[2] = scene3d_linear(b / 255.0f);
        *count = 3;
        *color = true;
        return 1;
    }
    if (value.isArray()) {
        ArrayReader array = value.asArray();
        int64_t length = array.length();
        if (length < 1 || (uint64_t)length > capacity)
            return -1;
        for (int64_t i = 0; i < length; i++)
            if (!scene3d_scalar(array.get(i), &values[i]))
                return -1;
        *count = (unsigned)length;
        return 1;
    }
    if (capacity < 1 || !scene3d_scalar(value, &values[0]))
        return -1;
    *count = 1;
    return 1;
}
bool scene3d_uniform_numbers(DomElement* material, const char* name, float* values, unsigned capacity, unsigned* count,
                             bool* color) {
    Scene3dObjectValue object(material, "uniforms");
    ItemReader uniforms = object.value;
    if (!uniforms.isMap() || !uniforms.asMap().has(name))
        return false;
    return scene3d_uniform_value(uniforms.asMap().get(name), values, capacity, count, color) == 1;
}
// a GLSL identifier the host prefix does not already declare: a shader material's vertex layout and
// camera, or a simulation pass's grid size and step
static bool scene3d_shader_name(const char* name, unsigned space = 0) {
    static const char* material_names[] = {
        "position",        "normal",          "uv",           "uv1",         "color",
        "tangent",         "instance_matrix", "model_matrix", "view_matrix", "projection_matrix",
        "camera_position", "fragment_color"};
    static const char* simulation_names[] = {"resolution", "delta", "step_time", "fragment_color"};
    static const char* post_names[] = {"color_input", "resolution", "fragment_color", "pass_color", "effect_main",
        "scene_depth", "scene_depth_size", "scene_projection", "scene_inv_projection", "scene_camera_world",
        "scene_camera_position", "scene_half_a", "scene_half_b", "scene_shadow_map", "scene_shadow_matrix",
        "scene_shadow_params", "scene_shadow_size", "scene_shadow_active", "scene_shadow_cascade0",
        "scene_shadow_cascade1", "scene_shadow_cascade2", "scene_shadow_cascade3", "scene_shadow_matrices",
        "scene_shadow_ranges", "scene_shadow_count", "scene_view", "scene_history",
        "scene_history_valid", "scene_sample_index", "scene_previous_depth", "scene_previous_projection",
        "scene_previous_inv_projection", "scene_previous_view", "scene_previous_camera_world"};
    size_t length = name ? strlen(name) : 0;
    if (!length || length >= SCENE_SHADER_NAME_LIMIT || !strncmp(name, "gl_", 3) || isdigit((unsigned char)name[0]))
        return false;
    for (size_t i = 0; i < length; i++)
        if (!isalnum((unsigned char)name[i]) && name[i] != '_')
            return false;
    const char* const* reserved = space == 2 ? post_names : space == 1 ? simulation_names : material_names;
    unsigned reserved_count = space == 2   ? sizeof(post_names) / sizeof(*post_names)
                              : space == 1 ? sizeof(simulation_names) / sizeof(*simulation_names)
                                           : sizeof(material_names) / sizeof(*material_names);
    for (unsigned i = 0; i < reserved_count; i++)
        if (!strcmp(name, reserved[i]))
            return false;
    return true;
}
// the host names of a shader's shadow input: one single-map light, or (SH10) one light's cascades
static const char* scene3d_shader_shadow_names[] = {
    "scene_shadow_map", "scene_shadow_matrix", "scene_shadow_params", "scene_shadow_size", "scene_shadow_active"};
static const char* scene3d_shader_cascade_names[] = {
    "scene_shadow_cascade0", "scene_shadow_cascade1", "scene_shadow_cascade2", "scene_shadow_cascade3",
    "scene_shadow_matrices", "scene_shadow_ranges", "scene_shadow_params", "scene_shadow_size",
    "scene_shadow_active", "scene_shadow_count"};
static bool scene3d_shader_shadow_name(const char* name) {
    for (const char* reserved : scene3d_shader_shadow_names)
        if (!strcmp(name, reserved)) return true;
    for (const char* reserved : scene3d_shader_cascade_names)
        if (!strcmp(name, reserved)) return true;
    return false;
}
// a declared shadow input's GL type: comparison samplers, a matrix, per-cascade arrays of up to four
// (compilers report an array only up to its last index read), and scalars
static bool scene3d_shader_shadow_type(const char* name, unsigned type, int size) {
    if (!strcmp(name, "scene_shadow_map") || !strncmp(name, "scene_shadow_cascade", 20))
        return type == 0x8B62 && size == 1;
    if (!strcmp(name, "scene_shadow_matrices")) return type == 0x8B5C && size >= 1 && size <= 4;
    if (!strcmp(name, "scene_shadow_ranges")) return type == 0x8B52 && size >= 1 && size <= 4;
    if (!strcmp(name, "scene_shadow_matrix")) return type == 0x8B5C && size == 1;
    if (!strcmp(name, "scene_shadow_params")) return type == 0x8B52 && size == 1;
    return type == 0x1406 && size == 1;
}
// SH10: `shadow-input` is true for the first single-map directional shadow, or 'cascaded' for the
// first directional light with two or more cascades
static bool scene3d_shadow_input(DomElement* node, bool* input, bool* cascades) {
    const char* text = scene3d_text(node, "shadow-input");
    *cascades = text && !strcmp(text, "cascaded");
    if (*cascades) return *input = true;
    return scene3d_flag(node, "shadow-input", false, input);
}
static bool scene3d_resource(Scene3dBuild* build, NativeGlResource resource, bool private_draw = false,
                             Scene3dResourceSlot** replaceable = nullptr, Scene3dDrawStorage* storage = nullptr) {
    if (!resource.id)
        return scene3d_fail(build->entry, native_gl_diagnostic(build->entry->graphics));
    Scene3dProjection* p = &build->entry->projection;
    Scene3dDrawStorage* draws = storage ? storage : private_draw ? build->draws : build->asset_storage;
    Pool* pool = draws ? draws->pool : p->pool;
    if (replaceable) {
        auto* slot = (Scene3dResourceSlot*)pool_alloc(pool, sizeof(Scene3dResourceSlot));
        if (!slot) {
            native_gl_release(build->entry->graphics, resource);
            return scene3d_fail(build->entry, "resource registry allocation failed");
        }
        auto*& head = draws ? draws->resource_slots : p->resource_slots;
        auto* batch = build->staged_assets;
        if (batch && draws != &batch->storage)
            batch = nullptr;
        *slot = {resource, head, !draws || batch ? &head : nullptr, batch};
        if (head && slot->previous)
            head->previous = &slot->next;
        head = *replaceable = slot;
        if (draws)
            draws->resource_slot_count++;
        return true;
    }
    auto*& resources = draws ? draws->resources : p->resources;
    int& count = draws ? draws->resource_count : p->resource_count;
    int& capacity = draws ? draws->resource_capacity : p->resource_capacity;
    if (!lam::pool_grow_array(pool, &resources, &capacity, count + 1, draws ? 8 : 32)) {
        // failed adoption must release the just-created resource before discarding the projection.
        native_gl_release(build->entry->graphics, resource);
        return scene3d_fail(build->entry, "resource registry allocation failed");
    }
    resources[count++] = resource;
    return true;
}
static Scene3dAssetKind scene3d_asset_kind(const char* tag) {
    if (!strcmp(tag, "geometry")) return SCENE_ASSET_GEOMETRY;
    if (!strcmp(tag, "material")) return SCENE_ASSET_MATERIAL;
    if (!strcmp(tag, "texture")) return SCENE_ASSET_TEXTURE;
    return SCENE_ASSET_NONE;
}

static void scene3d_copy_asset(Scene3dSharedDefinition* asset, const Scene3dDefinition& definition) {
    asset->geometry_source = definition.geometry_source;
    asset->material = definition.material;
    asset->texture_state = definition.texture_state;
    asset->texture_hash = definition.texture_hash;
    asset->texture_alpha = definition.texture_alpha;
    memcpy(asset->geometries, definition.geometries, sizeof(asset->geometries));
}

static Scene3dDefinition* scene3d_borrow_definition(Scene3dBuild* build, const char* name, const char* tag) {
    const Scene3dIdRef key = {name, nullptr};
    if ((build->entering && build->entering->get(key)) || (build->leaving && build->leaving->get(key)))
        return nullptr;
    const auto* record = build->entry->projection.ids.get(key);
    if (!record || !record->asset || record->asset->kind != scene3d_asset_kind(tag))
        return nullptr;
    auto* asset = record->asset;
    if (asset->branch_local) {
        // a new cross-branch binding requires full admission of its owner and consumers.
        build->needs_compile = true;
        return nullptr;
    }
    auto* node = dom_node_ref_validate(build->root->doc, asset->source);
    if (!node || !node->is_element())
        return nullptr;
    auto* borrowed = (Scene3dDefinition*)pool_calloc(build->lookup_pool, sizeof(Scene3dDefinition));
    if (!borrowed)
        return nullptr;
    borrowed->source = node->as_element();
    borrowed->resident = asset;
    borrowed->geometry_source = asset->geometry_source;
    borrowed->material = asset->material;
    borrowed->texture_state = asset->texture_state;
    if (auto* state = borrowed->texture_state) {
        borrowed->linear_texture = state->variants[0];
        borrowed->texture = state->variants[1];
    }
    borrowed->texture_hash = asset->texture_hash;
    borrowed->texture_alpha = asset->texture_alpha;
    memcpy(borrowed->geometries, asset->geometries, sizeof(borrowed->geometries));
    borrowed->next_borrow = build->borrowed;
    build->borrowed = borrowed;
    build->by_id.set({record->name, borrowed->source, borrowed});
    return build->by_id.oom() ? nullptr : borrowed;
}

static Scene3dDefinition* scene3d_definition(Scene3dBuild* build, DomElement* source, const char* reference,
                                             const char* tag) {
    Scene3dDefinitionRef key = {reference, source, nullptr};
    const auto* found = reference ? build->by_id.get(key) : build->by_node.get(key);
    if (!found)
        return build->patching && reference ? scene3d_borrow_definition(build, reference, tag) : nullptr;
    if (!scene3d_tag(found->source, tag))
        return nullptr;
    auto* definition = found->definition;
    if (definition->owner && definition->owner != build->branch) {
        if (build->patching) {
            build->needs_compile = true;
            return nullptr;
        }
        definition->owner->exported_assets = true;
    }
    return definition;
}

static bool scene3d_validate_text_attributes(Scene3dEntry* entry, DomElement* node) {
    // read the authored fields once. Checking every schema key on every node
    // repeatedly searched the same packed shape, even for absent fields.
    const char* text_keys[] = {"id",          "type",        "color",        "background",  "side",
                               "geometry",    "material",    "src",          "camera",      "skeleton",
                               "color-space", "alpha-mode",  "tone-mapping", "environment", "ground-color",
                               "sheen-color", "physics-body"};
    ElementReader backing(dom_element_backing(node));
    auto fields = backing.attrs();
    const char* key;
    ItemReader value;
    Target* ns;
    bool invalid_map = false;
    while (fields.next(&key, &value, &ns)) {
        if (ns || !key || value.isNull() || value.isSymbol() ||
            (value.isString() && node->get_attribute(key)))
            continue;
        for (const char* name : text_keys)
            if (!strcmp(key, name))
                return scene3d_fail(entry, "scene text attribute requires a string or symbol");
        for (const auto& spec : scene3d_map_specs)
            if (!strcmp(key, spec.attribute)) {
                invalid_map = true;
                break;
            }
    }
    return !invalid_map || scene3d_fail(entry, "material texture reference requires a string or symbol");
}

static bool scene3d_read_definition_id(Scene3dEntry* entry, DomElement* node, char (&name)[128]) {
    if (!scene3d_validate_text_attributes(entry, node))
        return false;
    const char* id = scene3d_text(node, "id");
    if (!id)
        return true;
    const size_t length = strlen(id);
    if (!length || length >= sizeof(name))
        return scene3d_fail(entry, "invalid scene ID");
    str_copy(name, sizeof(name), id, length);
    return true;
}

static bool scene3d_valid_child_text(Scene3dEntry* entry, DomNode* child) {
    const auto* text = child->is_text() ? child->as_text()->native_string.get() : nullptr;
    return !text || strspn(text->chars, " \t\r\n") == text->len ||
           scene3d_fail(entry, "scene children must be scene elements");
}

static bool scene3d_collect_definitions(Scene3dBuild* build, DomElement* node, unsigned depth, bool hidden = false) {
    if (depth > 64 || build->definition_count == SCENE3D_NODE_LIMIT)
        return scene3d_fail(build->entry, "scene hierarchy quota exceeded");
    Scene3dDefinition* d = &build->definitions[build->definition_count++];
    d->source = node;
    d->hidden = hidden || scene3d_audio_tag(node) || scene3d_navigation_tag(node);
    // Direct audio declarations sample the scene root through the audio service.
    // Nested audio and simulations can depend on authored branch transforms.
    auto& pose_binding = build->entry->projection.pose_binding;
    if (pose_binding != SCENE_POSE_SERVICES) {
        if (scene3d_tag(node, "motion-controller") || scene3d_tag(node, "physics") ||
            scene3d_tag(node, "rigid-body") || scene3d_tag(node, "particle-emitter") ||
            (scene3d_audio_tag(node) && node->parent != build->root) || scene3d_present(node, "physics") ||
            scene3d_present(node, "physics-body"))
            pose_binding = SCENE_POSE_SERVICES;
        else if (scene3d_tag(node, "skeleton") || scene3d_tag(node, "bone"))
            pose_binding = SCENE_POSE_SKIN;
        else if (pose_binding == SCENE_POSE_NONE && scene3d_tag(node, "environment"))
            pose_binding = SCENE_POSE_ENVIRONMENT;
    }
    if (!scene3d_read_definition_id(build->entry, node, d->id))
        return false;
    Scene3dDefinitionRef definition = {d->id, node, d};
    if (build->by_id.get(definition)) {
        if (d->id[0]) return scene3d_fail(build->entry, "duplicate scene ID");
    } else build->by_id.set(definition);
    build->by_node.set(definition);
    if (build->by_id.oom() || build->by_node.oom())
        return scene3d_fail(build->entry, "definition index allocation failed");
    for (DomNode* child = node->first_child; child; child = child->next_sibling) {
        if (child->is_element()) {
            if (!scene3d_collect_definitions(build, child->as_element(), depth + 1, d->hidden))
                return false;
        } else if (!scene3d_valid_child_text(build->entry, child))
            return false;
    }
    d->subtree_end = build->definition_count;
    return true;
}

// SH9: a buffer geometry's `attributes` map names per-vertex streams of 1–4 floats for shader materials;
// they share locations 8–13 with skin and morph lanes, so those geometries carry none
static bool scene3d_geometry_attributes(Scene3dBuild* build, DomElement* node, Pool* pool,
                                        Scene3dGeometrySource* source) {
    Scene3dObjectValue object(node, "attributes");
    ItemReader authored = object.value;
    if (authored.isNull())
        return true;
    const char* type = scene3d_text(node, "type");
    if (!type || strcmp(type, "buffer") || source->bone_index_count || source->morph_count ||
        !authored.isMap() || authored.asMap().size() > SCENE3D_SHADER_INPUT_LIMIT)
        return scene3d_fail(build->entry,
                            "geometry attributes need a buffer geometry without skin or morph data and at most 6 streams");
    MapReader map = authored.asMap();
    MapReader::EntryIterator entries = map.entries();
    const char* name;
    ItemReader value;
    const int64_t vertices = source->vertex_count;
    while (entries.next(&name, &value)) {
        int64_t length = value.isArray() ? value.asArray().length() : -1;
        if (!scene3d_shader_name(name) || length < vertices || length > 4 * vertices || length % vertices)
            return scene3d_fail(build->entry, "a geometry attribute needs 1 to 4 numbers per vertex under a GLSL name");
        auto& attribute = source->attributes[source->attribute_count++];
        attribute.values = (float*)pool_alloc(pool, length * sizeof(float));
        if (!attribute.values)
            return scene3d_fail(build->entry, "geometry attribute allocation failed");
        for (int64_t i = 0; i < length; i++)
            if (!scene3d_scalar(value.asArray().get(i), &attribute.values[i]))
                return scene3d_fail(build->entry, "invalid geometry attribute value");
        str_copy(attribute.name, sizeof(attribute.name), name, strlen(name));
        attribute.components = (unsigned)(length / vertices);
    }
    return true;
}
static Scene3dGeometrySource* scene3d_geometry_source(Scene3dBuild* build, Scene3dDefinition* definition) {
    if (!definition) {
        scene3d_fail(build->entry, "missing geometry reference");
        return nullptr;
    }
    if (definition->geometry_source)
        return definition->geometry_source;
    Pool* pool = definition->owner ? definition->owner->draws.pool : build->asset_pool();
    auto* source = (Scene3dGeometrySource*)pool_calloc(pool, sizeof(Scene3dGeometrySource));
    if (!source) {
        scene3d_fail(build->entry, "geometry source allocation failed");
        return nullptr;
    }
    char diagnostic[256] = {};
    if (!scene3d_read_geometry(definition->source, pool, source, diagnostic, sizeof(diagnostic),
                               SCENE3D_GEOMETRY_VERTEX_LIMIT, SCENE3D_GEOMETRY_VERTEX_LIMIT * 6,
                               ANIMATION_VALUE_COMPONENT_LIMIT)) {
        scene3d_fail(build->entry, diagnostic);
        return nullptr;
    }
    if (!scene3d_geometry_attributes(build, definition->source, pool, source))
        return nullptr;
    definition->geometry_source = source;
    return source;
}
static Scene3dVertex scene3d_source_vertex(const Scene3dGeometrySource* source, unsigned index) {
    Scene3dVertex vertex = {};
    memcpy(vertex.position, source->positions + index * 3, sizeof(vertex.position));
    if (source->normals)
        memcpy(vertex.normal, source->normals + index * 3, sizeof(vertex.normal));
    for (unsigned c = 0; c < 4; c++)
        vertex.color[c] =
            source->colors && c < source->color_components ? source->colors[index * source->color_components + c] : 1;
    if (source->uvs)
        memcpy(vertex.uv, source->uvs + index * 2, sizeof(vertex.uv));
    if (source->uvs1)
        memcpy(vertex.uv1, source->uvs1 + index * 2, sizeof(vertex.uv1));
    if (source->tangents)
        memcpy(vertex.tangent, source->tangents + index * 4, sizeof(vertex.tangent));
    if (source->bone_index_count) {
        memcpy(vertex.skin_indices, source->deformation[0] + index * 4, sizeof(vertex.skin_indices));
        memcpy(vertex.skin_weights, source->deformation[1] + index * 4, sizeof(vertex.skin_weights));
    }
    for (unsigned t = 0; source->morph_count <= 2 && t < source->morph_count; t++)
        for (unsigned c = 0; c < 3; c++) {
            unsigned offset = t * source->vertex_count * 3 + index * 3 + c;
            vertex.morph_positions[t][c] = source->deformation[2][offset];
            vertex.morph_normals[t][c] = source->deformation[3] ? source->deformation[3][offset] : 0;
        }
    return vertex;
}
static unsigned scene3d_source_index(const Scene3dGeometrySource* source, unsigned at) {
    return source->index_count ? source->indices[at] : at;
}
static void scene3d_append_quad(Scene3dVertex* vertices, uint32_t* indices, unsigned* vertex, unsigned* index,
                                const Scene3dVertex quad[4], bool ribbon) {
    static const unsigned orders[2][6] = {{0, 1, 2, 0, 2, 3}, {0, 1, 2, 2, 1, 3}};
    memcpy(vertices + *vertex, quad, sizeof(Scene3dVertex) * 4);
    for (unsigned i = 0; i < 6; i++)
        indices[(*index)++] = *vertex + orders[ribbon ? 1 : 0][i];
    *vertex += 4;
}
static bool scene3d_expand_drawable(Scene3dBuild* build, const Scene3dGeometrySource* source, Scene3dGeometry* geometry,
                                    Scene3dVertex** vertices, uint32_t** indices) {
    Pool* pool = build->asset_pool();
    Scene3dTopology kind = geometry->topology;
    unsigned count = source->index_count ? source->index_count : source->vertex_count;
    if (source->bone_index_count || source->morph_count)
        return scene3d_fail(build->entry, "drawables do not support geometry deformation");
    bool ribbon = kind == SCENE_LINE || kind == SCENE_SEGMENTS;
    if ((kind == SCENE_SPRITE && count != 1) || (ribbon && (count < 2 || (kind == SCENE_SEGMENTS && count % 2))))
        return scene3d_fail(build->entry, "invalid drawable topology component counts");
    uint64_t segments = kind == SCENE_LINE       ? count - 1
                        : kind == SCENE_SEGMENTS ? count / 2
                                                 : 0,
             joins = kind == SCENE_LINE && count > 2 ? count - 2 : 0;
    uint64_t vc = ribbon ? segments * 4 + joins * 3 : (uint64_t)count * 4,
             ic = ribbon ? segments * 6 + joins * 3 : (uint64_t)count * 6;
    if (vc > SCENE_VERTEX_LIMIT || ic > SCENE_VERTEX_LIMIT * 6)
        return scene3d_fail(build->entry, "expanded drawable vertex quota exceeded");
    geometry->vertex_count = (unsigned)vc;
    geometry->index_count = (unsigned)ic;
    geometry->has_uv0 = !source->source_uvs || source->uvs;
    geometry->has_tangents = ribbon;
    *vertices = (Scene3dVertex*)pool_calloc(pool, vc * sizeof(Scene3dVertex));
    *indices = (uint32_t*)pool_alloc(pool, ic * sizeof(uint32_t));
    if (!*vertices || !*indices)
        return false;
    unsigned vertex = 0, index = 0;
    if (!ribbon) {
        static const float corners[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (unsigned i = 0; i < count; i++) {
            unsigned at = scene3d_source_index(source, i);
            Scene3dVertex point = scene3d_source_vertex(source, at), quad[4];
            float size = source->sizes ? source->sizes[at] : 1;
            for (unsigned c = 0; c < 4; c++) {
                quad[c] = point;
                quad[c].normal[0] = quad[c].normal[1] = size;
                quad[c].normal[2] = (float)c;
                if (!source->source_uvs)
                    memcpy(quad[c].uv, corners[c], sizeof(quad[c].uv));
            }
            scene3d_append_quad(*vertices, *indices, &vertex, &index, quad, false);
        }
        return true;
    }
    // double arc lengths avoid overflowing float distances before their normalized U is computed.
    double* arc = nullptr;
    if (kind == SCENE_LINE && !source->uvs) {
        arc = (double*)pool_calloc(pool, count * sizeof(double));
        if (!arc)
            return false;
        for (unsigned i = 1; i < count; i++) {
            const float *a = source->positions + scene3d_source_index(source, i - 1) * 3,
                        *b = source->positions + scene3d_source_index(source, i) * 3;
            double x = (double)b[0] - a[0], y = (double)b[1] - a[1], z = (double)b[2] - a[2];
            arc[i] = arc[i - 1] + sqrt(x * x + y * y + z * z);
        }
    }
    auto u = [&](unsigned i, bool end) -> float {
        if (source->uvs)
            return source->uvs[scene3d_source_index(source, i) * 2];
        return arc ? (arc[count - 1] > 0 ? (float)(arc[i] / arc[count - 1]) : 0) : end ? 1.f : 0.f;
    };
    for (unsigned i = 0; i < segments; i++) {
        unsigned a = kind == SCENE_LINE ? i : i * 2, b = a + 1;
        Scene3dVertex from = scene3d_source_vertex(source, scene3d_source_index(source, a)),
                      to = scene3d_source_vertex(source, scene3d_source_index(source, b)), quad[4];
        for (unsigned c = 0; c < 4; c++) {
            quad[c] = from;
            quad[c].normal[0] = u(a, false);
            quad[c].normal[1] = u(b, true);
            quad[c].normal[2] = from.uv[1];
            memcpy(quad[c].tangent, to.position, sizeof(to.position));
            quad[c].tangent[3] = to.uv[1];
            quad[c].skin_indices[0] = (float)c;
            quad[c].skin_indices[1] = to.uv1[0];
            quad[c].skin_indices[2] = to.uv1[1];
            quad[c].skin_indices[3] = 0;
            memcpy(quad[c].skin_weights, to.color, sizeof(to.color));
        }
        scene3d_append_quad(*vertices, *indices, &vertex, &index, quad, true);
    }
    for (unsigned i = 1; i + 1 < count && kind == SCENE_LINE; i++) {
        Scene3dVertex before = scene3d_source_vertex(source, scene3d_source_index(source, i - 1)),
                      center = scene3d_source_vertex(source, scene3d_source_index(source, i)),
                      after = scene3d_source_vertex(source, scene3d_source_index(source, i + 1));
        for (unsigned c = 0; c < 3; c++) {
            Scene3dVertex join = center;
            memcpy(join.normal, before.position, sizeof(before.position));
            memcpy(join.tangent, after.position, sizeof(after.position));
            join.skin_indices[0] = (float)(4 + c);
            join.uv[0] = u(i, false);
            if (!source->source_uvs)
                join.uv[1] = .5f;
            (*vertices)[vertex] = join;
            (*indices)[index++] = vertex++;
        }
    }
    return true;
}
// wide targets blend to one position/normal pair per vertex, contiguous after the static records.
static constexpr unsigned SCENE_MORPH_STRIDE = 6 * sizeof(float);
static size_t scene3d_vertex_bytes(const Scene3dGeometry& geometry) {
    unsigned extra = geometry.morph_count > 2 ? SCENE_MORPH_STRIDE : 0;
    return (size_t)geometry.vertex_count * (geometry.vertex_stride + extra);
}
static bool scene3d_pack_geometry(Scene3dBuild* build, const Scene3dGeometrySource* source,
                                  Scene3dTopology topology, Scene3dGeometry* geometry,
                                  Scene3dVertex*& vertices, uint32_t*& indices) {
    Pool* pool = build->asset_pool();
    geometry->topology = topology;
    geometry->source_uvs = source->source_uvs;
    geometry->vertex_count = source->vertex_count;
    geometry->index_count = source->index_count;
    geometry->has_colors = source->color_components != 0;
    geometry->rgba = source->color_components == 4;
    geometry->vertex_alpha = source->vertex_alpha;
    geometry->has_uv0 = source->uvs != nullptr;
    geometry->has_uv1 = source->uvs1 != nullptr;
    geometry->has_tangents = source->tangents != nullptr;
    geometry->bone_index_count = source->bone_index_count;
    geometry->morph_count = source->morph_count;
    geometry->maximum_point_size = source->sizes ? 0 : 1;
    if (source->sizes)
        for (unsigned i = 0; i < source->vertex_count; i++)
            geometry->maximum_point_size = fmaxf(geometry->maximum_point_size, source->sizes[i]);
    vertices = nullptr;
    indices = source->indices;
    if (topology == SCENE_TRIANGLES) {
        if ((geometry->index_count ? geometry->index_count : geometry->vertex_count) % 3) {
            scene3d_fail(build->entry, "invalid geometry component counts");
            return false;
        }
        vertices = (Scene3dVertex*)pool_calloc(pool, sizeof(Scene3dVertex) * geometry->vertex_count);
        if (!vertices)
            return false;
        for (unsigned i = 0; i < geometry->vertex_count; i++)
            vertices[i] = scene3d_source_vertex(source, i);
        if (!source->normals) {
            float* sums = (float*)pool_calloc(pool, geometry->vertex_count * 3 * sizeof(float));
            if (!sums)
                return false;
            mesh_accumulate_normals(source->positions, indices,
                                    geometry->index_count ? geometry->index_count : geometry->vertex_count, sums);
            for (unsigned i = 0; i < geometry->vertex_count; i++)
                memcpy(vertices[i].normal, sums + i * 3, sizeof(vertices[i].normal));
            pool_free(pool, sums);
        }
        for (unsigned i = 0; i < geometry->vertex_count; i++) {
            Scene3dVec n = {vertices[i].normal[0], vertices[i].normal[1], vertices[i].normal[2]};
            if (!scene3d_normalize(&n)) {
                scene3d_fail(build->entry, "degenerate geometry normals");
                return false;
            }
            vertices[i].normal[0] = n.x;
            vertices[i].normal[1] = n.y;
            vertices[i].normal[2] = n.z;
        }
    } else if (!scene3d_expand_drawable(build, source, geometry, &vertices, &indices))
        return false;
    geometry->lo = source->lo;
    geometry->hi = source->hi;
    geometry->center = Scene3dVec{source->lo.x * .5f + source->hi.x * .5f, source->lo.y * .5f + source->hi.y * .5f,
                                  source->lo.z * .5f + source->hi.z * .5f};
    // optional streams cost no vertex bytes when absent; the same descriptors bind every VAO.
    geometry->lanes = 7u | (geometry->has_colors ? 1u << 3 : 0) | (geometry->has_tangents ? 1u << 4 : 0) |
                      (geometry->has_uv1 ? 1u << 5 : 0);
    if (geometry->bone_index_count || topology == SCENE_LINE || topology == SCENE_SEGMENTS)
        geometry->lanes |= (1u << 6) | (1u << 7);
    if (geometry->morph_count <= 2)
        for (unsigned t = 0; t < geometry->morph_count; t++)
            geometry->lanes |= (1u << (8 + t)) | (1u << (10 + t));
    for (unsigned lane = 0; lane < SCENE_LANE_COUNT; lane++)
        if (geometry->lanes & (1u << lane)) {
            geometry->offsets[lane] = geometry->vertex_stride;
            geometry->vertex_stride +=
                (lane == 3 && !geometry->rgba ? 3 : scene3d_lanes[lane].components) * sizeof(float);
        }
    if (source->attribute_count && topology != SCENE_TRIANGLES) {
        scene3d_fail(build->entry, "geometry attributes require triangle meshes");
        return false;
    }
    geometry->attribute_count = source->attribute_count;
    for (unsigned a = 0; a < source->attribute_count; a++) {
        auto& lane = geometry->attributes[a];
        const auto& attribute = source->attributes[a];
        str_copy(lane.name, sizeof(lane.name), attribute.name, strlen(attribute.name));
        lane.components = attribute.components;
        lane.offset = geometry->vertex_stride;
        geometry->vertex_stride += attribute.components * sizeof(float);
    }
    // built-in lanes compact in place; attribute lanes can widen a vertex past the scratch layout
    char* packed = (char*)vertices;
    if (geometry->attribute_count) {
        packed = (char*)pool_alloc(pool, scene3d_vertex_bytes(*geometry));
        if (!packed)
            return false;
    }
    for (unsigned i = 0; i < geometry->vertex_count; i++) {
        char* vertex = packed + (size_t)i * geometry->vertex_stride;
        for (unsigned lane = 0; lane < SCENE_LANE_COUNT; lane++)
            if (geometry->lanes & (1u << lane)) {
                unsigned bytes = (lane == 3 && !geometry->rgba ? 3 : scene3d_lanes[lane].components) * sizeof(float);
                memmove(vertex + geometry->offsets[lane], (char*)(vertices + i) + scene3d_lanes[lane].offset, bytes);
            }
        // triangle meshes keep the source vertex order, so vertex i reads attribute record i
        for (unsigned a = 0; a < geometry->attribute_count; a++) {
            unsigned components = geometry->attributes[a].components;
            memcpy(vertex + geometry->attributes[a].offset, source->attributes[a].values + (size_t)i * components,
                   components * sizeof(float));
        }
    }
    if (packed != (char*)vertices) {
        pool_free(pool, vertices);
        vertices = (Scene3dVertex*)packed;
    }
    if (geometry->morph_count > 2) {
        // offsets are absolute within the single vertex buffer. only the tail changes at pose time.
        geometry->lanes |= (1u << 8) | (1u << 10);
        geometry->offsets[8] = geometry->vertex_stride * geometry->vertex_count;
        geometry->offsets[10] = geometry->offsets[8] + 3 * sizeof(float);
        memset(packed + geometry->offsets[8], 0, (size_t)geometry->vertex_count * SCENE_MORPH_STRIDE);
    }
    geometry->vertex_hash = hashmap_xxhash3(vertices, scene3d_vertex_bytes(*geometry),
                                            geometry->vertex_stride, geometry->vertex_count);
    if (source->morph_count > 2) {
        size_t bytes = (size_t)source->morph_count * source->vertex_count * 3 * sizeof(float);
        geometry->vertex_hash = hashmap_xxhash3(source->deformation[2], bytes, geometry->vertex_hash, 0);
        if (source->deformation[3])
            geometry->vertex_hash = hashmap_xxhash3(source->deformation[3], bytes, geometry->vertex_hash, 1);
    }
    geometry->hash = geometry->vertex_hash;
    geometry->hash = hash_fnv1a_64_extend(geometry->hash, &geometry->topology, sizeof(geometry->topology));
    geometry->hash = hash_fnv1a_64_extend(geometry->hash, &geometry->source_uvs, sizeof(geometry->source_uvs));
    if (geometry->index_count)
        geometry->hash = hashmap_xxhash3(indices, sizeof(uint32_t) * geometry->index_count, geometry->hash, 0);
    return true;
}

static void scene3d_destroy_index_binding(Scene3dEntry* entry, Scene3dIndexBinding* binding) {
    native_gl_release(entry->graphics, binding->buffer);
    pool_free(entry->projection.pool, binding);
}

static void scene3d_destroy_index_map(Scene3dEntry* entry, Scene3dIndexBufferMap& indices) {
    size_t cursor = 0;
    Scene3dIndexBuffer* item;
    while (indices.next(&cursor, &item))
        scene3d_destroy_index_binding(entry, item->binding);
    indices.destroy();
}

static bool scene3d_release_index(Scene3dEntry* entry, Scene3dIndexBinding* binding) {
    if (!binding)
        return false;
    assert(binding->users);
    if (--binding->users)
        return false;
    entry->projection.indices.erase({binding->bytes(), binding->length, nullptr});
    scene3d_destroy_index_binding(entry, binding);
    entry->stats.patch_shared_index_buffers_retired++;
    return true;
}

static bool scene3d_bind_index(Scene3dBuild& build, Scene3dGeometry& geometry, const uint32_t* indices) {
    auto* entry = build.entry;
    auto& projection = entry->projection;
    Scene3dIndexBuffer key = {(const char*)indices, sizeof(uint32_t) * geometry.index_count, nullptr};
    const auto* found = projection.indices.get(key);
    if (!found)
        found = build.staged_indices.get(key);
    auto* binding = found ? found->binding : nullptr;
    if (!binding) {
        auto& cache = build.patching ? build.staged_indices : projection.indices;
        if (!cache.initialized() && !cache.init(8))
            return scene3d_fail(entry, "index buffer cache allocation failed");
        binding = (Scene3dIndexBinding*)pool_alloc(projection.pool, sizeof(Scene3dIndexBinding) + key.length);
        if (!binding)
            return scene3d_fail(entry, "index buffer key allocation failed");
        *binding = {native_gl_buffer(entry->graphics, indices, key.length), key.length, 0};
        if (!binding->buffer.id) {
            pool_free(projection.pool, binding);
            return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        }
        // the key has the same lifetime as the device buffer, independent of source revisions.
        memcpy(binding->bytes(), indices, key.length);
        cache.set({binding->bytes(), binding->length, binding});
        if (cache.oom()) {
            scene3d_destroy_index_binding(entry, binding);
            return scene3d_fail(entry, "index buffer cache allocation failed");
        }
        if (build.patching)
            build.index_uploads++;
    }
    geometry.index_binding = binding;
    geometry.indices = binding->buffer;
    if (geometry.branch_local) {
        geometry.index_owned_next = build.asset_storage->index_users;
        build.asset_storage->index_users = &geometry;
    }
    if (build.patching) {
        geometry.index_pending_next = build.index_pending;
        build.index_pending = &geometry;
    } else {
        binding->users++;
    }
    return true;
}

static bool scene3d_commit_indices(Scene3dBuild& build) {
    if (!build.index_pending)
        return true;
    auto& projection = build.entry->projection;
    size_t cursor = 0, previous = 0;
    Scene3dIndexBuffer* index;
    while (build.staged_indices.next(&cursor, &index)) {
        projection.indices.set(*index);
        if (projection.indices.oom()) {
            // staging only inserts keys absent from the current projection.
            cursor = 0;
            while (cursor < previous && build.staged_indices.next(&cursor, &index))
                projection.indices.erase(*index);
            return scene3d_fail(build.entry, "index buffer cache allocation failed");
        }
        previous = cursor;
    }
    while (auto* geometry = build.index_pending) {
        build.index_pending = geometry->index_pending_next;
        geometry->index_pending_next = nullptr;
        geometry->index_binding->users++;
    }
    build.staged_indices.destroy();
    build.entry->stats.patch_shared_index_buffers_uploaded += build.index_uploads;
    return true;
}

static Scene3dGeometry* scene3d_geometry(Scene3dBuild* build, Scene3dDefinition* definition,
                                         Scene3dTopology topology = SCENE_TRIANGLES) {
    if (definition && definition->geometries[topology])
        return definition->geometries[topology];
    if (!definition) {
        scene3d_fail(build->entry, "missing geometry reference");
        return nullptr;
    }
    Scene3dAssetScope scope(build, definition);
    if (!scope)
        return nullptr;
    Scene3dGeometrySource* source = scene3d_geometry_source(build, definition);
    if (!source)
        return nullptr;
    Scene3dProjection* p = &build->entry->projection;
    Pool* pool = build->asset_pool();
    auto* geometry = (Scene3dGeometry*)pool_calloc(pool, sizeof(Scene3dGeometry));
    if (!geometry)
        return nullptr;
    geometry->branch_local = definition->owner != nullptr;
    Scene3dVertex* vertices;
    uint32_t* indices;
    if (!scene3d_pack_geometry(build, source, topology, geometry, vertices, indices))
        return nullptr;
    geometry->vertices = native_gl_buffer(build->entry->graphics, vertices, scene3d_vertex_bytes(*geometry), false);
    pool_free(pool, vertices);
    if (geometry->morph_count > 2) {
        // Geometry may outlive the definition pool when it is shared across branches.
        auto* retained = (Scene3dGeometrySource*)pool_calloc(pool, sizeof(Scene3dGeometrySource));
        size_t delta_bytes = (size_t)source->morph_count * source->vertex_count * 3 * sizeof(float);
        if (retained) {
            retained->vertex_count = source->vertex_count;
            retained->morph_count = source->morph_count;
            retained->deformation[2] = (float*)pool_alloc(pool, delta_bytes);
            if (source->deformation[3]) retained->deformation[3] = (float*)pool_alloc(pool, delta_bytes);
        }
        if (!retained || !retained->deformation[2] || (source->deformation[3] && !retained->deformation[3])) {
            if (geometry->vertices.id) native_gl_release(build->entry->graphics, geometry->vertices);
            scene3d_fail(build->entry, "morph source retention failed");
            return nullptr;
        }
        memcpy(retained->deformation[2], source->deformation[2], delta_bytes);
        if (source->deformation[3]) memcpy(retained->deformation[3], source->deformation[3], delta_bytes);
        geometry->wide_morph_source = retained;
        geometry->wide_morph_vertices = pool_alloc(pool, (size_t)geometry->vertex_count * SCENE_MORPH_STRIDE);
        geometry->wide_morph_last_weights = (float*)pool_alloc(pool, geometry->morph_count * sizeof(float));
        if (!geometry->wide_morph_vertices || !geometry->wide_morph_last_weights) {
            if (geometry->vertices.id) native_gl_release(build->entry->graphics, geometry->vertices);
            scene3d_fail(build->entry, "morph staging allocation failed");
            return nullptr;
        }
    }
    const bool named_shared = p->branches && !geometry->branch_local &&
                              (definition->resident || definition->id[0]);
    if (!scene3d_resource(build, geometry->vertices, false, named_shared ? &geometry->vertex_owner : nullptr))
        return nullptr;
    if (geometry->index_count && !scene3d_bind_index(*build, *geometry, indices))
        return nullptr;
    if (indices && indices != source->indices)
        pool_free(pool, indices);
    if (build->asset_storage)
        build->asset_storage->geometry_count++;
    else
        p->geometry_count++;
    definition->geometries[topology] = geometry;
    return geometry;
}

// `srgb` is the slot's default: base color and emission are sRGB, data maps linear;
// a texture's own `color-space` overrides it
static uint64_t scene3d_texture_upload_key(DomElement* source) {
    Scene3dSourceAttributeHash attributes;
    uint64_t key = 5381;
    for (const char* field : {"src", "wrap-s", "wrap-t", "min-filter", "mag-filter", "max-size", "anisotropy", "mipmaps", "width", "height"})
        key = attributes.add(key, source, field);
    return key;
}

static bool scene3d_texture_space(Scene3dEntry* entry, DomElement* source, bool* srgb) {
    const char* space = scene3d_text(source, "color-space");
    if (space && strcmp(space, "srgb") && strcmp(space, "linear"))
        return scene3d_fail(entry, "invalid texture color space");
    if (space)
        *srgb = !strcmp(space, "srgb");
    return true;
}

static void scene3d_link_named_texture(Scene3dProjection& projection, Scene3dTextureState* state) {
    auto*& head = projection.named_textures;
    state->previous = &head;
    state->next = head;
    if (head)
        head->previous = &state->next;
    head = state;
}

static bool scene3d_release_texture_variant(Scene3dEntry* entry, Scene3dTextureState* state, unsigned variant) {
    auto& handle = state->variants[variant];
    if (!handle.id)
        return false;
    native_gl_release(entry->graphics, handle);
    handle = {};
    entry->projection.texture_count--;
    return true;
}

static void scene3d_queue_texture_retirement(Scene3dProjection& projection, Scene3dTextureState* state) {
    if (state->retire_previous)
        return;
    auto*& head = projection.retiring_textures;
    state->retire_previous = &head;
    state->retire_next = head;
    if (head)
        head->retire_previous = &state->retire_next;
    head = state;
}

static void scene3d_unqueue_texture_retirement(Scene3dTextureState* state) {
    if (!state->retire_previous)
        return;
    *state->retire_previous = state->retire_next;
    if (state->retire_next)
        state->retire_next->retire_previous = state->retire_previous;
    state->retire_previous = nullptr;
    state->retire_next = nullptr;
}

static void scene3d_drain_texture_retirements(Scene3dEntry* entry) {
    while (auto* state = entry->projection.retiring_textures) {
        scene3d_unqueue_texture_retirement(state);
        for (unsigned variant = 0; variant < 2; variant++)
            if (!state->variant_leases[variant] && scene3d_release_texture_variant(entry, state, variant)) {
                entry->stats.patch_texture_resources_retired++;
                entry->stats.patch_texture_unused_variants_released++;
            }
    }
}

static NativeGlResource scene3d_texture(Scene3dBuild* build, Scene3dDefinition* definition, bool srgb = true) {
    if (!definition) {
        if (!build->needs_compile)
            scene3d_fail(build->entry, "missing texture reference");
        return {};
    }
    if (!scene3d_texture_space(build->entry, definition->source, &srgb))
        return {};
    NativeGlResource* cached = srgb ? &definition->texture : &definition->linear_texture;
    if (!cached->id && definition->reuse_texture_variants)
        *cached = definition->texture_state->variants[srgb];
    if (cached->id)
        return *cached;
    auto* inline_texture = definition->inline_texture;
    const auto upload_key = inline_texture ? scene3d_texture_upload_key(definition->source) : 0;
    if (const auto* live = definition->reuse_inline_texture;
        inline_texture && live && live->slot && live->upload_key == upload_key && live->srgb == srgb) {
        *inline_texture = *live;
        definition->texture_hash = live->hash;
        definition->texture_alpha = live->alpha;
        return *cached = live->slot->value;
    }
    Scene3dAssetScope scope(build, definition, definition->texture_staging);
    if (!scope)
        return {};
    if (definition->source->first_child) {
        scene3d_fail(build->entry, "texture cannot have children");
        return {};
    }
    const char* source = scene3d_text(definition->source, "src");
    if (!source || !*source) {
        scene3d_fail(build->entry, "texture requires a local image source");
        return {};
    }
    NativeGlSampler sampler;
    unsigned* fields[] = {&sampler.wrap_s, &sampler.wrap_t, &sampler.min_filter, &sampler.mag_filter};
    const char* keys[] = {"wrap-s", "wrap-t", "min-filter", "mag-filter"};
    for (unsigned i = 0; i < 4; i++) {
        float value;
        if (!scene3d_number(definition->source, keys[i], *fields[i], &value) || value < 0 || value > 65535 ||
            floorf(value) != value) {
            scene3d_fail(build->entry, "invalid texture sampler");
            return {};
        }
        *fields[i] = (unsigned)value;
    }
    float max_size;
    if (!scene3d_number(definition->source, "max-size", 4096, &max_size) || max_size < 1 || max_size > 4096 ||
        floorf(max_size) != max_size) {
        scene3d_fail(build->entry, "texture max-size must be an integer in 1..4096");
        return {};
    }
    sampler.max_size = (unsigned)max_size;
    if (!scene3d_number(definition->source, "anisotropy", 1.0f, &sampler.anisotropy) ||
        sampler.anisotropy < 0.0f || (sampler.anisotropy > 0.0f && sampler.anisotropy < 1.0f)) {
        scene3d_fail(build->entry, "texture anisotropy must be zero (GPU maximum) or at least one");
        return {};
    }
    sampler.srgb = srgb;
    ItemReader mip_value = scene3d_value(definition->source, "mipmaps");
    unsigned raster_limit = 0;
    if (build->entry->projection.fit_model && build->ui->preview_still_images && build->ui->surface) {
        unsigned width = build->ui->surface->width, height = build->ui->surface->height;
        unsigned edge = width > height ? width : height;
        raster_limit = edge < sampler.max_size ? edge : sampler.max_size;
        sampler.max_size = raster_limit;
    }
    if (!mip_value.isNull()) raster_limit = 0; // preserve the authored base dimensions for chain validation
    // only a single upload borrows the base and its mip chain. Under pressure,
    // discard completed uploads before starting the next, never between levels.
    if (build->upload_images && memtrack_get_pressure_level() >= MEM_PRESSURE_HIGH)
        image_resource_cache_cleanup(&build->upload_images);
    ImageSurface* image = build->texture_image(source, raster_limit);
    if (!image || image->width <= 0 || image->height <= 0) {
        scene3d_fail(build->entry, "texture acquisition or format failed");
        return {};
    }
    ImageSurface raster = {};
    lam::Temp<uint32_t> straight;
    if (image->format == IMAGE_FORMAT_SVG) {
        float width, height;
        if (!scene3d_number(definition->source, "width", image->width, &width) ||
            !scene3d_number(definition->source, "height", image->height, &height) || !isfinite(width) ||
            !isfinite(height) || width < 1 || height < 1 || floorf(width) != width || floorf(height) != height) {
            scene3d_fail(build->entry, "invalid SVG texture dimensions");
            return {};
        }
        float scale = fminf(1.0f, max_size / fmaxf(width, height));
        raster.width = (int)fmaxf(1, floorf(width * scale));   // INT_CAST_OK: bounded SVG raster pixel extent.
        raster.height = (int)fmaxf(1, floorf(height * scale)); // INT_CAST_OK: bounded SVG raster pixel extent.
        if (!render_media_rasterize_svg_picture(image, raster.width, raster.height)) {
            scene3d_fail(build->entry, "SVG texture rasterization failed");
            return {};
        }
        // keep the document's premultiplied SVG cache intact; GPU sampling needs straight sRGB.
        straight.reset((uint32_t*)mem_alloc((size_t)raster.width * raster.height * 4, MEM_CAT_RENDER));
        if (!straight)
            return {};
        for (unsigned y = 0; y < (unsigned)raster.height; y++) {
            const uint32_t* row = (const uint32_t*)((const uint8_t*)image->pixels + (size_t)y * image->pitch);
            for (unsigned x = 0; x < (unsigned)raster.width; x++)
                straight.get()[(size_t)y * raster.width + x] = render_pixel_unpremultiply_abgr(row[x]);
        }
        raster.pixels = straight.get();
        raster.pitch = raster.width * 4;
        raster.alpha_mode = IMAGE_ALPHA_STRAIGHT;
        image = &raster;
    } else {
        if (image->width > 4096 || image->height > 4096) {
            scene3d_fail(build->entry, "texture dimensions exceed quota");
            return {};
        }
        image_surface_ensure_decoded(image, image->width, image->height);
    }
    if (!image->pixels || image->alpha_mode != IMAGE_ALPHA_STRAIGHT) {
        scene3d_fail(build->entry, "texture acquisition or format failed");
        return {};
    }
    const ImageSurface* mip_images[12] = {};
    unsigned mip_count = 0;
    if (!mip_value.isNull()) {
        if (raster.pixels) { scene3d_fail(build->entry, "SVG textures cannot use explicit mipmaps"); return {}; }
        if (!mip_value.isArray() || mip_value.asArray().length() > 12 || mip_value.asArray().length() < 1) {
            scene3d_fail(build->entry, "texture mipmaps require a nonempty array of image sources"); return {};
        }
        ArrayReader mip_array = mip_value.asArray();
        mip_count = (unsigned)mip_array.length();
        for (unsigned i = 0; i < mip_count; i++) {
            ItemReader value = mip_array.get(i);
            if (!value.isString() || !value.cstring() || !*value.cstring()) {
                scene3d_fail(build->entry, "texture mipmaps require image sources"); return {};
            }
            const char* mip_source = value.cstring();
            ImageSurface* mip = build->texture_image(mip_source, 0);
            if (!mip || mip->format == IMAGE_FORMAT_SVG || mip->width <= 0 || mip->height <= 0 ||
                mip->width > 4096 || mip->height > 4096) {
                scene3d_fail(build->entry, "texture mip acquisition or format failed"); return {};
            }
            image_surface_ensure_decoded(mip, mip->width, mip->height);
            if (!mip->pixels || mip->alpha_mode != IMAGE_ALPHA_STRAIGHT) {
                scene3d_fail(build->entry, "texture mip acquisition or format failed"); return {};
            }
            mip_images[i] = mip;
        }
    }
    // what an environment capture's key records of the texture: its source and sampling, in either color space
    NativeGlSampler key = sampler;
    key.srgb = false;
    definition->texture_hash = hash_fnv1a_64_extend(Scene3dSourceAttributeHash::add_text(5381, source), &key, sizeof(key));
    for (unsigned i = 0; i < mip_count; i++)
        definition->texture_hash = Scene3dSourceAttributeHash::add_text(definition->texture_hash, mip_value.asArray().get(i).cstring());
    // SVG raster dimensions change its sampled content even when the source URL is unchanged.
    unsigned extent[] = {(unsigned)image->width, (unsigned)image->height};
    definition->texture_hash = hash_fnv1a_64_extend(definition->texture_hash, extent, sizeof(extent));
    auto& projection = build->entry->projection;
    if (!build->patching && !definition->texture_state && projection.branches && !definition->owner && definition->id[0]) {
        definition->texture_state = (Scene3dTextureState*)pool_calloc(projection.pool, sizeof(Scene3dTextureState));
        if (!definition->texture_state) {
            scene3d_fail(build->entry, "texture ownership allocation failed");
            return {};
        }
        definition->texture_state->upload_key = scene3d_texture_upload_key(definition->source);
        scene3d_link_named_texture(projection, definition->texture_state);
    }
    NativeGlResource texture = native_gl_texture(build->entry->graphics, image, sampler, mip_count ? mip_images : nullptr, mip_count);
    if (!texture.id) {
        scene3d_fail(build->entry, native_gl_diagnostic(build->entry->graphics));
        return {};
    }
    if (definition->texture_state && !build->patching)
        definition->texture_state->variants[srgb] = texture;
    else if (!scene3d_resource(build, texture, false,
                 definition->texture_state ? &definition->staged_variants[srgb]
                 : inline_texture ? &inline_texture->slot : nullptr))
        return {};
    for (unsigned y = 0; y < (unsigned)image->height && !definition->texture_alpha; y++)
        for (unsigned x = 0; x < (unsigned)image->width; x++)
            if (((const uint8_t*)image->pixels)[y * image->pitch + x * 4 + 3] != 255) {
                definition->texture_alpha = true;
                break;
            }
    *cached = texture;
    if (inline_texture) {
        inline_texture->upload_key = upload_key;
        inline_texture->hash = definition->texture_hash;
        inline_texture->srgb = srgb;
        inline_texture->alpha = definition->texture_alpha;
        // a pending inline upload stays owned by its staging transaction.
        if (build->patching)
            return texture;
    }
    if (build->asset_storage)
        build->asset_storage->texture_count++;
    else
        build->entry->projection.texture_count++;
    return texture;
}

static void scene3d_link_texture_use(Scene3dTextureUse* use) {
    auto*& head = use->texture->users;
    use->previous_user = &head;
    use->next_user = head;
    if (head)
        head->previous_user = &use->next_user;
    head = use;
}

static void scene3d_drop_texture_lease(Scene3dEntry* entry, Scene3dTextureUse* use) {
    auto* state = use->texture;
    if (--state->variant_leases[use->variant_srgb] == 0)
        scene3d_queue_texture_retirement(entry->projection, state);
}

static void scene3d_link_material_textures(Scene3dMaterial* material) {
    for (auto* use = material->textures; use; use = use->next_input) {
        if (!use->texture)
            continue;
        use->texture->variant_leases[use->variant_srgb]++;
        auto* first = material->textures;
        while (first->texture != use->texture)
            first = first->next_input;
        // An indexed entry represents one material even if several inputs use this texture.
        if (first == use) {
            use->material = material;
            scene3d_link_texture_use(use);
        }
    }
}

static void scene3d_unlink_material_textures(Scene3dEntry* entry, Scene3dMaterial* material) {
    for (auto* use = material->textures; use; use = use->next_input) {
        if (use->texture)
            scene3d_drop_texture_lease(entry, use);
        if (!use->previous_user)
            continue;
        *use->previous_user = use->next_user;
        if (use->next_user)
            use->next_user->previous_user = use->previous_user;
        use->previous_user = nullptr;
    }
}

static Scene3dTextureUse* scene3d_texture_use(Scene3dBuild* build, const Scene3dDefinition& definition,
                                             bool srgb, NativeGlResource bound) {
    auto* use = (Scene3dTextureUse*)pool_calloc(build->asset_pool(), sizeof(Scene3dTextureUse));
    if (!use) {
        scene3d_fail(build->entry, "texture binding allocation failed");
        return nullptr;
    }
    use->texture = definition.texture_state;
    use->hash = definition.texture_hash;
    use->srgb = srgb;
    use->variant_srgb = bound.id == definition.texture.id;
    return use;
}
// SH1: GLSL bodies, the drawing state they need, and the values of the uniforms they declare
// a simulation the projection under construction declares
static Scene3dSimulation* scene3d_simulation_find(Scene3dBuild* build, const char* id, size_t length) {
    auto* entry = build->entry;
    const uint64_t generation = entry->projection_generation + !build->patching;
    for (unsigned i = 0; i < entry->simulation_count; i++) {
        Scene3dSimulation* simulation = entry->simulations[i];
        if (simulation->generation == generation && strlen(simulation->id) == length &&
            !strncmp(simulation->id, id, length))
            return simulation;
    }
    return nullptr;
}
// 1 + the index of the <picture> named `id`; 0 when none is
static unsigned scene3d_picture_find(Scene3dBuild* build, const char* id) {
    const Scene3dProjection* p = &build->entry->projection;
    for (unsigned k = 0; k < p->picture_count; k++)
        if (!strcmp(p->pictures[k].id, id))
            return k + 1;
    return 0;
}
// SH16: 1 + the index of the postprocessing <target> named `id`; 0 when none is
static unsigned scene3d_post_target_find(Scene3dBuild* build, const char* id) {
    const Scene3dProjection* p = &build->entry->projection;
    for (unsigned k = 0; k < p->post_target_count; k++)
        if (!strcmp(p->post_targets[k].id, id))
            return k + 1;
    return 0;
}
// SH1/SH5: a `uniforms` map of numbers, number arrays and "#rrggbb" colors. With `samplers`, any other
// text names what a sampler reads: a simulation variable as "<simulation>.<variable>", a picture ID, a
// postprocessing target ID (effects only, SH16) or a texture ID.
static bool scene3d_shader_uniforms(Scene3dBuild* build, DomElement* node, bool samplers, Scene3dShaderUniform** result,
                                    unsigned* count, Scene3dMaterial* material, unsigned names = 0) {
    Pool* pool = build->asset_pool();
    *result = nullptr;
    *count = 0;
    Scene3dObjectValue object(node, "uniforms");
    ItemReader uniforms = object.value;
    if (!uniforms.isNull() && (!uniforms.isMap() || uniforms.asMap().size() > SCENE_SHADER_UNIFORM_LIMIT))
        return scene3d_fail(build->entry, "shader uniforms must be a map of at most 32 values");
    // an empty map allocates nothing, which must not read as an allocation failure
    if (uniforms.isNull() || !uniforms.asMap().size())
        return true;
    Scene3dShaderUniform* list =
        (Scene3dShaderUniform*)pool_calloc(pool, uniforms.asMap().size() * sizeof(Scene3dShaderUniform));
    if (!list)
        return false;
    unsigned used = 0, bound = 0;
    Scene3dTextureUse** inputs = material ? &material->textures : nullptr;
    float values[SCENE_SHADER_VALUE_LIMIT];
    MapReader map = uniforms.asMap();
    MapReader::EntryIterator entries = map.entries();
    const char* name;
    ItemReader value;
    while (entries.next(&name, &value)) {
        Scene3dShaderUniform* u = &list[used++];
        // a simulation's uniforms are checked against its own host prefix (names 1)
        if (!scene3d_shader_name(name, names ? names : !samplers))
            return scene3d_fail(build->entry, "invalid shader uniform name");
        str_copy(u->name, sizeof(u->name), name, strlen(name));
        bool color;
        int kind = scene3d_uniform_value(value, values, SCENE_SHADER_VALUE_LIMIT, &u->length, &color);
        if (kind < 0 || (kind == 0 && !samplers))
            return scene3d_fail(build->entry, "invalid shader uniform value");
        if (kind == 0) {
            const char* reference = value.isString() ? value.cstring() : value.asSymbol()->chars;
            if (++bound > SCENE_SHADER_SAMPLER_LIMIT)
                return scene3d_fail(build->entry, "shader sampler quota exceeded");
            if (const char* dot = strchr(reference, '.')) {
                // SH5: a simulation variable, sampled at its latest records each frame
                u->simulation = scene3d_simulation_find(build, reference, dot - reference);
                while (u->simulation && u->variable < u->simulation->variable_count &&
                       strcmp(u->simulation->variables[u->variable].name, dot + 1))
                    u->variable++;
                if (!u->simulation || u->variable == u->simulation->variable_count)
                    return scene3d_fail(build->entry, "shader uniform names no simulation variable");
                continue;
            }
            if ((u->picture = scene3d_picture_find(build, reference)))
                continue;
            // SH16: targets exist only while the chain runs, after every material, picture and simulation pass
            if ((u->post_target = scene3d_post_target_find(build, reference))) {
                if (names != 2)
                    return scene3d_fail(build->entry, "only postprocessing effects sample a postprocessing target");
                continue;
            }
            Scene3dDefinition* texture = scene3d_definition(build, nullptr, reference, "texture");
            u->texture = scene3d_texture(build, texture);
            if (!u->texture.id)
                return false;
            if (material) {
                material->texture_hash =
                    hash_fnv1a_64_extend(material->texture_hash, &texture->texture_hash, sizeof(uint64_t));
            }
            if (material || texture->texture_state) {
                auto* use = scene3d_texture_use(build, *texture, true, u->texture);
                if (!use)
                    return false;
                use->uniform = u;
                if (material) {
                    *inputs = use;
                    inputs = &use->next_input;
                } else {
                    // Postprocessing effects are owned by the entire projection.
                    use->texture->variant_leases[use->variant_srgb]++;
                    scene3d_link_texture_use(use);
                }
            }
            continue;
        }
        u->authored = (float*)pool_alloc(pool, u->length * sizeof(float));
        u->values = (float*)pool_alloc(pool, u->length * sizeof(float));
        if (!u->authored || !u->values)
            return false;
        memcpy(u->authored, values, u->length * sizeof(float));
        memcpy(u->values, values, u->length * sizeof(float));
    }
    *result = list;
    *count = used;
    return true;
}
// legacy effects and simulations use material programs for their draw pass.
// Only the page loader supplies provenance. Scene attributes cannot opt in.
static bool scene3d_legacy_glsl(Scene3dBuild* build) {
    if (build->root->doc && build->root->doc->page_kind == DOM_PAGE_KIND_LAMBDA_SCRIPT)
        return true;
    return scene3d_fail(build->entry, "Scene3D shader source execution is disabled outside Lambda Script pages");
}

static Scene3dMaterial* scene3d_shader_material(Scene3dBuild* build, Scene3dDefinition* definition,
                                                Scene3dMaterial* material) {
    if (!scene3d_legacy_glsl(build)) return nullptr;
    DomElement* node = definition->source;
    Pool* pool = build->asset_pool();
    for (const auto& spec : scene3d_outdoor_specs)
        if (scene3d_present(node, spec.attribute)) {
            scene3d_fail(build->entry, "outdoor factors require a built-in material");
            return nullptr;
        }
    if (scene3d_present(node, "foliage-color") || scene3d_present(node, "wind-profile") ||
        scene3d_present(node, "wind-lateral") || scene3d_present(node, "wind-flutter")) {
        scene3d_fail(build->entry, "outdoor factors require a built-in material");
        return nullptr;
    }
    if (scene3d_present(node, "fresnel-rim")) {
        scene3d_fail(build->entry, "fresnel rim requires a physical material");
        return nullptr;
    }
    Scene3dShader* shader = (Scene3dShader*)pool_calloc(pool, sizeof(Scene3dShader));
    if (!shader)
        return nullptr;
    shader->vertex = scene3d_text(node, "vertex");
    shader->fragment = scene3d_text(node, "fragment");
    shader->shadow_fragment = scene3d_text(node, "shadow-fragment");
    if (scene3d_present(node, "shadow-fragment") && (!shader->shadow_fragment || !*shader->shadow_fragment)) {
        scene3d_fail(build->entry, "invalid shader shadow fragment");
        return nullptr;
    }
    if (!shader->vertex || !shader->fragment || !*shader->vertex || !*shader->fragment) {
        scene3d_fail(build->entry, "shader material requires vertex and fragment sources");
        return nullptr;
    }
    shader->vertex = pool_strdup(pool, shader->vertex);
    shader->fragment = pool_strdup(pool, shader->fragment);
    if (shader->shadow_fragment) shader->shadow_fragment = pool_strdup(pool, shader->shadow_fragment);
    if (!shader->vertex || !shader->fragment || (scene3d_present(node, "shadow-fragment") && !shader->shadow_fragment))
        return nullptr;
    material->shader = shader;
    material->source = dom_node_ref(node);
    for (unsigned c = 0; c < 4; c++)
        material->color[c] = 1;
    const char* side = scene3d_text(node, "side");
    if ((side && strcmp(side, "front") && strcmp(side, "back") && strcmp(side, "double")) ||
        !scene3d_flag(node, "transparent", false, &material->source_transparent) ||
        !scene3d_flag(node, "alpha-to-coverage", false, &shader->alpha_to_coverage) ||
        !scene3d_flag(node, "clock-input", false, &shader->clock_input) ||
        !scene3d_flag(node, "double-sided-pass", false, &shader->double_sided_pass) ||
        !scene3d_shadow_input(node, &shader->shadow_input, &shader->shadow_cascades) ||
        !scene3d_flag(node, "environment-input", false, &shader->environment_input) ||
        !scene3d_flag(node, "depth-input", false, &shader->depth_input) ||
        !scene3d_flag(node, "depth-layers", false, &shader->depth_layers) ||
        !scene3d_flag(node, "shadow-caster", false, &shader->shadow_caster) ||
        !scene3d_flag(node, "skin-input", false, &shader->skin_input) || node->first_child) {
        scene3d_fail(build->entry, "invalid shader material side, transparency or children");
        return nullptr;
    }
    if (!scene3d_flag(node, "depth-write", false, &material->transparent_depth_write)) {
        scene3d_fail(build->entry, "invalid opaque or transparent depth-write flag");
        return nullptr;
    }
    material->opaque_no_depth_write = scene3d_present(node, "depth-write") && !material->transparent_depth_write;
    const char* blend = scene3d_text(node, "blend-mode");
    if (scene3d_present(node, "blend-mode") && (!blend || (strcmp(blend, "normal") && strcmp(blend, "additive")))) {
        scene3d_fail(build->entry, "invalid shader blend mode");
        return nullptr;
    }
    shader->additive = blend && !strcmp(blend, "additive");
    if (shader->depth_layers && (!material->source_transparent || shader->additive ||
        material->transparent_depth_write || shader->alpha_to_coverage || shader->depth_input)) {
        scene3d_fail(build->entry, "depth layers require premultiplied transparency without depth writes or alpha-to-coverage");
        return nullptr;
    }
    if (shader->additive && !material->source_transparent) {
        scene3d_fail(build->entry, "shader additive blending requires transparency");
        return nullptr;
    }
    if (shader->shadow_fragment && !shader->shadow_caster) {
        scene3d_fail(build->entry, "shader shadow fragment requires shadow caster");
        return nullptr;
    }
    if (shader->shadow_caster && shader->additive) {
        scene3d_fail(build->entry, "additive shader shadow caster is unsupported");
        return nullptr;
    }
    material->side = side && !strcmp(side, "double") ? 2 : side && !strcmp(side, "back") ? 1 : 0;
    material->transparent = material->source_transparent;
    if (shader->double_sided_pass && (!material->transparent || material->side != 2)) {
        scene3d_fail(build->entry, "double-sided pass requires transparent double-sided shader material");
        return nullptr;
    }
    if (!scene3d_shader_uniforms(build, node, true, &shader->uniforms, &shader->uniform_count, material))
        return nullptr;
    for (unsigned i = 0; i < shader->uniform_count; i++) {
        const char* name = shader->uniforms[i].name;
        if (shader->clock_input && !strcmp(name, "scene_clock")) {
            scene3d_fail(build->entry, "shader clock input is host-owned");
            return nullptr;
        }
        if (shader->skin_input && (!strcmp(name, "scene_skin_palette") || !strcmp(name, "scene_skin_active") ||
            !strcmp(name, "scene_skin_indices") || !strcmp(name, "scene_skin_weights") ||
            !strcmp(name, "scene_skin_matrix") || !strcmp(name, "scene_skin_bone"))) {
            scene3d_fail(build->entry, "shader skin input names are host-owned");
            return nullptr;
        }
        if (shader->shadow_input && scene3d_shader_shadow_name(shader->uniforms[i].name)) {
            scene3d_fail(build->entry, "shader shadow input uniforms are host-owned");
            return nullptr;
        }
        if (shader->depth_layers && !strncmp(name, "scene_layer_", 12)) {
            scene3d_fail(build->entry, "depth layer uniforms are host-owned");
            return nullptr;
        }
        if (shader->shadow_caster && !strcmp(shader->uniforms[i].name, "scene_shadow_pass")) {
            scene3d_fail(build->entry, "shader shadow caster uniforms are host-owned");
            return nullptr;
        }
        if (shader->environment_input && !strncmp(name, "scene_environment", 17)) {
            scene3d_fail(build->entry, "shader environment input uniforms are host-owned");
            return nullptr;
        }
        if (shader->depth_input && (!strcmp(name, "scene_depth") || !strcmp(name, "scene_depth_size"))) {
            scene3d_fail(build->entry, "shader depth input uniforms are host-owned");
            return nullptr;
        }
    }
    definition->material = material;
    return material;
}
// projection and retained pose refresh must read the same animated material values.
static bool scene3d_material_values(Scene3dEntry* entry, DomElement* node, Scene3dMaterial* material) {
    if (material->mtoon) {
        float queue;
        const char* outline = scene3d_text(node, "mtoon-outline-mode");
        if (scene3d_present(node, "mtoon-outline-mode") && (!outline ||
            (strcmp(outline, "none") && strcmp(outline, "world") && strcmp(outline, "screen"))))
            return scene3d_fail(entry, "invalid MToon outline mode");
        material->mtoon_outline_mode = !outline || !strcmp(outline, "none") ? 0 : !strcmp(outline, "world") ? 1 : 2;
        if (!scene3d_flag(node, "mtoon-zwrite", false, &material->mtoon_zwrite) ||
            !scene3d_number(node, "mtoon-queue", 0, &queue) || !isfinite(queue) ||
            queue < -9 || queue > 9 || floorf(queue) != queue ||
            !scene3d_mtoon_queue_valid((int)queue, material->authored_transparent && !material->force_opaque,
                                      material->mtoon_zwrite))
            return scene3d_fail(entry, "invalid MToon render queue or depth-write flag");
        material->mtoon_queue = (int)queue;
        for (unsigned i = 0; i < SCENE_TOON_COLOR_COUNT; i++) {
            const auto& spec = scene3d_mtoon_colors[i];
            float color[4];
            if (!scene3d_animated_color(entry, node, color, spec.attribute, spec.fallback))
                return scene3d_fail(entry, "invalid MToon color");
            memcpy(material->mtoon_colors[i], color, 3 * sizeof(float));
        }
        for (unsigned i = 0; i < SCENE_TOON_VALUE_COUNT; i++) {
            const auto& spec = scene3d_mtoon_specs[i];
            float* value = &material->mtoon_values[i];
            if (!scene3d_animated_number(entry, node, spec.attribute, spec.fallback, value) ||
                !isfinite(*value) || !scene3d_range_valid(spec.range, *value, true))
                return scene3d_fail(entry, "invalid MToon shading factors");
        }
    }
    // Optional signed height channels in the linear occlusion texture. Each
    // channel blends two morph weights across an authored axis in UV0.
    material->relief_depth = 0;
    if (scene3d_present(node, "morph-relief") || scene3d_present(node, "relief-targets") ||
        scene3d_present(node, "relief-axis") || scene3d_present(node, "relief-tint")) {
        bool present = false;
        if (!material->standard || material->mtoon ||
            !scene3d_number(node, "morph-relief", 0, &material->relief_depth) ||
            !isfinite(material->relief_depth) || material->relief_depth < 0 ||
            !scene3d_components(node, "relief-targets", material->relief_targets, 6, &present) || !present ||
            !scene3d_components(node, "relief-axis", material->relief_axis, 3, &present) || !present ||
            !scene3d_components(node, "relief-tint", material->relief_tint, 3, &present) || !present ||
            !scene3d_present(node, "occlusion-texture"))
            return scene3d_fail(entry, "invalid morph relief profile");
        for (float id : material->relief_targets)
            if (!isfinite(id) || id < 0 || floorf(id) != id)
                return scene3d_fail(entry, "relief targets must be nonnegative integer indices");
        for (unsigned i = 0; i < 3; ++i)
            if (!isfinite(material->relief_axis[i]) || !(material->relief_tint[i] >= 0 && material->relief_tint[i] <= 1))
                return scene3d_fail(entry, "invalid relief axis or tint");
    }
    // fibers run along increasing V on ribbons. A packed flow field uses
    // the two spare channels of a linear occlusion texture on a dense surface.
    memset(material->fiber, 0, sizeof(material->fiber));
    if (scene3d_present(node, "fiber-anisotropy") || scene3d_present(node, "fiber-flow")) {
        bool flow = false;
        if (!material->standard || material->mtoon ||
            !scene3d_number(node, "fiber-anisotropy", 0, &material->fiber[0]) ||
            !(material->fiber[0] >= 0 && material->fiber[0] <= 1) ||
            !scene3d_flag(node, "fiber-flow", false, &flow) ||
            (flow && (material->relief_depth > 0 || !scene3d_present(node, "occlusion-texture"))))
            return scene3d_fail(entry, "invalid fiber anisotropy or packed flow texture");
        material->fiber[1] = flow ? 1.f : 0.f;
    }
    // optional direct-diffuse skin profile. A missing or zero strength leaves standard PBR intact.
    memset(material->skin_diffusion, 0, sizeof(material->skin_diffusion));
    if (scene3d_present(node, "skin-diffusion") || scene3d_present(node, "skin-radius")) {
        bool present = false;
        float* skin = material->skin_diffusion;
        if (!material->standard || material->mtoon ||
            !scene3d_number(node, "skin-diffusion", 0, &skin[3]) || !(skin[3] >= 0 && skin[3] <= 1) ||
            !scene3d_components(node, "skin-radius", skin, 3, &present) || (!present && skin[3] > 0))
            return scene3d_fail(entry, "invalid skin diffusion profile");
        for (unsigned i = 0; present && i < 3; i++)
            if (!isfinite(skin[i]) || skin[i] <= 0)
                return scene3d_fail(entry, "skin radii must be positive world distances");
    }
    // an opaque eye can carry a pair of circular, front-registered iris images in one atlas.
    memset(material->cornea, 0, sizeof(material->cornea));
    memset(material->iris_centers, 0, sizeof(material->iris_centers));
    if (scene3d_present(node, "cornea") || scene3d_present(node, "iris-centers")) {
        float* lens = material->cornea;
        float* centers = material->iris_centers;
        bool present = false;
        if (!material->physical || !scene3d_components(node, "cornea", lens, 4, &present) || !present ||
            !scene3d_components(node, "iris-centers", centers, 4, &present) || !present ||
            !(lens[0] > 0 && lens[0] <= 1 && lens[1] > 0 && lens[1] < lens[0] &&
              lens[2] >= 1 && isfinite(lens[2]) && lens[3] >= 0 && lens[3] <= 1))
            return scene3d_fail(entry, "invalid corneal refraction profile");
        for (unsigned i = 0; i < 4; i++)
            if (!(centers[i] >= 0 && centers[i] <= 1))
                return scene3d_fail(entry, "invalid iris centre");
        float x = centers[0] - centers[2], y = centers[1] - centers[3];
        float width2 = lens[1] * (2 * lens[0] - lens[1]);
        if ((x || y) && x*x + y*y < 4 * width2)
            return scene3d_fail(entry, "overlapping corneal apertures");
    }
    if (scene3d_present(node, "fresnel-rim") && !material->physical)
        return scene3d_fail(entry, "fresnel rim requires a physical material");
    if (material->physical) {
        bool present;
        memset(material->fresnel_rim, 0, sizeof(material->fresnel_rim));
        if (!scene3d_components(node, "fresnel-rim", material->fresnel_rim, 3, &present))
            return scene3d_fail(entry, "invalid physical fresnel rim");
        AnimationValue animated = {};
        if (scene3d_animation_value(entry->animation, node, "fresnel-rim", &animated))
            for (unsigned c = 0; c < 3; c++) material->fresnel_rim[c] = (float)animated.numbers[c];
        for (float value : material->fresnel_rim)
            if (!isfinite(value) || value < 0) return scene3d_fail(entry, "invalid physical fresnel rim");
    }
    if (!material->shader) {
        for (unsigned i = 0; i < SCENE_OUTDOOR_COUNT; i++) {
            const auto& spec = scene3d_outdoor_specs[i];
            float* value = &material->outdoor[i];
            if ((spec.standard && !material->standard && scene3d_present(node, spec.attribute)) ||
                !scene3d_animated_number(entry, node, spec.attribute, spec.fallback, value) ||
                !scene3d_outdoor_valid(spec, *value))
                return scene3d_fail(entry, "invalid outdoor material factor or model");
        }
        if (!material->standard && scene3d_present(node, "foliage-color"))
            return scene3d_fail(entry, "foliage color requires a standard material");
        float color[4];
        if (!scene3d_animated_color(entry, node, color, "foliage-color", "#ffffff"))
            return scene3d_fail(entry, "invalid foliage color");
        memcpy(material->foliage_color, color, 3 * sizeof(float));
    }
    if (material->standard &&
        (!scene3d_animated_number(entry, node, "metalness", 0, &material->pbr[0]) ||
         !scene3d_animated_number(entry, node, "roughness", 1, &material->pbr[1]) ||
         !(material->pbr[0] >= 0 && material->pbr[0] <= 1) || !(material->pbr[1] >= 0 && material->pbr[1] <= 1)))
        return scene3d_fail(entry, "invalid material metalness or roughness");
    if (material->physical) {
        for (unsigned i = 0; i < SCENE_PHYSICAL_COUNT; i++) {
            const auto& property = scene3d_physical_specs[i];
            float* value = &material->physical_values[i];
            AnimationValue animated = {};
            if (!scene3d_animated_number(entry, node, property.attribute, property.fallback, value) ||
                !scene3d_physical_valid(
                    property, *value,
                    scene3d_present(node, property.attribute) ||
                        scene3d_animation_value(entry->animation, node, property.attribute, &animated))) {
                char message[160];
                snprintf(message, sizeof(message), "invalid physical material factor: %s", property.attribute);
                return scene3d_fail(entry, message);
            }
        }
        for (unsigned i = 0; i < SCENE_PHYSICAL_COLORS; i++) {
            const auto& field = scene3d_physical_colors[i];
            float color[4];
            bool valid = scene3d_animated_color(entry, node, color, field.attribute, field.fallback);
            for (unsigned c = 0; valid && c < 3; c++)
                valid = color[c] >= 0 && color[c] <= 1;
            if (!valid) {
                char message[160];
                snprintf(message, sizeof(message), "invalid physical material color: %s", field.attribute);
                return scene3d_fail(entry, message);
            }
            memcpy(material->physical_colors[i], color, 3 * sizeof(float));
        }
        double ior = material->physical_values[SCENE_IOR], ratio = (ior - 1) / (ior + 1);
        material->dielectric = (float)(ratio * ratio);
    }
    float opacity;
    if (!scene3d_animated_color(entry, node, material->color) ||
        !scene3d_animated_number(entry, node, "opacity", 1, &opacity) || opacity < 0 || opacity > 1)
        return scene3d_fail(entry, "invalid material color or opacity");
    material->color[3] *= opacity;
    material->transparent = !material->force_opaque && (material->source_transparent || material->color[3] < 1);
    if (!material->shader) {
        float emissive[4], intensity;
        if (!scene3d_animated_color(entry, node, emissive, "emissive", "#000000") ||
            !scene3d_number(node, "emissive-intensity", 1, &intensity) || intensity < 0)
            return scene3d_fail(entry, "invalid material emission");
        for (unsigned c = 0; c < 3; c++)
            material->emissive[c] = emissive[c] * intensity;
    }
    return true;
}
struct Scene3dTextureCoordinates {
    float rows[6] = {1, 0, 0, 0, 1, 0};
    float set = 0;
    unsigned requirement = 0;
};

// Map coordinates live on the texture declaration, independent of the image.
static bool scene3d_map_coordinates(Scene3dEntry* entry, DomElement* source, Scene3dTextureCoordinates* out) {
    bool present;
    if (!scene3d_number(source, "uv-set", 0, &out->set) || out->set < 0 || out->set > 1 ||
        floorf(out->set) != out->set || !scene3d_components(source, "uv-transform", out->rows, 6, &present))
        return scene3d_fail(entry, "texture requires uv-set 0 or 1 and a six-number UV transform");
    if (out->set == 1 || scene3d_present(source, "uv-set"))
        out->requirement = 1u << (unsigned)out->set;
    return true;
}

static void scene3d_set_map_coordinates(Scene3dMaterial* material, unsigned slot, const Scene3dTextureCoordinates& uv) {
    memcpy(material->uv_rows[slot], uv.rows, sizeof(uv.rows));
    material->uv_sets[slot] = uv.set;
    if (slot != SCENE_MAP_MTOON_MATCAP)
        material->required_uvs |= uv.requirement;
}

static bool scene3d_material_map(Scene3dBuild* build, Scene3dMaterial* material, Scene3dDefinition* definition,
                                 unsigned slot, bool srgb, Scene3dTextureUse**& inputs) {
    material->maps[slot] = scene3d_texture(build, definition, srgb);
    if (!material->maps[slot].id)
        return false;
    Scene3dTextureCoordinates uv;
    if (!scene3d_map_coordinates(build->entry, definition->source, &uv))
        return false;
    auto* use = scene3d_texture_use(build, *definition, srgb, material->maps[slot]);
    if (!use)
        return false;
    use->slot = slot;
    use->uv_requirement = slot == SCENE_MAP_MTOON_MATCAP ? 0 : uv.requirement;
    *inputs = use;
    inputs = &use->next_input;
    scene3d_set_map_coordinates(material, slot, uv);
    material->texture_hash = hash_fnv1a_64_extend(material->texture_hash, &use->hash, sizeof(use->hash));
    return true;
}
static Scene3dMaterial* scene3d_build_material(Scene3dBuild* build, Scene3dDefinition* definition) {
    DomElement* node = definition->source;
    Scene3dProjection* p = &build->entry->projection;
    Scene3dMaterial* material = (Scene3dMaterial*)pool_calloc(build->asset_pool(), sizeof(Scene3dMaterial));
    if (!material)
        return nullptr;
    material->branch_local = definition->owner != nullptr;
    material->texture_hash = HASH_FNV1A_64_OFFSET_BASIS;
    const char* type = scene3d_text(node, "type");
    if (type && !strcmp(type, "shader")) {
        if (scene3d_present(node, "blend-space")) {
            scene3d_fail(build->entry, "blend-space is not supported by shader materials");
            return nullptr;
        }
        return scene3d_shader_material(build, definition, material);
    }
    if (!type ||
        (strcmp(type, "basic") && strcmp(type, "lambert") && strcmp(type, "standard") && strcmp(type, "physical"))) {
        scene3d_fail(build->entry, "unknown material type");
        return nullptr;
    }
    for (auto& rows : material->uv_rows) {
        rows[0] = 1;
        rows[4] = 1;
    }
    const char* wind_profile = scene3d_text(node, "wind-profile");
    if (scene3d_present(node, "wind-profile") && (!wind_profile ||
        (strcmp(wind_profile, "quadratic") && strcmp(wind_profile, "gust") &&
         strcmp(wind_profile, "gust-linear") && strcmp(wind_profile, "gust-flutter")))) {
        scene3d_fail(build->entry, "invalid wind profile");
        return nullptr;
    }
    material->wind_gust[0] = !wind_profile || !strcmp(wind_profile, "quadratic") ? 0.f :
                             !strcmp(wind_profile, "gust") ? 1.f : !strcmp(wind_profile, "gust-linear") ? 2.f : 3.f;
    if (!scene3d_number(node, "wind-lateral", 0.5f, &material->wind_gust[1]) || material->wind_gust[1] < 0 ||
        !scene3d_number(node, "wind-flutter", 0, &material->wind_gust[2]) || material->wind_gust[2] < 0) {
        scene3d_fail(build->entry, "invalid gust wind factors");
        return nullptr;
    }
    material->lambert = !strcmp(type, "lambert");
    material->physical = !strcmp(type, "physical");
    material->standard = !strcmp(type, "standard") || material->physical;
    if (!scene3d_flag(node, "mtoon", false, &material->mtoon) || (material->mtoon && (!material->standard || material->physical))) {
        scene3d_fail(build->entry, "MToon requires a standard material");
        return nullptr;
    }
    if (!material->mtoon) {
        if (scene3d_present(node, "mtoon-zwrite") || scene3d_present(node, "mtoon-queue") ||
            scene3d_present(node, "mtoon-outline-mode")) {
            scene3d_fail(build->entry, "MToon factors require an MToon material");
            return nullptr;
        }
        for (const auto& spec : scene3d_mtoon_specs)
            if (scene3d_present(node, spec.attribute)) {
                scene3d_fail(build->entry, "MToon factors require an MToon material");
                return nullptr;
            }
        for (const auto& spec : scene3d_mtoon_colors)
            if (scene3d_present(node, spec.attribute)) {
                scene3d_fail(build->entry, "MToon factors require an MToon material");
                return nullptr;
            }
    }
    material->source = dom_node_ref(node);
    material->transmission =
        material->physical && (scene3d_present(node, "transmission") || scene3d_present(node, "transmission-texture") ||
                               scene3d_animation_bound(build->entry->animation, node, "transmission"));
    if (!material->physical) {
        for (const auto& spec : scene3d_physical_specs)
            if (scene3d_present(node, spec.attribute)) {
                scene3d_fail(build->entry, "physical factors require a physical material");
                return nullptr;
            }
        for (const auto& field : scene3d_physical_colors)
            if (scene3d_present(node, field.attribute)) {
                scene3d_fail(build->entry, "physical colors require a physical material");
                return nullptr;
            }
    }
    if (!scene3d_flag(node, "transparent", false, &material->transparent) ||
        !scene3d_flag(node, "depth_only", false, &material->depth_only)) {
        scene3d_fail(build->entry, "invalid material color or opacity");
        return nullptr;
    }
    if (!scene3d_flag(node, "depth-write", false, &material->transparent_depth_write)) {
        scene3d_fail(build->entry, "invalid opaque or transparent depth-write flag");
        return nullptr;
    }
    material->opaque_no_depth_write = scene3d_present(node, "depth-write") && !material->transparent_depth_write;
    const char* blend_space = scene3d_text(node, "blend-space");
    if (scene3d_present(node, "blend-space") &&
        (!blend_space || (strcmp(blend_space, "linear") && strcmp(blend_space, "srgb")))) {
        scene3d_fail(build->entry, "invalid material blend space");
        return nullptr;
    }
    material->display_blend = blend_space && !strcmp(blend_space, "srgb");
    if (material->display_blend && p->background[3] != 1) {
        scene3d_fail(build->entry, "sRGB blending requires an opaque scene background");
        return nullptr;
    }
    const char* alpha_mode = scene3d_text(node, "alpha-mode");
    if (alpha_mode && strcmp(alpha_mode, "opaque") && strcmp(alpha_mode, "blend") && strcmp(alpha_mode, "mask")) {
        scene3d_fail(build->entry, "invalid material alpha mode");
        return nullptr;
    }
    // glTF MASK: a cutout, opaque wherever it is drawn
    bool mask = alpha_mode && !strcmp(alpha_mode, "mask");
    float cutoff;
    if (!scene3d_number(node, "alpha-cutoff", .5f, &cutoff) || !(cutoff > 0 && cutoff <= 1)) {
        scene3d_fail(build->entry, "invalid material alpha cutoff");
        return nullptr;
    }
    material->alpha_cutoff = mask ? cutoff : 0;
    material->alpha_mask = mask;
    material->force_opaque = alpha_mode && (!strcmp(alpha_mode, "opaque") || mask);
    material->authored_transparent = material->transparent || (alpha_mode && !strcmp(alpha_mode, "blend"));
    material->source_transparent = material->authored_transparent;
    if (!scene3d_material_values(build->entry, node, material))
        return nullptr;
    const char* side = scene3d_text(node, "side");
    if (side && strcmp(side, "front") && strcmp(side, "back") && strcmp(side, "double")) {
        scene3d_fail(build->entry, "invalid material side");
        return nullptr;
    }
    material->side = side && !strcmp(side, "double") ? 2 : side && !strcmp(side, "back") ? 1 : 0;
    const char* texture = scene3d_text(node, "texture");
    Scene3dDefinition* texture_definition = texture ? scene3d_definition(build, nullptr, texture, "texture") : nullptr;
    Scene3dDefinition staged_inline = {};
    auto* parent = node->parent ? node->parent->as_element() : nullptr;
    const bool fixed_material = !build->patching && p->branches && !definition->owner && definition->id[0] &&
                                parent && parent->parent == build->root && scene3d_tag(parent, "resources");
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            if (!scene3d_tag(child->as_element(), "texture") || texture_definition) {
                scene3d_fail(build->entry, "invalid material child");
                return nullptr;
            }
            if (definition->inline_texture) {
                // the resource transaction validates the child shape and indexes its name.
                if (const char* name = scene3d_text(child->as_element(), "id")) {
                    texture_definition = scene3d_definition(build, nullptr, name, "texture");
                    if (!texture_definition) {
                        if (!build->needs_compile)
                            scene3d_fail(build->entry, "missing texture reference");
                        return nullptr;
                    }
                } else {
                    staged_inline.source = child->as_element();
                    staged_inline.inline_texture = definition->inline_texture;
                    staged_inline.reuse_inline_texture = definition->reuse_inline_texture;
                    texture_definition = &staged_inline;
                }
            } else {
                texture_definition = scene3d_definition(build, child->as_element(), nullptr, "texture");
                if (texture_definition && fixed_material && !texture_definition->id[0])
                    texture_definition->inline_texture = &material->inline_texture;
            }
        }
    Scene3dTextureUse** inputs = &material->textures;
    if (texture || texture_definition) {
        if (!scene3d_material_map(build, material, texture_definition, SCENE_MAP_BASE, true, inputs))
            return nullptr;
        if (texture_definition->inline_texture)
            material->inline_texture = *texture_definition->inline_texture;
        // image alpha participates in the same ordered transparent pass.
        material->transparent = material->transparent || texture_definition->texture_alpha;
        material->source_transparent = material->source_transparent || texture_definition->texture_alpha;
    }
    // one shared descriptor table owns every built-in map's slot and color space.
    for (unsigned slot = 1; slot < SCENE_MAP_COUNT; slot++) {
        const Scene3dMapSpec& spec = scene3d_map_specs[slot];
        const char* reference = scene3d_text(node, spec.attribute);
        if (!reference)
            continue;
        bool toon_map = slot >= SCENE_MAP_MTOON_SHADE;
        if (!material->standard || (toon_map ? !material->mtoon : slot >= SCENE_MAP_CLEARCOAT && !material->physical)) {
            scene3d_fail(build->entry, toon_map ? "MToon maps require an MToon material" :
                slot >= SCENE_MAP_CLEARCOAT ? "extension maps require a physical material" : "texture maps require a standard material");
            return nullptr;
        }
        Scene3dDefinition* map = scene3d_definition(build, nullptr, reference, "texture");
        if (!scene3d_material_map(build, material, map, slot, spec.srgb, inputs))
            return nullptr;
    }
    if (!scene3d_number(node, "normal-scale", 1, &material->normal_scale) || !isfinite(material->normal_scale) ||
        !scene3d_number(node, "occlusion-strength", 1, &material->occlusion_strength) ||
        !(material->occlusion_strength >= 0 && material->occlusion_strength <= 1)) {
        scene3d_fail(build->entry, "invalid material normal scale or occlusion strength");
        return nullptr;
    }
    // glTF OPAQUE ignores alpha from both factors and textures and writes opaque depth.
    if (material->force_opaque)
        material->transparent = false;
    if (material->depth_only && material->transparent) {
        scene3d_fail(build->entry, "depth-only material must be opaque");
        return nullptr;
    }
    definition->material = material;
    return material;
}

static Scene3dMaterial* scene3d_material(Scene3dBuild* build, Scene3dDefinition* definition) {
    if (!definition) {
        scene3d_fail(build->entry, "missing material reference");
        return nullptr;
    }
    if (definition->material) {
        const auto* edit = build->material_edits
            ? build->material_edits->get({definition->material->source.address, nullptr, nullptr}) : nullptr;
        if (edit && edit->live == definition->material)
            return edit->candidate;
        return definition->material;
    }
    if (definition->resident) {
        build->needs_compile = true;
        return nullptr;
    }
    Scene3dAssetScope scope(build, definition);
    auto* material = scope ? scene3d_build_material(build, definition) : nullptr;
    if (material && definition->owner) {
        auto*& materials = definition->owner->draws.materials;
        material->next_owned = materials;
        materials = material;
    }
    if (material && !build->patching)
        scene3d_link_material_textures(material);
    return material;
}

static unsigned scene3d_count_bones(DomElement* node, unsigned depth = 0) {
    unsigned count = 0;
    if (depth > 64)
        return 0;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element() && !scene3d_audio_tag(child->as_element())) {
            count += (scene3d_tag(child->as_element(), "bone") ? 1 : 0) +
                scene3d_count_bones(child->as_element(), depth + 1);
        }
    return count;
}
static bool scene3d_collect_bones(Scene3dBuild* build, Scene3dMesh* mesh, DomElement* node, unsigned depth = 0) {
    if (depth > 64)
        return false;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            DomElement* bone = child->as_element();
            if (scene3d_audio_tag(bone)) continue;
            // transform-only ancestors affect descendants without consuming palette slots.
            if (scene3d_tag(bone, "bone-group")) {
                if (!scene3d_collect_bones(build, mesh, bone, depth + 1)) return false;
                continue;
            }
            if (!scene3d_tag(bone, "bone") || mesh->bone_count >= mesh->bone_capacity)
                return false;
            Scene3dMatrix world;
            bool visible;
            unsigned index = mesh->bone_count++;
            if (!scene3d_components(bone, "inverse-bind-matrix", mesh->inverse_bind[index].v, 16,
                                    &mesh->authored_bind[index]))
                return false;
            if (mesh->authored_bind[index]) {
                Scene3dMatrix inverse;
                if (!scene3d_inverse_affine(mesh->inverse_bind[index], &inverse))
                    return false;
            } else if (!scene3d_world(build->entry, bone, &world, &visible, true) ||
                       !scene3d_inverse_affine(world, &mesh->inverse_bind[index]))
                return false;
            mesh->bones[index] = dom_node_ref(bone);
            if (!scene3d_collect_bones(build, mesh, bone, depth + 1))
                return false;
        }
    return true;
}

static bool scene3d_transparent(const Scene3dMaterial* material, const Scene3dGeometry* geometry) {
    return material->transparent || (!material->force_opaque && geometry->vertex_alpha);
}
static bool scene3d_material_matches_geometry(Scene3dEntry* entry, const Scene3dMaterial& material,
                                              const Scene3dGeometry& geometry) {
    const unsigned uvs = (geometry.has_uv0 ? 1u : 0u) | (geometry.has_uv1 ? 2u : 0u);
    if (material.required_uvs & ~uvs)
        return scene3d_fail(entry, "material requests an absent texture coordinate set");
    if (material.depth_only && geometry.vertex_alpha && !material.force_opaque)
        return scene3d_fail(entry, "depth-only material must be opaque");
    return true;
}

static bool scene3d_transparent(const Scene3dMesh* mesh) {
    return scene3d_transparent(mesh->material, mesh->geometry) ||
           (mesh->particle_fading && !mesh->material->force_opaque);
}

// SH1: what the host declares ahead of a shader material's GLSL: the built-in vertex layout and the
// camera. `#line 1` makes driver diagnostics count lines from the authored body.
// Reading Three.js r186's cube-UV atlas (its cube_uv_reflection_fragment): a direction picks a
// face and a texel inside that face's one-texel border; levels below 16 texels are the extra
// roughness levels side by side. Shared by the environment filter and environment-lit materials.
static const char* scene3d_cube_uv = R"GLSL(
const float CUBEUV_TEXEL_WIDTH = 1.0/768.0, CUBEUV_TEXEL_HEIGHT = 1.0/1024.0, CUBEUV_MAX_MIP = 8.0;
const float cubeUV_minMipLevel = 4.0, cubeUV_minTileSize = 16.0;
float getFace(vec3 direction) {
    vec3 absDirection = abs(direction);
    float face = -1.0;
    if (absDirection.x > absDirection.z) {
        if (absDirection.x > absDirection.y) face = direction.x > 0.0 ? 0.0 : 3.0;
        else face = direction.y > 0.0 ? 1.0 : 4.0;
    } else {
        if (absDirection.z > absDirection.y) face = direction.z > 0.0 ? 2.0 : 5.0;
        else face = direction.y > 0.0 ? 1.0 : 4.0;
    }
    return face;
}
vec2 getUV(vec3 direction, float face) {
    vec2 uv;
    if (face == 0.0) uv = vec2(direction.z, direction.y) / abs(direction.x);
    else if (face == 1.0) uv = vec2(-direction.x, -direction.z) / abs(direction.y);
    else if (face == 2.0) uv = vec2(-direction.x, direction.y) / abs(direction.z);
    else if (face == 3.0) uv = vec2(-direction.z, direction.y) / abs(direction.x);
    else if (face == 4.0) uv = vec2(-direction.x, direction.z) / abs(direction.y);
    else uv = vec2(direction.x, direction.y) / abs(direction.z);
    return 0.5 * (uv + 1.0);
}
vec3 bilinearCubeUV(sampler2D envMap, vec3 direction, float mipInt) {
    float face = getFace(direction);
    float filterInt = max(cubeUV_minMipLevel - mipInt, 0.0);
    mipInt = max(mipInt, cubeUV_minMipLevel);
    float faceSize = exp2(mipInt);
    vec2 uv = getUV(direction, face) * (faceSize - 2.0) + 1.0;
    if (face > 2.0) { uv.y += faceSize; face -= 3.0; }
    uv.x += face * faceSize;
    uv.x += filterInt * 3.0 * cubeUV_minTileSize;
    uv.y += 4.0 * (exp2(CUBEUV_MAX_MIP) - faceSize);
    uv.x *= CUBEUV_TEXEL_WIDTH;
    uv.y *= CUBEUV_TEXEL_HEIGHT;
    return textureLod(envMap, uv, 0.0).rgb;
}
float roughnessToMip(float roughness) {
    float mip = 0.0;
    if (roughness >= 0.8) mip = (1.0 - roughness) * (-1.0 + 2.0) / (1.0 - 0.8) - 2.0;
    else if (roughness >= 0.4) mip = (0.8 - roughness) * (2.0 + 1.0) / (0.8 - 0.4) - 1.0;
    else if (roughness >= 0.305) mip = (0.4 - roughness) * (3.0 - 2.0) / (0.4 - 0.305) + 2.0;
    else if (roughness >= 0.21) mip = (0.305 - roughness) * (4.0 - 3.0) / (0.305 - 0.21) + 3.0;
    else mip = -2.0 * log2(1.16 * roughness);
    return mip;
}
vec4 textureCubeUV(sampler2D envMap, vec3 sampleDir, float roughness) {
    float mip = clamp(roughnessToMip(roughness), -2.0, CUBEUV_MAX_MIP);
    float mipF = fract(mip);
    float mipInt = floor(mip);
    vec3 color0 = bilinearCubeUV(envMap, sampleDir, mipInt);
    if (mipF == 0.0) return vec4(color0, 1.0);
    vec3 color1 = bilinearCubeUV(envMap, sampleDir, mipInt + 1.0);
    return vec4(mix(color0, color1, mipF), 1.0);
}
)GLSL";
static const char* scene3d_shader_common = R"GLSL(#version 330 core
uniform mat4 model_matrix, view_matrix, projection_matrix;
uniform vec3 camera_position;
)GLSL";
// SH11: a shader material's view of the prefiltered environment (blank and inactive in environment
// captures and without an environment)
static const char* scene3d_shader_environment = R"GLSL(uniform sampler2D scene_environment;
uniform float scene_environment_intensity, scene_environment_active;
vec3 scene_environment_radiance(vec3 direction, float roughness) {
    if (scene_environment_active < 0.5) return vec3(0.0);
    return textureCubeUV(scene_environment, direction, roughness).rgb * scene_environment_intensity;
}
)GLSL";
static const char* scene3d_shader_inputs = R"GLSL(layout(location=0) in vec3 position;
layout(location=1) in vec3 normal;
layout(location=2) in vec2 uv;
layout(location=4) in mat4 instance_matrix;
layout(location=14) in vec4 tangent;
layout(location=15) in vec2 uv1;
)GLSL";
// skinning shares the built-in bone palette. The shader selects where the posed
// position and normal enter its own deformation, lighting and shadow math.
static const char* scene3d_shader_skin = R"GLSL(layout(location=8) in vec4 scene_skin_indices;
layout(location=9) in vec4 scene_skin_weights;
uniform sampler2D scene_skin_palette;
uniform float scene_skin_active;
mat4 scene_skin_bone(float index) {
    int row = int(index);
    return mat4(texelFetch(scene_skin_palette, ivec2(0, row), 0), texelFetch(scene_skin_palette, ivec2(1, row), 0),
                texelFetch(scene_skin_palette, ivec2(2, row), 0), texelFetch(scene_skin_palette, ivec2(3, row), 0));
}
mat4 scene_skin_matrix() {
    if (scene_skin_active < 0.5) return mat4(1.0);
    return scene_skin_bone(scene_skin_indices.x) * scene_skin_weights.x +
           scene_skin_bone(scene_skin_indices.y) * scene_skin_weights.y +
           scene_skin_bone(scene_skin_indices.z) * scene_skin_weights.z +
           scene_skin_bone(scene_skin_indices.w) * scene_skin_weights.w;
}
)GLSL";
// GL uniform types a shader material may declare (glGetActiveUniform)
static constexpr unsigned SCENE_GL_FLOAT = 0x1406, SCENE_GL_VEC2 = 0x8B50, SCENE_GL_VEC3 = 0x8B51,
                          SCENE_GL_VEC4 = 0x8B52, SCENE_GL_MAT4 = 0x8B5C, SCENE_GL_SAMPLER_2D = 0x8B5E;

// every active uniform the program declares beyond those the host binds (`host`) needs an authored value of its type
static bool scene3d_shader_validate(Scene3dBuild* build, Scene3dShaderUniform* uniforms, unsigned uniform_count,
                                    NativeGlResource program, const char* const* host, unsigned host_count,
                                    bool shadow_host = false, bool caster_host = false, bool post_host = false,
                                    bool depth_host = false) {
    NativeGlContext* graphics = build->entry->graphics;
    char message[160];
    for (unsigned i = 0, count = native_gl_uniform_count(graphics, program); i < count; i++) {
        char name[64];
        unsigned type;
        int size;
        if (!native_gl_uniform_info(graphics, program, i, name, sizeof(name), &type, &size))
            return scene3d_fail(build->entry, "shader uniform reflection failed");
        char* bracket = strchr(name, '[');
        if (bracket)
            *bracket = 0;
        bool bound = !strncmp(name, "gl_", 3);
        for (unsigned k = 0; k < host_count && !bound; k++)
            bound = !strcmp(name, host[k]);
        if (bound && shadow_host && scene3d_shader_shadow_name(name)) {
            if (!scene3d_shader_shadow_type(name, (unsigned)type, size)) {
                snprintf(message, sizeof(message), "shader shadow input %s has an invalid type", name);
                return scene3d_fail(build->entry, message);
            }
        }
        if (bound && caster_host && !strcmp(name, "scene_shadow_pass") && (type != SCENE_GL_FLOAT || size != 1))
            return scene3d_fail(build->entry, "shader shadow caster scene_shadow_pass has an invalid type");
        // SH18: a material's depth input declares the effects' depth names, with the same types
        bool depth_name = !strcmp(name, "scene_depth") || !strcmp(name, "scene_depth_size");
        if (bound && ((post_host && !strncmp(name, "scene_", 6) && !scene3d_shader_shadow_name(name)) ||
                      (depth_host && depth_name))) {
            // GL_SAMPLER_2D_MULTISAMPLE, or a plain sampler for a one-sample scene (SH17)
            unsigned expected = !strcmp(name, "scene_depth") ? (build->entry->projection.antialias ? 0x9108u : SCENE_GL_SAMPLER_2D) :
                                !strcmp(name, "scene_half_a") || !strcmp(name, "scene_half_b") ||
                                !strcmp(name, "scene_history") || !strcmp(name, "scene_previous_depth") ? SCENE_GL_SAMPLER_2D :
                                (!strcmp(name, "scene_history_valid") || !strcmp(name, "scene_sample_index")) ? SCENE_GL_FLOAT :
                                !strcmp(name, "scene_depth_size") ? SCENE_GL_VEC2 :
                                !strcmp(name, "scene_camera_position") ? SCENE_GL_VEC3 : SCENE_GL_MAT4;
            if (type != expected || size != 1) {
                snprintf(message, sizeof(message), "%s input %s has an invalid type",
                         post_host ? "postprocessing" : "shader depth", name);
                return scene3d_fail(build->entry, message);
            }
        }
        if (bound)
            continue;
        Scene3dShaderUniform* u = nullptr;
        for (unsigned k = 0; k < uniform_count && !u; k++)
            if (!strcmp(uniforms[k].name, name))
                u = &uniforms[k];
        unsigned components = type == SCENE_GL_FLOAT  ? 1
                              : type == SCENE_GL_VEC2 ? 2
                              : type == SCENE_GL_VEC3 ? 3
                              : type == SCENE_GL_VEC4 ? 4
                              : type == SCENE_GL_MAT4 ? 16
                                                      : 0;
        bool sampled = u && (u->texture.id || u->simulation || u->picture || u->post_target);
        const char* problem = !u                            ? "has no value"
                              : type == SCENE_GL_SAMPLER_2D ? (sampled ? nullptr : "needs a texture")
                              : !components                 ? "has an unsupported type"
                              : sampled || u->length != components * (unsigned)size ? "does not match its declared type"
                              : u->components && u->components != components
                                  ? "is declared differently by another program"
                                  : nullptr;
        if (problem) {
            snprintf(message, sizeof(message), "shader uniform %s %s", name, problem);
            return scene3d_fail(build->entry, message);
        }
        if (components)
            u->components = components;
    }
    return true;
}
// A valid comparison texture is required even when no directional light casts.
static bool scene3d_shadow_blank(Scene3dEntry* entry) {
    if (entry->shadow_blank.id) return true;
    entry->shadow_blank = native_gl_depth_target(entry->graphics, 1, false);
    return (entry->shadow_blank.id && native_gl_begin_layer(entry->graphics, entry->shadow_blank, 0, 0, nullptr)) ||
           scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
}
// one source-keyed cache serves mesh shaders and custom image passes across reprojections.
static NativeGlResource scene3d_cached_program(Scene3dEntry* entry, const char* vertex, const char* fragment,
                                               const char* label, bool patching = false,
                                               bool reuse_only = false) {
    uint64_t key = hash_fnv1a_64_extend_cstr(hash_fnv1a_64_extend_cstr(HASH_FNV1A_64_OFFSET_BASIS, vertex), fragment);
    NativeGlResource program = {};
    for (size_t i = 0; i < entry->shader_program_count && !program.id; i++)
        if (entry->shader_programs[i].key == key) {
            if (!patching)
                entry->shader_programs[i].generation = entry->projection_generation + 1;
            program = entry->shader_programs[i].program;
        }
    if (reuse_only)
        return program;
    if (!program.id) {
        program = native_gl_program(entry->graphics, vertex, fragment);
        if (program.id) {
            if (entry->shader_program_count == SIZE_MAX ||
                !lam::mem_grow_array(&entry->shader_programs, &entry->shader_program_capacity,
                    entry->shader_program_count + 1, (size_t)8, MEM_CAT_RENDER)) {
                native_gl_release(entry->graphics, program);
                scene3d_fail(entry, "shader program cache allocation failed");
                return {};
            }
            entry->shader_programs[entry->shader_program_count++] = {
                key, entry->projection_generation + !patching, program, 0, false, false};
            entry->stats.shader_links++;
        } else {
            char message[2048];
            snprintf(message, sizeof(message), "%s: %s", label, native_gl_diagnostic(entry->graphics));
            scene3d_fail(entry, message);
        }
    }
    return program;
}

static Scene3dShaderProgram* scene3d_find_shader(Scene3dEntry* entry, NativeGlResource program) {
    if (program.id)
        for (size_t i = 0; i < entry->shader_program_count; i++)
            if (entry->shader_programs[i].program.id == program.id)
                return &entry->shader_programs[i];
    return nullptr;
}

static void scene3d_use_shader(Scene3dEntry* entry, NativeGlResource program) {
    if (auto* shader = scene3d_find_shader(entry, program))
        shader->users++;
}

static void scene3d_drop_shader(Scene3dEntry* entry, NativeGlResource program, bool retire = false) {
    if (auto* shader = scene3d_find_shader(entry, program)) {
        assert(shader->users);
        shader->users--;
        shader->retire_when_unused |= retire;
    }
}

static void scene3d_retire_unused_shaders(Scene3dEntry* entry) {
    size_t kept = 0;
    for (size_t i = 0; i < entry->shader_program_count; i++) {
        const auto& shader = entry->shader_programs[i];
        if (shader.retire_when_unused && !shader.users && !shader.effect) {
            native_gl_release(entry->graphics, shader.program);
            entry->stats.patch_material_programs_retired++;
        } else {
            entry->shader_programs[kept++] = shader;
        }
    }
    entry->stats.shader_programs = entry->shader_program_count = kept;
}

static Scene3dShader* scene3d_stage_shader(Scene3dBuild* build, Scene3dShader* shader) {
    for (auto* staged = build->staged_shaders; staged; staged = staged->next)
        if (staged->resident == shader)
            return &staged->copy;
    auto* staged = (Scene3dStagedShader*)pool_alloc(build->lookup_pool, sizeof(Scene3dStagedShader));
    if (!staged)
        return nullptr;
    *staged = {shader, *shader, build->staged_shaders};
    if (shader->uniform_count) {
        const size_t size = shader->uniform_count * sizeof(Scene3dShaderUniform);
        staged->copy.uniforms = (Scene3dShaderUniform*)pool_alloc(build->lookup_pool, size);
        if (!staged->copy.uniforms)
            return nullptr;
        // reflection modifies the component counts, but does not sample or write the uniform values.
        memcpy(staged->copy.uniforms, shader->uniforms, size);
    }
    build->staged_shaders = staged;
    return &staged->copy;
}

static bool scene3d_shader_has_program(const Scene3dShader* shader, NativeGlResource program) {
    for (size_t i = 0; i < shader->validated_program_count; i++)
        if (shader->validated_programs[i].id == program.id)
            return true;
    return false;
}

static void scene3d_commit_shaders(Scene3dEntry* entry, Scene3dStagedShader* first) {
    for (auto* staged = first; staged; staged = staged->next) {
        auto& live = *staged->resident;
        const auto& copy = staged->copy;
        for (unsigned i = 0; i < live.uniform_count; i++)
            live.uniforms[i].components = copy.uniforms[i].components;
        live.validated_programs = copy.validated_programs;
        live.validated_program_count = copy.validated_program_count;
        live.validated_program_capacity = copy.validated_program_capacity;
    }
    entry->stats.shader_programs = entry->shader_program_count;
}

// each pass composites the selected depth and simultaneously selects the
// next nearer one. Equal-depth fragments blend together in submission order.
// The depth test still runs on the original opaque buffer for each sample.
static const char* scene3d_layer_prefix = R"GLSL(
#define SCENE_DEPTH_LAYERS 1
uniform float scene_layer_mode;
layout(location=0) out vec4 fragment_color;
layout(location=1) out float scene_layer_next;
bool scene_layer_candidate;
#define main scene_layer_shade
)GLSL";
static const char* scene3d_layer_body = R"GLSL(
#undef main
void main() {
    scene_layer_next = -1.0;
    float z = clamp(gl_FragCoord.z, 0.0, 1.0);
    float limit = 2.0;
    if (scene_layer_mode > 1.5) {
        ivec2 p = ivec2(gl_FragCoord.xy);
        limit = texelFetch(scene_layer_buffer, p, 0).r;
#ifdef SCENE_LAYER_MS
        for (int i=1; i<int(scene_layer_mode)-1; ++i)
            limit = max(limit,texelFetch(scene_layer_buffer,p,i).r);
#endif
    }
    scene_layer_candidate = scene_layer_mode > 0.5 && z != limit;
    scene_layer_shade();
    if (scene_layer_mode > 0.5 && z != limit) {
        if (z > limit) discard;
        scene_layer_next = z;
        fragment_color = vec4(0.0);
    }
}
)GLSL";

// SH6: the projection under construction reuses a program linked by an earlier one
static NativeGlResource scene3d_shader_program(Scene3dBuild* build, Scene3dShader* shader,
                                               const Scene3dInstanceData* data, unsigned data_count,
                                               const Scene3dGeometry& geometry, bool private_material,
                                               bool retained_material = false, bool shadow_depth = false) {
    Scene3dEntry* entry = build->entry;
    static const char* types[] = {"float", "vec2", "vec3", "vec4"};
    StrBuf* vertex = strbuf_new();
    strbuf_append_str(vertex, scene3d_shader_common);
    if (shader->clock_input) strbuf_append_str(vertex, "uniform float scene_clock;\n");
    strbuf_append_str(vertex, scene3d_shader_inputs);
    if (shader->skin_input) strbuf_append_str(vertex, scene3d_shader_skin);
    strbuf_append_format(vertex, "layout(location=3) in %s color;\n", geometry.rgba ? "vec4" : "vec3");
    // the locations scene3d_mesh_vertices binds: attribute lanes from 8, then instance data
    unsigned location = 8;
    for (unsigned i = 0; i < geometry.attribute_count; i++)
        strbuf_append_format(vertex, "layout(location=%u) in %s %s;\n", location++,
                             types[geometry.attributes[i].components - 1], geometry.attributes[i].name);
    for (unsigned i = 0; i < data_count; i++)
        strbuf_append_format(vertex, "layout(location=%u) in %s %s;\n", location++, types[data[i].components - 1],
                             data[i].name);
    strbuf_append_str(vertex, "#line 1\n");
    strbuf_append_str(vertex, shader->vertex);
    StrBuf* fragment = strbuf_new();
    strbuf_append_str(fragment, scene3d_shader_common);
    if (shader->clock_input) strbuf_append_str(fragment, "uniform float scene_clock;\n");
    if (shader->environment_input && !shadow_depth) {
        strbuf_append_str(fragment, scene3d_cube_uv);
        strbuf_append_str(fragment, scene3d_shader_environment);
    }
    const bool layered = shader->depth_layers && !shadow_depth;
    if (layered) {
        strbuf_append_str(fragment, scene3d_layer_prefix);
        strbuf_append_str(fragment, entry->projection.antialias ?
            "#define SCENE_LAYER_MS 1\nuniform sampler2DMS scene_layer_buffer;\n" :
            "uniform sampler2D scene_layer_buffer;\n");
    } else strbuf_append_str(fragment, "out vec4 fragment_color;\n");
    strbuf_append_str(fragment, "#line 1\n");
    strbuf_append_str(fragment, shadow_depth ? (shader->shadow_fragment ? shader->shadow_fragment :
                                               "void main(){fragment_color=vec4(1.0);}") : shader->fragment);
    if (layered) strbuf_append_str(fragment, scene3d_layer_body);
    NativeGlResource program = scene3d_cached_program(entry, vertex->str, fragment->str,
                                                       shadow_depth ? "shader shadow caster" : "shader material",
                                                        build->patching,
                                                        build->patching && private_material);
    strbuf_free(vertex);
    strbuf_free(fragment);
    const char* host[28] = {"model_matrix", "view_matrix", "projection_matrix", "camera_position"};
    unsigned host_count = 4;
    if (layered) {
        host[host_count++] = "scene_layer_buffer";
        host[host_count++] = "scene_layer_mode";
    }
    if (shader->clock_input) host[host_count++] = "scene_clock";
    if (shader->shadow_cascades)
        for (const char* name : scene3d_shader_cascade_names) host[host_count++] = name;
    else if (shader->shadow_input)
        for (const char* name : scene3d_shader_shadow_names) host[host_count++] = name;
    if (shader->environment_input) {
        host[host_count++] = "scene_environment";
        host[host_count++] = "scene_environment_intensity";
        host[host_count++] = "scene_environment_active";
    }
    if (shader->shadow_caster) host[host_count++] = "scene_shadow_pass";
    if (shader->depth_input) {
        host[host_count++] = "scene_depth";
        host[host_count++] = "scene_depth_size";
    }
    if (shader->skin_input) {
        host[host_count++] = "scene_skin_palette";
        host[host_count++] = "scene_skin_active";
    }
    // a material's bindings are shared by its draws; validate each linked variant once per projection.
    if (!program.id) {
        build->needs_compile = build->patching && private_material;
        return {};
    }
    if (!scene3d_shader_has_program(shader, program)) {
        if (build->patching && (!private_material || retained_material)) {
            shader = scene3d_stage_shader(build, shader);
            if (!shader) {
                scene3d_fail(entry, "shader binding staging allocation failed");
                return {};
            }
            if (scene3d_shader_has_program(shader, program))
                return program;
        }
        if (!scene3d_shader_validate(build, shader->uniforms, shader->uniform_count, program, host, host_count,
                                     shader->shadow_input, shader->shadow_caster, false, shader->depth_input))
            return {};
        if (shader->validated_program_count == SIZE_MAX ||
            !lam::pool_grow_array(entry->projection.pool, &shader->validated_programs,
                &shader->validated_program_capacity, shader->validated_program_count + 1, (size_t)4)) {
            scene3d_fail(entry, "shader validation cache allocation failed");
            return {};
        }
        shader->validated_programs[shader->validated_program_count++] = program;
    }
    if (program.id && shader->shadow_input && !scene3d_shadow_blank(entry)) return {};
    return program;
}
// programs the finished projection no longer uses are released; a failed one keeps them all
static void scene3d_shader_prune(Scene3dEntry* entry) {
    size_t kept = 0;
    for (size_t i = 0; i < entry->shader_program_count; i++) {
        if (entry->shader_programs[i].generation == entry->projection_generation)
            entry->shader_programs[kept++] = entry->shader_programs[i];
        else
            native_gl_release(entry->graphics, entry->shader_programs[i].program);
    }
    entry->shader_program_count = kept;
    entry->stats.shader_programs = kept;
}

// one retained triangle serves simulation, postprocessing and output without duplicated uploads.
static bool scene3d_fullscreen(Scene3dEntry* entry) {
    if (entry->fullscreen_triangle.id)
        return true;
    const float corners[] = {-1, -1, 0, 3, -1, 0, -1, 3, 0};
    if (!entry->fullscreen_buffer.id)
        entry->fullscreen_buffer = native_gl_buffer(entry->graphics, corners, sizeof(corners), false);
    NativeGlAttribute attribute = {entry->fullscreen_buffer, 0, 3, 0, 0, 0};
    if (entry->fullscreen_buffer.id)
        entry->fullscreen_triangle = native_gl_vertices(entry->graphics, &attribute, 1, {});
    return entry->fullscreen_triangle.id || scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
}

// SH5: a simulation pass draws one full-screen triangle into each variable's next records
static const char* scene3d_fullscreen_vertex = R"GLSL(
layout(location=0) in vec3 position;
void main() { gl_Position = vec4(position.xy, 0.0, 1.0); }
)GLSL";
static NativeGlResource scene3d_fullscreen_program(Scene3dEntry* entry, const char* fragment, const char* version) {
    StrBuf* vertex = strbuf_create(version);
    strbuf_append_str(vertex, scene3d_fullscreen_vertex);
    NativeGlResource program = native_gl_program(entry->graphics, vertex->str, fragment);
    strbuf_free(vertex);
    return program;
}
static bool scene3d_graphics_prepare(Scene3dEntry *entry, UiContext *ui, bool standalone = false) {
    if (entry->graphics)
        return true;
    // a patch stages the incoming draws while the previous scene can still render.
    constexpr unsigned scene_resource_slots = 8192;
    if (standalone && !ui->window) {
        // an offscreen model has no page compositor and needs only the scene's own context.
        if (!radiant_platform_init(true)) return scene3d_fail(entry, "native graphics host unavailable");
        entry->graphics = native_gl_create(true, entry->diagnostic, sizeof(entry->diagnostic), nullptr, scene_resource_slots);
        native_gl_configure_scene_budget(entry->graphics);
        return entry->graphics != nullptr;
    }
    if (ui && ui->export_native_graphics && !ui_context_enable_native_graphics(ui)) {
        ui->render_failed = true;
        return scene3d_fail(entry, "native graphics host unavailable for export");
    }
    // the window presenter's share group lets it composite the scene's published target (Q7)
    entry->graphics = native_gl_create(ui && ui->window, entry->diagnostic, sizeof(entry->diagnostic),
                                       ui ? ui->window : nullptr, scene_resource_slots);
    native_gl_configure_scene_budget(entry->graphics);
    return entry->graphics != nullptr;
}
// the particle owner can allocate/recover device state before the first scene projection.
static bool scene3d_particle_acquire(void *owner, NativeGlContext **graphics, NativeGlResource *triangle,
                                     NativeGlResource *program) {
    auto *entry = (Scene3dEntry *)owner;
    auto *ui = (UiContext *)entry->document->js.host_ui_context;
    if (!scene3d_graphics_prepare(entry, ui) || !scene3d_fullscreen(entry))
        return false;
    if (!entry->particle_program.id)
        entry->particle_program =
            scene3d_fullscreen_program(entry, scene3d_particle_gpu_fragment(), "#version 330 core\n");
    if (!entry->particle_program.id)
        return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    *graphics = entry->graphics;
    *triangle = entry->fullscreen_triangle;
    *program = entry->particle_program;
    return true;
}
// material, simulation and image-pass uniforms share reflection, sampling and numeric updates.
static bool scene3d_bind_uniforms(Scene3dEntry* entry, NativeGlResource program, Scene3dShaderUniform* uniforms,
                                  unsigned count, NativeGlDraw* draw) {
    for (unsigned i = 0; i < count; i++) {
        const Scene3dShaderUniform* u = &uniforms[i];
        if (u->texture.id || u->simulation || u->picture || u->post_target) {
            if (draw->binding_count >= NATIVE_GL_BINDING_LIMIT)
                return scene3d_fail(entry, "shader sampler quota exceeded");
            draw->bindings[draw->binding_count++] =
                u->texture.id ? NativeGlBinding{u->name, u->texture, NATIVE_GL_BIND_TEXTURE}
                : u->picture  ? NativeGlBinding{u->name, entry->picture_targets[u->picture - 1].target,
                                               NATIVE_GL_BIND_FLOAT}
                : u->post_target ? NativeGlBinding{u->name, entry->post_target_textures[u->post_target - 1].target,
                                                  NATIVE_GL_BIND_FLOAT}
                              : NativeGlBinding{u->name, u->simulation->variables[u->variable].state[u->simulation->current],
                                               NATIVE_GL_BIND_FLOAT};
        } else if (u->components &&
                   !scene3d_uniform(entry, program, u->name, u->values, u->components, u->length / u->components))
            return false;
    }
    return true;
}
static bool scene3d_effect_numbers(Scene3dEntry* entry, DomElement* node, bool unreal, float* strength,
                                   float* threshold, float* radius) {
    return (scene3d_animated_number(entry, node, "strength", unreal ? .32f : 1.f, strength) && *strength >= 0 &&
            scene3d_animated_number(entry, node, "threshold", unreal ? .82f : 1.f, threshold) && *threshold >= 0 &&
            scene3d_animated_number(entry, node, "radius", unreal ? .55f : 2.f, radius) && *radius >= 0 &&
            (!unreal || *radius <= 1)) ||
           scene3d_fail(entry, "bloom strength, threshold and radius must be finite nonnegative numbers");
}
// SH16/SH18: a target's size, a `resolution-scale` of the view's raster in (0, 1] (default 1) or an integer
// `width` and `height` from 1 to 4096, never both; `scale` is 0 for a fixed size
static bool scene3d_target_size(DomElement* node, float* scale, unsigned* width, unsigned* height) {
    bool sized = scene3d_present(node, "width") || scene3d_present(node, "height");
    float s = 1, w = 0, h = 0;
    if ((sized && scene3d_present(node, "resolution-scale")) || !scene3d_number(node, "resolution-scale", 1, &s) ||
        !(s > 0 && s <= 1) ||
        (sized && (!scene3d_number(node, "width", 0, &w) || !scene3d_number(node, "height", 0, &h) || w < 1 ||
                   h < 1 || w > 4096 || h > 4096 || floorf(w) != w || floorf(h) != h)))
        return false;
    *scale = sized ? 0 : s;
    *width = (unsigned)w; // INT_CAST_OK: validated integer texel counts
    *height = (unsigned)h;
    return true;
}
// texels along one axis: a share of the raster (at least one), or the fixed size
static unsigned scene3d_target_extent(float scale, unsigned fixed, unsigned raster) {
    return scale ? (unsigned)fmaxf(1.f, floorf(scale * (float)raster)) : fixed; // INT_CAST_OK: texel count
}
// SH16: the chain's <target> children, found before materials, simulations and effects resolve their samplers:
// an ID without dots unique among pictures and targets, `resolution-scale` of the postprocessing raster in (0, 1]
// (default 1) or an integer `width` and `height` from 1 to 4096, and `mipmaps`
static bool scene3d_find_post_targets(Scene3dBuild* build) {
    Scene3dProjection* p = &build->entry->projection;
    DomElement* chain = nullptr;
    for (DomNode* child = build->root->first_child; child && !chain; child = child->next_sibling)
        if (child->is_element() && scene3d_tag(child->as_element(), "postprocessing"))
            chain = child->as_element();
    for (DomNode* child = chain ? chain->first_child : nullptr; child; child = child->next_sibling) {
        if (!child->is_element() || !scene3d_tag(child->as_element(), "target"))
            continue;
        DomElement* node = child->as_element();
        if (p->post_target_count >= SCENE_POST_TARGET_LIMIT)
            return scene3d_fail(build->entry, "postprocessing holds at most sixteen targets");
        Scene3dPostTarget* target = &p->post_targets[p->post_target_count];
        const char* id = scene3d_text(node, "id");
        if (!id || !*id || strchr(id, '.') || strlen(id) >= sizeof(target->id) || scene3d_picture_find(build, id) ||
            scene3d_post_target_find(build, id) || node->first_child ||
            !scene3d_target_size(node, &target->scale, &target->width, &target->height) ||
            !scene3d_flag(node, "mipmaps", false, &target->mipmaps))
            return scene3d_fail(build->entry, "postprocessing target requires an ID without dots and a resolution-scale in (0, 1] or integer width and height from 1 to 4096");
        str_copy(target->id, sizeof(target->id), id, strlen(id));
        target->writer = -1;
        p->post_target_count++;
    }
    return true;
}
static bool scene3d_build_effects(Scene3dBuild* build) {
    Scene3dEntry* entry = build->entry;
    Scene3dProjection* p = &entry->projection;
    DomElement* chain = nullptr;
    bool display = false;
    unsigned half_written = 0, history = 0, half_history = 0;
    for (DomNode* child = build->root->first_child; child; child = child->next_sibling)
        if (child->is_element() && scene3d_tag(child->as_element(), "postprocessing")) {
            if (chain)
                return scene3d_fail(entry, "scene accepts one postprocessing chain");
            chain = child->as_element();
        }
    for (DomNode* child = chain ? chain->first_child : nullptr; child; child = child->next_sibling)
        if (child->is_element()) {
            DomElement* node = child->as_element();
            const char *type = scene3d_text(node, "type"), *domain = scene3d_text(node, "domain");
            if (scene3d_tag(node, "target"))
                continue; // SH16: found by scene3d_find_post_targets
            if (!scene3d_tag(node, "effect") || node->first_child || p->effect_count >= SCENE_EFFECT_LIMIT)
                return scene3d_fail(entry, "postprocessing requires at most sixteen effect children");
            Scene3dEffect* effect = &p->effects[p->effect_count++];
            effect->source = dom_node_ref(node);
            effect->half_target = -1;
            effect->output = -1;
            if (type && !strcmp(type, "bloom"))
                effect->kind = SCENE_EFFECT_BLOOM;
            else if (type && !strcmp(type, "fxaa"))
                effect->kind = SCENE_EFFECT_FXAA;
            else if (type && !strcmp(type, "shader")) {
                if (!scene3d_legacy_glsl(build)) return false;
                effect->kind = SCENE_EFFECT_SHADER;
            } else
                return scene3d_fail(entry, "unknown postprocessing effect");
            const char* profile = scene3d_text(node, "profile");
            if (scene3d_present(node, "profile") && (effect->kind != SCENE_EFFECT_BLOOM || !profile ||
                (strcmp(profile, "simple") && strcmp(profile, "unreal"))))
                return scene3d_fail(entry, "invalid unreal bloom profile");
            effect->unreal_bloom = profile && !strcmp(profile, "unreal");
            effect->display = domain ? !strcmp(domain, "display") : effect->kind == SCENE_EFFECT_FXAA;
            if ((domain && strcmp(domain, "linear") && strcmp(domain, "display")) ||
                (effect->kind == SCENE_EFFECT_BLOOM && effect->display) ||
                (effect->kind == SCENE_EFFECT_FXAA && !effect->display) || (display && !effect->display))
                return scene3d_fail(entry, "postprocessing requires linear effects before display effects");
            display = effect->display;
            if (effect->display)
                p->display_effects++;
            else
                p->linear_effects++;
            const char* target = scene3d_text(node, "half-target");
            if (target) {
                if (!strcmp(target, "a")) effect->half_target = 0;
                else if (!strcmp(target, "b")) effect->half_target = 1;
                else return scene3d_fail(entry, "postprocessing half-target must be a or b");
            }
            bool background_input;
            if (!scene3d_flag(node, "sample-sequence", false, &effect->sample_sequence) ||
                !scene3d_flag(node, "background-input", false, &background_input) ||
                !scene3d_flag(node, "depth-input", false, &effect->depth_input) ||
                !scene3d_shadow_input(node, &effect->shadow_input, &effect->shadow_cascades) ||
                !scene3d_flag(node, "half-a-input", false, &effect->half_input[0]) ||
                !scene3d_flag(node, "half-b-input", false, &effect->half_input[1]) ||
                !scene3d_flag(node, "history-input", false, &effect->history_input))
                return scene3d_fail(entry, "postprocessing inputs must be boolean");
            // SH16: `output` names the chain target this effect writes, its one writer
            if (scene3d_present(node, "output")) {
                const char* output = scene3d_text(node, "output");
                unsigned k = output ? scene3d_post_target_find(build, output) : 0;
                if (!k)
                    return scene3d_fail(entry, "postprocessing output names no target of the chain");
                if (effect->half_target >= 0 || effect->history_input)
                    return scene3d_fail(entry, "postprocessing output requires a target ID, without half-target or history-input");
                if (p->post_targets[k - 1].writer >= 0)
                    return scene3d_fail(entry, "postprocessing target requires exactly one writer");
                effect->output = (int)k - 1;
            }
            unsigned inputs = (effect->half_input[0] ? 1u : 0u) | (effect->half_input[1] ? 2u : 0u);
            if ((effect->kind != SCENE_EFFECT_SHADER || effect->display) &&
                (effect->half_target >= 0 || effect->output >= 0 || effect->depth_input || effect->shadow_input ||
                 effect->history_input || background_input || inputs))
                return scene3d_fail(entry, "postprocessing inputs require a linear shader effect");
            if (effect->sample_sequence && (!effect->history_input || effect->half_target >= 0))
                return scene3d_fail(entry, "a sample sequence requires main-chain shader history");
            p->background_input |= background_input;
            // one retained history per target: the main chain's color, or a half target that effect alone
            // writes (so its previous content is its own last output)
            unsigned slot = effect->half_target >= 0 ? 2u << effect->half_target : 1u,
                     half = effect->half_target >= 0 ? 1u << effect->half_target : 0u;
            if (effect->history_input && (history & slot))
                return scene3d_fail(entry, "postprocessing history input allows one shader effect per target");
            if ((half & half_history) || (effect->history_input && (half & half_written)))
                return scene3d_fail(entry, "postprocessing history target must have one writer");
            if (effect->history_input) {
                history |= slot;
                half_history |= half;
            }
            if ((inputs & ~half_written) || (effect->half_target >= 0 && (inputs & (1u << effect->half_target))))
                return scene3d_fail(entry, "postprocessing half inputs must name an earlier different target");
            half_written |= half;
            if (effect->kind == SCENE_EFFECT_BLOOM) {
                float strength, threshold, radius;
                if (p->background[3] != 1)
                    return scene3d_fail(entry, "bloom currently requires an opaque viewport background");
                if (!scene3d_effect_numbers(entry, node, effect->unreal_bloom, &strength, &threshold, &radius))
                    return false;
            }
            if (effect->kind != SCENE_EFFECT_SHADER) {
                if (!scene3d_value(node, "uniforms").isNull())
                    return scene3d_fail(entry, "built-in effects take numeric options, not uniforms");
                continue;
            }
            const char* body = scene3d_text(node, "fragment");
            if (!body || !*body)
                return scene3d_fail(entry, "shader effect requires a fragment source");
            if (!scene3d_shader_uniforms(build, node, true, &effect->uniforms, &effect->uniform_count, nullptr, 2))
                return false;
            // SH16: a target is sampled only after its writer drew it; this effect's own output is not yet written
            for (unsigned u = 0; u < effect->uniform_count; u++)
                if (effect->uniforms[u].post_target && p->post_targets[effect->uniforms[u].post_target - 1].writer < 0)
                    return scene3d_fail(entry, "postprocessing targets are sampled only by effects after their writer");
            if (effect->output >= 0)
                p->post_targets[effect->output].writer = (int)p->effect_count - 1;
            StrBuf* vertex = strbuf_create("#version 330 core\n");
            strbuf_append_str(vertex, scene3d_fullscreen_vertex);
            StrBuf* fragment = strbuf_create(scene3d_post_header);
            strbuf_append_str(fragment, "#define main effect_main\n#line 1\n");
            strbuf_append_str(fragment, body);
            // Main color effects preserve silhouette alpha. Auxiliary targets retain the
            // shader's alpha for data such as volume transmittance.
            strbuf_append_str(fragment, effect->half_target >= 0 || effect->output >= 0
                ? "\n#undef main\nvoid main(){effect_main();}\n"
                : "\n#undef main\nvoid main(){effect_main();fragment_color.a=texture(color_input,gl_FragCoord.xy/resolution).a;}\n");
            effect->program = scene3d_cached_program(entry, vertex->str, fragment->str, "shader effect");
            strbuf_free(vertex);
            strbuf_free(fragment);
            const char* host[40] = {"color_input", "resolution"};
            unsigned host_count = 2;
            if (effect->depth_input) {
                const char* depth[] = {"scene_depth", "scene_depth_size", "scene_projection", "scene_inv_projection",
                                       "scene_camera_world", "scene_camera_position", "scene_view"};
                for (const char* name : depth) host[host_count++] = name;
            }
            if (effect->sample_sequence) host[host_count++] = "scene_sample_index";
            if (effect->history_input) {
                const char* previous[] = {"scene_history", "scene_history_valid", "scene_previous_depth",
                                          "scene_previous_projection", "scene_previous_inv_projection",
                                          "scene_previous_view", "scene_previous_camera_world"};
                for (const char* name : previous) host[host_count++] = name;
            }
            if (effect->shadow_cascades)
                for (const char* name : scene3d_shader_cascade_names) host[host_count++] = name;
            else if (effect->shadow_input)
                for (const char* name : scene3d_shader_shadow_names) host[host_count++] = name;
            if (effect->half_input[0]) host[host_count++] = "scene_half_a";
            if (effect->half_input[1]) host[host_count++] = "scene_half_b";
            if (!effect->program.id ||
                !scene3d_shader_validate(build, effect->uniforms, effect->uniform_count, effect->program, host,
                                         host_count, effect->shadow_input, false, true) ||
                (effect->shadow_input && !scene3d_shadow_blank(entry)))
                return false;
            scene3d_find_shader(entry, effect->program)->effect = true;
        }
    for (unsigned k = 0; k < p->post_target_count; k++)
        if (p->post_targets[k].writer < 0)
            return scene3d_fail(entry, "postprocessing target requires exactly one writer");
    return true;
}
static void scene3d_simulation_release(NativeGlContext* graphics, Scene3dSimulation* simulation) {
    for (unsigned v = 0; v < simulation->variable_count; v++) {
        Scene3dVariable* variable = &simulation->variables[v];
        // a lost context has already destroyed the GPU objects
        if (graphics)
            for (NativeGlResource resource : {variable->state[0], variable->state[1], variable->program})
                native_gl_release(graphics, resource);
        if (variable->initial)
            mem_free(variable->initial);
    }
    if (graphics)
        native_gl_release(graphics, simulation->program);
    mem_free(simulation);
}
// SH12: a joint shader writes variable `variable` as `next_<variable>`, so no other name may take that one
static bool scene3d_simulation_output_name(const char* name, const char* variable) {
    return !strncmp(name, "next_", 5) && !strcmp(name + 5, variable);
}
// the host declares every variable's sampler, the grid size, the step and (SH14) the simulated time the
// step reaches ahead of the authored body; a variable's own shader writes `fragment_color`, a joint
// shader (SH12) `next_<name>` for each variable
static NativeGlResource scene3d_simulation_program(Scene3dEntry* entry, const char* const* names, unsigned count,
                                                   const char* shader, bool joint, bool scratch, const char* vertex = nullptr) {
    StrBuf* fragment = strbuf_new();
    strbuf_append_str(fragment, "#version 330 core\nuniform vec2 resolution;\nuniform float delta, step_time;\n");
    for (unsigned k = 0; !scratch && k < count; k++)
        strbuf_append_format(fragment, "uniform sampler2D %s;\n", names[k]);
    for (unsigned k = 0; joint && k < count; k++)
        strbuf_append_format(fragment, "layout(location = %u) out vec4 next_%s;\n", k, names[k]);
    if (!joint)
        strbuf_append_str(fragment, "out vec4 fragment_color;\n");
    strbuf_append_str(fragment, "#line 1\n");
    strbuf_append_str(fragment, shader);
    NativeGlResource program = vertex ? native_gl_program(entry->graphics, vertex, fragment->str) :
        scene3d_fullscreen_program(entry, fragment->str, "#version 330 core\n");
    strbuf_free(fragment);
    return program;
}
// SH5/SH6: a <simulation> of one to four <variable>s, reused across projections while its structure is
// unchanged. Each variable has its own shader, or (SH12) the simulation's one `shader` computes them all.
// SH15: declared (found or made, and registered for the projection) before any simulation's uniforms
// resolve, so a sampler can name a simulation declared after its own (scene3d_simulation_bind).
static bool scene3d_simulation_declare(Scene3dBuild* build, DomElement* node) {
    Scene3dEntry* entry = build->entry;
    Pool* pool = entry->projection.pool;
    const char* id = scene3d_text(node, "id");
    if (!scene3d_legacy_glsl(build)) return false;
    const char* joint = scene3d_text(node, "shader");
    if (joint && !*joint)
        return scene3d_fail(entry, "a simulation shader requires GLSL text");
    const char* scatter = scene3d_text(node, "scatter-vertex");
    bool manual, active_rows, scatter_points;
    if (!scene3d_flag(node, "manual", false, &manual) || !scene3d_flag(node, "active-rows", false, &active_rows) ||
        !scene3d_flag(node, "scatter-points", false, &scatter_points) || (scatter_points && !scatter) ||
        (scatter && (!manual || joint)) || (active_rows && (!manual || !joint)))
        return scene3d_fail(entry, "manual scatter needs a variable shader, active rows need a joint shader");
    bool field_grid, scratch, linear;
    if (!scene3d_flag(node, "field-grid", false, &field_grid) ||
        !scene3d_flag(node, "linear-filter", false, &linear) ||
        !scene3d_flag(node, "scratch", false, &scratch) || ((field_grid || scratch) && (!manual || scatter || active_rows)))
        return scene3d_fail(entry, "field-grid and scratch require a manual full-grid simulation");
    float width, height, timestep;
    if (!id || !*id || strlen(id) >= sizeof(Scene3dSimulation::id) || strchr(id, '.') ||
        !scene3d_number(node, "width", 0, &width) || !scene3d_number(node, "height", 0, &height) ||
        !scene3d_number(node, "timestep", 1.0f / 60, &timestep) || width < 1 || height < 1 || floorf(width) != width ||
        floorf(height) != height || (field_grid ? width > 4096 || height > 4096 : width * height > SCENE_SIMULATION_RECORDS) || !(timestep > 0 && timestep <= 1))
        return scene3d_fail(
            entry,
            "simulation requires a valid ID and timestep and dimensions within its grid profile");
    unsigned records = (unsigned)(width * height);
    struct {
        const char *name, *shader;
        float* initial;
        unsigned length, channels;
    } authored[SCENE_VARIABLE_LIMIT];
    unsigned count = 0;
    float shape[] = {width, height, timestep, joint ? 1.0f : 0.0f, float(manual), float(active_rows), float(scatter_points), float(scratch), float(field_grid), float(linear)};
    uint64_t key =
        hash_fnv1a_64_extend(hash_fnv1a_64_extend_cstr(HASH_FNV1A_64_OFFSET_BASIS, id), shape, sizeof(shape));
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            DomElement* element = child->as_element();
            if (!scene3d_tag(element, "variable") || count >= SCENE_VARIABLE_LIMIT || element->first_child)
                return scene3d_fail(entry, "simulation requires one to four variable children");
            auto& v = authored[count++];
            const char* format = scene3d_text(element, "format");
            v.channels = !format || !strcmp(format,"rgba32f") ? 4 : !strcmp(format,"rg32f") ? 2 : !strcmp(format,"r32f") ? 1 : 0;
            if (!v.channels || (field_grid && scene3d_present(element,"initial")))
                return scene3d_fail(entry,"large fields initialize on GPU and require a supported float format");
            key = hash_fnv1a_64_extend(key, &v.channels, sizeof(v.channels));
            v.name = scene3d_text(element, "name");
            v.shader = scene3d_text(element, "shader");
            if (!v.name || !scene3d_shader_name(v.name, true) || (joint ? v.shader != nullptr : !v.shader || !*v.shader) ||
                !scene3d_numbers(element, "initial", pool, &v.initial, &v.length, records * 4) ||
                (v.length && v.length != records * 4))
                return scene3d_fail(entry, "simulation variable requires a GLSL name, a shader unless the simulation has "
                                           "one, and 4 initial numbers per record");
            for (unsigned k = 0; k + 1 < count; k++)
                if (!strcmp(authored[k].name, v.name))
                    return scene3d_fail(entry, "duplicate simulation variable");
            key = hash_fnv1a_64_extend_cstr(hash_fnv1a_64_extend_cstr(key, v.name), joint ? "" : v.shader);
            if (v.length)
                key = hashmap_xxhash3(v.initial, v.length * sizeof(float), key, 0);
        }
    if (scatter) key = hash_fnv1a_64_extend_cstr(key, scatter);
    if (!count || (scatter && count != 1))
        return scene3d_fail(entry, "simulation requires one to four variable children, one for scatter");
    if (joint)
        key = hash_fnv1a_64_extend_cstr(key, joint);
    for (unsigned k = 0; joint && k < count; k++)
        for (unsigned j = 0; j < count; j++)
            if (scene3d_simulation_output_name(authored[j].name, authored[k].name))
                return scene3d_fail(entry, "simulation variable takes another variable's output name");
    Scene3dSimulation* simulation = nullptr;
    for (unsigned i = 0; i < entry->simulation_count && !simulation; i++)
        if (entry->simulations[i]->key == key && !strcmp(entry->simulations[i]->id, id))
            simulation = entry->simulations[i];
    if (!simulation) {
        if (entry->simulation_count >= sizeof(entry->simulations) / sizeof(entry->simulations[0]))
            return scene3d_fail(entry, "simulation quota exceeded");
        if (!scene3d_fullscreen(entry))
            return false;
        simulation = (Scene3dSimulation*)mem_calloc(1, sizeof(Scene3dSimulation), MEM_CAT_RENDER);
        if (!simulation)
            return false;
        str_copy(simulation->id, sizeof(simulation->id), id, strlen(id));
        simulation->manual = manual;
        simulation->scratch = scratch;
        simulation->scatter = scatter != nullptr;
        simulation->scatter_points = scatter_points;
        simulation->active_rows = active_rows;
        simulation->key = key;
        simulation->timestep = timestep;
        simulation->width = (unsigned)width;
        simulation->height = (unsigned)height;
        simulation->variable_count = count;
        const char* names[SCENE_VARIABLE_LIMIT];
        for (unsigned v = 0; v < count; v++)
            names[v] = authored[v].name;
        bool made = true;
        for (unsigned v = 0; v < count && made; v++) {
            Scene3dVariable* variable = &simulation->variables[v];
            str_copy(variable->name, sizeof(variable->name), authored[v].name, strlen(authored[v].name));
            if (authored[v].length) {
                variable->initial = (float*)mem_alloc(records * 4 * sizeof(float), MEM_CAT_RENDER);
                if (!variable->initial) { made = false; break; }
                memcpy(variable->initial, authored[v].initial, records * 4 * sizeof(float));
            }
            for (unsigned side = 0; side < (scratch ? 1u : 2u); side++)
                variable->state[side] = native_gl_field_target(entry->graphics, simulation->width, simulation->height, authored[v].channels, linear);
            if (!joint)
                variable->program = scene3d_simulation_program(entry, names, count, authored[v].shader, false, scratch, scatter);
            made = variable->state[0].id && (scratch || variable->state[1].id) && (joint || variable->program.id);
        }
        if (made && joint) {
            simulation->program = scene3d_simulation_program(entry, names, count, joint, true, scratch);
            made = simulation->program.id != 0;
        }
        if (!made) {
            char message[2048];
            snprintf(message, sizeof(message), "simulation %s: %s", id, native_gl_diagnostic(entry->graphics));
            scene3d_simulation_release(entry->graphics, simulation);
            return scene3d_fail(entry, message);
        }
        entry->simulations[entry->simulation_count++] = simulation;
    }
    simulation->generation = entry->projection_generation + 1;
    simulation->source = dom_node_ref(node);
    simulation->uniforms = nullptr;
    simulation->uniform_count = 0;
    return true;
}
// SH13/SH15: a declared simulation's uniforms. Samplers read textures (data such as rest records) or a
// variable of any other simulation of the projection, bound at its latest records when each step runs
// (scene3d_simulations_advance steps them in time order); a simulation reads its own records through its
// variables' names, never as a sampler.
static bool scene3d_simulation_bind(Scene3dBuild* build, DomElement* node) {
    Scene3dEntry* entry = build->entry;
    const char* id = scene3d_text(node, "id");
    Scene3dSimulation* simulation = scene3d_simulation_find(build, id, strlen(id));
    if (!simulation)
        return scene3d_fail(entry, "simulation was not declared for this projection");
    const bool joint = simulation->program.id != 0;
    const unsigned count = simulation->variable_count;
    Scene3dShaderUniform* uniforms;
    unsigned uniform_count;
    bool timed = false;
    if (!scene3d_shader_uniforms(build, node, true, &uniforms, &uniform_count, nullptr, 1))
        return false;
    for (unsigned i = 0; i < uniform_count; i++) {
        // pictures are drawn with the view, after the simulations have stepped
        if (uniforms[i].picture)
            return scene3d_fail(entry, "a simulation cannot sample a picture");
        if (uniforms[i].simulation == simulation)
            return scene3d_fail(entry, "shader uniform names no simulation variable");
        timed = timed || (!strcmp(uniforms[i].name, "time") && uniforms[i].length == 1);
        for (unsigned k = 0; k < count; k++)
            if (!strcmp(uniforms[i].name, simulation->variables[k].name) ||
                (joint && scene3d_simulation_output_name(uniforms[i].name, simulation->variables[k].name)))
                return scene3d_fail(entry, "simulation uniform repeats a variable or output name");
    }
    if (!timed && !simulation->manual)
        return scene3d_fail(entry, "simulation requires a numeric time uniform");
    simulation->uniforms = uniforms;
    simulation->uniform_count = uniform_count;
    const char* host[3 + SCENE_VARIABLE_LIMIT] = {"resolution", "delta", "step_time"};
    for (unsigned v = 0; v < count; v++)
        host[3 + v] = simulation->variables[v].name;
    for (unsigned v = 0; v < (joint ? 1 : count); v++)
        if (!scene3d_shader_validate(build, uniforms, uniform_count,
                                     joint ? simulation->program : simulation->variables[v].program, host, 3 + (simulation->scratch ? 0 : count)))
            return false;
    return true;
}
// simulations come before materials, so material uniforms can name their variables; pictures are found
// before simulations, so a simulation naming one is refused as such (SH13). Every simulation is declared
// before any binds its uniforms (SH15).
static bool scene3d_build_simulations(Scene3dBuild* build) {
    unsigned requested = 0;
    for (unsigned i = 0; i < build->definition_count; i++) {
        if (!scene3d_tag(build->definitions[i].source, "simulation"))
            continue;
        if (++requested > SCENE_SIMULATION_LIMIT)
            return scene3d_fail(build->entry, "simulation quota exceeded");
        if (!scene3d_simulation_declare(build, build->definitions[i].source))
            return false;
    }
    for (unsigned i = 0; i < build->definition_count; i++)
        if (scene3d_tag(build->definitions[i].source, "simulation") &&
            !scene3d_simulation_bind(build, build->definitions[i].source))
            return false;
    return true;
}
// Every <picture> first, wherever it stands, so material uniforms can name one before its content is
// projected: an ID, an integer size of 1 to 4096 texels or (SH18) a `resolution-scale` of the view's raster,
// `mipmaps`, the `background` it clears to, `depth-buffer` (SH17) and `after-view` (SH18).
static bool scene3d_find_pictures(Scene3dBuild* build, DomElement* node, bool enclosed) {
    Scene3dProjection* p = &build->entry->projection;
    for (DomNode* child = node->first_child; child; child = child->next_sibling) {
        if (!child->is_element())
            continue;
        DomElement* element = child->as_element();
        bool picture = scene3d_tag(element, "picture");
        if (picture) {
            if (enclosed)
                return scene3d_fail(build->entry, "pictures cannot sit inside environments, LODs or pictures");
            if (p->picture_count >= SCENE_PICTURE_LIMIT)
                return scene3d_fail(build->entry, "a scene holds at most eight pictures");
            Scene3dPicture* record = &p->pictures[p->picture_count];
            const char* id = scene3d_text(element, "id");
            // a dotted sampler name is a simulation variable, so a picture ID holds no dot; unlike a target, a
            // picture states its size
            if (!id || !*id || strchr(id, '.') || strlen(id) >= sizeof(record->id) || scene3d_picture_find(build, id) ||
                !(scene3d_present(element, "width") || scene3d_present(element, "resolution-scale")) ||
                !scene3d_target_size(element, &record->scale, &record->width, &record->height))
                return scene3d_fail(build->entry, "picture requires a unique ID without dots and integer width and height from 1 to 4096, or a resolution-scale in (0, 1]");
            if (!scene3d_flag(element, "mipmaps", false, &record->mipmaps) ||
                !scene3d_flag(element, "depth-buffer", true, &record->depth_buffer) ||
                !scene3d_flag(element, "after-view", false, &record->after_view) ||
                !scene3d_color(element, "background", "transparent", record->background))
                return scene3d_fail(build->entry, "invalid picture mipmaps flag or background, or depth-buffer or after-view flag");
            record->source = dom_node_ref(element);
            str_copy(record->id, sizeof(record->id), id, strlen(id));
            p->picture_count++;
        }
        // an environment is captured on its own and an LOD draws one level, so neither holds a picture
        if (!scene3d_find_pictures(build, element, enclosed || picture || scene3d_tag(element, "environment") ||
                                                       scene3d_tag(element, "lod")))
            return false;
    }
    return true;
}
// simulations the finished projection no longer declares are released with their state
static void scene3d_simulation_prune(Scene3dEntry* entry) {
    unsigned kept = 0;
    for (unsigned i = 0; i < entry->simulation_count; i++) {
        Scene3dSimulation* simulation = entry->simulations[i];
        if (simulation->generation == entry->projection_generation)
            entry->simulations[kept++] = simulation;
        else
            scene3d_simulation_release(entry->graphics, simulation);
    }
    entry->simulation_count = kept;
}
// one fixed step: each variable's next records from every variable's current ones, one pass per variable
// or (SH12) one pass writing them all
static bool scene3d_simulation_pass(Scene3dEntry* entry, Scene3dSimulation* simulation, unsigned records = 0) {
    NativeGlContext* graphics = entry->graphics;
    unsigned next = simulation->scratch ? 0 : 1 - simulation->current;
    float resolution[2] = {(float)simulation->width, (float)simulation->height}, delta = (float)simulation->timestep;
    // SH14: several steps of one frame share its uniforms, so each learns the time it reaches from the host
    float step_time = (float)(simulation->clock + simulation->timestep);
    bool joint = simulation->program.id != 0;
    NativeGlResource outputs[SCENE_VARIABLE_LIMIT];
    for (unsigned v = 0; v < simulation->variable_count; v++)
        outputs[v] = simulation->variables[v].state[next];
    for (unsigned v = 0; v < (joint ? 1 : simulation->variable_count); v++) {
        NativeGlResource program = joint ? simulation->program : simulation->variables[v].program;
        const float zero[4] = {};
        unsigned rows = simulation->active_rows ? (records + simulation->width - 1) / simulation->width : 0;
        bool begun = joint ? native_gl_begin_records(graphics, outputs, simulation->variable_count, rows)
                           : native_gl_begin_region(graphics, outputs[v], 0, 0, simulation->width, simulation->height, simulation->scatter ? zero : nullptr);
        if (!begun || !scene3d_uniform(entry, program, "resolution", resolution, 2, 1) ||
            !scene3d_uniform(entry, program, "delta", &delta, 1, 1) ||
            !scene3d_uniform(entry, program, "step_time", &step_time, 1, 1))
            return false;
        NativeGlDraw draw = {program, entry->fullscreen_triangle, 3, 1, false, false, 2, false};
        if (simulation->scatter) {
            if (simulation->scatter_points) {
                draw.mode = NATIVE_GL_DRAW_POINTS;
                draw.count = 1;
            }
            draw.depth_test = false;
            draw.instances = records;
            draw.transparent = draw.additive = true;
        }
        if (!scene3d_bind_uniforms(entry, program, simulation->uniforms, simulation->uniform_count, &draw))
            return false;
        for (unsigned k = 0; !simulation->scratch && k < simulation->variable_count; k++) {
            const Scene3dVariable* variable = &simulation->variables[k];
            draw.bindings[draw.binding_count++] = {variable->name, variable->state[simulation->current],
                                                   NATIVE_GL_BIND_FLOAT};
        }
        if (!native_gl_draw(graphics, &draw))
            return false;
    }
    simulation->current = next;
    entry->stats.simulation_steps++;
    return true;
}

static Scene3dSimulation* scene3d_manual_simulation(Scene3dEntry* entry, const char* id) {
    for (unsigned i = 0; i < entry->simulation_count; ++i) {
        auto* sim = entry->simulations[i];
        if (sim->manual && sim->started && sim->generation == entry->projection_generation && !strcmp(sim->id, id))
            return sim;
    }
    return nullptr;
}

bool scene3d_control_steps(Scene3dEntry* entry, const char* const* passes, unsigned pass_count,
                           unsigned iterations, unsigned records) {
    if (!pass_count || pass_count > SCENE_SIMULATION_LIMIT || !iterations || iterations > SCENE_SIMULATION_STEPS ||
        !records || records > 65536) return false;
    Scene3dSimulation* pipeline[SCENE_SIMULATION_LIMIT];
    for (unsigned i = 0; i < pass_count; ++i) {
        pipeline[i] = scene3d_manual_simulation(entry, passes[i]);
        if (!pipeline[i] || (pipeline[i]->active_rows && records > pipeline[i]->width * pipeline[i]->height))
            return false;
    }
    NativeGlCurrent current(entry->graphics);
    for (unsigned step = 0; step < iterations; ++step)
        for (unsigned i = 0; i < pass_count; ++i) {
            if (!scene3d_simulation_pass(entry, pipeline[i], records)) return false;
            pipeline[i]->clock += pipeline[i]->timestep;
        }
    ++entry->driven_revision;
    return true;
}

bool scene3d_control_records(Scene3dEntry* entry, const char* id, const char* field, unsigned first,
                             unsigned count, float* values, bool write) {
    auto* sim = scene3d_manual_simulation(entry, id);
    if (!sim || first > sim->width * sim->height || count > sim->width * sim->height - first) return false;
    for (unsigned i = 0; i < sim->variable_count; ++i) {
        auto& var = sim->variables[i];
        if (strcmp(var.name, field)) continue;
        NativeGlCurrent current(entry->graphics);
        auto target = var.state[sim->current];
        while (count) {
            unsigned x = first % sim->width, y = first / sim->width;
            unsigned width = count < sim->width - x ? count : sim->width - x;
            unsigned height = width == sim->width ? count / width : 1;
            size_t lanes = 4u * width * height;
            bool ok = write ? native_gl_float_target_update_region(entry->graphics, target, x, y, width, height, values, lanes)
                            : native_gl_float_target_read(entry->graphics, target, x, y, width, height, values, lanes);
            if (!ok) return false;
            first += width * height;
            count -= width * height;
            values += lanes;
        }
        if (write) ++entry->driven_revision;
        return true;
    }
    return false;
}

// SH5: each simulation advances in fixed steps up to its `time` uniform; time going back restarts it.
// SH15: the steps of all simulations run in time order: the step that ends first goes first, and of steps
// ending together (within a microsecond) the earlier declared simulation's. A simulation sampling another
// thus reads it as of its own step: a coupled pair with one timestep alternates step by step.
static bool scene3d_simulations_advance(Scene3dEntry* entry) {
    double now[SCENE_SIMULATION_LIMIT];
    unsigned steps[SCENE_SIMULATION_LIMIT] = {};
    for (unsigned i = 0; i < entry->simulation_count; i++) {
        Scene3dSimulation* simulation = entry->simulations[i];
        now[i] = 0;
        for (unsigned u = 0; u < simulation->uniform_count; u++)
            if (!strcmp(simulation->uniforms[u].name, "time"))
                now[i] = simulation->uniforms[u].values[0];
        // the clock may lead `now` by the step tolerance; only a real rewind restarts
        if (!simulation->started || (!simulation->manual && now[i] + 1e-3 < simulation->clock)) {
            for (unsigned v = 0; v < simulation->variable_count; v++) {
                const Scene3dVariable& var = simulation->variables[v];
                NativeGlResource target = var.state[simulation->current];
                const float clear[4] = {};
                if (!(var.initial ? native_gl_float_target_update(entry->graphics, target, var.initial) :
                      native_gl_begin_region(entry->graphics, target, 0, 0, simulation->width, simulation->height, clear)))
                    return false;
            }
            simulation->clock = 0;
            simulation->started = true;
        }
    }
    for (;;) {
        Scene3dSimulation* next = nullptr;
        unsigned chosen = 0;
        for (unsigned i = 0; i < entry->simulation_count; i++) {
            Scene3dSimulation* simulation = entry->simulations[i];
            if (simulation->manual) continue;
            double end = simulation->clock + simulation->timestep;
            if (end <= now[i] + 1e-4 && steps[i] < SCENE_SIMULATION_STEPS &&
                (!next || end < next->clock + next->timestep - 1e-6)) {
                next = simulation;
                chosen = i;
            }
        }
        if (!next)
            break;
        if (!scene3d_simulation_pass(entry, next))
            return false;
        next->clock += next->timestep;
        steps[chosen]++;
    }
    // far behind after a long seek: resynchronize rather than stall the frame
    for (unsigned i = 0; i < entry->simulation_count; i++) {
        Scene3dSimulation* simulation = entry->simulations[i];
        if (!simulation->manual && simulation->clock + simulation->timestep <= now[i])
            simulation->clock = now[i];
    }
    return true;
}

static bool scene3d_drawable_values(Scene3dEntry* entry, DomElement* node, Scene3dMesh* mesh) {
    Scene3dTopology kind = mesh->geometry->topology;
    if (kind == SCENE_TRIANGLES)
        return true;
    const char* mode = scene3d_text(node, "size-mode");
    if (mode && strcmp(mode, "screen") && strcmp(mode, "world"))
        return scene3d_fail(entry, "size-mode must be screen or world");
    mesh->screen_size = mode ? !strcmp(mode, "screen") : kind != SCENE_SPRITE;
    mesh->drawable_size[0] = mesh->drawable_size[1] = 1;
    mesh->drawable_center[0] = mesh->drawable_center[1] = .5f;
    if (kind == SCENE_SPRITE) {
        bool present;
        if (!scene3d_components(node, "size", mesh->drawable_size, 2, &present) ||
            !scene3d_components(node, "center", mesh->drawable_center, 2, &present))
            return scene3d_fail(entry, "sprite size and center require two numbers");
        AnimationValue value = {};
        if (scene3d_animation_value(entry->animation, node, "size", &value))
            for (unsigned c = 0; c < 2; c++)
                mesh->drawable_size[c] = (float)value.numbers[c];
        if (scene3d_animation_value(entry->animation, node, "center", &value))
            for (unsigned c = 0; c < 2; c++)
                mesh->drawable_center[c] = (float)value.numbers[c];
    } else {
        if (!scene3d_animated_number(entry, node, kind == SCENE_POINTS ? "size" : "width", 1, &mesh->drawable_size[0]))
            return scene3d_fail(entry, "drawable size must be a positive number");
        mesh->drawable_size[1] = mesh->drawable_size[0];
    }
    for (unsigned c = 0; c < 2; c++)
        if (!isfinite(mesh->drawable_size[c]) || mesh->drawable_size[c] <= 0 || !isfinite(mesh->drawable_center[c]))
            return scene3d_fail(entry, "drawable size must be positive and its center finite");
    return true;
}
static void scene3d_link_draw(Scene3dEntry* entry, Scene3dMesh* mesh) {
    auto*& geometry = mesh->geometry->consumers;
    mesh->geometry_next = geometry;
    if (geometry)
        geometry->geometry_previous = mesh;
    geometry = mesh;
    if (mesh->vertex_owner && mesh->vertex_owner == mesh->geometry->unit_owner)
        mesh->geometry->unit_users++;

    auto*& material = mesh->material->consumers;
    mesh->material_next = material;
    if (material)
        material->material_previous = mesh;
    material = mesh;

    scene3d_use_shader(entry, mesh->program);
}

static void scene3d_unlink_draw(Scene3dEntry* entry, Scene3dMesh* mesh) {
    if (mesh->geometry_previous)
        mesh->geometry_previous->geometry_next = mesh->geometry_next;
    else
        mesh->geometry->consumers = mesh->geometry_next;
    if (mesh->geometry_next)
        mesh->geometry_next->geometry_previous = mesh->geometry_previous;
    auto* geometry = mesh->geometry;
    if (mesh->vertex_owner && mesh->vertex_owner == geometry->unit_owner && --geometry->unit_users == 0) {
        geometry->retiring_unit_next = entry->projection.retiring_units;
        entry->projection.retiring_units = geometry;
    }
    if (mesh->material_previous)
        mesh->material_previous->material_next = mesh->material_next;
    else
        mesh->material->consumers = mesh->material_next;
    if (mesh->material_next)
        mesh->material_next->material_previous = mesh->material_previous;
    scene3d_drop_shader(entry, mesh->program);
}

static void scene3d_drain_unit_bindings(Scene3dEntry* entry) {
    auto& queue = entry->projection.retiring_units;
    while (auto* geometry = queue) {
        queue = geometry->retiring_unit_next;
        geometry->retiring_unit_next = nullptr;
        if (geometry->unit_users)
            continue;
        native_gl_release(entry->graphics, geometry->unit_vertices);
        geometry->unit_owner->value = {};
        geometry->unit_vertices = {};
        entry->stats.patch_shared_vertex_arrays_retired++;
    }
}

static NativeGlResource scene3d_mesh_vertices(NativeGlContext* graphics, const Scene3dGeometry& geometry,
                                              const Scene3dMesh& mesh) {
    NativeGlAttribute attributes[16] = {};
    unsigned count = 0;
    for (unsigned lane = 0; lane < SCENE_LANE_COUNT; lane++)
        if (geometry.lanes & (1u << lane)) {
            const auto& field = scene3d_lanes[lane];
            unsigned stride = geometry.morph_count > 2 && lane >= 8 ? SCENE_MORPH_STRIDE : geometry.vertex_stride;
            attributes[count++] = {geometry.vertices, field.location,
                                   lane == 3 && !geometry.rgba ? 3 : field.components,
                                   stride, geometry.offsets[lane], 0};
        }
    // SH3: a mesh without instance matrices reads the identity as constant columns. A one-matrix buffer
    // stepped once over all instances (a divisor above 1) sends the draw down macOS GL's CPU vertex path (RI-325).
    for (unsigned i = 0; i < 4; i++) {
        if (mesh.instances.id) {
            attributes[count++] = {mesh.instances, i + 4, 4, 16 * sizeof(float), i * 4 * sizeof(float), 1};
            continue;
        }
        attributes[count] = {{}, i + 4, 4};
        attributes[count++].value[i] = 1.f;
    }
    // SH9: attribute lanes take the shader inputs from location 8, then instance data follows
    unsigned location = 8;
    for (unsigned i = 0; i < geometry.attribute_count; i++)
        attributes[count++] = {geometry.vertices, location++, geometry.attributes[i].components,
                               geometry.vertex_stride, geometry.attributes[i].offset, 0};
    for (unsigned i = 0; i < mesh.retained_data_count; i++)
        attributes[count++] = {mesh.instance_data[i], location++, mesh.retained_data[i].components, 0, 0, 1};
    return native_gl_vertices(graphics, attributes, count, geometry.indices);
}

static bool scene3d_shared_unit(Scene3dBuild* build, Scene3dGeometry* geometry, Scene3dMesh* mesh) {
    if (geometry->unit_vertices.id) {
        mesh->vertices = geometry->unit_vertices;
        mesh->vertex_owner = geometry->unit_owner;
        return true;
    }
    Scene3dDrawStorage* staged = build->patching ? scene3d_shared_asset_storage(build) : nullptr;
    if (build->patching && !staged)
        return false;
    if (const auto* binding = build->staged_units.get({geometry, nullptr})) {
        mesh->vertices = binding->staged->value;
        mesh->vertex_owner = geometry->unit_owner ? geometry->unit_owner : binding->staged;
        return true;
    }
    mesh->vertices = scene3d_mesh_vertices(build->entry->graphics, *geometry, *mesh);
    Scene3dResourceSlot* owner = nullptr;
    if (!scene3d_resource(build, mesh->vertices, false, geometry->vertex_owner ? &owner : nullptr, staged))
        return false;
    if (staged) {
        if (!build->staged_units.initialized() && !build->staged_units.init(16))
            return scene3d_fail(build->entry, "vertex array staging allocation failed");
        build->staged_units.set({geometry, owner});
        if (build->staged_units.oom())
            return scene3d_fail(build->entry, "vertex array staging allocation failed");
        mesh->vertex_owner = geometry->unit_owner ? geometry->unit_owner : owner;
    } else {
        geometry->unit_vertices = mesh->vertices;
        geometry->unit_owner = mesh->vertex_owner = owner;
    }
    return true;
}

static bool scene3d_mesh_record(Scene3dBuild* build, Scene3dGeometry* geometry, Scene3dMaterial* material,
                                const Scene3dMatrix& world, const float* matrices, unsigned count, bool clockwise,
                                const Scene3dMatrix& local_instance = scene3d_identity(),
                                const Scene3dInstanceData* data = nullptr, unsigned data_count = 0) {
    Scene3dProjection* p = &build->entry->projection;
    if (p->mesh_count >= (build->patching ? 2 : 1) * SCENE3D_NODE_LIMIT)
        return scene3d_fail(build->entry, "draw record quota exceeded");
    Pool* pool = build->draw_pool();
    Scene3dMesh* mesh = (Scene3dMesh*)pool_calloc(pool, sizeof(Scene3dMesh));
    if (!mesh)
        return false;
    mesh->geometry = geometry;
    mesh->material = material;
    mesh->world = world;
    mesh->clockwise = geometry->topology == SCENE_TRIANGLES && clockwise;
    mesh->instance_count = count;
    mesh->instance_color = !material->shader && data_count == 1 && !strcmp(data[0].name, "instance_color");
    if (data_count) {
        mesh->retained_data = (Scene3dInstanceData*)pool_alloc(pool, data_count * sizeof(Scene3dInstanceData));
        if (!mesh->retained_data) return false;
        memcpy(mesh->retained_data, data, data_count * sizeof(Scene3dInstanceData));
        mesh->retained_data_count = data_count;
        mesh->retained_data_capacity = count;
        if (!matrices && !scene3d_instance_stream_capacity(build->mesh_source, count, &mesh->retained_data_capacity))
            return scene3d_fail(build->entry, "instance-capacity must cover the instance count and fit the instance quota");
        for (unsigned i = 0; i < data_count; i++) {
            float* values = (float*)pool_calloc(pool, mesh->retained_data_capacity * data[i].components * sizeof(float));
            if (!values) return false;
            memcpy(values, data[i].values, count * data[i].components * sizeof(float));
            mesh->retained_data[i].values = values;
        }
    }
    mesh->pose = build->pose;
    mesh->local_instance = local_instance;
    mesh->visible = true;
    if (!scene3d_number(build->mesh_source, "render-order", 0, &mesh->render_order))
        return scene3d_fail(build->entry, "invalid mesh render order");
    mesh->lod = build->lod;
    if (!scene3d_flag(build->mesh_source, "frustum-culling", true, &mesh->frustum_culling))
        return scene3d_fail(build->entry, "invalid frustum-culling flag");
    float* bounds;
    unsigned bound_count;
    mesh->authored_bounds = scene3d_present(build->mesh_source, "bounds");
    if (!scene3d_numbers(build->mesh_source, "bounds", pool, &bounds, &bound_count, 6) ||
        (mesh->authored_bounds && bound_count != 6))
        return scene3d_fail(build->entry, "bounds requires six ordered finite numbers");
    if (mesh->authored_bounds) {
        mesh->bounds_lo = {bounds[0], bounds[1], bounds[2]};
        mesh->bounds_hi = {bounds[3], bounds[4], bounds[5]};
        if (bounds[0] > bounds[3] || bounds[1] > bounds[4] || bounds[2] > bounds[5])
            return scene3d_fail(build->entry, "bounds requires six ordered finite numbers");
    }
    mesh->layer = build->layer;
    mesh->picture = build->picture;
    // a picture's content draws into its texture, so it cannot also sample it
    if (mesh->layer == SCENE_LAYER_PICTURE && material->shader)
        for (unsigned u = 0; u < material->shader->uniform_count; u++)
            if (material->shader->uniforms[u].picture == mesh->picture + 1u)
                return scene3d_fail(build->entry, "a picture's content cannot sample its own picture");
    // SH18: the view's depth is complete, and not being drawn, only once the view's draws are done
    if (material->shader && material->shader->depth_input &&
        !(mesh->layer == SCENE_LAYER_PICTURE && build->entry->projection.pictures[mesh->picture].after_view))
        return scene3d_fail(build->entry, "shader depth input requires after-view picture content");
    mesh->instance_hash = matrices ? hashmap_xxhash3(matrices, count * 16 * sizeof(float), count, 0) : 0;
    for (unsigned i = 0; i < data_count; i++)
        mesh->instance_hash =
            hashmap_xxhash3(data[i].values, count * data[i].components * sizeof(float), mesh->instance_hash, 0);
    mesh->instance_matrices = matrices;
    if (!scene3d_drawable_values(build->entry, build->mesh_source, mesh))
        return false;
    bool shaded = material->shader != nullptr;
    // skin lanes share locations with instance data; morph lanes remain unavailable to custom shaders.
    if (shaded && geometry->morph_count)
        return scene3d_fail(build->entry, "shader materials cannot draw skinned or morphed geometry");
    if (shaded && (geometry->bone_index_count || scene3d_text(build->mesh_source, "skeleton")) &&
        !material->shader->skin_input)
        return scene3d_fail(build->entry, "shader materials cannot draw skinned or morphed geometry without skin input");
    if (shaded && material->shader->skin_input && data_count)
        return scene3d_fail(build->entry, "shader skin input cannot share instance data locations");
    if (shaded && geometry->attribute_count + data_count > SCENE3D_SHADER_INPUT_LIMIT)
        return scene3d_fail(build->entry, "geometry attributes and instance data share at most 6 shader inputs");
    for (unsigned a = 0; shaded && a < geometry->attribute_count; a++)
        for (unsigned i = 0; i < data_count; i++)
            if (!strcmp(geometry->attributes[a].name, data[i].name))
                return scene3d_fail(build->entry, "geometry attributes and instance data need distinct names");
    // SP3: meshes cast and receive unless they opt out; it matters only once a light casts
    if (!scene3d_flag(build->mesh_source, "cast-shadow", geometry->topology == SCENE_TRIANGLES, &mesh->cast_shadow) ||
        !scene3d_flag(build->mesh_source, "receive-shadow", geometry->topology == SCENE_TRIANGLES,
                      &mesh->receive_shadow))
        return scene3d_fail(build->entry, "invalid mesh shadow flags");
    if (!scene3d_number(build->mesh_source, "shadow-cull-distance", 0, &mesh->shadow_cull_distance) ||
        mesh->shadow_cull_distance < 0)
        return scene3d_fail(build->entry, "invalid shadow cull distance");
    if (geometry->topology != SCENE_TRIANGLES && (mesh->cast_shadow || mesh->receive_shadow))
        return scene3d_fail(build->entry, "unlit drawables do not cast or receive shadows");
    mesh->instance_mirrored = clockwise != (scene3d_determinant(world.v) < 0);
    if (geometry->morph_count) {
        float* values;
        unsigned count;
        if (!scene3d_numbers(build->mesh_source, "morph-weights", pool, &values, &count, ANIMATION_VALUE_COMPONENT_LIMIT) ||
            count != geometry->morph_count)
            return scene3d_fail(build->entry, "morph weights must match the geometry targets");
        if (count > 2) {
            mesh->wide_morph_weights = (float*)pool_calloc(pool, count * 2 * sizeof(float));
            if (!mesh->wide_morph_weights) return scene3d_fail(build->entry, "morph weights allocation failed");
            mesh->wide_morph_base_weights = mesh->wide_morph_weights + count;
        }
        for (unsigned target = 0; target < count; target++)
            if (mesh->wide_morph_weights)
                mesh->wide_morph_base_weights[target] = mesh->wide_morph_weights[target] = values[target];
            else mesh->morph_base_weights[target] = mesh->morph_weights[target] = values[target];
        pool_free(pool, values);
    }
    const char* skeleton = scene3d_text(build->mesh_source, "skeleton");
    if (skeleton || geometry->bone_index_count) {
        Scene3dDefinition* rig = scene3d_definition(build, nullptr, skeleton, "skeleton");
        bool visible;
        unsigned bones = rig ? scene3d_count_bones(rig->source) : 0;
        if (bones > SCENE_BONE_LIMIT)
            return scene3d_fail(build->entry, "skeleton exceeds 256 bones");
        if (bones) {
            mesh->bones = (DomNodeRef*)pool_calloc(pool, bones * sizeof(DomNodeRef));
            mesh->inverse_bind = (Scene3dMatrix*)pool_calloc(pool, bones * sizeof(Scene3dMatrix));
            mesh->bone_matrices = (Scene3dMatrix*)pool_calloc(pool, bones * sizeof(Scene3dMatrix));
            mesh->authored_bind = (bool*)pool_calloc(pool, bones * sizeof(bool));
            if (!mesh->bones || !mesh->inverse_bind || !mesh->bone_matrices || !mesh->authored_bind)
                return false;
            mesh->bone_capacity = bones;
        }
        if (!rig || !scene3d_collect_bones(build, mesh, rig->source) || !geometry->bone_index_count ||
            mesh->bone_count < geometry->bone_index_count ||
            !scene3d_world(build->entry, build->mesh_source, &mesh->bind_matrix, &visible, true))
            return scene3d_fail(build->entry, "invalid skeleton, bind pose or skin indices");
        if (count != 1 || matrices || memcmp(local_instance.v, scene3d_identity().v, sizeof(local_instance.v)))
            return scene3d_fail(build->entry, "skinned meshes require a single identity instance");
        mesh->palette = native_gl_data_texture(build->entry->graphics, 4, mesh->bone_count);
        if (!scene3d_resource(build, mesh->palette))
            return false;
    }
    float* ring = nullptr;
    unsigned ring_size = 0;
    if (scene3d_present(build->mesh_source, "instance-ring")) {
        if (!matrices || count > 64 || data_count || geometry->topology != SCENE_TRIANGLES || !geometry->index_count ||
            material->shader || mesh->cast_shadow || mesh->bone_count || geometry->morph_count ||
            scene3d_transparent(material, geometry) ||
            !scene3d_numbers(build->mesh_source, "instance-ring", pool, &ring, &ring_size, 4) ||
            ring_size != 4 || ring[2] < 0 || ring[2] >= ring[3])
            return scene3d_fail(build->entry, "instance-ring requires opaque indexed static placements and an ordered XZ ring");
        mesh->instance_hash = hashmap_xxhash3(ring, 4 * sizeof(float), mesh->instance_hash, 0);
        for (unsigned i = 0; i < count; ++i) {
            const float* m = matrices + i * 16;
            float x = m[12] - ring[0], z = m[14] - ring[1], d = x*x + z*z;
            if (d < ring[2] || d >= ring[3]) mesh->ring_excluded |= UINT64_C(1) << i;
        }
        if (!native_gl_instance_ring_supported(build->entry->graphics)) {
            // Keep the same draw on GL 3.3 devices without indirect commands.
            float* accepted = (float*)pool_alloc(pool, count * 16 * sizeof(float));
            if (!accepted) return false;
            unsigned kept = 0;
            for (unsigned i = 0; i < count; ++i) {
                const float* m = matrices + 16 * i;
                if (!(mesh->ring_excluded & (UINT64_C(1) << i)))
                    memcpy(accepted + 16 * kept++, m, 16 * sizeof(float));
            }
            if (!kept) return true;
            matrices = mesh->instance_matrices = accepted;
            count = mesh->instance_count = kept;
            mesh->ring_excluded = 0;
            ring = nullptr;
        }
    }
    bool unit = !matrices;
    const bool shared_unit = unit && count == 1 && !data_count;
    if (shared_unit && (geometry->vertex_owner || (!build->patching && !geometry->branch_local))) {
        if (!scene3d_shared_unit(build, geometry, mesh))
            return false;
    } else {
        mesh->instances =
            unit ? NativeGlResource{} : ring ? native_gl_instance_ring(build->entry->graphics, matrices, count,
                                                             geometry->index_count, ring)
                                   : native_gl_buffer(build->entry->graphics, matrices, count * 16 * sizeof(float), false);
        if (!unit && !scene3d_resource(build, mesh->instances, true))
            return false;
        for (unsigned i = 0; i < data_count; i++) {
            mesh->instance_data[i] = native_gl_buffer(build->entry->graphics, mesh->retained_data[i].values,
                                                       mesh->retained_data_capacity * data[i].components * sizeof(float), false);
            if (!scene3d_resource(build, mesh->instance_data[i], true))
                return false;
        }
        mesh->vertices = scene3d_mesh_vertices(build->entry->graphics, *geometry, *mesh);
        if (!scene3d_resource(build, mesh->vertices, true, geometry->vertex_owner ? &mesh->vertex_owner : nullptr))
            return false;
    }
    if (shaded) {
        mesh->program = scene3d_shader_program(build, material->shader, data, data_count, *geometry,
                                               material->branch_local);
        if (!mesh->program.id) return false;
        if (material->shader->shadow_caster && mesh->cast_shadow) {
            mesh->shader_shadow_program = scene3d_shader_program(build, material->shader, data, data_count,
                *geometry, material->branch_local, false, true);
            if (!mesh->shader_shadow_program.id) return false;
        }
    }
    if (!lam::pool_grow_array(p->pool, &p->meshes, &p->mesh_capacity, p->mesh_count + 1, 16))
        return false;
    mesh->order = p->mesh_count;
    p->meshes[p->mesh_count++] = mesh;
    if (!build->patching)
        scene3d_link_draw(build->entry, mesh);
    return true;
}

static void scene3d_particle_bounds(Scene3dMesh *mesh, const Scene3dEmitterView &view) {
    if (!view.gpu || mesh->authored_bounds)
        return;
    const auto a = mesh->geometry->lo, b = mesh->geometry->hi;
    const float size = view.max_size;
    if (view.billboard) {
        // centers stay in simulation axes; camera-facing geometry needs a world-space sphere later.
        mesh->bounds_lo = view.lo; mesh->bounds_hi = view.hi;
        mesh->particle_radius = size * (view.world ? sqrtf(3.f) : 1.f);
        return;
    }
    if (view.world || view.rotating) {
        // a sphere about the geometry origin encloses every local rotation, including offset geometry.
        Scene3dVec corner = {fmaxf(fabsf(a.x), fabsf(b.x)), fmaxf(fabsf(a.y), fabsf(b.y)),
                              fmaxf(fabsf(a.z), fabsf(b.z))};
        float radius = hypotf(hypotf(corner.x, corner.y), corner.z) * size;
        mesh->bounds_lo = scene3d_sub(view.lo, {radius, radius, radius});
        mesh->bounds_hi = scene3d_add(view.hi, {radius, radius, radius});
        return;
    }
    mesh->bounds_lo = {view.lo.x + fminf(0, a.x * size), view.lo.y + fminf(0, a.y * size),
                       view.lo.z + fminf(0, a.z * size)};
    mesh->bounds_hi = {view.hi.x + fmaxf(0, b.x * size), view.hi.y + fmaxf(0, b.y * size),
                       view.hi.z + fmaxf(0, b.z * size)};
}
bool scene3d_unsigned(DomElement *node, const char *name, unsigned fallback, unsigned limit, unsigned *result) {
    double value;
    if (!scene3d_real(node, name, fallback, &value) || value < 0 || value > limit || floor(value) != value)
        return false;
    *result = (unsigned)value;
    return true;
}

// the same bounded sorting network reads CPU matrices or device-owned GPU poses.
static const char *scene3d_particle_order_fragment = R"GLSL(#version 330 core
uniform sampler2D particle_positions, order_input, order_trails;
uniform vec4 order_trail_info;
uniform mat4 order_view;
uniform vec4 order_controls; // network size, compare stride, admitted input slots, GPU mode
uniform float order_columns;
out vec4 fragment_color;
ivec2 order_cell(uint index) { return ivec2(index % uint(order_columns), index / uint(order_columns)); }
bool before(vec4 a, vec4 b) {
    if (a.z != b.z) return a.z > b.z;
    return a.x != b.x ? a.x < b.x : a.y < b.y;
}
void main() {
    ivec2 cell = ivec2(gl_FragCoord.xy);
    uint index = uint(cell.y) * uint(order_columns) + uint(cell.x);
    if (order_controls.x < 1.0) {
        vec4 value = vec4(0.0, float(index), 0.0, 0.0);
        if (index < uint(order_controls.z)) {
            bool gpu = order_controls.w > 0.5;
            int stride = gpu ? 3 : 5, columns = textureSize(particle_positions, 0).x / stride;
            ivec2 pose = ivec2(int(index) % columns * stride, int(index) / columns);
            vec4 position = texelFetch(particle_positions, pose + ivec2(gpu ? 0 : 3, 0), 0);
            float depth = (order_view * vec4(position.xyz, 1.0)).z;
            bool admitted = !gpu || position.w > 0.0;
            if (order_controls.w > 1.5) {
                int samples = int(order_trail_info.x), head = int(order_trail_info.y), trail_columns = int(order_trail_info.z);
                ivec2 point = ivec2(int(index) % trail_columns * samples + head, int(index) / trail_columns);
                admitted = texelFetch(order_trails, point, 0).w >= 0.0;
            }
            if (admitted && !isnan(depth) && !isinf(depth))
                value = vec4(depth, float(index), 1.0, 0.0);
        }
        fragment_color = value;
        return;
    }
    uint stride = uint(order_controls.y), size = uint(order_controls.x);
    vec4 a = texelFetch(order_input, cell, 0), b = texelFetch(order_input, order_cell(index ^ stride), 0);
    bool minimum = ((index & stride) == 0u) == ((index & size) == 0u);
    fragment_color = minimum == before(a, b) ? a : b;
}
)GLSL";
static bool scene3d_particle_palette(Scene3dEntry *entry, Scene3dMesh *mesh, const Scene3dEmitterView &view) {
    if (view.billboard && (mesh->geometry->lo.z != 0 || mesh->geometry->hi.z != 0))
        return scene3d_fail(entry, "particle billboard: geometry must lie in its local XY plane");
    // carry the draw ordinal in the reserved instance lane; gl_InstanceID can
    // consume an extra input beyond this mesh layout's sixteen device slots.
    mesh->particle_billboard = view.billboard;
    mesh->particle_billboards = view.billboards;
    for (unsigned i = 0; i < view.count; i++) {
        mesh->particle_indices[i * 2] = view.gpu ? view.slots[i] : (float)i;
        mesh->particle_indices[i * 2 + 1] = (float)i;
    }
    if (!native_gl_buffer_update(entry->graphics, mesh->instance_data[0], mesh->particle_indices,
                                  view.count * 2 * sizeof(float))) return false;
    mesh->particle_sheet[0] = (float)view.sheet_columns;
    mesh->particle_sheet[1] = (float)view.sheet_rows;
    mesh->particle_sheet[2] = view.sheet_inset;
    if (view.gpu) {
        mesh->particle_positions = view.gpu_positions;
        mesh->particle_births = view.gpu_births;
        return true;
    }
    // matrix-order colors and matrices share a texel record, so sorting cannot separate them.
    for (unsigned i = 0; i < view.count; i++) {
        memcpy(mesh->particle_palette + i * 20, view.matrices[i].v, 16 * sizeof(float));
        // affine matrices reserve this lane; only the palette copy carries the frame.
        mesh->particle_palette[i * 20 + 3] = (float)view.frames[i];
        if (view.billboard)
            for (unsigned c = 0; c < 3; c++)
                mesh->particle_palette[i * 20 + c * 4 + 7] = view.billboards[i * 3 + c];
        memcpy(mesh->particle_palette + i * 20 + 16, view.colors + i * 4, 4 * sizeof(float));
    }
    return native_gl_float_target_update(entry->graphics, mesh->particle_positions, mesh->particle_palette);
}
static bool scene3d_particle_ordering(Scene3dBuild *build, Scene3dMesh *mesh, unsigned capacity) {
    mesh->particle_order_records = 1;
    while (mesh->particle_order_records < capacity) mesh->particle_order_records *= 2;
    mesh->particle_order_columns = mesh->particle_order_records < 128 ? mesh->particle_order_records : 128;
    for (auto &target : mesh->particle_order) {
        target = native_gl_float_target(build->entry->graphics, mesh->particle_order_columns,
                                         mesh->particle_order_records / mesh->particle_order_columns, false, true);
        if (!scene3d_resource(build, target)) return false;
    }
    // built-in ordering belongs to the scene context, outside authored shader quotas.
    if (!build->entry->particle_order_program.id)
        build->entry->particle_order_program = scene3d_fullscreen_program(build->entry,
            scene3d_particle_order_fragment, "#version 330 core\n");
    mesh->particle_order_program = build->entry->particle_order_program;
    return mesh->particle_order_program.id != 0;
}
static bool scene3d_particle_presentation(Scene3dBuild *build, Scene3dMesh *mesh, const Scene3dEmitterView &view) {
    mesh->gpu_particles = view.gpu;
    mesh->cpu_particles = !view.gpu;
    mesh->particle_fading = view.fading;
    mesh->particle_capacity = view.capacity;
    mesh->particle_columns = view.capacity < 128 ? view.capacity : 128;
    unsigned rows = (view.capacity + mesh->particle_columns - 1) / mesh->particle_columns;
    if (!view.gpu) {
        mesh->particle_palette = (float *)pool_calloc(build->entry->projection.pool,
                                                      mesh->particle_columns * rows * 20 * sizeof(float));
        if (!mesh->particle_palette) return false;
        mesh->particle_positions = native_gl_float_target(build->entry->graphics, mesh->particle_columns * 5, rows, false, true);
        if (!scene3d_resource(build, mesh->particle_positions)) return false;
    }
    return scene3d_particle_ordering(build, mesh, view.capacity) && scene3d_particle_palette(build->entry, mesh, view);
}

static bool scene3d_particle_trail_palette(Scene3dEntry *entry, Scene3dMesh *mesh, const Scene3dEmitterView &view) {
    const auto &trail = view.trail;
    if (!trail.samples) return false;
    mesh->instance_count = view.live;
    mesh->visible &= view.live != 0;
    mesh->particle_fading = view.fading || trail.fade;
    mesh->particle_trail_info[0] = (float)trail.samples;
    mesh->particle_trail_info[1] = (float)trail.head;
    mesh->particle_trail_info[2] = (float)trail.columns;
    mesh->particle_trail_info[3] = trail.lifetime;
    mesh->particle_trail_fade = trail.fade ? 1.f : 0.f;
    mesh->drawable_size[0] = mesh->drawable_size[1] = trail.width;
    mesh->particle_sheet[0] = (float)view.sheet_columns;
    mesh->particle_sheet[1] = (float)view.sheet_rows;
    mesh->particle_sheet[2] = view.sheet_inset;
    if (!mesh->authored_bounds) { mesh->bounds_lo = trail.lo; mesh->bounds_hi = trail.hi; }
    for (unsigned i = 0; i < view.live; i++) {
        mesh->particle_indices[i * 2] = trail.slots[i]; mesh->particle_indices[i * 2 + 1] = (float)i;
    }
    if (view.gpu) {
        mesh->particle_positions = view.gpu_positions; mesh->particle_births = view.gpu_births;
        mesh->particle_trails = trail.target;
        mesh->instance_hash = hashmap_xxhash3(&view.time, sizeof(view.time), view.sequence, 0);
        mesh->instance_hash = hashmap_xxhash3(&trail.target, sizeof(trail.target), mesh->instance_hash, 0);
    } else {
        mesh->instance_hash = hashmap_xxhash3(trail.points, (size_t)trail.records * trail.samples * sizeof(*trail.points), 0, 0);
        mesh->instance_hash = hashmap_xxhash3(trail.styles, trail.records * 12 * sizeof(float), mesh->instance_hash, 0);
    }
    mesh->instance_hash = hashmap_xxhash3(mesh->particle_trail_info, sizeof(mesh->particle_trail_info), mesh->instance_hash, 0);
    return native_gl_buffer_update(entry->graphics, mesh->instance_data[0], mesh->particle_indices, view.live * 2 * sizeof(float)) &&
           (view.gpu || (native_gl_float_target_update(entry->graphics, mesh->particle_positions, trail.styles) &&
                        native_gl_float_target_update(entry->graphics, mesh->particle_trails, (const float *)trail.points)));
}
static bool scene3d_particle_trail_mesh(Scene3dBuild *build, Scene3dMaterial *material,
                                        const Scene3dEmitterView &view, const Scene3dMatrix &world) {
    if (!view.trail.samples) return true;
    auto *pool = build->entry->projection.pool;
    unsigned segments = view.trail.samples - 1, vertices = segments * 4, indices = segments * 6;
    auto *source = (Scene3dGeometrySource *)pool_calloc(pool, sizeof(Scene3dGeometrySource));
    auto *expanded = (Scene3dVertex *)pool_calloc(pool, vertices * sizeof(Scene3dVertex));
    if (!source || !expanded) return false;
    source->vertex_count = vertices; source->index_count = indices;
    source->positions = (float *)pool_calloc(pool, vertices * 3 * sizeof(float));
    source->normals = (float *)pool_calloc(pool, vertices * 3 * sizeof(float));
    source->indices = (uint32_t *)pool_calloc(pool, indices * sizeof(uint32_t));
    if (!source->positions || !source->normals || !source->indices) return false;
    unsigned v = 0, index = 0;
    for (unsigned segment = 0; segment < segments; segment++) {
        Scene3dVertex quad[4] = {};
        for (unsigned corner = 0; corner < 4; corner++) {
            quad[corner].position[0] = (float)segment; quad[corner].position[1] = (float)corner;
            quad[corner].normal[2] = 1;
        }
        scene3d_append_quad(expanded, source->indices, &v, &index, quad, true);
    }
    for (unsigned i = 0; i < vertices; i++) {
        memcpy(source->positions + i * 3, expanded[i].position, 3 * sizeof(float));
        memcpy(source->normals + i * 3, expanded[i].normal, 3 * sizeof(float));
    }
    Scene3dDefinition definition = {}; definition.geometry_source = source;
    auto *geometry = scene3d_geometry(build, &definition);
    auto *slots = (float *)pool_calloc(pool, view.capacity * 2 * sizeof(float));
    if (!geometry || !slots) return false;
    Scene3dInstanceData data = {"particle_indices", slots, 2};
    if (!scene3d_mesh_record(build, geometry, material, view.world ? scene3d_identity() : world, nullptr, view.capacity,
                             false, scene3d_identity(), &data, 1)) return false;
    auto *mesh = build->entry->projection.meshes[build->entry->projection.mesh_count - 1];
    mesh->particle_trail = true; mesh->cpu_particles = !view.gpu; mesh->gpu_particles = view.gpu;
    mesh->particle_capacity = view.capacity;
    mesh->particle_indices = slots; mesh->cast_shadow = mesh->receive_shadow = false;
    if (!view.gpu) {
        mesh->particle_positions = native_gl_float_target(build->entry->graphics, view.trail.columns * 3, view.trail.rows, false, true);
        mesh->particle_trails = native_gl_float_target(build->entry->graphics, view.trail.columns * view.trail.samples,
                                                      view.trail.rows, false, true);
        if (!scene3d_resource(build, mesh->particle_positions) || !scene3d_resource(build, mesh->particle_trails)) return false;
    }
    return scene3d_particle_ordering(build, mesh, view.capacity) && scene3d_particle_trail_palette(build->entry, mesh, view);
}
static bool scene3d_mesh(Scene3dBuild* build, DomElement* node, const Scene3dMatrix& world) {
    build->mesh_source = node;
    bool particles = scene3d_tag(node, "particle-emitter");
    Scene3dProjection* p = &build->entry->projection;
    const char* geometry_ref = scene3d_text(node, "geometry");
    const char* material_ref = scene3d_text(node, "material");
    Scene3dDefinition* gd = geometry_ref ? scene3d_definition(build, nullptr, geometry_ref, "geometry") : nullptr;
    Scene3dDefinition* md = material_ref ? scene3d_definition(build, nullptr, material_ref, "material") : nullptr;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            DomElement* element = child->as_element();
            if (scene3d_tag(element, "geometry") && !gd && !geometry_ref)
                gd = scene3d_definition(build, element, nullptr, "geometry");
            else if (scene3d_tag(element, "material") && !md && !material_ref)
                md = scene3d_definition(build, element, nullptr, "material");
            else {
                // emitter preparation validates these controls before mesh projection.
                const char *controls[] = {"particle-size-curve", "particle-rotation-curve", "particle-collision",
                                          "particle-noise", "particle-color-curve", "particle-opacity-curve", "particle-sheet",
                                          "particle-velocity-curve", "particle-trail"};
                bool control = false;
                if (particles)
                    for (const char *tag : controls)
                        control |= scene3d_tag(element, tag);
                if (!control)
                    return scene3d_fail(build->entry, "mesh requires one geometry and one material");
            }
        }
    if (build->needs_compile)
        return false;
    int kind = particles ? SCENE_TRIANGLES : scene3d_drawable_kind(node->local_name());
    if (gd && gd->thumbnail_skip) return true;
    Scene3dGeometry* geometry = scene3d_geometry(build, gd, (Scene3dTopology)kind);
    if (!geometry)
        return false;
    Scene3dMaterial* material = scene3d_material(build, md);
    if (!material)
        return false;
    if (kind != SCENE_TRIANGLES &&
        (material->lambert || material->standard || material->shader || material->depth_only ||
         scene3d_present(node, "skeleton") || scene3d_present(node, "morph-weights")))
        return scene3d_fail(build->entry, "drawables require basic color without deformation");
    if (material->transmission && material->depth_only)
        return scene3d_fail(build->entry, "transmission requires color output");
    if (particles) {
        if (scene3d_present(node, "instance-colors"))
            return scene3d_fail(build->entry, "instance colors require built-in triangle meshes with instance matrices");
        Scene3dEmitterView view = {};
        if (material->lambert || material->standard || material->shader || material->depth_only ||
            geometry->bone_index_count || geometry->morph_count ||
            scene3d_present(node, "instances") || scene3d_present(node, "instance-count") ||
            !scene3d_value(node, "instance-data").isNull() || scene3d_present(node, "skeleton") ||
            !scene3d_particles_view(build->entry->particles, node, &view))
            return scene3d_fail(
                build->entry,
                "particles: mesh profile requires basic geometry without deformation or authored instances");
        // GPU instances fetch device poses; their retained attribute contains only stable slot IDs.
        float *indices = (float *)pool_calloc(p->pool, view.capacity * 2 * sizeof(float));
        if (!indices) return false;
        Scene3dInstanceData slot = {"particle_indices", indices, 2};
        if (!scene3d_mesh_record(build, geometry, material, view.world ? scene3d_identity() : world,
                                 nullptr, view.capacity,
                                 !view.billboard && (view.world ? view.mirrored : scene3d_determinant(world.v) < 0), scene3d_identity(),
                                 &slot, 1))
            return false;
        auto *mesh = p->meshes[p->mesh_count - 1];
        mesh->instance_count = view.count;
        mesh->visible = view.count != 0;
        mesh->instance_matrices = (const float *)view.matrices;
        mesh->particle_indices = indices;
        if (!scene3d_particle_presentation(build, mesh, view)) return false;
        scene3d_particle_bounds(mesh, view);
        return scene3d_particle_trail_mesh(build, material, view, world);
    }
    Pool* draw_pool = build->draw_pool();
    float* matrices = nullptr;
    unsigned count = 0;
    ItemReader instance_value = scene3d_value(node, "instances");
    if (!instance_value.isNull() && instance_value.isArray() && instance_value.asArray().length() > 0 &&
        instance_value.asArray().get(0).isArray()) {
        ArrayReader instances = instance_value.asArray();
        if ((uint64_t)instances.length() > SCENE3D_INSTANCE_LIMIT)
            return scene3d_fail(build->entry, "instance quota exceeded");
        count = (unsigned)instances.length() * 16;
        matrices = (float*)pool_alloc(draw_pool, count * sizeof(float));
        if (!matrices)
            return false;
        for (unsigned i = 0; i < count / 16; i++) {
            ItemReader instance = instances.get(i);
            if (!instance.isArray() || instance.asArray().length() != 16)
                return scene3d_fail(build->entry, "instance requires a 16-component matrix");
            if (!scene3d_copy_components(nullptr, instance, matrices + i * 16, 16))
                return scene3d_fail(build->entry, "invalid instance matrix");
        }
    } else if (!scene3d_numbers(node, "instances", draw_pool, &matrices, &count, SCENE3D_INSTANCE_LIMIT * 16))
        return scene3d_fail(build->entry, "invalid instance data");
    Scene3dInstanceData data[SCENE_INSTANCE_DATA_LIMIT];
    unsigned data_count = 0, instances = 0;
    if (material->shader) {
        // SH3: `instance-count` draws instances the vertex shader places itself, beside optional matrices
        float requested;
        bool counted = scene3d_present(node, "instance-count");
        if (!scene3d_number(node, "instance-count", 1, &requested) || requested < 1 ||
            requested > SCENE3D_INSTANCE_LIMIT || floorf(requested) != requested || (counted && count) || count % 16)
            return scene3d_fail(build->entry,
                                "instance-count must be an integer in 1..16384 without instance matrices");
        instances = count ? count / 16 : (unsigned)requested;
        Scene3dObjectValue object(node, "instance-data");
        ItemReader authored = object.value;
        if (!authored.isNull()) {
            if (!authored.isMap() || authored.asMap().size() > SCENE_INSTANCE_DATA_LIMIT)
                return scene3d_fail(build->entry, "instance-data must be a map of at most 6 attributes");
            // the iterator points at its reader, which must outlive it
            MapReader map = authored.asMap();
            MapReader::EntryIterator entries = map.entries();
            const char* name;
            ItemReader value;
            while (entries.next(&name, &value)) {
                Scene3dInstanceData* d = &data[data_count++];
                int64_t length = value.isArray() ? value.asArray().length() : -1;
                if (!scene3d_shader_name(name) || length < instances || length > 4 * (int64_t)instances ||
                    length % instances)
                    return scene3d_fail(build->entry,
                                        "instance data needs 1 to 4 numbers per instance under a GLSL name");
                float* values = (float*)pool_alloc(draw_pool, length * sizeof(float));
                if (!values)
                    return false;
                for (int64_t i = 0; i < length; i++)
                    if (!scene3d_scalar(value.asArray().get(i), &values[i]))
                        return scene3d_fail(build->entry, "invalid instance data value");
                str_copy(d->name, sizeof(d->name), name, strlen(name));
                d->values = values;
                d->components = (unsigned)(length / instances);
            }
        }
    } else if (node->has_attribute("instance-count") || !scene3d_value(node, "instance-count").isNull() ||
               !scene3d_value(node, "instance-data").isNull())
        return scene3d_fail(build->entry, "instance-count and instance-data require a shader material");
    Scene3dInstanceData colors = {};
    bool has_colors = scene3d_present(node, "instance-colors");
    if (has_colors) {
        // built-in instance colors read location 8, which attribute lanes also take
        if (material->shader || kind != SCENE_TRIANGLES || !count || count % 16 || geometry->bone_index_count ||
            geometry->morph_count || geometry->attribute_count || scene3d_present(node, "skeleton"))
            return scene3d_fail(build->entry, "instance colors require built-in triangle meshes with instance matrices");
        float* values = nullptr;
        unsigned length = 0;
        if (!scene3d_numbers(node, "instance-colors", draw_pool, &values, &length, SCENE3D_INSTANCE_LIMIT * 3) ||
            length != count / 16 * 3)
            return scene3d_fail(build->entry, "instance colors require three finite values per instance");
        for (unsigned i = 0; i < length; i++)
            if (values[i] < 0)
                return scene3d_fail(build->entry, "instance colors must be nonnegative");
        str_copy(colors.name, sizeof(colors.name), "instance_color", strlen("instance_color"));
        colors.values = values;
        colors.components = 3;
    }
    if (!scene3d_material_matches_geometry(build->entry, *material, *geometry))
        return false;
    Scene3dMatrix identity = scene3d_identity();
    bool authored_matrices = count != 0;
    if (scene3d_present(node, "instance-ring") && (!authored_matrices || count > 64 * 16))
        return scene3d_fail(build->entry, "instance-ring requires 1..64 authored matrices");
    if (!count) {
        matrices = identity.v;
        count = 16;
    }
    if (count % 16)
        return scene3d_fail(build->entry, "instances require 16-component matrices");
    for (unsigned i = 0; i < count; i += 16) {
        const float* m = matrices + i;
        float det = scene3d_determinant(m);
        if (!isfinite(det) || fabsf(det) < 1e-10f || m[3] != 0 || m[7] != 0 || m[11] != 0 || m[15] != 1)
            return scene3d_fail(build->entry, "instance matrix must be nonsingular and affine");
        // batched opaque instances must validate the same composed transform as individual draws.
        Scene3dMatrix instance;
        memcpy(instance.v, m, sizeof(instance.v));
        Scene3dMatrix combined = scene3d_multiply(world, instance);
        for (float component : combined.v)
            if (!isfinite(component))
                return scene3d_fail(build->entry, "instance world transform overflow");
        float combined_det = scene3d_determinant(combined.v);
        if (!isfinite(combined_det) || combined_det == 0)
            return scene3d_fail(build->entry, "mesh normal transform is singular or overflows");
    }
    // the GPU places shader instances, so they stay one batch: neither sorted nor split by winding
    if (material->shader)
        return scene3d_mesh_record(build, geometry, material, world, authored_matrices ? matrices : nullptr, instances,
                                   scene3d_determinant(world.v) < 0, scene3d_identity(), data, data_count);
    // only opacity tracks can change how built-in instances must be sorted.
    if (build->patching && count > 16 && md &&
        scene3d_animation_bound(build->entry->animation, md->source, "opacity"))
        return false;
    // transparent instances need individual world bounds for global back-to-front ordering.
    // mirrored opaque instances share each winding batch so culling stays correct.
    if ((count == 16 && !scene3d_present(node, "instance-ring")) || scene3d_transparent(material, geometry)) {
        for (unsigned i = 0; i < count; i += 16) {
            Scene3dMatrix instance;
            memcpy(instance.v, matrices + i, sizeof(instance.v));
            Scene3dMatrix combined = scene3d_multiply(world, instance);
            Scene3dInstanceData individual = colors;
            if (has_colors) individual.values = colors.values + (i / 16) * 3;
            if (!scene3d_mesh_record(build, geometry, material, combined, nullptr, 1,
                                     scene3d_determinant(combined.v) < 0, instance,
                                     has_colors ? &individual : nullptr, has_colors ? 1 : 0))
                return false;
        }
    } else if (geometry->topology != SCENE_TRIANGLES) {
        if (!scene3d_mesh_record(build, geometry, material, world, matrices, count / 16, false))
            return false;
    } else {
        bool mirrored = scene3d_determinant(world.v) < 0;
        for (unsigned sign = 0; sign < 2; sign++) {
            unsigned amount = 0;
            for (unsigned i = 0; i < count; i += 16)
                if ((scene3d_determinant(matrices + i) < 0) == (sign != 0)) amount++;
            if (!amount) continue;
            // Retain separate arrays: the shadow bounds also read these matrices after projection.
            // keep grouped instance arrays with their draw record for branch-patch rollback.
            float* batch = (float*)pool_alloc(draw_pool, amount * 16 * sizeof(float));
            float* batch_colors = has_colors ? (float*)pool_alloc(draw_pool, amount * 3 * sizeof(float)) : nullptr;
            if (!batch || (has_colors && !batch_colors)) return false;
            unsigned used = 0;
            for (unsigned i = 0; i < count; i += 16)
                if ((scene3d_determinant(matrices + i) < 0) == (sign != 0)) {
                    memcpy(batch + used * 16, matrices + i, 16 * sizeof(float));
                    if (has_colors) memcpy(batch_colors + used * 3, colors.values + (i / 16) * 3, 3 * sizeof(float));
                    used++;
                }
            Scene3dInstanceData grouped = colors;
            grouped.values = batch_colors;
            if (!scene3d_mesh_record(build, geometry, material, world, batch, used, mirrored != (sign != 0),
                                     scene3d_identity(), has_colors ? &grouped : nullptr, has_colors ? 1 : 0))
                return false;
        }
    }
    return true;
}

static bool scene3d_project_dynamic(Scene3dBuild* build, DomElement* node, const Scene3dMatrix& parent,
                                    const Scene3dMatrix& world, bool visible) {
    Scene3dProjection* p = &build->entry->projection;
    if (scene3d_tag(node, "camera")) {
        const char* type = scene3d_text(node, "type");
        float fov, near_plane, far_plane, aspect, view_height;
        bool orthographic = type && !strcmp(type, "orthographic"), infinite_far;
        if (!type || (!orthographic && strcmp(type, "perspective")) ||
            !scene3d_animated_number(build->entry, node, "fov", SCENE_DEFAULT_CAMERA_FOV, &fov) ||
            !scene3d_animated_number(build->entry, node, "near", .1f, &near_plane) ||
            !scene3d_animated_number(build->entry, node, "far", 1000, &far_plane) ||
            !scene3d_animated_number(build->entry, node, "aspect", 0, &aspect) ||
            !scene3d_animated_number(build->entry, node, "view_height", 4, &view_height) ||
            !scene3d_flag(node, "infinite-far", false, &infinite_far) || (orthographic && infinite_far) || fov <= 0 ||
            fov >= 180 || view_height <= 0 || (orthographic ? near_plane < 0 : near_plane <= 0) ||
            (!infinite_far && far_plane <= near_plane) || aspect < 0)
            return scene3d_fail(build->entry, "invalid scene camera");
        Scene3dVec target, up;
        if (!scene3d_camera_targets(node, parent, world, &target, &up))
            return scene3d_fail(build->entry, "invalid camera orientation");
        const char* id = scene3d_text(node, "id");
        if ((build->camera && id && !strcmp(build->camera, id)) || (!build->camera && !p->camera_found)) {
            p->camera_found = true;
            p->camera_world = world;
            p->camera_target = target;
            p->camera_up = up;
            p->fov = fov;
            p->near_plane = near_plane;
            p->far_plane = infinite_far ? INFINITY : far_plane;
            p->aspect = aspect;
            p->orthographic = orthographic;
            p->view_height = view_height;
        }
    } else if (scene3d_tag(node, "light")) {
        const char* type = scene3d_text(node, "type");
        float color[4], ground[4], intensity, distance, angle, penumbra, decay;
        unsigned kind = !type                          ? 3
                        : !strcmp(type, "directional") ? 0
                        : !strcmp(type, "point")       ? 1
                        : !strcmp(type, "spot")        ? 2
                        : !strcmp(type, "hemisphere")  ? 4
                                                       : 3;
        if ((kind == 3 && (!type || strcmp(type, "ambient"))) || !scene3d_animated_color(build->entry, node, color) ||
            !scene3d_animated_number(build->entry, node, "intensity", 1, &intensity) || intensity < 0 ||
            !scene3d_color(node, "ground-color", "#ffffff", ground) ||
            !scene3d_animated_number(build->entry, node, "distance", 0, &distance) || distance < 0 ||
            !scene3d_animated_number(build->entry, node, "angle", (float)M_PI / 3, &angle) || angle <= 0 ||
            angle > (float)M_PI / 2 || !scene3d_animated_number(build->entry, node, "penumbra", 0, &penumbra) ||
            penumbra < 0 || penumbra > 1)
            return scene3d_fail(build->entry, "invalid light");
        if (!scene3d_animated_number(build->entry, node, "decay", 2, &decay) || decay < 0 || !isfinite(decay))
            return scene3d_fail(build->entry, "invalid light decay");
        // shadows (SP3: lights opt in); point-light cube shadows arrive in M5
        bool cast;
        float size, shadow[4], extent, cascades, coverage, split, transition, update_interval;
        if (!scene3d_flag(node, "cast-shadow", false, &cast) ||
            !scene3d_number(node, "shadow-map-size", kind == 0 ? 2048 : 1024, &size) ||
            !(size >= 512 && size <= 4096) || floorf(size) != size ||
            !scene3d_number(node, "shadow-intensity", 1, &shadow[0]) || !(shadow[0] >= 0 && shadow[0] <= 1) ||
            !scene3d_number(node, "shadow-bias", 0, &shadow[1]) || !isfinite(shadow[1]) ||
            !scene3d_number(node, "shadow-normal-bias", 0, &shadow[2]) || !isfinite(shadow[2]) ||
            !scene3d_animated_number(build->entry, node, "shadow-softness", 1.5f, &shadow[3]) ||
            !(shadow[3] >= 0 && shadow[3] <= 16) || !scene3d_number(node, "shadow-extent", 0, &extent) ||
            !(extent >= 0) || !isfinite(extent))
            return scene3d_fail(build->entry, "invalid light shadow");
        if (!scene3d_number(node, "shadow-update-interval", 0, &update_interval) || update_interval < 0)
            return scene3d_fail(build->entry, "invalid shadow update interval");
        if (!scene3d_number(node, "shadow-cascades", 1, &cascades) || cascades < 1 || cascades > 4 ||
            floorf(cascades) != cascades || !scene3d_number(node, "shadow-distance", 500, &coverage) || coverage <= 0 ||
            !scene3d_number(node, "shadow-split", .6f, &split) || split < 0 || split > 1 ||
            !scene3d_number(node, "shadow-transition", .1f, &transition) || transition < 0 || transition > .25f ||
            (kind != 0 && cascades != 1))
            return scene3d_fail(build->entry, "invalid directional shadow cascades");
        if (cast && kind > 2)
            return scene3d_fail(build->entry, "cast-shadow requires a directional, point or spot light");
        // SP5: cube maps stay within 1024 texels a face
        if (kind == 1 && size > 1024)
            return scene3d_fail(build->entry, "point-light shadow maps are at most 1024 texels");
        if (cast && build->layer != SCENE_LAYER_SCENE)
            return scene3d_fail(build->entry, "environment lights cannot cast shadows");
        Scene3dLights* set = build->layer == SCENE_LAYER_SCENE         ? &p->lights
                             : build->layer == SCENE_LAYER_ENVIRONMENT ? &p->environment_lights
                                                                       : &p->unused_lights;
        Scene3dVec origin = scene3d_point(world, {});
        if (visible && kind == 3)
            for (unsigned c = 0; c < 3; c++)
                set->ambient[c] += color[c] * intensity;
        else if (visible && kind == 4) {
            if (set->has_hemisphere)
                return scene3d_fail(build->entry, "hemisphere light quota exceeded");
            // as in Three.js the sky lies toward the light's position, straight up when it sits at the origin
            Scene3dVec up = origin;
            if (!scene3d_normalize(&up))
                up = {0, 1, 0};
            set->has_hemisphere = true;
            set->hemisphere[0] = up.x;
            set->hemisphere[1] = up.y;
            set->hemisphere[2] = up.z;
            for (unsigned c = 0; c < 3; c++) {
                set->sky[c] = color[c] * intensity;
                set->ground[c] = ground[c] * intensity;
            }
        } else if (visible) {
            if (!lam::pool_grow_array(p->pool, &set->items, &set->capacity, (int)set->count + 1, 16))
                return scene3d_fail(build->entry, "light allocation failed");
            unsigned i = set->count++;
            Scene3dLight* light = &set->items[i];
            *light = {};
            Scene3dVec aim = {};
            if (kind != 1) {
                // directional and spot lights point from their position toward the target.
                Scene3dVec target;
                if (!scene3d_vector(node, "target", {}, &target))
                    return scene3d_fail(build->entry, "invalid light target");
                aim = scene3d_point(parent, target);
                Scene3dVec direction = scene3d_sub(origin, aim);
                if (!scene3d_normalize(&direction))
                    return scene3d_fail(build->entry, "light has zero direction");
                light->direction[0] = direction.x;
                light->direction[1] = direction.y;
                light->direction[2] = direction.z;
            }
            light->direction[3] = decay;
            light->position[0] = origin.x;
            light->position[1] = origin.y;
            light->position[2] = origin.z;
            // a hard cone (penumbra 0) keeps smoothstep's edges strictly ordered.
            float outer = cosf(angle), inner = fmaxf(cosf(angle * (1 - penumbra)), outer + 1e-5f);
            float params[4] = {(float)kind, distance, outer, inner};
            memcpy(light->params, params, sizeof(params));
            for (unsigned c = 0; c < 3; c++)
                light->color[c] = color[c] * intensity;
            if (cast) {
                if (p->shadows.count + (unsigned)cascades > SCENE_SHADOW_LIMIT)
                    return scene3d_fail(build->entry, "shadow light quota exceeded (cascades share four slots)");
                for (unsigned c = 0; c < (unsigned)cascades; c++) {
                    Scene3dShadow* slot = &p->shadows.slots[p->shadows.count++];
                    *slot = {i,
                             kind,
                             origin,
                             aim,
                             angle,
                             distance,
                             extent,
                             (unsigned)size,
                             {shadow[0], shadow[1], shadow[2], shadow[3]},
                             {},
                             {},
                             {}};
                    slot->cascade = c;
                    slot->cascades = (unsigned)cascades;
                    slot->cascade_distance = coverage;
                    slot->cascade_lambda = split;
                    slot->cascade_transition = transition;
                    slot->update_interval = update_interval;
                }
            }
        }
    }
    return true;
}

// An image environment: a local Radiance HDR file decoded once per resolved path into an RGBA32F
// equirectangular texture that the entry keeps across re-projections (D9.3.4).
static bool scene3d_environment_image(Scene3dBuild* build, const char* source) {
    Scene3dEntry* entry = build->entry;
    DomDocument* document = build->root->doc;
    if (!document_dependency_admits(document, source))
        return scene3d_fail(entry, "environment image is not an admitted dependency");
    Url* url = document->url ? parse_url(document->url, source) : nullptr;
    char* path = url && url->scheme == URL_SCHEME_FILE ? url_to_local_path(url) : nullptr;
    if (url)
        url_destroy(url);
    if (!path)
        return scene3d_fail(entry, "environment image requires a local file");
    if (entry->environment_image.id && entry->environment_path && !strcmp(entry->environment_path, path)) {
        mem_free(path);
        build->entry->projection.environment_image_hash = entry->environment_image_hash;
        return true;
    }
    char* data = nullptr;
    size_t size = 0;
    HdrImage image;
    const char* error = "environment image cannot be read";
    bool decoded = file_read_all_limit(path, MEM_CAT_IMAGE, (uint64_t)256 << 20, &data, &size) &&
                   hdr_read((const uint8_t*)data, size, 4096, &image, &error);
    mem_free(data);
    if (!decoded) {
        mem_free(path);
        return scene3d_fail(entry, error);
    }
    // rows bottom first, so v grows upward as in Three.js's flipped upload
    float* rgba = (float*)mem_alloc((size_t)image.width * image.height * 4 * sizeof(float), MEM_CAT_IMAGE);
    for (uint32_t y = 0; rgba && y < image.height; y++)
        for (uint32_t x = 0; x < image.width; x++) {
            const float* in = image.pixels + ((size_t)(image.height - 1 - y) * image.width + x) * 3;
            float* out = rgba + ((size_t)y * image.width + x) * 4;
            out[0] = in[0];
            out[1] = in[1];
            out[2] = in[2];
            out[3] = 1;
        }
    NativeGlResource texture =
        rgba ? native_gl_data_texture(entry->graphics, image.width, image.height, true) : NativeGlResource{};
    bool uploaded = texture.id && native_gl_data_texture_update(entry->graphics, texture, rgba, image.height);
    uint64_t hash = hashmap_xxhash3(image.pixels, (size_t)image.width * image.height * 3 * sizeof(float), image.width,
                                    image.height);
    mem_free(rgba);
    hdr_image_release(&image);
    if (!uploaded) {
        native_gl_release(entry->graphics, texture);
        mem_free(path);
        return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    }
    native_gl_release(entry->graphics, entry->environment_image);
    mem_free(entry->environment_path);
    entry->environment_image = texture;
    entry->environment_path = path;
    entry->environment_image_hash = hash;
    build->entry->projection.environment_image_hash = hash;
    return true;
}
static bool scene3d_lod_tag(DomElement* node) {
    return scene3d_tag(node, "group") || scene3d_tag(node, "lod") || scene3d_tag(node, "resources") ||
           scene3d_drawable_kind(node->local_name()) >= 0 || scene3d_tag(node, "geometry") ||
           scene3d_tag(node, "material") || scene3d_tag(node, "texture");
}
static void scene3d_lod_prune(Scene3dEntry* entry) {
    auto** link = &entry->lod_choices;
    while (*link) {
        auto* choice = *link;
        if (choice->used)
            link = &choice->next;
        else {
            *link = choice->next;
            mem_free(choice);
        }
    }
}
static Scene3dLod* scene3d_project_lod(Scene3dBuild* build, DomElement* node, const Scene3dMatrix& world) {
    auto* p = &build->entry->projection;
    float* distances;
    unsigned count, children = 0;
    for (DomNode* child = node->first_child; child; child = child->next_sibling)
        if (child->is_element()) {
            if (!scene3d_tag(child->as_element(), "group")) {
                scene3d_fail(build->entry, "LOD levels must be groups");
                return nullptr;
            }
            children++;
        }
    float hysteresis;
    if (!scene3d_numbers(node, "distances", p->pool, &distances, &count, SCENE_LOD_LEVEL_LIMIT) || !count ||
        count != children || distances[0] != 0 || !scene3d_number(node, "hysteresis", .1f, &hysteresis) ||
        hysteresis < 0 || hysteresis >= .5f) {
        scene3d_fail(
            build->entry,
            "LOD requires 1..16 ordered distances starting at zero, matching groups, and hysteresis in [0,0.5)");
        return nullptr;
    }
    for (unsigned i = 1; i < count; i++)
        if (distances[i] <= distances[i - 1]) {
            scene3d_fail(build->entry, "LOD distances must strictly increase");
            return nullptr;
        }
    auto* lod = (Scene3dLod*)pool_calloc(p->pool, sizeof(Scene3dLod));
    if (!lod || !lam::pool_grow_array(p->pool, &p->lods, &p->lod_capacity, p->lod_count + 1, 8))
        return nullptr;
    lod->pose = build->pose;
    lod->world = world;
    lod->count = count;
    lod->hysteresis = hysteresis;
    memcpy(lod->distances, distances, count * sizeof(float));
    auto* entry = build->entry;
    DomNodeRef source = dom_node_ref(node);
    auto* choice = entry->lod_choices;
    while (choice && dom_node_ref_identity_compare(choice->source, source))
        choice = choice->next;
    if (!choice) {
        choice = (Scene3dLodChoice*)mem_calloc(1, sizeof(Scene3dLodChoice), MEM_CAT_RENDER);
        if (!choice)
            return nullptr;
        choice->source = source;
        choice->next = entry->lod_choices;
        entry->lod_choices = choice;
    }
    uint64_t key = hashmap_xxhash3(distances, count * sizeof(float), count, 0);
    key = hash_fnv1a_64_extend(key, &hysteresis, sizeof(hysteresis));
    if (choice->key != key) {
        choice->initialized = false;
        choice->key = key;
    }
    choice->used = true;
    lod->choice = choice;
    p->lods[p->lod_count++] = lod;
    return lod;
}
static bool scene3d_read_fog(Scene3dEntry* entry, DomElement* node) {
    auto* fog = &entry->projection.fog;
    const char* type = scene3d_text(node, "type");
    const char* distance_mode = scene3d_text(node, "distance-mode");
    if (scene3d_present(node, "distance-mode") &&
        (!distance_mode || (strcmp(distance_mode, "radial") && strcmp(distance_mode, "view"))))
        return scene3d_fail(entry, "invalid fog distance mode");
    fog->view_depth = distance_mode && !strcmp(distance_mode, "view") ? 1.f : 0.f;
    float color[4];
    fog->params[0] = type && !strcmp(type, "linear")   ? 1
                     : type && !strcmp(type, "exp2")   ? 2
                     : type && !strcmp(type, "height") ? 3
                                                       : -1;
    if (fog->params[0] < 0 || !scene3d_color(node, "color", "#d5dedb", color) ||
        !scene3d_number(node, "near", 0, &fog->params[1]) || !scene3d_number(node, "far", 1000, &fog->params[2]) ||
        !scene3d_number(node, "density", .002f, &fog->params[3]) ||
        !scene3d_number(node, "height", 0, &fog->height[0]) ||
        !scene3d_number(node, "falloff", .1f, &fog->height[1]) || fog->params[1] < 0 ||
        fog->params[2] <= fog->params[1] || fog->params[3] < 0 || fog->height[1] < 0)
        return scene3d_fail(entry, "invalid fog type, color or range");
    fog->source = dom_node_ref(node);
    memcpy(fog->color, color, 3 * sizeof(float));
    return true;
}

static bool scene3d_read_object_pose(Scene3dEntry* entry, DomElement* node, Scene3dObjectPose* pose,
                                      bool trusted = false, bool reuse_world = false,
                                      bool animation_changed = true) {
    const bool animated = !trusted || animation_changed
        ? scene3d_animation_targets(entry->animation, pose->source) : pose->animated;
    pose->animation_dirty = animation_changed && (animated || pose->animated);
    pose->animated = animated;
    const auto* driven = scene3d_driven_pose(entry, node);
    const uint64_t revision = driven ? driven->revision : 0;
    bool local_changed = !pose->local_valid;
    if (!trusted || local_changed || pose->local_generation != node->layer_generation ||
        pose->animation_dirty || pose->driven_revision != revision) {
        Scene3dMatrix local;
        bool visible;
        if (!scene3d_local(node, &local, entry->animation, driven) ||
            !scene3d_animated_flag(entry->animation, node, &visible)) {
            pose->local_valid = false;
            return scene3d_fail(entry, "invalid object transform or visibility");
        }
        // A descendant also stamps its ancestors. Only changed local values invalidate their worlds.
        local_changed |= visible != pose->local_visible || memcmp(local.v, pose->local.v, sizeof(local.v));
        pose->local = local;
        pose->local_visible = visible;
        pose->local_generation = node->layer_generation;
        pose->driven_revision = revision;
        pose->local_valid = true;
    }
    const auto* parent = pose->parent;
    pose->world_changed = !reuse_world || local_changed || (parent && parent->world_changed);
    if (!pose->world_changed)
        return true;
    pose->world = scene3d_multiply(parent ? parent->world : scene3d_identity(), pose->local);
    pose->visible = pose->local_visible && (!parent || parent->visible);
    scene3d_physics_pose(entry->physics, node, &pose->world);
    for (float component : pose->world.v)
        if (!isfinite(component))
            return scene3d_fail(entry, "world transform overflow");
    entry->stats.pose_world_compositions++;
    return true;
}

static bool scene3d_patchable_branch(DomElement* root) {
    // scene animation validates and reconciles these before staging new draws.
    if (scene3d_tag(root, "animation-clip"))
        return true;
    return scene3d_visit(root, [](DomElement* node, void*) {
        auto* parent = dom_parent_element(node);
        switch (scene3d_asset_kind(node->local_name())) {
            case SCENE_ASSET_GEOMETRY:
            case SCENE_ASSET_MATERIAL:
                return parent && scene3d_drawable_kind(parent->local_name()) >= 0 ?
                       SCENE3D_VISIT_CHILDREN : SCENE3D_VISIT_ERROR;
            case SCENE_ASSET_TEXTURE:
                return parent && scene3d_tag(parent, "material") ? SCENE3D_VISIT_CHILDREN : SCENE3D_VISIT_ERROR;
            default:
                break;
        }
        if (scene3d_tag(node, "group"))
            return (!parent || parent->tag() == MARKUP_NAME_SCENE3D || scene3d_tag(parent, "group")) ?
                   SCENE3D_VISIT_CHILDREN : SCENE3D_VISIT_ERROR;
        if (scene3d_drawable_kind(node->local_name()) < 0 || scene3d_present(node, "skeleton") ||
            (parent && parent->tag() != MARKUP_NAME_SCENE3D && !scene3d_tag(parent, "group")))
            return SCENE3D_VISIT_ERROR;
        const char* geometry = scene3d_text(node, "geometry");
        const char* material = scene3d_text(node, "material");
        if ((geometry && !*geometry) || (material && !*material))
            return SCENE3D_VISIT_ERROR;
        return SCENE3D_VISIT_CHILDREN;
    }, nullptr);
}

static void scene3d_resource_slots_destroy(NativeGlContext* graphics, Scene3dResourceSlot* first) {
    for (auto* slot = first; slot; slot = slot->next)
        native_gl_release(graphics, slot->value);
}

static void scene3d_draw_storage_destroy(NativeGlContext* graphics, Scene3dDrawStorage* storage,
                                         Scene3dEntry* retiring = nullptr) {
    scene3d_resource_slots_destroy(graphics, storage->resource_slots);
    for (int i = storage->resource_count - 1; i >= 0; i--)
        native_gl_release(graphics, storage->resources[i]);
    if (retiring)
        for (auto* geometry = storage->index_users; geometry; geometry = geometry->index_owned_next)
            scene3d_release_index(retiring, geometry->index_binding);
    if (storage->pool)
        mem_pool_destroy(storage->pool);
    *storage = {};
}

static void scene3d_asset_batch_destroy(NativeGlContext* graphics, Scene3dAssetBatch* batch) {
    // the batch itself lives in the pool it owns.
    auto storage = batch->storage;
    scene3d_draw_storage_destroy(graphics, &storage);
}

static void scene3d_unlink_asset_slot(Pool* projection_pool, Scene3dResourceSlot* slot) {
    *slot->previous = slot->next;
    if (slot->next)
        slot->next->previous = slot->previous;
    auto* batch = slot->batch;
    if (batch)
        batch->storage.resource_slot_count--;
    pool_free(batch ? batch->storage.pool : projection_pool, slot);
}

static void scene3d_release_inline_texture(Scene3dEntry* entry, Scene3dResourceSlot* slot, bool published) {
    if (!slot)
        return;
    native_gl_release(entry->graphics, slot->value);
    scene3d_unlink_asset_slot(entry->projection.pool, slot);
    if (published) {
        entry->projection.texture_count--;
        entry->stats.patch_material_inline_textures_retired++;
    }
}

static bool scene3d_asset_batch_empty(const Scene3dAssetBatch& batch) {
    const auto& storage = batch.storage;
    return !storage.resource_count && !storage.resource_slots && !storage.geometry_count;
}

static void scene3d_retire_empty_asset_batch(NativeGlContext* graphics, Scene3dAssetBatch* batch) {
    if (!batch || !scene3d_asset_batch_empty(*batch))
        return;
    *batch->previous = batch->next;
    if (batch->next)
        batch->next->previous = batch->previous;
    scene3d_asset_batch_destroy(graphics, batch);
}

static bool scene3d_prepare_branch_storage(Scene3dBranch* branch, DomElement* root) {
    if (!branch || !branch->patchable || branch->draws.pool)
        return true;
    branch->draws.pool = mem_pool_create((MemContext*)root->doc->services.mem_ctx, MEM_ROLE_RENDER, "scene3d.branch");
    return branch->draws.pool != nullptr;
}

struct Scene3dBranchCapture {
    Scene3dBuild* build;
    Scene3dBranch* branch;
    Scene3dDrawStorage* outer;
    Scene3dBranch* outer_branch;

    Scene3dBranchCapture(Scene3dBuild* build, Scene3dBranch* branch)
        : build(build), branch(branch), outer(build->draws), outer_branch(build->branch) {
        if (!branch)
            return;
        auto& projection = build->entry->projection;
        branch->pose_first = projection.pose_count;
        branch->mesh_first = projection.mesh_count;
        build->branch = branch;
        if (branch->patchable)
            build->draws = &branch->draws;
    }
    ~Scene3dBranchCapture() {
        if (!branch)
            return;
        auto& projection = build->entry->projection;
        branch->pose_count = projection.pose_count - branch->pose_first;
        branch->mesh_count = projection.mesh_count - branch->mesh_first;
        build->draws = outer;
        build->branch = outer_branch;
    }
};

static bool scene3d_project_node(Scene3dBuild* build, DomElement* node, Scene3dObjectPose* parent = nullptr) {
    if (scene3d_navigation_tag(node) || scene3d_audio_tag(node) ||
        (node->parent == build->root && scene3d_tag(node, "animation-clip")))
        return true; // services validate these declarations before projection
    if (build->lod && !scene3d_lod_tag(node))
        return scene3d_fail(build->entry, "LOD levels accept geometric content only");
    if (scene3d_tag(node, "fog")) {
        if (node->parent != build->root || build->entry->projection.fog.source.address || node->first_child)
            return scene3d_fail(build->entry, "one leaf fog belongs directly to the scene");
        return scene3d_read_fog(build->entry, node);
    }
    if (scene3d_tag(node, "postprocessing")) {
        if (node->parent != build->root)
            return scene3d_fail(build->entry, "postprocessing belongs directly to the scene");
        return true;
    }
    // simulations are built before projection (scene3d_build_simulations) and draw nothing themselves
    if (scene3d_tag(node, "physics") || scene3d_tag(node, "joint") || scene3d_tag(node, "ragdoll") ||
        scene3d_tag(node, "collider") || scene3d_tag(node, "collision-geometry") || scene3d_tag(node, "simulation"))
        return true;
    if (node != build->root && scene3d_tag(node, "scene"))
        return scene3d_fail(build->entry, "nested scene viewport is not a scene object");
    Scene3dProjection* p = &build->entry->projection;
    if (!lam::pool_grow_array(p->pool, &p->poses, &p->pose_capacity, p->pose_count + 1, 32))
        return false;
    auto* pose = (Scene3dObjectPose*)pool_calloc(build->draw_pool(), sizeof(Scene3dObjectPose));
    if (!pose)
        return false;
    p->poses[p->pose_count++] = build->pose = pose;
    pose->source = dom_node_ref(node);
    pose->parent = parent;
    if (!scene3d_read_object_pose(build->entry, node, pose))
        return false;
    const Scene3dMatrix& world = pose->world;
    // resources and objects have distinct child vocabularies; ignored children must never look valid.
    bool rig = scene3d_tag(node, "skeleton") || scene3d_tag(node, "bone") || scene3d_tag(node, "bone-group"),
         environment = scene3d_tag(node, "environment"), picture = scene3d_tag(node, "picture");
    bool is_lod = scene3d_tag(node, "lod");
    bool branch = scene3d_tag(node, "scene") || scene3d_tag(node, "group") || is_lod ||
                  scene3d_tag(node, "rigid-body") || scene3d_tag(node, "resources") || rig || environment || picture;
    if (!branch && !scene3d_tag(node, "particle-emitter") && scene3d_drawable_kind(node->local_name()) < 0 &&
        node->first_child)
        return scene3d_fail(build->entry, "invalid scene child");
    unsigned char layer = build->layer;
    // a picture holds what is drawn into it: groups and drawables, lit by the scene's lights
    if (layer == SCENE_LAYER_PICTURE && !scene3d_tag(node, "group") && scene3d_drawable_kind(node->local_name()) < 0)
        return scene3d_fail(build->entry, "pictures hold groups and drawables only");
    if (picture) {
        build->layer = SCENE_LAYER_PICTURE;
        for (unsigned k = 0; k < p->picture_count; k++)
            if (dom_node_ref_validate(node->doc, p->pictures[k].source) == node)
                build->picture = (unsigned char)k;
    }
    if (environment) {
        // an environment is a scene of its own: drawn only into its capture, never into the view
        if (layer != SCENE_LAYER_SCENE)
            return scene3d_fail(build->entry, "environments cannot nest");
        const char* id = scene3d_text(node, "id");
        float background[4], near_plane, far_plane;
        if (!scene3d_color(node, "background", "#000000", background) ||
            !scene3d_number(node, "near", .1f, &near_plane) || !scene3d_number(node, "far", 100, &far_plane) ||
            !(near_plane > 0) || !(far_plane > near_plane))
            return scene3d_fail(build->entry, "invalid environment background or clip planes");
        // an image environment takes its light from `src` instead of scene content
        const char* source = scene3d_text(node, "src");
        if (source && (!*source || node->first_child))
            return scene3d_fail(build->entry, "an image environment names a file and holds no content");
        build->layer = SCENE_LAYER_UNUSED;
        if (id && build->environment && !strcmp(id, build->environment)) {
            build->layer = SCENE_LAYER_ENVIRONMENT;
            p->environment = dom_node_ref(node);
            memcpy(p->environment_background, background, sizeof(background));
            p->environment_near = near_plane;
            p->environment_far = far_plane;
            p->environment_imaged = source != nullptr;
            if (source && !scene3d_environment_image(build, source))
                return false;
        }
    }
    if (scene3d_tag(node, "camera") && layer != SCENE_LAYER_SCENE)
        return scene3d_fail(build->entry, "environments cannot hold cameras");
    if (scene3d_tag(node, "camera") || scene3d_tag(node, "light")) {
        if (!lam::pool_grow_array(p->pool, &p->dynamic_objects, &p->dynamic_capacity, p->dynamic_count + 1, 8))
            return false;
        p->dynamic_objects[p->dynamic_count++] = pose;
        const Scene3dMatrix parent_world = parent ? parent->world : scene3d_identity();
        if (!scene3d_project_dynamic(build, node, parent_world, world, pose->visible))
            return false;
    } else if (scene3d_drawable_kind(node->local_name()) >= 0 || scene3d_tag(node, "particle-emitter")) {
        // invisible objects still validate their geometry/material data.
        if (!scene3d_mesh(build, node, world))
            return false;
    } else if (!branch)
        return scene3d_fail(build->entry, "unknown scene element");
    Scene3dLod* lod = is_lod ? scene3d_project_lod(build, node, world) : nullptr;
    if (is_lod && !lod)
        return false;
    unsigned level = 0;
    Scene3dLodBranch* parent_lod = build->lod;
    int child_index = 0;
    if (branch)
        for (DomNode* child = node->first_child; child; child = child->next_sibling, child_index++) {
            auto* record = node == build->root && p->branches ? &p->branches[child_index] : nullptr;
            Scene3dBranchCapture capture(build, record);
            if (!scene3d_prepare_branch_storage(record, build->root))
                return false;
            if (child->is_element()) {
                DomElement* element = child->as_element();
                if (lod) {
                    auto* selected = (Scene3dLodBranch*)pool_alloc(p->pool, sizeof(Scene3dLodBranch));
                    if (!selected)
                        return false;
                    *selected = {lod, level++, parent_lod};
                    build->lod = selected;
                }
                if (build->lod && !scene3d_lod_tag(element))
                    return scene3d_fail(build->entry, "LOD levels accept geometric content only");
                if (rig && !scene3d_tag(element, "bone") && !scene3d_tag(element, "bone-group") && !scene3d_audio_tag(element))
                    return scene3d_fail(build->entry, "skeletons and bones accept bone and bone-group children");
                if (scene3d_tag(node, "resources") && !scene3d_tag(element, "geometry") &&
                    !scene3d_tag(element, "collision-geometry") && !scene3d_tag(element, "material") &&
                    !scene3d_tag(element, "texture") && !scene3d_tag(element, "environment") &&
                    !scene3d_navigation_tag(element) && !scene3d_audio_tag(element))
                    return scene3d_fail(build->entry, "resources accept geometry, collision-geometry, material, "
                                                      "texture, environment and navigation definitions");
                if (scene3d_tag(element, "geometry")) {
                    auto* definition = scene3d_definition(build, element, nullptr, "geometry");
                    if (!definition || (!definition->thumbnail_skip && !scene3d_geometry_source(build, definition)))
                        return false;
                } else if (scene3d_tag(element, "material")) {
                    // thumbnail meshes acquire referenced resources after size rejection.
                    if (build->model_thumbnail && scene3d_tag(node, "resources")) continue;
                    if (!scene3d_material(build, scene3d_definition(build, element, nullptr, "material")))
                        return false;
                } else if (scene3d_tag(element, "texture"))
                    continue;
                else if (scene3d_tag(element, "animation-clip") || scene3d_tag(element, "motion-controller"))
                    continue;
                else if (!scene3d_project_node(build, element, pose))
                    return false;
            }
        }
    build->lod = parent_lod;
    build->layer = layer;
    return true;
}

static void scene3d_projection_destroy(Scene3dEntry* entry) {
    Scene3dProjection* p = &entry->projection;
    native_gl_release(entry->graphics, p->lights.texture);
    native_gl_release(entry->graphics, p->environment_lights.texture);
    native_gl_release(entry->graphics, p->unused_lights.texture);
    for (auto* asset = p->revisions; asset; asset = asset->next_revision)
        mem_pool_destroy(asset->revision);
    p->ids.destroy();
    p->source_branches.destroy();
    for (int i = 0; i < p->branch_count; i++)
        scene3d_draw_storage_destroy(entry->graphics, &p->branches[i].draws);
    for (auto* state = p->named_textures; state; state = state->next)
        for (const auto& texture : state->variants)
            native_gl_release(entry->graphics, texture);
    scene3d_resource_slots_destroy(entry->graphics, p->resource_slots);
    for (int i = p->resource_count - 1; i >= 0; i--)
        native_gl_release(entry->graphics, p->resources[i]);
    for (auto* batch = p->shared_uploads; batch;) {
        auto* next = batch->next;
        scene3d_asset_batch_destroy(entry->graphics, batch);
        batch = next;
    }
    scene3d_destroy_index_map(entry, p->indices);
    mem_pool_destroy(p->pool);
    *p = {};
    for (size_t i = 0; i < entry->shader_program_count; i++) {
        entry->shader_programs[i].users = 0;
        entry->shader_programs[i].effect = false;
    }
    // simulations outlive the projection, but its uniforms were allocated from the projection's pool
    for (unsigned i = 0; i < entry->simulation_count; i++) {
        entry->simulations[i]->uniforms = nullptr;
        entry->simulations[i]->uniform_count = 0;
    }
}
bool scene3d_world_pose(DomElement* root, DomElement* node, Scene3dAnimationState* animation,
                        Scene3dPoseOverrideFn override_pose, void* owner, Scene3dMatrix* world, bool* visible,
                        bool authored) {
    if (!root || !node || !world || !visible || root->doc != node->doc)
        return false;
    DomElement* ancestors[65];
    unsigned count = 0;
    for (DomNode* current = node; current && current->is_element() && count < 65; current = current->parent) {
        ancestors[count++] = current->as_element();
        if (current == root)
            break;
    }
    if (!count || ancestors[count - 1] != root)
        return false;
    *world = scene3d_identity();
    *visible = true;
    const auto* entry = authored ? nullptr : scene3d_entry(root, false);
    while (count) {
        DomElement* ancestor = ancestors[--count];
        Scene3dMatrix local;
        bool shown;
        if (!scene3d_local(ancestor, &local, authored ? nullptr : animation,
                           scene3d_driven_pose(entry, ancestor)) ||
            !scene3d_animated_flag(animation, ancestor, &shown))
            return false;
        *world = scene3d_multiply(*world, local);
        *visible = *visible && shown;
        if (!authored && override_pose)
            override_pose(owner, ancestor, world);
    }
    for (float component : world->v)
        if (!isfinite(component))
            return false;
    return true;
}
bool scene3d_override_physics_pose(void* owner, DomElement* node, Scene3dMatrix* world) {
    return scene3d_physics_pose((Scene3dPhysics*)owner, node, world);
}
static bool scene3d_world(Scene3dEntry* entry, DomElement* node, Scene3dMatrix* world, bool* visible, bool authored) {
    DomNode* root = dom_node_ref_validate(node->doc, entry->root);
    return root && root->is_element() &&
           scene3d_world_pose(root->as_element(), node, entry->animation, scene3d_override_physics_pose, entry->physics,
                              world, visible, authored);
}
static void scene3d_reset_lights(Scene3dLights* lights) {
    Scene3dLight* items = lights->items;
    int capacity = lights->capacity;
    float* upload = lights->upload;
    int upload_capacity = lights->upload_capacity;
    NativeGlResource texture = lights->texture;
    unsigned rows = lights->texture_rows;
    *lights = {};
    lights->items = items;
    lights->capacity = capacity;
    lights->upload = upload;
    lights->upload_capacity = upload_capacity;
    lights->texture = texture;
    lights->texture_rows = rows;
}

// Share the DFG sampler with light records to stay within fragment sampler limits.
static bool scene3d_upload_lights(Scene3dEntry* entry, Scene3dLights* lights) {
    constexpr unsigned width = 16, table_rows = 16;
    unsigned rows = table_rows + (lights->count + 3) / 4;
    if (rows > lights->texture_rows) {
        NativeGlResource texture = native_gl_data_texture(entry->graphics, width, rows, true);
        if (!texture.id) return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        native_gl_release(entry->graphics, lights->texture);
        lights->texture = texture;
        lights->texture_rows = rows;
    }
    int floats = (int)(rows * width * 4);
    if (!lam::pool_grow_array(entry->projection.pool, &lights->upload, &lights->upload_capacity, floats, 1024))
        return scene3d_fail(entry, "light upload allocation failed");
    memcpy(lights->upload, scene3d_dfg_table(), table_rows * width * 4 * sizeof(float));
    memset(lights->upload + table_rows * width * 4, 0, (floats - table_rows * width * 4) * sizeof(float));
    if (lights->count)
        memcpy(lights->upload + table_rows * width * 4, lights->items, lights->count * sizeof(Scene3dLight));
    if (!native_gl_data_texture_update(entry->graphics, lights->texture, lights->upload, rows))
        return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    return true;
}

static bool scene3d_refresh_dynamic(Scene3dEntry* entry, DomElement* root, bool cameras_only) {
    Scene3dProjection* p = &entry->projection;
    p->camera_found = false;
    if (!cameras_only) {
        scene3d_reset_lights(&p->lights);
        scene3d_reset_lights(&p->environment_lights);
        scene3d_reset_lights(&p->unused_lights);
        p->shadows = {};
    }
    Scene3dBuild build = {};
    build.entry = entry;
    build.root = root;
    build.camera = scene3d_text(root, "camera");
    DomNode* lighting = p->environment.address ? dom_node_ref_validate(root->doc, p->environment) : nullptr;
    for (int i = 0; i < p->dynamic_count; i++) {
        const auto& pose = *p->dynamic_objects[i];
        DomNode* source = dom_node_ref_validate(root->doc, pose.source);
        if (!source || !source->is_element() || !source->parent || !source->parent->is_element())
            return false;
        if (cameras_only && !scene3d_tag(source->as_element(), "camera"))
            continue;
        // a light keeps the layer of the environment (if any) it sits in
        build.layer = SCENE_LAYER_SCENE;
        for (DomNode* ancestor = source->parent; ancestor && ancestor != root; ancestor = ancestor->parent)
            if (ancestor->is_element() && scene3d_tag(ancestor->as_element(), "environment")) {
                build.layer = ancestor == lighting ? SCENE_LAYER_ENVIRONMENT : SCENE_LAYER_UNUSED;
                break;
            }
        Scene3dMatrix parent = pose.parent ? pose.parent->world : scene3d_identity();
        Scene3dMatrix world = pose.world;
        bool visible = pose.visible, unused;
        if (cameras_only && (!scene3d_world(entry, source->parent->as_element(), &parent, &unused) ||
                             !scene3d_world(entry, source->as_element(), &world, &visible)))
            return false;
        if (!scene3d_project_dynamic(&build, source->as_element(), parent, world, visible))
            return false;
    }
    if (!p->camera_found || cameras_only) return p->camera_found;
    bool scene_needed = p->lights.count != 0, environment_needed = p->environment_lights.count != 0;
    // Only standard materials need the lookup table when a layer has no lights.
    for (int i = 0; i < p->mesh_count; i++) {
        Scene3dMesh* mesh = p->meshes[i];
        if (!mesh->material->standard || mesh->material->shader) continue;
        // a picture's content is lit by the scene's lights
        if (mesh->layer == SCENE_LAYER_SCENE || mesh->layer == SCENE_LAYER_PICTURE) scene_needed = true;
        if (mesh->layer == SCENE_LAYER_ENVIRONMENT) environment_needed = true;
    }
    return (!scene_needed || scene3d_upload_lights(entry, &p->lights)) &&
           (!environment_needed || scene3d_upload_lights(entry, &p->environment_lights));
}
// SH2: each numeric uniform restarts from its authored value, then takes a playing track's `uniforms.<name>`
static bool scene3d_refresh_uniforms(Scene3dEntry* entry, DomElement* node, Scene3dShaderUniform* uniforms,
                                     unsigned count) {
    Scene3dObjectValue object(node, "uniforms");
    ItemReader authored = object.value;
    if (count && (!authored.isMap() || authored.asMap().size() != count)) return false;
    for (unsigned u = 0; u < count; u++) {
        Scene3dShaderUniform* uniform = &uniforms[u];
        if (!uniform->values)
            continue; // sampler references remain structural
        unsigned length; bool color;
        if (scene3d_uniform_value(authored.asMap().get(uniform->name), uniform->authored,
                                  uniform->length, &length, &color) != 1 || length != uniform->length)
            return false;
        memcpy(uniform->values, uniform->authored, uniform->length * sizeof(float));
        char property[32];
        snprintf(property, sizeof(property), "uniforms.%s", uniform->name);
        AnimationValue value = {};
        if (scene3d_animation_value(entry->animation, node, property, &value)) {
            if (value.count != uniform->length)
                return false;
            for (unsigned c = 0; c < value.count; c++)
                uniform->values[c] = (float)value.numbers[c];
        }
    }
    return true;
}
static bool scene3d_refresh_instance_data(Scene3dEntry* entry, DomElement* node, Scene3dMesh* mesh) {
    // Built-in color arrays are structural; replacing them rebuilds their winding batches.
    if (!mesh->retained_data_count || mesh->instance_color) return true;
    Scene3dObjectValue object(node, "instance-data");
    ItemReader authored = object.value;
    if (!authored.isMap() || authored.asMap().size() != mesh->retained_data_count)
        return scene3d_fail(entry, "instance-data must be a map of at most 6 attributes");
    if (scene3d_present(node, "instance-count")) {
        float count;
        if (!scene3d_number(node, "instance-count", 1, &count) || count < 1 ||
            count > mesh->retained_data_capacity || floorf(count) != count || mesh->instance_matrices)
            return scene3d_fail(entry, "instance-count must be an integer in 1..16384 without instance matrices");
        mesh->instance_count = (unsigned)count;
    }
    uint64_t hash = mesh->instance_matrices ?
        hashmap_xxhash3(mesh->instance_matrices, mesh->instance_count * 16 * sizeof(float), mesh->instance_count, 0) : 0;
    for (unsigned i = 0; i < mesh->retained_data_count; i++) {
        const Scene3dInstanceData& data = mesh->retained_data[i];
        ItemReader value = authored.asMap().get(data.name);
        unsigned length = mesh->instance_count * data.components;
        if (!value.isArray() || value.asArray().length() != length)
            return scene3d_fail(entry, "instance data needs 1 to 4 numbers per instance under a GLSL name");
        float* numbers = const_cast<float*>(data.values);
        for (unsigned j = 0; j < length; j++)
            if (!scene3d_scalar(value.asArray().get(j), &numbers[j]))
                return scene3d_fail(entry, "invalid instance data value");
        if (!native_gl_buffer_update(entry->graphics, mesh->instance_data[i], numbers, length * sizeof(float)))
            return false;
        entry->stats.pose_instance_uploads++;
        hash = hashmap_xxhash3(numbers, length * sizeof(float), hash, 0);
    }
    mesh->instance_hash = hash;
    return true;
}
static bool scene3d_refresh_instance_stream(Scene3dEntry* entry, Scene3dMesh* mesh,
                                             const Scene3dInstanceStream* stream) {
    unsigned stride = 0;
    for (unsigned i = 0; i < mesh->retained_data_count; i++) stride += mesh->retained_data[i].components;
    if (mesh->instance_matrices || mesh->instance_color || stride != stream->stride ||
        stream->count > mesh->retained_data_capacity)
        return scene3d_fail(entry, "instance stream no longer matches the authored mesh");
    unsigned offset = 0;
    uint64_t hash = 0;
    for (unsigned i = 0; i < mesh->retained_data_count; i++) {
        const auto& data = mesh->retained_data[i];
        float* values = const_cast<float*>(data.values);
        for (unsigned row = 0; row < stream->count; row++)
            memcpy(values + row * data.components, stream->values + row * stride + offset,
                   data.components * sizeof(float));
        const size_t bytes = stream->count * data.components * sizeof(float);
        if (!native_gl_buffer_update(entry->graphics, mesh->instance_data[i], values, bytes)) return false;
        entry->stats.pose_instance_uploads++;
        hash = hashmap_xxhash3(values, bytes, hash, 0);
        offset += data.components;
    }
    mesh->instance_count = stream->count;
    mesh->instance_hash = hash;
    mesh->instance_stream_revision = stream->revision;
    return true;
}
static bool scene3d_refresh_pose(Scene3dEntry* entry, DomElement* root, bool projected,
                                bool trusted, bool animation_changed, bool refresh_bind) {
    // share the ownership index across the source and bone checks for this pose.
    DomNodeValidationScope owners(root->doc);
    Scene3dProjection* p = &entry->projection;
    const bool reuse = trusted && scene3d_can_reuse_world(p->pose_binding);
    // Atmosphere tracks update render uniforms without recompiling the scene.
    if (!scene3d_animated_color(entry, root, p->background, "background", "transparent") ||
        !scene3d_animated_number(entry, root, "environment-intensity", 1, &p->environment_intensity) ||
        p->environment_intensity < 0)
        return scene3d_fail(entry, "invalid animated background or environment intensity");
    if (p->fog.source.address) {
        DomNode* fog_node = dom_node_ref_validate(root->doc, p->fog.source);
        float color[4];
        if (!fog_node || !fog_node->is_element() ||
            !scene3d_animated_color(entry, fog_node->as_element(), color, "color", "#d5dedb"))
            return scene3d_fail(entry, "invalid animated fog color");
        memcpy(p->fog.color, color, sizeof(p->fog.color));
    }
    uint64_t pose_version = ++p->pose_version;
    // projected objects are in parent-first order. All of a parent's draws share its sampled pose.
    for (int i = 0; !projected && i < p->pose_count; i++) {
        auto& pose = *p->poses[i];
        DomNode* node = dom_node_ref_validate(root->doc, pose.source);
        if (!node || !node->is_element() ||
            (!pose.parent ? node != root : node->parent != pose.parent->source.address) ||
            !scene3d_read_object_pose(entry, node->as_element(), &pose, trusted, reuse, animation_changed))
            return false;
    }
    for (int i = 0; i < p->lod_count; i++) {
        Scene3dLod* lod = p->lods[i];
        lod->world = lod->pose->world;
    }
    // poses update retained draw records; geometry, indices, textures and VAOs keep their resource identities.
    for (int i = 0; i < p->mesh_count; i++) {
        auto* mesh = p->meshes[i];
        const auto& pose = *mesh->pose;
        DomNode* node = dom_node_ref_validate(root->doc, pose.source);
        if (!node || !node->is_element())
            return false;
        auto* element = node->as_element();
        const bool authored_changed = !reuse || !mesh->sampled || mesh->sampled_generation != element->layer_generation;
        const bool world_changed = !reuse || !mesh->sampled || pose.world_changed;
        if (world_changed) {
            mesh->visible = pose.visible;
            mesh->world = scene3d_multiply(pose.world, mesh->local_instance);
            entry->stats.pose_draw_transforms++;
        }
        if (scene3d_tag(element, "particle-emitter")) {
            // Particle instance buffers are maintained by the emitter, not authored instance-data.
            Scene3dEmitterView particles = {};
            if (!scene3d_particles_view(entry->particles, node->as_element(), &particles))
                return false;
            if (mesh->particle_trail) {
                if (particles.world) mesh->world = scene3d_identity();
                mesh->clockwise = false;
                if (!scene3d_particle_trail_palette(entry, mesh, particles)) return false;
                continue;
            }
            const void *values = particles.gpu ? (const void *)particles.slots : (const void *)particles.matrices;
            size_t bytes = particles.count * (particles.gpu ? sizeof(float) : sizeof(Scene3dMatrix));
            if (!scene3d_particle_palette(entry, mesh, particles))
                return false;
            mesh->particle_fading = particles.fading;
            mesh->instance_count = particles.count;
            mesh->instance_matrices = (const float *)particles.matrices;
            if (particles.world)
                mesh->world = scene3d_identity();
            mesh->instance_mirrored = particles.mirrored;
            mesh->instance_hash = hashmap_xxhash3(values, bytes, particles.count, 0);
            if (!particles.gpu) {
                mesh->instance_hash = hashmap_xxhash3(particles.colors, particles.count * 4 * sizeof(float), mesh->instance_hash, 0);
                mesh->instance_hash = hashmap_xxhash3(particles.frames, particles.count * sizeof(unsigned), mesh->instance_hash, 0);
                if (particles.billboard)
                    mesh->instance_hash = hashmap_xxhash3(particles.billboards, particles.count * 3 * sizeof(float), mesh->instance_hash, 0);
            }
            mesh->instance_hash = hashmap_xxhash3(mesh->particle_sheet, sizeof(mesh->particle_sheet), mesh->instance_hash, 0);
            if (particles.gpu) {
                mesh->instance_hash = hashmap_xxhash3(&particles.time, sizeof(particles.time), mesh->instance_hash, 0);
                mesh->instance_hash =
                    hashmap_xxhash3(&particles.gpu_positions, sizeof(particles.gpu_positions), mesh->instance_hash, 0);
            }
            scene3d_particle_bounds(mesh, particles);
            mesh->visible = mesh->visible && particles.count != 0;
        } else {
            const auto* stream = mesh->retained_data_count && entry->instance_streams
                ? *scene3d_instance_stream_slot(entry, pose.source) : nullptr;
            if (stream) {
                if (stream->revision != mesh->instance_stream_revision &&
                    !scene3d_refresh_instance_stream(entry, mesh, stream)) return false;
            } else if (!projected && (authored_changed || mesh->instance_stream_revision)) {
                if (!scene3d_refresh_instance_data(entry, element, mesh)) return false;
                mesh->instance_stream_revision = 0;
            }
        }
        if (world_changed) {
            float determinant = scene3d_determinant(mesh->world.v);
            if (!isfinite(determinant) || determinant == 0)
                return false;
            // shader-expanded billboards and ribbons keep camera-facing CCW winding under mirrored transforms.
            mesh->clockwise = !mesh->particle_billboard && mesh->geometry->topology == SCENE_TRIANGLES &&
                              (mesh->instance_mirrored != (determinant < 0));
        }
        if ((authored_changed || pose.animation_dirty) && !scene3d_drawable_values(entry, element, mesh))
            return false;
        mesh->sampled_generation = element->layer_generation;
        mesh->sampled = true;
        if (mesh->bone_count) {
            Scene3dMatrix inverse_mesh;
            if (!scene3d_inverse_affine(mesh->world, &inverse_mesh))
                return false;
            bool bind_refreshed = false;
            for (unsigned bone = 0; bone < mesh->bone_count; bone++) {
                DomNode* source = dom_node_ref_validate(root->doc, mesh->bones[bone]);
                Scene3dMatrix bone_world;
                bool visible;
                if (!source || !source->is_element())
                    return false;
                // derived binds follow authored edits without incorporating the animated pose.
                if (refresh_bind && !mesh->authored_bind[bone]) {
                    if (!bind_refreshed &&
                        !scene3d_world(entry, node->as_element(), &mesh->bind_matrix, &visible, true))
                        return false;
                    bind_refreshed = true;
                    if (!scene3d_world(entry, source->as_element(), &bone_world, &visible, true) ||
                        !scene3d_inverse_affine(bone_world, &mesh->inverse_bind[bone]))
                        return false;
                }
                if (!scene3d_world(entry, source->as_element(), &bone_world, &visible))
                    return false;
                // attached skinning converts the current bone world pose back into this mesh's local frame.
                mesh->bone_matrices[bone] = scene3d_multiply(
                    scene3d_multiply(inverse_mesh, bone_world),
                    mesh->authored_bind[bone] ? mesh->inverse_bind[bone]
                                              : scene3d_multiply(mesh->inverse_bind[bone], mesh->bind_matrix));
            }
        }
        if (mesh->geometry->morph_count) {
            float* target_weights = mesh->wide_morph_weights ? mesh->wide_morph_weights : mesh->morph_weights;
            const float* base_weights = mesh->wide_morph_weights ? mesh->wide_morph_base_weights : mesh->morph_base_weights;
            AnimationValue weights = {};
            if (scene3d_animation_value(entry->animation, node->as_element(), "morph-weights", &weights)) {
                if (weights.count != mesh->geometry->morph_count)
                    return false;
                for (unsigned target = 0; target < weights.count; target++)
                    target_weights[target] = animation_value_data(&weights)[target];
            } else {
                for (unsigned target = 0; target < mesh->geometry->morph_count; target++)
                    target_weights[target] = base_weights[target];
            }
        }
        auto* material = mesh->material;
        // Draws that share a material see the same authored and animated values this turn.
        if (material->pose_version != pose_version) {
            DomNode* source = dom_node_ref_validate(root->doc, material->source);
            if (!source || !source->is_element()) return false;
            auto* element = source->as_element();
            const bool animated = !reuse || animation_changed || !material->sampled
                ? scene3d_animation_targets(entry->animation, material->source) : material->animated;
            if (!reuse || !material->sampled || material->sampled_generation != element->layer_generation ||
                (animation_changed && (animated || material->animated))) {
                if (material->shader && !scene3d_refresh_uniforms(entry, element,
                        material->shader->uniforms, material->shader->uniform_count)) return false;
                if (!scene3d_material_values(entry, element, material)) return false;
                material->sampled_generation = element->layer_generation;
                material->sampled = true;
                entry->stats.pose_material_samples++;
            }
            material->animated = animated;
            material->pose_version = pose_version;
        }
    }
    for (unsigned i = 0; i < entry->simulation_count; i++) {
        Scene3dSimulation* simulation = entry->simulations[i];
        DomNode* source = dom_node_ref_validate(root->doc, simulation->source);
        if (!source || !source->is_element() ||
            !scene3d_refresh_uniforms(entry, source->as_element(), simulation->uniforms, simulation->uniform_count))
            return false;
    }
    for (unsigned i = 0; i < p->effect_count; i++) {
        Scene3dEffect* effect = &p->effects[i];
        DomNode* source = dom_node_ref_validate(root->doc, effect->source);
        if (!source || !source->is_element() ||
            !scene3d_refresh_uniforms(entry, source->as_element(), effect->uniforms, effect->uniform_count))
            return false;
    }
    return scene3d_refresh_dynamic(entry, root, false);
}
static void scene3d_entry_destroy(Scene3dEntry* entry) {
    // stop the one coordinator before removing its services, including document teardown.
    scene3d_runtime_pause(entry->runtime, true);
    radiant_audio_unbind_owner(entry->document, entry);
    scene3d_audio_destroy(entry->audio);
    scene3d_physics_destroy(entry->physics);
    scene3d_navigation_destroy(entry->navigation);
    scene3d_animation_destroy(entry->animation);
    {
        // resource teardown shares one context bind, which must end before destroying that context.
        NativeGlCurrent current(entry->graphics);
        scene3d_particles_destroy(entry->particles);
        scene3d_particle_gpu_owner_lost(&entry->particle_owners, true);
        scene3d_runtime_destroy(entry->runtime);
        for (unsigned i = 0; i < entry->simulation_count; i++)
            scene3d_simulation_release(entry->graphics, entry->simulations[i]);
        scene3d_projection_destroy(entry);
        scene3d_retire_snapshot(entry);
        for (auto* choice = entry->lod_choices; choice; choice = choice->next)
            choice->used = false;
        scene3d_lod_prune(entry);
    }
    native_gl_destroy(entry->graphics);
    mem_free(entry->mapped_programs);
    mem_free(entry->shader_programs);
    mem_free(entry->environment_path);
    entry->driven_poses.destroy();
    while (entry->instance_streams) scene3d_instance_stream_release(entry, &entry->instance_streams);
    mem_free(entry);
}
static void scene3d_registry_destroy(DomDocumentResourceData* data) {
    Scene3dRegistry* registry = (Scene3dRegistry*)data;
    while (registry->entries) {
        Scene3dEntry* entry = registry->entries;
        registry->entries = entry->next;
        scene3d_entry_destroy(entry);
    }
    registry->document->services.scene3d_registry = nullptr;
    mem_free(registry);
}
static Scene3dRegistry* scene3d_registry(DomDocument* document, bool create) {
    if (!document)
        return nullptr;
    Scene3dRegistry* registry = (Scene3dRegistry*)document->services.scene3d_registry;
    if (!registry && create) {
        registry = (Scene3dRegistry*)mem_calloc(1, sizeof(Scene3dRegistry), MEM_CAT_RENDER);
        if (!registry)
            return nullptr;
        registry->document = document;
        registry->navigation_sequence = registry->physics_sequence = 1;
        if (!dom_document_add_resource(document, registry, scene3d_registry_destroy)) {
            mem_free(registry);
            return nullptr;
        }
        document->services.scene3d_registry = registry;
    }
    return registry;
}
void scene3d_clock_anchor_set(DomDocument* document, double clock_ms, double scheduler_time, bool is_virtual) {
    auto* registry = scene3d_registry(document, false);
    if (!registry) return;
    registry->clock_anchor_ms = clock_ms;
    registry->clock_anchor_scheduler = scheduler_time;
    registry->clock_anchor_virtual = is_virtual;
    registry->clock_anchor_valid = true;
}
bool scene3d_clock_anchor_get(DomDocument* document, double* clock_ms, double* scheduler_time, bool* is_virtual) {
    auto* registry = scene3d_registry(document, false);
    if (!registry || !registry->clock_anchor_valid) return false;
    *clock_ms = registry->clock_anchor_ms;
    *scheduler_time = registry->clock_anchor_scheduler;
    *is_virtual = registry->clock_anchor_virtual;
    return true;
}
uint64_t* scene3d_navigation_sequence(DomDocument* document) {
    auto* registry = scene3d_registry(document, true);
    return registry ? &registry->navigation_sequence : nullptr;
}
uint64_t* scene3d_physics_sequence(DomDocument* document) {
    auto* registry = scene3d_registry(document, true);
    return registry ? &registry->physics_sequence : nullptr;
}
void scene3d_collect(DomDocument* document) {
    Scene3dRegistry* registry = scene3d_registry(document, false);
    if (!registry)
        return;
    Scene3dEntry** link = &registry->entries;
    while (*link) {
        Scene3dEntry* entry = *link;
        DomNode* node = dom_node_ref_validate(document, entry->root);
        bool attached = false;
        for (DomNode* parent = node; parent; parent = parent->parent)
            if (parent == document->root) {
                attached = true;
                break;
            }
        if (!attached) {
            *link = entry->next;
            scene3d_entry_destroy(entry);
            registry->count--;
        } else
            link = &entry->next;
    }
}
// a template re-render replaces the scene's DOM subtree; the entry, its GL
// context, its playback and its physics world follow the structurally corresponding viewport
void scene3d_follow_rebuild(DomDocument* document, DomNode* old_root, DomNode* new_root) {
    Scene3dRegistry* registry = scene3d_registry(document, false);
    if (!registry || !old_root || !new_root || old_root == new_root)
        return;
    for (Scene3dEntry* entry = registry->entries; entry; entry = entry->next) {
        DomNode* owner = dom_node_ref_validate(document, entry->root);
        DomNode* replacement = owner ? view_state_corresponding_node(owner, old_root, new_root) : nullptr;
        // Reconciliation hands off owners before it links the replacement.
        // A live old branch supplies the ancestry for a retained viewport.
        if (!replacement && owner) {
            DomNode* parent = old_root->parent ? old_root->parent.get() : new_root->parent.get();
            for (DomNode* node = parent; node; node = node->parent)
                if (node == owner) {
                    replacement = owner;
                    break;
                }
        }
        if (!replacement || !replacement->is_element() || !scene3d_tag(replacement->as_element(), "scene"))
            continue;
        entry->root = dom_node_ref(replacement);
        entry->mutation_epoch = DOM_MUTATION_EPOCH_UNSTAMPED;
        scene3d_runtime_follow_rebuild(entry->runtime, old_root, new_root);
        for (auto* choice = entry->lod_choices; choice; choice = choice->next) {
            view_state_ref_follow_rebuild(document, &choice->source, old_root, new_root);
        }
        scene3d_animation_follow_rebuild(entry->animation, old_root, new_root);
        scene3d_physics_follow_rebuild(entry->physics, old_root, new_root);
        scene3d_navigation_follow_rebuild(entry->navigation, old_root, new_root);
        scene3d_particles_follow_rebuild(entry->particles, old_root, new_root);
        scene3d_audio_follow_rebuild(entry->audio, old_root, new_root);
    }
}
void scene3d_release_subtree(DomNode* root) {
    // only elements can contain scene instances and carry document ownership.
    if (!root || !root->is_element())
        return;
    DomDocument* doc = root->as_element()->doc;
    if (!doc)
        return;
    Scene3dRegistry* registry = scene3d_registry(doc, false);
    if (!registry)
        return;
    Scene3dEntry** link = &registry->entries;
    while (*link) {
        Scene3dEntry* entry = *link;
        DomNode* node = dom_node_ref_validate(doc, entry->root);
        bool contained = false;
        for (DomNode* parent = node; parent; parent = parent->parent)
            if (parent == root) {
                contained = true;
                break;
            }
        if (contained) {
            *link = entry->next;
            scene3d_entry_destroy(entry);
            registry->count--;
        } else
            link = &entry->next;
    }
}
static void scene3d_note_audio_parameter(DomNode* target);
static void scene3d_note_source_epoch(DomDocument* document, uint32_t before, DomJsMutationKind kind,
                                      DomNode* target, const char* attribute, bool covered) {
    auto* registry = scene3d_registry(document, false);
    if (!registry)
        return;
    const uint32_t after = document->mutation_epoch;
    // an epoch without a reliable layer stamp starts a new covered interval.
    if (!covered || after < before)
        registry->source_epoch_start = after;
    else if (registry->source_epoch_end != before)
        registry->source_epoch_start = before;
    const bool attribute_write = covered && kind == DOM_JS_MUTATION_ATTRIBUTE && target && target->is_element();
    if (!attribute_write || after < before)
        registry->attribute_epoch_start = after;
    else {
        if (registry->source_epoch_end != before)
            registry->attribute_epoch_start = before;
        registry->attribute_writes[after % SCENE3D_SOURCE_WRITES] = dom_node_ref(target);
    }
    // An authored transform write releases the runtime override for that node.
    if (attribute_write && attribute && strcmp(attribute, "visible") &&
        (scene3d_pose_attribute(attribute) || !strcmp(attribute, "matrix"))) {
        Scene3dDrivenPose key = {};
        key.source = dom_node_ref(target);
        for (auto* entry = registry->entries; entry; entry = entry->next) {
            if (entry->driven_poses.erase(key)) ++entry->driven_revision;
        }
    }
    if (attribute_write && attribute &&
        (!strcmp(attribute, "instance-data") || !strcmp(attribute, "instance-count") ||
         !strcmp(attribute, "instance-capacity") || !strcmp(attribute, "instances"))) {
        for (auto* entry = registry->entries; entry; entry = entry->next) {
            auto** slot = scene3d_instance_stream_slot(entry, dom_node_ref(target));
            if (*slot) {
                scene3d_instance_stream_release(entry, slot);
                ++entry->driven_revision;
            }
        }
    }
    // camera pose and lens attributes are excluded from every projection fingerprint.
    bool camera_only = attribute_write && scene3d_tag(target->as_element(), "camera") && attribute &&
        (scene3d_pose_attribute(attribute) || scene3d_camera_lens_attribute(attribute));
    if (!camera_only || after < before)
        registry->camera_epoch_start = after;
    else if (registry->source_epoch_end != before)
        registry->camera_epoch_start = before;
    registry->source_epoch_end = after;
}

static Scene3dEntry* scene3d_entry(DomElement* root, bool create) {
    if (!root || !scene3d_tag(root, "scene"))
        return nullptr;
    Scene3dRegistry* registry = scene3d_registry(root->doc, create);
    if (!registry)
        return nullptr;
    DomNodeRef ref = dom_node_ref(root);
    for (Scene3dEntry* entry = registry->entries; entry; entry = entry->next)
        if (entry->root.address == ref.address && entry->root.expected_id == ref.expected_id)
            return entry;
    if (!create)
        return nullptr;
    static const RadiantSceneMutationOps mutation_ops = {scene3d_note_audio_parameter, scene3d_note_source_epoch};
    if (!radiant_dom_scene_mutation_register(&mutation_ops)) {
        log_error("scene3d registry: mutation observer registration failed");
        return nullptr;
    }
    if (registry->count >= 8) {
        log_error("scene3d registry: viewport quota exceeded");
        return nullptr;
    }
    Scene3dEntry* entry = (Scene3dEntry*)mem_calloc(1, sizeof(Scene3dEntry), MEM_CAT_RENDER);
    if (!entry)
        return nullptr;
    entry->runtime = scene3d_runtime_create(root);
    if (!entry->runtime) {
        mem_free(entry);
        return nullptr;
    }
    entry->document = root->doc;
    if (!scene3d_runtime_bind_admission(entry->runtime, entry, scene3d_admit_services, scene3d_sample_services)) {
        scene3d_runtime_destroy(entry->runtime);
        mem_free(entry);
        return nullptr;
    }
    entry->root = ref;
    entry->mutation_epoch = DOM_MUTATION_EPOCH_UNSTAMPED;
    entry->next = registry->entries;
    registry->entries = entry;
    registry->count++;
    return entry;
}
static void scene3d_note_audio_parameter(DomNode* target) {
    if (!target || !target->is_element() || !scene3d_tag(target->as_element(), "audio-source")) return;
    for (DomNode* node = dom_shadow_including_parent(target); node; node = dom_shadow_including_parent(node)) {
        if (!node->is_element() || !scene3d_tag(node->as_element(), "scene")) continue;
        auto* root = node->as_element();
        auto* entry = scene3d_entry(root, false);
        if (entry) {
            scene3d_physics_note_audio_parameter(entry->physics, root);
            // Pitch and gain are excluded from visual hashing; retain only an otherwise clean projection.
            if (entry->mutation_epoch != DOM_MUTATION_EPOCH_UNSTAMPED && entry->projection.pool &&
                entry->source_generation + 1u == root->layer_generation) {
                entry->source_generation = root->layer_generation;
                entry->mutation_epoch = root->doc->mutation_epoch;
            }
        }
    }
}
const char* scene3d_diagnostic(DomElement* root) {
    Scene3dEntry* e = scene3d_entry(root, false);
    if (e)
        return e->diagnostic;
    Scene3dRegistry* registry = root ? scene3d_registry(root->doc, false) : nullptr;
    return registry && registry->count >= 8 ? "scene viewport quota exceeded" : "scene3d has no rendered projection";
}
Scene3dAnimationState* scene3d_animations(DomElement* root) {
    Scene3dEntry* entry = scene3d_entry(root, false);
    return entry ? entry->animation : nullptr;
}
static bool scene3d_prepare_physics(Scene3dEntry* entry, DomElement* root, bool automatic) {
    auto refreshed = scene3d_physics_refresh(entry->physics, root, entry->diagnostic, sizeof(entry->diagnostic));
    // invalid compatible edits keep the previous owned world; only structural edits replace it.
    if (refreshed == SCENE3D_PHYSICS_REJECT)
        return false;
    if (refreshed == SCENE3D_PHYSICS_REBUILD) {
        scene3d_physics_destroy(entry->physics);
        entry->physics = nullptr;
        entry->physics =
            scene3d_physics_create(root, entry->diagnostic, sizeof(entry->diagnostic), automatic, entry->runtime);
    }
    return entry->physics != nullptr;
}
static bool scene3d_prepare_animation(Scene3dEntry* entry, DomElement* root) {
    if (!entry->animation) {
        entry->animation = scene3d_animation_create(root, entry->diagnostic, sizeof(entry->diagnostic), entry->runtime,
                                                    false, entry->physics);
    } else if (!scene3d_animation_refresh(entry->animation, root, entry->diagnostic, sizeof(entry->diagnostic),
                                          entry->physics)) {
        return false;
    }
    if (!entry->animation)
        return false;
    entry->diagnostic[0] = 0;
    return scene3d_physics_sample(entry->physics, entry->diagnostic, sizeof(entry->diagnostic));
}
static bool scene3d_prepare_audio(Scene3dEntry* entry, DomElement* root) {
    if (entry->audio) return true;
    auto* audio = scene3d_audio_create(root, entry->runtime);
    if (!audio || !radiant_audio_bind_owner(root->doc, entry, scene3d_audio_poll)) {
        scene3d_audio_destroy(audio);
        return scene3d_fail(entry, "audio: native owner admission failed");
    }
    entry->audio = audio; return true;
}
// RI-322: the physics, particle, audio and navigation owners write `entry->diagnostic` themselves, without
// scene3d_fail's log line, so a rejected frame logs their text here
static bool scene3d_service_failed(Scene3dEntry* entry, const char* service) {
    log_error("scene3d %s: %s", service, entry->diagnostic);
    return false;
}
static bool scene3d_prepare_services(Scene3dEntry* entry, DomElement* root, bool automatic = true) {
    if (!entry)
        return false;
    if (!scene3d_prepare_physics(entry, root, automatic) || !scene3d_prepare_animation(entry, root))
        return scene3d_service_failed(entry, "services");
    if (!entry->particles)
        entry->particles =
            scene3d_particles_create(root, entry->runtime, {entry, scene3d_particle_acquire, &entry->particle_owners});
    return (entry->particles &&
            scene3d_particles_prepare(entry->particles, root, automatic, entry->diagnostic, sizeof(entry->diagnostic)) &&
            scene3d_prepare_audio(entry, root) && scene3d_audio_prepare(entry->audio, root, entry->animation,
                entry->physics, entry->diagnostic, sizeof(entry->diagnostic))) ||
           scene3d_service_failed(entry, "services");
}
static const char* scene3d_sample_services(void* owner, double time) {
    return scene3d_audio_sample(((Scene3dEntry*)owner)->audio, time);
}
static void scene3d_audio_poll(void* owner, double now_ms) {
    (void)now_ms;
    auto* entry = (Scene3dEntry*)owner;
    auto* node = dom_node_ref_validate(entry->document, entry->root);
    if (!node || !node->is_element() || !dom_element_is_connected(node->as_element())) {
        // collection can retire this hook and entry; never touch the owner afterwards.
        scene3d_collect(entry->document); return;
    }
    scene3d_prepare_services(entry, node->as_element());
}
Scene3dAnimationState* scene3d_prepare_animations(DomElement* root) {
    auto* entry = scene3d_entry(root, true);
    return scene3d_prepare_services(entry, root) ? entry->animation : nullptr;
}
static Scene3dNavigation* scene3d_navigation_state(Scene3dEntry* entry, DomElement* root) {
    if (!entry->navigation)
        entry->navigation = scene3d_navigation_create(root, entry->runtime);
    return entry->navigation;
}
static bool scene3d_prepare_navigation(Scene3dEntry* entry, DomElement* root) {
    auto* navigation = scene3d_navigation_state(entry, root);
    return (navigation && scene3d_navigation_prepare(navigation, root, entry->diagnostic, sizeof(entry->diagnostic))) ||
           scene3d_service_failed(entry, "navigation");
}
static const char* scene3d_admit_services(void* owner) {
    auto* entry = (Scene3dEntry*)owner;
    DomNode* node = dom_node_ref_validate(entry->document, entry->root);
    if (!node || !node->is_element())
        return "scene3d admission: detached scene root";
    auto* root = node->as_element();
    if (!scene3d_prepare_services(entry, root) || (entry->navigation && !scene3d_prepare_navigation(entry, root)))
        return entry->diagnostic;
    return nullptr;
}
Scene3dEntry* scene3d_control_open(DomElement* root) { return scene3d_entry(root, true); }

static bool scene3d_contains_pose_node(DomElement* root, DomNode* node) {
    for (auto* parent = node ? node->parent.get() : nullptr; parent; parent = parent->parent)
        if (parent == root) return true;
    return false;
}

static void scene3d_prune_driven_poses(Scene3dEntry* entry, DomElement* root) {
    auto& poses = entry->driven_poses;
    DomNodeValidationScope owners(root->doc);
    size_t cursor = 0;
    Scene3dDrivenPose* pose;
    while (poses.next(&cursor, &pose)) {
        if (scene3d_contains_pose_node(root, dom_node_ref_validate(root->doc, pose->source))) continue;
        auto removed = *pose;
        poses.erase(removed);
        // Deletion can relocate entries in the probe chain.
        cursor = 0;
    }
}

static void scene3d_prune_instance_streams(Scene3dEntry* entry, DomElement* root) {
    DomNodeValidationScope owners(root->doc);
    auto** slot = &entry->instance_streams;
    while (*slot) {
        if (scene3d_contains_pose_node(root, dom_node_ref_validate(root->doc, (*slot)->source)))
            slot = &(*slot)->next;
        else
            scene3d_instance_stream_release(entry, slot);
    }
}

bool scene3d_control_instance_stream(Scene3dEntry* entry, DomElement* root, DomElement* node,
                                     unsigned count, const float* values, size_t length) {
    if (!node || node->doc != root->doc || !scene3d_tag(node, "mesh") || !dom_node_is_connected(root) ||
        !scene3d_contains_pose_node(root, node) || !count || !values ||
        !scene3d_present(node, "instance-capacity") || scene3d_present(node, "instances")) return false;
    auto** slot = scene3d_instance_stream_slot(entry, dom_node_ref(node));
    auto* stream = *slot;
    unsigned stride = stream ? stream->stride : 0;
    unsigned capacity = stream ? stream->capacity : 0;
    if (!stream) {
        float initial;
        if (!scene3d_number(node, "instance-count", 1, &initial) || initial < 1 ||
            initial > SCENE3D_INSTANCE_LIMIT || floorf(initial) != initial ||
            !scene3d_instance_stream_capacity(node, (unsigned)initial, &capacity)) return false;
        Scene3dObjectValue object(node, "instance-data");
        const auto map = object.value.asMap();
        if (!map.size() || map.size() > SCENE_INSTANCE_DATA_LIMIT) return false;
        auto entries = map.entries();
        const char* name;
        ItemReader value;
        while (entries.next(&name, &value)) {
            const auto length = value.asArray().length();
            if (!scene3d_shader_name(name) || length < initial || length > 4 * initial ||
                length % (unsigned)initial) return false;
            stride += (unsigned)length / (unsigned)initial;
        }
    }
    const size_t used = (size_t)count * stride;
    if (count > capacity || length < used) return false;
    for (size_t i = 0; i < used; i++) if (!isfinite(values[i])) return false;
    if (!stream) {
        if (entry->instance_stream_count >= SCENE_INSTANCE_STREAM_LIMIT) {
            scene3d_prune_instance_streams(entry, root);
            if (entry->instance_stream_count >= SCENE_INSTANCE_STREAM_LIMIT) return false;
            slot = scene3d_instance_stream_slot(entry, dom_node_ref(node));
        }
        stream = (Scene3dInstanceStream*)mem_calloc(1, sizeof(Scene3dInstanceStream), MEM_CAT_RENDER);
        if (!stream) return false;
        stream->values = (float*)mem_alloc((size_t)capacity * stride * sizeof(float), MEM_CAT_RENDER);
        if (!stream->values) {
            mem_free(stream);
            return false;
        }
        stream->source = dom_node_ref(node);
        stream->capacity = capacity;
        stream->stride = stride;
        *slot = stream;
        ++entry->instance_stream_count;
    }
    memcpy(stream->values, values, used * sizeof(float));
    stream->count = count;
    stream->revision = ++entry->driven_revision;
    return true;
}

bool scene3d_control_pose_batch(Scene3dEntry* entry, DomElement* root, const Scene3dPoseUpdate* updates, size_t count) {
    if (count == 0) return true;
    if (count > SCENE3D_DRIVEN_LIMIT || !dom_node_is_connected(root)) return false;
    auto& poses = entry->driven_poses;
    size_t added = 0;
    for (size_t i = 0; i < count; i++) {
        const auto& update = updates[i];
        auto* node = update.node;
        if (!node || node->doc != root->doc || !scene3d_tag(update.node, "group") ||
            !scene3d_contains_pose_node(root, update.node) || node->has_attribute("matrix"))
            return false;
        for (float value : update.values)
            if (!isfinite(value)) return false;
        if (update.values[0] == 0 && update.values[1] == 0 && update.values[2] == 0 && update.values[3] == 0)
            return false;
        added += !scene3d_driven_pose(entry, update.node);
    }
    if (poses.count() + added > SCENE3D_DRIVEN_LIMIT) {
        scene3d_prune_driven_poses(entry, root);
        if (poses.count() + added > SCENE3D_DRIVEN_LIMIT) return false;
    }
    // Reserve for the bounded table before publishing any part of the batch.
    if (!poses.initialized() && !poses.init(SCENE3D_DRIVEN_LIMIT * 2)) return false;
    const uint64_t revision = entry->driven_revision + 1;
    for (size_t i = 0; i < count; i++) {
        const auto& update = updates[i];
        auto* previous = scene3d_driven_pose(entry, update.node);
        if (previous && !memcmp(previous->values, update.values, sizeof(update.values))) continue;
        Scene3dDrivenPose pose = {};
        pose.source = dom_node_ref(update.node);
        pose.revision = revision;
        memcpy(pose.values, update.values, sizeof(pose.values));
        poses.set(pose);
        entry->driven_revision = revision;
    }
    return true;
}
bool scene3d_control_prepare_services(Scene3dEntry* entry, DomElement* root) {
    return scene3d_prepare_services(entry, root) && scene3d_audio_reserve_clip(entry->audio);
}
bool scene3d_control_prepare_audio(Scene3dEntry* entry, DomElement* root) {
    return scene3d_prepare_audio(entry, root);
}
Scene3dNavigation* scene3d_control_navigation(Scene3dEntry* entry, DomElement* root) {
    return scene3d_navigation_state(entry, root);
}
Scene3dControlServices scene3d_control_services(Scene3dEntry* entry) {
    return {entry->runtime, entry->physics, entry->animation, entry->audio, entry->particles};
}

Scene3dNavigation* scene3d_navigation(DomElement* root) {
    auto* entry = scene3d_entry(root, false);
    return entry ? entry->navigation : nullptr;
}
Scene3dParticles *scene3d_particles(DomElement *root) {
    auto *entry = scene3d_entry(root, false);
    return entry ? entry->particles : nullptr;
}
Scene3dRuntime* scene3d_runtime(DomElement* root) {
    auto* entry = scene3d_entry(root, false);
    return entry ? entry->runtime : nullptr;
}
bool scene3d_seek(DomElement* root, size_t ticks) {
    auto* entry = scene3d_entry(root, true);
    if (!entry || ticks > 100000 || !scene3d_prepare_services(entry, root))
        return false;
    Scene3dRuntimeStats stats = {};
    scene3d_runtime_stats(entry->runtime, &stats);
    struct ParticleReplay {
        Scene3dParticles *value;
        ~ParticleReplay() { scene3d_particles_destroy(value); }
    } replay = {scene3d_particles_replay(entry->particles, ticks, stats.timestep, entry->diagnostic,
                                         sizeof(entry->diagnostic))};
    if (!replay.value || !scene3d_particles_replay_current(entry->particles, replay.value) ||
        !scene3d_runtime_pause(entry->runtime, true))
        return false;
    if (scene3d_physics_has_ragdolls(entry->physics) || scene3d_physics_has_root_motion(entry->physics) ||
        scene3d_particles_needs_world(entry->particles)) {
        if (!scene3d_physics_replay(entry->physics, ticks, &entry->animation))
            return false;
    } else if (!scene3d_physics_seek(entry->physics, ticks) ||
               !scene3d_animation_seek(entry->animation, ticks * stats.timestep))
        return false;
    bool committed = scene3d_physics_sample(entry->physics, entry->diagnostic, sizeof(entry->diagnostic)) &&
           scene3d_runtime_reset_clock(entry->runtime, ticks) &&
           scene3d_particles_adopt_after_replay(entry->particles, replay.value);
    if (committed) {
        scene3d_audio_reset(entry->audio);
        committed = scene3d_audio_prepare(entry->audio, root, entry->animation, entry->physics,
            entry->diagnostic, sizeof(entry->diagnostic));
    }
    return committed;
}
Scene3dPhysics* scene3d_physics(DomElement* root) {
    Scene3dEntry* entry = scene3d_entry(root, false);
    return entry ? entry->physics : nullptr;
}
bool scene3d_stats(DomElement* root, Scene3dStats* stats) {
    Scene3dEntry* e = scene3d_entry(root, false);
    if (!e || !stats)
        return false;
    *stats = e->stats;
    stats->physics_compiles = scene3d_physics_compile_count(e->physics);
    native_gl_stats(e->graphics, &stats->graphics);
    scene3d_runtime_stats(e->runtime, &stats->runtime);
    PoolStats pool = {};
    pool_get_detailed_stats(e->projection.pool, &pool);
    stats->projection_bytes = pool.live_bytes;
    stats->projection_reserved_bytes = pool.reserved_bytes;
    for (int i = 0; i < e->projection.branch_count; i++) {
        const auto& draws = e->projection.branches[i].draws;
        stats->geometries += draws.geometry_count;
        stats->textures += draws.texture_count;
        if (auto* branch_pool = draws.pool) {
            PoolStats branch = {};
            pool_get_detailed_stats(branch_pool, &branch);
            stats->projection_bytes += branch.live_bytes;
            stats->projection_reserved_bytes += branch.reserved_bytes;
        }
    }
    for (auto* batch = e->projection.shared_uploads; batch; batch = batch->next) {
        PoolStats assets = {};
        pool_get_detailed_stats(batch->storage.pool, &assets);
        stats->projection_bytes += assets.live_bytes;
        stats->projection_reserved_bytes += assets.reserved_bytes;
    }
    for (auto* asset = e->projection.revisions; asset; asset = asset->next_revision) {
        PoolStats revision = {};
        pool_get_detailed_stats(asset->revision, &revision);
        stats->projection_bytes += revision.live_bytes;
        stats->projection_reserved_bytes += revision.reserved_bytes;
    }
    stats->snapshot_bytes = e->snapshot ? (uint64_t)e->snapshot->pitch * e->snapshot->height : 0;
    stats->lods = (unsigned)e->projection.lod_count;
    stats->lod_state_bytes = 0;
    for (auto* choice = e->lod_choices; choice; choice = choice->next)
        stats->lod_state_bytes += sizeof(Scene3dLodChoice);
    return true;
}
void scene3d_context_lost(DomElement* root) {
    Scene3dEntry* e = scene3d_entry(root, false);
    if (!e)
        return;
    scene3d_particle_gpu_owner_lost(&e->particle_owners, false);
    native_gl_lose(e->graphics);
    scene3d_projection_destroy(e);
    native_gl_destroy(e->graphics);
    e->graphics = nullptr;
    for (unsigned i = 0; i < SCENE_PROGRAM_VARIANTS; i++) {
        e->programs[i] = {};
        e->program_state[i] = {};
    }
    mem_free(e->mapped_programs);
    e->mapped_programs = nullptr;
    e->mapped_count = e->mapped_capacity = 0;
    e->target = {};
    e->hdr_target = {};
    e->layer_target = {};
    e->upscale = {};
    for (auto& variants : e->output_programs)
        for (auto& layouts : variants)
            for (auto& program : layouts)
                program = {};
    e->white = {};
    scene3d_retire_snapshot(e);
    e->mutation_epoch = DOM_MUTATION_EPOCH_UNSTAMPED;
    e->environment_atlas = {};
    e->environment_pingpong = {};
    e->environment_filter = {};
    e->environment_key = 0;
    e->environment_image = {};
    e->environment_unwrap = {};
    mem_free(e->environment_path);
    e->environment_path = nullptr;
    e->environment_image_hash = 0;
    for (auto &program : e->shadow_programs)
        program = {};
    e->particle_program = {};
    e->particle_order_program = {};
    e->shadow_blank = {};
    for (unsigned s = 0; s < SCENE_SHADOW_LIMIT; s++) {
        e->shadow_maps[s] = {};
        e->shadow_sizes[s] = 0;
        e->shadow_cubes[s] = false;
        e->shadow_keys[s] = 0;
        e->shadow_frame_keys[s] = 0;
        e->shadow_times[s] = 0;
    }
    mem_free(e->shader_programs);
    e->shader_programs = nullptr;
    e->shader_program_count = e->shader_program_capacity = 0;
    e->stats.shader_programs = 0;
    for (auto* group : {e->post_linear, e->post_blur, e->post_display, e->post_aux, e->post_programs})
        for (unsigned i = 0; i < (group == e->post_programs ? 4u : 2u); i++)
            group[i] = {};
    for (auto& level : e->post_bloom_mips) for (auto& resource : level) resource = {};
    for (auto& resource : e->post_bloom_programs) resource = {};
    for (unsigned i = 0; i < 2; i++) {
        e->post_history[i] = e->post_history_depth[i] = e->post_aux_history[i] = {};
        e->post_aux_history_valid[i] = false;
    }
    e->post_depth_copy[0] = e->post_depth_copy[1] = {};
    for (auto& picture : e->picture_targets) picture = {};
    for (auto& texture : e->post_target_textures) texture = {};
    e->post_history_valid = false;
    e->post_width = e->post_height = e->post_needs = 0;
    e->hdr_sampled_depth = false;
    e->target_samples = 0;
    e->transmission_target = {};
    e->transmission_copy = {};
    e->transmission_width = e->transmission_height = 0;

    // simulation state lived on the lost context; the next projection restarts from the initial records
    for (unsigned i = 0; i < e->simulation_count; i++)
        scene3d_simulation_release(nullptr, e->simulations[i]);
    e->simulation_count = 0;
    e->fullscreen_buffer = {};
    e->fullscreen_triangle = {};
    e->skeleton_program = e->skeleton_buffer = e->skeleton_vertices = {};
    for (NativeGlResource& plane : e->environment_planes)
        plane = {};
}

// The vertex stage, after the `#version` line and the variant's defines (SHADOWS adds the
// shadow-map coordinates); the depth programs of shadow passes use it too.
static const char *scene3d_vertex_body = R"GLSL(
layout(location=0) in vec3 position;
layout(location=1) in vec3 normal;
layout(location=2) in vec2 uv;
layout(location=3) in vec4 color;
layout(location=4) in mat4 instance;
layout(location=8) in vec4 skin_indices;
layout(location=9) in vec4 skin_weights;
layout(location=10) in vec3 morph_position0;
layout(location=11) in vec3 morph_position1;
layout(location=12) in vec3 morph_normal0;
layout(location=13) in vec3 morph_normal1;
layout(location=14) in vec4 tangent;
layout(location=15) in vec2 uv1;
uniform mat4 model, projection;
#ifdef STANDARD
uniform float mtoon_outline, mtoon_outline_mode, mtoon_outline_width;
uniform vec3 mtoon_uv_motion;
uniform float mtoon_uv_active;
#if HAS_mtoon_uv_mask_map
uniform sampler2D mtoon_uv_mask_map;
#endif
uniform vec3 uv_rows[MAP_COUNT*2];
uniform float uv_sets[MAP_COUNT];
#if HAS_mtoon_outline_map
uniform sampler2D mtoon_outline_map;
#endif
#endif
uniform sampler2D palette;
#ifdef PARTICLES
uniform sampler2D particle_positions, particle_births, particle_order;
uniform float particle_sorted, particle_billboard;
#ifdef PARTICLE_TRAILS
uniform sampler2D particle_trails;
uniform vec4 particle_trail_info;
uniform float particle_trail_fade;
#endif
flat out float particle_frame;
ivec2 particle_cell(int slot, int stride) {
    int columns = textureSize(particle_positions, 0).x / stride;
    return ivec2(slot % columns * stride, slot / columns);
}
int particle_draw_slot() {
    if (particle_sorted > 0.5) {
        int columns = textureSize(particle_order, 0).x;
        int ordinal = int(skin_indices.y);
        vec4 order = texelFetch(particle_order, ivec2(ordinal % columns, ordinal / columns), 0);
        return order.z > 0.5 ? int(order.y) : -1;
    }
#if defined(GPU_PARTICLES) || defined(PARTICLE_TRAILS)
    return int(skin_indices.x);
#else
    return int(skin_indices.y);
#endif
}
#endif
uniform vec2 morph_weights;
uniform float skinned, colored, instance_colored;
out vec3 world_normal, world_position;
#ifdef TRANSMISSION
out vec3 transmission_scale;
#endif
out vec4 vertex_color;
out vec3 world_tangent, world_bitangent; // zero when the mesh has no tangents
#if DRAWABLE_KIND > 0 && DRAWABLE_KIND == POINT_KIND
sample out vec2 texture_uv,texture_uv1;
sample out vec2 point_coord;
#else
out vec2 texture_uv,texture_uv1;
#endif
#ifdef SHADOWS
// each casting light's map coordinates, from the position pushed along the normal by its normal bias
uniform mat4 shadow_matrices[4];
uniform vec4 shadow_params[4]; // intensity, bias, normal bias, softness
uniform float back_side;       // a back-side material's normals face inward (Three.js FLIP_SIDED), and so does its normal bias
out vec4 shadow_coords[4];
#endif
// a bone matrix is one palette row: four texels, one per column
mat4 bone(float index) {
    int row = int(index);
    return mat4(texelFetch(palette, ivec2(0, row), 0), texelFetch(palette, ivec2(1, row), 0),
        texelFetch(palette, ivec2(2, row), 0), texelFetch(palette, ivec2(3, row), 0));
}
)GLSL";
static const char *scene3d_vertex_main = R"GLSL(
#ifdef PARTICLE_TRAILS
vec4 particle_trail_point(int slot, int ordinal) {
    int samples = int(particle_trail_info.x), head = int(particle_trail_info.y), columns = int(particle_trail_info.z);
    return texelFetch(particle_trails, ivec2(slot % columns * samples + (head + samples - ordinal) % samples,
                                            slot / columns), 0);
}
void particle_trail_vertex(int slot) {
    int segment = int(position.x);
    vec4 a = particle_trail_point(slot, segment), b = particle_trail_point(slot, segment + 1);
    float lifetime = particle_trail_info.w;
    if (a.w < 0.0 || b.w < 0.0 || a.w >= lifetime) { drawable_hidden(); return; }
    if (b.w > lifetime) b = mix(a, b, (lifetime - a.w) / (b.w - a.w));
    ivec2 address = particle_cell(slot, 3);
    particle_frame = texelFetch(particle_positions, address + ivec2(1, 0), 0).w;
    vec4 tint = texelFetch(particle_positions, address + ivec2(2, 0), 0);
    vec4 first = tint, last = tint;
    if (particle_trail_fade > 0.5) { first.a *= max(0.0, 1.0 - a.w / lifetime); last.a *= max(0.0, 1.0 - b.w / lifetime); }
    world_normal = vec3(view[0][2], view[1][2], view[2][2]); world_tangent = world_bitangent = vec3(0.0);
    float side = 1.0 - mod(position.y, 2.0);
    drawable_segment(model, model * vec4(a.xyz, 1.0), model * vec4(b.xyz, 1.0), position.y, first, last,
                     vec2(a.w / lifetime, side), vec2(b.w / lifetime, side),
                     vec2(a.w / lifetime, side), vec2(b.w / lifetime, side), false);
}
#endif
void main() {
    mat4 world = model * instance;
#ifdef PARTICLES
    int particle_slot = particle_draw_slot();
    if (particle_slot < 0) { gl_Position = vec4(2.0, 2.0, 2.0, 1.0); return; }
#ifdef PARTICLE_TRAILS
    particle_trail_vertex(particle_slot); return;
#else
    vec4 particle_tint;
    vec3 particle_billboard_pose;
#ifdef CPU_PARTICLES
    ivec2 particle_address = particle_cell(particle_slot, 5);
    mat4 particle_basis = mat4(texelFetch(particle_positions, particle_address, 0),
                         texelFetch(particle_positions, particle_address + ivec2(1, 0), 0),
                         texelFetch(particle_positions, particle_address + ivec2(2, 0), 0),
                         texelFetch(particle_positions, particle_address + ivec2(3, 0), 0));
    particle_frame = particle_basis[0].w;
    particle_billboard_pose = vec3(particle_basis[1].w, particle_basis[2].w, particle_basis[3].w);
    particle_basis[0].w = particle_basis[1].w = particle_basis[2].w = 0.0;
    particle_basis[3].w = 1.0;
    world = model * particle_basis;
    particle_tint = texelFetch(particle_positions, particle_address + ivec2(4, 0), 0);
#endif
#ifdef GPU_PARTICLES
    ivec2 address = particle_cell(particle_slot, 3), cell = ivec2(address.x / 3, address.y);
    vec4 particle = texelFetch(particle_positions, address, 0);
    vec4 particle_rotation = texelFetch(particle_positions, address + ivec2(1, 0), 0);
    vec3 rotation = particle_rotation.xyz;
    particle_frame = particle_rotation.w;
    particle_tint = texelFetch(particle_positions, address + ivec2(2, 0), 0);
    vec3 co = cos(rotation), si = sin(rotation);
    mat3 turn = mat3(vec3(co.y * co.z, si.x * si.y * co.z + co.x * si.z, -co.x * si.y * co.z + si.x * si.z),
                     vec3(-co.y * si.z, -si.x * si.y * si.z + co.x * co.z, co.x * si.y * si.z + si.x * co.z),
                     vec3(si.y, -si.x * co.y, co.x * co.y));
    vec3 a = texelFetch(particle_births, ivec2(cell.x * 9 + 6, cell.y), 0).xyz;
    vec3 b = texelFetch(particle_births, ivec2(cell.x * 9 + 7, cell.y), 0).xyz;
    vec3 c = texelFetch(particle_births, ivec2(cell.x * 9 + 8, cell.y), 0).xyz;
    mat3 basis = transpose(mat3(a, b, c)) * turn;
    mat4 particle_basis = mat4(vec4(basis[0] * particle.w, 0.0), vec4(basis[1] * particle.w, 0.0),
                              vec4(basis[2] * particle.w, 0.0), vec4(particle.xyz, 1.0));
    world = model * particle_basis;
    particle_billboard_pose = vec3(length(vec3(a.x, b.x, c.x)), length(vec3(a.y, b.y, c.y)), 0.0) * particle.w;
    particle_billboard_pose.z = rotation.z;
#endif
    if (particle_billboard > 0.5) {
        vec3 right = normalize(camera_right()), up = camera_up();
        up = normalize(up - right * dot(up, right));
        vec2 size = particle_billboard_pose.xy * vec2(length(model[0].xyz), length(model[1].xyz));
        float co = cos(particle_billboard_pose.z), si = sin(particle_billboard_pose.z);
        // camera-facing presentation replaces orientation; frozen birth scale and Z roll remain.
        world = mat4(vec4((right * co + up * si) * size.x, 0.0),
                     vec4((-right * si + up * co) * size.y, 0.0),
                     vec4(normalize(cross(right, up)) * max(size.x, size.y), 0.0), world[3]);
    }
#endif
#endif
#if DRAWABLE_KIND > 0
    drawable_vertex(world);return;
#else
#ifdef TRANSMISSION
    transmission_scale=vec3(length(world[0].xyz),length(world[1].xyz),length(world[2].xyz));
#endif
    vec3 vertex = position + morph_position0*morph_weights.x + morph_position1*morph_weights.y;
    vec3 posed_normal = normal + morph_normal0*morph_weights.x + morph_normal1*morph_weights.y;
    vec3 posed_tangent = tangent.xyz;
    if(skinned>0.5) {
        mat4 skin = bone(skin_indices.x)*skin_weights.x+bone(skin_indices.y)*skin_weights.y+
            bone(skin_indices.z)*skin_weights.z+bone(skin_indices.w)*skin_weights.w;
        vertex=(skin*vec4(vertex,1.0)).xyz;posed_normal=mat3(skin)*posed_normal;posed_tangent=mat3(skin)*posed_tangent;
    }

    outdoor_vertex(vertex,posed_normal,posed_tangent,world);
    world_normal = transpose(inverse(mat3(world))) * posed_normal;
    // the tangent follows the surface (not the inverse transpose); the bitangent completes the frame
    vec3 t = mat3(world) * posed_tangent;
    world_tangent = dot(t,t) > 0.0 ? normalize(t) : vec3(0.0);
    world_bitangent = dot(t,t) > 0.0 ? normalize(cross(normalize(world_normal), world_tangent) * tangent.w) : vec3(0.0);
    vertex_color = colored>0.5?color:vec4(1);
    if (instance_colored > 0.5) vertex_color.rgb *= skin_indices.rgb;
#if defined(PARTICLES) && !defined(PARTICLE_TRAILS)
    vertex_color *= particle_tint;
#endif
    texture_uv = uv; texture_uv1 = uv1;
    vec4 placed = world * vec4(vertex,1.0); world_position = placed.xyz;
#ifdef SHADOWS
    vec3 shadow_normal = normalize(world_normal) * (back_side > 0.5 ? -1.0 : 1.0);
    for (int i=0; i<4; i++) shadow_coords[i] = shadow_matrices[i] * vec4(placed.xyz + shadow_normal*shadow_params[i].z, 1.0);
#endif
    gl_Position = projection * placed;
#ifdef STANDARD
    if (mtoon_outline > 0.5) {
        // Extrude the deformed normal before projection, as in the MToon reference.
        vec3 object_normal = normalize(posed_normal);
        float width = mtoon_outline_width * length(transpose(inverse(mat3(world))) * object_normal);
#if HAS_mtoon_outline_map
        vec2 outline_source = uv_sets[UV_mtoon_outline_map] > 0.5 ? uv1 : uv;
        if (mtoon_uv_active > 0.5) {
            float mask = 1.0;
#if HAS_mtoon_uv_mask_map
            vec3 mask_uv = vec3(uv_sets[UV_mtoon_uv_mask_map] > 0.5 ? uv1 : uv, 1.0);
            vec2 mask_map = vec2(dot(uv_rows[UV_mtoon_uv_mask_map*2],mask_uv),dot(uv_rows[UV_mtoon_uv_mask_map*2+1],mask_uv));
            mask = textureLod(mtoon_uv_mask_map,mask_map,0.0).b;
#endif
            outline_source = scene3d_uv_animate(outline_source,mtoon_uv_motion,mask);
        }
        vec3 outline_uv = vec3(outline_source, 1.0);
        vec2 mapped = vec2(dot(uv_rows[UV_mtoon_outline_map*2], outline_uv), dot(uv_rows[UV_mtoon_outline_map*2+1], outline_uv));
        width *= textureLod(mtoon_outline_map, mapped, 0.0).g;
#endif
        if (mtoon_outline_mode > 1.5) {
            float projection_y = length(vec3(projection[0][1], projection[1][1], projection[2][1]));
            width *= -(view * placed).z / projection_y;
        }
        gl_Position = projection * world * vec4(vertex + object_normal * width, 1.0);
        gl_Position.z += 1e-6 * gl_Position.w;
    }
#endif
#endif
}
)GLSL";
static void scene3d_append_drawable_defines(StrBuf* source, unsigned kind) {
    strbuf_append_format(source, "#define DRAWABLE_KIND %u\n#define POINT_KIND %u\n#define SPRITE_KIND %u\n", kind,
                         (unsigned)SCENE_POINTS, (unsigned)SCENE_SPRITE);
}
static void scene3d_append_particle_defines(StrBuf *source, unsigned mode) {
    if (!mode) return;
    strbuf_append_str(source, "#define PARTICLES\n");
    strbuf_append_str(source, mode == 1 ? "#define GPU_PARTICLES\n" :
                              mode == 3 ? "#define PARTICLE_TRAILS\n" : "#define CPU_PARTICLES\n");
}
// Shared by fragment texture sampling and vertex-stage outline width sampling.
static const char* scene3d_uv_animation = R"GLSL(
vec2 scene3d_uv_animate(vec2 uv, vec3 motion, float mask) {
    float c=cos(motion.z*mask), s=sin(motion.z*mask);
    return mat2(c,-s,s,c)*(uv-0.5)+0.5+motion.xy*mask;
}
)GLSL";
static void scene3d_append_vertex_source(StrBuf* source, unsigned kind = 0, unsigned mapped = 0) {
    scene3d_append_drawable_defines(source, kind);
    strbuf_append_format(source, "#define MAP_COUNT %u\n#define UV_mtoon_outline_map %u\n#define UV_mtoon_uv_mask_map %u\n#define HAS_mtoon_outline_map %u\n#define HAS_mtoon_uv_mask_map %u\n",
        (unsigned)SCENE_MAP_COUNT, (unsigned)SCENE_MAP_MTOON_OUTLINE, (unsigned)SCENE_MAP_MTOON_UV_MASK,
        (mapped & (1u << (SCENE_MAP_MTOON_OUTLINE - SCENE_MAP_CLEARCOAT))) ? 1u : 0u,
        (mapped & (1u << (SCENE_MAP_MTOON_UV_MASK - SCENE_MAP_CLEARCOAT))) ? 1u : 0u);
    strbuf_append_str(source, scene3d_vertex_body);
    strbuf_append_str(source, scene3d_uv_animation);
    strbuf_append_str(source, scene3d_drawable_vertex);
    strbuf_append_str(source, scene3d_outdoor_vertex);
    strbuf_append_str(source, scene3d_vertex_main);
}
// The fragment stage, after the `#version` line and the variant's defines:
// STANDARD selects metallic-roughness shading, TONE_MAPPING 1 or 2 the neutral
// or ACES curve. The BRDF and both curves follow Three.js r186 line for line,
// so its renderer can serve as the oracle.
// the same sampling coordinates drive color and alpha-tested shadow passes.
static const char* scene3d_uv_fragment = R"GLSL(
#if DRAWABLE_KIND > 0 && DRAWABLE_KIND == POINT_KIND
sample in vec2 texture_uv,texture_uv1;
sample in vec2 point_coord;
#else
in vec2 texture_uv,texture_uv1;
#endif
uniform vec3 uv_rows[MAP_COUNT*2];
uniform float uv_sets[MAP_COUNT];
uniform vec3 mtoon_uv_motion;
uniform float mtoon_uv_active;
#ifdef PARTICLES
flat in float particle_frame;
uniform vec3 particle_sheet_grid;
#endif
vec2 map_uv(int slot) {
    vec2 source=uv_sets[slot]>0.5?texture_uv1:texture_uv;
    if (mtoon_uv_active>0.5 && (slot==UV_image || slot==UV_normal_map || slot==UV_emissive_map ||
        slot==UV_mtoon_shade_map || slot==UV_mtoon_shift_map || slot==UV_mtoon_rim_map || slot==UV_mtoon_outline_map)) {
        float mask=1.0;
#if HAS_mtoon_uv_mask_map
        vec3 original=vec3(uv_sets[UV_mtoon_uv_mask_map]>0.5?texture_uv1:texture_uv,1.0);
        vec2 mask_uv=vec2(dot(uv_rows[UV_mtoon_uv_mask_map*2],original),dot(uv_rows[UV_mtoon_uv_mask_map*2+1],original));
        mask=texture(mtoon_uv_mask_map,mask_uv).b;
#endif
        source=scene3d_uv_animate(source,mtoon_uv_motion,mask);
    }
    vec3 uv=vec3(source,1.0);
    vec2 mapped = vec2(dot(uv_rows[slot*2],uv),dot(uv_rows[slot*2+1],uv));
#ifdef PARTICLES
    vec2 cell = vec2(mod(particle_frame, particle_sheet_grid.x),
                     particle_sheet_grid.y - 1.0 - floor(particle_frame / particle_sheet_grid.x));
    mapped = (cell + particle_sheet_grid.z + mapped * (1.0 - 2.0 * particle_sheet_grid.z)) / particle_sheet_grid.xy;
#endif
    return mapped;
}
)GLSL";
static void scene3d_append_uv_source(StrBuf* source, unsigned mapped = 0) {
    scene3d_append_drawable_defines(source, (mapped >> SCENE_DRAWABLE_SHIFT) & 7u);
    strbuf_append_format(source, "#define MAP_COUNT %u\n", (unsigned)SCENE_MAP_COUNT);
    for (unsigned slot = 0; slot < SCENE_MAP_COUNT; slot++)
        strbuf_append_format(source, "#define UV_%s %u\n", scene3d_map_specs[slot].sampler, slot);
    for (unsigned slot = SCENE_MAP_CLEARCOAT; slot < SCENE_MAP_COUNT; slot++) {
        bool present = (mapped & (1u << (slot - SCENE_MAP_CLEARCOAT))) != 0;
        const char* sampler = scene3d_map_specs[slot].sampler;
        strbuf_append_format(source, "#define HAS_%s %u\n", sampler, present ? 1u : 0u);
        if (present)
            strbuf_append_format(source, "uniform sampler2D %s;\n", sampler);
    }
    if (mapped & SCENE_RELIEF_FEATURE) strbuf_append_str(source, "#define MORPH_RELIEF\n");
    if (mapped & SCENE_FIBER_FEATURE) strbuf_append_str(source, "#define FIBER_BRDF\n");
    strbuf_append_str(source, scene3d_uv_animation);
    strbuf_append_str(source, scene3d_uv_fragment);
}
static const char* scene3d_fragment_body = R"GLSL(
in vec3 world_normal, world_position;
in vec4 vertex_color;
uniform vec4 material;
uniform float lambert, textured, opaque, light_count, display_blend;
#ifdef MASK
uniform float alpha_cutoff; // fragments of a masked material below it are cut out
#endif
uniform vec3 ambient, emissive;
#ifdef PHYSICAL
uniform vec3 fresnel_rim;
uniform vec4 iris_centers, cornea;
#endif
uniform sampler2D light_data;
vec4 light_texel(int i, int field) { return texelFetch(light_data, ivec2((i % 4)*4+field, 16+i/4), 0); }
vec2 light_dfg(vec2 uv) {
    float row = clamp(uv.y*16.0, 0.5, 15.5);
    return texture(light_data, vec2(uv.x, row / float(textureSize(light_data,0).y))).rg;
}
uniform sampler2D image;
out vec4 fragment;
uniform vec3 sky, ground, hemisphere; // the hemisphere light's colors (black without one) and the unit direction to its sky
vec3 hemisphere_light(vec3 n) { return mix(ground, sky, 0.5*dot(n,hemisphere)+0.5); }
#ifdef ENVIRONMENT
uniform sampler2D environment;        // the prefiltered cube-UV atlas
uniform float environment_intensity;
#endif
#ifdef SHADOWS
// Three.js r186 PCF: five Vogel-disk taps, turned per pixel by interleaved gradient noise, each a
// hardware 2x2 depth comparison; beyond a map's frustum the surface is lit. SHADOW_CUBES marks the
// slots that hold a point light's cube map.
#if (SHADOW_CUBES & 1) != 0
uniform samplerCubeShadow shadow0;
#else
uniform sampler2DShadow shadow0;
#endif
#if (SHADOW_CUBES & 2) != 0
uniform samplerCubeShadow shadow1;
#else
uniform sampler2DShadow shadow1;
#endif
#if (SHADOW_CUBES & 4) != 0
uniform samplerCubeShadow shadow2;
#else
uniform sampler2DShadow shadow2;
#endif
#if (SHADOW_CUBES & 8) != 0
uniform samplerCubeShadow shadow3;
#else
uniform sampler2DShadow shadow3;
#endif
uniform vec4 shadow_params[4];  // intensity, bias, normal bias, softness (PCF radius in texels)
uniform float shadow_sizes[4];  // map texels per side
uniform vec2 shadow_ranges[4];  // a point light's near and far planes
uniform float shadow_lights[4]; // light index for each shadow slot
uniform float shadow_cascades[4];
uniform vec4 cascade_ranges[4]; // camera-space near/far, transition fraction, reserved
uniform mat4 cascade_view;
uniform float receive;          // whether this mesh receives shadows
in vec4 shadow_coords[4];
vec4 shadow_coord(int slot) {
    if (slot == 0) return shadow_coords[0];
    if (slot == 1) return shadow_coords[1];
    if (slot == 2) return shadow_coords[2];
    return shadow_coords[3];
}
vec2 vogel_sample(int index, float phi) {
    float r = sqrt((float(index) + 0.5) / 5.0), theta = float(index)*2.399963229728653 + phi;
    return vec2(cos(theta), sin(theta))*r;
}
float shadow_noise() { return fract(52.9829189*fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))))*6.283185307179586; }
// a directional or spot light's map (getShadow)
float plane_shadow(sampler2DShadow map, vec4 coord, vec4 params, float size) {
    coord.xyz /= coord.w;
    coord.z += params.y;
    float shadow = 1.0;
    if (coord.x >= 0.0 && coord.x <= 1.0 && coord.y >= 0.0 && coord.y <= 1.0 && coord.z <= 1.0) {
        float radius = params.w / size, phi = shadow_noise();
        shadow = 0.0;
        for (int i=0; i<5; i++) shadow += texture(map, vec3(coord.xy + vogel_sample(i,phi)*radius, coord.z));
        shadow *= 0.2;
    }
    return mix(1.0, shadow, params.x);
}
// a point light's cube map (getPointShadow): the face's perspective depth along the major axis,
// with the taps spread across the direction's tangent plane
float cube_shadow(samplerCubeShadow map, vec4 coord, vec4 params, float size, vec2 range) {
    vec3 toward = normalize(coord.xyz), extent = abs(coord.xyz);
    float depth = max(max(extent.x, extent.y), extent.z), shadow = 1.0;
    if (depth - range.y <= 0.0 && depth - range.x >= 0.0) {
        float compare = (range.y*(depth - range.x))/(depth*(range.y - range.x)) + params.y;
        float texel = params.w / size, phi = shadow_noise();
        vec3 across = abs(toward);
        vec3 tangent = normalize(cross(toward, across.x > across.z ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
        vec3 bitangent = cross(toward, tangent);
        shadow = 0.0;
        for (int i=0; i<5; i++) {
            vec2 s = vogel_sample(i, phi);
            shadow += texture(map, vec4(toward + (tangent*s.x + bitangent*s.y)*texel, compare));
        }
        shadow *= 0.2;
    }
    return mix(1.0, shadow, params.x);
}
#if (SHADOW_CUBES & 1) != 0
#define SLOT_SHADOW0(c,p) cube_shadow(shadow0, c, p, shadow_sizes[0], shadow_ranges[0])
#else
#define SLOT_SHADOW0(c,p) plane_shadow(shadow0, c, p, shadow_sizes[0])
#endif
#if (SHADOW_CUBES & 2) != 0
#define SLOT_SHADOW1(c,p) cube_shadow(shadow1, c, p, shadow_sizes[1], shadow_ranges[1])
#else
#define SLOT_SHADOW1(c,p) plane_shadow(shadow1, c, p, shadow_sizes[1])
#endif
#if (SHADOW_CUBES & 4) != 0
#define SLOT_SHADOW2(c,p) cube_shadow(shadow2, c, p, shadow_sizes[2], shadow_ranges[2])
#else
#define SLOT_SHADOW2(c,p) plane_shadow(shadow2, c, p, shadow_sizes[2])
#endif
#if (SHADOW_CUBES & 8) != 0
#define SLOT_SHADOW3(c,p) cube_shadow(shadow3, c, p, shadow_sizes[3], shadow_ranges[3])
#else
#define SLOT_SHADOW3(c,p) plane_shadow(shadow3, c, p, shadow_sizes[3])
#endif
float shadow_slot(int slot) {
    vec4 coord=shadow_coord(slot),params=shadow_params[slot];
    if(slot==0) return SLOT_SHADOW0(coord,params);
    if(slot==1) return SLOT_SHADOW1(coord,params);
    if(slot==2) return SLOT_SHADOW2(coord,params);
    return SLOT_SHADOW3(coord,params);
}
float light_shadow(int light) {
    int first=-1,count=0;
    for(int i=0;i<4;i++) if(first<0 && int(shadow_lights[i])==light) { first=i; count=int(shadow_cascades[i]); }
    if(first<0||receive<0.5) return 1.0;
    if(count<=1) return shadow_slot(first);
    float depth=-(cascade_view*vec4(world_position,1.0)).z;
    int last=first+count-1,slot=first;
    if(depth>cascade_ranges[last].y) return 1.0;
    for(int i=0;i<3;i++) if(slot<last&&depth>cascade_ranges[slot].y) slot++;
    float result=shadow_slot(slot);
    float width=(cascade_ranges[slot].y-cascade_ranges[slot].x)*cascade_ranges[slot].z;
    if(slot<last&&width>0.0) result=mix(result,shadow_slot(slot+1),smoothstep(cascade_ranges[slot].y-width,cascade_ranges[slot].y,depth));
    return result;
}
#else
float light_shadow(int light) { return 1.0; }
#endif
// how much of light i reaches this point, and the direction `l` toward it
float light_falloff(int i, out vec3 l) {
    vec4 params = light_texel(i,3);
    vec3 direction = light_texel(i,0).xyz;
    l = direction; float falloff = 1.0;
    if (params.x > 0.5) {
        // point and spot attenuation uses the authored decay exponent.
        vec3 d = light_texel(i,2).xyz - world_position; float distance = max(length(d),1e-4);
        l = d / distance; falloff = 1.0 / max(pow(distance,light_texel(i,0).w),0.01);
        if (params.y > 0.0) { float window = clamp(1.0 - pow(distance/params.y,4.0),0.0,1.0); falloff *= window*window; }
        if (params.x > 1.5) falloff *= smoothstep(params.z,params.w,dot(l,direction));
    }
    return falloff;
}
#ifdef STANDARD
uniform vec4 eye;   // the camera position (w 1), or for orthographic cameras the direction toward it (w 0)
uniform mat4 view;  // world to camera: Three.js measures geometry roughness on view-space normals
uniform vec2 pbr;   // metalness, roughness
uniform vec4 skin_diffusion;
uniform float mtoon;
uniform vec3 mtoon_shade;
uniform vec3 mtoon_shading; // shift, toony boundary and shift-map scale
uniform vec3 mtoon_rim_color, mtoon_rim_factors, mtoon_matcap_color; // mix, power and lift
uniform float mtoon_gi_equalization;
uniform float mtoon_outline, mtoon_outline_mix;
uniform vec3 mtoon_outline_color;
// maps: metalness in B and roughness in G, occlusion in R, emission; an absent map is white
uniform sampler2D metal_rough, occlusion, emissive_map, normal_map;
uniform vec4 maps;  // a normal map (x), its scale (y), occlusion strength (z), vertex tangents (w)
in vec3 world_tangent, world_bitangent;
const float PI = 3.141592653589793;
// the tangent frame from screen-space derivatives of position and uv, for meshes without tangents
mat3 tangent_frame(vec3 position, vec3 normal, vec2 uv) {
    vec3 q0 = dFdx(position), q1 = dFdy(position);
    vec2 st0 = dFdx(uv), st1 = dFdy(uv);
    vec3 q1perp = cross(q1, normal), q0perp = cross(normal, q0);
    vec3 T = q1perp*st0.x + q0perp*st1.x, B = q1perp*st0.y + q0perp*st1.y;
    float det = max(dot(T,T), dot(B,B));
    float scale = det == 0.0 ? 0.0 : inversesqrt(det);
    return mat3(T*scale, B*scale, normal);
}
#ifdef PHYSICAL
// trace into the spherical cap in its own UV frame. Only pigment moves beneath the wet surface.
vec2 iris_uv(vec2 uv) {
    vec2 a=uv-iris_centers.xy, b=uv-iris_centers.zw;
    vec2 p=(dot(a,a)<dot(b,b)?a:b)/cornea.x;
    // the imported atlas can have the opposite V origin to the authored normal map frame.
    vec3 normal=normalize(world_normal);
    mat3 chart=tangent_frame(world_position,normal,uv);
    float handedness=sign(dot(cross(chart[0],chart[1]),normal));
    float depth=cornea.y/cornea.x, r2=dot(p,p);
    if(r2>=depth*(2.0-depth) || !gl_FrontFacing) return uv;
    vec3 n=vec3(p,sqrt(max(0.0,1.0-r2)));
    vec3 u=normalize(vec3(n.z,0.0,-n.x));
    mat3 cap=mat3(u,cross(n,u),n);
    vec3 t=world_tangent-normal*dot(normal,world_tangent);
    if(handedness==0.0 || dot(t,t)<0.000001) return uv;
    t=normalize(t);
    vec3 bit=cross(normal,t)*handedness;
    vec3 v=eye.w>0.5?normalize(eye.xyz-world_position):normalize(eye.xyz);
    vec3 toward=cap*(v*mat3(t,bit,normal));
    float eta=1.0/cornea.z;
    vec3 ray=refract(-toward,n,eta);
    if(ray.z>=0.0) return uv;
    // the texture already includes the frontal magnification. Undo its radial scale at this height.
    float height=n.z+depth-1.0;
    float bend=sqrt(max(0.0,1.0-eta*eta*r2))-eta*n.z;
    float frontal=1.0-height*bend/(eta+n.z*bend);
    vec2 iris=(p-height*ray.xy/ray.z)/frontal;
    float weight=cornea.w*smoothstep(0.0,0.2,-ray.z);
    return uv+(iris-p)*(weight*cornea.x);
}
#endif
// both normal layers use the coordinates of their own map, including mirrored frames.
vec3 mapped_normal(sampler2D map,int slot,float scale,vec3 n,float face,bool authored) {
    mat3 tbn=authored?mat3(normalize(world_tangent),normalize(world_bitangent),n):tangent_frame(world_position,n,map_uv(slot));
    tbn[0]*=face;tbn[1]*=face;
    vec3 mapped=texture(map,map_uv(slot)).xyz*2.0-1.0;mapped.xy*=scale;
    return normalize(tbn*mapped);
}
// MToon 1.0 blends shade and base colors at the shifted light boundary.
vec3 mtoon_light(vec3 base,vec3 emission) {
    float face=gl_FrontFacing?1.0:-1.0;
    vec3 n=normalize(world_normal)*face;
    if(maps.x>0.5) n=mapped_normal(normal_map,UV_normal_map,maps.y,n,face,maps.w>0.5);
    // Two opposing world directions approximate the all-direction GI average required by MToon.
    vec3 up=vec3(0.0,1.0,0.0), down=-up;
    vec3 raw_gi=ambient+hemisphere_light(n);
    vec3 uniform_gi=ambient+0.5*(hemisphere_light(up)+hemisphere_light(down));
#ifdef ENVIRONMENT
    raw_gi+=textureCubeUV(environment,n,1.0).rgb*environment_intensity;
    uniform_gi+=0.5*(textureCubeUV(environment,up,1.0).rgb+textureCubeUV(environment,down,1.0).rgb)*environment_intensity;
#endif
    vec3 incident=mix(raw_gi,uniform_gi,mtoon_gi_equalization);
    vec3 result=base*incident;
    vec3 shade=mtoon_shade*vertex_color.rgb;
#if HAS_mtoon_shade_map
    shade*=texture(mtoon_shade_map,map_uv(UV_mtoon_shade_map)).rgb;
#endif
    float shift=mtoon_shading.x;
#if HAS_mtoon_shift_map
    shift+=texture(mtoon_shift_map,map_uv(UV_mtoon_shift_map)).r*mtoon_shading.z;
#endif
    float width=1.0-mtoon_shading.y;
    for(int i=0;i<int(light_count);i++) {
        vec3 l;float falloff=light_falloff(i,l);
        incident+=light_texel(i,1).xyz*falloff;
        float value=dot(n,l)+shift;
        float blend=(width<=0.0?step(0.0,value):clamp((value+width)/(2.0*width),0.0,1.0))*light_shadow(i);
        result+=mix(shade,base,blend)*light_texel(i,1).xyz*falloff;
    }
    // The parametric rim is view dependent and can mix with scene illumination.
    // three-vrm evaluates the rim in view space for both camera projections.
    vec3 v=normalize(-(view*vec4(world_position,1.0)).xyz);
    vec3 view_n=normalize(mat3(view)*n);
    float rim_base=clamp(1.0-dot(view_n,v)+mtoon_rim_factors.z,0.0,1.0);
    float fresnel=mtoon_rim_factors.y==0.0?1.0:pow(rim_base,mtoon_rim_factors.y);
    vec3 rim=mtoon_rim_color*fresnel;
#if HAS_mtoon_matcap_map
    // MatCap coordinates depend on the view-space normal, not mesh UVs.
    vec3 axis=vec3(v.z,0.0,-v.x);
    axis=length(axis)>0.0?normalize(axis):vec3(1.0,0.0,0.0);
    vec3 matcap_up=cross(v,axis);
    vec3 uv=vec3(0.5+0.5*vec2(dot(axis,view_n),-dot(matcap_up,view_n)),1.0);
    // Imported maps use flipped image coordinates; generated MatCap UVs must follow them too.
    uv.y=1.0-uv.y;
    vec2 matcap_uv=vec2(dot(uv_rows[UV_mtoon_matcap_map*2],uv),dot(uv_rows[UV_mtoon_matcap_map*2+1],uv));
    rim+=mtoon_matcap_color*texture(mtoon_matcap_map,matcap_uv).rgb;
#endif
#if HAS_mtoon_rim_map
    rim*=texture(mtoon_rim_map,map_uv(UV_mtoon_rim_map)).rgb;
#endif
    return result/PI+emission+rim*mix(vec3(1.0),incident/PI,mtoon_rim_factors.x);
}
float specular_occlusion(float dotNV,float occlusion,float roughness) {
    return clamp(pow(dotNV+occlusion,exp2(-16.0*roughness-1.0))-1.0+occlusion,0.0,1.0);
}
float D_GGX(float alpha, float dotNH) {
    float a2 = alpha*alpha; float denom = dotNH*dotNH*(a2-1.0)+1.0; return 0.3183098861837907*a2/(denom*denom);
}
float V_GGX_SmithCorrelated(float alpha, float dotNL, float dotNV) {
    float a2 = alpha*alpha;
    float gv = dotNL*sqrt(a2+(1.0-a2)*dotNV*dotNV); float gl = dotNV*sqrt(a2+(1.0-a2)*dotNL*dotNL);
    return 0.5/max(gv+gl,1e-6);
}
#ifdef FIBER_BRDF
uniform vec2 fiber;
// narrower slopes along each fiber than across it. The axial map stores
// cos(2 theta),sin(2 theta) so that mip filtering respects 180-degree symmetry.
vec3 fiber_axis(vec3 n, out float strength) {
    strength=fiber.x;
    vec3 axis;
    if(fiber.y>0.5) {
        vec2 flow=texture(occlusion,map_uv(UV_occlusion)).gb*2.0-1.0;
        float coherence=length(flow);
        strength*=clamp(coherence,0.0,1.0);
        float angle=coherence>1e-5?0.5*atan(flow.y,flow.x):0.0;
        axis=cos(angle)*world_tangent+sin(angle)*world_bitangent;
    } else {
        // follow the actual ribbon, even if the vertex normals are smoothed across a clump.
        vec2 st=map_uv(UV_image);
        axis=dFdx(world_position)*dFdy(st.x)-dFdy(world_position)*dFdx(st.x);
    }
    axis-=n*dot(axis,n);
    if(dot(axis,axis)<1e-24) {
        strength=0.0;
        axis=cross(n,abs(n.z)<0.9?vec3(0,0,1):vec3(1,0,0));
    }
    return normalize(axis);
}
// anisotropic GGX with height-correlated Smith visibility in the fiber frame.
float fiber_specular(mat3 frame, vec2 width, vec3 h, vec3 l, vec3 v, float nl, float nv) {
    vec3 half_axis=h*frame;
    vec3 slopes=vec3(half_axis.xy/width,half_axis.z);
    float d=max(dot(slopes,slopes),1.0);
    float distribution=1.0/(PI*width.x*width.y*d*d);
    float gv=nl*length(vec3(width*(v*frame).xy,nv));
    float gl=nv*length(vec3(width*(l*frame).xy,nl));
    return distribution*0.5/max(gv+gl,1e-6);
}
#endif
vec3 F_Schlick(vec3 f0, float dotVH) { float fresnel = exp2((-5.55473*dotVH-6.98316)*dotVH); return f0*(1.0-fresnel)+fresnel; }
// signed mean curvature from the deformed smooth surface, before the detail normal.
// the screen derivatives may not be orthogonal and scale differently near a silhouette.
float convex_curvature(vec3 n) {
    vec3 x=dFdx(world_position), y=dFdy(world_position), nx=dFdx(n), ny=dFdy(n);
    float e=dot(x,x), f=dot(x,y), g=dot(y,y);
    float det=e*g-f*f;
    if(det<=1e-6*e*g) return 0.0;
    return max(0.0,0.5*(g*dot(x,nx)+e*dot(y,ny)-f*(dot(x,ny)+dot(y,nx)))/det);
}
float skin_channel(float mu, float spread) {
    // BA hold the residual above and below the light terminator. Square spacing
    // in mu improves accuracy where the narrowest profile turns through zero.
    vec2 cell=vec2(sqrt(min(abs(mu),1.0)),min(spread/0.7,1.0))*15.0+0.5;
    vec2 uv=cell/vec2(textureSize(light_data,0));
    vec2 delta=textureLod(light_data,uv,0.0).ba;
    return max(0.0,max(0.0,mu)+(mu>=0.0?delta.x:delta.y));
}
#ifdef MORPH_RELIEF
uniform vec3 relief_axis, relief_tint;
uniform vec4 relief_weights_a, relief_weights_b;
vec3 relief_sample(vec2 uv, vec2 dx, vec2 dy) {
    // 128 is exactly flat. Ignore half a code after filtering.
    vec3 h = textureGrad(occlusion,uv,dx,dy).gba * 255.0 - 128.0;
    return sign(h)*max(abs(h)-0.5,vec3(0.0))/126.5;
}
void morph_relief(inout vec3 base, inout vec3 n, vec3 smooth_n) {
    float t = smoothstep(0.0,1.0,dot(relief_axis,vec3(texture_uv,1.0)));
    vec3 w = mix(relief_weights_b.xyz,relief_weights_a.xyz,t);
    vec2 uv = map_uv(UV_occlusion), dx = dFdx(uv), dy = dFdy(uv);
    vec3 x = dFdx(world_position), y = dFdy(world_position);
    // The two half-pixel samples use the same mip footprint on each side.
    // Never differentiate a filtered height across a UV cut or material edge.
    vec3 a = cross(y,smooth_n), b = cross(smooth_n,x);
    float det = dot(x,a);
    if (dot(w,w)==0.0 || abs(det)<1e-12) return;
    float h = dot(w,relief_sample(uv,dx,dy));
    float hx = dot(w,relief_sample(uv+0.5*dx,dx,dy)-relief_sample(uv-0.5*dx,dx,dy));
    float hy = dot(w,relief_sample(uv+0.5*dy,dx,dy)-relief_sample(uv-0.5*dy,dx,dy));
    vec3 slope = (hx*a+hy*b)*(relief_weights_a.w/det);
    if (dot(slope,slope)>0.0) n = normalize(n-slope/max(1.0,length(slope)/0.62));
    base *= 1.0 + relief_tint*clamp(h,-1.0,0.0);
}
#endif
vec3 standard_light(vec3 base,vec3 emission) {
    float face = gl_FrontFacing ? 1.0 : -1.0;
    vec3 n = normalize(world_normal) * face;
    vec3 smooth_n=n;
    vec3 spread=vec3(0.0);
    if(skin_diffusion.w>0.0) spread=skin_diffusion.rgb*convex_curvature(smooth_n);
#ifdef PHYSICAL
    vec3 coat_n=n;
#if HAS_coat_normal_map
    if(coat_normal_params.x>0.5) coat_n=mapped_normal(coat_normal_map,UV_coat_normal_map,coat_normal_params.y,coat_n,face,coat_normal_params.z>0.5);
#endif
#endif
    vec3 v = eye.w > 0.5 ? normalize(eye.xyz - world_position) : normalize(eye.xyz);
    // a surface that curves fast across a pixel gets a wider highlight, as in Three.js
    vec3 view_normal = normalize(mat3(view) * world_normal) * face;
    vec3 dxy = max(abs(dFdx(view_normal)), abs(dFdy(view_normal)));
    if(maps.x>0.5) n=mapped_normal(normal_map,UV_normal_map,maps.y,n,face,maps.w>0.5);
#ifdef MORPH_RELIEF
    morph_relief(base,n,smooth_n);
#endif
    n=outdoor_normal(n,world_position);
    float geometry_roughness=max(max(dxy.x,dxy.y),dxy.z);
    vec4 texel = texture(metal_rough, map_uv(UV_metal_rough));
    float metalness = pbr.x*texel.b;
    float roughness = min(max(pbr.y*texel.g,0.0525) + geometry_roughness, 1.0);
    float alpha = roughness*roughness;
#ifdef FIBER_BRDF
    float stretch;
    vec3 strand=fiber_axis(n,stretch);
    mat3 frame=mat3(strand,cross(n,strand),n);
    vec2 width=vec2(alpha,mix(alpha,1.0,stretch*stretch));
#endif
    // the dielectric reflectance (0.04) and the metal-blended one the specular lobe uses
    vec3 diffuse = base*(1.0-metalness);
#ifdef PHYSICAL
    vec3 dielectric=vec3(dielectric_reflectance);
#else
    vec3 dielectric=vec3(0.04);
#endif
    vec3 f0 = mix(dielectric,base,metalness);
    float dotNV = clamp(dot(n,v),0.0,1.0);
    vec2 fab = light_dfg(vec2(roughness,dotNV));
    // energy lost to single-scattering GGX comes back through multiple scattering
    vec3 compensation = 1.0 + f0*(1.0/(fab.x+fab.y) - 1.0);
    vec3 single = dielectric*fab.x + fab.y;
    float lost = 1.0 - (fab.x+fab.y);
    vec3 average = dielectric + (1.0-dielectric)*0.047619;
    vec3 multiple = single*average/(1.0-lost*average)*lost;
    // native intensities carry the physical convention's π (SP1): π·I lights the Lambert term diffuse/π
    vec3 diffuse_irradiance=ambient+hemisphere_light(n);
    vec3 indirect_diffuse=diffuse_irradiance*diffuse*(1.0-single-multiple),indirect_specular=vec3(0.0);
#ifdef PHYSICAL
    float coat=layer_params.x,coat_roughness=layer_params.y;
#if HAS_coat_map
    coat*=texture(coat_map,map_uv(UV_coat_map)).r;
#endif
#if HAS_coat_roughness_map
    coat_roughness*=texture(coat_roughness_map,map_uv(UV_coat_roughness_map)).g;
#endif
    coat_roughness=min(max(coat_roughness,0.0525)+geometry_roughness,1.0);
    float coat_alpha=coat_roughness*coat_roughness,coat_dotNV=clamp(dot(coat_n,v),0.0,1.0);
    vec3 sheen=layer_params.z*sheen_color;float sheen_roughness=layer_params.w;
#if HAS_sheen_color_map
    sheen*=texture(sheen_color_map,map_uv(UV_sheen_color_map)).rgb;
#endif
#if HAS_sheen_roughness_map
    sheen_roughness*=texture(sheen_roughness_map,map_uv(UV_sheen_roughness_map)).a;
#endif
    sheen_roughness=clamp(sheen_roughness,0.07,1.0);
    float sheen_max=max(max(sheen.r,sheen.g),sheen.b),sheen_nv=sheen_albedo(dotNV,sheen_roughness);
    float indirect_weight=1.0-sheen_max*sheen_nv;
    vec3 coat_direct=vec3(0.0),coat_indirect=vec3(0.0),sheen_direct=vec3(0.0);
#endif
#ifdef ENVIRONMENT
    // environment light: the roughest level as irradiance, and the level of this roughness along
    // the reflection, weighted by the dielectric and metallic split-sum terms
    vec3 irradiance = textureCubeUV(environment, n, 1.0).rgb*environment_intensity;
    vec3 reflected = normalize(mix(reflect(-v,n), n, pow(roughness,4.0)));
#ifdef FIBER_BRDF
    // approximate the broad transverse lobe in the prefiltered environment
    // by bending the normal toward the view projected across the strand.
    vec3 across=v-strand*dot(v,strand);
    if(dot(across,across)>1e-8 && dotNV>0.0) {
        float bend=1.0-pow(1.0-stretch*(1.0-roughness),4.0);
        vec3 bent=normalize(mix(n,normalize(across),bend));
        reflected=normalize(mix(reflect(-v,bent),n,pow(roughness,4.0)));
    }
#endif
    vec3 radiance = textureCubeUV(environment, reflected, roughness).rgb*environment_intensity;
    vec3 single_metal = base*fab.x + fab.y, average_metal = base + (1.0-base)*0.047619;
    vec3 multiple_metal = single_metal*average_metal/(1.0-lost*average_metal)*lost;
    indirect_specular = radiance*mix(single,single_metal,metalness) + mix(multiple,multiple_metal,metalness)*irradiance;
    indirect_diffuse += diffuse*(1.0-single-multiple)*irradiance;
    diffuse_irradiance+=irradiance;
#ifdef PHYSICAL
    vec3 coat_reflected=normalize(mix(reflect(-v,coat_n),coat_n,pow(coat_roughness,4.0)));
    vec3 coat_radiance=textureCubeUV(environment,coat_reflected,coat_roughness).rgb*environment_intensity;
    vec2 coat_dfg=light_dfg(vec2(coat_roughness,coat_dotNV));
    coat_indirect=coat_radiance*(0.04*coat_dfg.x+coat_dfg.y);
#endif
#endif
    // occlusion darkens indirect light only, specular by Lagarde's approximation; direct light keeps its own visibility
    float occluded = (texture(occlusion, map_uv(UV_occlusion)).r - 1.0)*maps.z + 1.0;
#ifdef PHYSICAL
    indirect_diffuse*=indirect_weight;indirect_specular*=indirect_weight;
    vec3 sheen_indirect=diffuse_irradiance*sheen*sheen_nv*occluded;
    coat_indirect*=specular_occlusion(coat_dotNV,occluded,coat_roughness);
#endif
#ifdef TRANSMISSION
    vec3 outgoing_diffuse=indirect_diffuse*occluded;
#endif
    vec3 color=indirect_diffuse*occluded+indirect_specular*specular_occlusion(dotNV,occluded,roughness);
    for (int i=0; i<int(light_count); i++) {
        vec3 l; float falloff = light_falloff(i,l);
        vec3 h = normalize(l+v);
        float dotNL = clamp(dot(n,l),0.0,1.0), dotNH = clamp(dot(n,h),0.0,1.0), dotVH = clamp(dot(v,h),0.0,1.0);
        float visibility=light_shadow(i);
        vec3 irradiance=light_texel(i,1).xyz*falloff*dotNL*visibility;
        float diffuse_weight=1.0;
#ifdef PHYSICAL
        float coat_dotNL=clamp(dot(coat_n,l),0.0,1.0),coat_dotNH=clamp(dot(coat_n,h),0.0,1.0);
        coat_direct+=light_texel(i,1).xyz*falloff*coat_dotNL*visibility*PI*F_Schlick(vec3(0.04),dotVH)*
            V_GGX_SmithCorrelated(coat_alpha,coat_dotNL,coat_dotNV)*D_GGX(coat_alpha,coat_dotNH);
        sheen_direct+=irradiance*PI*sheen*sheen_brdf(sheen_roughness,dotNH,dotNV,dotNL);
        diffuse_weight=1.0-sheen_max*max(sheen_nv,sheen_albedo(dotNL,sheen_roughness));
        irradiance*=diffuse_weight;
#endif
#ifdef FIBER_BRDF
        vec3 specular=PI*F_Schlick(f0,dotVH)*fiber_specular(frame,width,h,l,v,dotNL,dotNV)*compensation;
#else
        vec3 specular = PI*F_Schlick(f0,dotVH)*(V_GGX_SmithCorrelated(alpha,dotNL,dotNV)*D_GGX(alpha,dotNH))*compensation;
#endif
        vec3 direct_diffuse=diffuse*(1.0-F_Schlick(dielectric,dotVH));
        color += irradiance*(direct_diffuse + specular);
        if(skin_diffusion.w>0.0) {
            float mu=dot(smooth_n,l);
            vec3 scattered=vec3(skin_channel(mu,spread.r),skin_channel(mu,spread.g),skin_channel(mu,spread.b));
            vec3 change=skin_diffusion.w*light_texel(i,1).xyz*falloff*visibility*diffuse_weight*
                        (scattered-vec3(dotNL))*direct_diffuse;
            color+=change;
#ifdef TRANSMISSION
            outgoing_diffuse+=change;
#endif
        }
        if(foliage_params.x>0.0) color+=base*foliage_color*foliage_params.x*exp(-foliage_params.y)*
            light_texel(i,1).xyz*falloff*max(-dot(n,l),0.0)*visibility;
#ifdef TRANSMISSION
        outgoing_diffuse+=irradiance*direct_diffuse;
#endif
    }
#ifdef TRANSMISSION
    float transmitted=transmission_params.x,thickness=transmission_params.z;
#if HAS_transmission_map
    transmitted*=texture(transmission_map,map_uv(UV_transmission_map)).r;
#endif
#if HAS_thickness_map
    thickness*=texture(thickness_map,map_uv(UV_thickness_map)).g;
#endif
    if(transmitted>0.0) {
        vec3 direction=refract(-v,n,1.0/transmission_params.y);
        vec3 ray=direction*thickness*transmission_scale;
        vec4 clip=transmission_projection*vec4(world_position+ray,1.0);
        vec2 screen_uv=clip.w>0.0?clip.xy/clip.w*0.5+0.5:vec2(-1.0);
        vec3 fallback=transmission_background;
#ifdef ENVIRONMENT
        fallback=textureCubeUV(environment,direction,roughness).rgb*environment_intensity;
#endif
        vec3 radiance=transmitted_radiance(screen_uv,fallback,roughness);
        if(thickness>0.0&&transmission_params.w>0.0) radiance*=pow(attenuation_color,vec3(length(ray)/transmission_params.w));
        vec3 through=radiance*diffuse*(1.0-single)*indirect_weight;
        color+=transmitted*(through-outgoing_diffuse);
    }
#endif
    color+=emission;
#ifdef PHYSICAL
    color+=sheen_direct+sheen_indirect;
    color=color*(1.0-coat*F_Schlick(vec3(0.04),coat_dotNV))+(coat_direct+coat_indirect)*coat;
    // add the view-facing rim in linear light before fog and HDR effects.
    color+=fresnel_rim*pow(max(1.0-abs(dot(n,v)),0.0),3.0);
#endif
    return color;
}
#endif

void main() {
    // preserve primitive coverage through the provider's multisample color merge.
    gl_SampleMask[0] = gl_SampleMaskIn[0];
#if DRAWABLE_KIND > 0 && DRAWABLE_KIND == POINT_KIND
    vec2 point=point_coord-0.5;if(dot(point,point)>0.25) discard;
#endif
    vec4 base = material * vertex_color;
    if (textured > 0.5) {
        vec2 uv=map_uv(UV_image);
        vec4 texel=texture(image,uv);
#ifdef PHYSICAL
        if(cornea.w>0.0) texel.rgb=texture(image,iris_uv(uv)).rgb;
#endif
        base*=texel;
    }
#ifdef MASK
    if (base.a < alpha_cutoff) discard;
#endif
    if (opaque > 0.5) base.a = 1.0;
#ifdef STANDARD
    vec3 emission=emissive*texture(emissive_map,map_uv(UV_emissive_map)).rgb;
    vec3 color = mtoon>0.5?mtoon_light(base.rgb,emission):standard_light(base.rgb,emission);
    if (mtoon_outline > 0.5) color = mtoon_outline_color * mix(vec3(1.0), color, mtoon_outline_mix);
#else
    vec3 irradiance = vec3(1.0);
    if (lambert > 0.5) {
        vec3 n = normalize(world_normal) * (gl_FrontFacing ? 1.0 : -1.0);
        irradiance = ambient + hemisphere_light(n);
#ifdef ENVIRONMENT
        irradiance += textureCubeUV(environment, n, 1.0).rgb*environment_intensity;
#endif
        for (int i=0; i<int(light_count); i++) {
            vec3 l; float falloff = light_falloff(i,l);
            irradiance += light_texel(i,1).xyz * falloff * max(dot(n,l),0.0) * light_shadow(i);
        }
    }
    vec3 color = base.rgb * irradiance + emissive;
#endif
#if TONE_MAPPING > 0
    color = tone_map(outdoor_fog(color,world_position));
#else
    color = outdoor_fog(color,world_position);
#endif
    // sRGB compositing must encode straight color before premultiplication.
    if (display_blend > 0.5) color = encode_srgb(color);
    fragment = vec4(color * base.a, base.a);
}
)GLSL";

// tone mapping follows composition in HDR; the background remains an unlit display color.
static const char* scene3d_tone_body = R"GLSL(
vec3 encode_srgb(vec3 value) {
    return mix(1.055 * pow(max(value, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055,
               12.92 * value, lessThanEqual(value, vec3(0.0031308)));
}
#if TONE_MAPPING > 0
uniform float exposure;
#endif
#if TONE_MAPPING == 1
// Khronos PBR Neutral
vec3 tone_map(vec3 color) {
    const float StartCompression = 0.8 - 0.04; const float Desaturation = 0.15;
    color *= exposure;
    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08 ? x - 6.25*x*x : 0.04;
    color -= offset;
    float peak = max(color.r, max(color.g, color.b));
    if (peak < StartCompression) return color;
    float d = 1. - StartCompression;
    float newPeak = 1. - d*d/(peak + d - StartCompression);
    color *= newPeak/peak;
    float g = 1. - 1./(Desaturation*(peak - newPeak) + 1.);
    return mix(color, vec3(newPeak), g);
}
#elif TONE_MAPPING == 2
// the ACES filmic fit (Stephen Hill), as Three.js scales it
vec3 RRTAndODTFit(vec3 v) { vec3 a = v*(v+0.0245786)-0.000090537; vec3 b = v*(0.983729*v+0.4329510)+0.238081; return a/b; }
vec3 tone_map(vec3 color) {
    const mat3 ACESInputMat = mat3(vec3(0.59719, 0.07600, 0.02840), vec3(0.35458, 0.90834, 0.13383), vec3(0.04823, 0.01566, 0.83777));
    const mat3 ACESOutputMat = mat3(vec3(1.60475, -0.10208, -0.00327), vec3(-0.53108, 1.10813, -0.07276), vec3(-0.07367, -0.00605, 1.07602));
    color *= exposure/0.6;
    color = ACESOutputMat*RRTAndODTFit(ACESInputMat*color);
    return clamp(color, 0.0, 1.0);
}
#endif
)GLSL";
static const char* scene3d_output_fragment = R"GLSL(
// texelFetch's last argument is a sample of a multisampled scene and the level (0) of a one-sample one
uniform SCENE_SAMPLES color_input;
uniform vec4 background;
#if POSTPROCESSING
uniform sampler2D resolved_input, processed_input;
#endif
out vec4 fragment;
vec4 shade_sample(ivec2 pixel, vec4 scene) {
    vec3 color = scene.a > 0.0 ? scene.rgb / scene.a : vec3(0.0);
    vec3 addition=vec3(0.0);
#if POSTPROCESSING
    // carry the resolved image change back to each original coverage sample: a brightening change adds to
    // every sample, a darkening one scales each. Both keep the pixel's mean; an added darkening clamped at
    // zero left a bright edge sample most of the light the effects removed (fireflies under water).
    vec3 processed=texelFetch(processed_input,pixel,0).rgb,resolved=texelFetch(resolved_input,pixel,0).rgb;
    vec3 delta=processed-resolved;
    color=mix(color*max(processed,vec3(0.0))/max(resolved,vec3(1e-20)),color+delta,greaterThanEqual(delta,vec3(0.0)));
    addition=max(delta,vec3(0.0));
#endif
#if TONE_MAPPING > 0
    color = tone_map(color);
#if POSTPROCESSING
    addition=tone_map(addition);
#endif
#endif
    return vec4(color * scene.a + (background.rgb+addition) * background.a * (1.0-scene.a),
        scene.a + background.a * (1.0-scene.a));
}
#if RESOLVE_SAMPLES
vec4 display_sample(vec4 color) {
    color = clamp(color, 0.0, 1.0);
    vec3 encoded = encode_srgb(color.rgb);
    // the multisampled display buffer quantizes every sample before averaging the stored bytes.
    return roundEven(vec4(encoded, color.a) * 255.0);
}
#endif
void main() {
    ivec2 pixel=ivec2(gl_FragCoord.xy);
#if RESOLVE_SAMPLES
    vec4 first_sample = texelFetch(color_input, pixel, 0);
    vec4 first_color = display_sample(shade_sample(pixel, first_sample));
    vec4 total = first_color;
    for (int sample_id = 1; sample_id < RESOLVE_SAMPLES; ++sample_id) {
        vec4 sample_color = texelFetch(color_input, pixel, sample_id);
        total += all(equal(sample_color, first_sample)) ? first_color : display_sample(shade_sample(pixel, sample_color));
    }
    fragment = total / (float(RESOLVE_SAMPLES) * 255.0);
#else
    fragment = shade_sample(pixel, texelFetch(color_input, pixel, gl_SampleID));
#endif
}
)GLSL";

// An image environment unwraps into the atlas's top level by the same quads, each texel reading the
// equirectangular image along its direction (Three.js r186 EquirectangularToCubeUV).
static const char* scene3d_unwrap_fragment = R"GLSL(#version 330 core
in vec3 output_direction;
uniform sampler2D source;
out vec4 fragment;
void main() {
    vec3 d = normalize(output_direction);
    vec2 uv = vec2(atan(d.z, d.x)*0.15915494309189535 + 0.5, asin(clamp(d.y, -1.0, 1.0))*0.3183098861837907 + 0.5);
    fragment = vec4(texture(source, uv).rgb, 1.0);
}
)GLSL";
// The environment filter draws one atlas level's six faces as quads whose corners carry the
// direction each texel looks along (Three.js r186 _createPlanes), and GGX-filters the level
// above into it (_getGGXShader); roughness 0 copies.
static const char* scene3d_filter_vertex = R"GLSL(#version 330 core
layout(location=0) in vec3 position;
layout(location=1) in vec3 direction;
out vec3 output_direction;
void main() { output_direction = direction; gl_Position = vec4(position, 1.0); }
)GLSL";
static const char* scene3d_filter_fragment = R"GLSL(
in vec3 output_direction;
uniform sampler2D source;
uniform float roughness, mip_int;
out vec4 fragment;
const float PI = 3.14159265359;
float radical_inverse(uint bits) {
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;
}
// GGX visible-normal sampling (Heitz 2018) about V = +z
vec3 sample_ggx_vndf(vec2 Xi, vec3 V, float roughness) {
    float alpha = roughness * roughness;
    vec3 T1 = vec3(1.0, 0.0, 0.0), T2 = cross(V, T1);
    float r = sqrt(Xi.x), phi = 2.0 * PI * Xi.y;
    float t1 = r * cos(phi), t2 = r * sin(phi), s = 0.5 * (1.0 + V.z);
    t2 = (1.0 - s) * sqrt(1.0 - t1 * t1) + s * t2;
    vec3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * V;
    return normalize(vec3(alpha * Nh.x, alpha * Nh.y, max(0.0, Nh.z)));
}
void main() {
    vec3 N = normalize(output_direction), V = N;
    if (roughness < 0.001) { fragment = vec4(bilinearCubeUV(source, N, mip_int), 1.0); return; }
    vec3 up = abs(N.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    vec3 tangent = normalize(cross(up, N)), bitangent = cross(N, tangent);
    vec3 total = vec3(0.0); float weight = 0.0;
    for (uint i = 0u; i < 256u; i++) {
        vec3 h = sample_ggx_vndf(vec2(float(i) / 256.0, radical_inverse(i)), vec3(0.0, 0.0, 1.0), roughness);
        vec3 H = normalize(tangent * h.x + bitangent * h.y + N * h.z);
        vec3 L = normalize(2.0 * dot(V, H) * H - V);
        float NdotL = max(dot(N, L), 0.0);
        if (NdotL > 0.0) { total += bilinearCubeUV(source, L, mip_int) * NdotL; weight += NdotL; }
    }
    fragment = vec4(weight > 0.0 ? total / weight : total, 1.0);
}
)GLSL";

// The split-sum DFG table of GGX specular, laid out as Three.js r186 tabulates it:
// 16 x 16 texels over roughness (x) and n·v (y), each the integral at its texel
// centre over 4096 Hammersley samples; scale in R, bias in G. Standard materials
// read it for their multiple-scattering energy terms (and environment light, later).
static const unsigned SCENE_DFG_SIZE = 16;
// average clamped incidence over Gaussian-weighted rings on a convex sphere.
// spread is sigma / radius. Integrate azimuth exactly and normalize by surface area.
// the back-facing response follows from max(x,0) - max(-x,0) = x.
static void scene3d_diffuse_ring(double mu, double spread, float* residual) {
    if (spread == 0) {
        residual[0] = residual[1] = 0;
        return;
    }
    double total = 0, positive = 0, negative = 0;
    constexpr unsigned rings = 96;
    for (unsigned i = 0; i < rings; i++) {
        double r = (i + .5) * (5.0 / rings), theta = spread * r;
        if (theta >= M_PI) break;
        double sine = sin(theta), a = mu * cos(theta), b = sqrt(1.0 - mu * mu) * sine;
        double weight = exp(-.5 * r * r) * sine;
        double average = a >= b ? a : a <= -b ? 0 : (a * acos(-a / b) + sqrt(b * b - a * a)) / M_PI;
        positive += weight * average;
        negative += weight * (average - a);
        total += weight;
    }
    residual[0] = (float)(positive / total - mu);
    residual[1] = (float)(negative / total);
}

static void scene3d_fill_dfg_table(float* table) {
    constexpr unsigned samples = 4096;
    struct Direction { double azimuth, radical; } directions[samples];
    // Hammersley directions are identical for every texel. Sample the
    // half-vectors once per roughness before integrating the viewing angles.
    for (unsigned i = 0; i < samples; i++) {
        uint32_t bits = i;
        bits = (bits << 16) | (bits >> 16);
        bits = ((bits & 0x55555555u) << 1) | ((bits & 0xaaaaaaaau) >> 1);
        bits = ((bits & 0x33333333u) << 2) | ((bits & 0xccccccccu) >> 2);
        bits = ((bits & 0x0f0f0f0fu) << 4) | ((bits & 0xf0f0f0f0u) >> 4);
        bits = ((bits & 0x00ff00ffu) << 8) | ((bits & 0xff00ff00u) >> 8);
        directions[i] = {cos(2 * M_PI * i / samples), bits * 2.3283064365386963e-10};
    }
    struct HalfVector { double x, z; } half_vectors[samples];
    for (unsigned col = 0; col < SCENE_DFG_SIZE; col++) {
        double rough = (col + .5) / SCENE_DFG_SIZE, alpha = rough * rough, a2 = alpha * alpha;
        for (unsigned i = 0; i < samples; i++) {
            double v = directions[i].radical;
            double z = sqrt((1 - v) / (1 + (a2 - 1) * v)), sin_theta = sqrt(fmax(0, 1 - z * z));
            half_vectors[i] = {sin_theta * directions[i].azimuth, z};
        }
        for (unsigned row = 0; row < SCENE_DFG_SIZE; row++) {
            double nov = (row + .5) / SCENE_DFG_SIZE;
            double vx = sqrt(1 - nov * nov), scale = 0, bias = 0;
            for (const auto& h : half_vectors) {
                double voh = h.x * vx + h.z * nov, lz = 2 * voh * h.z - nov;
                if (lz <= 0)
                    continue;
                double nol = fmin(lz, 1), visibility = 0.5 / (nol * sqrt(nov * nov * (1 - a2) + a2) +
                                                              nov * sqrt(nol * nol * (1 - a2) + a2));
                double weight = visibility * nol * 4 * fmax(voh, 0) / h.z, fresnel = pow(1 - fmin(fmax(voh, 0), 1), 5);
                scale += (1 - fresnel) * weight;
                bias += fresnel * weight;
            }
            float* texel = table + (row * SCENE_DFG_SIZE + col) * 4;
            texel[0] = (float)(scale / samples);
            texel[1] = (float)(bias / samples);
            // keep the GGX channels and the sampler layout unchanged.
            double u = (double)col / (SCENE_DFG_SIZE - 1);
            scene3d_diffuse_ring(u * u, .7 * row / (SCENE_DFG_SIZE - 1), texel + 2);
        }
    }
}

const float* scene3d_dfg_table() {
    struct Table {
        float values[SCENE_DFG_SIZE * SCENE_DFG_SIZE * 4];
        Table() { scene3d_fill_dfg_table(values); }
    };
    static const Table table;
    return table.values;
}
// `shadows`: 0 without shadow maps, else 1 plus a bit per point-light (cube) slot
static unsigned scene3d_variant(bool standard, unsigned tone, bool mask, bool environment, unsigned shadows,
                                bool physical = false) {
    return tone + SCENE_TONE_CURVES *
                      ((standard ? 1 : 0) + (mask ? 2 : 0) + (environment ? 4 : 0) + (physical ? 8 : 0) + shadows * 16);
}
static NativeGlResource scene3d_program(Scene3dEntry* entry, unsigned variant, unsigned mapped = 0,
                                        Scene3dProgramState** state = nullptr) {
    unsigned key = variant + mapped * SCENE_PROGRAM_VARIANTS;
    if (!mapped) {
        if (state)
            *state = &entry->program_state[variant];
        if (entry->programs[variant].id)
            return entry->programs[variant];
    } else
        for (size_t i = 0; i < entry->mapped_count; i++)
            if (entry->mapped_programs[i].key == key) {
                if (state)
                    *state = &entry->mapped_programs[i].state;
                return entry->mapped_programs[i].program;
            }
    char header[512], shadows[64] = "";
    unsigned model = variant / SCENE_TONE_CURVES, layout = model / 16, kind = (mapped >> SCENE_DRAWABLE_SHIFT) & 7u;
    if (layout)
        snprintf(shadows, sizeof(shadows), "#define SHADOWS\n#define SHADOW_CUBES %u\n", layout - 1);
    snprintf(header, sizeof(header), "#version 400 core\n%s%s%s%s%s%s#define TONE_MAPPING %u\n",
             model & 1 ? "#define STANDARD\n" : "", model & 2 ? "#define MASK\n" : "",
             model & 4 ? "#define ENVIRONMENT\n" : "", model & 8 ? "#define PHYSICAL\n" : "",
             mapped & SCENE_TRANSMISSION_FEATURE ? "#define TRANSMISSION\n" : "", shadows, variant % SCENE_TONE_CURVES);
    StrBuf* vertex = strbuf_new();
    strbuf_append_str(vertex, header);
    unsigned particle_mode = mapped & SCENE_PARTICLE_TRAIL_FEATURE ? 3 :
                             mapped & SCENE_GPU_PARTICLE_FEATURE ? 1 : mapped & SCENE_CPU_PARTICLE_FEATURE ? 2 : 0;
    scene3d_append_particle_defines(vertex, particle_mode);
    scene3d_append_vertex_source(vertex, kind, mapped);
    StrBuf* source = strbuf_new();
    strbuf_append_str(source, header);
    scene3d_append_particle_defines(source, particle_mode);
    if (model & 4)
        strbuf_append_str(source, scene3d_cube_uv);
    strbuf_append_str(source, scene3d_tone_body);
    scene3d_append_uv_source(source, mapped);
    strbuf_append_str(source, scene3d_physical_fragment);
    strbuf_append_str(source, scene3d_outdoor_fragment);
    strbuf_append_str(source, scene3d_fragment_body);
    NativeGlResource program = native_gl_program(entry->graphics, vertex->str, source->str);
    strbuf_free(source);
    strbuf_free(vertex);
    if (!program.id) {
        scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        return {};
    }
    // only actually used map combinations consume cache storage and device samplers.
    if (!mapped)
        entry->programs[variant] = program;
    else {
        if (!lam::mem_grow_array(&entry->mapped_programs, &entry->mapped_capacity, entry->mapped_count + 1, (size_t)8,
                                 MEM_CAT_RENDER)) {
            native_gl_release(entry->graphics, program);
            scene3d_fail(entry, "material program cache allocation failed");
            return {};
        }
        auto* cached = &entry->mapped_programs[entry->mapped_count++];
        *cached = {key, program, {}};
        if (state)
            *state = &cached->state;
    }
    entry->stats.material_links++;
    return program;
}

static bool scene3d_read_appearance(Scene3dEntry* entry, DomElement* root) {
    auto* p = &entry->projection;
    if (!scene3d_number(root, "exposure", 1, &p->exposure) || p->exposure <= 0)
        return scene3d_fail(entry, "invalid exposure");
    if (!scene3d_number(root, "environment-intensity", 1, &p->environment_intensity) || p->environment_intensity < 0)
        return scene3d_fail(entry, "invalid environment intensity");
    if (!scene3d_color(root, "background", "transparent", p->background))
        return scene3d_fail(entry, "invalid scene background");
    for (unsigned i = 0; i < p->effect_count; i++)
        if (p->effects[i].kind == SCENE_EFFECT_BLOOM && p->background[3] != 1)
            return scene3d_fail(entry, "bloom currently requires an opaque viewport background");
    if (p->fog.source.address) {
        DomNode* fog = dom_node_ref_validate(root->doc, p->fog.source);
        return fog && fog->is_element() && scene3d_read_fog(entry, fog->as_element());
    }
    return true;
}

static void scene3d_plan_thumbnail(Scene3dBuild* build, float aspect, float width, float height);

static bool scene3d_index_definitions(Scene3dBuild* build) {
    build->definitions = (Scene3dDefinition*)mem_calloc(SCENE3D_NODE_LIMIT, sizeof(Scene3dDefinition), MEM_CAT_RENDER);
    return build->definitions && build->by_id.init(64) && build->by_node.init(64) &&
           scene3d_collect_definitions(build, build->root, 0);
}

struct Scene3dResourceIndex {
    TypedHashMap<Scene3dSourceIndex, Scene3dSourceIndex> members = {};

    ~Scene3dResourceIndex() { members.destroy(); }

    bool init(const Scene3dBranch& branch) {
        if (!members.init(branch.resource_count))
            return false;
        for (int i = 1; i < branch.resource_count; i++)
            members.set({branch.resources[i].source, i});
        return !members.oom();
    }
};

static bool scene3d_read_fingerprint(DomNode* node, Scene3dSourceFingerprint* out,
                                     Scene3dSourceAttributeHash& values, bool shallow, unsigned depth = 1) {
    *out = {};
    out->source = dom_node_ref(node);
    out->generation = node->is_element() ? node->as_element()->layer_generation : 0;
    out->key = 5381;
    return scene3d_hash_source(node, &out->key, &out->nodes, depth, true, &out->keys, values, shallow);
}

static void scene3d_append_fingerprint(Scene3dSourceFingerprint& aggregate, const Scene3dSourceFingerprint& part) {
    if (!part.nodes)
        return; // navigation and audio have their own source owners
    aggregate.key = hash_djb2_add_extend(aggregate.key, &part.key, sizeof(part.key));
    aggregate.keys.appearance = hash_djb2_add_extend(aggregate.keys.appearance, &part.keys.appearance,
                                                     sizeof(part.keys.appearance));
    aggregate.keys.transforms = hash_djb2_add_extend(aggregate.keys.transforms, &part.keys.transforms,
                                                     sizeof(part.keys.transforms));
    aggregate.nodes += part.nodes;
}

static DomElement* scene3d_leaf_material_texture(DomNode* node) {
    auto* material = node ? node->as_element() : nullptr;
    if (!material || !scene3d_tag(material, "material"))
        return nullptr;
    auto* child = material->first_child.get();
    auto* texture = child ? child->as_element() : nullptr;
    return texture && !child->next_sibling && !texture->first_child && scene3d_tag(texture, "texture") ? texture : nullptr;
}

static uint64_t scene3d_resource_digest(const Scene3dSourceFingerprint& source) {
    const uint64_t keys[] = {source.keys.appearance, source.keys.transforms};
    return hash_djb2_add_extend(source.key, keys, sizeof(keys));
}

static bool scene3d_read_resource_fingerprint(DomNode* node, Scene3dSourceFingerprint* out,
                                              Scene3dSourceAttributeHash& values) {
    auto* child = scene3d_leaf_material_texture(node);
    if (!child || !scene3d_text(child, "id"))
        return scene3d_read_fingerprint(node, out, values, false, 2);

    // separate the two digests so a texture-only edit can keep the material record.
    Scene3dSourceFingerprint texture;
    if (!scene3d_read_fingerprint(node, out, values, true, 2) ||
        !scene3d_read_fingerprint(child, &texture, values, true, 3))
        return false;
    out->local_key = scene3d_resource_digest(*out);
    out->child_key = scene3d_resource_digest(texture);
    scene3d_append_fingerprint(*out, texture);
    return true;
}

// the ordered root/branch digests are the render source key. Other Scene3D
// services still use their own source readers and validation.
struct Scene3dSourceScan {
    struct Child {
        Scene3dSourceFingerprint fingerprint;
        int previous;
        int resource_start, resource_count;
        bool prepared;
    };
    Scene3dSourceFingerprint root = {};
    Child* children = nullptr;
    int count = 0, capacity = 0;
    Scene3dSourceFingerprint* resources = nullptr;
    int resource_count = 0, resource_capacity = 0;
    Scene3dSourceFingerprint aggregate = {{}, 5381, {}, 0, 0};
    uint32_t epoch = DOM_MUTATION_EPOCH_UNSTAMPED;
    bool trust_layers = false;
    Scene3dSourceMap index = {};

    ~Scene3dSourceScan() {
        index.destroy();
        mem_free(children);
        mem_free(resources);
    }

    bool add_resource(Child& branch, const Scene3dSourceFingerprint& part) {
        if (!lam::mem_grow_array(&resources, &resource_capacity, resource_count + 1, 16, MEM_CAT_RENDER))
            return false;
        resources[resource_count++] = part;
        branch.resource_count++;
        scene3d_append_fingerprint(branch.fingerprint, part);
        return branch.fingerprint.nodes <= SCENE3D_NODE_LIMIT;
    }

    bool read_resources(Scene3dEntry* entry, DomNode* node, Child& branch, const Scene3dBranch* cached,
                        Scene3dSourceAttributeHash& values) {
        branch.resource_start = resource_count;
        branch.fingerprint = {dom_node_ref(node), 5381, {}, 0, node->as_element()->layer_generation};
        Scene3dSourceFingerprint part;
        if (!scene3d_read_fingerprint(node, &part, values, true) || !add_resource(branch, part))
            return false;
        entry->stats.source_nodes_hashed += part.nodes;
        Scene3dResourceIndex index;
        for (auto* child = node->as_element()->first_child.get(); child; child = child->next_sibling) {
            const auto identity = dom_node_ref(child);
            const auto* previous = cached && branch.resource_count < cached->resource_count
                ? &cached->resources[branch.resource_count] : nullptr;
            if (cached && (!previous || dom_node_ref_identity_compare(previous->source, identity))) {
                if (!index.members.initialized() && !index.init(*cached))
                    return false;
                const auto* match = index.members.get({identity, 0});
                previous = match ? &cached->resources[match->index] : nullptr;
            }
            // untracked edits require a full digest but can still reuse identity-matched assets.
            if (trust_layers && previous && child->is_element() &&
                child->as_element()->layer_generation == previous->generation) {
                part = *previous;
            } else {
                if (!scene3d_read_resource_fingerprint(child, &part, values))
                    return false;
                entry->stats.source_nodes_hashed += part.nodes;
                part.asset = previous ? previous->asset : nullptr;
                part.child_texture = previous ? previous->child_texture : nullptr;
            }
            if (!add_resource(branch, part))
                return false;
        }
        return true;
    }

    bool retain_cached_resources(const Scene3dProjection& projection) {
        // full compilation discards the old projection before copying the source records.
        for (int i = 0; i < count; i++) {
            auto& child = children[i];
            if (child.resource_count || child.previous < 0)
                continue;
            const auto& previous = projection.branches[child.previous];
            if (!previous.resource_count)
                continue;
            if (!lam::mem_grow_array(&resources, &resource_capacity, resource_count + previous.resource_count, 16,
                                     MEM_CAT_RENDER))
                return false;
            child.resource_start = resource_count;
            child.resource_count = previous.resource_count;
            memcpy(resources + resource_count, previous.resources, child.resource_count * sizeof(*resources));
            resource_count += child.resource_count;
        }
        return true;
    }

    const Child* prepared_child(DomNodeRef source) const {
        const auto* item = index.get({source, 0});
        if (!item || !children[item->index].prepared)
            return nullptr;
        return &children[item->index];
    }

    bool copy_resources(Child& child, const Scene3dSourceScan& prepared, const Child& candidate) {
        if (!candidate.resource_count)
            return true;
        if (!lam::mem_grow_array(&resources, &resource_capacity, resource_count + candidate.resource_count,
                                 16, MEM_CAT_RENDER))
            return false;
        child.resource_start = resource_count;
        child.resource_count = candidate.resource_count;
        memcpy(resources + resource_count, prepared.resources + candidate.resource_start,
               candidate.resource_count * sizeof(*resources));
        resource_count += candidate.resource_count;
        return true;
    }

    int find_previous(const Scene3dProjection& projection, DomNodeRef source) {
        if (count < projection.branch_count &&
            !dom_node_ref_identity_compare(projection.branches[count].fingerprint.source, source))
            return count;
        if (projection.source_branches.initialized()) {
            const auto* item = projection.source_branches.get({source, 0});
            return item ? item->index : -1;
        }
        if (!index.initialized()) {
            if (!index.init(projection.branch_count))
                return -1;
            for (int i = 0; i < projection.branch_count; i++)
                index.set({projection.branches[i].fingerprint.source, i});
        }
        const auto* item = index.get({source, 0});
        return item ? item->index : -1;
    }

    bool read(Scene3dEntry* entry, DomElement* node, const Scene3dSourceScan& prepared) {
        const auto& projection = entry->projection;
        const auto* registry = scene3d_registry(node->doc, false);
        epoch = node->doc->mutation_epoch;
        trust_layers = projection.branches && registry && registry->source_epoch_end == epoch &&
                                  projection.source_epoch >= registry->source_epoch_start &&
                                  projection.source_epoch < epoch &&
                                  entry->mutation_epoch != DOM_MUTATION_EPOCH_UNSTAMPED;
        if (!trust_layers)
            entry->stats.source_hashes++;
        Scene3dSourceAttributeHash values;
        if (!scene3d_read_fingerprint(node, &root, values, true, 0))
            return false;
        scene3d_append_fingerprint(aggregate, root);
        entry->stats.source_nodes_hashed += root.nodes;
        for (DomNode* child = node->first_child; child; child = child->next_sibling) {
            if (count >= SCENE3D_NODE_LIMIT ||
                !lam::mem_grow_array(&children, &capacity, count + 1, 16, MEM_CAT_RENDER))
                return false;
            auto& part = children[count];
            part = {};
            auto identity = dom_node_ref(child);
            part.previous = projection.branch_count ? find_previous(projection, identity) : -1;
            const auto* cached = part.previous >= 0 ? &projection.branches[part.previous].fingerprint : nullptr;
            const auto* candidate = trust_layers && prepared.epoch == epoch ? prepared.prepared_child(identity) : nullptr;
            if (candidate) {
                part.fingerprint = candidate->fingerprint;
                if (!copy_resources(part, prepared, *candidate))
                    return false;
            } else if (trust_layers && cached && child->is_element() &&
                child->as_element()->layer_generation == cached->generation) {
                part.fingerprint = *cached;
            } else if (child->is_element() && scene3d_tag(child->as_element(), "resources")) {
                const auto* previous = cached ? &projection.branches[part.previous] : nullptr;
                if (!read_resources(entry, child, part, previous, values))
                    return false;
            } else {
                if (!scene3d_read_fingerprint(child, &part.fingerprint, values, false))
                    return false;
                entry->stats.source_nodes_hashed += part.fingerprint.nodes;
            }
            scene3d_append_fingerprint(aggregate, part.fingerprint);
            if (aggregate.nodes > SCENE3D_NODE_LIMIT)
                return false;
            count++;
        }
        return true;
    }

    static uint64_t replace_key(uint64_t aggregate, uint64_t old_key, uint64_t new_key, uint64_t weight) {
        return aggregate + weight * (hash_djb2_add_extend(0, &new_key, sizeof(new_key)) -
                                     hash_djb2_add_extend(0, &old_key, sizeof(old_key)));
    }

    bool read_attributes(Scene3dEntry* entry, DomElement* node, const Scene3dRegistry* registry) {
        auto& p = entry->projection;
        epoch = node->doc->mutation_epoch;
        const auto previous_epoch = p.source_epoch;
        if (!entry->snapshot || entry->mutation_epoch == DOM_MUTATION_EPOCH_UNSTAMPED ||
            !scene3d_can_reuse_world(p.pose_binding) || !p.source_branches.initialized() ||
            !registry || registry->source_epoch_end != epoch || previous_epoch >= epoch ||
            previous_epoch < registry->attribute_epoch_start || epoch - previous_epoch > SCENE3D_SOURCE_WRITES)
            return false;
        // A structural write cuts the interval. Source ancestry and membership therefore stay fixed.
        DomNodeValidationScope owners(node->doc);
        for (auto i = previous_epoch + 1; i <= epoch; i++) {
            auto* target = dom_node_ref_validate(node->doc, registry->attribute_writes[i % SCENE3D_SOURCE_WRITES]);
            if (!target || target == node)
                return false;
            DomNode* branch = target;
            auto* parent = dom_shadow_including_parent(branch);
            while (parent && parent != node) {
                branch = parent;
                parent = dom_shadow_including_parent(branch);
            }
            if (!parent)
                continue;
            if (branch->parent != node)
                return false;
            auto identity = dom_node_ref(branch);
            const auto* committed = p.source_branches.get({identity, 0});
            if (!committed)
                return false;
            if (!index.initialized() && !index.init(8))
                return false;
            if (index.get({identity, 0}))
                continue;
            if (!lam::mem_grow_array(&children, &capacity, count + 1, 8, MEM_CAT_RENDER))
                return false;
            index.set({identity, count});
            if (index.oom())
                return false;
            children[count++] = {{}, committed->index, 0, 0, false};
        }
        aggregate.key = entry->source_key;
        aggregate.keys = {entry->appearance_key, entry->transform_key};
        Scene3dSourceAttributeHash values;
        for (int i = 0; i < count; i++) {
            auto& candidate = children[i];
            const auto& branch = p.branches[candidate.previous];
            const auto& old = branch.fingerprint;
            auto* current = dom_node_ref_validate(node->doc, old.source);
            if (!current || !current->is_element() || current->parent != node)
                return false;
            if (current->as_element()->layer_generation == old.generation)
                continue;
            if (branch.resource_count) {
                if (!read_resources(entry, current, candidate, &branch, values))
                    return false;
            } else {
                if (!scene3d_read_fingerprint(current, &candidate.fingerprint, values, false))
                    return false;
                entry->stats.source_nodes_hashed += candidate.fingerprint.nodes;
            }
            candidate.prepared = true;
            const auto& next = candidate.fingerprint;
            if (old.key != next.key || old.nodes != next.nodes || branch.resource_count != candidate.resource_count)
                return false;
            if (!next.nodes) continue;
            auto weight = branch.source_weight;
            aggregate.keys.appearance = replace_key(aggregate.keys.appearance, old.keys.appearance,
                                                    next.keys.appearance, weight);
            aggregate.keys.transforms = replace_key(aggregate.keys.transforms, old.keys.transforms,
                                                    next.keys.transforms, weight);
        }
        return epoch == node->doc->mutation_epoch;
    }

    void publish_attributes(Scene3dProjection* projection) const {
        for (int i = 0; i < count; i++) {
            const auto& candidate = children[i];
            if (!candidate.prepared) continue;
            auto& branch = projection->branches[candidate.previous];
            branch.fingerprint = candidate.fingerprint;
            if (candidate.resource_count)
                memcpy(branch.resources, resources + candidate.resource_start, candidate.resource_count * sizeof(*resources));
        }
        projection->source_epoch = epoch;
    }

    void publish(Scene3dProjection* projection) const {
        if (!projection->branches || projection->branch_count != count)
            return;
        for (int i = 0; i < count; i++) {
            if (dom_node_ref_identity_compare(projection->branches[i].fingerprint.source,
                                              children[i].fingerprint.source))
                return;
        }
        auto& branch_index = projection->source_branches;
        const bool index_branches = !branch_index.initialized() && branch_index.init(count);
        const uint64_t zero = 0;
        const uint64_t stride = hash_djb2_add_extend(1, &zero, sizeof(zero));
        uint64_t weight = 1;
        for (int i = count; i-- > 0;) {
            auto& branch = projection->branches[i];
            const auto& child = children[i];
            if (index_branches)
                branch_index.set({child.fingerprint.source, i});
            // Each following non-empty branch shifts the additive hash by eight bytes.
            branch.source_weight = weight;
            if (child.fingerprint.nodes)
                weight *= stride;
            branch.fingerprint = child.fingerprint;
            if (child.resource_count && child.resource_count == branch.resource_count)
                memcpy(branch.resources, resources + child.resource_start, child.resource_count * sizeof(*resources));
        }
        if (index_branches && branch_index.oom())
            branch_index.destroy();
        projection->root_keys = root.keys;
        projection->source_epoch = epoch;
    }
};

static bool scene3d_index_branches(Scene3dBuild* build, const Scene3dSourceScan* scan) {
    auto& projection = build->entry->projection;
    if (!scan || scan->epoch != build->root->doc->mutation_epoch || projection.fit_model ||
        !scene3d_can_reuse_world(projection.pose_binding))
        return true;
    auto* branches = (Scene3dBranch*)pool_calloc(projection.pool, (scan->count + 1) * sizeof(Scene3dBranch));
    if (!branches)
        return false;
    projection.branches = branches;
    projection.branch_count = scan->count;
    int i = 0;
    for (DomNode* child = build->root->first_child; child; child = child->next_sibling, i++) {
        auto& branch = branches[i];
        const auto& source_part = scan->children[i];
        branch.fingerprint = source_part.fingerprint;
        if (source_part.resource_count) {
            auto size = source_part.resource_count * sizeof(*branch.resources);
            branch.resources = (Scene3dSourceFingerprint*)pool_alloc(projection.pool, size);
            if (!branch.resources)
                return false;
            memcpy(branch.resources, scan->resources + source_part.resource_start, size);
            branch.resource_count = source_part.resource_count;
        }
        branch.patchable = projection.pose_binding == SCENE_POSE_NONE &&
                           child->is_element() && scene3d_patchable_branch(child->as_element());
        if (!branch.patchable)
            continue;
        if (!scene3d_prepare_branch_storage(&branch, build->root))
            return false;
        const auto* source = build->by_node.get({nullptr, child->as_element(), nullptr});
        if (!source)
            return false;
        auto* record = source->definition;
        auto* end = build->definitions + record->subtree_end;
        for (; record != end; record++)
            if (scene3d_asset_kind(record->source->local_name()) != SCENE_ASSET_NONE)
                record->owner = &branch;
    }
    projection.root_key = scan->root.key;
    projection.root_keys = scan->root.keys;
    projection.source_epoch = DOM_MUTATION_EPOCH_UNSTAMPED;
    return true;
}

static bool scene3d_id_map_init(Scene3dIdMap* ids, size_t required, size_t* limit) {
    *limit = 16;
    while (*limit < required)
        *limit *= 2;
    // at most half the preallocated slots are used. Commit cannot resize the
    // map while it removes old keys or inserts new ones.
    if (!ids->init(*limit * 2))
        return false;
    hashmap_set_load_factor(ids->raw(), 0.75);
    return true;
}

static const char* scene3d_keep_id(Pool* pool, const char* name, Scene3dBranchId** list) {
    auto* copy = pool_strdup(pool, name);
    if (!copy || !list)
        return copy;
    auto* entry = (Scene3dBranchId*)pool_alloc(pool, sizeof(Scene3dBranchId));
    if (!entry)
        return nullptr;
    *entry = {copy, *list};
    *list = entry;
    return copy;
}

static bool scene3d_keep_asset(Scene3dIdRef* slot, const Scene3dDefinition& def, Pool* pool) {
    const auto kind = scene3d_asset_kind(def.source->local_name());
    if (kind == SCENE_ASSET_NONE)
        return true;
    auto* asset = (Scene3dSharedDefinition*)pool_calloc(pool, sizeof(Scene3dSharedDefinition));
    if (!asset)
        return false;
    asset->kind = kind;
    asset->name = slot->name;
    asset->source = dom_node_ref(def.source);
    asset->branch_local = def.owner != nullptr;
    scene3d_copy_asset(asset, def);
    slot->asset = asset;
    return true;
}

static bool scene3d_keep_definition(Scene3dProjection* projection, const Scene3dDefinition& def,
                                    Scene3dBranch* branch) {
    if (!def.id[0])
        return true;
    const bool private_id = branch && branch->patchable;
    Pool* pool = private_id ? branch->draws.pool : projection->pool;
    Scene3dIdRef slot = {scene3d_keep_id(pool, def.id, private_id ? &branch->ids : nullptr), nullptr};
    if (!slot.name || !scene3d_keep_asset(&slot, def, pool))
        return false;
    projection->ids.set(slot);
    return !projection->ids.oom();
}

static uint64_t scene3d_definition_key(uint64_t key, DomElement* node, const char* id) {
    const char* tag = node->local_name();
    key = hash_djb2_add_extend(key, tag, strlen(tag) + 1);
    return hash_djb2_add_extend(key, id, strlen(id) + 1);
}

static Scene3dSharedDefinition* scene3d_indexed_asset(Scene3dBuild* build, DomElement* node) {
    const auto* source = node ? build->by_node.get({nullptr, node, nullptr}) : nullptr;
    const auto* id = source && source->definition->id[0]
        ? build->entry->projection.ids.get({source->definition->id, nullptr}) : nullptr;
    return id ? id->asset : nullptr;
}

static bool scene3d_keep_definitions(Scene3dBuild* build, Scene3dSourceScan* scan) {
    auto& p = build->entry->projection;
    if (!p.branches)
        return true;
    p.definition_count = build->definition_count;
    if (!scene3d_id_map_init(&p.ids, build->by_id.count(), &p.id_limit) ||
        !scene3d_keep_definition(&p, build->definitions[0], nullptr))
        return false;
    int i = 0;
    for (DomNode* child = build->root->first_child; child; child = child->next_sibling, i++) {
        if (!child->is_element())
            continue;
        const auto* found = build->by_node.get({nullptr, child->as_element(), nullptr});
        if (!found)
            return false;
        auto& branch = p.branches[i];
        const auto* record = found->definition;
        const auto* end = build->definitions + record->subtree_end;
        branch.definition_count = end - record;
        branch.definition_generation = branch.fingerprint.generation;
        branch.definition_key = 5381;
        for (; record != end; record++) {
            if (record->hidden) {
                branch.hidden_definitions = true;
                branch.hidden_assets |= scene3d_asset_kind(record->source->local_name()) != SCENE_ASSET_NONE;
            }
            branch.definition_key = scene3d_definition_key(branch.definition_key, record->source, record->id);
            if (!scene3d_keep_definition(&p, *record, &branch))
                return false;
        }
        if (branch.resource_count) {
            auto* fingerprints = scan->resources + scan->children[i].resource_start;
            int member = 1;
            for (auto* node = child->as_element()->first_child.get(); node; node = node->next_sibling, member++) {
                auto& fingerprint = fingerprints[member];
                fingerprint.asset = scene3d_indexed_asset(build, node->as_element());
                fingerprint.child_texture = scene3d_indexed_asset(build, scene3d_leaf_material_texture(node));
                branch.resources[member] = fingerprint;
            }
        }
    }
    return true;
}

static unsigned scene3d_commit_asset_batch(Scene3dBuild& build) {
    auto* batch = build.staged_assets;
    if (!batch)
        return 0;
    const unsigned acquired = batch->storage.resource_count + batch->storage.resource_slot_count;
    auto& projection = build.entry->projection;
    size_t cursor = 0;
    Scene3dUnitBinding* binding;
    while (build.staged_units.next(&cursor, &binding)) {
        auto* geometry = binding->geometry;
        geometry->unit_vertices = binding->staged->value;
        if (geometry->unit_owner) {
            geometry->unit_owner->value = binding->staged->value;
            binding->staged->value = {};
        } else {
            geometry->unit_owner = binding->staged;
        }
        build.entry->stats.patch_shared_vertex_arrays_acquired++;
    }
    for (auto* definition = build.borrowed; definition; definition = definition->next_borrow) {
        for (unsigned i = 0; i < 2; i++)
            if (auto* slot = definition->staged_variants[i]) {
                definition->texture_state->variants[i] = slot->value;
                slot->value = {};
            }
        scene3d_copy_asset(definition->resident, *definition);
    }
    projection.geometry_count += batch->storage.geometry_count;
    projection.texture_count += batch->storage.texture_count;
    build.staged_assets = nullptr;
    // Cold textures and reacquired vertex arrays moved to permanent slots.
    // Keep only the batch allocations still in use.
    auto** link = &batch->storage.resource_slots;
    while (auto* slot = *link) {
        if (slot->value.id) {
            link = &slot->next;
        } else {
            scene3d_unlink_asset_slot(projection.pool, slot);
        }
    }
    if (scene3d_asset_batch_empty(*batch)) {
        scene3d_asset_batch_destroy(build.entry->graphics, batch);
    } else {
        batch->next = projection.shared_uploads;
        batch->previous = &projection.shared_uploads;
        if (batch->next)
            batch->next->previous = &batch->next;
        projection.shared_uploads = batch;
    }
    return acquired;
}

// keep the previous membership and asset ownership live through staging. Only
// appended pose slots and newly owned draw allocations are touched before commit.
struct Scene3dBranchPatch {
    struct RetiringMaterial { const Scene3dMaterial* material; };
    Scene3dEntry* entry;
    Scene3dBranch* branches = nullptr;
    bool* kept = nullptr;
    int count = 0, added = 0, removed = 0;
    uint64_t acquired = 0, released = 0, shared_acquired = 0;
    int old_poses, old_meshes;
    size_t old_programs;
    Pool* scratch = nullptr;
    Scene3dIdMap entering = {}, leaving = {}, replacement = {};
    TypedHashMap<RetiringMaterial, HashMapPointerMemberKeyOps<RetiringMaterial, &RetiringMaterial::material>>
        retiring_materials = {};
    Scene3dBuild build = {};
    unsigned definition_count = 0, checked_definitions = 0;
    size_t replacement_limit = 0;

    explicit Scene3dBranchPatch(Scene3dEntry* entry)
        : entry(entry), old_poses(entry->projection.pose_count), old_meshes(entry->projection.mesh_count),
          old_programs(entry->shader_program_count) {}
    ~Scene3dBranchPatch() {
        retiring_materials.destroy();
        entering.destroy();
        leaving.destroy();
        replacement.destroy();
        if (branches) {
            for (int i = 0; i < count; i++)
                if (branches[i].previous < 0)
                    scene3d_draw_storage_destroy(entry->graphics, &branches[i].draws);
            auto& p = entry->projection;
            pool_free(p.pool, branches);
            p.pose_count = old_poses;
            p.mesh_count = old_meshes;
            while (entry->shader_program_count > old_programs)
                native_gl_release(entry->graphics, entry->shader_programs[--entry->shader_program_count].program);
        }
        if (build.staged_assets)
            scene3d_asset_batch_destroy(entry->graphics, build.staged_assets);
        if (scratch)
            mem_pool_destroy(scratch);
    }

    bool verify_hidden_definitions(Scene3dBranch* branch, DomElement* node) {
        if (branch->hidden_assets)
            return false; // these assets had no visual fingerprint to validate
        struct Context { Scene3dEntry* entry; uint64_t key; unsigned count; } context = {entry, 5381, 0};
        bool valid = scene3d_visit(node, [](DomElement* element, void* data) {
            auto* context = (Context*)data;
            context->count++;
            char name[128] = {};
            if (!scene3d_read_definition_id(context->entry, element, name))
                return SCENE3D_VISIT_ERROR;
            for (DomNode* child = element->first_child; child; child = child->next_sibling)
                if (!scene3d_valid_child_text(context->entry, child))
                    return SCENE3D_VISIT_ERROR;
            context->key = scene3d_definition_key(context->key, element, name);
            return SCENE3D_VISIT_CHILDREN;
        }, &context);
        checked_definitions += context.count;
        return valid && context.count == branch->definition_count && context.key == branch->definition_key;
    }

    bool plan(DomElement* root, const Scene3dSourceScan& scan, bool retain_changed_resources = false) {
        auto& p = entry->projection;
        if (!p.branches || scan.root.key != p.root_key)
            return false;
        scratch = mem_pool_create((MemContext*)root->doc->services.mem_ctx, MEM_ROLE_RENDER, "scene3d.patch");
        if (!scratch)
            return false;
        kept = (bool*)pool_calloc(scratch, (p.branch_count + 1) * sizeof(bool));
        branches = (Scene3dBranch*)pool_calloc(p.pool, (scan.count + 1) * sizeof(Scene3dBranch));
        if (!kept || !branches)
            return false;
        int last_fixed = -1;
        for (DomNode* child = root->first_child; child; child = child->next_sibling) {
            const auto& part = scan.children[count];
            auto& branch = branches[count++];
            const int previous = part.previous;
            branch.previous = -1;
            if (previous >= 0 && (p.branches[previous].fingerprint.key == part.fingerprint.key ||
                (retain_changed_resources && part.resource_count && p.branches[previous].resource_count))) {
                branch = p.branches[previous];
                branch.previous = previous;
                kept[previous] = true;
                // fixed branches can contain cameras, light slots or service declarations.
                if (!branch.patchable || branch.exported_assets) {
                    if (previous <= last_fixed)
                        return false;
                    // visual fingerprints omit service subtrees. Confirm their
                    // indexed names before admitting new visual definitions.
                    if (branch.hidden_definitions && (!scan.trust_layers ||
                            part.fingerprint.generation != branch.definition_generation) &&
                        !verify_hidden_definitions(&branch, child->as_element()))
                        return false;
                    branch.definition_generation = part.fingerprint.generation;
                    last_fixed = previous;
                }
            } else {
                if (!child->is_element() || !scene3d_patchable_branch(child->as_element()))
                    return false;
                branch.patchable = true;
                added++;
            }
            branch.fingerprint = part.fingerprint;
        }
        for (int i = 0; i < p.branch_count; i++)
            if (!kept[i]) {
                if (!p.branches[i].patchable || p.branches[i].exported_assets)
                    return false;
                removed++;
            }
        return true;
    }

    bool index_retiring_branches() {
        if (!removed)
            return true;
        if (!retiring_materials.init(removed) || !leaving.init(16))
            return false;
        auto& p = entry->projection;
        for (int i = 0; i < p.branch_count; i++)
            if (!kept[i]) {
                for (auto* material = p.branches[i].draws.materials; material; material = material->next_owned)
                    retiring_materials.set({material});
                for (auto* id = p.branches[i].ids; id; id = id->next)
                    leaving.set({id->name, nullptr});
            }
        return !retiring_materials.oom() && !leaving.oom();
    }

    bool index_retiring_resource_materials(Scene3dIdMap& resources) {
        size_t cursor = 0;
        Scene3dIdRef* id;
        while (resources.next(&cursor, &id)) {
            auto* material = id->asset ? id->asset->material : nullptr;
            if (!material)
                continue;
            if (!retiring_materials.initialized() && !retiring_materials.init(resources.count()))
                return false;
            retiring_materials.set({material});
            if (retiring_materials.oom())
                return false;
        }
        return true;
    }

    bool retains(const Scene3dMaterial* material) const {
        return !material || !retiring_materials.get({material});
    }

    bool retains(const Scene3dMesh* mesh) const {
        if (!removed)
            return true;
        const auto& p = entry->projection;
        int first = 0, end = p.branch_count;
        while (first < end) {
            int middle = first + (end - first) / 2;
            if (p.branches[middle].mesh_first <= mesh->order)
                first = middle + 1;
            else
                end = middle;
        }
        return first == 0 || kept[first - 1];
    }

    bool validate_branch(Scene3dBranch* branch, DomElement* node) {
        struct Context { Scene3dBranchPatch* patch; Scene3dBranch* branch; } context = {this, branch};
        return scene3d_visit(node, [](DomElement* element, void* data) {
            auto* context = (Context*)data;
            auto& patch = *context->patch;
            auto& branch = *context->branch;
            if (++patch.definition_count > SCENE3D_NODE_LIMIT) {
                scene3d_fail(patch.entry, "scene hierarchy quota exceeded");
                return SCENE3D_VISIT_ERROR;
            }
            branch.definition_count++;
            patch.checked_definitions++;
            char name[128] = {};
            if (!scene3d_read_definition_id(patch.entry, element, name))
                return SCENE3D_VISIT_ERROR;
            if (name[0]) {
                const Scene3dIdRef key = {name, nullptr};
                if (patch.entering.get(key) ||
                    (patch.entry->projection.ids.get(key) && !patch.leaving.get(key))) {
                    scene3d_fail(patch.entry, "duplicate scene ID");
                    return SCENE3D_VISIT_ERROR;
                }
                const char* copy = scene3d_keep_id(branch.draws.pool, name, &branch.ids);
                if (!copy)
                    return SCENE3D_VISIT_ERROR;
                patch.entering.set({copy, nullptr});
                if (patch.entering.oom())
                    return SCENE3D_VISIT_ERROR;
            }
            if (scene3d_asset_kind(element->local_name()) != SCENE_ASSET_NONE) {
                auto* definition = (Scene3dDefinition*)pool_calloc(patch.scratch, sizeof(Scene3dDefinition));
                if (!definition)
                    return SCENE3D_VISIT_ERROR;
                memcpy(definition->id, name, sizeof(name));
                definition->source = element;
                definition->owner = &branch;
                Scene3dDefinitionRef reference = {definition->id, element, definition};
                patch.build.by_node.set(reference);
                if (name[0])
                    patch.build.by_id.set(reference);
                if (patch.build.by_node.oom() || patch.build.by_id.oom())
                    return SCENE3D_VISIT_ERROR;
            }
            for (DomNode* child = element->first_child; child; child = child->next_sibling)
                if (!scene3d_valid_child_text(patch.entry, child))
                    return SCENE3D_VISIT_ERROR;
            return SCENE3D_VISIT_CHILDREN;
        }, &context);
    }

    bool stage_definitions(DomElement* root, Scene3dIdMap* resource_entering = nullptr,
                           Scene3dIdMap* resource_leaving = nullptr, int resource_delta = 0) {
        auto& p = entry->projection;
        definition_count = p.definition_count + resource_delta;
        if (!removed && !added && !resource_entering)
            return true;
        if (!entering.init(16) || (!leaving.initialized() && !leaving.init(16)) ||
            (added && (!build.by_node.init(16) || !build.by_id.init(16))))
            return false;
        size_t cursor = 0;
        Scene3dIdRef* id;
        if (resource_entering)
            while (resource_entering->next(&cursor, &id))
                entering.set(*id);
        cursor = 0;
        if (resource_leaving)
            while (resource_leaving->next(&cursor, &id))
                leaving.set(*id);
        if (entering.oom() || leaving.oom())
            return false;
        for (int i = 0; i < p.branch_count; i++) {
            if (kept[i])
                continue;
            definition_count -= p.branches[i].definition_count;
            for (auto* id = p.branches[i].ids; id; id = id->next) {
                leaving.set({id->name, nullptr});
                if (leaving.oom())
                    return false;
            }
        }
        int i = 0;
        for (DomNode* child = root->first_child; child; child = child->next_sibling, i++)
            if (branches[i].previous < 0 &&
                (!scene3d_prepare_branch_storage(&branches[i], root) ||
                 !validate_branch(&branches[i], child->as_element())))
                return false;
        if (definition_count > SCENE3D_NODE_LIMIT)
            return scene3d_fail(entry, "scene hierarchy quota exceeded");

        const size_t final_ids = p.ids.count() - leaving.count() + entering.count();
        if (final_ids <= p.id_limit)
            return true;
        if (!scene3d_id_map_init(&replacement, final_ids, &replacement_limit))
            return false;
        cursor = 0;
        while (p.ids.next(&cursor, &id))
            if (!leaving.get(*id))
                replacement.set(*id);
        return true;
    }

    bool prepare_draw_build(DomElement* root, UiContext* ui) {
        build.entry = entry;
        build.root = root;
        build.ui = ui;
        build.patching = true;
        if (!scratch)
            scratch = mem_pool_create((MemContext*)root->doc->services.mem_ctx, MEM_ROLE_RENDER, "scene3d.patch");
        build.lookup_pool = scratch;
        build.entering = &entering;
        build.leaving = &leaving;
        return scratch && (build.by_id.initialized() || build.by_id.init(16));
    }

    bool stage_draws(DomElement* root, UiContext* ui) {
        if (!added)
            return true;
        if (!prepare_draw_build(root, ui))
            return false;
        auto& p = entry->projection;
        DomNodeValidationScope owners(root->doc);
        int i = 0;
        for (DomNode* child = root->first_child; child; child = child->next_sibling, i++)
            if (branches[i].previous < 0) {
                Scene3dBranchCapture capture(&build, &branches[i]);
                if (!scene3d_project_node(&build, child->as_element(), p.poses[0]))
                    return false;
            }
        size_t cursor = 0;
        Scene3dDefinitionRef* reference;
        while (build.by_node.next(&cursor, &reference)) {
            auto& definition = *reference->definition;
            if (scene3d_tag(definition.source, "texture") && !definition.texture.id && !definition.linear_texture.id) {
                if (!scene3d_texture(&build, &definition).id)
                    return false;
            }
            if (definition.id[0]) {
                auto* slot = entering.get({definition.id, nullptr});
                if (!slot || !scene3d_keep_asset(slot, definition, definition.owner->draws.pool))
                    return false;
            }
        }
        return true;
    }

    void commit_ids(Scene3dProjection* projection) {
        if (replacement.initialized()) {
            projection->ids.destroy();
            projection->ids = replacement;
            projection->id_limit = replacement_limit;
            replacement = {};
        } else {
            size_t cursor = 0;
            Scene3dIdRef* id;
            while (leaving.next(&cursor, &id))
                projection->ids.erase(*id);
        }
        size_t cursor = 0;
        Scene3dIdRef* id;
        while (entering.next(&cursor, &id))
            projection->ids.set(*id);
        projection->definition_count = definition_count;
    }

    void commit_shared_assets() {
        shared_acquired = scene3d_commit_asset_batch(build) + build.index_uploads;
        scene3d_commit_shaders(entry, build.staged_shaders);
    }

    bool commit() {
        auto& p = entry->projection;
        int poses = 1, meshes = 0;
        for (int i = 0; i < count; i++) {
            poses += branches[i].pose_count;
            meshes += branches[i].mesh_count;
        }
        if (meshes > SCENE3D_NODE_LIMIT)
            return false;
        auto** pose_list = (Scene3dObjectPose**)pool_alloc(scratch, poses * sizeof(Scene3dObjectPose*));
        auto** ordered = (Scene3dMesh**)pool_alloc(scratch, (p.mesh_count + 1) * sizeof(Scene3dMesh*));
        if (!pose_list || !ordered || !scene3d_commit_indices(build))
            return false;
        commit_shared_assets();
        pose_list[0] = p.poses[0];
        for (int i = 0; i < p.mesh_count; i++)
            ordered[p.meshes[i]->order] = p.meshes[i];

        int next_pose = 1, next_mesh = 0;
        for (int i = 0; i < count; i++) {
            auto& branch = branches[i];
            int pose_first = next_pose, mesh_first = next_mesh;
            for (int n = 0; n < branch.pose_count; n++)
                pose_list[next_pose++] = p.poses[branch.pose_first + n];
            for (int n = 0; n < branch.mesh_count; n++) {
                auto* mesh = ordered[branch.mesh_first + n];
                mesh->order = next_mesh;
                p.meshes[next_mesh++] = mesh;
            }
            branch.pose_first = pose_first;
            branch.mesh_first = mesh_first;
            if (branch.previous < 0) {
                acquired += branch.draws.resource_count + branch.draws.resource_slot_count;
                for (auto* material = branch.draws.materials; material; material = material->next_owned)
                    scene3d_link_material_textures(material);
                for (int j = mesh_first; j < next_mesh; j++) {
                    auto* mesh = p.meshes[j];
                    const auto* edit = build.material_edits
                        ? build.material_edits->get({mesh->material->source.address, nullptr, nullptr}) : nullptr;
                    if (edit && edit->candidate == mesh->material)
                        mesh->material = edit->live;
                    scene3d_link_draw(entry, mesh);
                }
            }
        }
        memcpy(p.poses, pose_list, poses * sizeof(Scene3dObjectPose*));
        p.pose_count = poses;
        p.mesh_count = meshes;
        commit_ids(&p);
        for (int i = 0; i < p.branch_count; i++)
            if (!kept[i]) {
                const auto& old = p.branches[i];
                released += old.draws.resource_count + old.draws.resource_slot_count;
                for (int j = 0; j < old.mesh_count; j++)
                    scene3d_unlink_draw(entry, ordered[old.mesh_first + j]);
                for (auto* material = old.draws.materials; material; material = material->next_owned)
                    scene3d_unlink_material_textures(entry, material);
                scene3d_draw_storage_destroy(entry->graphics, &p.branches[i].draws, entry);
            }
        pool_free(p.pool, p.branches);
        p.source_branches.destroy();
        p.branches = branches;
        p.branch_count = count;
        branches = nullptr;
        scene3d_retire_unused_shaders(entry);
        return true;
    }

    void record_stats() const {
        entry->stats.patch_definition_nodes += checked_definitions;
        entry->stats.patch_added_branches += added;
        entry->stats.patch_removed_branches += removed;
        entry->stats.patch_draw_resources_acquired += acquired;
        entry->stats.patch_draw_resources_released += released;
        entry->stats.patch_shared_resources_acquired += shared_acquired;
    }
};

enum Scene3dPatchResult { SCENE_PATCH_FALLBACK, SCENE_PATCH_APPLIED, SCENE_PATCH_ASSET, SCENE_PATCH_REJECTED };

static bool scene3d_same_source_keys(const Scene3dSourceKeys& left, const Scene3dSourceKeys& right) {
    return left.appearance == right.appearance && left.transforms == right.transforms;
}

struct Scene3dSharedAssetEdits {
    struct Member {
        Scene3dSourceFingerprint* current;
        const Scene3dSourceFingerprint* previous;
        DomElement* source = nullptr;
        char name[128] = {};
        const char* staged_name = nullptr;
        Scene3dSharedDefinition* asset = nullptr;
        Scene3dSharedDefinition* previous_child = nullptr;
        Scene3dSharedDefinition** child_output = nullptr;
        Scene3dInlineTexture inline_texture = {};
        Scene3dAssetKind kind = SCENE_ASSET_NONE;
        bool created = false;

        Scene3dSharedDefinition* previous_asset() const {
            return previous ? previous->asset : previous_child;
        }
    };
    struct Block {
        int index, current_count, previous_count, definition_delta;
        Scene3dSourceFingerprint* storage = nullptr;
    };
    Member* members = nullptr;
    Block* blocks = nullptr;
    int count = 0, capacity = 0, block_count = 0, block_capacity = 0;
    int definition_delta = 0;
    Pool* storage_pool = nullptr;

    ~Scene3dSharedAssetEdits() {
        for (int i = 0; i < block_count; i++)
            if (blocks[i].storage)
                pool_free(storage_pool, blocks[i].storage);
        mem_free(members);
        mem_free(blocks);
    }

    bool stage_blocks(Pool* pool) {
        storage_pool = pool;
        for (int i = 0; i < block_count; i++) {
            auto& block = blocks[i];
            if (block.current_count == block.previous_count)
                continue;
            block.storage = (Scene3dSourceFingerprint*)pool_alloc(pool, block.current_count * sizeof(*block.storage));
            if (!block.storage)
                return false;
        }
        return true;
    }

    void publish_blocks(Scene3dProjection& projection, bool branch_definition_count_published) {
        for (int i = 0; i < block_count; i++) {
            auto& block = blocks[i];
            auto& branch = projection.branches[block.index];
            if (block.storage) {
                pool_free(projection.pool, branch.resources);
                branch.resources = block.storage;
                branch.resource_count = block.current_count;
                block.storage = nullptr;
            }
            branch.definition_count += block.definition_delta;
        }
        if (!branch_definition_count_published)
            projection.definition_count += definition_delta;
    }

    bool append(Scene3dSourceFingerprint* next, const Scene3dSourceFingerprint* old) {
        if ((next && (next->nodes < 1 || next->nodes > 2)) ||
            (old && (old->nodes < 1 || old->nodes > 2)) ||
            !lam::mem_grow_array(&members, &capacity, count + 1, 4, MEM_CAT_RENDER))
            return false;
        members[count++] = {next, old};
        // only admitted shapes contain exactly as many definitions as source nodes.
        definition_delta += (next ? (int)next->nodes : 0) - (old ? (int)old->nodes : 0);
        return true;
    }

    bool append_child(DomElement* source, Scene3dSharedDefinition* previous, Scene3dSharedDefinition** output) {
        if (!lam::mem_grow_array(&members, &capacity, count + 1, 4, MEM_CAT_RENDER))
            return false;
        // the block's definition delta already includes the inline element.
        auto& child = members[count++];
        child = {};
        child.source = source;
        child.previous_child = previous;
        child.child_output = output;
        child.kind = SCENE_ASSET_TEXTURE;
        return true;
    }

    bool read_block(Scene3dSourceFingerprint* incoming, int incoming_count, const Scene3dBranch& stored) {
        const auto* previous = stored.resources;
        if (dom_node_ref_identity_compare(incoming->source, previous->source) ||
            incoming->key != previous->key || !scene3d_same_source_keys(incoming->keys, previous->keys))
            return false;

        Scene3dResourceIndex index;
        if (!index.init(stored))
            return false;
        int last_ordered = 0;
        for (int j = 1; j < incoming_count; j++) {
            auto& next = incoming[j];
            auto* match = index.members.get({next.source, 0});
            if (match && match->index <= 0)
                return false;
            const auto* old = match ? previous + match->index : nullptr;
            if (match) {
                const auto* material = old->asset ? old->asset->material : nullptr;
                const bool owned_texture = material && (material->inline_texture.slot || old->child_texture);
                if (!old->asset || (old->nodes != 1 && !owned_texture)) {
                    if (match->index <= last_ordered)
                        return false;
                    last_ordered = match->index;
                }
                match->index = -1;
            }
            if (old && next.key == old->key) {
                if (!scene3d_same_source_keys(next.keys, old->keys))
                    return false;
                continue;
            }
            if (!append(&next, old))
                return false;
        }
        for (int j = 1; j < stored.resource_count; j++)
            if (index.members.get({previous[j].source, 0})->index >= 0 && !append(nullptr, &previous[j]))
                return false;
        return true;
    }

    bool read(const Scene3dProjection& projection, DomElement* root, Scene3dSourceScan& scan,
              bool with_branches) {
        if (scan.epoch != root->doc->mutation_epoch ||
            scan.root.key != projection.root_key || (!with_branches && scan.count != projection.branch_count) ||
            !scene3d_same_source_keys(scan.root.keys, projection.root_keys))
            return false;
        bool changed = false;
        bool branch_edits = scan.count != projection.branch_count;
        for (int i = 0; i < scan.count; i++) {
            const auto& current = scan.children[i];
            if (!with_branches && current.previous != i)
                return false;
            branch_edits |= current.previous != i;
            if (current.previous < 0) {
                if (current.resource_count)
                    return false;
                continue;
            }
            const auto& stored = projection.branches[current.previous];
            // camera-only refreshes advance the epoch without rehashing their
            // branch. A visual match is sufficient for branches with no
            // resource namespace or hidden definitions to revalidate.
            const bool unstamped_visual_match = !current.resource_count && !stored.resource_count &&
                !stored.hidden_definitions;
            if ((current.fingerprint.generation == stored.fingerprint.generation || unstamped_visual_match) &&
                current.fingerprint.nodes == stored.fingerprint.nodes &&
                current.fingerprint.key == stored.fingerprint.key &&
                scene3d_same_source_keys(current.fingerprint.keys, stored.fingerprint.keys))
                continue;
            if (with_branches && !current.resource_count && !stored.resource_count) {
                branch_edits = true;
                continue;
            }
            const int before = definition_delta;
            if (!current.resource_count || !stored.resource_count || stored.hidden_definitions ||
                !read_block(scan.resources + current.resource_start, current.resource_count, stored))
                return false;
            const int delta = definition_delta - before;
            if (delta || current.resource_count != stored.resource_count) {
                if (!lam::mem_grow_array(&blocks, &block_capacity, block_count + 1, 4, MEM_CAT_RENDER))
                    return false;
                blocks[block_count++] = {i, current.resource_count, stored.resource_count, delta};
            }
            changed |= current.fingerprint.key != stored.fingerprint.key;
        }
        return changed && (!with_branches || branch_edits);
    }
};

// a shader material's vertex prefix declares the color width and each attribute lane
static bool scene3d_same_vertex_inputs(const Scene3dGeometry& live, const Scene3dGeometry& next) {
    if (next.rgba != live.rgba || next.attribute_count != live.attribute_count)
        return false;
    for (unsigned i = 0; i < next.attribute_count; i++)
        if (next.attributes[i].components != live.attributes[i].components ||
            strcmp(next.attributes[i].name, live.attributes[i].name))
            return false;
    return true;
}

static bool scene3d_same_geometry_layout(const Scene3dGeometry& live, const Scene3dGeometry& next) {
    return next.vertex_count == live.vertex_count && next.lanes == live.lanes &&
           next.vertex_stride == live.vertex_stride && scene3d_same_vertex_inputs(live, next);
}

static bool scene3d_same_indices(const Scene3dGeometry& live, const Scene3dGeometry& next,
                                 const Scene3dGeometrySource& source, const uint32_t* indices) {
    return next.index_count == live.index_count &&
           (!next.index_count || !memcmp(source.indices, indices, next.index_count * sizeof(*indices)));
}

static void scene3d_exchange_resource(NativeGlResource& live, NativeGlResource& staged) {
    const auto previous = live;
    live = staged;
    staged = previous;
}

struct Scene3dGeometryBindingPatch {
    struct Binding {
        Scene3dMesh* mesh;
        NativeGlResource vertices, program;
        Binding* next;
    };
    Scene3dBuild& build;
    const size_t old_program_count;
    NativeGlResource vertex_buffer = {}, shared_unit = {};
    Scene3dIndexBinding* retired_index = nullptr;
    Binding* bindings = nullptr;
    bool published = false;

    explicit Scene3dGeometryBindingPatch(Scene3dBuild& build)
        : build(build), old_program_count(build.entry->shader_program_count) {}

    ~Scene3dGeometryBindingPatch() {
        auto* entry = build.entry;
        for (auto* binding = bindings; binding; binding = binding->next)
            native_gl_release(entry->graphics, binding->vertices);
        native_gl_release(entry->graphics, shared_unit);
        native_gl_release(entry->graphics, vertex_buffer);
        entry->stats.patch_geometry_resources_retired += scene3d_release_index(entry, retired_index);
        if (!published)
            while (entry->shader_program_count > old_program_count)
                native_gl_release(entry->graphics, entry->shader_programs[--entry->shader_program_count].program);
    }

    bool prepare(const Scene3dGeometry& live, Scene3dGeometry& next, const Scene3dVertex* vertices,
                 const uint32_t* indices, bool reuse_vertices, bool reuse_indices) {
        auto* entry = build.entry;
        auto* graphics = entry->graphics;
        if (reuse_vertices) {
            next.vertices = live.vertices;
        } else {
            vertex_buffer = native_gl_buffer(graphics, vertices, next.vertex_count * next.vertex_stride, false);
            if (!vertex_buffer.id)
                return scene3d_fail(entry, native_gl_diagnostic(graphics));
            next.vertices = vertex_buffer;
        }
        if (reuse_indices) {
            next.indices = live.indices;
            next.index_binding = live.index_binding;
        } else if (next.index_count && !scene3d_bind_index(build, next, indices)) {
            return false;
        }
        if (live.unit_vertices.id) {
            Scene3dMesh unit = {};
            shared_unit = scene3d_mesh_vertices(graphics, next, unit);
            if (!shared_unit.id)
                return scene3d_fail(entry, native_gl_diagnostic(graphics));
            next.unit_vertices = shared_unit;
        }
        for (auto* mesh = live.consumers; mesh; mesh = mesh->geometry_next) {
            auto* binding = (Binding*)pool_alloc(build.lookup_pool, sizeof(Binding));
            if (!binding)
                return scene3d_fail(entry, "geometry binding staging allocation failed");
            *binding = {mesh, {}, mesh->program, bindings};
            bindings = binding;
            if (mesh->vertex_owner != live.unit_owner) {
                binding->vertices = scene3d_mesh_vertices(graphics, next, *mesh);
                if (!binding->vertices.id)
                    return scene3d_fail(entry, native_gl_diagnostic(graphics));
            }
            if (mesh->material->shader && !scene3d_same_vertex_inputs(live, next)) {
                binding->program = scene3d_shader_program(&build, mesh->material->shader, mesh->retained_data,
                    mesh->retained_data_count, next, mesh->material->branch_local, true);
                if (!binding->program.id)
                    return false;
            }
        }
        return true;
    }

    // swap owners and publish all the new bindings before the destructor releases the old ones.
    void publish(const Scene3dGeometry& live, bool reuse_indices) {
        if (vertex_buffer.id)
            scene3d_exchange_resource(live.vertex_owner->value, vertex_buffer);
        if (!reuse_indices)
            retired_index = live.index_binding;
        if (shared_unit.id)
            scene3d_exchange_resource(live.unit_owner->value, shared_unit);

        auto& stats = build.entry->stats;
        stats.patch_geometry_resources_retired += !!vertex_buffer.id + !!shared_unit.id;
        for (auto* binding = bindings; binding; binding = binding->next) {
            auto* mesh = binding->mesh;
            if (binding->vertices.id)
                scene3d_exchange_resource(mesh->vertex_owner->value, binding->vertices);
            mesh->vertices = mesh->vertex_owner->value;
            if (mesh->program.id != binding->program.id) {
                scene3d_use_shader(build.entry, binding->program);
                scene3d_drop_shader(build.entry, mesh->program);
                mesh->program = binding->program;
            }
            stats.patch_geometry_rebindings++;
            stats.patch_geometry_resources_retired += !!binding->vertices.id;
        }
        scene3d_commit_shaders(build.entry, build.staged_shaders);
        scene3d_retire_unused_shaders(build.entry);
        published = true;
    }
};

static void scene3d_link_revision(Scene3dProjection& projection, Scene3dSharedDefinition* asset) {
    asset->next_revision = projection.revisions;
    asset->previous_revision = &projection.revisions;
    if (projection.revisions)
        projection.revisions->previous_revision = &asset->next_revision;
    projection.revisions = asset;
}

static void scene3d_publish_revision(Scene3dProjection& projection, Scene3dSharedDefinition* asset, Pool*& revision) {
    if (asset->revision)
        mem_pool_destroy(asset->revision);
    else
        scene3d_link_revision(projection, asset);
    asset->revision = revision;
    revision = nullptr;
}

static Scene3dPatchResult scene3d_patch_shared_geometry(Scene3dEntry* entry, DomElement* root, DomElement* element,
                                                       Scene3dSharedDefinition* asset, uint32_t epoch) {
    auto& projection = entry->projection;
    if (!asset->geometry_source)
        return SCENE_PATCH_FALLBACK;
    for (int i = 0; i < SCENE_TOPOLOGY_COUNT; i++)
        if (i != SCENE_TRIANGLES && asset->geometries[i])
            return SCENE_PATCH_FALLBACK;

    auto* live = asset->geometries[SCENE_TRIANGLES];
    unsigned consumers = 0;
    if (live) {
        if (live->bone_index_count || live->morph_count)
            return SCENE_PATCH_FALLBACK;
        for (auto* mesh = live->consumers; mesh; mesh = mesh->geometry_next) {
            if (mesh->lod || mesh->gpu_particles || mesh->cpu_particles || mesh->bone_count)
                return SCENE_PATCH_FALLBACK;
            consumers++;
        }
    }

    auto* context = (MemContext*)root->doc->services.mem_ctx;
    struct StagingPools {
        Pool* revision;
        Pool* upload;
        ~StagingPools() {
            mem_pool_destroy(upload);
            mem_pool_destroy(revision);
        }
    } staged = {mem_pool_create(context, MEM_ROLE_RENDER, "scene3d.revision"),
                live ? mem_pool_create(context, MEM_ROLE_RENDER, "scene3d.geometry_upload") : nullptr};
    if (!staged.revision || (live && !staged.upload)) {
        scene3d_fail(entry, "geometry edit allocation failed");
        return SCENE_PATCH_REJECTED;
    }
    Scene3dDrawStorage storage = {};
    storage.pool = staged.revision;
    Scene3dBuild build = {};
    build.entry = entry;
    build.asset_storage = &storage;
    Scene3dDefinition definition = {};
    definition.source = element;
    auto* source = scene3d_geometry_source(&build, &definition);
    if (!source)
        return SCENE_PATCH_REJECTED;

    build.patching = true;
    build.lookup_pool = staged.upload;
    Scene3dGeometryBindingPatch binding_patch(build);
    Scene3dGeometry next = {};
    Scene3dVertex* vertices = nullptr;
    bool reuse_vertices = false, reuse_indices = false, rebind = false;
    if (live) {
        uint32_t* indices;
        storage.pool = staged.upload;
        if (!scene3d_pack_geometry(&build, source, SCENE_TRIANGLES, &next, vertices, indices)) {
            if (!entry->diagnostic[0])
                scene3d_fail(entry, "geometry upload staging allocation failed");
            return SCENE_PATCH_REJECTED;
        }
        if (next.bone_index_count || next.morph_count)
            return SCENE_PATCH_FALLBACK;
        const bool same_layout = scene3d_same_geometry_layout(*live, next);
        reuse_vertices = same_layout && next.vertex_hash == live->vertex_hash;
        reuse_indices = scene3d_same_indices(*live, next, *asset->geometry_source, indices);
        rebind = !same_layout || !reuse_indices;
        for (auto* mesh = live->consumers; mesh; mesh = mesh->geometry_next) {
            const auto* material = mesh->material;
            if (!scene3d_material_matches_geometry(entry, *material, next))
                return SCENE_PATCH_REJECTED;
            if (scene3d_transparent(material, live) != scene3d_transparent(material, &next) ||
                (rebind && !mesh->vertex_owner))
                return SCENE_PATCH_FALLBACK;
        }
        next.consumers = live->consumers;
        next.vertex_owner = live->vertex_owner;
        next.unit_owner = live->unit_owner;
        next.unit_users = live->unit_users;
        if (rebind) {
            if (!live->vertex_owner)
                return SCENE_PATCH_FALLBACK;
            if (!binding_patch.prepare(*live, next, vertices, indices, reuse_vertices, reuse_indices))
                return build.needs_compile ? SCENE_PATCH_FALLBACK : SCENE_PATCH_REJECTED;
        } else {
            next.vertices = live->vertices;
            next.indices = live->indices;
            next.index_binding = live->index_binding;
            next.unit_vertices = live->unit_vertices;
        }
    }

    if (epoch != root->doc->mutation_epoch)
        return SCENE_PATCH_FALLBACK;
    // this scope preserves the runtime declarations, bindings and authored poses.
    const bool upload = live && !reuse_vertices;
    // the scene owner issues one write to a compatible buffer after validation. Earlier draws
    // are ordered on the same context, and the presenter only borrows the rendered target.
    if (upload && !rebind && !native_gl_buffer_update(entry->graphics, live->vertices, vertices,
                                          next.vertex_stride * next.vertex_count)) {
        scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        return SCENE_PATCH_REJECTED;
    }
    if (rebind) {
        if (!scene3d_commit_indices(build))
            return SCENE_PATCH_REJECTED;
        binding_patch.publish(*live, reuse_indices);
    }
    if (live)
        *live = next;

    scene3d_publish_revision(projection, asset, staged.revision);
    asset->geometry_source = source;
    entry->stats.projection_patches++;
    entry->stats.patch_geometry_edits++;
    entry->stats.patch_geometry_consumers += consumers;
    entry->stats.patch_geometry_uploads += upload;
    return SCENE_PATCH_ASSET;
}

struct Scene3dMaterialPatch {
    struct Binding {
        Scene3dMesh* mesh;
        NativeGlResource program;
        Binding* next;
    };
    Scene3dBuild build = {};
    Scene3dDrawStorage revision = {};
    Scene3dInlineTexture inline_texture = {};
    Scene3dResourceSlot* borrowed_inline = nullptr;
    Scene3dLights lights = {};
    Binding* bindings = nullptr;
    unsigned consumers = 0;
    const size_t old_program_count;
    bool published = false;

    Scene3dMaterialPatch(Scene3dEntry* entry, DomElement* root, UiContext* ui)
        : old_program_count(entry->shader_program_count) {
        auto* context = (MemContext*)root->doc->services.mem_ctx;
        build.entry = entry;
        build.root = root;
        build.ui = ui;
        build.patching = true;
        build.lookup_pool = mem_pool_create(context, MEM_ROLE_RENDER, "scene3d.material_staging");
        revision.pool = mem_pool_create(context, MEM_ROLE_RENDER, "scene3d.material_revision");
        build.asset_storage = &revision;
    }

    ~Scene3dMaterialPatch() {
        auto* entry = build.entry;
        if (!published)
            while (entry->shader_program_count > old_program_count)
                native_gl_release(entry->graphics, entry->shader_programs[--entry->shader_program_count].program);
        if (build.staged_assets)
            scene3d_asset_batch_destroy(entry->graphics, build.staged_assets);
        if (inline_texture.slot != borrowed_inline)
            scene3d_release_inline_texture(entry, inline_texture.slot, false);
        native_gl_release(entry->graphics, lights.texture);
        if (lights.upload)
            pool_free(entry->projection.pool, lights.upload);
        mem_pool_destroy(revision.pool);
        mem_pool_destroy(build.lookup_pool);
    }

    bool prepare(DomElement* source, const Scene3dMaterial& live, Scene3dMaterial** result) {
        auto* entry = build.entry;
        if (!revision.pool || !build.lookup_pool || !build.by_id.init(8))
            return scene3d_fail(entry, "material staging allocation failed");
        Scene3dDefinition definition = {};
        definition.source = source;
        definition.inline_texture = &inline_texture;
        definition.reuse_inline_texture = &live.inline_texture;
        borrowed_inline = live.inline_texture.slot;
        auto* next = scene3d_build_material(&build, &definition);
        if (!next)
            return false;
        if (next->shader && (!scene3d_refresh_uniforms(entry, source, next->shader->uniforms,
                                   next->shader->uniform_count) || !scene3d_material_values(entry, source, next)))
            return false;
        if (next->transmission && next->depth_only)
            return scene3d_fail(entry, "transmission requires color output");
        if (next->transmission != live.transmission && live.consumers) {
            build.needs_compile = true;
            return false;
        }
        bool needs_lights = false;
        for (auto* mesh = live.consumers; mesh; mesh = mesh->material_next) {
            auto* geometry = mesh->geometry;
            if (mesh->gpu_particles || mesh->cpu_particles || mesh->lod) {
                build.needs_compile = true;
                return false;
            }
            if (geometry->topology != SCENE_TRIANGLES &&
                (next->lambert || next->standard || next->shader || next->depth_only))
                return scene3d_fail(entry, "drawables require basic color without deformation");
            if (next->shader && (geometry->morph_count || geometry->bone_index_count))
                return scene3d_fail(entry, "shader materials cannot draw skinned or morphed geometry");
            if (!scene3d_material_matches_geometry(entry, *next, *geometry))
                return false;

            // host and shader draws partition authored instance matrices differently.
            const bool changes_instance_partition = (!!next->shader != !!live.shader) ||
                (!next->shader && scene3d_transparent(&live, geometry) != scene3d_transparent(next, geometry));
            if (changes_instance_partition) {
                auto* node = dom_node_ref_validate(build.root->doc, mesh->pose->source);
                auto* authored = node && node->is_element() ? node->as_element() : nullptr;
                if (!authored || scene3d_present(authored, "instances") ||
                    scene3d_present(authored, "instance-count") || scene3d_present(authored, "instance-data")) {
                    build.needs_compile = true;
                    return false;
                }
            }

            auto* binding = (Binding*)pool_alloc(build.lookup_pool, sizeof(Binding));
            if (!binding)
                return scene3d_fail(entry, "material binding staging allocation failed");
            *binding = {mesh, {}, bindings};
            bindings = binding;
            if (next->shader) {
                binding->program = scene3d_shader_program(&build, next->shader, mesh->retained_data,
                    mesh->retained_data_count, *geometry, false);
                if (!binding->program.id)
                    return false;
            }
            needs_lights |= next->standard && (mesh->layer == SCENE_LAYER_SCENE || mesh->layer == SCENE_LAYER_PICTURE);
            consumers++;
        }
        auto& resident_lights = entry->projection.lights;
        if (needs_lights && !resident_lights.texture.id) {
            lights = resident_lights;
            lights.texture_rows = 0;
            lights.upload = nullptr;
            lights.upload_capacity = 0;
            if (!scene3d_upload_lights(entry, &lights))
                return false;
        }
        *result = next;
        return true;
    }

    void publish(Scene3dSharedDefinition* asset, const Scene3dMaterial& next) {
        auto* entry = build.entry;
        auto& projection = entry->projection;
        entry->stats.patch_shared_resources_acquired += scene3d_commit_asset_batch(build);
        scene3d_commit_shaders(entry, build.staged_shaders);
        for (size_t i = old_program_count; i < entry->shader_program_count; i++)
            entry->shader_programs[i].retire_when_unused = true;
        for (auto* binding = bindings; binding; binding = binding->next) {
            auto* mesh = binding->mesh;
            if (mesh->program.id != binding->program.id) {
                scene3d_use_shader(entry, binding->program);
                scene3d_drop_shader(entry, mesh->program, true);
                mesh->program = binding->program;
            }
        }

        auto* live = asset->material;
        auto* draws = live->consumers;
        auto* old_inline = live->inline_texture.slot;
        scene3d_unlink_material_textures(entry, live);
        *live = next;
        live->consumers = draws;
        scene3d_link_material_textures(live);
        if (old_inline != inline_texture.slot) {
            if (inline_texture.slot) {
                projection.texture_count++;
                entry->stats.patch_material_inline_texture_uploads++;
            }
            scene3d_release_inline_texture(entry, old_inline, true);
        }
        inline_texture = {};
        scene3d_publish_revision(projection, asset, revision.pool);
        if (lights.texture.id) {
            if (projection.lights.upload)
                pool_free(projection.pool, projection.lights.upload);
            projection.lights = lights;
            lights = {};
        }
        scene3d_retire_unused_shaders(entry);
        entry->stats.patch_material_consumers += consumers;
        entry->stats.patch_material_edits++;
        entry->stats.projection_patches++;
        published = true;
    }
};

static Scene3dPatchResult scene3d_patch_shared_material(Scene3dEntry* entry, DomElement* root, UiContext* ui,
                                                       DomElement* element, Scene3dSharedDefinition* asset, uint32_t epoch) {
    if (!asset->material || scene3d_animation_targets(entry->animation, asset->source))
        return SCENE_PATCH_FALLBACK;
    DomNodeValidationScope owners(root->doc);
    Scene3dMaterialPatch patch(entry, root, ui);
    Scene3dMaterial* next = nullptr;
    if (!patch.prepare(element, *asset->material, &next)) {
        if (patch.build.needs_compile)
            return SCENE_PATCH_FALLBACK;
        if (!entry->diagnostic[0])
            scene3d_fail(entry, "material replacement validation failed");
        return SCENE_PATCH_REJECTED;
    }
    if (epoch != root->doc->mutation_epoch)
        return SCENE_PATCH_FALLBACK;
    patch.publish(asset, *next);
    return SCENE_PATCH_ASSET;
}

struct Scene3dTexturePatch {
    struct Texture {
        Scene3dSharedDefinition* asset;
        const char* name;
        Scene3dDefinition replacement;
        NativeGlResource bindings[2];
        Scene3dTextureCoordinates uv;
        uint64_t upload_key;
        bool coordinates_read;
        Texture* next;
    };
    struct TextureRef {
        Scene3dTextureState* state;
        Texture* edit;
    };
    struct Material {
        Scene3dMaterial* live;
        Scene3dMaterial next;
        Material* previous;
    };
    TypedHashMap<TextureRef, HashMapPointerMemberKeyOps<TextureRef, &TextureRef::state>> by_texture = {};
    Scene3dMaterialEdits prepared = {};
    const Scene3dBranchPatch& transaction;
    Scene3dBuild build = {};
    Scene3dDrawStorage staging = {};
    Texture* textures = nullptr;
    Texture** texture_tail = &textures;
    Material* materials = nullptr;
    bool capture = false;

    Scene3dTexturePatch(Scene3dEntry* entry, DomElement* root, UiContext* ui, const Scene3dBranchPatch& transaction)
        : transaction(transaction) {
        build.entry = entry;
        build.root = root;
        build.ui = ui;
        build.patching = true;
    }

    ~Scene3dTexturePatch() {
        prepared.destroy();
        by_texture.destroy();
        scene3d_draw_storage_destroy(build.entry->graphics, &staging);
    }

    bool init(unsigned count) {
        if (!count)
            return true;
        auto* context = (MemContext*)build.root->doc->services.mem_ctx;
        staging.pool = mem_pool_create(context, MEM_ROLE_RENDER, "scene3d.texture_staging");
        return (staging.pool && by_texture.init(count) && prepared.init(count)) ||
               scene3d_fail(build.entry, "texture staging allocation failed");
    }

    bool prepare_material(Scene3dMaterial* live) {
        auto* entry = build.entry;
        const Scene3dMaterialEditRef key = {live->source.address, nullptr, nullptr};
        if (prepared.get(key))
            return true;
        auto* edit = (Material*)pool_alloc(staging.pool, sizeof(Material));
        if (!edit)
            return scene3d_fail(entry, "texture material staging allocation failed");
        *edit = {live, *live, materials};
        materials = edit;
        auto& next = edit->next;
        prepared.set({key.source, live, &next});
        if (prepared.oom())
            return scene3d_fail(entry, "texture material index allocation failed");
        next.texture_hash = HASH_FNV1A_64_OFFSET_BASIS;
        next.required_uvs = 0;
        for (auto* input = next.textures; input; input = input->next_input) {
            const auto* changed = input->texture ? by_texture.get({input->texture, nullptr}) : nullptr;
            auto* texture = changed ? changed->edit : nullptr;
            const uint64_t hash = texture ? texture->replacement.texture_hash : input->hash;
            next.texture_hash = hash_fnv1a_64_extend(next.texture_hash, &hash, sizeof(hash));
            if (input->uniform)
                continue;
            if (!texture) {
                next.required_uvs |= input->uv_requirement;
                continue;
            }
            if (!texture->coordinates_read) {
                if (!scene3d_map_coordinates(entry, texture->replacement.source, &texture->uv))
                    return false;
                texture->coordinates_read = true;
            }
            const unsigned slot = input->slot;
            next.maps[slot] = texture->bindings[input->srgb];
            scene3d_set_map_coordinates(&next, slot, texture->uv);
            if (slot == SCENE_MAP_BASE) {
                next.source_transparent = next.authored_transparent || texture->replacement.texture_alpha;
                next.transparent = !next.force_opaque && (next.source_transparent || next.color[3] < 1);
                if (next.depth_only && next.transparent)
                    return scene3d_fail(entry, "depth-only material must be opaque");
            }
        }
        for (auto* mesh = live->consumers; mesh; mesh = mesh->material_next) {
            if (!transaction.retains(mesh))
                continue;
            if (!scene3d_material_matches_geometry(entry, next, *mesh->geometry))
                return false;
            capture |= mesh->layer == SCENE_LAYER_ENVIRONMENT;
            if (scene3d_transparent(live, mesh->geometry) == scene3d_transparent(&next, mesh->geometry))
                continue;
            // A change in pass classification can split or merge authored instance batches.
            auto* node = dom_node_ref_validate(build.root->doc, mesh->pose->source);
            if (!node || !node->is_element() || scene3d_present(node->as_element(), "instances") ||
                mesh->gpu_particles || mesh->cpu_particles || mesh->lod)
                build.needs_compile = true;
        }
        return true;
    }

    bool stage_texture(Scene3dSharedDefinition* asset, DomElement* source, const char* name) {
        auto* state = asset->texture_state;
        auto* texture = (Texture*)pool_alloc(staging.pool, sizeof(Texture));
        if (!texture)
            return scene3d_fail(build.entry, "texture replacement allocation failed");
        *texture = {};
        texture->asset = asset;
        texture->name = name;
        *texture_tail = texture;
        texture_tail = &texture->next;
        by_texture.set({state, texture});
        if (by_texture.oom())
            return scene3d_fail(build.entry, "texture replacement index allocation failed");
        auto& replacement = texture->replacement;
        replacement.source = source;
        replacement.texture_state = state;
        replacement.texture_staging = &staging;
        const auto& live = *asset;
        unsigned spaces = 0;
        for (auto* use = state->users; use; use = use->next_user) {
            if (!transaction.retains(use->material))
                continue;
            if (!use->material) {
                spaces |= 1u << use->srgb;
                continue;
            }
            for (auto* input = use->material->textures; input; input = input->next_input)
                if (input->texture == state)
                    spaces |= 1u << input->srgb;
        }
        texture->upload_key = scene3d_texture_upload_key(replacement.source);
        replacement.reuse_texture_variants = texture->upload_key == state->upload_key;
        if (replacement.reuse_texture_variants) {
            replacement.texture_hash = live.texture_hash;
            replacement.texture_alpha = live.texture_alpha;
        }
        for (unsigned i = 0; i < 2; i++) {
            if (!(spaces & (1u << i)))
                continue;
            texture->bindings[i] = scene3d_texture(&build, &replacement, i != 0);
            if (!texture->bindings[i].id)
                return false;
        }
        return true;
    }

    bool prepare_materials() {
        for (auto* texture = textures; texture; texture = texture->next)
            for (auto* use = texture->asset->texture_state->users; use; use = use->next_user)
                if (use->material && transaction.retains(use->material) && !prepare_material(use->material))
                    return false;
        return true;
    }

    bool stage_bindings(Scene3dBuild& prospective) {
        if (!textures)
            return true;
        prospective.material_edits = &prepared;
        for (auto* texture = textures; texture; texture = texture->next) {
            auto& definition = texture->replacement;
            prospective.by_id.set({texture->name, definition.source, &definition});
        }
        return !prospective.by_id.oom() || scene3d_fail(build.entry, "texture binding index allocation failed");
    }

    bool validate_unused() {
        // Entering materials choose the first color space before empty declarations use the default.
        for (auto* texture = textures; texture; texture = texture->next) {
            auto& definition = texture->replacement;
            if (definition.texture.id || definition.linear_texture.id)
                continue;
            if (definition.reuse_texture_variants) {
                bool srgb = true;
                if (!scene3d_texture_space(build.entry, definition.source, &srgb))
                    return false;
                continue;
            }
            if (!scene3d_texture(&build, &definition).id)
                return false;
            // A validated declaration keeps its source metadata until a binding requests an upload.
            for (auto* slot : definition.staged_variants)
                if (slot) {
                    native_gl_release(build.entry->graphics, slot->value);
                    slot->value = {};
                }
            definition.texture = definition.linear_texture = {};
        }
        return true;
    }

    void publish_bindings(const Texture& texture) {
        auto* entry = build.entry;
        auto* state = texture.asset->texture_state;
        for (auto* use = state->users; use; use = use->next_user) {
            if (use->material) {
                const auto* edit = prepared.get({use->material->source.address, nullptr, nullptr});
                if (!edit || edit->live != use->material)
                    continue; // entering materials already hold their staged inputs
            }
            auto* input = use->material ? use->material->textures : use;
            for (; input; input = input->next_input) {
                if (input->texture != state)
                    continue;
                input->hash = texture.replacement.texture_hash;
                const auto bound = texture.bindings[input->srgb];
                const bool effective_srgb = bound.id == texture.replacement.texture.id;
                if (effective_srgb != input->variant_srgb) {
                    state->variant_leases[effective_srgb]++;
                    scene3d_drop_texture_lease(entry, input);
                    input->variant_srgb = effective_srgb;
                }
                if (input->uniform)
                    input->uniform->texture = bound;
                else
                    input->uv_requirement = input->slot == SCENE_MAP_MTOON_MATCAP ? 0 : texture.uv.requirement;
                entry->stats.patch_texture_bindings++;
            }
        }
    }

    void publish_asset(Texture& texture) {
        auto* entry = build.entry;
        auto& projection = entry->projection;
        auto* state = texture.asset->texture_state;
        auto& replacement = texture.replacement;
        const NativeGlResource variants[] = {replacement.linear_texture, replacement.texture};
        for (unsigned i = 0; i < 2; i++) {
            auto& live = state->variants[i];
            if (live.id == variants[i].id)
                continue;
            if (scene3d_release_texture_variant(entry, state, i))
                entry->stats.patch_texture_resources_retired++;
            live = variants[i];
            if (auto* next = replacement.staged_variants[i]) {
                next->value = {};
                projection.texture_count++;
            }
        }
        state->upload_key = texture.upload_key;
        scene3d_copy_asset(texture.asset, replacement);
        texture.asset->source = dom_node_ref(replacement.source);
        entry->stats.patch_texture_edits++;
    }

    void publish() {
        auto* entry = build.entry;
        for (auto* edit = materials; edit; edit = edit->previous) {
            auto* consumers = edit->live->consumers;
            *edit->live = edit->next;
            edit->live->consumers = consumers;
            entry->stats.patch_texture_materials++;
        }
        for (auto* texture = textures; texture; texture = texture->next)
            publish_bindings(*texture);
        // The batch's bindings all switch before any of the displaced variants retire.
        for (auto* texture = textures; texture; texture = texture->next)
            publish_asset(*texture);
        if (capture && !entry->projection.environment_imaged)
            entry->environment_key = 0;
    }
};

struct Scene3dAssetNamespace {
    Scene3dEntry* entry;
    Scene3dSharedAssetEdits& edits;
    Scene3dBranchPatch& transaction;
    Scene3dBranchPatch* branches;
    Scene3dIdMap entering = {}, leaving = {}, replacement = {};
    size_t id_limit = 0;
    bool committed = false;
    bool retired_material_shader = false;

    Scene3dAssetNamespace(Scene3dEntry* entry, Scene3dSharedAssetEdits& edits,
                          Scene3dBranchPatch& transaction, bool with_branches)
        : entry(entry), edits(edits), transaction(transaction), branches(with_branches ? &transaction : nullptr) {}

    ~Scene3dAssetNamespace() {
        entering.destroy();
        leaving.destroy();
        replacement.destroy();
        if (committed)
            return;
        auto* pool = entry->projection.pool;
        for (int i = 0; i < edits.count; i++) {
            auto& member = edits.members[i];
            if (member.staged_name)
                pool_free(pool, (void*)member.staged_name);
            scene3d_release_inline_texture(entry, member.inline_texture.slot, false);
            if (member.created) {
                if (member.asset->texture_state)
                    pool_free(pool, member.asset->texture_state);
                if (member.asset->material)
                    pool_free(pool, member.asset->material);
                mem_pool_destroy(member.asset->revision);
                pool_free(pool, member.asset);
            }
        }
    }

    Scene3dPatchResult read_names() {
        for (int i = 0; i < edits.count; i++) {
            auto& member = edits.members[i];
            if (!member.source)
                continue;
            if (!scene3d_read_definition_id(entry, member.source, member.name))
                return SCENE_PATCH_REJECTED;
            if (!member.name[0])
                return SCENE_PATCH_FALLBACK;
        }
        return SCENE_PATCH_ASSET;
    }

    bool collect() {
        if (!entering.init(edits.count) || !leaving.init(edits.count))
            return scene3d_fail(entry, "resource namespace allocation failed");
        for (int i = 0; i < edits.count; i++)
            if (auto* asset = edits.members[i].previous_asset()) {
                leaving.set({asset->name, asset});
                if (leaving.oom())
                    return scene3d_fail(entry, "resource namespace allocation failed");
            }

        auto& projection = entry->projection;
        for (int i = 0; i < edits.count; i++) {
            auto& member = edits.members[i];
            if (!member.source)
                continue;
            const Scene3dIdRef key = {member.name, nullptr};
            const auto* existing = branches && branches->leaving.get(key) ? nullptr : projection.ids.get(key);
            if (entering.get(key) || (existing && !leaving.get(key)))
                return scene3d_fail(entry, "duplicate scene ID");
            entering.set(key);
            if (entering.oom())
                return scene3d_fail(entry, "resource namespace allocation failed");
            if (existing && member.kind == SCENE_ASSET_TEXTURE && existing->asset->kind == SCENE_ASSET_TEXTURE) {
                member.asset = existing->asset;
                leaving.erase(key);
            }
        }
        return true;
    }

    bool has_surviving_users(const Scene3dSharedDefinition* asset) const {
        if (asset->kind == SCENE_ASSET_TEXTURE) {
            for (auto* user = asset->texture_state->users; user; user = user->next_user)
                if (transaction.retains(user->material))
                    return true;
        } else if (asset->kind == SCENE_ASSET_MATERIAL) {
            for (auto* mesh = asset->material->consumers; mesh; mesh = mesh->material_next)
                if (transaction.retains(mesh))
                    return true;
        } else {
            for (auto* geometry : asset->geometries)
                for (auto* mesh = geometry ? geometry->consumers : nullptr; mesh; mesh = mesh->geometry_next)
                    if (transaction.retains(mesh))
                        return true;
        }
        return false;
    }

    Scene3dPatchResult validate_removals() {
        size_t cursor = 0;
        Scene3dIdRef* id;
        while (leaving.next(&cursor, &id)) {
            if (!id->asset || !has_surviving_users(id->asset))
                continue;
            const auto kind = id->asset->kind;
            const auto* successor = entering.get(*id);
            if ((successor && successor->asset->kind == kind) ||
                (!successor && branches && branches->entering.get(*id)))
                return SCENE_PATCH_FALLBACK; // a surviving draw would need to rebind to the successor
            scene3d_fail(entry, kind == SCENE_ASSET_TEXTURE ? "missing texture reference"
                             : kind == SCENE_ASSET_MATERIAL ? "missing material reference"
                             : "missing geometry reference");
            return SCENE_PATCH_REJECTED;
        }
        return SCENE_PATCH_ASSET;
    }

    bool prepare() {
        auto& projection = entry->projection;
        auto* pool = projection.pool;
        // A node renamed into a new name can keep its owner if its old name has no successor.
        for (int i = 0; i < edits.count; i++) {
            auto& member = edits.members[i];
            if (member.kind != SCENE_ASSET_TEXTURE || !member.source || member.asset)
                continue;
            if (auto* previous = member.previous_asset()) {
                auto* retiring = leaving.get({previous->name, nullptr});
                if (retiring && !has_surviving_users(previous)) {
                    member.asset = previous;
                    retiring->asset = nullptr; // the name leaves while the owner stays
                }
            }
        }
        hashmap_clear(entering.raw(), false);
        for (int i = 0; i < edits.count; i++) {
            auto& member = edits.members[i];
            if (!member.source)
                continue;
            if (member.asset && !strcmp(member.asset->name, member.name))
                continue;
            member.staged_name = pool_strdup(pool, member.name);
            if (!member.staged_name)
                return scene3d_fail(entry, "resource ID allocation failed");
            if (!member.asset) {
                member.asset = (Scene3dSharedDefinition*)pool_calloc(pool, sizeof(Scene3dSharedDefinition));
                if (!member.asset)
                    return scene3d_fail(entry, "resource definition allocation failed");
                member.created = true;
                member.asset->kind = member.kind;
                if (member.kind == SCENE_ASSET_TEXTURE) {
                    member.asset->texture_state = (Scene3dTextureState*)pool_calloc(pool, sizeof(Scene3dTextureState));
                    if (!member.asset->texture_state)
                        return scene3d_fail(entry, "texture ownership allocation failed");
                }
            }
            entering.set({member.staged_name, member.asset});
            if (entering.oom())
                return scene3d_fail(entry, "resource namespace allocation failed");
        }

        if (!branches && (int64_t)projection.definition_count + edits.definition_delta > SCENE3D_NODE_LIMIT)
            return scene3d_fail(entry, "scene hierarchy quota exceeded");
        if (!edits.stage_blocks(pool))
            return scene3d_fail(entry, "resource fingerprint staging allocation failed");

        if (branches)
            return true; // the branch transaction prepares the combined namespace
        const size_t final_ids = projection.ids.count() - leaving.count() + entering.count();
        if (final_ids <= projection.id_limit)
            return true;
        if (!scene3d_id_map_init(&replacement, final_ids, &id_limit))
            return scene3d_fail(entry, "resource namespace allocation failed");
        size_t cursor = 0;
        Scene3dIdRef* old;
        while (projection.ids.next(&cursor, &old))
            if (!leaving.get(*old))
                replacement.set(*old);
        cursor = 0;
        while (entering.next(&cursor, &old))
            replacement.set(*old);
        return !replacement.oom() || scene3d_fail(entry, "resource namespace allocation failed");
    }

    Scene3dPatchResult stage(DomElement* root) {
        const auto ids = read_names();
        if (ids != SCENE_PATCH_ASSET)
            return ids;
        if (!collect())
            return SCENE_PATCH_REJECTED;
        if (!transaction.index_retiring_resource_materials(leaving)) {
            scene3d_fail(entry, "resource dependency staging allocation failed");
            return SCENE_PATCH_REJECTED;
        }
        if (!prepare())
            return SCENE_PATCH_REJECTED;
        if (branches && !branches->stage_definitions(root, &entering, &leaving, edits.definition_delta))
            return entry->diagnostic[0] ? SCENE_PATCH_REJECTED : SCENE_PATCH_FALLBACK;
        return validate_removals();
    }

    void retire(Scene3dSharedDefinition* asset) {
        auto& projection = entry->projection;
        if (auto* state = asset->texture_state) {
            scene3d_unqueue_texture_retirement(state);
            *state->previous = state->next;
            if (state->next)
                state->next->previous = state->previous;
            for (unsigned variant = 0; variant < 2; variant++)
                if (scene3d_release_texture_variant(entry, state, variant))
                    entry->stats.patch_texture_resources_retired++;
            pool_free(projection.pool, state);
            entry->stats.patch_texture_removed++;
        } else if (auto* material = asset->material) {
            scene3d_unlink_material_textures(entry, material);
            scene3d_release_inline_texture(entry, material->inline_texture.slot, true);
            if (auto* shader = material->shader) {
                for (unsigned i = 0; i < shader->validated_program_count; i++)
                    if (auto* program = scene3d_find_shader(entry, shader->validated_programs[i]))
                        program->retire_when_unused = true;
                retired_material_shader = true;
            }
            pool_free(projection.pool, material);
            entry->stats.patch_material_removed++;
        } else {
            for (auto* geometry : asset->geometries) {
                if (!geometry)
                    continue;
                auto* slot = geometry->vertex_owner;
                auto* vertex_batch = slot->batch;
                Scene3dAssetBatch* unit_batch = nullptr;
                if (auto* unit = geometry->unit_owner) {
                    unit_batch = unit->batch;
                    scene3d_unlink_asset_slot(projection.pool, unit);
                }
                native_gl_release(entry->graphics, slot->value);
                entry->stats.patch_geometry_resources_retired +=
                    !!slot->value.id + scene3d_release_index(entry, geometry->index_binding);
                scene3d_unlink_asset_slot(projection.pool, slot);
                pool_free(vertex_batch ? vertex_batch->storage.pool : projection.pool, geometry);
                projection.geometry_count--;
                if (vertex_batch)
                    vertex_batch->storage.geometry_count--;
                scene3d_retire_empty_asset_batch(entry->graphics, vertex_batch);
                if (unit_batch != vertex_batch)
                    scene3d_retire_empty_asset_batch(entry->graphics, unit_batch);
            }
            entry->stats.patch_geometry_removed++;
        }
        if (asset->revision) {
            *asset->previous_revision = asset->next_revision;
            if (asset->next_revision)
                asset->next_revision->previous_revision = asset->previous_revision;
            mem_pool_destroy(asset->revision);
        }
        pool_free(projection.pool, (void*)asset->name);
        pool_free(projection.pool, asset);
    }

    void publish(Scene3dSourceScan& scan) {
        auto& projection = entry->projection;
        size_t cursor = 0;
        Scene3dIdRef* id;
        if (!branches && replacement.initialized()) {
            projection.ids.destroy();
            projection.ids = replacement;
            projection.id_limit = id_limit;
            replacement = {};
        } else if (!branches) {
            while (leaving.next(&cursor, &id))
                projection.ids.erase(*id);
            cursor = 0;
            while (entering.next(&cursor, &id))
                projection.ids.set(*id);
        }
        for (int i = 0; i < edits.count; i++) {
            auto& member = edits.members[i];
            if (!member.source)
                continue;
            auto* asset = member.asset;
            if (member.current)
                member.current->asset = asset;
            if (member.child_output)
                *member.child_output = asset;
            if (!member.staged_name)
                continue;
            if (asset->kind == SCENE_ASSET_GEOMETRY) {
                scene3d_link_revision(projection, asset);
                entry->stats.patch_geometry_added++;
            } else if (asset->kind == SCENE_ASSET_MATERIAL) {
                scene3d_link_revision(projection, asset);
                scene3d_link_material_textures(asset->material);
                if (member.inline_texture.slot) {
                    projection.texture_count++;
                    entry->stats.patch_material_inline_texture_uploads++;
                }
                entry->stats.patch_material_added++;
            } else if (member.created) {
                scene3d_link_named_texture(projection, asset->texture_state);
                entry->stats.patch_texture_added++;
            } else {
                pool_free(projection.pool, (void*)asset->name);
                entry->stats.patch_texture_renamed++;
            }
            asset->name = member.staged_name;
        }
        edits.publish_blocks(projection, branches != nullptr);
        scan.publish(&projection);

        // departing draws may have queued an array owned by a leaving declaration.
        scene3d_drain_unit_bindings(entry);
        cursor = 0;
        // departing materials unlink their inputs before texture states are destroyed.
        while (leaving.next(&cursor, &id)) {
            if (!id->asset || id->asset->kind == SCENE_ASSET_TEXTURE)
                continue;
            retire(id->asset);
            id->asset = nullptr;
        }
        cursor = 0;
        while (leaving.next(&cursor, &id))
            if (id->asset && id->asset->kind == SCENE_ASSET_TEXTURE)
                retire(id->asset);
        if (retired_material_shader)
            scene3d_retire_unused_shaders(entry);
        committed = true;
    }
};

static Scene3dPatchResult scene3d_patch_resource_namespace(Scene3dEntry* entry, DomElement* root, UiContext* ui,
                                                           Scene3dSharedAssetEdits& edits, Scene3dSourceScan& scan,
                                                           Scene3dBranchPatch& transaction, bool with_branches,
                                                           unsigned texture_updates) {
    if (!edits.count && !with_branches) {
        scan.publish(&entry->projection);
        entry->stats.projection_patches++;
        return SCENE_PATCH_ASSET;
    }
    auto* context = (MemContext*)root->doc->services.mem_ctx;
    Scene3dAssetNamespace names(entry, edits, transaction, with_branches);
    const auto namespace_result = names.stage(root);
    if (namespace_result != SCENE_PATCH_ASSET)
        return namespace_result;
    if (!transaction.prepare_draw_build(root, ui)) {
        scene3d_fail(entry, "resource binding staging allocation failed");
        return SCENE_PATCH_REJECTED;
    }

    auto& build = transaction.build;
    if (!with_branches) {
        build.entering = &names.entering;
        build.leaving = &names.leaving;
    }
    Scene3dTexturePatch textures(entry, root, ui, transaction);
    if (!textures.init(texture_updates))
        return SCENE_PATCH_REJECTED;
    for (int i = 0; i < edits.count; i++) {
        auto& member = edits.members[i];
        if (member.source && member.kind == SCENE_ASSET_TEXTURE &&
            !textures.stage_texture(member.asset, member.source, member.name)) {
            if (!entry->diagnostic[0])
                scene3d_fail(entry, "texture replacement validation failed");
            return SCENE_PATCH_REJECTED;
        }
    }
    if (!textures.prepare_materials() || !textures.stage_bindings(build))
        return SCENE_PATCH_REJECTED;
    if (textures.build.needs_compile)
        return SCENE_PATCH_FALLBACK;

    Scene3dDrawStorage storage = {};
    for (int i = 0; i < edits.count; i++) {
        auto& member = edits.members[i];
        if (!member.source || member.kind == SCENE_ASSET_TEXTURE)
            continue;
        auto* asset = member.asset;
        asset->source = dom_node_ref(member.source);
        asset->revision = mem_pool_create(context, MEM_ROLE_RENDER, "scene3d.resource_revision");
        if (!asset->revision) {
            scene3d_fail(entry, "resource revision allocation failed");
            return SCENE_PATCH_REJECTED;
        }
        auto* definition = (Scene3dDefinition*)pool_calloc(build.lookup_pool, sizeof(Scene3dDefinition));
        if (!definition) {
            scene3d_fail(entry, "resource binding staging allocation failed");
            return SCENE_PATCH_REJECTED;
        }
        definition->source = member.source;
        storage.pool = asset->revision;
        build.asset_storage = &storage;
        if (asset->kind == SCENE_ASSET_GEOMETRY) {
            asset->geometry_source = scene3d_geometry_source(&build, definition);
            if (!asset->geometry_source)
                return SCENE_PATCH_REJECTED;
        } else {
            definition->inline_texture = &member.inline_texture;
            auto* parsed = scene3d_build_material(&build, definition);
            if (!parsed) {
                if (build.needs_compile)
                    return SCENE_PATCH_FALLBACK;
                if (!entry->diagnostic[0])
                    scene3d_fail(entry, "material admission failed");
                return SCENE_PATCH_REJECTED;
            }
            // the binding record survives later revisions of its material values.
            asset->material = (Scene3dMaterial*)pool_alloc(entry->projection.pool, sizeof(Scene3dMaterial));
            if (!asset->material) {
                scene3d_fail(entry, "material binding allocation failed");
                return SCENE_PATCH_REJECTED;
            }
            *asset->material = *parsed;
            pool_free(storage.pool, parsed);
            definition->material = asset->material;
        }
        build.asset_storage = nullptr;
        if (!transaction.added)
            continue;
        definition->resident = asset;
        definition->next_borrow = build.borrowed;
        build.borrowed = definition;
        build.by_id.set({member.staged_name, member.source, definition});
        if (build.by_id.oom()) {
            scene3d_fail(entry, "resource binding index allocation failed");
            return SCENE_PATCH_REJECTED;
        }
    }

    if (with_branches) {
        if (!scene3d_prepare_services(entry, root, !ui->export_native_graphics))
            return SCENE_PATCH_REJECTED;
        if (!transaction.stage_draws(root, ui))
            return entry->diagnostic[0] && !build.needs_compile ? SCENE_PATCH_REJECTED : SCENE_PATCH_FALLBACK;
    }
    if (!textures.validate_unused()) {
        if (!entry->diagnostic[0])
            scene3d_fail(entry, "texture replacement validation failed");
        return SCENE_PATCH_REJECTED;
    }
    if (scan.epoch != root->doc->mutation_epoch)
        return SCENE_PATCH_FALLBACK;
    if (with_branches) {
        if (!transaction.commit())
            return entry->diagnostic[0] ? SCENE_PATCH_REJECTED : SCENE_PATCH_FALLBACK;
        transaction.record_stats();
    } else {
        transaction.commit_shared_assets();
        entry->stats.patch_shared_resources_acquired += transaction.shared_acquired;
    }
    textures.publish();
    names.publish(scan);
    entry->stats.projection_patches++;
    return with_branches ? SCENE_PATCH_APPLIED : SCENE_PATCH_ASSET;
}

static void scene3d_match_isolated_replacement(DomDocument* document, Scene3dSharedAssetEdits& edits) {
    auto* first = &edits.members[0];
    auto* second = &edits.members[1];
    auto* incoming = first->current ? first : second;
    auto* outgoing = first->current ? second : first;
    if (!incoming->current || incoming->previous || outgoing->current || !outgoing->previous)
        return;
    const auto* asset = outgoing->previous_asset();
    if (!asset || (asset->kind != SCENE_ASSET_GEOMETRY && asset->kind != SCENE_ASSET_MATERIAL))
        return;
    auto* node = dom_node_ref_validate(document, incoming->current->source);
    auto* element = node ? node->as_element() : nullptr;
    const char* id = element ? scene3d_text(element, "id") : nullptr;
    if (!id || strcmp(id, asset->name) || scene3d_asset_kind(element->local_name()) != asset->kind)
        return;
    // pair the old and new definitions by name after membership validation.
    incoming->previous = outgoing->previous;
    edits.members[0] = *incoming;
    edits.count = 1;
}

static Scene3dPatchResult scene3d_patch_shared_asset(Scene3dEntry* entry, DomElement* root, UiContext* ui,
                                                    Scene3dSourceScan& scan, bool with_branches = false) {
    auto& projection = entry->projection;
    if (with_branches && projection.pose_binding != SCENE_POSE_NONE)
        return SCENE_PATCH_FALLBACK;
    Scene3dSharedAssetEdits edits;
    if (!edits.read(projection, root, scan, with_branches))
        return SCENE_PATCH_FALLBACK;
    entry->diagnostic[0] = 0;
    DomNodeValidationScope owners(root->doc);
    if (!with_branches && edits.count == 2)
        scene3d_match_isolated_replacement(root->doc, edits);
    unsigned texture_updates = 0;
    bool draw_asset_edits = false;
    const int direct_count = edits.count;
    for (int i = 0; i < direct_count; i++) {
        auto& member = edits.members[i];
        const auto* old = member.previous_asset();
        auto* old_child = member.previous ? member.previous->child_texture : nullptr;
        if (member.previous && (!old || old->branch_local ||
            scene3d_animation_targets(entry->animation, member.previous->source) ||
            (member.previous->nodes == 2 && (!old->material || (!old_child && !old->material->inline_texture.slot)))))
            return SCENE_PATCH_FALLBACK;
        auto member_kind = old ? old->kind : SCENE_ASSET_NONE;
        DomElement* named_child = nullptr;
        char child_name[128] = {};
        if (member.current) {
            auto* node = dom_node_ref_validate(root->doc, member.current->source);
            if (!node || !node->is_element() ||
                scene3d_animation_targets(entry->animation, member.current->source))
                return SCENE_PATCH_FALLBACK;
            member.source = node->as_element();
            const auto next_kind = scene3d_asset_kind(member.source->local_name());
            if (old && member_kind != next_kind)
                return SCENE_PATCH_FALLBACK;
            if (member.source->first_child) {
                auto* child = scene3d_leaf_material_texture(node);
                if (!child || member.current->nodes != 2 ||
                    scene3d_animation_targets(entry->animation, dom_node_ref(child)))
                    return SCENE_PATCH_FALLBACK;
                if (!scene3d_read_definition_id(entry, child, child_name))
                    return SCENE_PATCH_REJECTED;
                if (child_name[0])
                    named_child = child;
            }
            member_kind = next_kind;
        }
        if (member_kind == SCENE_ASSET_NONE)
            return SCENE_PATCH_FALLBACK;
        member.kind = member_kind;
        bool push_child = old_child || named_child;
        auto** child_output = member.current ? &member.current->child_texture : nullptr;
        if (old_child && named_child && member.current->child_key == member.previous->child_key &&
            !dom_node_ref_identity_compare(old_child->source, dom_node_ref(named_child)) &&
            !strcmp(old_child->name, child_name)) {
            *child_output = old_child;
            push_child = false;
        }
        if (push_child) {
            if (old_child && scene3d_animation_targets(entry->animation, old_child->source))
                return SCENE_PATCH_FALLBACK;
            if (child_output)
                *child_output = nullptr;
        }
        const bool texture_only = push_child && old_child && named_child &&
            member.current->local_key == member.previous->local_key && !strcmp(old_child->name, child_name);
        if (texture_only) {
            // the parent and its draw bindings remain live while the texture is revalidated.
            member = {};
        } else {
            texture_updates += member.source && member_kind == SCENE_ASSET_TEXTURE;
            draw_asset_edits |= member_kind != SCENE_ASSET_TEXTURE;
        }
        if (push_child) {
            if (!edits.append_child(named_child, old_child, child_output)) {
                scene3d_fail(entry, "resource dependency staging allocation failed");
                return SCENE_PATCH_REJECTED;
            }
            texture_updates += named_child != nullptr;
        }
    }
    if (draw_asset_edits) {
        if (projection.pose_binding != SCENE_POSE_NONE)
            return SCENE_PATCH_FALLBACK;
        if (!with_branches && edits.count == 1) {
            auto& member = edits.members[0];
            if (member.source && member.previous) {
                char id[128] = {};
                if (!scene3d_read_definition_id(entry, member.source, id))
                    return SCENE_PATCH_REJECTED;
                auto* asset = member.previous->asset;
                if (!strcmp(id, asset->name)) {
                    if ((int64_t)projection.definition_count + edits.definition_delta > SCENE3D_NODE_LIMIT) {
                        scene3d_fail(entry, "scene hierarchy quota exceeded");
                        return SCENE_PATCH_REJECTED;
                    }
                    if (!edits.stage_blocks(projection.pool)) {
                        scene3d_fail(entry, "resource fingerprint staging allocation failed");
                        return SCENE_PATCH_REJECTED;
                    }
                    const auto result = member.kind == SCENE_ASSET_GEOMETRY
                        ? scene3d_patch_shared_geometry(entry, root, member.source, asset, scan.epoch)
                        : scene3d_patch_shared_material(entry, root, ui, member.source, asset, scan.epoch);
                    if (result == SCENE_PATCH_ASSET) {
                        // later branches must borrow the committed source, including after a node replacement.
                        asset->source = member.current->source;
                        member.current->asset = asset;
                        edits.publish_blocks(projection, false);
                        scan.publish(&projection);
                    }
                    return result;
                }
            }
        }
    }
    Scene3dBranchPatch branches(entry);
    auto* combined = with_branches ? &branches : nullptr;
    if (combined && (!branches.plan(root, scan, true) || !branches.index_retiring_branches()))
        return SCENE_PATCH_FALLBACK;
    return scene3d_patch_resource_namespace(entry, root, ui, edits, scan, branches, with_branches, texture_updates);
}

static Scene3dPatchResult scene3d_patch_branches(Scene3dEntry* entry, DomElement* root, UiContext* ui,
                                                const Scene3dSourceScan& scan) {
    if (entry->projection.pose_binding != SCENE_POSE_NONE)
        return SCENE_PATCH_FALLBACK;
    Scene3dBranchPatch patch(entry);
    if (!patch.plan(root, scan))
        return SCENE_PATCH_FALLBACK;
    entry->diagnostic[0] = 0;
    if (!patch.stage_definitions(root))
        return entry->diagnostic[0] ? SCENE_PATCH_REJECTED : SCENE_PATCH_FALLBACK;
    // retained service bindings must accept the proposed source before old draws retire.
    if (!scene3d_prepare_services(entry, root, !ui->export_native_graphics))
        return SCENE_PATCH_REJECTED;
    if (!patch.stage_draws(root, ui) || scan.epoch != root->doc->mutation_epoch || !patch.commit())
        return entry->diagnostic[0] && !patch.build.needs_compile ? SCENE_PATCH_REJECTED : SCENE_PATCH_FALLBACK;
    entry->stats.projection_patches++;
    patch.record_stats();
    return SCENE_PATCH_APPLIED;
}

static bool scene3d_compile(Scene3dEntry* entry, DomElement* root, UiContext* ui,
                            float aspect, float pixel_width, float pixel_height, Scene3dSourceScan* scan) {
    if (scan && !scan->retain_cached_resources(entry->projection))
        return scene3d_fail(entry, "resource fingerprint staging allocation failed");
    scene3d_projection_destroy(entry);
    entry->diagnostic[0] = 0;
    // failed attempts must not mark unused programs as members of the next committed projection.
    size_t retained_programs = entry->shader_program_count;
    unsigned retained_simulations = entry->simulation_count;
    for (auto* choice = entry->lod_choices; choice; choice = choice->next)
        choice->used = false;
    for (size_t i = 0; i < retained_programs; i++)
        entry->shader_programs[i].generation = 0;
    if (!scene3d_prepare_services(entry, root, !ui->export_native_graphics))
        return false;
    Scene3dProjection* p = &entry->projection;
    p->pool = mem_pool_create((MemContext*)root->doc->services.mem_ctx, MEM_ROLE_RENDER, "scene3d.projection");
    if (!p->pool)
        return scene3d_fail(entry, "projection allocation failed");
    Scene3dBuild build = {};
    build.entry = entry;
    build.ui = ui;
    build.root = root;
    build.camera = scene3d_text(root, "camera");
    if (!p->indices.init(64))
        return scene3d_fail(entry, "index buffer cache allocation failed");
    const char* tone = scene3d_text(root, "tone-mapping");
    if (!scene3d_flag(root, "frustum-culling", true, &p->frustum_culling))
        return scene3d_fail(entry, "invalid frustum-culling flag");
    if (!scene3d_flag(root, "antialias", true, &p->antialias))
        return scene3d_fail(entry, "scene antialias must be a boolean");
    if (!scene3d_flag(root, "__lambda_fit_model", false, &p->fit_model))
        return scene3d_fail(entry, "invalid model framing flag");
    build.model_thumbnail = p->fit_model && ui->preview_still_images;
    p->tone_mapping = !tone || !strcmp(tone, "none") ? 0
                      : !strcmp(tone, "neutral")     ? 1
                      : !strcmp(tone, "aces")        ? 2
                                                     : -1;
    if (p->tone_mapping < 0)
        return scene3d_fail(entry, "unknown tone mapping");
    build.environment = scene3d_text(root, "environment");
    bool valid = scene3d_read_appearance(entry, root) &&
                 scene3d_index_definitions(&build) && scene3d_index_branches(&build, scan) &&
                 scene3d_find_pictures(&build, root, false) && scene3d_find_post_targets(&build) &&
                 scene3d_build_simulations(&build) &&
                 scene3d_build_effects(&build);
    if (valid && build.model_thumbnail) scene3d_plan_thumbnail(&build, aspect, pixel_width, pixel_height);
    if (valid) valid = scene3d_project_node(&build, root);
    // Consumers choose the color space first. Validate unbound declarations without retaining their uploads.
    for (unsigned i = 0; valid && !build.model_thumbnail && i < build.definition_count; i++) {
        Scene3dDefinition* definition = &build.definitions[i];
        if (scene3d_tag(definition->source, "texture") && !definition->texture.id && !definition->linear_texture.id) {
            valid = scene3d_texture(&build, definition).id != 0;
            if (valid && definition->texture_state) {
                for (unsigned variant = 0; variant < 2; variant++)
                    scene3d_release_texture_variant(entry, definition->texture_state, variant);
                definition->texture = definition->linear_texture = {};
            }
        }
    }
    if (valid) valid = scene3d_keep_definitions(&build, scan);
    scene3d_lod_prune(entry);
    if (valid && !p->camera_found)
        valid = scene3d_fail(entry, "active camera is missing");
    if (valid && build.environment && !p->environment.address)
        valid = scene3d_fail(entry, "scene environment names no environment element");
    if (!valid) {
        // roll back allocations made by this attempt, including any large scratch fields.
        while (entry->simulation_count > retained_simulations)
            scene3d_simulation_release(entry->graphics, entry->simulations[--entry->simulation_count]);
        for (unsigned i = 0; i < retained_simulations; i++)
            entry->simulations[i]->generation = entry->projection_generation;
        while (entry->shader_program_count > retained_programs)
            native_gl_release(entry->graphics, entry->shader_programs[--entry->shader_program_count].program);
        if (!entry->diagnostic[0])
            scene3d_fail(entry, "invalid scene description");
        return false;
    }
    entry->projection_generation++;
    scene3d_shader_prune(entry);
    scene3d_simulation_prune(entry);
    return true;
}
static int scene3d_draw_compare(const void* a, const void* b) {
    const Scene3dMesh* left = *(Scene3dMesh* const*)a;
    const Scene3dMesh* right = *(Scene3dMesh* const*)b;
    if (left->material->depth_only != right->material->depth_only)
        return left->material->depth_only ? -1 : 1;
    unsigned l = left->material->transmission  ? 1
                 : scene3d_transparent(left)    ? 2
                                                : 0,
             r = right->material->transmission  ? 1
                 : scene3d_transparent(right)    ? 2
                                                 : 0;
    if (l != r)
        return l < r ? -1 : 1;
    // MToon queues put masks after opaque draws, then depth-writing blends before ordinary blends.
    if (l == 0 && left->material->alpha_mask != right->material->alpha_mask)
        return left->material->alpha_mask ? 1 : -1;
    if (l == 2) {
        const bool left_write = left->material->mtoon && left->material->mtoon_zwrite;
        const bool right_write = right->material->mtoon && right->material->mtoon_zwrite;
        if (left_write != right_write)
            return left_write ? -1 : 1;
        const int left_queue = left->material->mtoon ? left->material->mtoon_queue : 0;
        const int right_queue = right->material->mtoon ? right->material->mtoon_queue : 0;
        if (left_queue != right_queue)
            return left_queue < right_queue ? -1 : 1;
    }
    bool left_blended = scene3d_transparent(left), right_blended = scene3d_transparent(right);
    // In the transmission pass opaque coverage must establish depth before sorted blended glass.
    if (l == 1 && left_blended != right_blended)
        return left_blended ? 1 : -1;
    // explicit render order precedes depth within each rendering pass.
    if (left->render_order != right->render_order)
        return left->render_order < right->render_order ? -1 : 1;
    if (left_blended && right_blended && left->depth != right->depth)
        return left->depth < right->depth ? -1 : 1;
    return left->order < right->order ? -1 : left->order > right->order ? 1 : 0;
}
static bool scene3d_uniform(Scene3dEntry* entry, NativeGlResource program, const char* name, const float* values,
                            unsigned components, unsigned count = 1) {
    NativeGlUniform uniform = native_gl_uniform(entry->graphics, program, name);
    // each variant's compiler drops the uniforms it never reads
    return uniform.location < 0 || native_gl_uniform_set(entry->graphics, uniform, values, components, count);
}
// A shader's shadow input (SH10): the first single-map directional light, or with `cascades` the
// first directional light with two or more cascades; blank maps and an inactive flag otherwise.
static bool scene3d_bind_shader_shadow(Scene3dEntry* entry, NativeGlResource program, const Scene3dShadows* shadows,
                                       bool cascades, NativeGlDraw* draw) {
    unsigned first = 0, count = 0;
    if (shadows)
        for (unsigned i = 0; i < shadows->count && !count; i++) {
            const Scene3dShadow& slot = shadows->slots[i];
            if (slot.kind == 0 && slot.cascade == 0 && (cascades ? slot.cascades >= 2 : slot.cascades == 1) &&
                entry->shadow_maps[i].id)
                first = i, count = slot.cascades;
        }
    const Scene3dShadow* shadow = count ? &shadows->slots[first] : nullptr;
    const Scene3dMatrix identity = scene3d_identity();
    const float blank[4] = {}, active = shadow ? 1.f : 0.f, size = shadow ? (float)shadow->size : 1.f;
    if (!scene3d_uniform(entry, program, "scene_shadow_params", shadow ? shadow->params : blank, 4) ||
        !scene3d_uniform(entry, program, "scene_shadow_size", &size, 1) ||
        !scene3d_uniform(entry, program, "scene_shadow_active", &active, 1))
        return false;
    if (!cascades) {
        if (draw->binding_count >= NATIVE_GL_BINDING_LIMIT) return scene3d_fail(entry, "shader sampler quota exceeded");
        draw->bindings[draw->binding_count++] = {"scene_shadow_map", shadow ? entry->shadow_maps[first] : entry->shadow_blank,
                                                 NATIVE_GL_BIND_SHADOW};
        return scene3d_uniform(entry, program, "scene_shadow_matrix", shadow ? shadow->matrix : identity.v, 16);
    }
    // per cascade, as Three.js's SunLightShadow records it: the map, world to map coordinates, and the
    // view depths where it begins, ends and starts fading into the next, then its depth span in world
    // units (so a shader can state its bias in metres)
    static const char* maps[SCENE_SHADOW_LIMIT] = {"scene_shadow_cascade0", "scene_shadow_cascade1",
                                                   "scene_shadow_cascade2", "scene_shadow_cascade3"};
    float matrices[SCENE_SHADOW_LIMIT][16], ranges[SCENE_SHADOW_LIMIT][4] = {}, cascade_count = (float)count;
    for (unsigned c = 0; c < SCENE_SHADOW_LIMIT; c++) {
        const Scene3dShadow* slot = c < count ? &shadows->slots[first + c] : nullptr;
        memcpy(matrices[c], slot ? slot->matrix : identity.v, sizeof(matrices[c]));
        if (slot) {
            const float* m = slot->matrix;
            float depth = sqrtf(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);
            ranges[c][0] = c ? ranges[c - 1][2] : -1e10f;
            ranges[c][1] = slot->cascade_far;
            ranges[c][2] = slot->cascade_far - slot->cascade_transition * (slot->cascade_far - slot->cascade_near);
            ranges[c][3] = depth > 0 ? 1 / depth : 0;
        }
        if (draw->binding_count >= NATIVE_GL_BINDING_LIMIT) return scene3d_fail(entry, "shader sampler quota exceeded");
        draw->bindings[draw->binding_count++] = {maps[c], slot ? entry->shadow_maps[first + c] : entry->shadow_blank,
                                                 NATIVE_GL_BIND_SHADOW};
    }
    return scene3d_uniform(entry, program, "scene_shadow_count", &cascade_count, 1) &&
           scene3d_uniform(entry, program, "scene_shadow_matrices[0]", matrices[0], 16, SCENE_SHADOW_LIMIT) &&
           scene3d_uniform(entry, program, "scene_shadow_ranges[0]", ranges[0], 4, SCENE_SHADOW_LIMIT);
}
static bool scene3d_bind_uv(Scene3dEntry* entry, NativeGlResource program, const Scene3dMaterial* material,
                            bool base_only = false) {
    float active = material->mtoon && (material->mtoon_values[SCENE_TOON_UV_SCROLL_X] != 0 ||
        material->mtoon_values[SCENE_TOON_UV_SCROLL_Y] != 0 || material->mtoon_values[SCENE_TOON_UV_ROTATION] != 0) ? 1.f : 0.f;
    return scene3d_uniform(entry, program, "uv_rows[0]", material->uv_rows[0], 3,
                           base_only ? 2 : SCENE_MAP_COUNT * 2) &&
           scene3d_uniform(entry, program, "uv_sets[0]", material->uv_sets, 1, base_only ? 1 : SCENE_MAP_COUNT) &&
           scene3d_uniform(entry, program, "mtoon_uv_motion", material->mtoon_uv_motion, 3) &&
           scene3d_uniform(entry, program, "mtoon_uv_active", &active, 1);
}
static bool scene3d_particle_sort(Scene3dEntry *entry, Scene3dMesh *mesh, const Scene3dMatrix &view) {
    mesh->particle_sorted = false;
    if ((!mesh->gpu_particles && !mesh->cpu_particles) || !scene3d_transparent(mesh) || mesh->instance_count < 2)
        return true;
    unsigned levels = 0;
    for (unsigned size = mesh->particle_order_records; size > 1; size /= 2) levels++;
    uint64_t passes = 1 + levels * (levels + 1) / 2;
    if (entry->stats.particle_sort_passes > UINT64_MAX - passes)
        return scene3d_fail(entry, "particle depth ordering: pass counter exhausted");
    if (!scene3d_fullscreen(entry)) return false;
    Scene3dMatrix frame = scene3d_multiply(view, mesh->world);
    float columns = (float)mesh->particle_order_columns;
    bool poses = mesh->gpu_particles || mesh->particle_trail;
    float controls[] = {0, 0, (float)(poses ? mesh->particle_capacity : mesh->instance_count),
                         mesh->particle_trail ? 2.f : poses ? 1.f : 0.f};
    auto program = mesh->particle_order_program;
    if (!scene3d_uniform(entry, program, "order_view", frame.v, 16) ||
        !scene3d_uniform(entry, program, "order_columns", &columns, 1) ||
        !scene3d_uniform(entry, program, "order_trail_info", mesh->particle_trail_info, 4)) return false;
    unsigned current = 1;
    auto render = [&]() {
        unsigned target = 1 - current;
        if (!scene3d_uniform(entry, program, "order_controls", controls, 4) ||
            !native_gl_begin_region(entry->graphics, mesh->particle_order[target], 0, 0, mesh->particle_order_columns,
                                     mesh->particle_order_records / mesh->particle_order_columns, nullptr)) return false;
        NativeGlDraw draw = {program, entry->fullscreen_triangle, 3, 1, false, false, 2, false};
        draw.depth_test = false;
        draw.bindings[draw.binding_count++] = {"particle_positions", mesh->particle_positions, NATIVE_GL_BIND_FLOAT};
        draw.bindings[draw.binding_count++] = {"order_trails", mesh->particle_trail ? mesh->particle_trails : mesh->particle_positions,
                                               NATIVE_GL_BIND_FLOAT};
        draw.bindings[draw.binding_count++] = {"order_input", controls[0] ? mesh->particle_order[current] : mesh->particle_positions,
                                               NATIVE_GL_BIND_FLOAT};
        if (!native_gl_draw(entry->graphics, &draw)) return false;
        current = target;
        entry->stats.particle_sort_passes++;
        return true;
    };
    if (!render()) return false;
    for (unsigned size = 2; size <= mesh->particle_order_records; size *= 2) {
        controls[0] = (float)size;
        for (unsigned stride = size / 2; stride; stride /= 2) {
            controls[1] = (float)stride;
            if (!render()) return false;
        }
    }
    mesh->particle_sorted_order = mesh->particle_order[current];
    mesh->particle_sorted = true;
    return true;
}
static bool scene3d_bind_particles(Scene3dEntry *entry, Scene3dMesh *mesh, NativeGlDraw *draw, bool ordered) {
    if (!mesh->gpu_particles && !mesh->cpu_particles) return true;
    float sorted = ordered && mesh->particle_sorted ? 1.f : 0.f, billboard = mesh->particle_billboard ? 1.f : 0.f;
    if (!scene3d_uniform(entry, draw->program, "particle_sorted", &sorted, 1) ||
        !scene3d_uniform(entry, draw->program, "particle_billboard", &billboard, 1) ||
        !scene3d_uniform(entry, draw->program, "particle_sheet_grid", mesh->particle_sheet, 3)) return false;
    if (mesh->particle_trail) {
        if (!scene3d_uniform(entry, draw->program, "particle_trail_info", mesh->particle_trail_info, 4) ||
            !scene3d_uniform(entry, draw->program, "particle_trail_fade", &mesh->particle_trail_fade, 1)) return false;
        draw->bindings[draw->binding_count++] = {"particle_trails", mesh->particle_trails, NATIVE_GL_BIND_FLOAT};
    }
    draw->bindings[draw->binding_count++] = {"particle_positions", mesh->particle_positions, NATIVE_GL_BIND_FLOAT};
    if (mesh->gpu_particles)
        draw->bindings[draw->binding_count++] = {"particle_births", mesh->particle_births, NATIVE_GL_BIND_FLOAT};
    // an unused sampler still needs a valid nonattachment image in the active program.
    draw->bindings[draw->binding_count++] = {"particle_order", sorted ? mesh->particle_sorted_order : mesh->particle_positions,
                                            NATIVE_GL_BIND_FLOAT};
    return true;
}

// One drawing pass: the view, or one face of an environment capture.
struct Scene3dPass {
    const Scene3dLights* lights;
    Scene3dMatrix projection, view;
    float eye[4], exposure, environment_intensity;
    unsigned tone;
    bool environment;              // standard and Lambert materials take light from the prefiltered environment
    const Scene3dShadows* shadows; // the casting lights whose maps standard and Lambert materials read, if any
    uint64_t frame;                // the pass's scene uniforms are set once per variant per frame
    Scene3dMatrix clip;            // the lens alone (`projection` is clip × view), for shader materials
    NativeGlResource transmission = {};
    float background[3] = {}, viewport[2] = {};
    const Scene3dFog* fog = nullptr;
    bool wireframe = false;
    bool display_output = false;
    NativeGlResource depth = {}; // SH18: the view's depth, for an after-view picture's depth-input content
    float depth_size[2] = {};
};
static bool scene3d_mesh_in_view(Scene3dEntry* entry, const Scene3dMesh* mesh, const Scene3dMatrix& lens,
                                 const Scene3dMatrix& view, const float viewport[2]);
static double scene3d_lod_distance(const Scene3dLod* lod, Scene3dVec eye) {
    Scene3dVec origin = scene3d_point(lod->world, {});
    return hypot(hypot((double)origin.x - eye.x, (double)origin.y - eye.y), (double)origin.z - eye.z);
}
static bool scene3d_lod_accepts(const Scene3dMesh* mesh, Scene3dVec eye, unsigned view) {
    for (auto* branch = mesh->lod; branch; branch = branch->parent) {
        const auto* lod = branch->lod;
        unsigned selected =
            view == 2   ? 0
            : view == 0 ? lod->choice->selected
                        : scene3d_lod_level(lod->distances, lod->count, 0, scene3d_lod_distance(lod, eye), 0, false);
        if (branch->level != selected)
            return false;
    }
    return true;
}
// SH1: a shader material sees the camera as separate view and projection matrices, then its own uniforms
static bool scene3d_draw_shader(Scene3dEntry* entry, const Scene3dPass& pass, Scene3dMesh* mesh,
                                bool shadow_depth = false, const Scene3dMatrix* camera_override = nullptr) {
    const Scene3dShader* shader = mesh->material->shader;
    NativeGlResource program = shadow_depth ? mesh->shader_shadow_program : mesh->program;
    Scene3dMatrix camera;
    if (camera_override) camera = *camera_override;
    else if (!scene3d_inverse_affine(pass.view, &camera)) return false;
    if (!scene3d_uniform(entry, program, "model_matrix", mesh->world.v, 16) ||
        !scene3d_uniform(entry, program, "view_matrix", pass.view.v, 16) ||
        !scene3d_uniform(entry, program, "projection_matrix", pass.clip.v, 16) ||
        !scene3d_uniform(entry, program, "camera_position", camera.v + 12, 3))
        return false;
    if (shader->clock_input) {
        float clock = (float)fmax(0.0, scene3d_animation_time(entry->animation));
        if (!scene3d_uniform(entry, program, "scene_clock", &clock, 1)) return false;
    }
    float shadow_pass = shadow_depth ? 1.f : 0.f;
    if (shader->shadow_caster && !scene3d_uniform(entry, program, "scene_shadow_pass", &shadow_pass, 1)) return false;
    NativeGlDraw draw = {program,
                         mesh->vertices,
                         mesh->geometry->index_count ? mesh->geometry->index_count : mesh->geometry->vertex_count,
                         mesh->instance_count,
                         mesh->geometry->index_count != 0,
                         shadow_depth ? false : scene3d_transparent(mesh),
                         shadow_depth && mesh->material->side != 2 ? 1 - mesh->material->side : mesh->material->side,
                         mesh->clockwise};
    draw.depth_only = shadow_depth;
    draw.transparent_depth_write = !shadow_depth && mesh->material->transparent_depth_write;
    draw.opaque_no_depth_write = !shadow_depth && mesh->material->opaque_no_depth_write;
    draw.alpha_to_coverage = !shadow_depth && shader->alpha_to_coverage;
    draw.depth_layers = !shadow_depth && shader->depth_layers;
    draw.additive = !shadow_depth && shader->additive;
    if (!scene3d_bind_uniforms(entry, program, shader->uniforms, shader->uniform_count, &draw))
        return false;
    if (shader->skin_input) {
        float active = mesh->bone_count ? 1.f : 0.f;
        if (!scene3d_uniform(entry, program, "scene_skin_active", &active, 1) ||
            (mesh->bone_count && !native_gl_data_texture_update(entry->graphics, mesh->palette,
                                                                 mesh->bone_matrices[0].v, mesh->bone_count)))
            return false;
        if (draw.binding_count >= NATIVE_GL_BINDING_LIMIT)
            return scene3d_fail(entry, "shader sampler quota exceeded");
        draw.bindings[draw.binding_count++] = {"scene_skin_palette", mesh->bone_count ? mesh->palette : entry->white,
                                               NATIVE_GL_BIND_TEXTURE};
    }
    if (shader->shadow_input &&
        !scene3d_bind_shader_shadow(entry, program, mesh->receive_shadow ? pass.shadows : nullptr,
                                    shader->shadow_cascades, &draw))
        return false;
    if (shader->depth_input && !shadow_depth) {
        if (!pass.depth.id) return scene3d_fail(entry, "shader depth input outside an after-view picture");
        if (!scene3d_uniform(entry, program, "scene_depth_size", pass.depth_size, 2)) return false;
        if (draw.binding_count >= NATIVE_GL_BINDING_LIMIT)
            return scene3d_fail(entry, "shader sampler quota exceeded");
        draw.bindings[draw.binding_count++] = {"scene_depth", pass.depth, NATIVE_GL_BIND_DEPTH_MULTISAMPLE};
    }
    if (shader->environment_input) {
        // an environment capture is building the atlas, so its passes read none
        bool lit = pass.environment && entry->environment_atlas.id;
        const float active = lit ? 1.f : 0.f;
        if (!scene3d_uniform(entry, program, "scene_environment_intensity", &pass.environment_intensity, 1) ||
            !scene3d_uniform(entry, program, "scene_environment_active", &active, 1)) return false;
        if (draw.binding_count >= NATIVE_GL_BINDING_LIMIT)
            return scene3d_fail(entry, "shader sampler quota exceeded");
        draw.bindings[draw.binding_count++] = lit ? NativeGlBinding{"scene_environment", entry->environment_atlas, NATIVE_GL_BIND_FLOAT}
                                                  : NativeGlBinding{"scene_environment", entry->white, NATIVE_GL_BIND_TEXTURE};
    }
    // Match transparent double-sided materials that composite back faces first.
    if (!shadow_depth && shader->double_sided_pass) {
        draw.side = 1;
        if (!native_gl_draw(entry->graphics, &draw)) return false;
        draw.side = 0;
    }
    return native_gl_draw(entry->graphics, &draw);
}
static bool scene3d_bind_outdoor(Scene3dEntry* entry, NativeGlResource program, const Scene3dMaterial* material) {
    const float* v = material->outdoor;
    float water[] = {v[SCENE_WATER_AMPLITUDE], v[SCENE_WATER_FREQUENCY], v[SCENE_WATER_PHASE],
                     v[SCENE_WATER_DIRECTION]};
    return scene3d_uniform(entry, program, "wind_params", v, 4) &&
           scene3d_uniform(entry, program, "wind_gust", material->wind_gust, 3) &&
           scene3d_uniform(entry, program, "wind_direction", v + SCENE_WIND_DIRECTION, 1) &&
           scene3d_uniform(entry, program, "foliage_params", v + SCENE_FOLIAGE_FACTOR, 2) &&
           scene3d_uniform(entry, program, "foliage_color", material->foliage_color, 3) &&
           scene3d_uniform(entry, program, "water_params", water, 4);
}
static bool scene3d_tangent_compatible(const Scene3dMesh* mesh, unsigned slot) {
    const auto* material = mesh->material;
    const float* rows = material->uv_rows[slot];
    return mesh->geometry->has_tangents && material->uv_sets[slot] == 0 && rows[0] == 1 && rows[1] == 0 &&
           rows[3] == 0 && rows[4] == 1;
}
static NativeGlResource scene3d_mesh_program(Scene3dEntry* entry, const Scene3dPass& pass, Scene3dMesh* mesh,
                                             Scene3dProgramState** state) {
    Scene3dMaterial* material = mesh->material;
    bool lit = pass.environment && (material->standard || material->lambert);
    bool shaded = pass.shadows && pass.shadows->count && (material->standard || material->lambert);
    unsigned layout = 0;
    if (shaded) {
        for (unsigned s = 0; s < pass.shadows->count; s++)
            if (pass.shadows->slots[s].kind == 1)
                layout |= 1u << s;
        layout++;
    }
    unsigned variant =
        scene3d_variant(material->standard, pass.tone, material->alpha_cutoff > 0, lit, layout, material->physical);
    unsigned mapped = 0;
    if (material->physical || material->mtoon)
        for (unsigned slot = SCENE_MAP_CLEARCOAT; slot < SCENE_MAP_COUNT; slot++)
            if (material->maps[slot].id)
                mapped |= 1u << (slot - SCENE_MAP_CLEARCOAT);
    if (material->fiber[0] > 0) mapped |= SCENE_FIBER_FEATURE;
    if (material->relief_depth > 0) mapped |= SCENE_RELIEF_FEATURE;
    if (material->transmission)
        mapped |= SCENE_TRANSMISSION_FEATURE;
    mapped |= (unsigned)mesh->geometry->topology << SCENE_DRAWABLE_SHIFT;
    if (mesh->gpu_particles)
        mapped |= SCENE_GPU_PARTICLE_FEATURE;
    if (mesh->cpu_particles)
        mapped |= SCENE_CPU_PARTICLE_FEATURE;
    if (mesh->particle_trail) mapped |= SCENE_PARTICLE_TRAIL_FEATURE;
    return scene3d_program(entry, variant, mapped, state);
}
static bool scene3d_bind_material(Scene3dEntry* entry, NativeGlResource program, const Scene3dMaterial* material,
                                  bool normal_tangent, bool coat_tangent, bool display_blend) {
    float blend = display_blend ? 1.f : 0.f;
    float toon = material->mtoon ? 1.f : 0.f;
    float lambert = material->lambert ? 1 : 0, textured = material->maps[SCENE_MAP_BASE].id ? 1 : 0,
          opaque = material->force_opaque ? 1 : 0, back_side = material->side == 1 ? 1 : 0;
    float maps[] = {material->maps[SCENE_MAP_NORMAL].id ? 1.f : 0.f, material->normal_scale,
                    material->occlusion_strength, normal_tangent ? 1.f : 0.f};
    if (!scene3d_bind_outdoor(entry, program, material) || !scene3d_bind_uv(entry, program, material) ||
        !scene3d_uniform(entry, program, "display_blend", &blend, 1) ||
        !scene3d_uniform(entry, program, "material", material->color, 4) ||
        !scene3d_uniform(entry, program, "back_side", &back_side, 1) ||
        !scene3d_uniform(entry, program, "lambert", &lambert, 1) ||
        !scene3d_uniform(entry, program, "textured", &textured, 1) ||
        !scene3d_uniform(entry, program, "opaque", &opaque, 1) ||
        !scene3d_uniform(entry, program, "emissive", material->emissive, 3) ||
        !scene3d_uniform(entry, program, "pbr", material->pbr, 2) ||
        !scene3d_uniform(entry, program, "skin_diffusion", material->skin_diffusion, 4) ||
        !scene3d_uniform(entry, program, "mtoon", &toon, 1) ||
        !scene3d_uniform(entry, program, "mtoon_shade", material->mtoon_colors[SCENE_TOON_SHADE], 3) ||
        !scene3d_uniform(entry, program, "mtoon_shading", material->mtoon_values, 3) ||
        !scene3d_uniform(entry, program, "mtoon_rim_color", material->mtoon_colors[SCENE_TOON_RIM], 3) ||
        !scene3d_uniform(entry, program, "mtoon_rim_factors", material->mtoon_values + SCENE_TOON_RIM_MIX, 3) ||
        !scene3d_uniform(entry, program, "mtoon_matcap_color", material->mtoon_colors[SCENE_TOON_MATCAP], 3) ||
        !scene3d_uniform(entry, program, "mtoon_gi_equalization", material->mtoon_values + SCENE_TOON_GI_EQUALIZATION, 1) ||
        !scene3d_uniform(entry, program, "mtoon_outline_color", material->mtoon_colors[SCENE_TOON_OUTLINE], 3) ||
        !scene3d_uniform(entry, program, "mtoon_outline_width", material->mtoon_values + SCENE_TOON_OUTLINE_WIDTH, 1) ||
        !scene3d_uniform(entry, program, "mtoon_outline_mix", material->mtoon_values + SCENE_TOON_OUTLINE_MIX, 1) ||
        !scene3d_uniform(entry, program, "alpha_cutoff", &material->alpha_cutoff, 1) ||
        !scene3d_uniform(entry, program, "maps", maps, 4))
        return false;
    if (!material->physical)
        return true;
    if (!scene3d_uniform(entry, program, "iris_centers", material->iris_centers, 4) ||
        !scene3d_uniform(entry, program, "cornea", material->cornea, 4) ||
        !scene3d_uniform(entry, program, "fresnel_rim", material->fresnel_rim, 3))
        return false;
    const float* values = material->physical_values;
    float layers[] = {values[SCENE_COAT_FACTOR], values[SCENE_COAT_ROUGHNESS], values[SCENE_SHEEN_FACTOR],
                      values[SCENE_SHEEN_ROUGHNESS]};
    float normal[] = {material->maps[SCENE_MAP_CLEARCOAT_NORMAL].id ? 1.f : 0.f, values[SCENE_COAT_NORMAL_SCALE],
                      coat_tangent ? 1.f : 0.f};
    if (!scene3d_uniform(entry, program, "layer_params", layers, 4) ||
        !scene3d_uniform(entry, program, "coat_normal_params", normal, 3) ||
        !scene3d_uniform(entry, program, "dielectric_reflectance", &material->dielectric, 1))
        return false;
    for (unsigned i = 0; i < SCENE_PHYSICAL_COLORS; i++)
        if (!scene3d_uniform(entry, program, scene3d_physical_colors[i].sampler, material->physical_colors[i], 3))
            return false;
    float transmission[] = {values[SCENE_TRANSMISSION], values[SCENE_IOR], values[SCENE_THICKNESS],
                            values[SCENE_ATTENUATION_DISTANCE]};
    return scene3d_uniform(entry, program, "transmission_params", transmission, 4);
}
static bool scene3d_prepare_wide_morph(Scene3dEntry* entry, Scene3dMesh* mesh) {
    auto* geometry = mesh->geometry;
    if (!mesh->wide_morph_weights) return true;
    size_t bytes = geometry->morph_count * sizeof(float);
    if (geometry->wide_morph_uploaded &&
        !memcmp(geometry->wide_morph_last_weights, mesh->wide_morph_weights, bytes)) return true;
    // The shared buffer is refreshed per consumer, so meshes may pose one geometry independently.
    if (!scene3d_blend_morph(geometry->wide_morph_source, mesh->wide_morph_weights, geometry->morph_count,
                             geometry->wide_morph_vertices, SCENE_MORPH_STRIDE, 0, 3 * sizeof(float)))
        return scene3d_fail(entry, "invalid wide morph blend");
    const size_t upload_bytes = (size_t)SCENE_MORPH_STRIDE * geometry->vertex_count;
    if (!native_gl_buffer_update(entry->graphics, geometry->vertices, geometry->wide_morph_vertices, upload_bytes,
                                 geometry->offsets[8]))
        return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    entry->stats.pose_morph_uploads++;
    entry->stats.pose_morph_upload_bytes += upload_bytes;
    memcpy(geometry->wide_morph_last_weights, mesh->wide_morph_weights, bytes);
    geometry->wide_morph_uploaded = true;
    return true;
}
static const float* scene3d_morph_uniform(const Scene3dMesh* mesh) {
    static const float blended[2] = {1, 0};
    return mesh->wide_morph_weights ? blended : mesh->morph_weights;
}
static bool scene3d_draw_mesh(Scene3dEntry* entry, const Scene3dPass& pass, Scene3dMesh* mesh) {
    Scene3dMaterial* material = mesh->material;
    if (material->shader)
        return scene3d_draw_shader(entry, pass, mesh);
    bool lit = pass.environment && (material->standard || material->lambert);
    bool shaded = pass.shadows && pass.shadows->count && (material->standard || material->lambert);
    if (pass.display_output && material->display_blend && entry->projection.background[3] != 1)
        return scene3d_fail(entry, "sRGB blending requires an opaque scene background");
    Scene3dProgramState* state = nullptr;
    NativeGlResource program = scene3d_mesh_program(entry, pass, mesh, &state);
    if (!program.id)
        return false;
    if (state->frame != pass.frame) {
        const Scene3dLights* l = pass.lights;
        float light_count = (float)l->count;
        if (!scene3d_uniform(entry, program, "projection", pass.projection.v, 16) ||
            !scene3d_uniform(entry, program, "ambient", l->ambient, 3) ||
            !scene3d_uniform(entry, program, "light_count", &light_count, 1) ||
            !scene3d_uniform(entry, program, "exposure", &pass.exposure, 1) ||
            !scene3d_uniform(entry, program, "sky", l->sky, 3) ||
            !scene3d_uniform(entry, program, "ground", l->ground, 3) ||
            !scene3d_uniform(entry, program, "hemisphere", l->hemisphere, 3) ||
            !scene3d_uniform(entry, program, "environment_intensity", &pass.environment_intensity, 1) ||
            !scene3d_uniform(entry, program, "eye", pass.eye, 4) ||
            !scene3d_uniform(entry, program, "view", pass.view.v, 16))
            return false;
        Scene3dFog empty = {};
        const auto* fog = pass.fog ? pass.fog : &empty;
        Scene3dMatrix inverse_view;
        float fog_view[] = {-pass.view.v[2], -pass.view.v[6], -pass.view.v[10], fog->view_depth};
        if (!scene3d_inverse_affine(pass.view, &inverse_view) ||
            !scene3d_uniform(entry, program, "fog_view", fog_view, 4) ||
            !scene3d_uniform(entry, program, "fog_params", fog->params, 4) ||
            !scene3d_uniform(entry, program, "fog_height", fog->height, 2) ||
            !scene3d_uniform(entry, program, "fog_color", fog->color, 3) ||
            !scene3d_uniform(entry, program, "fog_eye", inverse_view.v + 12, 3))
            return false;
        if ((mesh->geometry->topology != SCENE_TRIANGLES || mesh->particle_trail) &&
            !scene3d_uniform(entry, program, "logical_viewport", pass.viewport, 2))
            return false;
        float captured = pass.transmission.id ? 1.f : 0.f;
        if (!scene3d_uniform(entry, program, "transmission_projection", pass.projection.v, 16) ||
            !scene3d_uniform(entry, program, "transmission_background", pass.background, 3) ||
            !scene3d_uniform(entry, program, "transmission_captured", &captured, 1))
            return false;
        if (shaded) {
            // unused slots keep zero matrices and are never read: no light maps to them
            float matrices[SCENE_SHADOW_LIMIT][16] = {}, params[SCENE_SHADOW_LIMIT][4] = {},
                  sizes[SCENE_SHADOW_LIMIT] = {}, ranges[SCENE_SHADOW_LIMIT][2] = {},
                  cascade_ranges[SCENE_SHADOW_LIMIT][4] = {}, slots[SCENE_SHADOW_LIMIT], counts[SCENE_SHADOW_LIMIT] = {};
            for (float& slot : slots)
                slot = -1;
            for (unsigned s = 0; s < pass.shadows->count; s++) {
                const Scene3dShadow* shadow = &pass.shadows->slots[s];
                memcpy(matrices[s], shadow->matrix, sizeof(matrices[s]));
                memcpy(params[s], shadow->params, sizeof(params[s]));
                memcpy(ranges[s], shadow->range, sizeof(ranges[s]));
                sizes[s] = (float)shadow->size;
                slots[s] = (float)shadow->light;
                counts[s] = (float)shadow->cascades;
                cascade_ranges[s][0] = shadow->cascade_near;
                cascade_ranges[s][1] = shadow->cascade_far;
                cascade_ranges[s][2] = shadow->cascade_transition;
            }
            if (!scene3d_uniform(entry, program, "shadow_matrices[0]", matrices[0], 16, SCENE_SHADOW_LIMIT) ||
                !scene3d_uniform(entry, program, "shadow_params[0]", params[0], 4, SCENE_SHADOW_LIMIT) ||
                !scene3d_uniform(entry, program, "shadow_sizes[0]", sizes, 1, SCENE_SHADOW_LIMIT) ||
                !scene3d_uniform(entry, program, "shadow_ranges[0]", ranges[0], 2, SCENE_SHADOW_LIMIT) ||
                !scene3d_uniform(entry, program, "shadow_lights[0]", slots, 1, SCENE_SHADOW_LIMIT) ||
                !scene3d_uniform(entry, program, "shadow_cascades[0]", counts, 1, SCENE_SHADOW_LIMIT) ||
                !scene3d_uniform(entry, program, "cascade_ranges[0]", cascade_ranges[0], 4, SCENE_SHADOW_LIMIT) ||
                !scene3d_uniform(entry, program, "cascade_view", pass.view.v, 16))
                return false;
        }
        *state = {pass.frame, nullptr, false, false};
    }
    // the pose pass freezes materials for this pass. Only tangent availability
    // can change these uniforms when another mesh uses the same material.
    if (material->fiber[0] > 0) {
        if (mesh->geometry->topology != SCENE_TRIANGLES ||
            (material->fiber[1] > 0 && (!material->maps[SCENE_MAP_OCCLUSION].id ||
                                        !scene3d_tangent_compatible(mesh, SCENE_MAP_OCCLUSION))))
            return scene3d_fail(entry, "fibers need triangles and packed flow needs tangents and unscaled UV0");
        if (!scene3d_uniform(entry, program, "fiber", material->fiber, 2))
            return false;
    }
    if (material->cornea[3] > 0 && !scene3d_tangent_compatible(mesh, SCENE_MAP_BASE))
        return scene3d_fail(entry, "corneal refraction needs tangents and unscaled UV0");
    if (material->relief_depth > 0) {
        // These belong to the current mesh even when several draws share a
        // material. Wide morphs expose their original weights before blending.
        if (!material->maps[SCENE_MAP_OCCLUSION].id || mesh->geometry->topology != SCENE_TRIANGLES)
            return scene3d_fail(entry, "morph relief requires a triangle mesh and an occlusion texture");
        const float* weights = mesh->wide_morph_weights ? mesh->wide_morph_weights : mesh->morph_weights;
        float pairs[2][4] = {};
        for (unsigned i = 0; i < 6; ++i) {
            float target = material->relief_targets[i];
            if (!(target < mesh->geometry->morph_count))
                return scene3d_fail(entry, "relief target outside morph weight vector");
            pairs[i%2][i/2] = fminf(fmaxf(weights[(unsigned)target], 0), 1);
        }
        pairs[0][3] = material->relief_depth;
        if (!scene3d_uniform(entry, program, "relief_weights_a", pairs[0], 4) ||
            !scene3d_uniform(entry, program, "relief_weights_b", pairs[1], 4) ||
            !scene3d_uniform(entry, program, "relief_axis", material->relief_axis, 3) ||
            !scene3d_uniform(entry, program, "relief_tint", material->relief_tint, 3))
            return false;
    }
    bool normal_tangent = scene3d_tangent_compatible(mesh, SCENE_MAP_NORMAL);
    bool coat_tangent = material->physical && scene3d_tangent_compatible(mesh, SCENE_MAP_CLEARCOAT_NORMAL);
    if (state->material != material || state->normal_tangent != normal_tangent || state->coat_tangent != coat_tangent) {
        if (!scene3d_bind_material(entry, program, material, normal_tangent, coat_tangent,
                                   pass.display_output && material->display_blend))
            return false;
        *state = {pass.frame, material, normal_tangent, coat_tangent};
    }
    float skinned = mesh->bone_count ? 1 : 0, colored = mesh->geometry->has_colors ? 1 : 0,
          receive = mesh->receive_shadow ? 1 : 0, outline = 0, outline_mode = (float)material->mtoon_outline_mode,
          instance_colored = mesh->instance_color ? 1 : 0;
    if (!scene3d_prepare_wide_morph(entry, mesh) ||
        !scene3d_uniform(entry, program, "model", mesh->world.v, 16) ||
        !scene3d_uniform(entry, program, "receive", &receive, 1) ||
        !scene3d_uniform(entry, program, "skinned", &skinned, 1) ||
        !scene3d_uniform(entry, program, "colored", &colored, 1) ||
        !scene3d_uniform(entry, program, "mtoon_outline", &outline, 1) ||
        !scene3d_uniform(entry, program, "mtoon_outline_mode", &outline_mode, 1) ||
        !scene3d_uniform(entry, program, "instance_colored", &instance_colored, 1) ||
        !scene3d_uniform(entry, program, "morph_weights", scene3d_morph_uniform(mesh), 2))
        return false;
    if (mesh->geometry->topology != SCENE_TRIANGLES || mesh->particle_trail) {
        float screen = mesh->screen_size ? 1.f : 0.f, source_uvs = mesh->geometry->source_uvs ? 1.f : 0.f;
        if (!scene3d_uniform(entry, program, "drawable_size", mesh->drawable_size, 2) ||
            !scene3d_uniform(entry, program, "drawable_center", mesh->drawable_center, 2) ||
            !scene3d_uniform(entry, program, "drawable_screen", &screen, 1) ||
            !scene3d_uniform(entry, program, "drawable_source_uvs", &source_uvs, 1))
            return false;
    }
    if (mesh->bone_count &&
        !native_gl_data_texture_update(entry->graphics, mesh->palette, mesh->bone_matrices[0].v, mesh->bone_count))
        return false;
    NativeGlDraw draw = {program,
                         mesh->vertices,
                         mesh->geometry->index_count ? mesh->geometry->index_count : mesh->geometry->vertex_count,
                         mesh->instance_count,
                         mesh->geometry->index_count != 0,
                         scene3d_transparent(mesh),
                         material->side,
                         mesh->clockwise};
    draw.depth_only = material->depth_only;
    draw.transparent_depth_write = material->transparent_depth_write || (material->mtoon && material->mtoon_zwrite);
    draw.opaque_no_depth_write = material->opaque_no_depth_write;
    draw.display_blend = pass.display_output && material->display_blend && draw.transparent;
    if (pass.wireframe && mesh->geometry->topology == SCENE_TRIANGLES && !mesh->particle_trail && !draw.depth_only)
        draw.mode = NATIVE_GL_DRAW_WIREFRAME;
    if (!scene3d_bind_particles(entry, mesh, &draw, true)) return false;
    draw.bindings[draw.binding_count++] = {"light_data", pass.lights->texture.id ? pass.lights->texture : entry->white,
                                           NATIVE_GL_BIND_TEXTURE};
    if (material->transmission)
        draw.bindings[draw.binding_count++] = {"opaque_color", pass.transmission.id ? pass.transmission : entry->white,
                                               pass.transmission.id ? NATIVE_GL_BIND_FLOAT : NATIVE_GL_BIND_TEXTURE};
    draw.bindings[draw.binding_count++] = {
        "image", material->maps[SCENE_MAP_BASE].id ? material->maps[SCENE_MAP_BASE] : entry->white,
        NATIVE_GL_BIND_TEXTURE};
    // a conditional palette sampler must never inherit a framebuffer attachment binding.
    draw.bindings[draw.binding_count++] = {"palette", mesh->bone_count ? mesh->palette : entry->white,
                                           NATIVE_GL_BIND_TEXTURE};
    if (material->standard) {
        for (unsigned slot = 1; slot < SCENE_MAP_COUNT; slot++) {
            if (slot >= SCENE_MAP_CLEARCOAT && (slot >= SCENE_MAP_MTOON_SHADE ? !material->mtoon : !material->physical))
                continue;
            // Optional extension samplers exist only in variants that use their map.
            if (slot >= SCENE_MAP_CLEARCOAT && !material->maps[slot].id) continue;
            draw.bindings[draw.binding_count++] = {scene3d_map_specs[slot].sampler,
                                                   material->maps[slot].id ? material->maps[slot] : entry->white,
                                                   NATIVE_GL_BIND_TEXTURE};
        }
    }
    if (lit)
        draw.bindings[draw.binding_count++] = {"environment", entry->environment_atlas, NATIVE_GL_BIND_FLOAT};
    if (shaded) {
        static const char* samplers[SCENE_SHADOW_LIMIT] = {"shadow0", "shadow1", "shadow2", "shadow3"};
        for (unsigned s = 0; s < SCENE_SHADOW_LIMIT; s++)
            draw.bindings[draw.binding_count++] = {
                samplers[s], s < pass.shadows->count ? entry->shadow_maps[s] : entry->shadow_blank,
                NATIVE_GL_BIND_SHADOW};
    }
    if (!native_gl_draw(entry->graphics, &draw)) return false;
    if (material->mtoon && material->mtoon_outline_mode && material->mtoon_values[SCENE_TOON_OUTLINE_WIDTH] > 0 &&
        mesh->geometry->topology == SCENE_TRIANGLES && !mesh->particle_trail && !draw.depth_only) {
        // Draw the expanded back faces after the surface without changing its depth policy.
        outline = 1;
        draw.side = 1;
        if (!scene3d_uniform(entry, program, "mtoon_outline", &outline, 1) || !native_gl_draw(entry->graphics, &draw))
            return false;
    }
    return true;
}

// Everything a capture depends on and no GPU resource identity, so a re-projection that leaves
// the environment as it was keeps its prefiltered atlas.
// A draw record's geometry, pose and material folded into `key` without GPU resource identities:
// what an environment capture or a shadow map drawn from it depends on.
static uint64_t scene3d_mesh_key(uint64_t key, const Scene3dMesh* mesh) {
    auto add = [&key](const void* data, size_t bytes) { key = hash_fnv1a_64_extend(key, data, bytes); };
    const Scene3dMaterial* m = mesh->material;
    add(&mesh->geometry->hash, sizeof(uint64_t));
    add(&mesh->instance_hash, sizeof(uint64_t));
    add(&mesh->instance_count, sizeof(unsigned));
    add(mesh->drawable_size, sizeof(mesh->drawable_size));
    add(mesh->drawable_center, sizeof(mesh->drawable_center));
    add(&mesh->screen_size, sizeof(mesh->screen_size));
    add(&mesh->particle_billboard, sizeof(mesh->particle_billboard));
    add(&mesh->particle_trail, sizeof(mesh->particle_trail));
    add(&mesh->authored_bounds, sizeof(bool));
    add(&mesh->shadow_cull_distance, sizeof(mesh->shadow_cull_distance));
    add(&mesh->bounds_lo, sizeof(mesh->bounds_lo));
    add(&mesh->bounds_hi, sizeof(mesh->bounds_hi));
    for (auto* branch = mesh->lod; branch; branch = branch->parent) {
        add(&branch->level, sizeof(branch->level));
        add(&branch->lod->count, sizeof(branch->lod->count));
        add(branch->lod->distances, branch->lod->count * sizeof(float));
        add(branch->lod->world.v, sizeof(branch->lod->world.v));
    }
    add(mesh->world.v, sizeof(mesh->world.v));
    add(&mesh->visible, sizeof(bool));
    if (mesh->wide_morph_weights)
        add(mesh->wide_morph_weights, mesh->geometry->morph_count * sizeof(float));
    else add(mesh->morph_weights, sizeof(mesh->morph_weights));
    if (mesh->bone_count)
        add(mesh->bone_matrices, mesh->bone_count * sizeof(Scene3dMatrix));
    add(m->color, sizeof(m->color));
    add(m->emissive, sizeof(m->emissive));
    add(m->fresnel_rim, sizeof(m->fresnel_rim));
    add(m->pbr, sizeof(m->pbr));
    if (m->relief_depth > 0) {
        add(&m->relief_depth, sizeof(m->relief_depth));
        add(m->relief_targets, sizeof(m->relief_targets));
        add(m->relief_axis, sizeof(m->relief_axis));
        add(m->relief_tint, sizeof(m->relief_tint));
    }
    if (m->fiber[0] > 0) add(m->fiber, sizeof(m->fiber));
    add(m->skin_diffusion, sizeof(m->skin_diffusion));
    add(m->iris_centers, sizeof(m->iris_centers));
    add(m->cornea, sizeof(m->cornea));
    add(m->mtoon_colors, sizeof(m->mtoon_colors));
    add(m->mtoon_values, sizeof(m->mtoon_values));
    add(m->mtoon_uv_motion, sizeof(m->mtoon_uv_motion));
    add(&m->mtoon, sizeof(m->mtoon));
    add(&m->mtoon_zwrite, sizeof(m->mtoon_zwrite));
    add(&m->mtoon_queue, sizeof(m->mtoon_queue));
    add(&m->mtoon_outline_mode, sizeof(m->mtoon_outline_mode));
    add(&m->alpha_mask, sizeof(m->alpha_mask));
    add(&m->normal_scale, sizeof(float));
    add(&m->occlusion_strength, sizeof(float));
    add(&m->alpha_cutoff, sizeof(float));
    add(m->uv_rows, sizeof(m->uv_rows));
    add(m->uv_sets, sizeof(m->uv_sets));
    add(m->physical_values, sizeof(m->physical_values));
    add(m->physical_colors, sizeof(m->physical_colors));
    add(m->outdoor, sizeof(m->outdoor));
    add(m->wind_gust, sizeof(m->wind_gust));
    add(m->foliage_color, sizeof(m->foliage_color));
    add(&m->physical, sizeof(m->physical));
    add(&m->texture_hash, sizeof(uint64_t));
    add(&m->side, sizeof(int));
    if (m->shader) {
        add(&m->shader->double_sided_pass, sizeof(m->shader->double_sided_pass));
        add(&mesh->program.id, sizeof(uint64_t));
        add(&mesh->shader_shadow_program.id, sizeof(uint64_t));
        for (unsigned i = 0; i < m->shader->uniform_count; i++) {
            const Scene3dShaderUniform& uniform = m->shader->uniforms[i];
            if (uniform.values) add(uniform.values, uniform.length * sizeof(float));
            if (uniform.simulation) {
                add(&uniform.simulation->key, sizeof(uniform.simulation->key));
                add(&uniform.simulation->clock, sizeof(uniform.simulation->clock));
                add(&uniform.simulation->current, sizeof(uniform.simulation->current));
            }
        }
    }
    bool flags[] = {m->lambert,       m->standard,   scene3d_transparent(mesh),
                    m->force_opaque,  m->depth_only, m->maps[SCENE_MAP_NORMAL].id != 0,
                    mesh->cast_shadow, m->transparent_depth_write, m->opaque_no_depth_write};
    add(flags, sizeof(flags));
    return key;
}
static uint64_t scene3d_environment_key(const Scene3dProjection* p, Scene3dVec origin) {
    uint64_t key = HASH_FNV1A_64_OFFSET_BASIS;
    auto add = [&key](const void* data, size_t bytes) { key = hash_fnv1a_64_extend(key, data, bytes); };
    const Scene3dLights* l = &p->environment_lights;
    add(&origin, sizeof(origin));
    add(p->environment_background, sizeof(p->environment_background));
    add(&p->environment_near, sizeof(float));
    add(&p->environment_far, sizeof(float));
    add(l->ambient, sizeof(l->ambient));
    add(l->sky, sizeof(l->sky));
    add(l->ground, sizeof(l->ground));
    add(l->hemisphere, sizeof(l->hemisphere));
    add(&l->count, sizeof(l->count));
    if (l->count) add(l->items, l->count * sizeof(Scene3dLight));
    add(&l->has_hemisphere, sizeof(bool));
    add(&p->environment_imaged, sizeof(bool));
    if (p->environment_imaged)
        add(&p->environment_image_hash, sizeof(uint64_t));
    for (int i = 0; i < p->mesh_count; i++)
        if (p->meshes[i]->layer == SCENE_LAYER_ENVIRONMENT)
            key = scene3d_mesh_key(key, p->meshes[i]);
    return key;
}
// face sizes of the atlas levels: halving to 16 texels, then 16-texel roughness levels
static unsigned scene3d_environment_size(unsigned lod) {
    return 1u << (lod < SCENE_ENV_LOD_MAX - SCENE_ENV_LOD_MIN ? SCENE_ENV_LOD_MAX - lod : SCENE_ENV_LOD_MIN);
}
static bool scene3d_environment_setup(Scene3dEntry* entry) {
    NativeGlContext* graphics = entry->graphics;
    unsigned width = 3 * SCENE_ENV_SIZE, height = 4 * SCENE_ENV_SIZE;
    if (!entry->environment_atlas.id)
        entry->environment_atlas = native_gl_float_target(graphics, width, height, true);
    if (!entry->environment_pingpong.id)
        entry->environment_pingpong = native_gl_float_target(graphics, width, height, false);
    if (!entry->environment_filter.id) {
        StrBuf* source = strbuf_new();
        strbuf_append_str(source, "#version 330 core\n");
        strbuf_append_str(source, scene3d_cube_uv);
        strbuf_append_str(source, scene3d_filter_fragment);
        entry->environment_filter = native_gl_program(graphics, scene3d_filter_vertex, source->str);
        strbuf_free(source);
    }
    bool imaged = entry->projection.environment_imaged;
    if (imaged && !entry->environment_unwrap.id)
        entry->environment_unwrap = native_gl_program(graphics, scene3d_filter_vertex, scene3d_unwrap_fragment);
    if (!entry->environment_atlas.id || !entry->environment_pingpong.id || !entry->environment_filter.id ||
        (imaged && !entry->environment_unwrap.id))
        return scene3d_fail(entry, native_gl_diagnostic(graphics));
    for (unsigned lod = 0; lod < SCENE_ENV_LODS; lod++)
        if (!entry->environment_planes[lod].id) {
            // the corners overshoot each face by one texel so the filter also fills the face's border
            float size = (float)scene3d_environment_size(lod), texel = 1 / (size - 2), lo = -texel, hi = 1 + texel;
            const float uv[12] = {lo, lo, hi, lo, hi, hi, lo, lo, hi, hi, lo, hi};
            float data[6 * 6 * 6];
            for (unsigned face = 0; face < 6; face++) {
                float x = (face % 3) * 2.f / 3 - 1, y = face > 2 ? 0.f : -1.f;
                const float corners[12] = {x, y, x + 2.f / 3, y,     x + 2.f / 3, y + 1,
                                           x, y, x + 2.f / 3, y + 1, x,           y + 1};
                for (unsigned vertex = 0; vertex < 6; vertex++) {
                    float u = uv[vertex * 2] * 2 - 1, v = uv[vertex * 2 + 1] * 2 - 1,
                          *out = data + (face * 6 + vertex) * 6;
                    const float directions[6][3] = {{1, v, u},   {-u, 1, -v}, {-u, v, 1},
                                                    {-1, v, -u}, {-u, -1, v}, {u, v, -1}};
                    out[0] = corners[vertex * 2];
                    out[1] = corners[vertex * 2 + 1];
                    out[2] = 0;
                    memcpy(out + 3, directions[face], 3 * sizeof(float));
                }
            }
            NativeGlResource buffer = native_gl_buffer(graphics, data, sizeof(data), false);
            NativeGlAttribute attributes[2] = {{buffer, 0, 3, 6 * sizeof(float), 0, 0},
                                               {buffer, 1, 3, 6 * sizeof(float), 3 * sizeof(float), 0}};
            entry->environment_planes[lod] =
                buffer.id ? native_gl_vertices(graphics, attributes, 2, {}) : NativeGlResource{};
            if (!entry->environment_planes[lod].id)
                return scene3d_fail(entry, native_gl_diagnostic(graphics));
        }
    return true;
}
// Capture the lighting environment from its origin into the atlas's top level, one face per
// region, then GGX-filter each level from the one above (Three.js r186 PMREMGenerator.fromScene
// with no blur). Runs only when the capture key changes, never per frame (D9.3.4).
static bool scene3d_environment_filter(Scene3dEntry* entry, uint64_t key);
static bool scene3d_environment_capture(Scene3dEntry* entry, DomElement* root) {
    Scene3dProjection* p = &entry->projection;
    if (!p->environment.address)
        return true;
    DomNode* node = dom_node_ref_validate(root->doc, p->environment);
    Scene3dMatrix world;
    bool visible;
    if (!node || !node->is_element() || !scene3d_world(entry, node->as_element(), &world, &visible))
        return scene3d_fail(entry, "invalid environment pose or detached environment");
    Scene3dVec origin = scene3d_point(world, {});
    uint64_t key = scene3d_environment_key(p, origin);
    if (key == entry->environment_key && entry->environment_atlas.id)
        return true;
    if (!scene3d_environment_setup(entry))
        return false;
    NativeGlContext* graphics = entry->graphics;
    const float black[] = {0, 0, 0, 1};
    if (!native_gl_begin_region(graphics, entry->environment_atlas, 0, 0, 3 * SCENE_ENV_SIZE, 4 * SCENE_ENV_SIZE,
                                black))
        return scene3d_fail(entry, native_gl_diagnostic(graphics));
    if (p->environment_imaged) {
        // the image fills the top level's six faces at once (_textureToCubeUV)
        NativeGlDraw draw = {entry->environment_unwrap, entry->environment_planes[0], 36, 1, false, false, 2, false};
        draw.bindings[draw.binding_count++] = {"source", entry->environment_image, NATIVE_GL_BIND_TEXTURE};
        if (!native_gl_begin_region(graphics, entry->environment_atlas, 0, 0, 3 * SCENE_ENV_SIZE, 2 * SCENE_ENV_SIZE,
                                    nullptr) ||
            !native_gl_draw(graphics, &draw))
            return scene3d_fail(entry, native_gl_diagnostic(graphics));
        return scene3d_environment_filter(entry, key);
    }
    // transparent surfaces composite farthest first as seen from the capture point
    for (int i = 0; i < p->mesh_count; i++) {
        Scene3dVec offset = scene3d_sub(scene3d_point(p->meshes[i]->world, p->meshes[i]->geometry->center), origin);
        p->meshes[i]->depth = -sqrtf(scene3d_dot(offset, offset));
    }
    qsort(p->meshes, p->mesh_count, sizeof(Scene3dMesh*), scene3d_draw_compare);
    // Three.js's cube camera: +X, +Y, +Z then -X, -Y, -Z, laid out as two rows of three
    static const float up_sign[6] = {1, -1, 1, 1, 1, 1}, forward_sign[6] = {1, 1, 1, -1, -1, -1};
    Scene3dMatrix lens = scene3d_perspective(90, 1, p->environment_near, p->environment_far);
    for (unsigned face = 0; face < 6; face++) {
        unsigned column = face % 3;
        Scene3dVec forward = {}, up = {};
        if (column == 0) {
            forward.x = forward_sign[face];
            up.y = up_sign[face];
        } else if (column == 1) {
            forward.y = forward_sign[face];
            up.z = up_sign[face];
        } else {
            forward.z = forward_sign[face];
            up.y = up_sign[face];
        }
        Scene3dPass pass = {&p->environment_lights, {}, {}, {origin.x, origin.y, origin.z, 1}, 1, 0, 0, false, nullptr,
                            ++entry->frame};
        if (!scene3d_camera(origin, {origin.x + forward.x, origin.y + forward.y, origin.z + forward.z}, up, &pass.view))
            return scene3d_fail(entry, "degenerate environment capture camera");
        pass.projection = scene3d_multiply(lens, pass.view);
        for (int i = 0; i < p->mesh_count; i++)
            if (p->meshes[i]->layer == SCENE_LAYER_ENVIRONMENT && p->meshes[i]->visible &&
                !scene3d_particle_sort(entry, p->meshes[i], pass.view)) return false;
        pass.clip = lens;
        memcpy(pass.background, p->environment_background, sizeof(pass.background));
        pass.viewport[0] = pass.viewport[1] = SCENE_ENV_SIZE;
        if (!native_gl_begin_region(graphics, entry->environment_atlas, column * SCENE_ENV_SIZE,
                                    face > 2 ? SCENE_ENV_SIZE : 0, SCENE_ENV_SIZE, SCENE_ENV_SIZE,
                                    p->environment_background))
            return scene3d_fail(entry, native_gl_diagnostic(graphics));
        for (int i = 0; i < p->mesh_count; i++) {
            Scene3dMesh* mesh = p->meshes[i];
            if (!mesh->visible || mesh->layer != SCENE_LAYER_ENVIRONMENT)
                continue;
            if (!scene3d_lod_accepts(mesh, origin, 1)) {
                entry->stats.lod_skips++;
                continue;
            }
            if (scene3d_mesh_in_view(entry, mesh, lens, pass.view, pass.viewport) &&
                !scene3d_draw_mesh(entry, pass, mesh))
                return scene3d_fail(entry, native_gl_diagnostic(graphics));
        }
    }
    return scene3d_environment_filter(entry, key);
}
// GGX-filter each atlas level from the one above (Three.js r186 _applyPMREM), then record `key`.
static bool scene3d_environment_filter(Scene3dEntry* entry, uint64_t key) {
    NativeGlContext* graphics = entry->graphics;
    NativeGlUniform roughness_uniform = native_gl_uniform(graphics, entry->environment_filter, "roughness");
    NativeGlUniform mip_uniform = native_gl_uniform(graphics, entry->environment_filter, "mip_int");
    for (unsigned lod = 1; lod < SCENE_ENV_LODS; lod++) {
        // each level filters the one above by the roughness it adds, widened as Three.js widens it
        float target = lod / (float)(SCENE_ENV_LODS - 1), source = (lod - 1) / (float)(SCENE_ENV_LODS - 1);
        float roughness = sqrtf(target * target - source * source) * target * 1.25f;
        unsigned size = scene3d_environment_size(lod),
                 x = 3 * size *
                     (lod > SCENE_ENV_LOD_MAX - SCENE_ENV_LOD_MIN ? lod - SCENE_ENV_LOD_MAX + SCENE_ENV_LOD_MIN : 0);
        unsigned y = 4 * (SCENE_ENV_SIZE - size);
        // filter into the ping-pong target, then copy back (roughness 0) into the same region
        NativeGlResource passes[2][2] = {{entry->environment_pingpong, entry->environment_atlas},
                                         {entry->environment_atlas, entry->environment_pingpong}};
        for (unsigned step = 0; step < 2; step++) {
            float pass_roughness = step ? 0 : roughness,
                  mip = (float)((int)SCENE_ENV_LOD_MAX - (int)lod + (step ? 0 : 1));
            NativeGlDraw draw = {
                entry->environment_filter, entry->environment_planes[lod], 36, 1, false, false, 2, false};
            draw.bindings[draw.binding_count++] = {"source", passes[step][1], NATIVE_GL_BIND_FLOAT};
            if (!native_gl_begin_region(graphics, passes[step][0], x, y, 3 * size, 2 * size, nullptr) ||
                !native_gl_uniform_set(graphics, roughness_uniform, &pass_roughness, 1) ||
                !native_gl_uniform_set(graphics, mip_uniform, &mip, 1) || !native_gl_draw(graphics, &draw))
                return scene3d_fail(entry, native_gl_diagnostic(graphics));
        }
    }
    entry->environment_key = key;
    entry->stats.environment_builds++;
    return true;
}
// The extent of a draw record (every instance; every bone's reach for a skinned mesh) in `view`
// space, grown into `lo`..`hi`.
static bool scene3d_billboard_bounds(const Scene3dMesh *mesh, const Scene3dMatrix &view, Scene3dVec a, Scene3dVec b,
                                      Scene3dVec *lo, Scene3dVec *hi, float *maximum_scale) {
    float sx = hypotf(hypotf(mesh->world.v[0], mesh->world.v[1]), mesh->world.v[2]),
          sy = hypotf(hypotf(mesh->world.v[4], mesh->world.v[5]), mesh->world.v[6]);
    float geometry_radius = hypotf(hypotf(fmaxf(fabsf(a.x), fabsf(b.x)), fmaxf(fabsf(a.y), fabsf(b.y))),
                                    fmaxf(fabsf(a.z), fabsf(b.z)));
    Scene3dVec view_scale = {hypotf(hypotf(view.v[0], view.v[4]), view.v[8]),
                             hypotf(hypotf(view.v[1], view.v[5]), view.v[9]),
                             hypotf(hypotf(view.v[2], view.v[6]), view.v[10])};
    auto include = [&](Scene3dVec center, float scale) {
        float radius = geometry_radius * scale;
        radius += (radius + 1) * 16 * FLT_EPSILON;
        auto reach = scene3d_scale(view_scale, radius);
        if (!isfinite(radius) || !isfinite(reach.x) || !isfinite(reach.y) || !isfinite(reach.z) ||
            !isfinite(center.x) || !isfinite(center.y) || !isfinite(center.z)) return false;
        scene3d_include(scene3d_sub(center, reach), lo, hi);
        scene3d_include(scene3d_add(center, reach), lo, hi);
        if (maximum_scale) *maximum_scale = fmaxf(*maximum_scale, scale);
        return true;
    };
    auto to = scene3d_multiply(view, mesh->world);
    if (mesh->gpu_particles) {
        float scale = mesh->particle_radius * fmaxf(sx, sy);
        for (unsigned corner = 0; corner < 8; corner++) {
            Scene3dVec center = {corner & 1 ? mesh->bounds_hi.x : mesh->bounds_lo.x,
                                  corner & 2 ? mesh->bounds_hi.y : mesh->bounds_lo.y,
                                  corner & 4 ? mesh->bounds_hi.z : mesh->bounds_lo.z};
            if (!include(scene3d_point(to, center), scale)) return false;
        }
    } else {
        for (unsigned i = 0; i < mesh->instance_count; i++) {
            const float *matrix = mesh->instance_matrices + i * 16, *pose = mesh->particle_billboards + i * 3;
            if (!include(scene3d_point(to, {matrix[12], matrix[13], matrix[14]}), fmaxf(pose[0] * sx, pose[1] * sy)))
                return false;
        }
    }
    return true;
}
static bool scene3d_mesh_bounds(const Scene3dMesh* mesh, const Scene3dMatrix& view, Scene3dVec* lo, Scene3dVec* hi,
                                float* maximum_scale = nullptr) {
    if (mesh->particle_trail && !mesh->authored_bounds) {
        Scene3dMatrix to = scene3d_multiply(view, mesh->world);
        float scale = 0;
        for (unsigned c = 0; c < 3; c++) scale = fmaxf(scale, hypotf(hypotf(mesh->world.v[c * 4], mesh->world.v[c * 4 + 1]), mesh->world.v[c * 4 + 2]));
        if (maximum_scale) *maximum_scale = fmaxf(*maximum_scale, scale);
        float radius = mesh->drawable_size[0] * scale * .5f;
        Scene3dVec reach = {radius * hypotf(hypotf(view.v[0], view.v[4]), view.v[8]),
                            radius * hypotf(hypotf(view.v[1], view.v[5]), view.v[9]),
                            radius * hypotf(hypotf(view.v[2], view.v[6]), view.v[10])};
        for (unsigned c = 0; c < 8; c++) {
            Scene3dVec point = scene3d_point(to, {c & 1 ? mesh->bounds_hi.x : mesh->bounds_lo.x,
                                                 c & 2 ? mesh->bounds_hi.y : mesh->bounds_lo.y,
                                                 c & 4 ? mesh->bounds_hi.z : mesh->bounds_lo.z});
            if (!isfinite(point.x) || !isfinite(point.y) || !isfinite(point.z)) return false;
            scene3d_include(scene3d_sub(point, reach), lo, hi); scene3d_include(scene3d_add(point, reach), lo, hi);
        }
        return isfinite(reach.x) && isfinite(reach.y) && isfinite(reach.z);
    }
    bool bounded = mesh->authored_bounds || mesh->gpu_particles;
    unsigned instances = mesh->instance_matrices ? mesh->instance_count : 1,
             poses = !bounded && mesh->bone_count ? mesh->bone_count : 1;
    bool billboard = mesh->particle_billboard && !mesh->authored_bounds;
    Scene3dVec a = bounded && !billboard ? mesh->bounds_lo : mesh->geometry->lo,
              b = bounded && !billboard ? mesh->bounds_hi : mesh->geometry->hi;
    if (!mesh->authored_bounds && mesh->material->outdoor[SCENE_WIND_STRENGTH] > 0 && !mesh->bone_count &&
        !mesh->geometry->morph_count) {
        const float* wind = mesh->material->outdoor;
        float h = fmaxf(b.y, 0) / wind[SCENE_WIND_HEIGHT];
        float reach;
        if (mesh->material->wind_gust[0] > 0) {
            if (mesh->material->wind_gust[0] != 2.f)
                h = fmaxf(fminf(h, 1.f), fmaxf(-a.y, 0) / wind[SCENE_WIND_HEIGHT]);
            reach = wind[SCENE_WIND_STRENGTH] * h * fmaxf(1.36f, mesh->material->wind_gust[1]);
            float flutter = mesh->material->wind_gust[0] == 3.f ? mesh->material->wind_gust[2] : 0.f;
            reach += flutter * .45f;
            a.y -= flutter;
            b.y += flutter;
        } else reach = wind[SCENE_WIND_STRENGTH] * h * h;
        a.x -= reach;
        a.z -= reach;
        b.x += reach;
        b.z += reach;
    }
    bool valid = true;
    if (billboard) return scene3d_billboard_bounds(mesh, view, a, b, lo, hi, maximum_scale);
    const Scene3dMatrix world_to_view = scene3d_multiply(view, mesh->world);
    for (unsigned k = 0; k < instances; k++) {
        Scene3dMatrix instance_to_view = world_to_view;
        if (mesh->ring_excluded && (mesh->ring_excluded & (UINT64_C(1) << k))) continue;
        if (mesh->instance_matrices) {
            Scene3dMatrix instance;
            memcpy(instance.v, mesh->instance_matrices + k * 16, sizeof(instance.v));
            instance_to_view = scene3d_multiply(world_to_view, instance);
        }
        for (unsigned pose = 0; pose < poses; pose++) {
            Scene3dMatrix to = instance_to_view;
            if (!mesh->authored_bounds && mesh->bone_count)
                to = scene3d_multiply(to, mesh->bone_matrices[pose]);
            if (maximum_scale)
                for (unsigned c = 0; c < 3; c++)
                    *maximum_scale =
                        fmaxf(*maximum_scale, sqrtf(to.v[c * 4] * to.v[c * 4] + to.v[c * 4 + 1] * to.v[c * 4 + 1] +
                                                    to.v[c * 4 + 2] * to.v[c * 4 + 2]));
            // Each affine axis reaches its extrema at the corners selected
            // by the signs of its coefficients.
            float low[3], high[3];
            bool finite = true;
            for (unsigned axis = 0; axis < 3; axis++) {
                const float* row = to.v + axis;
                bool x = row[0] >= 0, y = row[4] >= 0, z = row[8] >= 0;
                low[axis] = scene3d_point_component(row, {x ? a.x : b.x, y ? a.y : b.y, z ? a.z : b.z}, 1);
                high[axis] = scene3d_point_component(row, {x ? b.x : a.x, y ? b.y : a.y, z ? b.z : a.z}, 1);
                finite &= isfinite(low[axis]) && isfinite(high[axis]);
            }
            if (finite) {
                *lo = {fminf(lo->x, low[0]), fminf(lo->y, low[1]), fminf(lo->z, low[2])};
                *hi = {fmaxf(hi->x, high[0]), fmaxf(hi->y, high[1]), fmaxf(hi->z, high[2])};
                continue;
            }
            // Preserve the finite components of individual corners if an
            // extreme overflowed, for light fitting and conservative culling.
            for (unsigned corner = 0; corner < 8; corner++) {
                Scene3dVec q =
                    scene3d_point(to, {corner & 1 ? b.x : a.x, corner & 2 ? b.y : a.y, corner & 4 ? b.z : a.z});
                valid &= isfinite(q.x) && isfinite(q.y) && isfinite(q.z);
                scene3d_include(q, lo, hi);
            }
        }
    }
    return valid;
}

static bool scene3d_set_model_bounds(Scene3dProjection* p, Scene3dVec lo, Scene3dVec hi) {
    if (lo.x > hi.x || lo.y > hi.y || lo.z > hi.z) return false;
    p->model_center = scene3d_add(scene3d_scale(lo, .5f), scene3d_scale(hi, .5f));
    Scene3dVec extent = scene3d_sub(hi, p->model_center);
    float radius = hypotf(hypotf(extent.x, extent.y), extent.z);
    if (!isfinite(radius)) return false;
    p->model_radius = radius > 0 ? radius : 1.0f;
    return true;
}

static bool scene3d_fit_model(Scene3dProjection* p, float fov, float aspect,
        Scene3dVec* eye, Scene3dVec* target, float* near_plane, float* far_plane) {
    if (p->model_radius == 0) {
        // Cache the initial posed bounds so playback cannot cause the camera to zoom each frame.
        Scene3dVec lo = {FLT_MAX, FLT_MAX, FLT_MAX}, hi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
        const Scene3dMatrix world = scene3d_identity();
        for (int i = 0; i < p->mesh_count; i++) {
            const Scene3dMesh* mesh = p->meshes[i];
            if (mesh->visible && !scene3d_mesh_bounds(mesh, world, &lo, &hi)) return false;
        }
        if (!scene3d_set_model_bounds(p, lo, hi)) return false;
    }
    float half_angle = atanf(tanf(fov * (float)M_PI / 360.0f) * fminf(1.0f, aspect));
    float distance = 1.12f * p->model_radius / sinf(half_angle);
    Scene3dVec direction = {.46f, .28f, 1.0f};
    scene3d_normalize(&direction);
    *target = p->model_center;
    *eye = scene3d_add(*target, scene3d_scale(direction, distance));
    *near_plane = distance - p->model_radius;
    *far_plane = distance + p->model_radius * 2.0f;
    return isfinite(*far_plane) && *near_plane > 0 && *far_plane > *near_plane;
}

struct Scene3dThumbnailPart {
    Scene3dDefinition* definition;
    Scene3dVec corners[8];
    bool skip;
};

static bool scene3d_thumbnail_subpixel(const Scene3dThumbnailPart& part,
        const Scene3dMatrix& clip, float width, float height) {
    Scene3dVec lo = {FLT_MAX, FLT_MAX, 0}, hi = {-FLT_MAX, -FLT_MAX, 0};
    for (const Scene3dVec& corner : part.corners) {
        float w = scene3d_point_component(clip.v + 3, corner, 1);
        Scene3dVec point = scene3d_point(clip, corner);
        // a box crossing a depth plane cannot provide a reliable screen-space estimate.
        if (!isfinite(w) || w <= 0 || point.z <= -w || point.z >= w) return false;
        point = {point.x / w, point.y / w, 0};
        if (!isfinite(point.x) || !isfinite(point.y)) return false;
        scene3d_include(point, &lo, &hi);
    }
    // normalized device coordinates span two units. Keep even half-pixel details.
    return (hi.x - lo.x) * width < 1.0f && (hi.y - lo.y) * height < 1.0f;
}

static void scene3d_plan_thumbnail(Scene3dBuild* build, float aspect, float width, float height) {
    lam::ArrayList<Scene3dThumbnailPart> parts;
    Scene3dVec lo = {FLT_MAX, FLT_MAX, FLT_MAX}, hi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (unsigned i = 0; i < build->definition_count; i++) {
        auto* definition = &build->definitions[i];
        DomElement* geometry = definition->source;
        if (!scene3d_tag(geometry, "geometry")) continue;
        DomElement* mesh = geometry->parent && geometry->parent->is_element() ? geometry->parent->as_element() : nullptr;
        float bounds[6];
        bool present, visible;
        Scene3dMatrix world;
        // fit using every part. If any part is deformed or screen-sized, use the regular path.
        if (!mesh || !scene3d_tag(mesh, "mesh") || scene3d_present(mesh, "skeleton") ||
            scene3d_present(mesh, "morph-weights") ||
            !scene3d_components(geometry, "__lambda_thumbnail_bounds", bounds, 6, &present) || !present ||
            !scene3d_world(build->entry, mesh, &world, &visible, true)) return;
        if (!visible) continue;
        Scene3dThumbnailPart part = {definition, {}, false};
        for (unsigned corner = 0; corner < 8; corner++) {
            auto& point = part.corners[corner];
            point = scene3d_point(world, {bounds[corner & 1 ? 3 : 0], bounds[corner & 2 ? 4 : 1],
                                         bounds[corner & 4 ? 5 : 2]});
            if (!isfinite(point.x) || !isfinite(point.y) || !isfinite(point.z)) return;
            scene3d_include(point, &lo, &hi);
        }
        if (!parts.append(part)) return;
    }
    auto* p = &build->entry->projection;
    if (parts.size() < 2 || !scene3d_set_model_bounds(p, lo, hi)) return;
    Scene3dVec eye, target;
    Scene3dMatrix view;
    float near_plane, far_plane;
    if (!scene3d_fit_model(p, SCENE_DEFAULT_CAMERA_FOV, aspect, &eye, &target, &near_plane, &far_plane) ||
        !scene3d_camera(eye, target, {0, 1, 0}, &view)) {
        p->model_radius = 0;
        return;
    }
    auto clip = scene3d_multiply(scene3d_perspective(SCENE_DEFAULT_CAMERA_FOV, aspect, near_plane, far_plane), view);
    size_t omitted = 0;
    for (auto& part : parts) {
        part.skip = scene3d_thumbnail_subpixel(part, clip, width, height);
        omitted += part.skip;
    }
    // retain the full framing for an optimized thumbnail and keep the regular path for an all-tiny scene.
    if (!omitted || omitted == parts.size()) {
        p->model_radius = 0;
        return;
    }
    for (const auto& part : parts) part.definition->thumbnail_skip = part.skip;
    log_info("GLB thumbnail LOD: omitted %zu of %zu triangle draws", omitted, parts.size());
}

static bool scene3d_mesh_in_view(Scene3dEntry* entry, const Scene3dMesh* mesh, const Scene3dMatrix& lens,
                                 const Scene3dMatrix& view, const float viewport[2]) {
    if (!entry->projection.frustum_culling || !mesh->frustum_culling)
        return true;
    // undeformed bounds cannot prove visibility for arbitrary skin, morph or shader displacement.
    if (!mesh->authored_bounds && (mesh->bone_count || mesh->geometry->morph_count || mesh->material->shader))
        return true;
    entry->stats.visibility_tests++;
    Scene3dVec lo = {FLT_MAX, FLT_MAX, FLT_MAX}, hi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    float scale = 0, mx = 0, my = 0;
    auto kind = mesh->geometry->topology;
    // Only world-sized points, lines and sprites expand their culling bounds by the transform scale.
    bool needs_scale = kind != SCENE_TRIANGLES && !mesh->screen_size;
    if (!scene3d_mesh_bounds(mesh, view, &lo, &hi, needs_scale ? &scale : nullptr))
        return true;
    if (kind == SCENE_TRIANGLES && mesh->material->mtoon && mesh->material->mtoon_outline_mode &&
        mesh->material->mtoon_values[SCENE_TOON_OUTLINE_WIDTH] > 0) {
        // Bound |A n| |A^-T n| with Frobenius norms for every instance, including nonuniform scale.
        float condition = 0;
        unsigned instances = mesh->instance_matrices ? mesh->instance_count : 1;
        for (unsigned i = 0; i < instances; i++) {
            Scene3dMatrix world = mesh->world, inverse;
            if (mesh->instance_matrices) {
                Scene3dMatrix instance;
                memcpy(instance.v, mesh->instance_matrices + i * 16, sizeof(instance.v));
                world = scene3d_multiply(world, instance);
            }
            if (!scene3d_inverse_affine(world, &inverse)) return true;
            float forward = 0, backward = 0;
            for (unsigned column = 0; column < 3; column++) for (unsigned row = 0; row < 3; row++) {
                unsigned index = column * 4 + row;
                forward += world.v[index] * world.v[index];
                backward += inverse.v[index] * inverse.v[index];
            }
            condition = fmaxf(condition, sqrtf(forward) * sqrtf(backward));
        }
        float reach = mesh->material->mtoon_values[SCENE_TOON_OUTLINE_WIDTH] * condition;
        if (mesh->material->mtoon_outline_mode == 2) {
            if (!isfinite(lens.v[5]) || lens.v[5] == 0) return true;
            reach *= fmaxf(fabsf(lo.z), fabsf(hi.z)) / fabsf(lens.v[5]);
        }
        if (!isfinite(reach)) return true;
        lo = scene3d_sub(lo, {reach, reach, reach});
        hi = scene3d_add(hi, {reach, reach, reach});
    }
    if (kind != SCENE_TRIANGLES) {
        bool line = kind == SCENE_LINE || kind == SCENE_SEGMENTS;
        float x = line ? mesh->drawable_size[0] * .5f
                       : mesh->drawable_size[0] * mesh->geometry->maximum_point_size *
                             fmaxf(fabsf(mesh->drawable_center[0]), fabsf(1 - mesh->drawable_center[0]));
        float y = line ? x
                       : mesh->drawable_size[1] * mesh->geometry->maximum_point_size *
                             fmaxf(fabsf(mesh->drawable_center[1]), fabsf(1 - mesh->drawable_center[1]));
        if (mesh->screen_size) {
            mx = 2 * x / viewport[0];
            my = 2 * y / viewport[1];
        } else {
            float radius = (x + y) * scale;
            lo.x -= radius;
            lo.y -= radius;
            hi.x += radius;
            hi.y += radius;
        }
    }
    bool visible = scene3d_clip_bounds(lens, lo, hi, mx, my);
    if (!visible)
        entry->stats.culled_draws++;
    return visible;
}
static bool scene3d_casts(const Scene3dMesh* mesh) {
    // Shader casters explicitly opt into an opaque silhouette, even when their color pass blends.
    const bool shader_caster = mesh->material->shader && mesh->material->shader->shadow_caster;
    return mesh->layer == SCENE_LAYER_SCENE && mesh->visible && mesh->cast_shadow &&
           (shader_caster || !scene3d_transparent(mesh)) &&
           !mesh->material->depth_only && (!mesh->material->shader || shader_caster) &&
           scene3d_lod_accepts(mesh, {}, 2);
}
// An authored bound can reject an entire distant caster without changing visible geometry.
static bool scene3d_casts_near(const Scene3dMesh* mesh, Scene3dVec eye) {
    if (!scene3d_casts(mesh)) return false;
    if (mesh->shadow_cull_distance <= 0 || !mesh->authored_bounds) return true;
    Scene3dVec lo = {FLT_MAX, FLT_MAX, FLT_MAX}, hi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    if (!scene3d_mesh_bounds(mesh, scene3d_identity(), &lo, &hi, nullptr)) return true;
    float dx = fmaxf(0, fmaxf(lo.x - eye.x, eye.x - hi.x));
    float dz = fmaxf(0, fmaxf(lo.z - eye.z, eye.z - hi.z));
    return hypotf(dx, dz) <= mesh->shadow_cull_distance;
}
// The extent of the casters and receivers in `view` space; an empty scene is a point ahead.
static void scene3d_shadow_bounds(const Scene3dProjection* p, const Scene3dMatrix& view, Scene3dVec* lo,
                                  Scene3dVec* hi) {
    *lo = {FLT_MAX, FLT_MAX, FLT_MAX};
    *hi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (int i = 0; i < p->mesh_count; i++) {
        const Scene3dMesh* mesh = p->meshes[i];
        bool receives = mesh->layer == SCENE_LAYER_SCENE && mesh->visible && mesh->receive_shadow &&
                        (mesh->material->lambert || mesh->material->standard) && scene3d_lod_accepts(mesh, {}, 2);
        if (scene3d_casts(mesh) || receives)
            scene3d_mesh_bounds(mesh, view, lo, hi);
    }
    if (lo->x > hi->x)
        *lo = *hi = {0, 0, -1};
}
// A point light's six faces as Three.js r186 renders them (_cubeDirections, _cubeUps): 90 degree
// views in cube-map face order, reaching `distance` or the farthest caster or receiver.
static void scene3d_point_frame(const Scene3dProjection* p, Scene3dShadow* shadow) {
    static const Scene3dVec forward[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    static const Scene3dVec up[6] = {{0, -1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}, {0, -1, 0}, {0, -1, 0}};
    Scene3dMatrix offset = scene3d_identity();
    offset.v[12] = -shadow->origin.x;
    offset.v[13] = -shadow->origin.y;
    offset.v[14] = -shadow->origin.z;
    Scene3dVec lo, hi;
    scene3d_shadow_bounds(p, offset, &lo, &hi);
    // the cube faces' depth is the offset's largest component
    float reach =
        fmaxf(fmaxf(fmaxf(fabsf(lo.x), fabsf(hi.x)), fmaxf(fabsf(lo.y), fabsf(hi.y))), fmaxf(fabsf(lo.z), fabsf(hi.z)));
    float far_plane = shadow->distance > 0 ? shadow->distance : reach + fmaxf(.01f * reach, .01f),
          near_plane = fmaxf(far_plane * .001f, .001f);
    Scene3dMatrix lens = scene3d_perspective(90, 1, near_plane, far_plane);
    for (unsigned face = 0; face < 6; face++) {
        Scene3dMatrix view;
        Scene3dVec o = shadow->origin;
        scene3d_camera(o, {o.x + forward[face].x, o.y + forward[face].y, o.z + forward[face].z}, up[face], &view);
        memcpy(shadow->clip[face], scene3d_multiply(lens, view).v, sizeof(shadow->clip[face]));
    }
    memcpy(shadow->matrix, offset.v, sizeof(shadow->matrix));
    shadow->range[0] = near_plane;
    shadow->range[1] = far_plane;
}
// Fit a casting light's camera as Three.js r186 places it (at the light, looking at its target, up
// +y), its frustum around the casters and receivers unless the light gives an extent or reach.
static void scene3d_shadow_frame(const Scene3dProjection* p, Scene3dShadow* shadow) {
    if (shadow->kind == 1) {
        scene3d_point_frame(p, shadow);
        return;
    }
    Scene3dVec z = scene3d_sub(shadow->origin, shadow->target), up = {0, 1, 0};
    if (!scene3d_normalize(&z))
        z = {0, 0, 1};
    // Matrix4.lookAt nudges a view parallel to up
    if (fabsf(fabsf(z.y) - 1) < 1e-7f) {
        z.z += .0001f;
        scene3d_normalize(&z);
    }
    Scene3dMatrix view;
    scene3d_camera(shadow->origin, scene3d_sub(shadow->origin, z), up, &view);
    Scene3dVec lo, hi;
    scene3d_shadow_bounds(p, view, &lo, &hi);
    // view space looks down -z; a 1% margin keeps the nearest and farthest surfaces inside
    float near_plane = -hi.z, far_plane = -lo.z, margin = fmaxf(.01f * (far_plane - near_plane), .01f);
    Scene3dMatrix lens;
    if (shadow->kind == 2) {
        far_plane = shadow->distance > 0 ? shadow->distance : far_plane + margin;
        near_plane = fminf(fmaxf(near_plane - margin, far_plane * .001f), far_plane * .999f);
        lens = scene3d_perspective(shadow->angle * 2 * 57.29577951308232f, 1, near_plane, far_plane);
    } else {
        float l = lo.x, r = hi.x, b = lo.y, t = hi.y;
        if (shadow->extent > 0) {
            l = b = -shadow->extent;
            r = t = shadow->extent;
        }
        if (r - l < 1e-4f) {
            l -= .5f;
            r += .5f;
        }
        if (t - b < 1e-4f) {
            b -= .5f;
            t += .5f;
        }
        near_plane -= margin;
        far_plane += margin;
        lens = {};
        lens.v[0] = 2 / (r - l);
        lens.v[5] = 2 / (t - b);
        lens.v[10] = -2 / (far_plane - near_plane);
        lens.v[12] = -(r + l) / (r - l);
        lens.v[13] = -(t + b) / (t - b);
        lens.v[14] = -(far_plane + near_plane) / (far_plane - near_plane);
        lens.v[15] = 1;
    }
    Scene3dMatrix clip = scene3d_multiply(lens, view), bias = scene3d_identity();
    // clip space to the map's 0..1 texture and depth coordinates
    bias.v[0] = bias.v[5] = bias.v[10] = .5f;
    bias.v[12] = bias.v[13] = bias.v[14] = .5f;
    memcpy(shadow->clip[0], clip.v, sizeof(shadow->clip[0]));
    memcpy(shadow->matrix, scene3d_multiply(bias, clip).v, sizeof(shadow->matrix));
}
static float scene3d_cascade_split(const Scene3dProjection* p, const Scene3dShadow* shadow, unsigned split) {
    float near = p->near_plane, far = fminf(p->far_plane, shadow->cascade_distance),
          f = (float)split / (float)shadow->cascades;
    float linear = near + (far - near) * f;
    return near > 0 ? linear * (1 - shadow->cascade_lambda) + near * powf(far / near, f) * shadow->cascade_lambda
                    : linear;
}
struct Scene3dCascadeDepth {
    Scene3dMatrix light_view;
    float near_plane, far_plane;
};
static bool scene3d_cascade_depth(const Scene3dProjection* p, const Scene3dShadow* shadow, Scene3dCascadeDepth* fit) {
    Scene3dVec z = scene3d_sub(shadow->origin, shadow->target);
    if (!scene3d_normalize(&z))
        return false;
    if (fabsf(fabsf(z.y) - 1) < 1e-7f) {
        z.z += .0001f;
        scene3d_normalize(&z);
    }
    if (!scene3d_camera({}, scene3d_scale(z, -1), {0, 1, 0}, &fit->light_view))
        return false;
    Scene3dVec lo, hi;
    scene3d_shadow_bounds(p, fit->light_view, &lo, &hi);
    float margin = fmaxf(.01f * (hi.z - lo.z), .01f);
    fit->near_plane = -hi.z - margin;
    fit->far_plane = -lo.z + margin;
    return true;
}
// stable spherical fits keep each camera slice's texel scale independent of camera rotation.
static bool scene3d_cascade_frame(Scene3dEntry* entry, Scene3dShadow* shadow, const Scene3dMatrix& view,
                                  const Scene3dMatrix& lens, const Scene3dCascadeDepth& fit) {
    auto* p = &entry->projection;
    Scene3dMatrix inverse;
    if (!scene3d_inverse_affine(view, &inverse) || shadow->cascade_distance <= p->near_plane)
        return scene3d_fail(entry, "shadow distance must exceed camera near plane");
    shadow->cascade_near = scene3d_cascade_split(p, shadow, shadow->cascade);
    shadow->cascade_far = scene3d_cascade_split(p, shadow, shadow->cascade + 1);
    float previous = shadow->cascade ? scene3d_cascade_split(p, shadow, shadow->cascade - 1) : shadow->cascade_near;
    float near = shadow->cascade_near - (shadow->cascade_near - previous) * shadow->cascade_transition;
    Scene3dVec corners[8], center = {};
    for (unsigned i = 0; i < 8; i++) {
        float z = -(i & 4 ? shadow->cascade_far : near), w = lens.v[11] * z + lens.v[15];
        Scene3dVec q = {(float(i & 1 ? 1 : -1) * w - lens.v[8] * z - lens.v[12]) / lens.v[0],
                        (float(i & 2 ? 1 : -1) * w - lens.v[9] * z - lens.v[13]) / lens.v[5], z};
        corners[i] = scene3d_point(inverse, q);
        center = scene3d_add(center, corners[i]);
    }
    center = scene3d_scale(center, 0.125f);
    float radius = 0;
    for (const auto& corner : corners) {
        auto d = scene3d_sub(corner, center);
        radius = fmaxf(radius, sqrtf(scene3d_dot(d, d)));
    }
    // quantize roundoff in the sphere radius and reserve the PCF footprint before texel snapping.
    radius = ceilf(radius * 16) / 16;
    radius *= 1 + 2 * (shadow->params[3] + 1) / (float)shadow->size;
    Scene3dVec middle = scene3d_point(fit.light_view, center);
    float texel = 2 * radius / (float)shadow->size;
    middle.x = roundf(middle.x / texel) * texel;
    middle.y = roundf(middle.y / texel) * texel;
    auto clip = scene3d_orthographic(2 * radius, 1, fit.near_plane, fit.far_plane);
    clip.v[12] = -middle.x / radius;
    clip.v[13] = -middle.y / radius;
    clip = scene3d_multiply(clip, fit.light_view);
    auto bias = scene3d_identity();
    bias.v[0] = bias.v[5] = bias.v[10] = .5f;
    bias.v[12] = bias.v[13] = bias.v[14] = .5f;
    memcpy(shadow->clip[0], clip.v, sizeof(clip.v));
    memcpy(shadow->matrix, scene3d_multiply(bias, clip).v, sizeof(shadow->matrix));
    return true;
}
// The depth programs of shadow passes: the scene's vertex stage, and a fragment stage that only
// cuts out masked texels.
static const char* scene3d_shadow_fragment = R"GLSL(
in vec4 vertex_color;
uniform vec4 material;
uniform float textured, alpha_cutoff;
uniform sampler2D image;
void main() {
#ifdef MASK
    float alpha = material.a * vertex_color.a * (textured > 0.5 ? texture(image, map_uv(UV_image)).a : 1.0);
    if (alpha < alpha_cutoff) discard;
#endif
}
)GLSL";
static NativeGlResource scene3d_shadow_program(Scene3dEntry* entry, unsigned variant) {
    auto& program = entry->shadow_programs[variant];
    if (program.id)
        return program;
    StrBuf* vertex = strbuf_create("#version 330 core\n");
    scene3d_append_particle_defines(vertex, (variant % 6) / 2);
    scene3d_append_vertex_source(vertex);
    StrBuf* fragment = strbuf_create((variant & 1) ? "#version 330 core\n#define MASK\n" : "#version 330 core\n");
    scene3d_append_particle_defines(fragment, (variant % 6) / 2);
    scene3d_append_uv_source(fragment, variant >= 6 ? 1u << (SCENE_MAP_MTOON_UV_MASK - SCENE_MAP_CLEARCOAT) : 0);
    strbuf_append_str(fragment, scene3d_shadow_fragment);
    program = native_gl_program(entry->graphics, vertex->str, fragment->str);
    strbuf_free(vertex);
    strbuf_free(fragment);
    return program;
}
// Render each casting light's map: casters only, their far faces as Three.js draws them, no polygon
// offset (bias is the light's). A map re-renders only when its frame or a caster changes, so camera
// moves redraw only camera-facing casters (or cascades whose frame changed).
static bool scene3d_shadow_passes(Scene3dEntry* entry, const Scene3dMatrix& view, const Scene3dMatrix& lens,
                                  bool force_update) {
    Scene3dProjection* p = &entry->projection;
    NativeGlContext* graphics = entry->graphics;
    if (!p->shadows.count)
        return true;
    if (!scene3d_shadow_blank(entry)) return false;
    Scene3dMatrix camera_world;
    if (!scene3d_inverse_affine(view, &camera_world)) return false;
    Scene3dVec camera_eye = {camera_world.v[12], camera_world.v[13], camera_world.v[14]};
    double animation_time = scene3d_animation_time(entry->animation);
    // the casters and the range along the light's axis are shared by its cascade slices.
    uint64_t caster_key = HASH_FNV1A_64_OFFSET_BASIS;
    for (int i = 0; i < p->mesh_count; i++) {
        const auto* mesh = p->meshes[i];
        if (scene3d_casts_near(mesh, camera_eye)) {
            caster_key = scene3d_mesh_key(caster_key, mesh);
            if (mesh->particle_billboard || mesh->material->shader)
                caster_key = hash_fnv1a_64_extend(caster_key, view.v, sizeof(view.v));
        }
    }
    Scene3dCascadeDepth fit = {};
    for (unsigned s = 0; s < p->shadows.count; s++) {
        Scene3dShadow* shadow = &p->shadows.slots[s];
        if (shadow->cascades > 1) {
            if ((!shadow->cascade && !scene3d_cascade_depth(p, shadow, &fit)) ||
                !scene3d_cascade_frame(entry, shadow, view, lens, fit))
                return false;
        } else
            scene3d_shadow_frame(p, shadow);
        bool cube = shadow->kind == 1;
        unsigned faces = cube ? 6 : 1;
        uint64_t frame_key = hash_fnv1a_64_extend(HASH_FNV1A_64_OFFSET_BASIS, shadow->clip, faces * sizeof(shadow->clip[0]));
        uint64_t key = hash_fnv1a_64_extend(caster_key, shadow->clip, faces * sizeof(shadow->clip[0]));
        if (!entry->shadow_maps[s].id || entry->shadow_sizes[s] != shadow->size || entry->shadow_cubes[s] != cube) {
            native_gl_release(graphics, entry->shadow_maps[s]);
            entry->shadow_maps[s] = native_gl_depth_target(graphics, shadow->size, cube);
            entry->shadow_sizes[s] = shadow->size;
            entry->shadow_cubes[s] = cube;
            entry->shadow_keys[s] = 0;
            if (!entry->shadow_maps[s].id)
                return scene3d_fail(entry, native_gl_diagnostic(graphics));
        }
        if (key == entry->shadow_keys[s])
            continue;
        // Keep animated shadows on the requested cadence, but update immediately
        // after a projection edit, light-frame change, rewind, or paused-time edit.
        if (!force_update && shadow->update_interval > 0 && entry->shadow_keys[s] &&
            frame_key == entry->shadow_frame_keys[s] && animation_time > entry->shadow_times[s] &&
            animation_time - entry->shadow_times[s] < shadow->update_interval)
            continue;
        for (unsigned face = 0; face < faces; face++) {
            if (!native_gl_begin_layer(graphics, entry->shadow_maps[s], face, 0, nullptr))
                return scene3d_fail(entry, native_gl_diagnostic(graphics));
            Scene3dMatrix clip;
            memcpy(clip.v, shadow->clip[face], sizeof(clip.v));
            const float viewport[] = {(float)shadow->size, (float)shadow->size};
            Scene3dPass depth_pass = {};
            depth_pass.view = view;
            depth_pass.clip = scene3d_multiply(clip, camera_world);
            const Scene3dMaterial* bound_materials[12] = {};
            for (int i = 0; i < p->mesh_count; i++) {
                Scene3dMesh* mesh = p->meshes[i];
                if (!scene3d_casts_near(mesh, camera_eye) || !scene3d_mesh_in_view(entry, mesh, clip, scene3d_identity(), viewport))
                    continue;
                const Scene3dMaterial* material = mesh->material;
                if (material->shader) {
                    if (!scene3d_draw_shader(entry, depth_pass, mesh, true, &camera_world))
                        return scene3d_fail(entry, native_gl_diagnostic(graphics));
                    continue;
                }
                unsigned variant = (material->alpha_cutoff > 0 ? 1u : 0u) |
                    (mesh->gpu_particles ? 2u : mesh->cpu_particles ? 4u : 0u);
                if (material->mtoon && material->maps[SCENE_MAP_MTOON_UV_MASK].id) variant += 6;
                NativeGlResource program = scene3d_shadow_program(entry, variant);
                // all casters in this face share the light frame. Consecutive
                // draws using the same program and material share its inputs.
                const Scene3dMaterial*& bound = bound_materials[variant];
                if (!program.id || (!bound &&
                    (!scene3d_uniform(entry, program, "projection", clip.v, 16) ||
                     !scene3d_uniform(entry, program, "view", view.v, 16))))
                    return scene3d_fail(entry, native_gl_diagnostic(graphics));
                if (material != bound) {
                    float textured = material->maps[SCENE_MAP_BASE].id ? 1 : 0;
                    if (!scene3d_bind_outdoor(entry, program, material) ||
                        !scene3d_bind_uv(entry, program, material, !material->mtoon) ||
                        !scene3d_uniform(entry, program, "material", material->color, 4) ||
                        !scene3d_uniform(entry, program, "textured", &textured, 1) ||
                        !scene3d_uniform(entry, program, "alpha_cutoff", &material->alpha_cutoff, 1))
                        return scene3d_fail(entry, native_gl_diagnostic(graphics));
                    bound = material;
                }
                float skinned = mesh->bone_count ? 1 : 0, colored = mesh->geometry->has_colors ? 1 : 0;
                if (!scene3d_prepare_wide_morph(entry, mesh) ||
                    !scene3d_uniform(entry, program, "model", mesh->world.v, 16) ||
                    !scene3d_uniform(entry, program, "skinned", &skinned, 1) ||
                    !scene3d_uniform(entry, program, "colored", &colored, 1) ||
                    !scene3d_uniform(entry, program, "morph_weights", scene3d_morph_uniform(mesh), 2) ||
                    (mesh->bone_count && !native_gl_data_texture_update(graphics, mesh->palette,
                                                                        mesh->bone_matrices[0].v, mesh->bone_count)))
                    return scene3d_fail(entry, native_gl_diagnostic(graphics));
                // the opposite side: front-faced materials write their far faces, so lit surfaces never shadow
                // themselves
                NativeGlDraw draw = {program,
                                     mesh->vertices,
                                     mesh->geometry->index_count ? mesh->geometry->index_count
                                                                 : mesh->geometry->vertex_count,
                                     mesh->instance_count,
                                     mesh->geometry->index_count != 0,
                                     false,
                                     material->side == 2 ? 2 : 1 - material->side,
                                     mesh->clockwise};
                draw.bindings[draw.binding_count++] = {
                    "image", material->maps[SCENE_MAP_BASE].id ? material->maps[SCENE_MAP_BASE] : entry->white,
                    NATIVE_GL_BIND_TEXTURE};
                if (variant >= 6) draw.bindings[draw.binding_count++] = {"mtoon_uv_mask_map",
                    material->maps[SCENE_MAP_MTOON_UV_MASK], NATIVE_GL_BIND_TEXTURE};
                draw.bindings[draw.binding_count++] = {"palette", mesh->bone_count ? mesh->palette : entry->white,
                                                       NATIVE_GL_BIND_TEXTURE};
                if (!scene3d_bind_particles(entry, mesh, &draw, false)) return false;
                if (!native_gl_draw(graphics, &draw))
                    return scene3d_fail(entry, native_gl_diagnostic(graphics));
            }
        }
        entry->shadow_keys[s] = key;
        entry->shadow_frame_keys[s] = frame_key;
        entry->shadow_times[s] = animation_time;
        entry->stats.shadow_passes++;
    }
    return true;
}
// the only display conversion: resolve linear radiance, tone-map straight color, then composite the background.
static bool scene3d_post_prepare(Scene3dEntry* entry, unsigned width, unsigned height) {
    Scene3dProjection* p = &entry->projection;
    unsigned needs = (p->linear_effects ? 1u : 0u) | (p->display_effects ? 4u : 0u);
    for (unsigned i = 0; i < p->effect_count; i++)
        if (p->effects[i].kind == SCENE_EFFECT_BLOOM)
            needs |= p->effects[i].unreal_bloom ? 34u : 2u;
        else if (p->effects[i].half_target >= 0)
            needs |= (p->effects[i].history_input ? 136u : 8u) << p->effects[i].half_target;
        else if (p->effects[i].history_input)
            needs |= 64u;
    unsigned programs = 0;
    for (unsigned i = 0; i < p->effect_count; i++) {
        if (p->effects[i].kind == SCENE_EFFECT_BLOOM)
            programs |= p->effects[i].unreal_bloom ? 4u : 7u;
        else if (p->effects[i].kind == SCENE_EFFECT_FXAA)
            programs |= 8u;
    }
    for (unsigned i = 0; i < 4; i++)
        if (!(programs & (1u << i)) && entry->post_programs[i].id) {
            native_gl_release(entry->graphics, entry->post_programs[i]);
            entry->post_programs[i] = {};
        }
    if (!(needs & 32u)) for (auto& program : entry->post_bloom_programs) {
        native_gl_release(entry->graphics, program);
        program = {};
    }
    for (auto& copy : entry->post_depth_copy) if (!(needs & 448u) && copy.id) {
        native_gl_release(entry->graphics, copy);
        copy = {};
    }
    if (entry->post_width == width && entry->post_height == height && entry->post_needs == needs)
        return true;
    NativeGlResource staged[3][2] = {};
    NativeGlResource aux[2] = {}, aux_history[2] = {}, bloom[5][2] = {}, history[2] = {}, history_depth[2] = {};
    bool valid = true;
    for (unsigned group = 0; group < 3 && valid; group++)
        if (needs & (1u << group))
            for (unsigned i = 0; i < 2 && valid; i++) {
                staged[group][i] = group == 2
                                       ? native_gl_target(entry->graphics, width, height, 1)
                                       : native_gl_float_target(entry->graphics, group == 1 ? (width + 1) / 2 : width,
                                                                group == 1 ? (height + 1) / 2 : height, false);
                valid = staged[group][i].id != 0;
            }
    for (unsigned i = 0; i < 2 && valid; i++) if (needs & (8u << i)) {
        aux[i] = native_gl_float_target(entry->graphics, (width + 1) / 2, (height + 1) / 2, false);
        if (valid && (needs & (128u << i)))
            aux_history[i] = native_gl_float_target(entry->graphics, (width + 1) / 2, (height + 1) / 2, false);
        valid = aux[i].id && (!(needs & (128u << i)) || aux_history[i].id);
    }
    // the previous depth keeps full float precision (exact) for disocclusion tests
    for (unsigned i = 0; i < 2 && valid && (needs & 448u); i++) {
        if (needs & 64u) history[i] = native_gl_float_target(entry->graphics, width, height, false);
        history_depth[i] = native_gl_float_target(entry->graphics, width, height, false, true);
        valid = (!(needs & 64u) || history[i].id) && history_depth[i].id;
    }
    if (needs & 32u) {
        unsigned w = (width + 1) / 2, h = (height + 1) / 2;
        for (unsigned level = 0; level < 5 && valid; level++) {
            for (unsigned i = 0; i < 2 && valid; i++) {
                bloom[level][i] = native_gl_float_target(entry->graphics, w, h, false);
                valid = bloom[level][i].id != 0;
            }
            w = (w + 1) / 2; h = (h + 1) / 2;
        }
    }
    if (!valid) {
        for (auto& group : staged)
            for (auto resource : group)
                native_gl_release(entry->graphics, resource);
        for (auto resource : aux) native_gl_release(entry->graphics, resource);
        for (auto resource : aux_history) native_gl_release(entry->graphics, resource);
        for (auto& level : bloom) for (auto resource : level) native_gl_release(entry->graphics, resource);
        for (unsigned i = 0; i < 2; i++) {
            native_gl_release(entry->graphics, history[i]);
            native_gl_release(entry->graphics, history_depth[i]);
        }
        return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    }
    NativeGlResource* groups[] = {entry->post_linear, entry->post_blur, entry->post_display};
    for (unsigned group = 0; group < 3; group++)
        for (unsigned i = 0; i < 2; i++) {
            native_gl_release(entry->graphics, groups[group][i]);
            groups[group][i] = staged[group][i];
        }
    for (unsigned i = 0; i < 2; i++) {
        native_gl_release(entry->graphics, entry->post_aux[i]);
        entry->post_aux[i] = aux[i];
        native_gl_release(entry->graphics, entry->post_aux_history[i]);
        entry->post_aux_history[i] = aux_history[i];
        entry->post_aux_history_valid[i] = false;
        native_gl_release(entry->graphics, entry->post_history[i]);
        entry->post_history[i] = history[i];
        native_gl_release(entry->graphics, entry->post_history_depth[i]);
        entry->post_history_depth[i] = history_depth[i];
    }
    // new targets start without a previous frame
    entry->post_history_valid = false;
    for (unsigned level = 0; level < 5; level++) for (unsigned i = 0; i < 2; i++) {
        native_gl_release(entry->graphics, entry->post_bloom_mips[level][i]);
        entry->post_bloom_mips[level][i] = bloom[level][i];
    }
    entry->post_width = width;
    entry->post_height = height;
    entry->post_needs = needs;
    return true;
}
// SH16: each postprocessing target's retained RGBA16F texture at its size for this raster (floor of its resolution-scale
// times the raster, at least one texel, or its fixed size), kept while the size and mip flag are unchanged;
// textures no target uses any more are released.
static bool scene3d_post_targets_prepare(Scene3dEntry* entry) {
    const Scene3dProjection* p = &entry->projection;
    for (unsigned k = 0; k < SCENE_POST_TARGET_LIMIT; k++) {
        Scene3dPictureTarget* texture = &entry->post_target_textures[k];
        const Scene3dPostTarget* target = k < p->post_target_count ? &p->post_targets[k] : nullptr;
        unsigned width = 0, height = 0;
        if (target) {
            width = scene3d_target_extent(target->scale, target->width, entry->post_width);
            height = scene3d_target_extent(target->scale, target->height, entry->post_height);
        }
        if (target && texture->target.id && texture->width == width && texture->height == height &&
            texture->mipmaps == target->mipmaps)
            continue;
        native_gl_release(entry->graphics, texture->target);
        *texture = {};
        if (!target)
            continue;
        texture->target = native_gl_float_target(entry->graphics, width, height, false, false, target->mipmaps);
        if (!texture->target.id)
            return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        texture->width = width;
        texture->height = height;
        texture->mipmaps = target->mipmaps;
    }
    return true;
}
// Each picture's retained RGBA16F target (with depth, and a mip chain when asked), kept while its size
// (fixed, or SH18 a share of the view's `raster`) and options are unchanged; targets no picture uses any
// more are released.
static bool scene3d_picture_prepare(Scene3dEntry* entry, unsigned raster_width, unsigned raster_height) {
    const Scene3dProjection* p = &entry->projection;
    for (unsigned k = 0; k < SCENE_PICTURE_LIMIT; k++) {
        Scene3dPictureTarget* target = &entry->picture_targets[k];
        const Scene3dPicture* picture = k < p->picture_count ? &p->pictures[k] : nullptr;
        unsigned width = picture ? scene3d_target_extent(picture->scale, picture->width, raster_width) : 0;
        unsigned height = picture ? scene3d_target_extent(picture->scale, picture->height, raster_height) : 0;
        if (picture && target->target.id && target->width == width && target->height == height &&
            target->mipmaps == picture->mipmaps && target->depth_buffer == picture->depth_buffer)
            continue;
        native_gl_release(entry->graphics, target->target);
        *target = {};
        if (!picture)
            continue;
        target->target = native_gl_float_target(entry->graphics, width, height, picture->depth_buffer, false,
                                                picture->mipmaps);
        if (!target->target.id)
            return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        target->width = width;
        target->height = height;
        target->mipmaps = picture->mipmaps;
        target->depth_buffer = picture->depth_buffer;
    }
    return true;
}
// Every rendered frame, after the shadow maps and before the view (or SH18, with `after_view`, after the
// view's draws and before the postprocessing chain): each picture's visible content, opaque then
// transparent, drawn into its target with the view's camera and lights (its vertex shaders may place it
// as they please, so nothing is culled), then its mip chain rebuilt. An after-view picture's content may
// read the view's depth (`depth`, the HDR target).
static bool scene3d_draw_pictures(Scene3dEntry* entry, const Scene3dPass& view, bool after_view = false,
                                  NativeGlResource depth = {}, unsigned depth_width = 0, unsigned depth_height = 0) {
    const Scene3dProjection* p = &entry->projection;
    for (unsigned k = 0; k < p->picture_count; k++) {
        const Scene3dPicture* picture = &p->pictures[k];
        if (picture->after_view != after_view)
            continue;
        const Scene3dPictureTarget* target = &entry->picture_targets[k];
        if (!native_gl_begin_region(entry->graphics, target->target, 0, 0, target->width, target->height,
                                    picture->background))
            return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        Scene3dPass pass = view;
        pass.viewport[0] = (float)target->width;
        pass.viewport[1] = (float)target->height;
        pass.depth = depth;
        pass.depth_size[0] = (float)depth_width;
        pass.depth_size[1] = (float)depth_height;
        memcpy(pass.background, picture->background, sizeof(pass.background));
        for (int blended = 0; blended < 2; blended++) {
            pass.frame = ++entry->frame;
            for (int i = 0; i < p->mesh_count; i++) {
                Scene3dMesh* mesh = p->meshes[i];
                if (mesh->layer == SCENE_LAYER_PICTURE && mesh->picture == k && mesh->visible &&
                    scene3d_transparent(mesh) == (blended != 0) && !scene3d_draw_mesh(entry, pass, mesh))
                    return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
            }
        }
        if (picture->mipmaps && !native_gl_float_target_mipmaps(entry->graphics, target->target))
            return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    }
    return true;
}
static NativeGlResource scene3d_post_program(Scene3dEntry* entry, unsigned kind) {
    NativeGlResource* program = &entry->post_programs[kind];
    if (program->id)
        return *program;
    const char* bodies[] = {scene3d_post_threshold, scene3d_post_blur, scene3d_post_merge, scene3d_post_fxaa};
    StrBuf* source = strbuf_create(scene3d_post_header);
    strbuf_append_str(source, bodies[kind]);
    *program = scene3d_fullscreen_program(entry, source->str, "#version 330 core\n");
    strbuf_free(source);
    if (!program->id)
        scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    return *program;
}
static NativeGlResource scene3d_bloom_program(Scene3dEntry* entry, unsigned kind) {
    auto* program = &entry->post_bloom_programs[kind];
    if (program->id) return *program;
    const char* bodies[] = {scene3d_unreal_threshold, scene3d_unreal_blur, scene3d_unreal_composite};
    StrBuf* source = strbuf_create(scene3d_post_header);
    strbuf_append_str(source, bodies[kind]);
    *program = scene3d_fullscreen_program(entry, source->str, "#version 330 core\n");
    strbuf_free(source);
    if (!program->id) scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    return *program;
}
static bool scene3d_post_pass(Scene3dEntry* entry, NativeGlResource program, NativeGlResource input,
                              NativeGlBindingKind input_kind, NativeGlResource output, unsigned width, unsigned height,
                              bool display, Scene3dEffect* effect = nullptr, NativeGlResource glow = {},
                              bool counted = true, const Scene3dPass* pass = nullptr,
                              const NativeGlResource (*bloom)[2] = nullptr, NativeGlResource sample_previous = {}) {
    const float clear[4] = {0, 0, 0, 0};
    float resolution[2] = {(float)width, (float)height};
    if (!program.id || !scene3d_fullscreen(entry) ||
        !(display ? native_gl_begin(entry->graphics, output, clear)
                  : native_gl_begin_region(entry->graphics, output, 0, 0, width, height, nullptr)) ||
        !scene3d_uniform(entry, program, "resolution", resolution, 2))
        return false;
    NativeGlDraw draw = {program, entry->fullscreen_triangle, 3, 1, false, false, 2, false};
    draw.depth_test = false;
    draw.bindings[draw.binding_count++] = {"color_input", input, input_kind};
    if (glow.id)
        draw.bindings[draw.binding_count++] = {"glow_input", glow, NATIVE_GL_BIND_FLOAT};
    if (bloom) {
        static const char* names[] = {"bloom1", "bloom2", "bloom3", "bloom4"};
        for (unsigned i = 1; i < 5; i++)
            draw.bindings[draw.binding_count++] = {names[i - 1], bloom[i][1], NATIVE_GL_BIND_FLOAT};
    }
    if (effect && !scene3d_bind_uniforms(entry, program, effect->uniforms, effect->uniform_count, &draw))
        return false;
    if (effect && effect->depth_input) {
        Scene3dMatrix inverse, camera;
        float dimensions[2] = {(float)entry->post_width, (float)entry->post_height};
        if (!pass || !scene3d_inverse(pass->clip, &inverse) || !scene3d_inverse_affine(pass->view, &camera) ||
            !scene3d_uniform(entry, program, "scene_depth_size", dimensions, 2) ||
            !scene3d_uniform(entry, program, "scene_projection", pass->clip.v, 16) ||
            !scene3d_uniform(entry, program, "scene_inv_projection", inverse.v, 16) ||
            !scene3d_uniform(entry, program, "scene_camera_world", camera.v, 16) ||
            !scene3d_uniform(entry, program, "scene_camera_position", camera.v + 12, 3) ||
            !scene3d_uniform(entry, program, "scene_view", pass->view.v, 16))
            return scene3d_fail(entry, "postprocessing cannot reconstruct camera depth");
        if (draw.binding_count >= NATIVE_GL_BINDING_LIMIT) return scene3d_fail(entry, "shader sampler quota exceeded");
        draw.bindings[draw.binding_count++] = {"scene_depth", entry->hdr_target, NATIVE_GL_BIND_DEPTH_MULTISAMPLE};
    }
    if (effect && effect->shadow_input &&
        !scene3d_bind_shader_shadow(entry, program, pass ? pass->shadows : nullptr, effect->shadow_cascades, &draw))
        return false;
    if (effect) for (unsigned i = 0; i < 2; i++) if (effect->half_input[i]) {
        if (draw.binding_count >= NATIVE_GL_BINDING_LIMIT) return scene3d_fail(entry, "shader sampler quota exceeded");
        draw.bindings[draw.binding_count++] = {i ? "scene_half_b" : "scene_half_a", entry->post_aux[i], NATIVE_GL_BIND_FLOAT};
    }
    if (effect && effect->history_input) {
        // the previous frame's output (the main chain's, or the half target's) and depth; invalid after new
        // targets, a new program or a lost context
        unsigned previous = entry->post_history_index;
        int half = effect->half_target;
        NativeGlResource history = sample_previous.id ? sample_previous : half >= 0 ? entry->post_aux[half] : entry->post_history[previous];
        bool own = half >= 0 ? entry->post_aux_history_valid[half] && entry->post_aux_history_program[half] == program.id
                             : entry->post_history_program == program.id;
        float valid = entry->post_history_valid && own ? 1.f : 0.f;
        if (!scene3d_uniform(entry, program, "scene_history_valid", &valid, 1) ||
            !scene3d_uniform(entry, program, "scene_previous_projection", entry->post_history_clip.v, 16) ||
            !scene3d_uniform(entry, program, "scene_previous_inv_projection", entry->post_history_inv_clip.v, 16) ||
            !scene3d_uniform(entry, program, "scene_previous_view", entry->post_history_view.v, 16) ||
            !scene3d_uniform(entry, program, "scene_previous_camera_world", entry->post_history_camera.v, 16))
            return false;
        if (draw.binding_count + 2 > NATIVE_GL_BINDING_LIMIT) return scene3d_fail(entry, "shader sampler quota exceeded");
        draw.bindings[draw.binding_count++] = {"scene_history", history, NATIVE_GL_BIND_FLOAT};
        draw.bindings[draw.binding_count++] = {"scene_previous_depth", entry->post_history_depth[previous],
                                               NATIVE_GL_BIND_FLOAT};
    }
    if (!native_gl_draw(entry->graphics, &draw))
        return false;
    if (counted)
        entry->stats.postprocess_passes++;
    return true;
}
static bool scene3d_unreal_bloom(Scene3dEntry* entry, NativeGlResource input, NativeGlBindingKind kind,
                                 NativeGlResource output, float strength, float threshold, float radius) {
    NativeGlResource extract = scene3d_bloom_program(entry, 0), blur = scene3d_bloom_program(entry, 1),
                     composite = scene3d_bloom_program(entry, 2), merge = scene3d_post_program(entry, 2);
    unsigned width = entry->post_width, height = entry->post_height;
    unsigned w = (width + 1) / 2, h = (height + 1) / 2;
    if (!scene3d_uniform(entry, extract, "threshold", &threshold, 1) ||
        !scene3d_post_pass(entry, extract, input, kind, entry->post_blur[0], w, h, false)) return false;
    NativeGlResource source = entry->post_blur[0];
    static const float kernels[] = {6, 10, 14, 18, 22};
    for (unsigned level = 0; level < 5; level++) {
        float direction[] = {1, 0};
        if (!scene3d_uniform(entry, blur, "kernel_size", &kernels[level], 1) ||
            !scene3d_uniform(entry, blur, "direction", direction, 2) ||
            !scene3d_post_pass(entry, blur, source, NATIVE_GL_BIND_FLOAT, entry->post_bloom_mips[level][0], w, h, false))
            return false;
        direction[0] = 0; direction[1] = 1;
        if (!scene3d_uniform(entry, blur, "direction", direction, 2) ||
            !scene3d_post_pass(entry, blur, entry->post_bloom_mips[level][0], NATIVE_GL_BIND_FLOAT,
                               entry->post_bloom_mips[level][1], w, h, false)) return false;
        source = entry->post_bloom_mips[level][1];
        w = (w + 1) / 2; h = (h + 1) / 2;
    }
    w = (width + 1) / 2; h = (height + 1) / 2;
    float one = 1;
    return scene3d_uniform(entry, composite, "strength", &strength, 1) &&
           scene3d_uniform(entry, composite, "radius", &radius, 1) &&
           scene3d_post_pass(entry, composite, entry->post_bloom_mips[0][1], NATIVE_GL_BIND_FLOAT,
                             entry->post_blur[1], w, h, false, nullptr, {}, true, nullptr, entry->post_bloom_mips) &&
           scene3d_uniform(entry, merge, "strength", &one, 1) &&
           scene3d_post_pass(entry, merge, input, kind, output, width, height, false, nullptr, entry->post_blur[1]);
}
// transmission and image effects share the checked full-screen color-copy path.
static bool scene3d_transmission_prepare(Scene3dEntry* entry, unsigned width, unsigned height, bool needed) {
    if (!needed) {
        native_gl_release(entry->graphics, entry->transmission_target);
        entry->transmission_target = {};
        native_gl_release(entry->graphics, entry->transmission_copy);
        entry->transmission_copy = {};
        entry->transmission_width = entry->transmission_height = 0;
        return true;
    }
    if (entry->transmission_target.id && entry->transmission_width == width && entry->transmission_height == height)
        return true;
    NativeGlResource target = native_gl_float_target(entry->graphics, width, height, false),
                     program = entry->transmission_copy;
    if (target.id && !program.id)
        program = scene3d_fullscreen_program(
            entry,
            "#version 330 core\nuniform sampler2D color_input;uniform vec2 resolution;out vec4 fragment;"
            "void main(){fragment=texture(color_input,gl_FragCoord.xy/resolution);}",
            "#version 330 core\n");
    if (!target.id || !program.id) {
        native_gl_release(entry->graphics, target);
        return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    }
    native_gl_release(entry->graphics, entry->transmission_target);
    entry->transmission_target = target;
    entry->transmission_copy = program;
    entry->transmission_width = width;
    entry->transmission_height = height;
    return true;
}
// A main-chain temporal filter's pass: it draws into the history slot the previous frame did not write,
// reading that frame's output, depth and camera (the slot becomes the previous one at the commit).
static bool scene3d_post_history(Scene3dEntry* entry, Scene3dEffect* effect, NativeGlResource input,
                                 NativeGlBindingKind kind, const Scene3dPass& pass, DomElement* root) {
    unsigned samples = 1;
    if (effect->sample_sequence) {
        DomNode* node = dom_node_ref_validate(root->doc, effect->source);
        float count;
        if (!node || !scene3d_number(node->as_element(), "data-samples", 1, &count) ||
            count < 1 || count > 1024 || floorf(count) != count)
            return scene3d_fail(entry, "a shader sample sequence takes 1 to 1024 samples");
        samples = (unsigned)count;
    }
    for (unsigned i = 0; i < samples; i++) {
        // End in the normal history write slot without advancing camera or depth history between samples.
        unsigned output = entry->post_history_index ^ ((samples - i) & 1u);
        float index = (float)i;
        if (effect->sample_sequence && !scene3d_uniform(entry, effect->program, "scene_sample_index", &index, 1))
            return false;
        if (!scene3d_post_pass(entry, effect->program, input, kind, entry->post_history[output],
                               entry->post_width, entry->post_height, false, effect, {}, true, &pass,
                               nullptr, entry->post_history[output ^ 1]))
            return false;
    }
    entry->post_history_program = effect->program.id;
    return true;
}
// A half-target temporal filter's pass: it draws into the target's spare while the target still holds its
// last output, then the two change places.
static bool scene3d_post_half_history(Scene3dEntry* entry, Scene3dEffect* effect, NativeGlResource input,
                                      NativeGlBindingKind kind, const Scene3dPass& pass) {
    unsigned half = (unsigned)effect->half_target;
    NativeGlResource output = entry->post_aux_history[half];
    if (!scene3d_post_pass(entry, effect->program, input, kind, output, (entry->post_width + 1) / 2,
                           (entry->post_height + 1) / 2, false, effect, {}, true, &pass))
        return false;
    entry->post_aux_history[half] = entry->post_aux[half];
    entry->post_aux[half] = output;
    entry->post_aux_history_valid[half] = true;
    entry->post_aux_history_program[half] = effect->program.id;
    return true;
}
// After a frame's history effects: the depth it drew with and its camera, kept for the next frame, whose
// slot index this frame's becomes.
static bool scene3d_post_history_commit(Scene3dEntry* entry, const Scene3dPass& pass) {
    unsigned width = entry->post_width, height = entry->post_height, next = entry->post_history_index ^ 1;
    // a one-sample scene's depth is a plain texture (SH17)
    bool single = native_gl_target_samples(entry->graphics, entry->hdr_target) == 1;
    NativeGlResource& copy = entry->post_depth_copy[single];
    if (!copy.id) {
        copy = scene3d_fullscreen_program(entry, single ?
            "#version 330 core\nuniform sampler2D scene_depth;uniform vec2 resolution;out vec4 fragment;"
            "void main(){fragment=vec4(texelFetch(scene_depth,ivec2(gl_FragCoord.xy),0).r,0.0,0.0,1.0);}" :
            "#version 330 core\nuniform sampler2DMS scene_depth;uniform vec2 resolution;out vec4 fragment;"
            "void main(){fragment=vec4(texelFetch(scene_depth,ivec2(gl_FragCoord.xy),0).r,0.0,0.0,1.0);}",
            "#version 330 core\n");
        if (!copy.id) return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    }
    float resolution[2] = {(float)width, (float)height};
    if (!scene3d_fullscreen(entry) ||
        !native_gl_begin_region(entry->graphics, entry->post_history_depth[next], 0, 0, width, height, nullptr) ||
        !scene3d_uniform(entry, copy, "resolution", resolution, 2))
        return false;
    NativeGlDraw draw = {copy, entry->fullscreen_triangle, 3, 1, false, false, 2, false};
    draw.depth_test = false;
    draw.bindings[draw.binding_count++] = {"scene_depth", entry->hdr_target, NATIVE_GL_BIND_DEPTH_MULTISAMPLE};
    if (!native_gl_draw(entry->graphics, &draw) || !scene3d_inverse(pass.clip, &entry->post_history_inv_clip) ||
        !scene3d_inverse_affine(pass.view, &entry->post_history_camera))
        return false;
    entry->post_history_clip = pass.clip;
    entry->post_history_view = pass.view;
    entry->post_history_index = next;
    entry->post_history_valid = true;
    return true;
}
static bool scene3d_post_linear(Scene3dEntry* entry, DomElement* root, float scale, const Scene3dPass& pass,
                                NativeGlResource* result) {
    unsigned width = entry->post_width, height = entry->post_height, next = 0;
    NativeGlBindingKind kind = NATIVE_GL_BIND_TARGET;
    *result = entry->hdr_target;
    for (unsigned i = 0; i < entry->projection.effect_count; i++) {
        Scene3dEffect* effect = &entry->projection.effects[i];
        if (effect->display)
            continue;
        if (effect->output >= 0) {
            // SH16: the pass draws its chain target at that target's size, then refreshes its mips
            Scene3dPictureTarget* texture = &entry->post_target_textures[effect->output];
            if (!scene3d_post_pass(entry, effect->program, *result, kind, texture->target, texture->width,
                                   texture->height, false, effect, {}, true, &pass) ||
                (texture->mipmaps && !native_gl_float_target_mipmaps(entry->graphics, texture->target)))
                return false;
            continue;
        }
        if (effect->half_target >= 0) {
            if (effect->history_input ? !scene3d_post_half_history(entry, effect, *result, kind, pass)
                                      : !scene3d_post_pass(entry, effect->program, *result, kind,
                                                           entry->post_aux[effect->half_target], (width + 1) / 2,
                                                           (height + 1) / 2, false, effect, {}, true, &pass))
                return false;
            continue;
        }
        if (effect->history_input) {
            if (!scene3d_post_history(entry, effect, *result, kind, pass, root))
                return false;
            *result = entry->post_history[entry->post_history_index ^ 1];
            kind = NATIVE_GL_BIND_FLOAT;
            continue;
        }
        NativeGlResource glow = {};
        if (effect->kind == SCENE_EFFECT_BLOOM) {
            DomNode* source = dom_node_ref_validate(root->doc, effect->source);
            float strength, threshold, radius;
            if (!source || !source->is_element() ||
                !scene3d_effect_numbers(entry, source->as_element(), effect->unreal_bloom, &strength, &threshold, &radius))
                return false;
            if (strength == 0)
                continue;
            if (effect->unreal_bloom) {
                if (!scene3d_unreal_bloom(entry, *result, kind, entry->post_linear[next], strength, threshold, radius))
                    return false;
                *result = entry->post_linear[next];
                kind = NATIVE_GL_BIND_FLOAT;
                next ^= 1;
                continue;
            }
            unsigned w = (width + 1) / 2, h = (height + 1) / 2;
            NativeGlResource extract = scene3d_post_program(entry, 0), blur = scene3d_post_program(entry, 1),
                             merge = scene3d_post_program(entry, 2);
            if (!scene3d_uniform(entry, extract, "threshold", &threshold, 1) ||
                !scene3d_post_pass(entry, extract, *result, kind, entry->post_blur[0], w, h, false))
                return false;
            float direction[2] = {radius * scale * w / width, 0};
            if (!scene3d_uniform(entry, blur, "direction", direction, 2) ||
                !scene3d_post_pass(entry, blur, entry->post_blur[0], NATIVE_GL_BIND_FLOAT, entry->post_blur[1], w, h,
                                   false))
                return false;
            direction[0] = 0;
            direction[1] = radius * scale * h / height;
            if (!scene3d_uniform(entry, blur, "direction", direction, 2) ||
                !scene3d_post_pass(entry, blur, entry->post_blur[1], NATIVE_GL_BIND_FLOAT, entry->post_blur[0], w, h,
                                   false) ||
                !scene3d_uniform(entry, merge, "strength", &strength, 1))
                return false;
            glow = entry->post_blur[0];
            if (!scene3d_post_pass(entry, merge, *result, kind, entry->post_linear[next], width, height, false, nullptr,
                                   glow))
                return false;
        } else if (!scene3d_post_pass(entry, effect->program, *result, kind, entry->post_linear[next], width, height,
                                      false, effect, {}, true, &pass))
            return false;
        *result = entry->post_linear[next];
        kind = NATIVE_GL_BIND_FLOAT;
        next ^= 1;
    }
    return !(entry->post_needs & 448u) || scene3d_post_history_commit(entry, pass);
}
// regular transparent objects retain their usual order. Opted-in shaders
// form a single sorted group over them, sharing the same opaque depth.
static bool scene3d_draw_transparency(Scene3dEntry* entry, const Scene3dPass& pass,
                                       NativeGlResource target, bool sorted) {
    auto& p = entry->projection;
    struct Batch {
        Scene3dEntry* entry;
        const Scene3dPass* pass;
        Scene3dMesh** meshes;
    } batch = {entry, &pass, nullptr};
    unsigned count = 0;
    bool ok = true;
    for (int i = 0; ok && i < p.mesh_count; i++) {
        Scene3dMesh* mesh = p.meshes[i];
        if (!mesh->view_visible || !scene3d_transparent(mesh) || mesh->material->transmission) continue;
        if (sorted && mesh->material->shader && mesh->material->shader->depth_layers) {
            if (!batch.meshes) {
                batch.meshes = (Scene3dMesh**)mem_alloc(sizeof(Scene3dMesh*)*p.mesh_count, MEM_CAT_RENDER);
                if (!batch.meshes) return scene3d_fail(entry, "depth layer batch allocation failed");
            }
            batch.meshes[count++] = mesh;
        } else ok = scene3d_draw_mesh(entry, pass, mesh);
    }
    auto submit = [](void* opaque, unsigned index) {
        auto& b = *(Batch*)opaque;
        return scene3d_draw_shader(b.entry, *b.pass, b.meshes[index]);
    };
    if (ok && entry->layer_target.id && entry->layer_target.id != target.id) {
        ok = native_gl_depth_layers(entry->graphics, entry->layer_target, 0, nullptr, nullptr, nullptr);
        entry->layer_target = {};
    }
    if (ok && (count || entry->layer_target.id)) {
        ok = native_gl_depth_layers(entry->graphics, target, count, submit, &batch, &entry->stats.depth_layer_passes);
        if (ok) entry->layer_target = count ? target : NativeGlResource{};
    }
    if (batch.meshes) mem_free(batch.meshes);
    return ok;
}

static bool scene3d_post_display(Scene3dEntry* entry, NativeGlResource* result) {
    unsigned next = 0;
    *result = entry->target;
    for (unsigned i = 0; i < entry->projection.effect_count; i++) {
        Scene3dEffect* effect = &entry->projection.effects[i];
        if (!effect->display)
            continue;
        NativeGlResource program = effect->kind == SCENE_EFFECT_FXAA ? scene3d_post_program(entry, 3) : effect->program;
        if (!scene3d_post_pass(entry, program, *result, NATIVE_GL_BIND_TARGET, entry->post_display[next],
                               entry->post_width, entry->post_height, true, effect))
            return false;
        *result = entry->post_display[next];
        next ^= 1;
    }
    return true;
}
static bool scene3d_output(Scene3dEntry* entry, Scene3dProjection* projection, NativeGlResource processed) {
    unsigned tone = (unsigned)projection->tone_mapping;
    bool effects = projection->linear_effects != 0;
    bool single = native_gl_target_samples(entry->graphics, entry->hdr_target) == 1;
    NativeGlResource& program = entry->output_programs[tone][entry->direct_color_target ? 2 : effects ? 1 : 0][single];
    if (!program.id) {
        unsigned samples = entry->direct_color_target ? native_gl_target_samples(entry->graphics, entry->hdr_target) : 0;
        StrBuf* source = strbuf_new();
        strbuf_append_format(source, "#version 400 core\n#define TONE_MAPPING %u\n#define POSTPROCESSING %u\n"
                             "#define RESOLVE_SAMPLES %u\n#define SCENE_SAMPLES %s\n", tone, effects ? 1u : 0u, samples,
                             single ? "sampler2D" : "sampler2DMS");
        strbuf_append_str(source, scene3d_tone_body);
        strbuf_append_str(source, scene3d_output_fragment);
        program = scene3d_fullscreen_program(entry, source->str, "#version 400 core\n");
        strbuf_free(source);
        if (!program.id)
            return scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    }
    const float clear[4] = {0, 0, 0, 0};
    if (!scene3d_fullscreen(entry) || !native_gl_begin(entry->graphics, entry->target, clear) ||
        !scene3d_uniform(entry, program, "background", projection->background, 4) ||
        !scene3d_uniform(entry, program, "exposure", &projection->exposure, 1))
        return false;
    NativeGlDraw draw = {program, entry->fullscreen_triangle, 3, 1, false, false, 2, false};
    draw.depth_test = false;
    draw.bindings[draw.binding_count++] = {"color_input", entry->hdr_target, NATIVE_GL_BIND_MULTISAMPLE};
    if (effects) {
        draw.bindings[draw.binding_count++] = {"resolved_input", entry->hdr_target, NATIVE_GL_BIND_TARGET};
        draw.bindings[draw.binding_count++] = {"processed_input", processed,
                                               processed.id == entry->hdr_target.id ? NATIVE_GL_BIND_TARGET
                                                                                    : NATIVE_GL_BIND_FLOAT};
    }
    return native_gl_draw(entry->graphics, &draw);
}

struct Scene3dSkeletonOverlay {
    Scene3dEntry* entry;
    const Scene3dMatrix& projection;
    Scene3dVec vertices[512];
    unsigned count;

    bool draw() {
        if (!count) return true;
        if (!entry->skeleton_program.id) {
            entry->skeleton_program = native_gl_program(entry->graphics,
                "#version 330 core\nlayout(location=0) in vec3 position; uniform mat4 projection;"
                "void main(){gl_Position=projection*vec4(position,1);}",
                "#version 330 core\nout vec4 color; void main(){color=vec4(0.95,0.12,0.025,1);}");
        }
        if (!entry->skeleton_buffer.id)
            entry->skeleton_buffer = native_gl_buffer(entry->graphics, vertices, sizeof(vertices), false);
        if (!entry->skeleton_vertices.id && entry->skeleton_buffer.id) {
            NativeGlAttribute position = {entry->skeleton_buffer, 0, 3, sizeof(Scene3dVec), 0, 0};
            entry->skeleton_vertices = native_gl_vertices(entry->graphics, &position, 1, {});
        }
        if (!entry->skeleton_program.id || !entry->skeleton_vertices.id ||
            !native_gl_buffer_update(entry->graphics, entry->skeleton_buffer, vertices, count * sizeof(vertices[0])) ||
            !scene3d_uniform(entry, entry->skeleton_program, "projection", projection.v, 16))
            return false;
        NativeGlDraw draw = {entry->skeleton_program, entry->skeleton_vertices, count, 1, false, false, 2, false};
        draw.mode = NATIVE_GL_DRAW_LINES;
        draw.depth_test = false;
        count = 0;
        return native_gl_draw(entry->graphics, &draw);
    }
};

static bool scene3d_draw_skeleton(Scene3dEntry* entry, DomElement* root, const Scene3dMatrix& projection) {
    // Sample the live bone pose used by skinning. Draw each joint link once, even when several meshes share the rig.
    Scene3dSkeletonOverlay overlay = {entry, projection, {}, 0};
    return scene3d_visit(root, [](DomElement* node, void* owner) {
        if (scene3d_tag(node, "environment") || scene3d_tag(node, "resources"))
            return SCENE3D_VISIT_SKIP;
        DomElement* parent = dom_parent_element(node);
        while (parent && scene3d_tag(parent, "bone-group")) parent = dom_parent_element(parent);
        if (!scene3d_tag(node, "bone") || !parent || !scene3d_tag(parent, "bone"))
            return SCENE3D_VISIT_CHILDREN;
        auto* overlay = (Scene3dSkeletonOverlay*)owner;
        Scene3dMatrix from, to;
        bool parent_visible, node_visible;
        if (!scene3d_world(overlay->entry, parent, &from, &parent_visible) ||
            !scene3d_world(overlay->entry, node, &to, &node_visible))
            return SCENE3D_VISIT_ERROR;
        if (parent_visible && node_visible) {
            overlay->vertices[overlay->count++] = scene3d_point(from, {});
            overlay->vertices[overlay->count++] = scene3d_point(to, {});
            if (overlay->count == sizeof(overlay->vertices) / sizeof(overlay->vertices[0]) && !overlay->draw())
                return SCENE3D_VISIT_ERROR;
        }
        return SCENE3D_VISIT_CHILDREN;
    }, &overlay) && overlay.draw();
}

// Fills a deferred snapshot from the target the frame published. A frame rendered at a capped density
// (max-pixel-ratio) is published at that density for the compositor; only a CPU consumer needs it
// upsampled to the snapshot's size, so the upscale target exists only once one has asked
// (Radiant_Design_GPU_Compositor C4).
static bool scene3d_materialize_entry(Scene3dEntry* entry) {
    if (!entry->snapshot_pending)
        return true;
    entry->snapshot_pending = false;
    NativeGlResource source = entry->published;
    unsigned width = (unsigned)entry->snapshot->width, height = (unsigned)entry->snapshot->height;
    if (entry->stats.raster_width != width || entry->stats.raster_height != height) {
        if (!entry->upscale.id)
            entry->upscale = native_gl_upscale_target(entry->graphics, width, height);
        source = entry->upscale.id && native_gl_upscale(entry->graphics, entry->published, entry->upscale)
            ? entry->upscale : NativeGlResource{};
    }
    if (source.id && native_gl_snapshot_into(entry->graphics, source, entry->snapshot))
        return true;
    if (!entry->diagnostic[0])
        scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
    scene3d_retire_snapshot(entry);
    return false;
}

ImageSurface* scene3d_snapshot(DomElement* root, UiContext* ui, float width, float height, float raster_scale) {
    return scene3d_frame(root, ui, width, height, raster_scale, true);
}

bool scene3d_materialize(DomElement* root) {
    Scene3dEntry* entry = root ? scene3d_entry(root, false) : nullptr;
    return entry && entry->snapshot && scene3d_materialize_entry(entry);
}

bool scene3d_external_image(DomElement* root, NativeGlContext** producer, NativeGlResource* image, bool* opaque,
                            bool* upsampled) {
    Scene3dEntry* entry = root ? scene3d_entry(root, false) : nullptr;
    if (!entry || !entry->graphics || !entry->snapshot || !entry->published.id)
        return false;
    if (producer) *producer = entry->graphics;
    if (image) *image = entry->published;
    // an opaque background leaves every pixel opaque; bloom already requires one
    if (opaque) *opaque = entry->projection.background[3] >= 1.0f;
    if (upsampled) *upsampled = entry->stats.raster_width != (unsigned)entry->snapshot->width ||
        entry->stats.raster_height != (unsigned)entry->snapshot->height;
    return true;
}

ImageSurface* scene3d_frame(DomElement* root, UiContext* ui, float width, float height, float raster_scale,
                            bool materialize) {
    if (!root || !ui)
        return nullptr;
    scene3d_collect(root->doc);
    Scene3dEntry* entry = scene3d_entry(root, true);
    if (!entry)
        return nullptr;
    if (!scene3d_prepare_navigation(entry, root)) {
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    SvgViewBox vb = svg_parse_viewbox(scene3d_text(root, "viewBox"));
    if (!vb.has_viewbox)
        vb = svg_parse_viewbox(scene3d_text(root, "viewbox"));
    if (!isfinite(width) || !isfinite(height) || !isfinite(raster_scale) || width <= 0 || height <= 0 ||
        raster_scale <= 0 || (vb.has_viewbox && (vb.width == 0 || vb.height == 0))) {
        scene3d_retire_snapshot(entry);
        native_gl_release(entry->graphics, entry->target);
        entry->target = {};
        native_gl_release(entry->graphics, entry->hdr_target);
        entry->hdr_target = {};
        entry->layer_target = {};
        native_gl_release(entry->graphics, entry->upscale);
        entry->upscale = {};
        return nullptr;
    }
    // max-pixel-ratio caps the density the scene renders at; the GPU then upsamples the frame once to
    // the page's raster scale, so dense displays need not multisample every device pixel
    double pixel_ratio = 0;
    if (!scene3d_real(root, "max-pixel-ratio", 0, &pixel_ratio) || pixel_ratio < 0) {
        scene3d_fail(entry, "max-pixel-ratio must be a positive number");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    float render_scale = pixel_ratio > 0 && pixel_ratio < raster_scale ? (float)pixel_ratio : raster_scale;
    float pixel_width = ceilf(width * render_scale), pixel_height = ceilf(height * render_scale);
    float output_width = ceilf(width * raster_scale), output_height = ceilf(height * raster_scale);
    if (!isfinite(output_width) || !isfinite(output_height) || output_width > 4096 || output_height > 4096) {
        scene3d_fail(entry, "scene raster dimensions exceed quota");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    scene3d_source_unchanged(root, &entry->mutation_epoch, entry->source_generation);
    const bool driven_changed = entry->driven_revision != entry->drawn_driven_revision;
    const double uv_time = scene3d_runtime_sampled_time(entry->runtime);
    const bool uv_changed = entry->uv_animated && uv_time != entry->drawn_uv_time;
    bool changed = driven_changed || uv_changed || entry->mutation_epoch != root->doc->mutation_epoch || entry->width != width ||
                   entry->height != height || entry->scale != raster_scale ||
                   entry->animated_generation != scene3d_animation_generation(entry->animation) ||
                   entry->physical_generation != scene3d_physics_generation(entry->physics) ||
                   entry->particle_generation != scene3d_particles_generation(entry->particles);
    if (!changed && entry->snapshot) {
        if (materialize && !scene3d_materialize_entry(entry))
            return nullptr;
        return entry->snapshot;
    }
    bool standalone = ui->headless && root->has_attribute("__lambda_fit_model");
    if (!scene3d_graphics_prepare(entry, ui, standalone))
        return nullptr;
    // a frame makes thousands of graphics calls; switch to the scene's context once for all of them
    NativeGlCurrent current(entry->graphics);
    // this frame's writes to a target the presenter composited wait, on the GPU, for that draw
    native_gl_await_presenter(entry->graphics, entry->target);
    if (!entry->white.id) {
        const uint8_t pixels[] = {255, 255, 255, 255};
        ImageSurface white = {};
        white.width = white.height = 1;
        white.pitch = 4;
        white.alpha_mode = IMAGE_ALPHA_STRAIGHT;
        white.pixels = (void*)pixels;
        entry->white = native_gl_texture(entry->graphics, &white);
        if (!entry->white.id) {
            scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
            return nullptr;
        }
    }
    uint64_t source_key = entry->source_key;
    Scene3dSourceKeys keys = {entry->appearance_key, entry->transform_key};
    Scene3dSourceScan scan, scoped;
    bool reproject = false, source_valid = false, camera_only = false, attribute_scope = false;
    const uint32_t observed_epoch = root->doc->mutation_epoch;
    if (entry->mutation_epoch != observed_epoch) {
        auto* registry = scene3d_registry(root->doc, false);
        const uint32_t projected_epoch = entry->projection.source_epoch;
        camera_only = entry->mutation_epoch != DOM_MUTATION_EPOCH_UNSTAMPED &&
                      entry->snapshot && entry->projection.branches && registry &&
                      registry->source_epoch_end == observed_epoch &&
                      projected_epoch >= registry->camera_epoch_start && projected_epoch < observed_epoch;
        if (!camera_only)
            attribute_scope = scoped.read_attributes(entry, root, registry);
        if (attribute_scope) {
            keys = scoped.aggregate.keys;
            entry->stats.source_attribute_scans++;
        } else if (!camera_only) {
            source_valid = scan.read(entry, root, scoped);
            source_key = scan.aggregate.key;
            keys = scan.aggregate.keys;
            reproject = !source_valid || !entry->projection.pool ||
                        entry->mutation_epoch == DOM_MUTATION_EPOCH_UNSTAMPED || source_key != entry->source_key ||
                        (entry->projection.pose_binding == SCENE_POSE_SERVICES && keys.transforms != entry->transform_key);
        }
    }
    auto patch = SCENE_PATCH_FALLBACK;
    if (reproject && source_valid && entry->mutation_epoch != DOM_MUTATION_EPOCH_UNSTAMPED) {
        patch = scene3d_patch_shared_asset(entry, root, ui, scan);
        if (patch == SCENE_PATCH_FALLBACK)
            patch = scene3d_patch_shared_asset(entry, root, ui, scan, true);
        if (patch == SCENE_PATCH_FALLBACK)
            patch = scene3d_patch_branches(entry, root, ui, scan);
    }
    if (patch == SCENE_PATCH_REJECTED) {
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    bool patched = patch == SCENE_PATCH_APPLIED || patch == SCENE_PATCH_ASSET;
    if (patched) {
        scene3d_drain_texture_retirements(entry);
        scene3d_drain_unit_bindings(entry);
        reproject = false;
    }
    if (reproject && !scene3d_compile(entry, root, ui, width / height, pixel_width, pixel_height, source_valid ? &scan : nullptr)) {
        scene3d_projection_destroy(entry);
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    Scene3dProjection* p = &entry->projection;
    if ((reproject || patched) && entry->driven_poses.count())
        scene3d_prune_driven_poses(entry, root);
    if ((reproject || patched) && entry->instance_streams) scene3d_prune_instance_streams(entry, root);
    // a rejected frame may have updated only some draw records before the validation failed.
    // a scoped scan has excluded service-dependent poses and structural edits. Only
    // group and mesh transforms enter this key, so their pose pass can run alone.
    const bool transforms_changed = keys.transforms != entry->transform_key;
    bool appearance_changed = !reproject && (patch == SCENE_PATCH_APPLIED || !entry->snapshot ||
        (patch != SCENE_PATCH_ASSET && (keys.appearance != entry->appearance_key || (!attribute_scope && transforms_changed))));
    entry->diagnostic[0] = 0;
    if (appearance_changed &&
        ((!patched && !scene3d_prepare_services(entry, root, !ui->export_native_graphics)) ||
         !scene3d_read_appearance(entry, root))) {
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    const bool animation_changed = entry->animated_generation != scene3d_animation_generation(entry->animation);
    bool pose_changed = driven_changed || uv_changed || reproject || appearance_changed || transforms_changed || animation_changed ||
                        entry->physical_generation != scene3d_physics_generation(entry->physics) ||
                        entry->particle_generation != scene3d_particles_generation(entry->particles);
    const bool trusted_pose = !reproject && entry->snapshot &&
        (entry->mutation_epoch == root->doc->mutation_epoch || camera_only || attribute_scope ||
         (source_valid && scan.trust_layers));
    // a rejected frame can leave derived binds partially updated, even if transforms are restored.
    bool refresh_bind = !reproject && (transforms_changed || !entry->snapshot);
    bool valid_pose = pose_changed ? scene3d_refresh_pose(entry, root, reproject, trusted_pose,
                                                          animation_changed, refresh_bind)
                                   : scene3d_refresh_dynamic(entry, root, true);
    if (!valid_pose) {
        // camera-only refresh must preserve the same validation diagnostic as full projection.
        if (!entry->diagnostic[0])
            scene3d_fail(entry, "invalid animated scene pose or detached binding");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    bool uv_active = false;
    for (int i = 0; i < p->mesh_count; i++) {
        Scene3dMaterial* material = p->meshes[i]->material;
        for (unsigned axis = 0; axis < 3; axis++) {
            float speed = material->mtoon ? material->mtoon_values[SCENE_TOON_UV_SCROLL_X + axis] : 0.f;
            double motion = speed * uv_time;
            if (!isfinite(motion) || fabs(motion) > FLT_MAX) {
                scene3d_fail(entry, "MToon UV animation exceeds finite range");
                scene3d_retire_snapshot(entry);
                return nullptr;
            }
            material->mtoon_uv_motion[axis] = (float)motion;
            uv_active |= speed != 0;
        }
    }
    entry->uv_animated = uv_active;
    if (!scene3d_runtime_visual_work(entry->runtime, uv_active && !ui->export_native_graphics)) {
        scene3d_fail(entry, "MToon UV animation clock could not start");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    entry->drawn_driven_revision = entry->driven_revision;
    // SH5: GPU simulations catch up with their (just refreshed) time before anything samples them
    if (!scene3d_simulations_advance(entry)) {
        scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    // model previews with no forward blending can resolve directly to the displayed texture.
    bool direct_color = p->fit_model && !p->effect_count;
    for (int i = 0; direct_color && i < p->mesh_count; i++)
        direct_color = !scene3d_transparent(p->meshes[i]);
    bool sampled_depth = false;
    // the history effect's depth capture reads the scene's depth as a depth input does
    for (unsigned i = 0; i < p->effect_count; i++) sampled_depth |= p->effects[i].depth_input || p->effects[i].history_input;
    // SH18: so does an after-view picture's depth-input content (only such content takes the flag)
    for (int i = 0; i < p->mesh_count; i++)
        sampled_depth |= p->meshes[i]->material->shader && p->meshes[i]->material->shader->depth_input;
    // SH17: antialias:false renders one-sample targets (a scene that antialiases in its post chain)
    unsigned samples = p->antialias ? 4 : 1;
    if (!entry->target.id || entry->direct_color_target != direct_color ||
        entry->hdr_sampled_depth != sampled_depth || entry->target_samples != samples ||
        entry->stats.raster_width != (unsigned)pixel_width ||
        entry->stats.raster_height != (unsigned)pixel_height) {
        // stage both buffers before retiring the previous size, including their peak live bytes.
        NativeGlResource hdr =
            native_gl_target(entry->graphics, (unsigned)pixel_width, (unsigned)pixel_height, samples, true, sampled_depth);
        NativeGlResource output = {};
        if (hdr.id) {
            output = direct_color ? native_gl_color_target(entry->graphics, (unsigned)pixel_width, (unsigned)pixel_height)
                                  : native_gl_target(entry->graphics, (unsigned)pixel_width, (unsigned)pixel_height, samples);
        }
        if (!output.id) {
            native_gl_release(entry->graphics, hdr);
            scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
            scene3d_retire_snapshot(entry);
            return nullptr;
        }
        native_gl_release(entry->graphics, entry->target);
        native_gl_release(entry->graphics, entry->hdr_target);
        entry->target = output;
        entry->hdr_target = hdr;
        entry->layer_target = {};
        entry->direct_color_target = direct_color;
        entry->hdr_sampled_depth = sampled_depth;
        entry->target_samples = samples;
    }
    // the upscale target, which a materialization allocates, follows the output size
    bool upscaled = output_width != pixel_width || output_height != pixel_height;
    if (entry->upscale.id && (!upscaled || entry->stats.output_width != (unsigned)output_width ||
                              entry->stats.output_height != (unsigned)output_height)) {
        native_gl_release(entry->graphics, entry->upscale);
        entry->upscale = {};
    }
    bool transmission_needed = false, transmission_active = false;
    for (int i = 0; i < p->mesh_count; i++) {
        auto* mesh = p->meshes[i];
        if (mesh->layer != SCENE_LAYER_SCENE || !mesh->material->transmission)
            continue;
        transmission_needed = true;
        transmission_active |= mesh->visible && mesh->material->physical_values[SCENE_TRANSMISSION] > 0;
    }
    if (!scene3d_post_prepare(entry, (unsigned)pixel_width, (unsigned)pixel_height) ||
        !scene3d_post_targets_prepare(entry) ||
        !scene3d_picture_prepare(entry, (unsigned)pixel_width, (unsigned)pixel_height) ||
        !scene3d_transmission_prepare(entry, (unsigned)pixel_width, (unsigned)pixel_height, transmission_needed)) {
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    float aspect = p->aspect > 0 ? p->aspect : vb.has_viewbox ? vb.width / vb.height : width / height;
    Scene3dVec eye = scene3d_point(p->camera_world, {});
    Scene3dVec target = p->camera_target, up = p->camera_up;
    float near_plane = p->near_plane, far_plane = p->far_plane;
    if (p->fit_model && !scene3d_fit_model(p, p->fov, aspect, &eye, &target, &near_plane, &far_plane)) {
        scene3d_fail(entry, "model has no frameable geometry");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    Scene3dMatrix view;
    if (!scene3d_camera(eye, target, up, &view)) {
        scene3d_fail(entry, "camera orientation is degenerate");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    Scene3dMatrix lens = p->orthographic ? scene3d_orthographic(p->view_height, aspect, near_plane, far_plane)
                                         : scene3d_perspective(p->fov, aspect, near_plane, far_plane);
    if (vb.has_viewbox) {
        RdtMatrix fit = svg_viewbox_transform(&vb, width, height, scene3d_text(root, "preserveAspectRatio"));
        if (!scene3d_text(root, "preserveAspectRatio"))
            fit = svg_viewbox_transform(&vb, width, height, scene3d_text(root, "preserveaspectratio"));
        Scene3dMatrix frame = scene3d_identity();
        frame.v[0] = fit.e11 * vb.width / width;
        frame.v[5] = fit.e22 * vb.height / height;
        frame.v[12] = fit.e11 * vb.width / width + 2 * fit.e13 / width - 1;
        frame.v[13] = 1 - fit.e22 * vb.height / height - 2 * fit.e23 / height;
        lens = scene3d_multiply(frame, lens);
    }
    Scene3dMatrix projection = scene3d_multiply(lens, view);
    // the environment capture and shadow maps first: the capture reuses the draw-record order, which
    // the view pass then re-sorts
    bool camera_shadows = false;
    for (unsigned i = 0; i < p->shadows.count; i++)
        camera_shadows |= p->shadows.slots[i].cascades > 1;
    for (int i = 0; i < p->mesh_count && p->shadows.count; i++)
        camera_shadows |= (p->meshes[i]->particle_billboard || p->meshes[i]->material->shader ||
                           p->meshes[i]->shadow_cull_distance > 0) && scene3d_casts(p->meshes[i]);
    if (((pose_changed || (!entry->environment_key && p->environment.address)) &&
         !scene3d_environment_capture(entry, root)) ||
        ((pose_changed || patch == SCENE_PATCH_ASSET || camera_shadows) &&
         !scene3d_shadow_passes(entry, view, lens, reproject || appearance_changed ||
                                patch == SCENE_PATCH_ASSET))) {
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    for (int i = 0; i < p->mesh_count; i++)
        p->meshes[i]->depth = scene3d_point(view, scene3d_point(p->meshes[i]->world, p->meshes[i]->geometry->center)).z;
    qsort(p->meshes, p->mesh_count, sizeof(Scene3dMesh*), scene3d_draw_compare);
    // the view vector for standard materials: toward the camera, a fixed direction when orthographic
    Scene3dVec toward = scene3d_sub(eye, target);
    scene3d_normalize(&toward);
    Scene3dPass pass = {&p->lights,
                        projection,
                        view,
                        {p->orthographic ? toward.x : eye.x, p->orthographic ? toward.y : eye.y,
                         p->orthographic ? toward.z : eye.z, p->orthographic ? 0.f : 1.f},
                        p->exposure,
                        p->environment_intensity,
                        0,
                        p->environment.address != nullptr,
                        &p->shadows,
                        ++entry->frame,
                        lens};
    pass.fog = &p->fog;
    bool show_skeleton, linear_transparency, sort_layers;
    if (!scene3d_flag(root, "linear-transparency", false, &linear_transparency)) {
        scene3d_fail(entry, "invalid linear transparency flag");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    if (!scene3d_flag(root, "sort-layers", false, &sort_layers) ||
        !scene3d_flag(root, "wireframe", false, &pass.wireframe) ||
        !scene3d_flag(root, "show-skeleton", false, &show_skeleton)) {
        scene3d_fail(entry, "invalid inspection flag");
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    pass.viewport[0] = width;
    pass.viewport[1] = height;
    for (int i = 0; i < p->lod_count; i++) {
        auto* lod = p->lods[i];
        auto* choice = lod->choice;
        choice->selected = scene3d_lod_level(lod->distances, lod->count, lod->hysteresis,
                                             scene3d_lod_distance(lod, eye), choice->selected, choice->initialized);
        choice->initialized = true;
    }
    transmission_active = false;
    bool transparent_visible = false;
    for (int i = 0; i < p->mesh_count; i++) {
        auto* mesh = p->meshes[i];
        mesh->view_visible = false;
        if (mesh->layer != SCENE_LAYER_SCENE)
            continue;
        // reserve every declared level's program before a camera reveals it; geometry remains retained.
        if (!mesh->material->shader) {
            Scene3dPass warm = pass;
            warm.tone = !linear_transparency && scene3d_transparent(mesh) && !mesh->material->transmission
                ? (unsigned)p->tone_mapping : 0;
            if (!scene3d_mesh_program(entry, warm, mesh, nullptr).id) {
                scene3d_retire_snapshot(entry);
                return nullptr;
            }
        }
        if (!mesh->visible)
            continue;
        if (!scene3d_lod_accepts(mesh, eye, 0)) {
            entry->stats.lod_skips++;
            continue;
        }
        mesh->view_visible = scene3d_mesh_in_view(entry, mesh, lens, view, pass.viewport);
        transparent_visible |= mesh->view_visible && scene3d_transparent(mesh) && !mesh->material->transmission;
        transmission_active |= mesh->view_visible && mesh->material->transmission &&
                               mesh->material->physical_values[SCENE_TRANSMISSION] > 0;
    }
    for (int i = 0; i < p->mesh_count; i++)
        if (p->meshes[i]->view_visible && !scene3d_particle_sort(entry, p->meshes[i], view)) {
            scene3d_retire_snapshot(entry);
            return nullptr;
        }
    if (!scene3d_draw_pictures(entry, pass)) {
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    float clear[4] = {};
    if (p->background_input) {
        // An opaque post chain needs scene radiance behind the geometry, including for extinction.
        for (unsigned c = 0; c < 3; c++)
            clear[c] = p->background[c] * p->background[3];
        clear[3] = 1.0f;
    }
    bool rendered = native_gl_begin(entry->graphics, entry->hdr_target, clear);
    for (int i = 0; rendered && i < p->mesh_count; i++)
        if (p->meshes[i]->view_visible && !scene3d_transparent(p->meshes[i]) && !p->meshes[i]->material->transmission)
            rendered = scene3d_draw_mesh(entry, pass, p->meshes[i]);
    if (rendered && transmission_active) {
        rendered = scene3d_post_pass(entry, entry->transmission_copy, entry->hdr_target, NATIVE_GL_BIND_TARGET,
                                     entry->transmission_target, (unsigned)pixel_width, (unsigned)pixel_height, false,
                                     nullptr, {}, false) &&
                   native_gl_begin(entry->graphics, entry->hdr_target, nullptr);
        if (rendered) {
            pass.transmission = entry->transmission_target;
            entry->stats.transmission_captures++;
        }
    }
    memcpy(pass.background, p->background, sizeof(pass.background));
    pass.frame = ++entry->frame;
    // alpha coverage blends transmissive surfaces once in linear light, before tone mapping.
    for (int i = 0; rendered && i < p->mesh_count; i++)
        if (p->meshes[i]->view_visible && p->meshes[i]->material->transmission)
            rendered = scene3d_draw_mesh(entry, pass, p->meshes[i]);
    // opt-in transparent draws share the HDR scene before its linear effects.
    if (linear_transparency) {
        pass.frame = ++entry->frame;
        if (rendered) rendered = scene3d_draw_transparency(entry, pass, entry->hdr_target, sort_layers);
    }
    // SH18: after-view pictures read the finished view's depth, and the chain reads them
    if (rendered)
        rendered = scene3d_draw_pictures(entry, pass, true, entry->hdr_target, (unsigned)pixel_width,
                                         (unsigned)pixel_height);
    NativeGlResource processed = {};
    if (rendered)
        rendered = scene3d_post_linear(entry, root, render_scale, pass, &processed) && scene3d_output(entry, p, processed);
    // only forward transparent draws read the opaque pass's per-sample depth.
    if (rendered && transparent_visible && !linear_transparency)
        rendered = native_gl_copy_depth(entry->graphics, entry->hdr_target, entry->target);
    pass.tone = (unsigned)p->tone_mapping;
    pass.display_output = true;
    pass.frame = ++entry->frame;
    if (rendered && !linear_transparency)
        rendered = scene3d_draw_transparency(entry, pass, entry->target, sort_layers);
    if (rendered && show_skeleton)
        rendered = scene3d_draw_skeleton(entry, root, projection);
    NativeGlResource published = {};
    if (rendered)
        rendered = scene3d_post_display(entry, &published);
    // Every frame publishes its target at the density it rendered, since a later composited frame may
    // present it unchanged; the snapshot, at the output size, is filled when a consumer reads it.
    bool publication = rendered && native_gl_publish(entry->graphics, published,
                                                       !ui->headless && !ui->export_native_graphics);
    ImageSurface* snapshot = !publication ? nullptr
        : image_surface_create((int)output_width, (int)output_height); // INT_CAST_OK: target pixel extents
    if (!snapshot) {
        if (!entry->diagnostic[0])
            scene3d_fail(entry, native_gl_diagnostic(entry->graphics));
        scene3d_retire_snapshot(entry);
        return nullptr;
    }
    // a deferred snapshot already has the representation its readback will fill
    snapshot->alpha_mode = IMAGE_ALPHA_PREMULTIPLIED;
    // retire the generation while leases keep old pixels available to in-flight/retained consumers.
    scene3d_retire_snapshot(entry);
    image_surface_snapshot_publish(snapshot);
    entry->snapshot = snapshot;
    entry->published = published;
    entry->snapshot_pending = true;
    entry->snapshot_generation++;
    entry->width = width;
    entry->height = height;
    entry->scale = raster_scale;
    if (attribute_scope && scoped.epoch == root->doc->mutation_epoch)
        scoped.publish_attributes(p);
    else if (source_valid && scan.epoch == root->doc->mutation_epoch)
        scan.publish(p);
    else if (camera_only && observed_epoch == root->doc->mutation_epoch)
        p->source_epoch = observed_epoch;
    entry->mutation_epoch = root->doc->mutation_epoch;
    entry->source_generation = root->layer_generation;
    entry->source_key = source_key;
    entry->appearance_key = keys.appearance;
    entry->transform_key = keys.transforms;
    entry->animated_generation = scene3d_animation_generation(entry->animation);
    entry->drawn_uv_time = uv_time;
    entry->physical_generation = scene3d_physics_generation(entry->physics);
    entry->particle_generation = scene3d_particles_generation(entry->particles);
    entry->stats.projection_generation = entry->projection_generation;
    entry->stats.snapshot_generation = entry->snapshot_generation;
    entry->stats.meshes = p->mesh_count;
    entry->stats.geometries = p->geometry_count;
    entry->stats.textures = p->texture_count;
    entry->stats.raster_width = (unsigned)pixel_width;
    entry->stats.raster_height = (unsigned)pixel_height;
    entry->stats.output_width = (unsigned)output_width;
    entry->stats.output_height = (unsigned)output_height;
    entry->stats.camera_aspect = aspect;
    entry->diagnostic[0] = 0;
    // a frame for a CPU consumer reads back now, from the stats this frame recorded
    if (materialize && !scene3d_materialize_entry(entry))
        return nullptr;
    return snapshot;
}

void scene3d_prepare_document(DomDocument* document, UiContext* ui, float raster_scale) {
    scene3d_collect(document);
    Scene3dRegistry* registry = scene3d_registry(document, false);
    if (!registry)
        return;
    for (Scene3dEntry* entry = registry->entries; entry; entry = entry->next) {
        DomNode* node = dom_node_ref_validate(document, entry->root);
        if (node && node->is_element()) {
            BlockBlot origin = {};
            Rect rect = render_geometry_block_content_rect(&origin, (ViewBlock*)node->as_element(), 1);
            if (!scene3d_source_unchanged(node->as_element(), &entry->mutation_epoch, entry->source_generation) ||
                entry->animated_generation != scene3d_animation_generation(entry->animation) ||
                entry->physical_generation != scene3d_physics_generation(entry->physics) ||
                entry->particle_generation != scene3d_particles_generation(entry->particles) ||
                entry->width != rect.width || entry->height != rect.height || entry->scale != raster_scale)
                // a live window that composites scenes reads them back only when a CPU consumer asks
                scene3d_frame(node->as_element(), ui, rect.width, rect.height, raster_scale,
                              !ui_context_gpu_compositor(ui));
        }
    }
}

// The GPU presenter draws the scene's published target in place of its snapshot when nothing between the
// scene and the window needs its pixels on the CPU (Radiant_Design_GPU_Compositor C1); the scene renders
// first, leaving its snapshot to be filled only if a CPU consumer reads it.
static bool scene3d_composite_content(RasterRenderContext* context, ViewBlock* view, Rect rect) {
    if (!context->compositor.get() || rect.width <= 0 || rect.height <= 0)
        return false;
    DomElement* root = view->as_element();
    float scale = context->raster_scale;
    CompositorSource source = {};
    source.element = root;
    source.materialize = scene3d_materialize;
    source.snapshot = scene3d_frame(root, context->ui_context, rect.width / scale, rect.height / scale, scale, false);
    if (source.snapshot)
        scene3d_external_image(root, &source.producer, &source.image, &source.opaque, &source.upsampled);
    return render_compositor_cut(context, view, rect, &source);
}

void render_scene3d_content(RasterRenderContext* context, ViewBlock* view) {
    if (!context || !view || !view->is_element())
        return;
    Rect rect = render_geometry_block_content_rect(&context->block, view, context->raster_scale);
    if (scene3d_composite_content(context, view, rect))
        return;
    ImageSurface* image = scene3d_snapshot(view->as_element(), context->ui_context, rect.width / context->raster_scale,
                                           rect.height / context->raster_scale, context->raster_scale);
    if (image)
        render_surface_content(context, view, image);
    // an invalid scene aborts file export; live documents must remain usable for repair and diagnostics.
    else if (rect.width > 0 && rect.height > 0 && context->ui_context->export_native_graphics)
        context->ui_context->render_failed = true;
}

// Vector exports embed the same generation-owned snapshot used by live raster presentation.
bool scene3d_paint_content(PaintList* paint, UiContext* ui, ViewBlock* view, float x, float y) {
    if (!paint || !ui || !view)
        return false;
    BlockBlot parent = {};
    parent.x = x - view->x;
    parent.y = y - view->y;
    Rect rect = render_geometry_block_content_rect(&parent, view, 1);
    if (rect.width <= 0 || rect.height <= 0)
        return true;
    ImageSurface* image =
        scene3d_snapshot(view->as_element(), ui, rect.width, rect.height, ui_context_raster_scale(ui));
    if (!image) {
        ui->render_failed = true;
        return false;
    }
    paint_draw_image_resource(paint, image, rect.x, rect.y, rect.width, rect.height, 255, nullptr);
    return true;
}
