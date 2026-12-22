; mm_devbuf_fs: a fragment function that reads a `device` buffer and writes another (a fragment shader with side
; effects: no forward pixel kill), as the LLVM IR a Metal compiler would emit for
;
;     fragment float4 mm_devbuf_fs(float4 c [[stage_in]], const device float4 *k [[buffer(0)]],
;                                  device atomic_uint *n [[buffer(3)]])
;     { atomic_fetch_add_explicit(n, 1, memory_order_relaxed); return c * k[1]; }
;
; written without the atomic (a plain store of 1) to keep to what the front end translates today.
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_devbuf_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @mm_devbuf_fs(<4 x float> %c, ptr addrspace(1) %k, ptr addrspace(1) %n) local_unnamed_addr {
  %kp = getelementptr inbounds <4 x float>, ptr addrspace(1) %k, i64 1
  %kv = load <4 x float>, ptr addrspace(1) %kp, align 16
  %r = fmul <4 x float> %c, %kv
  store i32 1, ptr addrspace(1) %n, align 4
  ret <4 x float> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_devbuf_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.fragment_input", !"generated(1cDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"k"}
!8 = !{i32 2, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
