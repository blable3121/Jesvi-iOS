; mm_fcscratch_fs: a function constant copied into a stack struct and branched on through it -- the shape of
; QuartzCore's specialized fixed_frag uber shader, whose flags reach its branches through an alloca. The alloca is
; scratch to the AIR front end, so the branch is opaque to its function-constant folding unless the scratch is turned
; back into values first (air_to_nir_options.fold_through_scratch):
;
;     constant bool tint [[function_constant(0)]];
;     struct Flags { bool tint; int pad; };
;     fragment float4 mm_fcscratch_fs(float2 uv [[stage_in]]) {
;        Flags f; f.tint = tint; f.pad = 7;
;        if (f.tint) return float4(sin(uv.x) * cos(uv.y), uv.x * uv.y, sqrt(uv.x), 1);
;        return float4(0.25);
;     }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_fcscratch_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@tint.MTL_FC_INIT_0 = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1

declare float @air.fast_sin.f32(float)
declare float @air.fast_cos.f32(float)
declare float @air.fast_sqrt.f32(float)

define <4 x float> @mm_fcscratch_fs(<2 x float> %uv) local_unnamed_addr {
  %f = alloca { i8, i32 }, align 4
  %fc = load i8, ptr addrspace(2) @tint.MTL_FC_INIT_0, align 1
  store i8 %fc, ptr %f, align 4
  %padp = getelementptr inbounds { i8, i32 }, ptr %f, i64 0, i32 1
  store i32 7, ptr %padp, align 4
  %t = load i8, ptr %f, align 4
  %on = icmp ne i8 %t, 0
  br i1 %on, label %tinted, label %plain

tinted:
  %x = extractelement <2 x float> %uv, i64 0
  %y = extractelement <2 x float> %uv, i64 1
  %sx = call float @air.fast_sin.f32(float %x)
  %cy = call float @air.fast_cos.f32(float %y)
  %a = fmul float %sx, %cy
  %b = fmul float %x, %y
  %c = call float @air.fast_sqrt.f32(float %x)
  %v0 = insertelement <4 x float> undef, float %a, i64 0
  %v1 = insertelement <4 x float> %v0, float %b, i64 1
  %v2 = insertelement <4 x float> %v1, float %c, i64 2
  %v3 = insertelement <4 x float> %v2, float 1.0, i64 3
  ret <4 x float> %v3

plain:
  ret <4 x float> <float 0.25, float 0.25, float 0.25, float 0.25>
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.function_constants = !{!7}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_fcscratch_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{ptr addrspace(2) @tint.MTL_FC_INIT_0, !"bool", !"tint", i32 0, i1 true}
