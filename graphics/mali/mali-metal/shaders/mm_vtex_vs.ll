; mm_vtex_vs: vertex function sampling a 2D texture (MapKit::SnapshotService's stage 1 texture).
; Mirrors mm_tri_vs with a [[texture(0)]] + [[sampler(0)]] sampled at in.uv and passed to the fragment stage.
; Hand-written, MIT.

source_filename = "mm_vtex_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <{ <4 x float>, <2 x float> }> @mm_vtex_vs(<2 x float> %pos, <2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %smp) local_unnamed_addr {
  %x = extractelement <2 x float> %pos, i32 0
  %y = extractelement <2 x float> %pos, i32 1
  %v0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %v1 = insertelement <4 x float> %v0, float %y, i32 1
  %s = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %col = extractvalue { <4 x float>, i8 } %s, 0
  %outuv = shufflevector <4 x float> %col, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %v1, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %outuv, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_vtex_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.vertex_output", !"generated(2uvDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{!7, !8, !9, !10}
!7 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"position"}
!8 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!9 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"tex"}
!10 = !{i32 3, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
