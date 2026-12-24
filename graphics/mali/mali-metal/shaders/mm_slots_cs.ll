; mm_slots_cs: a kernel whose textures' slots are expressions of function constants, as every texture of VideoToolbox's
; VTMTSComputeFunction is. Read as slot 0, all of them, it wrote its result over the picture it read.
;
;     constant int from_real [[function_constant(0)]];
;     constant int to_real   [[function_constant(1)]];
;     constant int from = is_function_constant_defined(from_real) ? from_real : -1;
;     constant int to   = is_function_constant_defined(to_real) ? to_real : -1;
;     constant bool has_from = from >= 0, has_to = to >= 0;
;     kernel void mm_slots_cs(texture2d<uint, access::read>  a [[texture(from), function_constant(has_from)]],
;                             texture2d<uint, access::write> b [[texture(to), function_constant(has_to)]],
;                             uint2 gid [[thread_position_in_grid]])
;     { if (has_to) b.write(has_from ? a.read(gid) : uint4(0), gid); }
;
; from_real is asked about through a cast, as in a module whose pointers have types.
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
source_filename = "mm_slots_cs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@from_real.MTL_FC_INIT_0_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@to_real.MTL_FC_INIT_1_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@from = internal addrspace(2) global i32 0, align 4
@to = internal addrspace(2) global i32 0, align 4
@__metal_implicit_fc_pred_0 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_fc_pred_1 = internal addrspace(2) global i8 0, align 1
@__metal_implicit_attr_int_expr_0 = internal addrspace(2) global i32 0, align 4
@__metal_implicit_attr_int_expr_1 = internal addrspace(2) global i32 0, align 4

declare i1 @air.is_function_constant_defined(ptr addrspace(2))
declare i8 @air.normalize_function_constant_predicate.i8(i8)
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)

define internal void @_GLOBAL__sub_I_mm_slots_cs() section "air.static_init" {
  %fv = load i32, ptr addrspace(2) @from_real.MTL_FC_INIT_0_i, align 4
  %tv = load i32, ptr addrspace(2) @to_real.MTL_FC_INIT_1_i, align 4
  %fd = tail call i1 @air.is_function_constant_defined(ptr addrspace(2) addrspacecast (ptr addrspacecast (ptr addrspace(2) @from_real.MTL_FC_INIT_0_i to ptr) to ptr addrspace(2)))
  %f = select i1 %fd, i32 %fv, i32 -1
  store i32 %f, ptr addrspace(2) @from, align 4
  %td = tail call i1 @air.is_function_constant_defined(ptr addrspace(2) @to_real.MTL_FC_INIT_1_i)
  %t = select i1 %td, i32 %tv, i32 -1
  store i32 %t, ptr addrspace(2) @to, align 4
  %fs = lshr i32 %f, 31
  %fb = trunc i32 %fs to i8
  %fn = xor i8 %fb, 1
  %fp = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %fn)
  store i8 %fp, ptr addrspace(2) @__metal_implicit_fc_pred_0, align 1
  %ts = lshr i32 %t, 31
  %tb = trunc i32 %ts to i8
  %tn = xor i8 %tb, 1
  %tp = tail call i8 @air.normalize_function_constant_predicate.i8(i8 %tn)
  store i8 %tp, ptr addrspace(2) @__metal_implicit_fc_pred_1, align 1
  %fl = load i32, ptr addrspace(2) @from, align 4
  store i32 %fl, ptr addrspace(2) @__metal_implicit_attr_int_expr_0, align 4
  %tl = load i32, ptr addrspace(2) @to, align 4
  store i32 %tl, ptr addrspace(2) @__metal_implicit_attr_int_expr_1, align 4
  ret void
}

define void @mm_slots_cs(ptr addrspace(1) %a, ptr addrspace(1) %b, <2 x i32> %gid) local_unnamed_addr {
  %f = load i32, ptr addrspace(2) @from, align 4
  %has_from = icmp sgt i32 %f, -1
  br i1 %has_from, label %read, label %write

read:
  %r = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %a, <2 x i32> %gid, i32 0, i32 0)
  %rv = extractvalue { <4 x i32>, i8 } %r, 0
  br label %write

write:
  %v = phi <4 x i32> [ %rv, %read ], [ zeroinitializer, %0 ]
  %t = load i32, ptr addrspace(2) @to, align 4
  %has_to = icmp sgt i32 %t, -1
  br i1 %has_to, label %store, label %out

store:
  tail call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %b, <2 x i32> %gid, <4 x i32> %v, i32 0, i32 0)
  br label %out

out:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!air.function_constants = !{!10, !11}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_slots_cs, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.function_constant", !8, !"air.texture", !"air.location_index", ptr addrspace(2) @__metal_implicit_attr_int_expr_0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"a"}
!6 = !{i32 1, !"air.function_constant", !9, !"air.texture", !"air.location_index", ptr addrspace(2) @__metal_implicit_attr_int_expr_1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<uint, write>", !"air.arg_name", !"b"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!8 = !{ptr addrspace(2) @__metal_implicit_fc_pred_0, !"bool", !"has_from"}
!9 = !{ptr addrspace(2) @__metal_implicit_fc_pred_1, !"bool", !"has_to"}
!10 = !{ptr addrspace(2) @from_real.MTL_FC_INIT_0_i, !"int", !"from_real", i32 0, i1 false}
!11 = !{ptr addrspace(2) @to_real.MTL_FC_INIT_1_i, !"int", !"to_real", i32 1, i1 false}
