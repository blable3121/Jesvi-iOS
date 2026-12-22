; mm_txs_fs: texture size queries in a fragment function (QuartzCore's variable_blur_frag_lph asks its texture's
; size; N7.1 refused it, "texture size queries (v6 sysvals)"), as the LLVM IR a Metal compiler would emit for
;
;     fragment float4 mm_txs_fs(float2 uv [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
;                               texture2d<float> m [[texture(1)]])
;     { return t.sample(s, uv) * float4(m.get_width(), m.get_height(), m.get_num_mip_levels(), m.get_width(2)); }
;
; texture 1 is only queried, never sampled. Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's
; convention.
source_filename = "mm_txs_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1))

define <4 x float> @mm_txs_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(1) %m) local_unnamed_addr {
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %w = tail call i32 @air.get_width_texture_2d(ptr addrspace(1) %m, i32 0)
  %h = tail call i32 @air.get_height_texture_2d(ptr addrspace(1) %m, i32 0)
  %l = tail call i32 @air.get_num_mip_levels_texture_2d(ptr addrspace(1) %m)
  %w2 = tail call i32 @air.get_width_texture_2d(ptr addrspace(1) %m, i32 2)
  %wf = uitofp i32 %w to float
  %hf = uitofp i32 %h to float
  %lf = uitofp i32 %l to float
  %w2f = uitofp i32 %w2 to float
  %k0 = insertelement <4 x float> undef, float %wf, i32 0
  %k1 = insertelement <4 x float> %k0, float %hf, i32 1
  %k2 = insertelement <4 x float> %k1, float %lf, i32 2
  %k3 = insertelement <4 x float> %k2, float %w2f, i32 3
  %o = fmul <4 x float> %v, %k3
  ret <4 x float> %o
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_txs_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!9 = !{i32 3, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"m"}
