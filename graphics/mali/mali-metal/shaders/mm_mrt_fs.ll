; mm_mrt_fs: two colour outputs, for the encoder's per-target BLEND records and a memoryless second attachment (M2):
;
;     struct MRT { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };
;     fragment MRT mm_mrt_fs(Out in [[stage_in]] /* in.uv, mm_tri_vs's */) { float4 c = float4(in.uv, 0.25, 1); return { c, float4(c.bgr, 0.5) }; }
;
; Hand-written, ours, MIT.

source_filename = "mm_mrt_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%struct.MRT = type { <4 x float>, <4 x float> }

define %struct.MRT @mm_mrt_fs(<2 x float> %uv) local_unnamed_addr {
  %c = shufflevector <2 x float> %uv, <2 x float> <float 0.25, float 1.0>, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  %s = shufflevector <4 x float> %c, <4 x float> <float 0.0, float 0.0, float 0.0, float 0.5>, <4 x i32> <i32 2, i32 1, i32 0, i32 7>
  %a = insertvalue %struct.MRT undef, <4 x float> %c, 0
  %b = insertvalue %struct.MRT %a, <4 x float> %s, 1
  ret %struct.MRT %b
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_mrt_fs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c0"}
!5 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c1"}
!6 = !{!7}
!7 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
