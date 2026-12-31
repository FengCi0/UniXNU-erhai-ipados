// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <metal_stdlib>
using namespace metal;

// Inverse of nm_ycbcr_fs with codes=1, norm_mul=1, sub=0.
// Preserve raw codes. No transfer function, filtering or YUV matrix.
vertex float4 erhai_rb4_vs(uint vertexID [[vertex_id]]) {
    return float4(vertexID == 1 ? 3.0f : -1.0f, vertexID == 2 ? 3.0f : -1.0f, 0, 1);
}
struct ErhaiPlanes {
    float4 g [[color(0)]];
    float4 br [[color(1)]];
};
fragment ErhaiPlanes erhai_rb4_store(float4 position [[position]],
                                     texture2d<float, access::read> rgba [[texture(0)]]) {
    float4 c = rgba.read(uint2(position.xy));
    return {float4(c.g, 0, 0, 1), float4(c.b, c.r, 0, 1)};
}
