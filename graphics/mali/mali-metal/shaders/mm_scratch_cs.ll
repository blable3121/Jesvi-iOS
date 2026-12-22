; mm_scratch_cs: a kernel with a private array indexed by a value known only at run time -- the shape that sends a
; shader through Bifrost's scratch lowering (nir_lower_scratch_to_var in bifrost_postprocess_nir), which builds GLSL
; array types and so needs Mesa's GLSL type cache alive in the process. N5's backboardd died there (a render pipeline
; of QuartzCore's with such an array; SIGSEGV at 4 in linear_zalloc_child under glsl_array_type) because nothing in
; mali-metal held the cache. As the LLVM IR a Metal compiler would emit for
;
;     kernel void mm_scratch_cs(device uint *out [[buffer(0)]], constant uint &c [[buffer(1)]],
;                               uint gid [[thread_position_in_grid]])
;     {
;       uint a[16];
;       for (uint i = 0; i < 16; i++) a[i] = i * c;
;       out[gid] = a[gid & 15];
;     }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_scratch_cs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @mm_scratch_cs(ptr addrspace(1) %out, ptr addrspace(2) %c, i32 %gid) local_unnamed_addr {
entry:
  %a = alloca [16 x i32], align 4
  %cv = load i32, ptr addrspace(2) %c, align 4
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %i1, %loop ]
  %v = mul i32 %i, %cv
  %p = getelementptr inbounds [16 x i32], ptr %a, i32 0, i32 %i
  store i32 %v, ptr %p, align 4
  %i1 = add i32 %i, 1
  %more = icmp ult i32 %i1, 16
  br i1 %more, label %loop, label %done

done:
  %k = and i32 %gid, 15
  %q = getelementptr inbounds [16 x i32], ptr %a, i32 0, i32 %k
  %r = load i32, ptr %q, align 4
  %o = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %gid
  store i32 %r, ptr addrspace(1) %o, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_scratch_cs, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"c"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
