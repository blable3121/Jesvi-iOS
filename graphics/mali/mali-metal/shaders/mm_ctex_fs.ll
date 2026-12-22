; mm_ctex_fs: a fragment function with a sampler of its own beside the API's (QuartzCore's functions declare
; `constexpr sampler`s; mali-metal bound only the encoder's samplers, so such a draw failed, "fragment sampler N is not
; bound"), as the LLVM IR a Metal compiler would emit for
;
;     fragment float4 mm_ctex_fs(float2 uv [[stage_in]], texture2d<float> t [[texture(0)]],
;                                texture2d<float> u [[texture(1)]], sampler s [[sampler(0)]])
;     {
;        constexpr sampler own(address::clamp_to_edge, filter::linear, mip_filter::linear);
;        return t.sample(own, uv) + u.sample(s, uv);
;     }
;
; The constexpr sampler is a module global holding its state word (clamp to edge on s, t and r, linear filters, linear
; mips, compare_func never -- the header's default, 8 -- and lods [0, 65504] as halves), named in !air.sampler_states;
; the translator gives it the sampler index past the API's: 1. Hand-written, ours, MIT: only the SHAPE of the
; metadata is Apple's convention.
source_filename = "mm_ctex_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@__air_sampler_state = internal addrspace(2) constant i64 34901797601036873, align 8

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @mm_ctex_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(1) %u, ptr addrspace(2) %s) local_unnamed_addr {
  %r0 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v0 = extractvalue { <4 x float>, i8 } %r0, 0
  %r1 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %u, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v1 = extractvalue { <4 x float>, i8 } %r1, 0
  %o = fadd <4 x float> %v0, %v1
  ret <4 x float> %o
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.sampler_states = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_ctex_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"u"}
!9 = !{i32 3, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!10 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
