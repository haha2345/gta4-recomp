/*
 * runtime/d3d9_bridge/d3dx9_math.h
 *
 * Clean-room D3DX9 math routines accelerated by DirectXMath (SSE2 / ARM64 NEON).
 */
#pragma once
#include <cstdint>

namespace gta4::d3dx9 {

struct Vec3 {
    float x, y, z;
};

struct Quat {
    float x, y, z, w;
};

struct Plane {
    float a, b, c, d;
};

// Row-major 4x4 matrix matching D3DXMATRIX layout
struct Mat4 {
    float m[4][4];
};

Mat4* matrix_multiply(Mat4* out, const Mat4* m1, const Mat4* m2);
Mat4* matrix_inverse(Mat4* out, float* out_det, const Mat4* m);
Mat4* matrix_rotation_axis(Mat4* out, const Vec3* axis, float angle);
Mat4* matrix_look_at_rh(Mat4* out, const Vec3* eye, const Vec3* at, const Vec3* up);
Quat* quaternion_rotation_matrix(Quat* out, const Mat4* m);
Plane* plane_from_points(Plane* out, const Vec3* v1, const Vec3* v2, const Vec3* v3);

// SIMD 4x4 matrix transpose helpers backed by DirectX::XMMatrixTranspose (SSE2 / ARM64 NEON)
void matrix_transpose(Mat4* out, const Mat4* m);
void matrix_transpose_array(Mat4* out, const Mat4* src, uint32_t count);

} // namespace gta4::d3dx9

namespace dw8 {
namespace d3dx9 = ::gta4::d3dx9;
}
