/*
 * runtime/d3d9_bridge/d3dx9_math.cpp
 *
 * D3DX9 math routines (plus batch transpose helpers for CTAB),
 * accelerated via Microsoft's official MIT-licensed DirectXMath library
 * (x86_64 SSE2/AVX2 & ARM64 NEON intrinsics).
 *
 * Guest 32-bit pointers are only guaranteed 4-byte aligned, so all loads/stores use
 * unaligned XMLoadFloat4x4 / XMStoreFloat4x4 / XMLoadFloat3 / XMStoreFloat4.
 */
#include "d3dx9_math.h"
#include <DirectXMath.h>
#include <cmath>

namespace gta4::d3dx9 {

static_assert(sizeof(Vec3)  == sizeof(DirectX::XMFLOAT3),   "Vec3 layout must match XMFLOAT3");
static_assert(sizeof(Quat)  == sizeof(DirectX::XMFLOAT4),   "Quat layout must match XMFLOAT4");
static_assert(sizeof(Plane) == sizeof(DirectX::XMFLOAT4),   "Plane layout must match XMFLOAT4");
static_assert(sizeof(Mat4)  == sizeof(DirectX::XMFLOAT4X4), "Mat4 layout must match XMFLOAT4X4");

Mat4* matrix_multiply(Mat4* out, const Mat4* m1, const Mat4* m2) {
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m1));
    XMMATRIX b = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m2));
    XMMATRIX r = XMMatrixMultiply(a, b);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), r);
    return out;
}

Mat4* matrix_inverse(Mat4* out, float* out_det, const Mat4* m) {
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m));
    XMVECTOR det_vec;
    XMMATRIX inv = XMMatrixInverse(&det_vec, a);
    float det = XMVectorGetX(det_vec);
    if (out_det) *out_det = det;
    if (!(std::fabs(det) > 1e-30f && std::isfinite(det))) return nullptr;
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), inv);
    return out;
}

Mat4* matrix_rotation_axis(Mat4* out, const Vec3* axis, float angle) {
    using namespace DirectX;
    XMVECTOR v = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(axis));
    XMVECTOR norm = XMVector3Normalize(v);
    XMMATRIX r = XMMatrixRotationNormal(norm, angle);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), r);
    return out;
}

Mat4* matrix_look_at_rh(Mat4* out, const Vec3* eye, const Vec3* at, const Vec3* up) {
    using namespace DirectX;
    XMVECTOR v_eye = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(eye));
    XMVECTOR v_at  = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(at));
    XMVECTOR v_up  = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(up));
    XMVECTOR dir   = XMVectorSubtract(v_eye, v_at);
    if (__builtin_expect(XMVector3Equal(dir, XMVectorZero()) || XMVector3Equal(v_up, XMVectorZero()), 0)) {
        XMVECTOR zaxis = XMVector3Normalize(dir);
        XMVECTOR xaxis = XMVector3Normalize(XMVector3Cross(v_up, zaxis));
        XMVECTOR yaxis = XMVector3Cross(zaxis, xaxis);
        XMMATRIX cols;
        cols.r[0] = XMVectorSetW(xaxis, -XMVectorGetX(XMVector3Dot(xaxis, v_eye)));
        cols.r[1] = XMVectorSetW(yaxis, -XMVectorGetX(XMVector3Dot(yaxis, v_eye)));
        cols.r[2] = XMVectorSetW(zaxis, -XMVectorGetX(XMVector3Dot(zaxis, v_eye)));
        cols.r[3] = g_XMIdentityR3.v;
        XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), XMMatrixTranspose(cols));
        return out;
    }
    XMMATRIX r = XMMatrixLookAtRH(v_eye, v_at, v_up);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), r);
    return out;
}

Quat* quaternion_rotation_matrix(Quat* out, const Mat4* m) {
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m));
    XMVECTOR q = XMQuaternionRotationMatrix(a);
    XMStoreFloat4(reinterpret_cast<XMFLOAT4*>(out), q);
    return out;
}

Plane* plane_from_points(Plane* out, const Vec3* v1, const Vec3* v2, const Vec3* v3) {
    using namespace DirectX;
    XMVECTOR p1 = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v1));
    XMVECTOR p2 = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v2));
    XMVECTOR p3 = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v3));
    XMVECTOR pl = XMPlaneFromPoints(p1, p2, p3);
    XMStoreFloat4(reinterpret_cast<XMFLOAT4*>(out), pl);
    return out;
}

void matrix_transpose(Mat4* out, const Mat4* m) {
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m));
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), XMMatrixTranspose(a));
}

void matrix_transpose_array(Mat4* out, const Mat4* src, uint32_t count) {
    using namespace DirectX;
    const XMFLOAT4X4* s = reinterpret_cast<const XMFLOAT4X4*>(src);
    XMFLOAT4X4*       d = reinterpret_cast<XMFLOAT4X4*>(out);
    for (uint32_t i = 0; i < count; ++i) {
        XMMATRIX a = XMLoadFloat4x4(&s[i]);
        XMStoreFloat4x4(&d[i], XMMatrixTranspose(a));
    }
}

} // namespace gta4::d3dx9
