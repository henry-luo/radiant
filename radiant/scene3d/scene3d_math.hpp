#pragma once
#include "lib/scene3d_math.hpp"

// Invert projection and viewbox matrices with partial pivoting in double precision.
inline bool scene3d_inverse(const Scene3dMatrix& matrix, Scene3dMatrix* inverse) {
    double rows[4][8] = {};
    for (unsigned r = 0; r < 4; r++) {
        for (unsigned c = 0; c < 4; c++) rows[r][c] = matrix.v[c * 4 + r];
        rows[r][4 + r] = 1;
    }
    for (unsigned c = 0; c < 4; c++) {
        unsigned pivot = c;
        for (unsigned r = c + 1; r < 4; r++)
            if (fabs(rows[r][c]) > fabs(rows[pivot][c])) pivot = r;
        if (!isfinite(rows[pivot][c]) || fabs(rows[pivot][c]) < 1e-15) return false;
        if (pivot != c) for (unsigned i = 0; i < 8; i++) {
            double tmp = rows[c][i]; rows[c][i] = rows[pivot][i]; rows[pivot][i] = tmp;
        }
        double divisor = rows[c][c];
        for (unsigned i = 0; i < 8; i++) rows[c][i] /= divisor;
        for (unsigned r = 0; r < 4; r++) if (r != c) {
            double factor = rows[r][c];
            for (unsigned i = 0; i < 8; i++) rows[r][i] -= factor * rows[c][i];
        }
    }
    for (unsigned r = 0; r < 4; r++) for (unsigned c = 0; c < 4; c++) {
        inverse->v[c * 4 + r] = (float)rows[r][4 + c];
        if (!isfinite(inverse->v[c * 4 + r])) return false;
    }
    return true;
}

inline float scene3d_point_component(const float* row, Scene3dVec p, float w) {
    return row[0] * p.x + row[4] * p.y + row[8] * p.z + row[12] * w;
}
inline Scene3dVec scene3d_point(const Scene3dMatrix& m, Scene3dVec p, float w = 1) {
    return {scene3d_point_component(m.v, p, w), scene3d_point_component(m.v + 1, p, w),
            scene3d_point_component(m.v + 2, p, w)};
}
inline void scene3d_include(Scene3dVec point, Scene3dVec* lo, Scene3dVec* hi) {
    *lo = {fminf(lo->x, point.x), fminf(lo->y, point.y), fminf(lo->z, point.z)};
    *hi = {fmaxf(hi->x, point.x), fmaxf(hi->y, point.y), fmaxf(hi->z, point.z)};
}
// an enclosing AABB may overdraw; uncertain/overflowed bounds must never remove visible geometry.
inline bool scene3d_clip_bounds(const Scene3dMatrix& lens, Scene3dVec lo, Scene3dVec hi, float margin_x = 0,
                                float margin_y = 0) {
    if (!isfinite(lo.x) || !isfinite(lo.y) || !isfinite(lo.z) || !isfinite(hi.x) || !isfinite(hi.y) ||
        !isfinite(hi.z) || lo.x > hi.x || lo.y > hi.y || lo.z > hi.z || !isfinite(margin_x) || !isfinite(margin_y))
        return true;
    unsigned intersects = 0;
    for (unsigned corner = 0; corner < 8; corner++) {
        double p[] = {corner & 1 ? hi.x : lo.x, corner & 2 ? hi.y : lo.y, corner & 4 ? hi.z : lo.z, 1}, clip[4] = {};
        for (unsigned r = 0; r < 4; r++)
            for (unsigned c = 0; c < 4; c++)
                clip[r] += (double)lens.v[c * 4 + r] * p[c];
        double x = clip[0], y = clip[1], z = clip[2], w = clip[3],
               scale = fmax(1, fmax(fmax(fabs(x), fabs(y)), fmax(fabs(z), fabs(w))));
        if (!isfinite(scale) || !isfinite(x) || !isfinite(y) || !isfinite(z) || !isfinite(w))
            return true;
        double planes[] = {w + x + margin_x * fabs(w),
                           w - x + margin_x * fabs(w),
                           w + y + margin_y * fabs(w),
                           w - y + margin_y * fabs(w),
                           w + z,
                           w - z};
        for (unsigned plane = 0; plane < 6; plane++)
            if (planes[plane] >= -1e-6 * scale)
                intersects |= 1u << plane;
    }
    return intersects == 63;
}
inline unsigned scene3d_lod_level(const float* distances, unsigned count, float hysteresis, double distance,
                                  unsigned previous, bool initialized) {
    unsigned level = initialized ? previous : 0;
    if (!initialized) {
        while (level + 1 < count && distance >= distances[level + 1])
            level++;
        return level;
    }
    while (level + 1 < count && distance >= (double)distances[level + 1] * (1.0 + hysteresis))
        level++;
    while (level && distance < (double)distances[level] * (1.0 - hysteresis))
        level--;
    return level;
}
inline bool scene3d_camera(Scene3dVec eye, Scene3dVec target, Scene3dVec up, Scene3dMatrix* view) {
    Scene3dVec z = scene3d_sub(eye, target);
    if (!scene3d_normalize(&z))
        return false;
    Scene3dVec x = scene3d_cross(up, z);
    if (!scene3d_normalize(&x))
        return false;
    Scene3dVec y = scene3d_cross(z, x);
    *view = scene3d_identity();
    view->v[0] = x.x;
    view->v[4] = x.y;
    view->v[8] = x.z;
    view->v[12] = -scene3d_dot(x, eye);
    view->v[1] = y.x;
    view->v[5] = y.y;
    view->v[9] = y.z;
    view->v[13] = -scene3d_dot(y, eye);
    view->v[2] = z.x;
    view->v[6] = z.y;
    view->v[10] = z.z;
    view->v[14] = -scene3d_dot(z, eye);
    return true;
}
inline Scene3dMatrix scene3d_perspective(float fov, float aspect, float near_plane, float far_plane) {
    Scene3dMatrix m = {};
    float f = 1 / tanf(fov * .00872664625997165f);
    m.v[0] = f / aspect;
    m.v[5] = f;
    // glTF permits omitted zfar; use the analytic limit rather than an arbitrary distant plane.
    if (isinf(far_plane)) {
        m.v[10] = -1;
        m.v[11] = -1;
        m.v[14] = -2 * near_plane;
        return m;
    }
    m.v[10] = (far_plane + near_plane) / (near_plane - far_plane);
    m.v[11] = -1;
    m.v[14] = 2 * far_plane * near_plane / (near_plane - far_plane);
    return m;
}
// view_height is the full vertical span, independent of distance from the camera.
inline Scene3dMatrix scene3d_orthographic(float view_height, float aspect, float near_plane, float far_plane) {
    Scene3dMatrix m = scene3d_identity();
    m.v[0] = 2 / (view_height * aspect);
    m.v[5] = 2 / view_height;
    m.v[10] = 2 / (near_plane - far_plane);
    m.v[14] = (far_plane + near_plane) / (near_plane - far_plane);
    return m;
}
