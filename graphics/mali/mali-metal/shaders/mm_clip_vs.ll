; mm_clip_vs: vertex shader with a 2-plane [[clip_distance]] array (float[2])
; and a colour varying, matching DaVinci::elevatedStrokeWithDistance_vertex.
; Hand-written, MIT.

source_filename = "mm_clip_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, [2 x float], <2 x float> }> @mm_clip_vs(<2 x float> %pos, <2 x float> %uv) local_unnamed_addr {
  %x = extractelement <2 x float> %pos, i32 0
  %y = extractelement <2 x float> %pos, i32 1
  %v0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %v1 = insertelement <4 x float> %v0, float %y, i32 1
  %c0 = insertvalue [2 x float] undef, float %x, 0
  %c1 = insertvalue [2 x float] %c0, float %y, 1
  %r0 = insertvalue <{ <4 x float>, [2 x float], <2 x float> }> undef, <4 x float> %v1, 0
  %r1 = insertvalue <{ <4 x float>, [2 x float], <2 x float> }> %r0, [2 x float] %c1, 1
  %r2 = insertvalue <{ <4 x float>, [2 x float], <2 x float> }> %r1, <2 x float> %uv, 2
  ret <{ <4 x float>, [2 x float], <2 x float> }> %r2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_clip_vs, !3, !7}
!3 = !{!4, !5, !6}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.clip_distance", !"air.arg_type_name", !"float", !"air.arg_name", !"clip"}
!6 = !{!"air.vertex_output", !"generated(2uvDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{!8, !9}
!8 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"position"}
!9 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
