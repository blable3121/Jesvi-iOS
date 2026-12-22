; mm_fcfold_fs: constant data indexed by a function constant alone -- once specialized, the AIR front end's folding
; loop turns the load into an immediate and rebuilds the shader's constant data, which the shader info had been
; pointed at before the loop (a use-after-free ASan found replaying QuartzCore's specialized fixed_frag functions).
;
;     constant int pick [[function_constant(0)]];
;     constant float4 lut[4] = {0, 1, 0.5, 2};
;     fragment float4 mm_fcfold_fs() { return lut[pick & 3]; }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_fcfold_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@pick.MTL_FC_INIT_0 = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@lut = internal addrspace(2) constant [4 x <4 x float>] [<4 x float> zeroinitializer, <4 x float> <float 1.0, float 1.0, float 1.0, float 1.0>, <4 x float> <float 0.5, float 0.5, float 0.5, float 0.5>, <4 x float> <float 2.0, float 2.0, float 2.0, float 2.0>], align 16

define <4 x float> @mm_fcfold_fs() local_unnamed_addr {
  %pick = load i32, ptr addrspace(2) @pick.MTL_FC_INIT_0, align 4
  %i = and i32 %pick, 3
  %i64 = zext i32 %i to i64
  %p = getelementptr inbounds [4 x <4 x float>], ptr addrspace(2) @lut, i64 0, i64 %i64
  %m = load <4 x float>, ptr addrspace(2) %p, align 16
  ret <4 x float> %m
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.function_constants = !{!6}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_fcfold_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{}
!6 = !{ptr addrspace(2) @pick.MTL_FC_INIT_0, !"int", !"pick", i32 0, i1 true}
