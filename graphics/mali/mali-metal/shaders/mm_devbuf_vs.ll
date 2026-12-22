; mm_devbuf_vs: a vertex function that reads its positions from a `device` buffer, as QuartzCore's
; fixed_vert_lph_spc does (N5's replay: 23 of 35 pipelines refused "device buffers"), beside a constant buffer --
; the LLVM IR a Metal compiler would emit for
;
;     struct out { float4 p [[position]]; float4 c; };
;     vertex out mm_devbuf_vs(uint vid [[vertex_id]], const device float4 *pos [[buffer(2)]],
;                             constant float4 &tint [[buffer(1)]])
;     { return { pos[vid], tint }; }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_devbuf_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <4 x float> }> @mm_devbuf_vs(i32 %vid, ptr addrspace(1) %pos, ptr addrspace(2) %tint) local_unnamed_addr {
  %i64 = zext i32 %vid to i64
  %pp = getelementptr inbounds <4 x float>, ptr addrspace(1) %pos, i64 %i64
  %p = load <4 x float>, ptr addrspace(1) %pp, align 16
  %c = load <4 x float>, ptr addrspace(2) %tint, align 16
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %p, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %c, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_devbuf_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!5 = !{!"air.vertex_output", !"generated(1cDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!6 = !{!7, !8, !9}
!7 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!8 = !{i32 1, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!9 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"tint"}
