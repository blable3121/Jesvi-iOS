; mm_visible_fn: a visible function, what `[[visible]] float4 mm_visible_fn(float4 s, float a) { return s * a; }`
; is in a library: no stage, no resources, a module one can only hold (MTLFunctionTypeVisible) and name in a
; stitched library. Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.

source_filename = "mm_visible_fn"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @mm_visible_fn(<4 x float> %s, float %a) local_unnamed_addr {
  %a0 = insertelement <4 x float> undef, float %a, i32 0
  %av = shufflevector <4 x float> %a0, <4 x float> undef, <4 x i32> zeroinitializer
  %r = fmul <4 x float> %s, %av
  ret <4 x float> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.visible = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_visible_fn, !3, !5}
!3 = !{!4}
!4 = !{!"air.visible_output", !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"float4", !"air.arg_name", !"s"}
!7 = !{i32 1, !"air.visible_input", !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
