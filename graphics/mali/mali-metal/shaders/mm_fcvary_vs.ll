; mm_fcvary_vs: mm_tri_vs with its uv output under a [[function_constant]] predicate, as QuartzCore's fixed_vert writes
; its texcoords: the __metal_implicit_fc_pred byte stored by air.static_init from the constant uv_on (index 0, bool,
; optional). Hand-written, ours, MIT.

source_filename = "mm_fcvary_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@uv_on.MTL_FC_INIT_0 = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@__metal_implicit_fc_pred_0 = internal addrspace(2) global i8 0, align 1
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @mm_fcvary_vs_init, ptr null }]

declare i8 @air.normalize_function_constant_predicate.i8(i8) local_unnamed_addr

define internal void @mm_fcvary_vs_init() section "air.static_init" {
  %v = load i8, ptr addrspace(2) @uv_on.MTL_FC_INIT_0, align 1
  %b = and i8 %v, 1
  %p = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %b)
  store i8 %p, ptr addrspace(2) @__metal_implicit_fc_pred_0, align 1
  ret void
}

define <{ <4 x float>, <2 x float> }> @mm_fcvary_vs(<2 x float> %pos, <2 x float> %uv) local_unnamed_addr {
  %x = extractelement <2 x float> %pos, i32 0
  %y = extractelement <2 x float> %pos, i32 1
  %v0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %x, i32 0
  %v1 = insertelement <4 x float> %v0, float %y, i32 1
  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %v1, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}
!air.function_constants = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_fcvary_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.function_constant", !9, !"air.vertex_output", !"generated(2uvDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{!7, !8}
!7 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"position"}
!8 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!9 = !{ptr addrspace(2) @__metal_implicit_fc_pred_0, !"bool", !"uv_on"}
!10 = !{ptr addrspace(2) @uv_on.MTL_FC_INIT_0, !"bool", !"uv_on", i32 0, i1 false}
