; mm_np_fs (and mm_sm_fs.ll): one varying read two ways -- [[center_no_perspective]] and the default perspective-correct --
; for the vertex function's noperspective sysval: the same mm_vid_vs compiles to different code against each (the
; no-perspective output multiplied by w there, divided here), as PanVK inlines it from the linked fragment shader.
;
;     fragment float4 mm_np_fs(float4 c [[center_no_perspective]]) { return c; }
;     fragment float4 mm_sm_fs(float4 c) { return c; }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_np_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @mm_np_fs(<4 x float> %c) local_unnamed_addr {
  ret <4 x float> %c
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_np_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.fragment_input", !"generated(1cDv4_f)", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
