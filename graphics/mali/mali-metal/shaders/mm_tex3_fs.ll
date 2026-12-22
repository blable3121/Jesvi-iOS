; mm_tex3_fs: a fragment function that samples texture 3 alone and Metal's null texture (QuartzCore's
; image_rect_blit_frag samples [[texture(3)]] alone; its Vfx functions read a null texture past textures 0..14), as the
; LLVM IR a Metal compiler would emit for
;
;     fragment float4 mm_tex3_fs(float2 uv [[stage_in]], texture2d<float> t [[texture(3)]], sampler s [[sampler(0)]])
;     { return t.sample(s, uv) + texture2d<float>().sample(s, uv); }
;
; Bifrost counts textures up to the highest it uses (3, and the front end's null slot 4): five descriptors, of which
; the draw binds one. Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_tex3_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare ptr addrspace(1) @air.get_null_texture_2d()

define <4 x float> @mm_tex3_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %s) local_unnamed_addr {
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %n = tail call ptr addrspace(1) @air.get_null_texture_2d()
  %q = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %n, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %w = extractvalue { <4 x float>, i8 } %q, 0
  %o = fadd <4 x float> %v, %w
  ret <4 x float> %o
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_tex3_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
