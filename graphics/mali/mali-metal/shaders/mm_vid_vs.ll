; mm_vid_vs: a vertex function of the shape QuartzCore's fixed_vert functions have that the M2 shaders did not --
; [[vertex_id]] and [[instance_id]] read, and a position whose w is not a constant 1 -- as the LLVM IR a Metal
; compiler would emit for
;
;     constant float4 pos[4] = {{-1,-1,0,1}, {2,-2,0,2}, {-0.5,0.5,0,0.5}, {4,4,0,4}};
;     struct out { float4 p [[position]]; float4 c; };
;     vertex out mm_vid_vs(uint vid [[vertex_id]], uint iid [[instance_id]])
;     { return { pos[vid & 3], float4(float(iid), 0, 0, 1) }; }
;
; On v6 [[vertex_id]] is the hardware's id plus the raw vertex offset (pan_nir_lower_vertex_id), [[instance_id]] the
; instance id plus the base instance, and a position.w the shader computes makes Bifrost ask which outputs are
; noperspective (pan_nir_lower_noperspective_vs): three sysvals the driver answers. N5's replay stopped at each.
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_vid_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@pos = internal addrspace(2) constant [4 x <4 x float>] [<4 x float> <float -1.0, float -1.0, float 0.0, float 1.0>, <4 x float> <float 2.0, float -2.0, float 0.0, float 2.0>, <4 x float> <float -0.5, float 0.5, float 0.0, float 0.5>, <4 x float> <float 4.0, float 4.0, float 0.0, float 4.0>], align 16

define <{ <4 x float>, <4 x float> }> @mm_vid_vs(i32 %vid, i32 %iid) local_unnamed_addr {
  %i = and i32 %vid, 3
  %i64 = zext i32 %i to i64
  %pp = getelementptr inbounds [4 x <4 x float>], ptr addrspace(2) @pos, i64 0, i64 %i64
  %p = load <4 x float>, ptr addrspace(2) %pp, align 16
  %f = uitofp i32 %iid to float
  %c = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %f, i32 0
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %p, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %c, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_vid_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!5 = !{!"air.vertex_output", !"generated(1cDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!6 = !{!7, !8}
!7 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!8 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"iid"}
