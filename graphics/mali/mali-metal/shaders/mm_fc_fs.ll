; mm_fc_fs: the test frame's fragment function again, specialized and with constant data, as the AIR a Metal compiler
; emits for
;
;     constant bool swap [[function_constant(0)]];
;     constant int pick [[function_constant(1)]];
;     constant float4 lut[4] = {float4(0), float4(1), float4(0.5), float4(2)};
;     fragment float4 mm_fc_fs(Out in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
;                              constant int &k [[buffer(0)]])
;     { float4 c = t.sample(s, in.uv) * lut[pick + k]; return swap ? c.bgra : c; }
;
; With swap = false, pick = 1 and k = 0 it draws mm_tri_fs's picture exactly: the specialization folds the branch, the
; table is read at a run-time index (so it stays constant data, a uniform buffer of its own). Hand-written, ours, MIT.

source_filename = "mm_fc_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@swap.MTL_FC_INIT_0 = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@pick.MTL_FC_INIT_1 = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@lut = internal addrspace(2) constant [4 x <4 x float>] [<4 x float> zeroinitializer, <4 x float> <float 1.000000e+00, float 1.000000e+00, float 1.000000e+00, float 1.000000e+00>, <4 x float> <float 5.000000e-01, float 5.000000e-01, float 5.000000e-01, float 5.000000e-01>, <4 x float> <float 2.000000e+00, float 2.000000e+00, float 2.000000e+00, float 2.000000e+00>], align 16

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @mm_fc_fs(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(2) %k) local_unnamed_addr {
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %c0 = extractvalue { <4 x float>, i8 } %r, 0
  %pick = load i32, ptr addrspace(2) @pick.MTL_FC_INIT_1, align 4
  %kv = load i32, ptr addrspace(2) %k, align 4
  %i = add i32 %pick, %kv
  %i3 = and i32 %i, 3
  %i64 = zext i32 %i3 to i64
  %p = getelementptr inbounds [4 x <4 x float>], ptr addrspace(2) @lut, i64 0, i64 %i64
  %m = load <4 x float>, ptr addrspace(2) %p, align 16
  %c = fmul <4 x float> %c0, %m
  %sw8 = load i8, ptr addrspace(2) @swap.MTL_FC_INIT_0, align 1
  %sw = trunc i8 %sw8 to i1
  %bgra = shufflevector <4 x float> %c, <4 x float> poison, <4 x i32> <i32 2, i32 1, i32 0, i32 3>
  %v = select i1 %sw, <4 x float> %bgra, <4 x float> %c
  ret <4 x float> %v
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.function_constants = !{!10, !11}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_fc_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!9 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"int", !"air.arg_name", !"k"}
!10 = !{ptr addrspace(2) @swap.MTL_FC_INIT_0, !"bool", !"swap", i32 0, i1 true}
!11 = !{ptr addrspace(2) @pick.MTL_FC_INIT_1, !"int", !"pick", i32 1, i1 true}
