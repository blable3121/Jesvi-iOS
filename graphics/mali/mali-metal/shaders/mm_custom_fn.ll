; mm_custom_fn: a visible function as RenderBox's displacementMap_v1 is: a function constant copied by a static
; initializer into the variable the body reads, and a local struct of a texture and five points filled in a loop:
;
;     constant uint variant [[function_constant(1)]];  static constant uint kind = variant;
;     struct Layer { texture2d<float> t; float2 m[5]; };
;     [[visible]] float4 mm_custom_fn(float2 uv, texture2d<float> t, constant float *k)
;     { Layer l; l.t = t; for (uint i = 0; i < 5; i++) l.m[i] = float2(k[2 * i], k[2 * i + 1]);
;       float2 p = kind == 7 ? l.m[4] : uv * l.m[0] + l.m[2]; return l.t.sample(s, p); }
;
; Hand-written, ours, MIT.

source_filename = "mm_custom_fn"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%struct.Layer = type { %"struct.metal::texture2d", [5 x <2 x float>] }
%"struct.metal::texture2d" = type { ptr addrspace(1) }

@variant.MTL_FC_INIT_1_j = internal unnamed_addr addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@kind = internal unnamed_addr addrspace(2) global i32 undef, align 4
@__air_sampler_state = internal addrspace(2) constant [2 x i64] [i64 34901797601020489, i64 0], align 8
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @_GLOBAL__sub_I_mm_custom_fn, ptr null }]

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define internal void @_GLOBAL__sub_I_mm_custom_fn() section "air.static_init" {
  %1 = load i32, ptr addrspace(2) @variant.MTL_FC_INIT_1_j, align 4
  store i32 %1, ptr addrspace(2) @kind, align 4
  ret void
}

define <4 x float> @mm_custom_fn(<2 x float> %uv, ptr addrspace(1) %t, ptr addrspace(2) nocapture noundef readonly %k) local_unnamed_addr {
entry:
  %l = alloca %struct.Layer, align 8
  %lt = getelementptr inbounds %struct.Layer, ptr %l, i64 0, i32 0, i32 0
  store ptr addrspace(1) %t, ptr %lt, align 8
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %two = shl nuw nsw i32 %i, 1
  %xi = zext i32 %two to i64
  %xp = getelementptr inbounds float, ptr addrspace(2) %k, i64 %xi
  %x = load float, ptr addrspace(2) %xp, align 4
  %v0 = insertelement <2 x float> undef, float %x, i64 0
  %one = or i32 %two, 1
  %yi = zext i32 %one to i64
  %yp = getelementptr inbounds float, ptr addrspace(2) %k, i64 %yi
  %y = load float, ptr addrspace(2) %yp, align 4
  %v1 = insertelement <2 x float> %v0, float %y, i64 1
  %mi = zext i32 %i to i64
  %mp = getelementptr inbounds %struct.Layer, ptr %l, i64 0, i32 1, i64 %mi
  store <2 x float> %v1, ptr %mp, align 8
  %next = add nuw nsw i32 %i, 1
  %end = icmp eq i32 %next, 5
  br i1 %end, label %done, label %loop

done:
  %m0p = getelementptr inbounds %struct.Layer, ptr %l, i64 0, i32 1, i64 0
  %m0 = load <2 x float>, ptr %m0p, align 8
  %m2p = getelementptr inbounds %struct.Layer, ptr %l, i64 0, i32 1, i64 2
  %m2 = load <2 x float>, ptr %m2p, align 8
  %m4p = getelementptr inbounds %struct.Layer, ptr %l, i64 0, i32 1, i64 4
  %m4 = load <2 x float>, ptr %m4p, align 8
  %a = fmul <2 x float> %uv, %m0
  %b = fadd <2 x float> %a, %m2
  %kind = load i32, ptr addrspace(2) @kind, align 4
  %is7 = icmp eq i32 %kind, 7
  %p = select i1 %is7, <2 x float> %m4, <2 x float> %b
  %tex = load ptr addrspace(1), ptr %lt, align 8
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) @__air_sampler_state, <2 x float> %p, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %o = extractvalue { <4 x float>, i8 } %r, 0
  ret <4 x float> %o
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.visible = !{!2}
!air.function_constants = !{!9}
!air.sampler_states = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_custom_fn, !3, !5}
!3 = !{!4}
!4 = !{!"air.visible_output", !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.visible_input", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.visible_input", !"air.arg_type_name", !"float", !"air.arg_name", !"k"}
!9 = !{ptr addrspace(2) @variant.MTL_FC_INIT_1_j, !"uint", !"variant", i32 1, i1 true}
!10 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
