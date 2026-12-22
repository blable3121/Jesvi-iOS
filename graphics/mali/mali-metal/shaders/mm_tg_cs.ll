; mm_tg_cs: a kernel for mali-metal's compute path (M3): device and constant buffers, a static threadgroup array beside
; a [[threadgroup(0)]] argument the encoder sizes, a barrier, and the four positions Metal gives a kernel -- as the
; LLVM IR a Metal compiler would emit for
;
;     kernel void mm_tg_cs(device uint *out [[buffer(0)]], constant uint &c [[buffer(1)]],
;                          device uint *info [[buffer(2)]], threadgroup uint *t [[threadgroup(0)]],
;                          uint lid [[thread_position_in_threadgroup]], uint gid [[thread_position_in_grid]],
;                          uint ng [[threadgroups_per_grid]], uint tpg [[threads_per_threadgroup]])
;     {
;       threadgroup uint s[64];
;       s[lid] = lid + c;
;       t[lid * 32] = lid + 2000;
;       threadgroup_barrier(mem_flags::mem_threadgroup);
;       uint n = (lid + 1) % tpg;
;       out[2 * gid] = s[n];
;       out[2 * gid + 1] = t[n * 32];
;       if (gid == 0) { info[0] = ng; info[1] = tpg; }
;     }
;
; Each thread reads its neighbour's words, so the barrier is what puts them there; t's words lie 128 bytes apart, so a
; group of tpg threads reaches 128 * tpg bytes into the argument, which only the encoder's length covers. The grid
; position is the threadgroup's position times the threadgroup size plus the thread's: on Bifrost that size is the
; driver table's, so out[] shows whether the table was right. Up to 64 threads a group (s).
;
; Hand-written, ours, MIT (after hakios-metal/tools/kernels/tg_arg.ll): only the SHAPE of the metadata and of the
; intrinsic signature is Apple's convention.
source_filename = "mm_tg_cs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@s = internal addrspace(3) global [64 x i32] undef, align 4

declare void @air.wg.barrier(i32, i32)

define void @mm_tg_cs(ptr addrspace(1) %out, ptr addrspace(2) %c, ptr addrspace(1) %info, ptr addrspace(3) %t, i32 %lid, i32 %gid, i32 %ng, i32 %tpg) local_unnamed_addr {
entry:
  %cv = load i32, ptr addrspace(2) %c, align 4
  %sv = add i32 %lid, %cv
  %sp = getelementptr inbounds [64 x i32], ptr addrspace(3) @s, i32 0, i32 %lid
  store i32 %sv, ptr addrspace(3) %sp, align 4
  %tv = add i32 %lid, 2000
  %ti = mul i32 %lid, 32
  %tp = getelementptr inbounds i32, ptr addrspace(3) %t, i32 %ti
  store i32 %tv, ptr addrspace(3) %tp, align 4
  tail call void @air.wg.barrier(i32 2, i32 1)
  %l1 = add i32 %lid, 1
  %n = urem i32 %l1, %tpg
  %sq = getelementptr inbounds [64 x i32], ptr addrspace(3) @s, i32 0, i32 %n
  %sr = load i32, ptr addrspace(3) %sq, align 4
  %ni = mul i32 %n, 32
  %tq = getelementptr inbounds i32, ptr addrspace(3) %t, i32 %ni
  %tr = load i32, ptr addrspace(3) %tq, align 4
  %o0 = shl i32 %gid, 1
  %p0 = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %o0
  store i32 %sr, ptr addrspace(1) %p0, align 4
  %o1 = add i32 %o0, 1
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %o1
  store i32 %tr, ptr addrspace(1) %p1, align 4
  %first = icmp eq i32 %gid, 0
  br i1 %first, label %write_info, label %done

write_info:
  store i32 %ng, ptr addrspace(1) %info, align 4
  %i1 = getelementptr inbounds i32, ptr addrspace(1) %info, i32 1
  store i32 %tpg, ptr addrspace(1) %i1, align 4
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_tg_cs, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9, !10, !11, !12}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"c"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"info"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!9 = !{i32 4, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"lid"}
!10 = !{i32 5, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!11 = !{i32 6, !"air.threadgroups_per_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"ng"}
!12 = !{i32 7, !"air.threads_per_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tpg"}
