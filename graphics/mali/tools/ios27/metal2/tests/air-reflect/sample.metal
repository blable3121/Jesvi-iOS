// tools/ios27/metal2/tests/air-reflect/sample.metal: our own kernels in the shapes Core Image's have (a colour kernel, a kernel
// that samples, a warp kernel), plus a function of every other kind of argument. air-reflect-test.sh compiles it where a Metal
// toolchain exists and compares what AirReflect.h reads with sample.expected (which is what a real Metal device reports for
// these functions through -returnType / -arguments).
#include <metal_stdlib>
using namespace metal;
namespace coreimage {
struct sampler { texture2d<float> t; metal::sampler s; float4x4 m; float4 e; };
struct destination { float2 c; };
}
struct inner { float3x3 m; half4 h; bool b; };
struct outer { inner i[2]; uint u; short s; ushort us; char c; uchar uc; long l; ulong ul; int4 iv; uint3 uv; bool2 bv; half3x3 hm;
               float2x4 f24; texture2d<half, access::read> tr; texture3d<float, access::write> t3; depth2d<float> td;
               constant float3x3& rm; };   // a reference, as Core Image's own sampler struct holds its matrix
[[stitchable]] float4 k1(float4 s, float a) { return s * a; }
[[stitchable]] float4 k2(coreimage::sampler src, float2 p, float3 q, coreimage::destination d)
{ return src.t.sample(src.s, (src.m * float4(p, 0, 1)).xy) * q.x + float4(d.c, 0, 0) + src.e; }
[[stitchable]] float2 w1(float2 p, int n, half4 h) { return p * float(n) + float2(h.xy); }
[[stitchable]] void t2(float4 a) { }
[[visible]] float4 v1(float4 a, int b) { return a * float(b); }
[[stitchable]] half4 big(outer o, bool b, constant float *p, texture2d<float> t, sampler s)
{ return half4(t.sample(s, float2(o.u, p[0])) * float(b)); }
