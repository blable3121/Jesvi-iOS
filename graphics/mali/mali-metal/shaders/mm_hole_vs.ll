; mm_hole_vs: mm_tint_vs with an output it never writes ahead of uv, for the encoder's varying records (N8):
;
;     struct Out { float4 position [[position]]; float4 dead; float2 uv; };
;     vertex Out mm_hole_vs(In in [[stage_in]], constant float2 &offset [[buffer(1)]])
;     { Out o; o.position = float4(in.position + offset, 0, 1); o.uv = in.uv; return o; }  // o.dead left undefined
;
; The compiler numbers dead before it removes its (undefined) store, so the vertex function's varying layout has an
; empty slot, as QuartzCore's Vfx vertex functions have. Hand-written, ours, MIT.

source_filename = "mm_hole_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <4 x float>, <2 x float> }> @mm_hole_vs(<2 x float> %pos, <2 x float> %uv, ptr addrspace(2) noalias nocapture readonly align 8 dereferenceable(8) %offset) local_unnamed_addr {
  %o = load <2 x float>, ptr addrspace(2) %offset, align 8
  %p = fadd <2 x float> %pos, %o
  %x = extractelement <2 x float> %p, i32 0
  %y = extractelement <2 x float> %p, i32 1
  %v0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %x, i32 0
  %v1 = insertelement <4 x float> %v0, float %y, i32 1
  %r0 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> undef, <4 x float> %v1, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> %r0, <2 x float> %uv, 2
  ret <{ <4 x float>, <4 x float>, <2 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_hole_vs, !3, !6}
!3 = !{!4, !10, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!10 = !{!"air.vertex_output", !"generated(4deadDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"dead"}
!5 = !{!"air.vertex_output", !"generated(2uvDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{!7, !8, !9}
!7 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"position"}
!8 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!9 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"offset"}
