; mm_fcvary_fs: the fragment function for mm_fcvary_vs, reading uv under the same predicate (uv_on, index 0) and
; drawing float4(uv, 0, 1), or white with uv_on false. Hand-written, ours, MIT.

source_filename = "mm_fcvary_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@uv_on.MTL_FC_INIT_0 = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@__metal_implicit_fc_pred_0 = internal addrspace(2) global i8 0, align 1
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @mm_fcvary_fs_init, ptr null }]

declare i8 @air.normalize_function_constant_predicate.i8(i8) local_unnamed_addr

define internal void @mm_fcvary_fs_init() section "air.static_init" {
  %v = load i8, ptr addrspace(2) @uv_on.MTL_FC_INIT_0, align 1
  %b = and i8 %v, 1
  %p = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %b)
  store i8 %p, ptr addrspace(2) @__metal_implicit_fc_pred_0, align 1
  ret void
}

define <4 x float> @mm_fcvary_fs(<2 x float> %uv) local_unnamed_addr {
  %on8 = load i8, ptr addrspace(2) @uv_on.MTL_FC_INIT_0, align 1
  %on = trunc i8 %on8 to i1
  %u = extractelement <2 x float> %uv, i32 0
  %w = extractelement <2 x float> %uv, i32 1
  %c0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %u, i32 0
  %c1 = insertelement <4 x float> %c0, float %w, i32 1
  %c = select i1 %on, <4 x float> %c1, <4 x float> <float 1.000000e+00, float 1.000000e+00, float 1.000000e+00, float 1.000000e+00>
  ret <4 x float> %c
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.function_constants = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_fcvary_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.function_constant", !9, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!9 = !{ptr addrspace(2) @__metal_implicit_fc_pred_0, !"bool", !"uv_on"}
!10 = !{ptr addrspace(2) @uv_on.MTL_FC_INIT_0, !"bool", !"uv_on", i32 0, i1 false}
