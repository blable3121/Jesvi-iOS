; mm_blur_fs: one pass of a blur by halves, for mmtest's speed pictures, as the AIR a Metal compiler emits for
;
;     fragment half4 mm_blur_fs(float2 uv [[stage_in]], texture2d<half> t [[texture(0)]], sampler s [[sampler(0)]],
;                               constant float4 &k [[buffer(0)]])
;     { half4 c = t.sample(s, uv) * 4;
;       c += t.sample(s, uv + k.xy) + t.sample(s, uv - k.xy) + t.sample(s, uv + float2(k.x, -k.y)) + t.sample(s, uv + float2(-k.x, k.y));
;       return c / 8; }
;
; Ours, MIT.
source_filename = "mm_blur_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x half> @mm_blur_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(2) noalias nocapture readonly align 16 dereferenceable(16) %k) local_unnamed_addr {
  %x1 = load <4 x float>, ptr addrspace(2) %k, align 16
  %x2 = extractelement <4 x float> %x1, i32 0
  %x3 = load <4 x float>, ptr addrspace(2) %k, align 16
  %x4 = extractelement <4 x float> %x3, i32 1
  %x5 = insertelement <2 x float> undef, float %x2, i32 0
  %x6 = insertelement <2 x float> %x5, float %x4, i32 1
  %x7 = fsub fast <2 x float> zeroinitializer, %x6
  %x8 = extractelement <2 x float> %x7, i32 1
  %x9 = insertelement <2 x float> undef, float %x2, i32 0
  %x10 = insertelement <2 x float> %x9, float %x8, i32 1
  %x11 = fsub fast <2 x float> zeroinitializer, %x10
  %x12 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x13 = extractvalue { <4 x half>, i8 } %x12, 0
  %x14 = fmul fast <4 x half> %x13, <half 4.0, half 4.0, half 4.0, half 4.0>
  %x15 = fadd fast <2 x float> %uv, %x6
  %x16 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %x15, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x17 = extractvalue { <4 x half>, i8 } %x16, 0
  %x18 = fadd fast <4 x half> %x14, %x17
  %x19 = fadd fast <2 x float> %uv, %x7
  %x20 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %x19, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x21 = extractvalue { <4 x half>, i8 } %x20, 0
  %x22 = fadd fast <4 x half> %x18, %x21
  %x23 = fadd fast <2 x float> %uv, %x10
  %x24 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %x23, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x25 = extractvalue { <4 x half>, i8 } %x24, 0
  %x26 = fadd fast <4 x half> %x22, %x25
  %x27 = fadd fast <2 x float> %uv, %x11
  %x28 = tail call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %x27, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %x29 = extractvalue { <4 x half>, i8 } %x28, 0
  %x30 = fadd fast <4 x half> %x26, %x29
  %x31 = fmul fast <4 x half> %x30, <half 0.125, half 0.125, half 0.125, half 0.125>
  ret <4 x half> %x31
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_blur_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!9 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"k"}
