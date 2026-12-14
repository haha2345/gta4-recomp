/*
 * runtime/d3d9_bridge/d3dx9_c_bridge.cpp
 *
 * Thin extern "C" bridge exposing gta4::d3dx9 math functions (from d3dx9_math.cpp)
 * to d3d9_shim.c and d3d9_ctab.c.
 */
#include "d3dx9_math.h"

extern "C" {

void *gta4_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2) {
    return gta4::d3dx9::matrix_multiply(
        static_cast<gta4::d3dx9::Mat4 *>(out),
        static_cast<const gta4::d3dx9::Mat4 *>(m1),
        static_cast<const gta4::d3dx9::Mat4 *>(m2));
}

void *gta4_d3dx9_matrix_inverse(void *out, float *out_det, const void *m) {
    return gta4::d3dx9::matrix_inverse(
        static_cast<gta4::d3dx9::Mat4 *>(out),
        out_det,
        static_cast<const gta4::d3dx9::Mat4 *>(m));
}

void *gta4_d3dx9_matrix_rotation_axis(void *out, const void *axis, float angle) {
    return gta4::d3dx9::matrix_rotation_axis(
        static_cast<gta4::d3dx9::Mat4 *>(out),
        static_cast<const gta4::d3dx9::Vec3 *>(axis),
        angle);
}

void *gta4_d3dx9_matrix_look_at_rh(void *out, const void *eye, const void *at, const void *up) {
    return gta4::d3dx9::matrix_look_at_rh(
        static_cast<gta4::d3dx9::Mat4 *>(out),
        static_cast<const gta4::d3dx9::Vec3 *>(eye),
        static_cast<const gta4::d3dx9::Vec3 *>(at),
        static_cast<const gta4::d3dx9::Vec3 *>(up));
}

void *gta4_d3dx9_quaternion_rotation_matrix(void *out, const void *m) {
    return gta4::d3dx9::quaternion_rotation_matrix(
        static_cast<gta4::d3dx9::Quat *>(out),
        static_cast<const gta4::d3dx9::Mat4 *>(m));
}

void *gta4_d3dx9_plane_from_points(void *out, const void *v1, const void *v2, const void *v3) {
    return gta4::d3dx9::plane_from_points(
        static_cast<gta4::d3dx9::Plane *>(out),
        static_cast<const gta4::d3dx9::Vec3 *>(v1),
        static_cast<const gta4::d3dx9::Vec3 *>(v2),
        static_cast<const gta4::d3dx9::Vec3 *>(v3));
}

void gta4_d3dx9_matrix_transpose(void *out, const void *m) {
    gta4::d3dx9::matrix_transpose(
        static_cast<gta4::d3dx9::Mat4 *>(out),
        static_cast<const gta4::d3dx9::Mat4 *>(m));
}

void gta4_d3dx9_matrix_transpose_array(void *out, const void *src, uint32_t count) {
    gta4::d3dx9::matrix_transpose_array(
        static_cast<gta4::d3dx9::Mat4 *>(out),
        static_cast<const gta4::d3dx9::Mat4 *>(src),
        count);
}

/* Compatibility aliases */
void *dw8_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2) {
    return gta4_d3dx9_matrix_multiply(out, m1, m2);
}
void *dw8_d3dx9_matrix_inverse(void *out, float *out_det, const void *m) {
    return gta4_d3dx9_matrix_inverse(out, out_det, m);
}
void *dw8_d3dx9_matrix_rotation_axis(void *out, const void *axis, float angle) {
    return gta4_d3dx9_matrix_rotation_axis(out, axis, angle);
}
void *dw8_d3dx9_matrix_look_at_rh(void *out, const void *eye, const void *at, const void *up) {
    return gta4_d3dx9_matrix_look_at_rh(out, eye, at, up);
}
void *dw8_d3dx9_quaternion_rotation_matrix(void *out, const void *m) {
    return gta4_d3dx9_quaternion_rotation_matrix(out, m);
}
void *dw8_d3dx9_plane_from_points(void *out, const void *v1, const void *v2, const void *v3) {
    return gta4_d3dx9_plane_from_points(out, v1, v2, v3);
}
void dw8_d3dx9_matrix_transpose(void *out, const void *m) {
    gta4_d3dx9_matrix_transpose(out, m);
}
void dw8_d3dx9_matrix_transpose_array(void *out, const void *src, uint32_t count) {
    gta4_d3dx9_matrix_transpose_array(out, src, count);
}

} /* extern "C" */
