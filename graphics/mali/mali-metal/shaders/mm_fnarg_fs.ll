; mm_fnarg_fs: a linked visible function handed to a function of the module, which calls its argument, as RenderBox's
; primitive_custom_fragment_depth hands custom_fn to sample_custom:
;
;     [[visible]] float4 custom_fn(float2 uv, texture2d<float> t, constant float *k);
;     static float4 apply(float4 (*fn)(...), float2 uv, texture2d<float> t, constant float *k) { return fn(uv, t, k); }
;     fragment float4 mm_fnarg_fs(Out in [[stage_in]], texture2d<float> t [[texture(0)]], constant float *k [[buffer(0)]])
;     { return apply(custom_fn, in.uv, t, k); }
;
; Hand-written, ours, MIT.

source_filename = "mm_fnarg_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare <4 x float> @custom_fn.MTL_VISIBLE_FN_REF(<2 x float>, ptr addrspace(1), ptr addrspace(2)) local_unnamed_addr

define internal fastcc <4 x float> @apply(ptr %fn, <2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %k) unnamed_addr {
  %r = call <4 x float> %fn(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %k)
  ret <4 x float> %r
}

define <4 x float> @mm_fnarg_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) noalias nocapture readonly align 4 %k) local_unnamed_addr {
  %o = tail call fastcc <4 x float> @apply(ptr @custom_fn.MTL_VISIBLE_FN_REF, <2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %k)
  ret <4 x float> %o
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.visible_function_references = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_fnarg_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !9}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!9 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"k"}
!10 = !{!"air.visible_function_reference", ptr @custom_fn.MTL_VISIBLE_FN_REF, !"custom_fn"}
