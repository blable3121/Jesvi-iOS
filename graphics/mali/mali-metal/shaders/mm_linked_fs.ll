; mm_linked_fs: mm_tint_fs whose tint is applied by a linked visible function, as RenderBox's fragments call
; custom_blend: clang leaves `mm_visible_fn.MTL_VISIBLE_FN_REF` declared and lists it in
; !air.visible_function_references, and the pipeline's fragmentLinkedFunctions supply mm_visible_fn:
;
;     [[visible]] float4 mm_visible_fn(float4 s, float a);
;     fragment float4 mm_linked_fs(Out in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
;                                  constant float4 &tint [[buffer(0)]])
;     { return mm_visible_fn(t.sample(s, in.uv), tint.y); }
;
; Hand-written, ours, MIT.

source_filename = "mm_linked_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare <4 x float> @mm_visible_fn.MTL_VISIBLE_FN_REF(<4 x float>, float) local_unnamed_addr

define <4 x float> @mm_linked_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(2) noalias nocapture readonly align 16 dereferenceable(16) %tint) local_unnamed_addr {
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %k = load <4 x float>, ptr addrspace(2) %tint, align 16
  %a = extractelement <4 x float> %k, i32 1
  %o = tail call <4 x float> @mm_visible_fn.MTL_VISIBLE_FN_REF(<4 x float> %v, float %a)
  ret <4 x float> %o
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.visible_function_references = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_linked_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!9 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"tint"}
!10 = !{!"air.visible_function_reference", ptr @mm_visible_fn.MTL_VISIBLE_FN_REF, !"mm_visible_fn"}
