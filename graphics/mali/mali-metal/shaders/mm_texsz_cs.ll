; mm_texsz_cs: a kernel that asks a written texture its size, as AegirPoster's compute_convert_xrsrgb_to_p3 was
; refused for ("an operation on a written texture other than a write or a read"). Hand-written AIR, ours, MIT: nothing
; in it comes from Apple; only the shape of the metadata and the intrinsic signatures is Apple's convention.
;
;     kernel void mm_texsz_cs(texture2d<uint, access::write> out [[texture(0)]],
;                             uint2 gid                          [[thread_position_in_grid]])
;     {
;       uint w = out.get_width(), h = out.get_height();
;       out.write(uint4(w, h, out.get_width(1), 0xbeef), min(gid, uint2(w - 1, h - 1)));
;     }

source_filename = "mm_texsz_cs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d(ptr addrspace(1), i32)

define void @mm_texsz_cs(ptr addrspace(1) %out, <2 x i32> %gid) local_unnamed_addr {
  %w = tail call i32 @air.get_width_texture_2d(ptr addrspace(1) %out, i32 0)
  %h = tail call i32 @air.get_height_texture_2d(ptr addrspace(1) %out, i32 0)
  %w1 = tail call i32 @air.get_width_texture_2d(ptr addrspace(1) %out, i32 1)
  %wm = add i32 %w, -1
  %hm = add i32 %h, -1
  %gx = extractelement <2 x i32> %gid, i32 0
  %gy = extractelement <2 x i32> %gid, i32 1
  %lx = icmp ult i32 %gx, %wm
  %ly = icmp ult i32 %gy, %hm
  %cx = select i1 %lx, i32 %gx, i32 %wm
  %cy = select i1 %ly, i32 %gy, i32 %hm
  %c0 = insertelement <2 x i32> undef, i32 %cx, i32 0
  %c1 = insertelement <2 x i32> %c0, i32 %cy, i32 1
  %v0 = insertelement <4 x i32> undef, i32 %w, i32 0
  %v1 = insertelement <4 x i32> %v0, i32 %h, i32 1
  %v2 = insertelement <4 x i32> %v1, i32 %w1, i32 2
  %v3 = insertelement <4 x i32> %v2, i32 48879, i32 3
  tail call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %out, <2 x i32> %c1, <4 x i32> %v3, i32 0, i32 0)
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @mm_texsz_cs, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<uint, write>", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
