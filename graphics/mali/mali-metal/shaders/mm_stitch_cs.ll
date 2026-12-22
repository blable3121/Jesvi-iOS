; mm_stitch_cs: a kernel of the shape a stitched function graph has -- one module whose entry keeps calls to
; functions of the module instead of having them inlined, and writes its result to a texture. Hand-written, ours,
; MIT: nothing in it comes from Apple; only the SHAPE of the metadata and of the intrinsics' signatures is Apple's
; convention. As Metal would write it:
;
;     struct source { texture2d<float> t; sampler s; const float4 *tint; float2 scale; };
;
;     static bool   outside(uint2 gid, float4 rect)   { return gid.x >= rect.z || gid.y >= rect.w; }
;     static source make_source(texture2d<float> t, sampler s, const float4 *tint, float2 scale)
;                                                     { return {t, s, tint, scale}; }
;     static float4 tinted(source src, float2 p)      { return src.t.sample(src.s, p * src.scale) * *src.tint; }
;
;     kernel void mm_stitch_cs(constant void *u        [[buffer(0)]],        // float4 rect; float4 tint
;                              uint2 gid               [[thread_position_in_grid]],
;                              sampler s               [[sampler(0)]],
;                              texture2d<float, access::write> out [[texture(0)]],
;                              texture2d<float> in     [[texture(1)]])
;     {
;       if (outside(gid, ((const float4 *)u)[0]))
;         return;
;       source src = make_source(in, s, (const float4 *)u + 1, float2(0.125));
;       out.write(tinted(src, float2(gid) + 0.5), gid);
;     }
;
; What each callee is here for:
;   mm.outside      returns an i1 (`zeroext i1`): the condition of the entry's branch comes out of a call
;   mm.make_source  returns a struct that holds a texture, a sampler and a pointer into the constant buffer: pointers
;                   cross the call's return inside a value
;   mm.tinted       takes those members back as arguments, samples and reads the buffer through the pointer
; and the entry ends in a texture write (a v6 attribute image).

source_filename = "mm_stitch_cs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%mm.texture = type { ptr addrspace(1) }
%mm.sampler = type { ptr addrspace(2) }
%mm.source = type { %mm.texture, %mm.sampler, ptr addrspace(2), <2 x float> }

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)

define internal fastcc zeroext i1 @mm.outside(<2 x i32> %gid, <4 x float> %rect) unnamed_addr noinline {
  %gf = uitofp <2 x i32> %gid to <2 x float>
  %gx = extractelement <2 x float> %gf, i32 0
  %gy = extractelement <2 x float> %gf, i32 1
  %rz = extractelement <4 x float> %rect, i32 2
  %rw = extractelement <4 x float> %rect, i32 3
  %ox = fcmp oge float %gx, %rz
  %oy = fcmp oge float %gy, %rw
  %o = or i1 %ox, %oy
  ret i1 %o
}

define internal fastcc %mm.source @mm.make_source(ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(2) %tint, <2 x float> %scale) unnamed_addr noinline {
  %a = insertvalue %mm.source undef, ptr addrspace(1) %t, 0, 0
  %b = insertvalue %mm.source %a, ptr addrspace(2) %s, 1, 0
  %c = insertvalue %mm.source %b, ptr addrspace(2) %tint, 2
  %d = insertvalue %mm.source %c, <2 x float> %scale, 3
  ret %mm.source %d
}

define internal fastcc <4 x float> @mm.tinted(ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(2) %tint, <2 x float> %scale, <2 x float> %p) unnamed_addr noinline {
  %uv = fmul <2 x float> %p, %scale
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %k = load <4 x float>, ptr addrspace(2) %tint, align 16
  %m = fmul <4 x float> %v, %k
  ret <4 x float> %m
}

define void @mm_stitch_cs(ptr addrspace(2) %u, <2 x i32> %gid, ptr addrspace(2) %s, ptr addrspace(1) %out, ptr addrspace(1) %in) local_unnamed_addr {
entry:
  %rect = load <4 x float>, ptr addrspace(2) %u, align 16
  %o = call fastcc zeroext i1 @mm.outside(<2 x i32> %gid, <4 x float> %rect)
  br i1 %o, label %done, label %draw

draw:
  %tint = getelementptr inbounds <4 x float>, ptr addrspace(2) %u, i64 1
  %src = call fastcc %mm.source @mm.make_source(ptr addrspace(1) %in, ptr addrspace(2) %s, ptr addrspace(2) %tint, <2 x float> <float 1.250000e-01, float 1.250000e-01>)
  %st = extractvalue %mm.source %src, 0, 0
  %ss = extractvalue %mm.source %src, 1, 0
  %sk = extractvalue %mm.source %src, 2
  %sc = extractvalue %mm.source %src, 3
  %gf = uitofp <2 x i32> %gid to <2 x float>
  %p = fadd <2 x float> %gf, <float 5.000000e-01, float 5.000000e-01>
  %c = call fastcc <4 x float> @mm.tinted(ptr addrspace(1) %st, ptr addrspace(2) %ss, ptr addrspace(2) %sk, <2 x float> %sc, <2 x float> %p)
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x float> %c, i32 0, i32 0)
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_stitch_cs, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"void", !"air.arg_name", !"u"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!7 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!8 = !{i32 3, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"out"}
!9 = !{i32 4, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"in"}
